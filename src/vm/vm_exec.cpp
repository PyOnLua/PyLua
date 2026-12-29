// vm_exec.cpp — 寄存器 VM 主调度循环、Quickening 与内联缓存

#include "vm_internal.h"

namespace pyl {

static PYL_MM_NOINLINE bool gc_backedge_due_slow(VM &vm) {
    // GreenThread 安全点抢占/预算/deadline tick（仅 green_mode 生效）：到期置 green_due，
    // 由回边/指令边界分支调用 pyl_green_preempt_take；预算与 deadline 在安全点抛 TimeoutError。
    if (__builtin_expect(vm.co && vm.co->green_mode, 0)) {
        if (pyl_green_backedge_tick(vm))
            return true;
    }
    GC &g = vm.gc;
    // Ctrl+C：信号处理器只置位，回边是紧循环里唯一稳定到达的安全点（审计-16 H6）。
    if (__builtin_expect(g.heap ? g.heap->peek_interrupt() : mm::InterruptSource::peek(), 0))
        return true;
    if (__builtin_expect(g.freeze || g.user_pause || !g.heap, 0))
        return false;
    mm::Heap &h = *g.heap;
    bool due = false;
    if (h.major_active() || g.oom_pending || g.stress) {
        due = true;
    } else {
        const size_t yu = h.young_used();
        const size_t old_real = h.old_bytes();
        if (yu > g.minor_threshold || (g.young_trigger && yu >= g.young_trigger) ||
            (g.payload_trigger && g.payload_bytes > g.payload_trigger) ||
            h.can_drain_finalizers() || (vm.weak_pending_n && g.weak_drain_depth < 32) ||
            (g.old_limit_bytes && g.old_limit_armed && old_real >= g.old_limit_bytes) ||
            gc_baseline_due(g, yu + old_real) ||
            (g.major_min_minors && g.minor_since_major >= g.major_min_minors && (yu + old_real) >= g.major_min_bytes) ||
            (g.major_trigger_bytes && (yu + old_real + g.payload_bytes) >= g.major_trigger_bytes))
            due = true;
    }
    if (due) {
        g.eval_breaker = 1;
        return true;
    }
    // 确认无到期条件：重算单字水位并清事件位（下次年轻代增长/事件置位前可走快路径）。
    gc_backedge_clear(vm);
    return false;
}

static inline bool gc_backedge_due(VM &vm) {
    if (__builtin_expect(vm.co && vm.co->green_mode, 0))
        return gc_backedge_due_slow(vm);
    GC &g = vm.gc;
    if (__builtin_expect(g.heap ? g.heap->peek_interrupt() : mm::InterruptSource::peek(), 0))
        return true;
    if (__builtin_expect(g.freeze || g.user_pause || !g.heap, 0))
        return false;
    mm::Heap &h = *g.heap;
    if (__builtin_expect(h.minor_used() >= g.backedge_young_limit, 0))
        return gc_backedge_due_slow(vm);
    if (__builtin_expect(g.eval_breaker != 0, 0))
        return gc_backedge_due_slow(vm);
    return false;
}

// 供轻量模板 JIT 在循环回边周期调用：只做“是否到期”判定（不跑 GC/不抛异常），
// 到期时 JIT 直接退回解释器在循环头按原语义处理 safepoint / green 抢占。
extern "C" int pyl_jit_backedge_due(VM *vm) { return gc_backedge_due(*vm) ? 1 : 0; }

// ---- 指令名（反汇编用） ----
static const char *opnames[OP_COUNT] = {
    "MOVE",
    "LOADK",
    "LOADI",
    "LOADNIL",
    "LOADTRUE",
    "GETGLOBAL",
    "SETGLOBAL",
    "GETUPVAL",
    "SETUPVAL",
    "GETFIELD",
    "SETFIELD",
    "GETTABLE",
    "SETTABLE",
    "SELF",
    "NEWLIST",
    "LIST_APPEND",
    "NEWTUPLE",
    "NEWDICT",
    "DICT_INSERT",
    "SETDEF",
    "CLOSURE",
    "CALL",
    "CALL_LIST",
    "RETURN",
    "ADD",
    "SUB",
    "MUL",
    "DIV",
    "IDIV",
    "MOD",
    "POW",
    "NEG",
    "BAND",
    "BOR",
    "BXOR",
    "SHL",
    "SHR",
    "BNOT",
    "NOT",
    "LEN",
    "CONCAT",
    "IN",
    "ISEQ",
    "ISNE",
    "ISLT",
    "ISLE",
    "ISGT",
    "ISGE",
    "ISID",
    "JMP",
    "JMPF",
    "JMPT",
    "GETITER",
    "FORITER",
    "ISNONE",
    "TRYGETFIELD",
    "TAILCALL",
    "EXTEND",
    "TOSTR",
    "FCMPLT",
    "FCMPLE",
    "FCMPGT",
    "FCMPGE",
    "FCMPEQ",
    "FCMPNE",
    "ADDI",
    "SUBI",
    "MULI",
    "IADDI",
    "ISUBI",
    "IMULI",
    "FORPREP",
    "FORLOOP",
    "UNPACK_SEQUENCE",
    "MISC",
    "FORLOOP_II",
    "FORLOOP_LIST",
    "FORLOOP_TUPLE",
    "FORITER_LIST",
    "FORITER_TUPLE",
    "FORITER_BYTES",
    "FORITER_STR",
    "FORITER_BYTEARRAY",
    "SLICE_GET",
    "CALL_KW",
    "FORITER_DICT",
    "FORITER_DICT_KEYS",
    "FORITER_DICT_VALUES",
    "FORITER_DICT_ITEMS",
    "FORITER_RANGE",
    "FORITER_SPEC",
    "ADDK",
    "SUBK",
    "MULK",
    "DIVK",
    "IDIVK",
    "MODK",
    "BANDK",
    "BORK",
    "BXORK",
    "SHLK",
    "SHRK",
    "ISEQK",
    "ISNEK",
    "ISLTK",
    "ISLEK",
    "ISGTK",
    "ISGEK",
    "CALL_GLOBAL",
    "CALL_PY_EXACT",
    "CALL_NATIVE_FAST",
};
const char *op_name(Op op) { return op < OP_COUNT ? opnames[op] : "?"; }

// 自适应特化饱和状态（Proto::quick_state 每指令 1B；热命中路径不触碰，仅慢侧调用）：
// bits0-2 连续命中计数，bits3-5 去优化计数，bit6 饱和，bit7 最近类型（0=int/list-int,1=float）。
// 语义：泛型连续 N 次同类型成功才特化；特化失配转泛型并累计去优化；M 次后置饱和，永久泛型。
static constexpr uint8_t QS_HIT_MASK = 0x07u;
static constexpr uint8_t QS_DEOPT_SHIFT = 3u;
static constexpr uint8_t QS_DEOPT_MASK = 0x38u;
static constexpr uint8_t QS_SAT = 0x40u;
static constexpr uint8_t QS_KIND = 0x80u;
static constexpr uint8_t QS_HIT_THRESHOLD = 4u;
static constexpr uint8_t QS_DEOPT_THRESHOLD = 4u;
static PYL_MM_NOINLINE void quicken_maybe_specialize(VM &vm, Proto *p, uint32_t pcidx, Instruction inst, Op spec_op,
                                                     uint8_t kind, int cval = -1) {
    if (!p || pcidx >= p->ncode)
        return;
    uint8_t *qs = p->quick_state;
    if (!qs) {
        qs = (uint8_t *)gc_block_alloc(vm, (size_t)p->ncode);
        if (!qs)
            return; // 元数据 OOM：保持泛型，下次再试
        memset(qs, 0, (size_t)p->ncode);
        p->quick_state = qs;
        p->quick_cap = p->ncode;
    } else if (pcidx >= p->quick_cap) {
        return;
    }
    uint8_t st = qs[pcidx];
    if (st & QS_SAT)
        return;
    const uint8_t kbit = kind ? QS_KIND : 0u;
    uint8_t hit = st & QS_HIT_MASK;
    if ((st & QS_KIND) != kbit)
        hit = 0; // 类型切换：重新累计连续命中
    if (hit < QS_HIT_MASK)
        ++hit;
    if (hit >= QS_HIT_THRESHOLD) {
        Instruction ni = (Instruction)((inst & ~0x7Fu) | spec_op);
        if (cval >= 0) // OP_FORITER_SPEC：写入 C 子类型（保留 A/B/k）
            ni = (Instruction)((ni & ~(0xFFu << 16)) | ((uint32_t)(cval & 0xFF) << 16));
        p->code[pcidx] = ni;
        vm.quicken_specializations++;
        hit = 0; // 特化后失配回泛型需重新累计
    }
    qs[pcidx] = (uint8_t)((st & (QS_DEOPT_MASK | QS_SAT)) | kbit | hit);
}
static PYL_MM_NOINLINE void quicken_deopt(VM &vm, Proto *p, uint32_t pcidx, Instruction inst, Op generic_op) {
    if (p && pcidx < p->ncode)
        p->code[pcidx] = (Instruction)((inst & ~0x7Fu) | generic_op);
    if (!p)
        return;
    uint8_t *qs = p->quick_state;
    if (!qs || pcidx >= p->quick_cap)
        return;
    uint8_t st = qs[pcidx];
    uint8_t de = (st & QS_DEOPT_MASK) >> QS_DEOPT_SHIFT;
    if (de < 7)
        ++de;
    vm.quicken_deopts++;
    st = (uint8_t)((st & QS_KIND) | (de << QS_DEOPT_SHIFT));
    if (de >= QS_DEOPT_THRESHOLD) {
        if (!(st & QS_SAT))
            vm.quicken_saturations++;
        st |= QS_SAT;
    }
    qs[pcidx] = st; // hit 归零
}
static inline void quicken_try(VM &vm, Proto *p, uint32_t pcidx, Instruction inst, Op spec_op, uint8_t kind,
                               int cval = -1) {
    if (p && p->quick_state && pcidx < p->quick_cap && (p->quick_state[pcidx] & QS_SAT))
        return;
    quicken_maybe_specialize(vm, p, pcidx, inst, spec_op, kind, cval);
}

// ---------------- 内联缓存 ----
// IC 指令白名单：与 ics_at 的调用点一一对应（GETGLOBAL/SETGLOBAL/GETFIELD/SETFIELD/
// GETTABLE/SETTABLE/SELF/CALL）。其余指令（MOVE/LOADI/算术/跳转…）不分配槽——
// 旧版按 ncode×48B 全量分配，绝大多数槽永远空置。
static inline bool ic_opcode(Op op) {
    switch (op) {
    case OP_GETGLOBAL:
    case OP_SETGLOBAL:
    case OP_GETFIELD:
    case OP_SETFIELD:
    case OP_GETTABLE:
    case OP_SETTABLE:
    case OP_SELF:
    case OP_CALL_GLOBAL: // GETGLOBAL+CALL 融合点仍复用全局读 IC 槽（kind 5/3/14）
    case OP_CALL:        // 调用点 IC（kind 8）：缓存被调者身份 + 调用形状 + 特化元数据
        return true;
    default:
        return false;
    }
}
// 侧表懒分配：pc→紧凑槽号映射（uint16 足够：单 Proto 的 IC 指令数远小于 65535）+ 紧凑槽数组。
static ICSlot *ics_alloc(VM &vm, Proto *p) {
    uint16_t *map = (uint16_t *)gc_block_alloc(vm, (size_t)p->ncode * sizeof(uint16_t));
    if (!map)
        return nullptr;
    uint32_t n = 0;
    for (uint32_t i = 0; i < p->ncode; i++) {
        // 紧凑槽号是 uint16；0xFFFF 是"非 IC"哨兵。超过 0xFFFE 个 IC 点时停用后续槽
        // （退化为无 IC），绝不能让 n 回绕到与已有槽别名。
        if (ic_opcode((Op)(p->code[i] & 0x7F)) && n < 0xFFFEu)
            map[i] = (uint16_t)n++;
        else
            map[i] = 0xFFFF;
    }
    ICSlot *t = nullptr;
    if (n) {
        t = (ICSlot *)gc_block_alloc(vm, (size_t)n * sizeof(ICSlot));
        if (!t) {
            gc_block_free(vm, map, (size_t)p->ncode * sizeof(uint16_t));
            return nullptr;
        }
        memset(t, 0, (size_t)n * sizeof(ICSlot));
    }
    p->ic_map = map;
    p->ic_n = n;
    p->ics = t;
    return t;
}
// 热路径保持精简（每条带 IC 的指令都取槽），冷路径拆出不内联。
// 对象键：key1 = 对象地址 | bit63。bit63 与"非实例 tt 指纹"（小整数）永久区分，避免
// 指纹撞上地址导致 kind2/4 在非实例上误命中并错误解引用。地址本身不稳定（搬迁/复用）：
// 年轻代键绑定 ic_young_epoch（minor 失效），老年代键绑定 ic_addr_epoch（仅 major 清扫失效），
// 命中路径零查表。
constexpr uintptr_t IC_PTR_BIT = (uintptr_t)1 << 63;
static inline void ic_fill(VM &vm, ICSlot *ic) {
    vm.ic_fills++;
    const bool k1_young = (ic->key1 & IC_PTR_BIT) && !mm::hb_is_old((const GCObject *)(ic->key1 & ~IC_PTR_BIT));
    const bool k2_young = ic->key2 != 0 && !mm::hb_is_old((const GCObject *)ic->key2);
    ic->valid = vm.ic_epoch;
    if (k1_young || k2_young)
        ic->addr = (uint16_t)(0x8000u | vm.ic_young_epoch);
    else
        ic->addr = vm.ic_addr_epoch;
}
static inline uintptr_t ic_ptr_key(const GCObject *o) { return (uintptr_t)o | IC_PTR_BIT; }
// shape 布局键：T_SHAPE 地址在清扫后可能被复用——由 addr 代际守卫；无 shape（未加过
// 属性的实例）改绑实例类型地址，避免所有此类实例共享 key1==0 而互相串味。
static inline uintptr_t ic_shape_key(const Instance *in) {
    return in->shape ? ic_ptr_key((const GCObject *)in->shape) : ic_ptr_key((const GCObject *)in->type);
}
// 实例 attrs 版本指纹（32 位）：混合 attrs_version 与 attrs->gen（64 位高/低段），
// 在 40B ICSlot 的 32 位 ver2 中保留对形状/内容变化的敏感性；两分量均单调递增。
static inline uint32_t ic_attr_ver(const Instance *in) noexcept {
    const uint32_t g = in->attrs ? (uint32_t)in->attrs->gen : 0u;
    const uint32_t gh = in->attrs ? (uint32_t)(in->attrs->gen >> 32) : 0u;
    return in->attrs_version * 0x9E3779B1u + g * 0x85EBCA6Bu + gh;
}
static __attribute__((always_inline)) inline ICSlot *ics_at(VM &vm, Proto *p, uint32_t pcidx) {
    vm.ic_lookups++;
    if (!p->ic_map && !ics_alloc(vm, p)) {
        vm.ic_alloc_failures++;
        vm.ic_scratch = ICSlot{};
        return &vm.ic_scratch;
    }
    if (__builtin_expect(pcidx >= p->ncode, 0)) { // crafted 字节码防御
        vm.ic_scratch = ICSlot{};
        return &vm.ic_scratch;
    }
    uint16_t s = p->ic_map[pcidx];
    if (s >= p->ic_n) { // 非 IC 指令（不应到达；哑槽恒未命中）
        vm.ic_scratch = ICSlot{};
        return &vm.ic_scratch;
    }
    return &p->ics[s];
}

// ---- 执行循环 ----
#if !defined(PYL_NO_COMPUTED_GOTO) && (defined(__GNUC__) || defined(__clang__))
#define PYL_COMPUTED_GOTO 1
#endif

static inline uint32_t type_mro_stamp(VM &vm, Type *t) {
    if (t->mro_epoch != vm.type_dict_epoch) {
        uint32_t h = 2166136261u;
        for (uint32_t i = 0; i < t->nmro; i++) {
            Type *c = t->mro[i];
            // 类型不可搬，且 MRO 项被 gc_trav_type 强引用 ⇒ 类存活期间地址稳定；类型死亡后
            // 地址复用由 IC 的 addr 代际守卫（旧槽整批失效），不会出现"旧类指纹命中新类"。
            uint64_t id = (uint64_t)(uintptr_t)c;
            h = (h ^ (uint32_t)(id ^ (id >> 32))) * 16777619u;
            h = (h ^ (c && c->dict ? c->dict->version : 0)) * 16777619u;
        }
        t->mro_stamp = h;
        t->mro_epoch = vm.type_dict_epoch;
    }
    return t->mro_stamp;
}

static inline bool inst_attrs_miss_str(VM &vm, Value obj, Str *name) {
    if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE)
        return true;
    Instance *in = (Instance *)v_ptr(obj);
    if (in->shape && !in->attrs)
        return shape_find_slot(in->shape, name) < 0; // shape 快速模式
    Dict *ad = in->attrs;
    if (!ad || ad->elive == 0)
        return true;
    uint64_t km = dict_key_bloom_bit(str_hash_lazy(name));
    if ((ad->key_bloom & km) != km) {
#ifdef PYLUA_APICHECK
        if (dict_find_index_str(vm, ::pyl::root_arg(vm, ad), name) >= 0) {
            fprintf(stderr, "pylua apicheck: Dict::key_bloom false negative for '%s'\n", name->data);
            abort();
        }
#endif
        return true;
    }
    return dict_find_index_str(vm, ::pyl::root_arg(vm, ad), name) < 0;
}

static inline Str *kname(VM &vm, Proto *p, uint32_t idx) {
    if (idx >= p->nk)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
    Value kv = p->k[idx];
    if (!v_is_ptr(kv) || v_ptr(kv)->tt != T_STR)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: attribute name is not a string");
    return (Str *)v_ptr(kv);
}
// 热路径版本：合法字节码零写入；仅错误路径补 saved_pc 再抛。
static inline Str *kname_at(VM &vm, Frame *ci, Instruction *pc, Proto *p, uint32_t idx) {
    if (__builtin_expect(idx >= p->nk, 0)) {
        ci->saved_pc = pc;
        kname(vm, p, idx);
    }
    Value kv = p->k[idx];
    if (__builtin_expect(!v_is_ptr(kv) || v_ptr(kv)->tt != T_STR, 0)) {
        ci->saved_pc = pc;
        kname(vm, p, idx);
    }
    return (Str *)v_ptr(kv);
}
static inline ICSlot *ics_at_save(VM &vm, Frame *ci, Instruction *pc, Proto *p, uint32_t pcidx) {
    if (__builtin_expect(p->ic_map == nullptr, 0))
        ci->saved_pc = pc; // 懒分配 ic_map 可能分配/触发 GC
    return ics_at(vm, p, pcidx);
}
static inline Value kconst_at(VM &vm, Proto *p, uint32_t idx) {
    if (__builtin_expect(idx >= p->nk, 0))
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
    return p->k[idx];
}
static inline Value kconst_at_save(VM &vm, Frame *ci, Instruction *pc, Proto *p, uint32_t idx) {
    if (__builtin_expect(idx >= p->nk, 0)) {
        ci->saved_pc = pc;
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
    }
    return p->k[idx];
}

// ---- 调用点 IC（kind 8）与 OP_CALL 特化 ----
// key1=callee 裸地址（带 bit63 标签，仅用于代际校验与指针比对，不挂 GC 根——避免延长闭包/绑定
// 插件方法生命周期）；key2=Proto*（native 为 0）；ver2=subtype | nargs<<2 | noself<<12。
// C 域缓存槽下标（0=未缓存；1..254=槽下标+1；0xFE=无槽；0xFF=CALL_GLOBAL 不参与），
// 热路径直接由 C 取槽，避免 ic_map 二次查表。
static inline uint32_t call_ic_shape(uint8_t subtype, uint32_t nargs, bool noself) {
    return (uint32_t)subtype | (nargs << 2) | ((uint32_t)noself << 12);
}
static inline bool call_ic_enabled() {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("PYLUA_CALL_IC");
        v = (e && e[0] == '0') ? 0 : 1;
    }
    return v != 0;
}
static inline void call_ic_note(VM &vm, Proto *proto, uint32_t pcidx, Instruction inst, Value callee, uint8_t subtype,
                                void *key2, uint32_t nargs, bool noself) {
    if (!call_ic_enabled() || vm.mon_any != 0)
        return;
    uint8_t cf = (uint8_t)i_c(inst);
    if (cf == 0xFE || cf == 0xFF)
        return;
    ICSlot *ic = nullptr;
    if (cf != 0) {
        uint32_t s = (uint32_t)cf - 1;
        if (proto->ics && s < proto->ic_n)
            ic = &proto->ics[s];
    } else {
        ic = ics_at(vm, proto, pcidx);
        if (!ic || !proto->ics || ic < proto->ics || ic >= proto->ics + proto->ic_n)
            return;
        uint32_t s = (uint32_t)(ic - proto->ics);
        if (s >= 254) {
            proto->code[pcidx] = (Instruction)((proto->code[pcidx] & ~(0xFFu << 16)) | (0xFEu << 16));
            return;
        }
        cf = (uint8_t)(s + 1);
        proto->code[pcidx] = (Instruction)((proto->code[pcidx] & ~(0xFFu << 16)) | ((uint32_t)cf << 16));
    }
    if (!ic)
        return;
    uint32_t shape = call_ic_shape(subtype, nargs, noself);
    uintptr_t ckey = v_is_ptr(callee) ? ic_ptr_key((GCObject *)v_ptr(callee)) : 0;
    bool same = ic_slot_live(vm, *ic) && ic->kind == 8 && ic->ver2 == shape && ckey != 0 && ic->key1 == ckey &&
                ic->key2 == (uintptr_t)key2;
    if (!same) {
        ic->val = 0;
        ic->key1 = ckey;
        ic->key2 = (uintptr_t)key2;
        ic->ver2 = shape;
        ic->kind = 8;
        ic_fill(vm, ic);
        return; // 首次填充不计命中；连续同 callee 命中后才特化
    }
    Instruction cur = proto->code[pcidx];
    if (i_op(cur) != OP_CALL)
        return;
    if (subtype == 1)
        quicken_try(vm, proto, pcidx, cur, OP_CALL_PY_EXACT, 0);
    else if (subtype == 2)
        quicken_try(vm, proto, pcidx, cur, OP_CALL_NATIVE_FAST, 1);
}
static inline ICSlot *call_ic_get(Proto *proto, Instruction inst) {
    uint8_t cf = (uint8_t)i_c(inst);
    if (cf == 0 || cf == 0xFE || cf == 0xFF || !proto->ics)
        return nullptr;
    uint32_t s = (uint32_t)cf - 1;
    return s < proto->ic_n ? &proto->ics[s] : nullptr;
}
static inline bool call_ic_match(VM &vm, ICSlot *ic, uint8_t subtype, Value callee, uint32_t nargs, bool noself) {
    if (!ic || !ic_slot_live(vm, *ic) || ic->kind != 8 || ic->ver2 != call_ic_shape(subtype, nargs, noself) ||
        !v_is_ptr(callee))
        return false;
    return ic->key1 == ic_ptr_key((GCObject *)v_ptr(callee));
}
// 特化 Native 调用结果直接写回（与通用 native 快路径同型）。
static inline void vm_call_native_fast_store(VM &vm, Native *n, uint32_t fi, uint32_t arg_off,
                                             uint32_t eff_nargs) {
    uint32_t roots0 = vm.co->roots_n;
    Value r = pyl_native_fast_invoke(vm, n, fi + arg_off, (int)eff_nargs, Handle<Dict>());
    vm.co->roots_n = roots0;
    vm.co->vs.slots[fi] = r;
}

int vm_try_native_fast(VM &vm, Native *n, uint32_t fi, uint32_t arg_off, uint32_t eff_nargs) {
    if (__builtin_expect(n->fast_id == NAT_FAST_NONE || vm.co->green_mode || vm.mon_any != 0, 0))
        return 0;
    Value *slots = vm.co->vs.slots;
    switch (n->fast_id) {
    case NAT_FAST_LEN: {
        if (eff_nargs != 1)
            return 0;
        Value a0 = slots[fi + arg_off];
        if (!v_is_ptr(a0))
            return 0;
        GCObject *o = v_ptr(a0);
        switch (o->tt) {
        case T_LIST:
            slots[fi] = v_int48(((List *)o)->size);
            return 1;
        case T_TUPLE:
            slots[fi] = v_int48(((Tuple *)o)->len);
            return 1;
        case T_DICT:
            slots[fi] = v_int48(((Dict *)o)->elive);
            return 1;
        case T_SET:
            slots[fi] = v_int48(((Set *)o)->items ? ((Set *)o)->items->elive : 0);
            return 1;
        case T_BYTES:
            slots[fi] = v_int48(((Bytes *)o)->len);
            return 1;
        case T_BYTEARRAY:
            slots[fi] = v_int48(((ByteArray *)o)->size);
            return 1;
        case T_STR:
            if (((Str *)o)->h.marked & mm::OBJ_ASCII) {
                slots[fi] = v_int48(((Str *)o)->len);
                return 1;
            }
            return 0;
        default:
            return 0;
        }
    }
    case NAT_FAST_ISINSTANCE: {
        if (eff_nargs != 2)
            return 0;
        Value x = slots[fi + arg_off];
        Value cls = slots[fi + arg_off + 1];
        if (!v_is_ptr(cls) || v_ptr(cls)->tt != T_TYPE)
            return 0;
        Type *c = (Type *)v_ptr(cls);
        Type *meta = c->meta ? c->meta : vm.prim_types[PK_TYPE];
        if (meta != vm.prim_types[PK_TYPE])
            return 0;
        uint8_t cpk = c->prim_kind;
        if (cpk != 0xFF) {
            if (!v_is_ptr(x)) {
                if ((cpk == PK_INT && v_is_int(x)) || (cpk == PK_FLOAT && v_is_double(x)) ||
                    (cpk == PK_NONE && v_is_none(x)) || (cpk == PK_BOOL && v_is_bool(x))) {
                    slots[fi] = VAL_TRUE;
                    return 1;
                }
            } else {
                uint8_t xtt = v_ptr(x)->tt;
                if ((xtt == T_STR && cpk == PK_STR) || (xtt == T_LIST && cpk == PK_LIST) ||
                    (xtt == T_DICT && cpk == PK_DICT) || (xtt == T_TUPLE && cpk == PK_TUPLE) ||
                    (xtt == T_RANGE && cpk == PK_RANGE) || (xtt == T_BYTES && cpk == PK_BYTES) ||
                    (xtt == T_BYTEARRAY && cpk == PK_BYTEARRAY) ||
                    ((xtt == T_INT64 || xtt == T_BIGINT) && cpk == PK_INT) ||
                    (xtt == T_TYPE && cpk == PK_TYPE)) {
                    slots[fi] = VAL_TRUE;
                    return 1;
                }
            }
        }
        if (v_is_ptr(x) && v_ptr(x)->tt == T_INSTANCE) {
            Type *xt = ((Instance *)v_ptr(x))->type;
            if (xt == c) {
                slots[fi] = VAL_TRUE;
                return 1;
            }
            for (uint32_t i = 0; i < xt->nmro; i++) {
                if (xt->mro[i] == c) {
                    slots[fi] = VAL_TRUE;
                    return 1;
                }
            }
            slots[fi] = VAL_FALSE;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_ABS: {
        if (eff_nargs != 1)
            return 0;
        Value x = slots[fi + arg_off];
        if (v_is_int(x)) {
            int64_t v = v_int(x);
            int64_t av = v < 0 ? -v : v;
            if (i_fits48(av)) {
                slots[fi] = v_int48(av);
                return 1;
            }
            return 0;
        }
        if (v_is_double(x)) {
            slots[fi] = v_dblv(fabs(v_dbl(x)));
            return 1;
        }
        return 0;
    }
    case NAT_FAST_ORD: {
        if (eff_nargs != 1)
            return 0;
        Value x = slots[fi + arg_off];
        if (v_is_ptr(x) && v_ptr(x)->tt == T_STR) {
            Str *s = (Str *)v_ptr(x);
            if (s->len == 1 && (uint8_t)s->data[0] < 0x80) {
                slots[fi] = v_int48((uint8_t)s->data[0]);
                return 1;
            }
        }
        return 0;
    }
    case NAT_FAST_ID: {
        if (eff_nargs != 1)
            return 0;
        Value x = slots[fi + arg_off];
        if (!v_is_ptr(x)) {
            int64_t v = (int64_t)x;
            if (i_fits48(v)) {
                slots[fi] = v_int48(v);
                return 1;
            }
            return 0;
        }
        uint64_t uid = gc_obj_uid(vm, v_ptr(x));
        if (i_fits48((int64_t)uid)) {
            slots[fi] = v_int48((int64_t)uid);
            return 1;
        }
        return 0;
    }
    case NAT_FAST_STR_STARTSWITH: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off];
        Value pv = slots[fi + arg_off + 1];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR || !v_is_ptr(pv) || v_ptr(pv)->tt != T_STR)
            return 0;
        Str *s = (Str *)v_ptr(sv);
        Str *p = (Str *)v_ptr(pv);
        slots[fi] = (p->len <= s->len && pyl_bytes_prefix_equal(s->data, p->data, p->len)) ? VAL_TRUE : VAL_FALSE;
        return 1;
    }
    case NAT_FAST_STR_STRIP: {
        if (eff_nargs != 1)
            return 0;
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR)
            return 0;
        Str *s = (Str *)v_ptr(sv);
        if (!(s->h.marked & mm::OBJ_ASCII))
            return 0;
        uint32_t b = 0, e = s->len;
        auto isws = [](char c) {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
        };
        while (b < e && isws(s->data[b]))
            b++;
        while (e > b && isws(s->data[e - 1]))
            e--;
        if (b == 0 && e == s->len) {
            slots[fi] = sv;
            return 1;
        }
        slots[fi] = v_ptrv(pyl_str_new_ascii(vm, s->data + b, e - b));
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_STR_ENCODE: {
        if (eff_nargs != 1 && eff_nargs != 2)
            return 0;
        if (eff_nargs == 2) {
            Value ev = slots[fi + arg_off + 1];
            if (!v_is_ptr(ev) || v_ptr(ev)->tt != T_STR || !pyl_enc_is_utf8((Str *)v_ptr(ev)))
                return 0;
        }
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR)
            return 0;
        Str *s = (Str *)v_ptr(sv);
        const bool ascii = (s->h.marked & mm::OBJ_ASCII) != 0;
        Bytes *b = pyl_new_bytes(vm, s->data, s->len);
        if (ascii)
            b->h.marked |= mm::OBJ_ASCII;
        slots[fi] = v_ptrv(b);
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_BYTES_DECODE: {
        if (eff_nargs != 1 && eff_nargs != 2)
            return 0;
        if (eff_nargs == 2) {
            Value ev = slots[fi + arg_off + 1];
            if (!v_is_ptr(ev) || v_ptr(ev)->tt != T_STR || !pyl_enc_is_utf8((Str *)v_ptr(ev)))
                return 0;
        }
        Value bv = slots[fi + arg_off];
        if (!v_is_ptr(bv) || v_ptr(bv)->tt != T_BYTES)
            return 0;
        Bytes *b = (Bytes *)v_ptr(bv);
        if (!(b->h.marked & mm::OBJ_ASCII) && !::pyl::simd::is_ascii(b->data, b->len))
            return 0;
        if (b->len > 64) {
            Str *s = pyl_str_alloc(vm, b->len, false);
            b = (Bytes *)v_ptr(slots[fi + arg_off]);
            memcpy(s->data, b->data, b->len);
            slots[fi] = v_ptrv(pyl_str_finalize(vm, s, b->len, true));
        } else {
            slots[fi] = v_ptrv(pyl_str_new_ascii(vm, b->data, b->len));
        }
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_DICT_GET: {
        if (eff_nargs != 2 && eff_nargs != 3)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        Dict *d = (Dict *)v_ptr(dv);
        if (d->elive == 0) {
            slots[fi] = (eff_nargs == 3) ? slots[fi + arg_off + 2] : VAL_NONE;
            return 1;
        }
        Value out;
        if (dict_try_get_fast(d, slots[fi + arg_off + 1], &out)) {
            slots[fi] = out;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_DICT_SETDEFAULT: {
        if (eff_nargs != 2 && eff_nargs != 3)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        Value def = (eff_nargs == 3) ? slots[fi + arg_off + 2] : VAL_NONE;
        Value out;
        if (dict_try_setdefault_fast(vm, (Dict *)v_ptr(dv), slots[fi + arg_off + 1], def, &out)) {
            slots[fi] = out;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_DICT_POP: {
        if (eff_nargs != 2 && eff_nargs != 3)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        Dict *d = (Dict *)v_ptr(dv);
        Value k = slots[fi + arg_off + 1];
        if (d->elive == 0) {
            if (eff_nargs == 3) {
                slots[fi] = slots[fi + arg_off + 2];
                return 1;
            }
            return 0;
        }
        Value out;
        if (dict_try_get_fast(d, k, &out)) {
            bool found = false;
            if (dict_try_del_fast(vm, d, k, &found) && found) {
                slots[fi] = out;
                return 1;
            }
        }
        return 0;
    }
    case NAT_FAST_LIST_APPEND: {
        if (eff_nargs != 2)
            return 0;
        Value lv = slots[fi + arg_off];
        if (!v_is_ptr(lv) || v_ptr(lv)->tt != T_LIST)
            return 0;
        List *l = (List *)v_ptr(lv);
        if (l->size >= l->cap)
            return 0;
        Value v = slots[fi + arg_off + 1];
        list_observe_val(l, v);
        uint32_t idx = l->size++;
        l->items[idx] = v;
        gc_barrier_chunk(vm, (GCObject *)l, idx >> 6, v);
        slots[fi] = VAL_NONE;
        return 1;
    }
    case NAT_FAST_DEQUE_APPEND: {
        if (eff_nargs != 2)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DEQUE)
            return 0;
        Deque *dq = (Deque *)v_ptr(dv);
        if (dq->maxlen == 0) {
            slots[fi] = VAL_NONE;
            return 1;
        }
        if (dq->maxlen > 0 && (int64_t)dq->size >= dq->maxlen)
            return 0;
        if (dq->size >= dq->cap)
            return 0;
        Value v = slots[fi + arg_off + 1];
        dq->items[(dq->head + dq->size) & (dq->cap - 1)] = v;
        dq->size++;
        if (v_is_ptr(v))
            gc_barrier(vm, (GCObject *)dq, v);
        slots[fi] = VAL_NONE;
        return 1;
    }
    case NAT_FAST_DEQUE_POPLEFT: {
        if (eff_nargs != 1)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DEQUE)
            return 0;
        Deque *dq = (Deque *)v_ptr(dv);
        if (!dq->size)
            return 0;
        uint32_t mask = dq->cap - 1;
        Value v = dq->items[dq->head];
        dq->items[dq->head] = VAL_UNDEF;
        dq->head = (dq->head + 1) & mask;
        dq->size--;
        if (!dq->size)
            dq->head = 0;
        slots[fi] = v;
        return 1;
    }
    case NAT_FAST_SET_ADD: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_SET)
            return 0;
        Set *s = (Set *)v_ptr(sv);
        if (!s->frozen && dict_try_set_fast(vm, s->items, slots[fi + arg_off + 1], VAL_NONE) != 0) {
            slots[fi] = VAL_NONE;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_SET_DISCARD: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_SET)
            return 0;
        Set *s = (Set *)v_ptr(sv);
        if (!s->frozen) {
            if (s->items && s->items->elive == 0) {
                slots[fi] = VAL_NONE;
                return 1;
            }
            bool found = false;
            if (dict_try_del_fast(vm, s->items, slots[fi + arg_off + 1], &found)) {
                slots[fi] = VAL_NONE;
                return 1;
            }
        }
        return 0;
    }
    case NAT_FAST_STR_ZFILL: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off], wv = slots[fi + arg_off + 1];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR || !v_is_int(wv))
            return 0;
        Str *s = (Str *)v_ptr(sv);
        if (!(s->h.marked & mm::OBJ_ASCII))
            return 0;
        int64_t w = v_int(wv);
        if (w <= (int64_t)s->len) {
            slots[fi] = sv;
            return 1;
        }
        if (w > (1 << 24))
            return 0; // 慢路径按原语义报 ValueError
        uint32_t pad = (uint32_t)(w - (int64_t)s->len);
        uint32_t out_len = s->len + pad;
        bool neg = s->len > 0 && (s->data[0] == '-' || s->data[0] == '+');
        Str *out = pyl_str_alloc(vm, out_len, false);
        s = (Str *)v_ptr(sv);
        char *dst = out->data;
        if (neg)
            *dst++ = s->data[0];
        memset(dst, '0', pad);
        dst += pad;
        uint32_t tail = s->len - (neg ? 1u : 0u);
        if (tail)
            memcpy(dst, s->data + (neg ? 1u : 0u), tail);
        slots[fi] = v_ptrv(pyl_str_finalize(vm, out, out_len, true, 0u));
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_STR_CENTER: {
        if (eff_nargs != 2)
            return 0;
        Value sv = slots[fi + arg_off], wv = slots[fi + arg_off + 1];
        if (!v_is_ptr(sv) || v_ptr(sv)->tt != T_STR || !v_is_int(wv))
            return 0;
        Str *s = (Str *)v_ptr(sv);
        if (!(s->h.marked & mm::OBJ_ASCII))
            return 0;
        int64_t w = v_int(wv);
        if (w <= (int64_t)s->len) {
            slots[fi] = sv;
            return 1;
        }
        if (w > (1 << 24))
            return 0;
        uint32_t pad = (uint32_t)(w - (int64_t)s->len);
        uint32_t out_len = s->len + pad;
        uint32_t left = pad / 2 + (pad & (uint32_t)w & 1u);
        uint32_t right = pad - left;
        Str *out = pyl_str_alloc(vm, out_len, false);
        s = (Str *)v_ptr(sv);
        char *dst = out->data;
        if (left)
            memset(dst, ' ', left);
        if (s->len)
            memcpy(dst + left, s->data, s->len);
        if (right)
            memset(dst + left + s->len, ' ', right);
        slots[fi] = v_ptrv(pyl_str_finalize(vm, out, out_len, true, 0u));
        gc_safepoint_blocked(vm);
        return 2;
    }
    case NAT_FAST_FORMAT: {
        if (eff_nargs != 1 && eff_nargs != 2)
            return 0;
        Value v = slots[fi + arg_off];
        Str *spec = nullptr;
        if (eff_nargs == 2) {
            Value sp = slots[fi + arg_off + 1];
            if (!v_is_ptr(sp) || v_ptr(sp)->tt != T_STR)
                return 0;
            spec = (Str *)v_ptr(sp);
        }
        if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
            if (!spec || spec->len == 0) {
                slots[fi] = v;
                return 1;
            }
            slots[fi] = v_ptrv(format_value(vm, v, spec));
            gc_safepoint_blocked(vm);
            return 2;
        }
        if (v_is_int(v)) {
            if (!spec || spec->len == 0) {
                slots[fi] = v_ptrv(int_to_str(vm, v_int(v)));
                gc_safepoint_blocked(vm);
                return 2;
            }
            slots[fi] = v_ptrv(format_value(vm, v, spec));
            gc_safepoint_blocked(vm);
            return 2;
        }
        if (v_is_double(v)) {
            if (!spec || spec->len == 0) {
                slots[fi] = v_ptrv(dbl_repr(vm, v_dbl(v)));
                gc_safepoint_blocked(vm);
                return 2;
            }
            slots[fi] = v_ptrv(format_value(vm, v, spec));
            gc_safepoint_blocked(vm);
            return 2;
        }
        return 0;
    }
    case NAT_FAST_DELITEM: {
        if (eff_nargs != 2)
            return 0;
        Value ov = slots[fi + arg_off], kv = slots[fi + arg_off + 1];
        if (!v_is_ptr(ov) || v_ptr(ov)->tt != T_DICT)
            return 0;
        bool found = false;
        if (dict_try_del_fast(vm, (Dict *)v_ptr(ov), kv, &found)) {
            if (!found)
                return 0; // 交给慢路径抛 KeyError
            slots[fi] = VAL_NONE;
            return 1;
        }
        return 0;
    }
    case NAT_FAST_DICT_KEYS:
    case NAT_FAST_DICT_VALUES:
    case NAT_FAST_DICT_ITEMS: {
        if (eff_nargs != 1)
            return 0;
        Value dv = slots[fi + arg_off];
        if (!v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
            return 0;
        uint8_t kind = n->fast_id == NAT_FAST_DICT_KEYS ? 0 : (n->fast_id == NAT_FAST_DICT_VALUES ? 1 : 2);
        slots[fi] = v_ptrv(pyl_new_dictview(vm, (Dict *)v_ptr(dv), kind));
        gc_safepoint_blocked(vm);
        return 2;
    }
    default:
        return 0;
    }
}

enum TypeDunderBit : uint16_t {
    TD_INIT = 1u << 0,
    TD_NEXT = 1u << 1,
    TD_ITER = 1u << 2,
    TD_LEN  = 1u << 3,
    TD_ADD  = 1u << 4,
    TD_EQ   = 1u << 5,
    TD_LT   = 1u << 6,
    TD_STR  = 1u << 7,
    TD_REPR = 1u << 8,
    TD_CONTAINS = 1u << 9,
};

static PYL_MM_NOINLINE Value type_dunder_fill(VM &vm, Type *t, Value Type::*field, uint16_t bit, Rid rid) {
    Root<Value> pt(vm, v_ptrv(t));
    Value v = type_find_attr(vm, t, pyl_rstr(vm, rid));
    Type *tnow = (Type *)v_ptr(pt.get());
    uint32_t ep = vm.type_dict_epoch;
    if (ep != 0) {
        if (tnow->dunder_epoch != ep) {
            tnow->dunder_epoch = ep;
            tnow->dunder_mask = 0;
            tnow->d_init = VAL_UNDEF;
            tnow->d_next = VAL_UNDEF;
            tnow->d_iter = VAL_UNDEF;
            tnow->d_len = VAL_UNDEF;
            tnow->d_add = VAL_UNDEF;
            tnow->d_eq = VAL_UNDEF;
            tnow->d_lt = VAL_UNDEF;
            tnow->d_str = VAL_UNDEF;
            tnow->d_repr = VAL_UNDEF;
            tnow->d_contains = VAL_UNDEF;
        }
        tnow->*field = v;
        tnow->dunder_mask |= bit;
        if (v != VAL_UNDEF)
            gc_barrier(vm, (GCObject *)tnow, v);
    }
    return v;
}

static inline Value type_dunder_get(VM &vm, Type *t, Value Type::*field, uint16_t bit, Rid rid) {
    uint32_t ep = vm.type_dict_epoch;
    if (__builtin_expect(ep != 0 && t->dunder_epoch == ep && (t->dunder_mask & bit) != 0, 1))
        return t->*field;
    return type_dunder_fill(vm, t, field, bit, rid);
}

static inline bool type_is_exc_base(VM &vm, Type *t) {
    Type *base_t = vm.exc_types[EXC_BASE];
    if (!base_t || !t)
        return false;
    for (uint32_t i = 0; i < t->nmro; i++)
        if (t->mro[i] == base_t)
            return true;
    return false;
}

// GETGLOBAL 慢路径（IC 未命中）：供 OP_CALL_GLOBAL 复用，行为与 GETGLOBAL 慢路径逐行对齐。
static PYL_MM_NOINLINE Value vm_get_global_slow(VM &vm, Frame *&ci, Value *&base, Proto *&proto, uint32_t pcidx,
                                                uint32_t bx) {
    Function *fn = (Function *)v_ptr(*ci->func);
    Dict *env = (Dict *)v_ptr(*fn->upvals[0]->slot);
    Str *name = kname(vm, proto, bx);
    ICSlot *ic = ics_at(vm, proto, pcidx);
    Value out = VAL_NONE;
    bool env_generic = env && env->generic;
    int32_t ei = -1;
    if (env_generic) {
        bool got = dict_get_str(vm, ::pyl::root_arg(vm, env), name, &out);
        base = ci->base;
        name = kname(vm, proto, bx);
        if (got)
            return out;
    } else if (env) {
        ei = dict_find_index_str(vm, ::pyl::root_arg(vm, env), name);
    }
    base = ci->base;
    env = (Dict *)v_ptr(*((Function *)v_ptr(*ci->func))->upvals[0]->slot);
    if (!env_generic && ei >= 0 && env && env->entries && (uint32_t)ei < env->esize) {
        out = env->entries[ei].v;
        if (env->esize <= 0xFFFF) {
            ic->key1 = ic_ptr_key((GCObject *)env);
            ic->aux = (uint32_t)ei;
            ic->key2 = (uintptr_t)name;
            ic->ver1 = env->gen;
            ic->kind = 5;
            ic_fill(vm, ic);
        } else {
            ic->key1 = ic_ptr_key((GCObject *)env);
            ic->key2 = (uintptr_t)name;
            ic->ver1 = env->version;
            ic->ver2 = vm.builtins->version;
            ic->val = out;
            ic->kind = 14;
            ic_fill(vm, ic);
            gc_barrier(vm, (GCObject *)proto, out);
        }
    } else if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), name, &out)) {
        base = vm.co->ci->base;
        name = kname(vm, proto, bx);
        env = (Dict *)v_ptr(*((Function *)v_ptr(*ci->func))->upvals[0]->slot);
        if (env) {
            ic->key1 = ic_ptr_key((GCObject *)env);
            ic->key2 = (uintptr_t)name;
            ic->ver1 = env->gen;
            ic->ver2 = vm.builtins->version;
            ic->val = out;
            ic->kind = 3;
            ic_fill(vm, ic);
            gc_barrier(vm, (GCObject *)proto, out);
        }
    } else {
        name = kname(vm, proto, bx);
        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data);
    }
    return out;
}

// ---- OP_CONCAT 冷路径拆出，避免 SbGuard RAII 污染 pylV_execute 主循环 ----
static PYL_MM_NOINLINE void vm_op_concat_slow(VM &vm, uint32_t a, uint32_t b, uint32_t c) {
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb); // P1-2：迭代中 pyl_strvalue 经 __str__ 可抛（含非 PylThrown）
    for (uint32_t r = b; r <= c; r++) {
        Value rv = vm.co->ci->base[r]; // B 轨：逐项经恒稳 ci 重取（__str__ 可重入搬栈）
        chk_def(vm, rv);
        Str *s = pyl_strvalue(vm, rv);
        sb.put(vm, s->data, s->len);
    }
    Value sv = v_ptrv(sb.finish(vm, false));
    vm.co->ci->base[a] = sv; // B 轨：写回经恒稳 ci
}

__attribute__((noinline)) static void vm_op_setfield_inst_slow(VM &vm, Value obj, Str *name, Value val, ICSlot *ic) {
    Root<Value> lp_obj(RootLocalTag{}, vm, obj), lp_val(RootLocalTag{}, vm, val);
    Value name_v = v_ptrv(name);
    Root<Value> lp_name(RootLocalTag{}, vm, name_v);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(name_v); };
    auto INST = [&]() -> Instance * { return (Instance *)v_ptr(obj); };
    pyl_setattr(vm, obj, NAME(), val);
    if (!INST()->attrs && !vm.gc.shape_off) {
        Value ta = type_find_attr(vm, INST()->type, NAME());
        if (!str_eq(NAME(), pyl_rstr(vm, RID_DICT)) && !str_eq(NAME(), pyl_rstr(vm, RID_CLASS)) &&
            pyl_descr_kind(vm, ta) == 0 && !pyl_type_has_custom_setattr(vm, INST()->type)) {
            int32_t sl = INST()->shape ? shape_find_slot(INST()->shape, NAME()) : -1;
            if (sl >= 0) {
                Instance *in = INST();
                ic->key1 = ic_shape_key(in);
                ic->key2 = (uintptr_t)NAME();
                ic->ver1 = type_mro_stamp(vm, in->type);
                ic->ver2 = 0;
                ic->aux = (uint32_t)sl;
                ic->kind = 6;
                ic_fill(vm, ic);
            }
        }
    }
    if (INST()->attrs && !INST()->attrs->generic && INST()->attrs->esize <= 0xFFFF) {
        Value ta = type_find_attr(vm, INST()->type, NAME());
        if (!str_eq(NAME(), pyl_rstr(vm, RID_DICT)) && !str_eq(NAME(), pyl_rstr(vm, RID_CLASS)) &&
            pyl_descr_kind(vm, ta) == 0 && !pyl_type_has_custom_setattr(vm, INST()->type)) {
            int32_t ei = INST()->attrs ? dict_find_index_str(vm, ::pyl::root_arg(vm, INST()->attrs), NAME()) : -1;
            Instance *in = INST();
            if (ei >= 0 && in->attrs) {
                ic->key1 = ic_ptr_key((GCObject *)in);
                ic->aux = (uint32_t)ei;
                ic->key2 = (uintptr_t)NAME();
                ic->ver1 = type_mro_stamp(vm, in->type);
                ic->ver2 = ic_attr_ver(in);
                ic->kind = 4;
                ic_fill(vm, ic);
            }
        }
    }
    if (!pyl_type_has_custom_setattr(vm, INST()->type) && !vm_is_special_inst_attr(NAME())) {
        Value descr, gfn, sfn, dfn;
        uint32_t dk;
        if (pyl_descr_cache_get(vm, INST()->type, NAME(), &descr, &gfn, &sfn, &dfn, &dk) && (dk & TF_HAS_SET) &&
            sfn != VAL_UNDEF) {
            Instance *in = INST();
            ic->key1 = ic_ptr_key((GCObject *)in->type);
            ic->key2 = (uintptr_t)NAME();
            ic->ver1 = ((uint64_t)vm.type_dict_epoch << 32) | (uint64_t)(type_mro_stamp(vm, in->type) & 0xFFFFFFFFu);
            ic->ver2 = 0;
            ic->aux = 0;
            ic->kind = 13;
            ic_fill(vm, ic);
        }
    }
}

__attribute__((noinline)) static void vm_op_setfield_gen_slow(VM &vm, Value obj, Str *name, Value val) {
    Root<Value> lp_obj(RootLocalTag{}, vm, obj), lp_val(RootLocalTag{}, vm, val);
    pyl_setattr(vm, obj, name, val);
}

__attribute__((noinline)) static int vm_op_call_list(VM &vm, Instruction inst, Instruction *pc) {
    Frame *ci = vm.co->ci;
    Value *base = ci->base;
    Proto *proto = ci->proto;
    uint32_t fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
    chk_def(vm, vm.co->vs.slots[fi]);
    Value lv = base[i_b(inst)];
    if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "*args argument must be a list");
    List *la = (List *)v_ptr(lv);
    if (__builtin_expect(vm.mon_any != 0, 0)) {
        Value arg0 = la->size ? la->items[0] : vm.mon->missing;
        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
        if (mon_call_event(vm, proto, off0, base[i_a(inst)], arg0)) {
            ci = vm.co->ci;
            base = ci->base;
            fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
        }
        la = (List *)v_ptr(base[i_b(inst)]);
    }
    Root<Dict> kwr(vm, VAL_NONE);
    if (i_c(inst) != 0 && base[i_c(inst) - 1] != VAL_NONE) {
        Value kv = base[i_c(inst) - 1];
        if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "**kwargs argument must be a dict");
        kwr.set(kv);
    }
    Handle<Dict> kw = kwr.handle();
    stack_grow(vm, vm.co, fi + la->size + 4);
    for (uint32_t i = 0; i < la->size; i++)
        vm.co->vs.slots[fi + 1 + i] = la->items[i];
    return precall(vm, fi, la->size, kw);
}

__attribute__((noinline)) static void vm_op_concat_generic(VM &vm, uint32_t a, uint32_t b0, uint32_t c0) {
    Root<Value> rvr(vm, vm.co->ci->base[b0]);
    for (uint32_t r = b0 + 1; r <= c0; r++) {
        rvr.set(pyl_arith(vm, OP_ADD, rvr.get(), vm.co->ci->base[r]));
    }
    vm.co->ci->base[a] = rvr.get();
}

[[noreturn]] __attribute__((noinline)) static void vm_op_raise(VM &vm, Instruction inst) {
    Value *base = vm.co->ci->base;
    Value v = base[i_a(inst)];
    chk_def(vm, v);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        if (!exc_is(vm, v, EXC_BASE))
            pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
        Root<Value> lp_v(RootLocalTag{}, vm, v);
        if (i_k(inst)) {
            Value cause = base[i_b(inst)];
            chk_def(vm, cause);
            Root<Value> lp_cause(RootLocalTag{}, vm, cause);
            if (!v_is_none(cause))
                exc_link(vm, v, "__cause__", cause);
            exc_link(vm, v, "__suppress_context__", VAL_TRUE);
        }
        pyl_throw(vm, v);
    }
    if (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
        Value cause = i_k(inst) ? base[i_b(inst)] : VAL_NONE;
        chk_def(vm, cause);
        Root<Value> lp_cause(RootLocalTag{}, vm, cause);
        Value exc_inst = pyl_call(vm, v, nullptr, 0);
        Root<Value> lp_exc(RootLocalTag{}, vm, exc_inst);
        if (!(v_is_ptr(exc_inst) && v_ptr(exc_inst)->tt == T_INSTANCE && exc_is(vm, exc_inst, EXC_BASE)))
            pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
        if (i_k(inst)) {
            if (!v_is_none(cause))
                exc_link(vm, exc_inst, "__cause__", cause);
            exc_link(vm, exc_inst, "__suppress_context__", VAL_TRUE);
        }
        pyl_throw(vm, exc_inst);
    }
    pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
}

__attribute__((noinline)) static bool
vm_handle_exception_landing(VM &vm, Frame *entry_ci, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                            uint32_t mon_cb0, uint32_t pause_depth0, bool do_land_roots,
                            Frame *&ci, Value *&base, Proto *&proto,
                            Instruction *&pc) {
    if (do_land_roots) {
        pyl_addr_root_land(vm, vm.co == entry_co ? addr_root_n0 : 0);
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        if (vm.co == entry_co)
            vm.co->roots_n = roots_n0;
        else if (vm.co)
            vm.co->roots_n = 0;
    }
    if (vm.gc.heap)
        vm.gc.heap->errors().clear();
    Value saved_err_v = vm.err;
    Root<Value> saved_err(RootLocalTag{}, vm, saved_err_v);
    bool handled = false;
    try {
        mon_raise_landing(vm);
        handled = unwind_find(vm, entry_ci, &ci, &base, &proto, &pc);
    } catch (...) {
        vm.err = saved_err_v;
        vm.err_pending = 1;
    }
    if (!handled) {
        while (vm.co && vm.co != entry_co && vm.co->inline_foriter) {
            Coroutine *cur = vm.co;
            Coroutine *caller = cur->prev;
            cur->inline_foriter = 0;
            cur->status = CO_DEAD;
            cur->prev = nullptr;
            co_finalize_dead(vm, cur);
            if (caller) {
                vm.co = caller;
                caller->status = CO_RUNNING;
                vm.last_exc = caller->saved_last_exc;
                caller->saved_last_exc = VAL_NONE;
            } else {
                break;
            }
        }
        if (vm.co == entry_co) {
            while (vm.co->ci != entry_ci && vm.co->ci != frame_stack_base(vm.co->fs)) {
                Frame *bad = vm.co->ci;
                if (vm.mon_frames)
                    mon_frame_pop_dead(vm, bad);
                close_upvals_from(vm, bad->base);
                vm.co->ci = bad->prev;
                if (vm.co->active_frames)
                    vm.co->active_frames--;
                vm.co->ci->next = nullptr;
                stack_shrink_top(vm.co, (uint32_t)(bad->func - vm.co->vs.slots));
                ci_free(vm, bad);
            }
            entry_co->roots_n = roots_n0;
        }
        vm.err_pending = 1;
        pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
        return false;
    }
    return true;
}

static bool vm_local_handler_covers(Proto *p, uint32_t fault) {
    if (!p || fault >= p->ncode)
        return false;
    for (int t = (int)p->ntry - 1; t >= 0; t--) {
        TryBlock *q = &p->tryb[t];
        if (fault >= q->start && fault < q->end)
            return true;
    }
    return false;
}

// 同帧 RAISE 快路径：当前帧有覆盖 fault 的 try 块时，直接在 VM 内完成落点状态迁移，
// 避免一次 C++ PylThrown 抛出/捕获展开（语义与 unwind_find 命中当前帧分支一致）。
static bool vm_try_land_same_frame(VM &vm, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                                   uint32_t mon_cb0, Value exc, uint32_t fault, Frame *&ci, Value *&base,
                                   Proto *&proto, Instruction *&pc, bool already_prepared = false) {
    ci = vm.co->ci;
    base = ci->base;
    proto = ci->proto;
    Proto *p = proto;
    if (!p || fault >= p->ncode)
        return false;
    TryBlock *tb = nullptr;
    for (int t = (int)p->ntry - 1; t >= 0; t--) {
        TryBlock *q = &p->tryb[t];
        if (fault >= q->start && fault < q->end) {
            tb = q;
            break;
        }
    }
    if (!tb)
        return false;
    const uint32_t handler = tb->handler;
    const uint8_t depth = tb->depth;
    if (!already_prepared) {
        vm.throw_count++;
        pyl_prepare_throw(vm, exc);
    }
    ci = vm.co->ci;
    base = ci->base;
    proto = ci->proto;
    p = proto;
    pyl_addr_root_land(vm, vm.co == entry_co ? addr_root_n0 : 0);
    if (vm.mon)
        vm.mon->in_cb_mask = mon_cb0;
    if (vm.co == entry_co)
        vm.co->roots_n = roots_n0;
    else
        vm.co->roots_n = 0;
    if (vm.gc.heap)
        vm.gc.heap->errors().clear();
    if (__builtin_expect(vm.co->open_upvals != nullptr, 0))
        close_upvals_from(vm, base + depth);
    stack_shrink_top(vm.co, ci->frame_top);
    for (uint32_t i = depth; i < p->maxstack; i++)
        base[i] = VAL_UNDEF;
    base[depth] = vm.err;
    if (vm.err != vm.mem_err)
        vm.last_exc = vm.err;
    if (p->lines && fault < p->ncode)
        tb_pending_push(vm, p, fault, true);
    if (v_is_ptr(vm.err) && v_ptr(vm.err)->tt == T_INSTANCE && vm.tb_frames_n > 0 && vm.err != vm.mem_err)
        tb_attach_frames(vm, vm.tb_frames, vm.tb_frames_n);
    tb_pending_clear(vm);
    vm.tb.len = 0;
    vm_clear_err_pending(vm);
    mon_exception_handled(vm, ci, handler);
    pc = p->code + handler;
    (void)proto;
    return true;
}

// VM 内建错误同帧快路径：仅在当前帧确有 try handler 时才构造异常，否则返回 false 走原 pyl_error 抛点。
static bool vm_local_raise_msg(VM &vm, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                               uint32_t mon_cb0, ExcKind kind, const char *msg, uint32_t fault, Frame *&ci,
                               Value *&base, Proto *&proto, Instruction *&pc) {
    ci->saved_pc = pc; // 同帧快路径可能构造异常/落点重入；统一刷新 saved_pc（调用方随后可能回退 pyl_error）
    if (!vm_local_handler_covers(ci->proto, fault))
        return false;
    Value exc = pyl_make_exc(vm, kind, msg);
    return vm_try_land_same_frame(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, exc, fault, ci, base, proto, pc);
}
static bool vm_local_raise_fmt(VM &vm, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                               uint32_t mon_cb0, ExcKind kind, uint32_t fault, Frame *&ci, Value *&base, Proto *&proto,
                               Instruction *&pc, const char *fmt, ...) {
    if (!vm_local_handler_covers(ci->proto, fault))
        return false;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    buf[n] = 0;
    return vm_local_raise_msg(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, kind, buf, fault, ci, base, proto, pc);
}

// VM 内建异常完整帧内展开：构造/准备异常后直接在 Coroutine::fs 帧链上查找落点，不经过 C++ throw。
// 返回 true 表示已落到某帧 handler（pc/ci/base/proto 已更新）；false 表示越过本 execute 边界，
// 调用方返回 ExecOutcome 错误态（由外层 pyl_call/pyl_call_status 决定是否跨 native 边界重抛）。
static bool vm_raise_in_vm_exc(VM &vm, Value exc, Frame *&ci, Value *&base, Proto *&proto, Instruction *&pc,
                               Frame *entry_ci, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                               uint32_t mon_cb0, uint32_t pause_depth0) {
    ci->saved_pc = pc;
    vm.throw_count++;
    pyl_prepare_throw(vm, exc);
    return vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, pause_depth0, true,
                                       ci, base, proto, pc);
}
static bool vm_raise_in_vm_msg(VM &vm, ExcKind kind, const char *msg, Frame *&ci, Value *&base, Proto *&proto,
                               Instruction *&pc, Frame *entry_ci, Coroutine *entry_co, uint32_t roots_n0,
                               uint32_t addr_root_n0, uint32_t mon_cb0, uint32_t pause_depth0) {
    ci->saved_pc = pc;
    Value exc = pyl_make_exc(vm, kind, msg);
    return vm_raise_in_vm_exc(vm, exc, ci, base, proto, pc, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0,
                              pause_depth0);
}
// 原生调用返回/抛错后统一落点：先试当前帧同帧快路径，否则走完整回溯；异常已由 pyl_throw/pyl_error_soft prepare。
static bool vm_land_current_error(VM &vm, Frame *entry_ci, Coroutine *entry_co, uint32_t roots_n0,
                                  uint32_t addr_root_n0, uint32_t mon_cb0, uint32_t pause_depth0, Frame *&ci,
                                  Value *&base, Proto *&proto, Instruction *&pc) {
    Frame *orig_ci = ci;
    ci = vm.co->ci;
    base = ci->base;
    proto = ci->proto;
    if (!proto || !proto->code)
        return false;
    if (ci == orig_ci && pc > proto->code && pc <= proto->code + proto->ncode) {
        uint32_t fault = (uint32_t)(pc - 1 - proto->code);
    if (vm_try_land_same_frame(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, vm.err, fault, ci, base, proto, pc,
                               true))
        return true;
    }
    return vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, pause_depth0, true,
                                       ci, base, proto, pc);
}

__attribute__((noinline)) static int vm_op_tailcall(VM &vm, Instruction inst, Instruction *pc) {
    // 畸形字节码：B=0 会让 nargs-1 无符号下溢（审计-11 L2）
    if (i_b(inst) == 0)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: TAILCALL with zero argument count");
    Frame *ci = vm.co->ci;
    Value *base = ci->base;
    Proto *proto = ci->proto;
    // 调试：TAILCALL 同样按 CALL 事件分发
    if (__builtin_expect(vm.mon_any != 0, 0)) {
        uint32_t fi0 = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
        uint32_t n0 = (uint32_t)i_b(inst) - 1;
        Value arg0 = vm.mon->missing;
        uint32_t start = 1;
        if (i_k(inst) && vm.co->vs.slots[fi0 + 1] == VAL_NOSELF)
            start = 2;
        if (n0 >= start)
            arg0 = vm.co->vs.slots[fi0 + start];
        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
        if (mon_call_event(vm, proto, off0, vm.co->vs.slots[fi0], arg0)) {
            ci = vm.co->ci;
            base = ci->base;
            proto = ci->proto;
        }
    }
    uint32_t fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
    uint32_t nargs = (uint32_t)i_b(inst) - 1;
    if (nargs > 0 && i_k(inst) && vm.co->vs.slots[fi + 1] == VAL_NOSELF) {
        memmove(vm.co->vs.slots + fi + 1, vm.co->vs.slots + fi + 2, (size_t)(nargs - 1) * sizeof(Value));
        nargs -= 1;
    }
    Value fv = vm.co->vs.slots[fi];
    chk_def(vm, fv);
    Root<Dict> kwr(vm, VAL_NONE);
    if (i_c(inst) != 0 && base[i_c(inst) - 1] != VAL_NONE) {
        Value kv = base[i_c(inst) - 1];
        if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_DICT))
            pyl_error(vm, EXC_RUNTIME, "TAILCALL kw expects dict");
        kwr.set(kv);
    }
    Handle<Dict> kw = kwr.handle();
    Coroutine *co = vm.co;
    for (int gd = 0; gd < 4 && v_is_ptr(fv) && v_ptr(fv)->tt == T_BOUND; gd++) {
        Bound *b = (Bound *)v_ptr(fv);
        stack_grow(vm, co, fi + nargs + 3 + 64);
        base = co->ci->base;
        if (co->vs.top < fi + nargs + 3)
            stack_raise_top(co, fi + nargs + 3, fi + nargs + 2);
        memmove(co->vs.slots + fi + 2, co->vs.slots + fi + 1, nargs * sizeof(Value));
        co->vs.slots[fi + 1] = b->self;
        co->vs.slots[fi] = b->func;
        fv = b->func;
        nargs += 1;
    }
    if (!v_is_ptr(fv))
        pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, fv));
    GCObject *fo = v_ptr(fv);
    if (fo->tt == T_NATIVE) {
        stack_grow(vm, co, fi + nargs + 2 + 64);
        stack_raise_top(co, fi + nargs + 2, fi + 1 + nargs);
        uint32_t roots0 = co->roots_n;
        Value nr;
        if (__builtin_expect(vm.mon != nullptr && vm.mon->profile_c_active != 0, 0)) {
            uint32_t coff = 0;
            if (proto && proto->code && pc > proto->code)
                coff = (uint32_t)(pc - proto->code) - 1;
            nr = mon_native_call(vm, (Native *)fo, fi + 1, (int)nargs, kw, fv, proto, coff);
        } else {
            nr = pyl_native_fast_invoke(vm, (Native *)fo, fi + 1, (int)nargs, kw);
        }
        co->roots_n = roots0;
        if (__builtin_expect(vm.err_pending, 0))
            throw PylThrown{};
        co->vs.slots[fi] = nr;
        if (co->vs.top > co->ci->frame_top)
            stack_shrink_top(co, co->ci->frame_top);
        gc_safepoint_blocked(vm);
        return 0;
    }
    if (fo->tt == T_FUNCTION && !((((Function *)fo)->p->flags) & PF_GENERATOR)) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
            int mrc = precall(vm, fi, nargs, kw);
            if (__builtin_expect(vm.err_pending, 0))
                throw PylThrown{};
            if (mrc == PRE_PY_FRAME)
                return 1;
            gc_safepoint_blocked(vm);
            return 0;
        }
        if (!ci_init_ret(ci)) {
            Function *fn = (Function *)fo;
            Proto *p = fn->p;
            if (__builtin_expect(vm.mon_any != 0, 0)) {
                mon_frame_pop(vm, ci);
                uint64_t dbg0 = 0;
                memcpy(&ci->last_line, &dbg0, sizeof dbg0);
            }
            close_upvals_from(vm, base);
            uint32_t base_off = (uint32_t)(base - co->vs.slots);
            uint32_t caller_fi = base_off - 1;
            Root<Value> saved_caller_fn(vm, co->vs.slots[caller_fi]);
            {
                uint32_t old_end = fi + 1 + nargs;
                memmove(co->vs.slots + caller_fi, co->vs.slots + fi, (size_t)(1 + nargs) * sizeof(Value));
                uint32_t new_end = caller_fi + 1 + nargs;
                for (uint32_t i = base_off; i < old_end; i++)
                    if (i >= new_end)
                        co->vs.slots[i] = VAL_NONE;
                fi = caller_fi;
            }
            stack_grow(vm, co, fi + 1 + p->maxstack);
            Proto *caller_proto = ci->proto;
            Instruction *caller_saved_pc = ci->saved_pc;
            uint32_t caller_frame_top = ci->frame_top;
            ci->proto = p;
            ci->base = co->vs.slots + fi + 1;
            ci->saved_pc = p->code;
            ci->frame_top = fi + 1 + p->maxstack;
            {
                uint32_t args_end = fi + 1 + nargs;
                uint32_t shrink_to = args_end > ci->frame_top ? args_end : ci->frame_top;
                if (shrink_to < co->vs.top)
                    stack_shrink_top(co, shrink_to);
            }
            stack_raise_top(co, ci->frame_top, fi + 1 + nargs);
            for (uint32_t i = fi + 1 + nargs; i < ci->frame_top; i++)
                co->vs.slots[i] = VAL_UNDEF;
            try {
                bind_args(vm, fi, fn, nargs, kw);
            } catch (...) {
                co->vs.slots[caller_fi] = saved_caller_fn.get();
                ci->proto = caller_proto;
                ci->saved_pc = caller_saved_pc;
                ci->frame_top = caller_frame_top;
                if (co->vs.top < caller_frame_top)
                    stack_raise_top(co, caller_frame_top, co->vs.top);
                throw;
            }
            gc_safepoint_blocked(vm);
            return 1;
        }
    }
    {
        Value r;
        if (fo->tt == T_FUNCTION && ((((Function *)fo)->p->flags) & PF_GENERATOR)) {
            List *la = pyl_new_list_tmp(vm);
            for (uint32_t i = 0; i < nargs; i++)
                list_push(vm, la, co->vs.slots[fi + 1 + i]);
            Coroutine *g = pyl_new_coroutine_tmp(vm, fv, ::pyl::root_arg<List>(vm, la));
            g->asyncgen = (((Function *)fo)->p->flags & PF_ASYNCGEN) ? 1 : 0;
            g->stackless = 1; // 普通生成器/async 协程：无 FiberContext 快速路径
            if (kw) {
                stack_grow(vm, g, la->size + 3);
                for (uint32_t i = 0; i <= la->size; i++)
                    g->vs.slots[i] = VAL_NONE;
                g->vs.slots[1 + la->size] = kw.value();
                gc_barrier(vm, (GCObject *)g, kw.value());
                stack_raise_top(g, 2 + la->size, 2 + la->size);
            }
            r = v_ptrv(g);
        } else {
            r = pyl_call_kw(vm, fv, co->vs.slots + fi + 1, nargs, kw);
        }
        co->vs.slots[fi] = r;
        gc_safepoint_blocked(vm);
        return 0;
    }
}

__attribute__((noinline, noreturn)) static void vm_throw_init_ret_error(VM &vm, Value self, Value result) {
    const char *tn = "?";
    if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
        Type *st = ((Instance *)v_ptr(self))->type;
        if (st && st->name)
            tn = st->name->data;
    }
    pyl_error(vm, EXC_TYPE, "%s() should return None, not '%s'", tn, pyl_type_name(vm, result));
}

// UNPACK_SEQUENCE：目标连续寄存器 [dst, dst+n)；exact tuple/list 直拷，其余走通用迭代。
static void vm_unpack_sequence(VM &vm, Value src, uint32_t n, uint32_t dst) {
    if (v_is_ptr(src)) {
        GCObject *o = v_ptr(src);
        if (o->tt == T_TUPLE) {
            Tuple *t = (Tuple *)o;
            if (t->len != n) {
                if (t->len > n)
                    pyl_error(vm, EXC_VALUE, "too many values to unpack (expected %lld)", (long long)n);
                pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected %lld, got %u)", (long long)n,
                          (unsigned)t->len);
            }
            Value *base = vm.co->ci->base;
            for (uint32_t i = 0; i < n; i++)
                base[dst + i] = t->items[i];
            return;
        }
        if (o->tt == T_LIST) {
            List *l = (List *)o;
            if (l->size != n) {
                if (l->size > n)
                    pyl_error(vm, EXC_VALUE, "too many values to unpack (expected %lld)", (long long)n);
                pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected %lld, got %u)", (long long)n,
                          (unsigned)l->size);
            }
            Value *base = vm.co->ci->base;
            for (uint32_t i = 0; i < n; i++)
                base[dst + i] = l->items[i];
            return;
        }
    }
    Root<Value> psrc(vm, src);
    IterGuard ig(vm, psrc.get());
    Value out = VAL_NONE;
    uint32_t got = 0;
    while (got < n) {
        if (!ig.next(&out))
            pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected %lld, got %u)", (long long)n,
                      (unsigned)got);
        Value *base = vm.co->ci->base;
        base[dst + got] = out;
        got++;
    }
    if (ig.next(&out))
        pyl_error(vm, EXC_VALUE, "too many values to unpack (expected %lld)", (long long)n);
}

// UNPACK_EX：输出布局 [head(before) | mid_list | tail(after)] 到 [dst, dst+before+1+after)。
static void vm_unpack_ex(VM &vm, Value src, uint32_t before, uint32_t after, uint32_t dst) {
    const uint32_t minlen = before + after;
    if (v_is_ptr(src)) {
        GCObject *o = v_ptr(src);
        if (o->tt == T_TUPLE || o->tt == T_LIST) {
            uint32_t got = o->tt == T_TUPLE ? ((Tuple *)o)->len : ((List *)o)->size;
            if (got < minlen)
                pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected at least %lld, got %u)",
                          (long long)minlen, (unsigned)got);
            uint32_t mid_n = got - minlen;
            Root<Value> psrc(vm, src);
            Root<List> pmid(vm, pyl_new_list_n(vm, mid_n));
            {
                NoGCGuard ng(vm);
                Value sv = psrc.get();
                GCObject *so = v_ptr(sv);
                const Value *items = so->tt == T_TUPLE ? ((Tuple *)so)->items : ((List *)so)->items;
                List *mp = pmid.raw(ng);
                Value *base = vm.co->ci->base;
                for (uint32_t i = 0; i < before; i++)
                    base[dst + i] = items[i];
                for (uint32_t j = 0; j < mid_n; j++) {
                    mp->items[j] = items[before + j];
                    gc_barrier_chunk(vm, (GCObject *)mp, j >> 6, mp->items[j]);
                }
                mp->size = mid_n;
                base[dst + before] = pmid.value();
                for (uint32_t j = 0; j < after; j++)
                    base[dst + before + 1 + j] = items[got - after + j];
            }
            return;
        }
    }
    Root<List> l(vm, pyl_new_list(vm));
    {
        Root<Value> psrc(vm, src);
        IterGuard ig(vm, psrc.get());
        Value out;
        while (true) {
            if (!ig.next(&out))
                break;
            list_push(vm, l, out);
        }
    }
    uint32_t total = l->size;
    if (total < minlen)
        pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected at least %lld, got %u)", (long long)minlen,
                  (unsigned)total);
    uint32_t mid_n = total - minlen;
    Root<List> mid(vm, pyl_new_list_n(vm, mid_n));
    {
        NoGCGuard ng(vm);
        List *lp = l.raw(ng);
        List *mp = mid.raw(ng);
        Value *base = vm.co->ci->base;
        for (uint32_t i = 0; i < before; i++)
            base[dst + i] = lp->items[i];
        for (uint32_t j = 0; j < mid_n; j++) {
            mp->items[j] = lp->items[before + j];
            gc_barrier_chunk(vm, (GCObject *)mp, j >> 6, mp->items[j]);
        }
        mp->size = mid_n;
        base[dst + before] = mid.value();
        for (uint32_t j = 0; j < after; j++)
            base[dst + before + 1 + j] = lp->items[total - after + j];
    }
}

// 快速内层迭代：支持 list/tuple/bytes/bytearray/range（range 仅当下一值可装 int48）。
// 返回 1=产出、0=耗尽、-1=需回退通用 pyl_iternext（不改变迭代器状态）。
static inline int vm_fast_iter_next(Value itv, Value *out) {
    if (!v_is_ptr(itv) || v_ptr(itv)->tt != T_ITER)
        return -1;
    Iter *it = (Iter *)v_ptr(itv);
    if (!v_is_ptr(it->src))
        return -1;
    GCObject *src = v_ptr(it->src);
    switch (src->tt) {
    case T_LIST: {
        List *l = (List *)src;
        if (it->pos >= (int64_t)l->size)
            return 0;
        *out = l->items[it->pos++];
        return 1;
    }
    case T_TUPLE: {
        Tuple *t = (Tuple *)src;
        if (it->pos >= (int64_t)t->len)
            return 0;
        *out = t->items[it->pos++];
        return 1;
    }
    case T_BYTES: {
        Bytes *b = (Bytes *)src;
        if (it->pos >= (int64_t)b->len)
            return 0;
        *out = v_int48((uint8_t)b->data[it->pos++]);
        return 1;
    }
    case T_BYTEARRAY: {
        ByteArray *ba = (ByteArray *)src;
        if (it->pos >= (int64_t)ba->size || !ba->data)
            return 0;
        *out = v_int48(ba->data[it->pos++]);
        return 1;
    }
    case T_RANGE: {
        Range *r = (Range *)src;
        __int128 v = (__int128)r->start + (__int128)it->pos * (__int128)r->step;
        bool done = r->step > 0 ? v >= (__int128)r->stop : v <= (__int128)r->stop;
        if (done)
            return 0;
        int64_t iv = (int64_t)v;
        if (!i_fits48(iv))
            return -1;
        it->pos += 1;
        *out = v_int48(iv);
        return 1;
    }
    default:
        return -1;
    }
}
static inline bool vm_iter_fast_supported(Value itv, int32_t max_steps = 1) {
    if (!v_is_ptr(itv) || v_ptr(itv)->tt != T_ITER)
        return false;
    Iter *it = (Iter *)v_ptr(itv);
    if (!v_is_ptr(it->src))
        return false;
    GCObject *src = v_ptr(it->src);
    switch (src->tt) {
    case T_LIST:
    case T_TUPLE:
    case T_BYTES:
    case T_BYTEARRAY:
        return true;
    case T_RANGE: {
        Range *r = (Range *)src;
        for (int32_t s = 0; s < max_steps; s++) {
            __int128 v = (__int128)r->start + (__int128)(it->pos + s) * (__int128)r->step;
            bool done = r->step > 0 ? v >= (__int128)r->stop : v <= (__int128)r->stop;
            if (done)
                break;
            if (!i_fits48((int64_t)v))
                return false;
        }
        return true;
    }
    default:
        return false;
    }
}

// 迭代器类型 → 可特化 FORITER/FORLOOP 变体（OP_COUNT=不特化）。
// OP_FORITER_SPEC 的子类型经 *sub_out 返回（0=ENUM, 1=ZIP, 2=REVERSED）。
static constexpr uint8_t FIS_ENUM = 0, FIS_ZIP = 1, FIS_REVERSED = 2;
static inline Op vm_iter_spec_op(Value itv, uint8_t *sub_out = nullptr) {
    if (sub_out)
        *sub_out = 0;
    if (!v_is_ptr(itv))
        return OP_COUNT;
    GCObject *io = v_ptr(itv);
    if (io->tt == T_ITER) {
        Iter *ii = (Iter *)io;
        if (!v_is_ptr(ii->src))
            return OP_COUNT;
        GCObject *so = v_ptr(ii->src);
        if (so->tt == T_DICT)
            return OP_FORITER_DICT;
        if (so->tt == T_DICTVIEW) {
            uint8_t vk = ((DictView *)so)->kind;
            return vk == 0 ? OP_FORITER_DICT_KEYS : vk == 1 ? OP_FORITER_DICT_VALUES : OP_FORITER_DICT_ITEMS;
        }
        if (so->tt == T_RANGE)
            return OP_FORITER_RANGE;
        return OP_COUNT;
    }
    if (io->tt == T_NATITER) {
        NatIter *ni = (NatIter *)io;
        if (ni->kind == 5 && ni->n == 1) {
            if (sub_out)
                *sub_out = FIS_ENUM;
            return OP_FORITER_SPEC;
        }
        if (ni->kind == 3 && ni->strict == 0 && ni->n >= 1 && ni->n <= 8) {
            if (sub_out)
                *sub_out = FIS_ZIP;
            return OP_FORITER_SPEC;
        }
        if (ni->kind == 6) {
            if (sub_out)
                *sub_out = FIS_REVERSED;
            return OP_FORITER_SPEC;
        }
    }
    return OP_COUNT;
}

// FORITER/FORLOOP 泛型步进（quickened 变体失配时的共享回落；allow_quicken=false 防止回落中再次特化）。
// 返回 1 = green 抢占需返回 ExecOutcome{VAL_NONE,1}；0 = 调用方 VM_BREAK() 分派当前 pc。
static int vm_foriter_step_generic(VM &vm, Proto *proto, Instruction inst, Instruction *&pc, Value *&base,
                                   bool allow_quicken) {
    Frame *ci = vm.co->ci;
    Value out;
    uint32_t _b = i_b(inst);
    {
        Value itv = base[i_a(inst)];
        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
            Iter *it = (Iter *)v_ptr(itv);
            if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_RANGE) {
                Range *r = (Range *)v_ptr(it->src);
                __int128 v = (__int128)r->start + (__int128)it->pos * (__int128)r->step;
                bool done = r->step > 0 ? v >= (__int128)r->stop : v <= (__int128)r->stop;
                if (!done) {
                    int64_t iv = (int64_t)v;
                    if (i_fits48(iv)) {
                        base[_b] = v_int48(iv);
                    } else {
                        vm.co->ci->base[_b] = pyl_int(vm, iv);
                    }
                    it->pos += 1;
                    if (allow_quicken)
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORITER_RANGE, 0);
                    if (__builtin_expect(vm.mon_active != 0, 0)) {
                        mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                         (uint32_t)(pc + 1 - proto->code), false);
                        pc += 1;
                        if (__builtin_expect(gc_backedge_due(vm), 0)) {
                            gc_safepoint_blocked(vm);
                            if (pyl_green_preempt_take(vm, pc, ci))
                                return 1;
                        }
                        return 0;
                    }
                    pc += 1;
                    if (__builtin_expect(gc_backedge_due(vm), 0)) {
                        gc_safepoint_blocked(vm);
                        if (pyl_green_preempt_take(vm, pc, ci))
                            return 1;
                    }
                    return 0;
                }
            } else if (v_is_ptr(it->src)) {
                GCObject *src = v_ptr(it->src);
                Value ev;
                bool have = false;
                Op qop = OP_COUNT;
                if (src->tt == T_LIST || src->tt == T_TUPLE) {
                    int64_t pos = it->pos;
                    if (src->tt == T_LIST) {
                        List *l = (List *)src;
                        if (pos < (int64_t)l->size) {
                            ev = l->items[pos];
                            have = true;
                        }
                        qop = OP_FORITER_LIST;
                    } else {
                        Tuple *t = (Tuple *)src;
                        if (pos < (int64_t)t->len) {
                            ev = t->items[pos];
                            have = true;
                        }
                        qop = OP_FORITER_TUPLE;
                    }
                } else if (src->tt == T_BYTES) { // 逐字节产 int48，免 pyl_iternext 分派
                    Bytes *b = (Bytes *)src;
                    if (it->pos < (int64_t)b->len) {
                        ev = v_int48((uint8_t)b->data[it->pos]);
                        have = true;
                    }
                    qop = OP_FORITER_BYTES;
                } else if (src->tt == T_BYTEARRAY) { // 可变：每步按当前 size/data（初值取现值）
                    ByteArray *ba = (ByteArray *)src;
                    if (it->pos < (int64_t)ba->size && ba->data) {
                        ev = v_int48(ba->data[it->pos]);
                        have = true;
                    }
                    qop = OP_FORITER_BYTEARRAY;
                } else if (src->tt == T_STR && (src->marked & mm::OBJ_ASCII)) { // 纯 ASCII 串：直取 small_char_strs 单例
                    Str *s = (Str *)src;
                    if (it->pos < (int64_t)s->len) {
                        uint8_t ch = (uint8_t)s->data[it->pos];
                        Str *cs = vm.small_char_strs[ch];
                        if (!cs) {
                            cs = pyl_str_new(vm, (const char *)&ch, 1, false);
                            it = (Iter *)v_ptr(vm.co->ci->base[i_a(inst)]);
                            base = vm.co->ci->base;
                        }
                        ev = v_ptrv(cs);
                        have = true;
                    }
                    qop = OP_FORITER_STR;
                }
                if (have) {
                    it->pos += 1;
                    base[_b] = ev;
                    if (allow_quicken)
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, qop, 0);
                    if (__builtin_expect(vm.mon_active != 0, 0)) {
                        mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                         (uint32_t)(pc + 1 - proto->code), false);
                    }
                    pc += 1;
                    if (__builtin_expect(gc_backedge_due(vm), 0)) {
                        gc_safepoint_blocked(vm);
                        if (pyl_green_preempt_take(vm, pc, ci))
                            return 1;
                    }
                    return 0;
                }
            }
        }
    }
    if (pyl_iternext(vm, base[i_a(inst)], &out, _b)) {
        if (allow_quicken) {
            Value *nb = vm.co->ci->base;
            uint8_t sub = 0;
            Op qop = vm_iter_spec_op(nb[i_a(inst)], &sub);
            if (qop != OP_COUNT)
                quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, qop, 0,
                            qop == OP_FORITER_SPEC ? (int)sub : -1);
        }
        if (__builtin_expect(vm.mon_active != 0, 0))
            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                             (uint32_t)(pc + 1 - proto->code), false);
        pc += 1;
    } else if (__builtin_expect(vm.mon_active != 0, 0)) {
        mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
    }
    return 0;
}

static int vm_forloop_step_generic(VM &vm, Proto *proto, Instruction inst, Instruction *&pc, Value *&base,
                                   bool allow_quicken) {
    Frame *ci = vm.co->ci;
    uint32_t _a = i_a(inst), _b = i_b(inst);
    Value itv = base[_a];
    if (v_is_int(itv) || (v_is_ptr(itv) && v_ptr(itv)->tt == T_INT64)) {
        Value stopv = base[_a + 1], stepv = base[_a + 2];
        if (v_is_int(itv) && v_is_int(stopv) && v_is_int(stepv)) {
            int64_t cur = v_int(itv), stop = v_int(stopv), step = v_int(stepv);
            if (step > 0 ? cur >= stop : cur <= stop) {
                if (__builtin_expect(vm.mon_active != 0, 0)) {
                    mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                    base = vm.co->ci->base;
                }
                return 0;
            }
            base[_b] = itv;
            int64_t niv = cur + step;
            if (i_fits48(niv)) {
                base[_a] = v_int48(niv);
                if (allow_quicken)
                    quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORLOOP_II, 0);
            } else {
                vm.co->ci->base[_a] = pyl_int(vm, niv);
            }
            if (__builtin_expect(vm.mon_active != 0, 0)) {
                mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                 (uint32_t)(pc + 1 - proto->code), false);
            }
            pc += 1;
            if (__builtin_expect(gc_backedge_due(vm), 0)) {
                gc_safepoint_blocked(vm);
                if (pyl_green_preempt_take(vm, pc, ci))
                    return 1;
            }
            return 0;
        }
        int64_t cur, stop, step;
        if (v_as_int64(vm, itv, &cur) && v_as_int64(vm, base[_a + 1], &stop) &&
            v_as_int64(vm, base[_a + 2], &step)) {
            if (step > 0 ? cur >= stop : cur <= stop) {
                if (__builtin_expect(vm.mon_active != 0, 0)) {
                    mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                    base = vm.co->ci->base;
                }
                return 0;
            }
            vm.co->ci->base[_b] = itv;
            __int128 nc = (__int128)cur + (__int128)step;
            if (step > 0 ? nc >= (__int128)stop : nc <= (__int128)stop) {
                vm.co->ci->base[_a] = vm.co->ci->base[_a + 1];
            } else {
                int64_t niv = (int64_t)nc;
                vm.co->ci->base[_a] = i_fits48(niv) ? v_int48(niv) : pyl_int(vm, niv);
            }
            if (__builtin_expect(vm.mon_active != 0, 0)) {
                mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                 (uint32_t)(pc + 1 - proto->code), false);
            }
            pc += 1;
            if (__builtin_expect(gc_backedge_due(vm), 0)) {
                gc_safepoint_blocked(vm);
                if (pyl_green_preempt_take(vm, pc, ci))
                    return 1;
            }
            return 0;
        }
        if (__builtin_expect(vm.mon_active != 0, 0)) {
            mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
            base = vm.co->ci->base;
        }
        return 0;
    }
    if (v_is_ptr(itv)) {
        GCObject *io = v_ptr(itv);
        if (io->tt == T_ITER) {
            Iter *it = (Iter *)io;
            if (v_is_ptr(it->src)) {
                GCObject *src = v_ptr(it->src);
                if (src->tt == T_LIST || src->tt == T_TUPLE) {
                    Value ev;
                    int64_t n = 0, pos = it->pos;
                    bool have = false;
                    if (src->tt == T_LIST) {
                        List *l = (List *)src;
                        n = (int64_t)l->size;
                        if (pos < n) {
                            ev = l->items[pos];
                            have = true;
                        }
                    } else {
                        Tuple *t = (Tuple *)src;
                        n = (int64_t)t->len;
                        if (pos < n) {
                            ev = t->items[pos];
                            have = true;
                        }
                    }
                    if (have) {
                        it->pos = pos + 1;
                        base[_b] = ev;
                        if (allow_quicken)
                            quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst,
                                        src->tt == T_LIST ? OP_FORLOOP_LIST : OP_FORLOOP_TUPLE, 0);
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false);
                        }
                        pc += 1;
                        if (__builtin_expect(gc_backedge_due(vm), 0)) {
                            gc_safepoint_blocked(vm);
                            if (pyl_green_preempt_take(vm, pc, ci))
                                return 1;
                        }
                        return 0;
                    }
                }
            }
        }
    }
    Value out = VAL_NONE;
    if (pyl_iternext(vm, itv, &out, _b)) {
        if (allow_quicken) {
            Value *nb = vm.co->ci->base;
            uint8_t sub = 0;
            Op qop = vm_iter_spec_op(nb[i_a(inst)], &sub);
            if (qop != OP_COUNT)
                quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code),
                            (Instruction)(inst | (1u << 15)), qop, 0,
                            qop == OP_FORITER_SPEC ? (int)sub : -1); // k=1：FORLOOP 特化（deopt 回 FORLOOP）
        }
        if (__builtin_expect(vm.mon_active != 0, 0))
            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                             (uint32_t)(pc + 1 - proto->code), false);
        pc += 1;
    } else if (__builtin_expect(vm.mon_active != 0, 0)) {
        mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
    }
    return 0;
}

static PYL_MM_NOINLINE __attribute__((cold)) int vm_call_kw_many(VM &vm, uint32_t fi, Function *fn, uint32_t npos,
                                                                 uint32_t C, uint32_t nkwp) {
    RootScope kwscope(vm);
    for (uint32_t i = 0; i < nkwp; i++) {
        kwscope.pin(vm.co->vs.slots[fi + 1 + C + 2 * i]);
        kwscope.pin(vm.co->vs.slots[fi + 2 + C + 2 * i]);
    }
    fn = (Function *)v_ptr(vm.co->vs.slots[fi]);
    return push_pyframe_kwroots(vm, fi, fn, npos, kwscope.wm, nkwp, false);
}

// 2026-12-26 内联 continuation：把帧压在 caller frame_top 之上，RETURN 写回 ret_slot。
// 调用方负责 SAVE_PC()；成功返回新帧，调用方更新 ci/base/proto/pc 后 DISPATCH_NEXT。
static Frame *vm_push_cont(VM &vm, Function *fn, const uint32_t *arg_slots, uint32_t nargs, uint32_t ret_slot) {
    Coroutine *co = vm.co;
    Proto *p = fn->p;
    check_frame_push_depth(vm, co, "vm_push_cont");
    Frame *cur = co->ci;
    uint32_t fi = co->vs.top < cur->frame_top ? cur->frame_top : co->vs.top;
    stack_grow(vm, co, fi + 2 + nargs + p->maxstack);
    Value *slots = co->vs.slots;
    slots[fi] = v_ptrv(fn);
    for (uint32_t i = 0; i < nargs; i++)
        slots[fi + 1 + i] = slots[arg_slots[i]];
    Frame *nci = frame_stack_push_fast(vm, co->fs);
    nci->func = slots + fi;
    nci->base = slots + fi + 1;
    nci->func_slot = fi;
    nci->base_slot = fi + 1;
    nci->proto = p;
    nci->saved_pc = p->code;
    nci->next = nullptr;
    nci->prev = co->ci;
    co->ci->next = nci;
    co->ci = nci;
    co->active_frames++;
    nci->frame_top = fi + 1 + p->maxstack;
    nci->entry_top = fi;
    nci->last_line = 0;
    nci->mon_id = 0;
    nci->init_self = VAL_NONE;
    nci->ret_slot = ret_slot;
    nci->flags = 0;
    nci->ret_active = 1;
    for (uint32_t i = fi + 1 + nargs; i < nci->frame_top; i++)
        slots[i] = VAL_UNDEF;
    if (nci->frame_top > co->vs.top) {
        co->vs.top = nci->frame_top;
        if (nci->frame_top > co->vs.dead_wm)
            co->vs.dead_wm = nci->frame_top;
    }
    return nci;
}

// FORITER/FORLOOP 共享快路径：自定义 __next__ 内联续体帧 或 无栈生成器内联恢复。
// 返回：1 = 已切换帧（调用方直接 DISPATCH_NEXT），2 = green 抢占（返回 ExecOutcome{VAL_NONE,1}），0 = 回落通用路径。
static inline int vm_foriter_try_fast(VM &vm, Instruction inst, Frame *&ci, Value *&base, Proto *&proto,
                                      Instruction *&pc) {
    if (__builtin_expect(vm.mon_any != 0, 0))
        return 0;
    Value itv = base[i_a(inst)];
    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_INSTANCE) {
        Type *it = ((Instance *)v_ptr(itv))->type;
        Value nextf = type_dunder_get(vm, it, &Type::d_next, TD_NEXT, RID_NEXT);
        base = vm.co->ci->base;
        if (v_is_ptr(nextf) && v_ptr(nextf)->tt == T_FUNCTION) {
            Function *nf = (Function *)v_ptr(nextf);
            Proto *np = nf->p;
            Coroutine *co = vm.co;
            if (!(np->flags & PF_GENERATOR) && np->numparams == 1 && !np->is_vararg && !np->has_kwargs &&
                np->nkwonly == 0 && co->active_frames < PYL_MAX_FRAME_DEPTH &&
                (!vm.fiber_limits.max_frame_stack || co->active_frames < vm.fiber_limits.max_frame_stack)) {
                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                    ci->saved_pc = pc;
                    gc_safepoint_blocked(vm);
                    if (pyl_green_preempt_take(vm, pc, ci))
                        return 2;
                    ci = vm.co->ci;
                    base = ci->base;
                    itv = base[i_a(inst)];
                    if (!v_is_ptr(itv) || v_ptr(itv)->tt != T_INSTANCE)
                        return 0;
                    nextf = type_dunder_get(vm, ((Instance *)v_ptr(itv))->type, &Type::d_next, TD_NEXT, RID_NEXT);
                    base = vm.co->ci->base;
                    if (!v_is_ptr(nextf) || v_ptr(nextf)->tt != T_FUNCTION)
                        return 0;
                    nf = (Function *)v_ptr(nextf);
                    np = nf->p;
                    co = vm.co;
                    if ((np->flags & PF_GENERATOR) || np->numparams != 1 || np->is_vararg || np->has_kwargs ||
                        np->nkwonly != 0 || co->active_frames >= PYL_MAX_FRAME_DEPTH ||
                        (vm.fiber_limits.max_frame_stack && co->active_frames >= vm.fiber_limits.max_frame_stack))
                        return 0;
                }
                ci->saved_pc = pc;
                uint32_t ab = (uint32_t)(base - vm.co->vs.slots);
                uint32_t ai[1] = {ab + (uint32_t)i_a(inst)};
                Frame *nci = vm_push_cont(vm, nf, ai, 1, ab + (uint32_t)i_b(inst));
                ci_set_foriter_next(nci);
                ci = nci;
                base = nci->base;
                proto = nci->proto;
                pc = proto->code;
                return 1;
            }
        }
    } else if (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE) {
        Coroutine *g = (Coroutine *)v_ptr(itv);
        if (g->stackless && !g->asyncgen && g->status == CO_SUSPENDED && !g->green_mode && !g->err_flag &&
            g->gen_func == VAL_NONE && g->ci && g->ci != frame_stack_base(g->fs)) {
            if (__builtin_expect(gc_backedge_due(vm), 0)) {
                ci->saved_pc = pc;
                gc_safepoint_blocked(vm);
                if (pyl_green_preempt_take(vm, pc, ci))
                    return 2;
                ci = vm.co->ci;
                base = ci->base;
                itv = base[i_a(inst)];
                g = (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE) ? (Coroutine *)v_ptr(itv) : nullptr;
            }
            if (g && g->stackless && !g->asyncgen && g->status == CO_SUSPENDED && !g->green_mode && !g->err_flag &&
                g->gen_func == VAL_NONE && g->ci && g->ci != frame_stack_base(g->fs)) {
                Coroutine *caller = vm.co;
                caller->ci = ci;
                ci->saved_pc = pc;
                caller->pc = pc;
                caller->status = CO_NORMAL;
                caller->saved_last_exc = vm.last_exc;
                if (caller != &vm.main_co)
                    gc_barrier(vm, (GCObject *)caller, caller->saved_last_exc);
                vm.last_exc = g->saved_last_exc;
                g->prev = caller;
                g->status = CO_RUNNING;
                g->may_young = 1;
                g->resume_arg = VAL_NONE;
                g->inline_foriter = 1;
                g->inline_ret_slot = (uint32_t)(base - caller->vs.slots) + i_b(inst);
                vm.co = g;
                ci = g->ci;
                base = ci->base;
                proto = ci->proto;
                pc = g->pc;
                return 1;
            }
        } else if (g->stackless && !g->asyncgen && g->status == CO_NEW && !g->green_mode && !g->err_flag &&
                   g->gen_func != VAL_NONE && v_is_ptr(g->gen_func) && v_ptr(g->gen_func)->tt == T_FUNCTION) {
            List *la = g->gen_args;
            uint32_t n = la ? la->size : (uint32_t)g->gen_nargs;
            if (g->vs.top <= 1 + n) {
                Function *gfn = (Function *)v_ptr(g->gen_func);
                Proto *gp = gfn->p;
                if (n == gp->numparams && !gp->is_vararg && !gp->has_kwargs && gp->nkwonly == 0) {
                    if (__builtin_expect(gc_backedge_due(vm), 0)) {
                        ci->saved_pc = pc;
                        gc_safepoint_blocked(vm);
                        if (pyl_green_preempt_take(vm, pc, ci))
                            return 2;
                        ci = vm.co->ci;
                        base = ci->base;
                        itv = base[i_a(inst)];
                        g = (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE) ? (Coroutine *)v_ptr(itv) : nullptr;
                        if (!g || !g->stackless || g->asyncgen || g->status != CO_NEW || g->green_mode ||
                            g->err_flag || !v_is_ptr(g->gen_func) || v_ptr(g->gen_func)->tt != T_FUNCTION)
                            return 0;
                        la = g->gen_args;
                        n = la ? la->size : (uint32_t)g->gen_nargs;
                        if (g->vs.top > 1 + n)
                            return 0;
                        gfn = (Function *)v_ptr(g->gen_func);
                        gp = gfn->p;
                        if (n != gp->numparams || gp->is_vararg || gp->has_kwargs || gp->nkwonly != 0)
                            return 0;
                    }
                    uint32_t frame_need = 1 + gp->maxstack;
                    if (frame_need > g->vs.size) {
                        Root<Value> pg(vm, v_ptrv(g));
                        stack_grow(vm, g, frame_need);
                        g = (Coroutine *)v_ptr(pg.get());
                        ci = vm.co->ci;
                        base = ci->base;
                        la = g->gen_args;
                        gfn = (Function *)v_ptr(g->gen_func);
                        gp = gfn->p;
                    }
                    g->vs.slots[0] = g->gen_func;
                    if (la) {
                        for (uint32_t i = 0; i < n; i++)
                            g->vs.slots[1 + i] = la->items[i];
                    }
                    g->gen_func = VAL_NONE;
                    g->gen_args = nullptr;
                    g->gen_nargs = 0;
                    g->yield_value = VAL_NONE;
                    Frame *nci = frame_stack_push_fast(vm, g->fs);
                    nci->func = g->vs.slots;
                    nci->base = g->vs.slots + 1;
                    nci->func_slot = 0;
                    nci->base_slot = 1;
                    nci->proto = gp;
                    nci->saved_pc = gp->code;
                    nci->next = nullptr;
                    nci->prev = g->ci;
                    g->ci->next = nci;
                    g->ci = nci;
                    g->active_frames = 1;
                    nci->frame_top = 1 + gp->maxstack;
                    nci->entry_top = 0;
                    {
                        uint64_t dbg0 = 0;
                        memcpy(&nci->last_line, &dbg0, sizeof dbg0);
                    }
                    nci->init_self = VAL_NONE;
                    nci->ret_active = 0;
                    for (uint32_t i = 1 + n; i < nci->frame_top; i++)
                        g->vs.slots[i] = VAL_UNDEF;
                    if (nci->frame_top > g->vs.top) {
                        g->vs.top = nci->frame_top;
                        if (nci->frame_top > g->vs.dead_wm)
                            g->vs.dead_wm = nci->frame_top;
                    }
                    Coroutine *caller = vm.co;
                    caller->ci = ci;
                    ci->saved_pc = pc;
                    caller->pc = pc;
                    caller->status = CO_NORMAL;
                    caller->saved_last_exc = vm.last_exc;
                    if (caller != &vm.main_co)
                        gc_barrier(vm, (GCObject *)caller, caller->saved_last_exc);
                    vm.last_exc = g->saved_last_exc;
                    g->prev = caller;
                    g->status = CO_RUNNING;
                    g->may_young = 1;
                    g->resume_arg = VAL_NONE;
                    g->inline_foriter = 1;
                    g->inline_ret_slot = (uint32_t)(base - caller->vs.slots) + i_b(inst);
                    vm.co = g;
                    ci = nci;
                    base = nci->base;
                    proto = gp;
                    pc = gp->code;
                    return 1;
                }
            }
        }
    }
    return 0;
}

static inline bool vm_getiter_inst_gen_fast(VM &vm, Value srcv, uint32_t dst_reg) {
    if (vm.mon_any != 0 || !v_is_ptr(srcv) || v_ptr(srcv)->tt != T_INSTANCE)
        return false;
    Type *t = ((Instance *)v_ptr(srcv))->type;
    Value iterf = type_dunder_get(vm, t, &Type::d_iter, TD_ITER, RID_ITER);
    if (!v_is_ptr(iterf) || v_ptr(iterf)->tt != T_FUNCTION)
        return false;
    Function *fn = (Function *)v_ptr(iterf);
    Proto *p = fn->p;
    if ((p->flags & PF_GENERATOR) && !(p->flags & (PF_ASYNCGEN | PF_ASYNC)) && p->numparams == 1 && !p->is_vararg &&
        !p->has_kwargs && p->nkwonly == 0) {
        Root<Value> r_src(vm, srcv);
        Root<Value> r_fn(vm, iterf);
        Coroutine *g = pyl_new_coroutine_tmp(vm, r_fn.get(), Handle<List>());
        g->stackless = 1;
        g->gen_nargs = 1;
        g->vs.slots[0] = r_fn.get();
        g->vs.slots[1] = r_src.get();
        g->vs.top = 2;
        g->may_young = 1;
        gc_barrier(vm, (GCObject *)g, r_fn.get());
        gc_barrier(vm, (GCObject *)g, r_src.get());
        vm.co->ci->base[dst_reg] = v_ptrv(g);
        return true;
    }
    return false;
}

ExecOutcome pylV_execute(VM &vm, Instruction *pc0, Frame *entry_ci) {
    vm.reentry_seq++;                   // 传不钉契约：自此可能跑脚本（指令尾 gc_check 可重入）
    uint32_t pause_depth0 = vm.pause_n; // 活动 GcPause 守卫本层深度：出口断言/落点恢复
    Coroutine *entry_co = vm.co;
    uint32_t roots_n0 = entry_co->roots_n;  // 精确根水位：异常抛弃的 RootScope 在此收口
    uint32_t addr_root_n0 = pyl_addr_root_depth(vm); // Root<Value> 水位：落点摘除被抛弃帧的局部根
    Frame *ci = vm.co->ci;
    Proto *proto = ci->proto;
    Value *base = ci->base;
    Instruction *pc = pc0;
    uint32_t volatile mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;
    uint32_t ext = 0; // OP_EXTEND 累积的属性名常量下标高位（紧邻属性指令读取后清零）
    bool inject_pending = vm.err_pending != 0;

#ifdef PYL_COMPUTED_GOTO
#define VM_DISPATCH(op) goto *disp[op]
#define VM_CASE(name) L_##name:
#ifndef PYL_VM_TRACE
// saved_pc 只由可能抛异常/重入/GC 的慢路径按需写入（SAVE_PC()），纯寄存器指令不再每指令写内存。
#define DISPATCH_NEXT()                                                                                                \
    do {                                                                                                               \
        inst = *pc;                                                                                                    \
        op = (Op)(inst & 0x7F);                                                                                        \
        pc++;                                                                                                          \
        goto *cur_disp[op];                                                                                            \
    } while (0)
#define SAVE_PC() (ci->saved_pc = pc)
#define VM_BREAK()                                                                                                     \
    do {                                                                                                               \
        ci = vm.co->ci;                                                                                                \
        base = ci->base;                                                                                               \
        proto = ci->proto;                                                                                             \
        if (__builtin_expect(vm.mon_active != 0, 0)) {                                                                 \
            if (cur_disp != disp_mon)                                                                                  \
                cur_disp = disp_mon;                                                                                   \
        } else if (__builtin_expect(cur_disp != disp_fast, 0)) {                                                       \
            cur_disp = disp_fast;                                                                                      \
        }                                                                                                              \
        DISPATCH_NEXT();                                                                                               \
    } while (0)
#else
#define VM_BREAK()                                                                                                     \
    {                                                                                                                  \
        ci = vm.co->ci;                                                                                                \
        base = ci->base;                                                                                               \
        proto = ci->proto;                                                                                             \
        continue;                                                                                                      \
    }
#define DISPATCH_NEXT() continue
#define SAVE_PC() (ci->saved_pc = pc)
#endif
#else
#define VM_DISPATCH(op) goto switch_dispatch
#define VM_CASE(name) case OP_##name: L_##name:
#define VM_BREAK()                                                                                                     \
    {                                                                                                                  \
        ci = vm.co->ci;                                                                                                \
        base = ci->base;                                                                                               \
        proto = ci->proto;                                                                                             \
        break;                                                                                                         \
    }
#define DISPATCH_NEXT() continue
#define SAVE_PC() (ci->saved_pc = pc)
#endif

#ifdef PYL_COMPUTED_GOTO
    static_assert(OP_COUNT == 111, "sync disp[] and 128-slot padding");
#define BAD8                                                                                                           \
    &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode
    static void *disp[128] = {
        &&L_MOVE,
        &&L_LOADK,
        &&L_LOADI,
        &&L_LOADNIL,
        &&L_LOADTRUE,
        &&L_GETGLOBAL,
        &&L_SETGLOBAL,
        &&L_GETUPVAL,
        &&L_SETUPVAL,
        &&L_GETFIELD,
        &&L_SETFIELD,
        &&L_GETTABLE,
        &&L_SETTABLE,
        &&L_SELF,
        &&L_NEWLIST,
        &&L_LIST_APPEND,
        &&L_NEWTUPLE,
        &&L_NEWDICT,
        &&L_DICT_INSERT,
        &&L_SETDEF,
        &&L_CLOSURE,
        &&L_CALL,
        &&L_CALL_LIST,
        &&L_RETURN,
        &&L_ADD,
        &&L_SUB,
        &&L_MUL,
        &&L_DIV,
        &&L_IDIV,
        &&L_MOD,
        &&L_POW,
        &&L_NEG,
        &&L_BAND,
        &&L_BOR,
        &&L_BXOR,
        &&L_SHL,
        &&L_SHR,
        &&L_BNOT,
        &&L_NOT,
        &&L_LEN,
        &&L_CONCAT,
        &&L_IN,
        &&L_ISEQ,
        &&L_ISNE,
        &&L_ISLT,
        &&L_ISLE,
        &&L_ISGT,
        &&L_ISGE,
        &&L_ISID,
        &&L_JMP,
        &&L_JMPF,
        &&L_JMPT,
        &&L_GETITER,
        &&L_FORITER,
        &&L_ISNONE,
        &&L_TRYGETFIELD,
        &&L_TAILCALL,
        &&L_EXTEND,
        &&L_TOSTR,
        &&L_FCMPLT,
        &&L_FCMPLE,
        &&L_FCMPGT,
        &&L_FCMPGE,
        &&L_FCMPEQ,
        &&L_FCMPNE,
        &&L_ADDI,
        &&L_SUBI,
        &&L_MULI,
        &&L_IADDI,
        &&L_ISUBI,
        &&L_IMULI,
        &&L_FORPREP,
        &&L_FORLOOP,
        &&L_UNPACK_SEQUENCE,
        &&L_MISC,
        &&L_FORLOOP_II,
        &&L_FORLOOP_LIST,
        &&L_FORLOOP_TUPLE,
        &&L_FORITER_LIST,
        &&L_FORITER_TUPLE,
        &&L_FORITER_BYTES,
        &&L_FORITER_STR,
        &&L_FORITER_BYTEARRAY,
        &&L_SLICE_GET,
        &&L_CALL_KW,
        &&L_FORITER_DICT,
        &&L_FORITER_DICT_KEYS,
        &&L_FORITER_DICT_VALUES,
        &&L_FORITER_DICT_ITEMS,
        &&L_FORITER_RANGE,
        &&L_FORITER_SPEC,
        &&L_ADDK,
        &&L_SUBK,
        &&L_MULK,
        &&L_DIVK,
        &&L_IDIVK,
        &&L_MODK,
        &&L_BANDK,
        &&L_BORK,
        &&L_BXORK,
        &&L_SHLK,
        &&L_SHRK,
        &&L_ISEQK,
        &&L_ISNEK,
        &&L_ISLTK,
        &&L_ISLEK,
        &&L_ISGTK,
        &&L_ISGEK,
        &&L_CALL_GLOBAL,
        &&L_CALL_PY_EXACT,
        &&L_CALL_NATIVE_FAST,
        BAD8, BAD8, &&bad_opcode,
    };
#undef BAD8
#ifndef PYL_VM_TRACE
#define disp_fast disp
#define MON8                                                                                                           \
    &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head
#define MON32 MON8, MON8, MON8, MON8
    static void *disp_mon[128] = {MON32, MON32, MON32, MON32};
#undef MON32
#undef MON8
    void **cur_disp = vm.mon_active ? disp_mon : disp_fast;
#endif
#endif

// FORITER quickened 公共收尾（逐字对齐既有 FORITER_LIST 路径：监控事件 + 回边 GC/green 抢占）。
#define FORITER_YIELD_TAIL()                                                                                           \
    do {                                                                                                               \
        bool reentered_ = false;                                                                                       \
        if (__builtin_expect(vm.mon_active != 0, 0)) {                                                                 \
            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),                                              \
                             (uint32_t)(pc + 1 - proto->code), false);                                                 \
            reentered_ = true;                                                                                         \
        }                                                                                                              \
        pc += 1;                                                                                                       \
        if (__builtin_expect(gc_backedge_due(vm), 0)) {                                                                \
            gc_safepoint_blocked(vm);                                                                                  \
            if (pyl_green_preempt_take(vm, pc, ci))                                                                    \
                return ExecOutcome{VAL_NONE, 1};                                                                       \
            reentered_ = true;                                                                                         \
        }                                                                                                              \
        if (reentered_) {                                                                                              \
            VM_BREAK();                                                                                                \
        }                                                                                                              \
        DISPATCH_NEXT();                                                                                               \
    } while (0)
#define FORITER_STOP_TAIL()                                                                                            \
    do {                                                                                                               \
        if (__builtin_expect(vm.mon_active != 0, 0))                                                                   \
            mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);                                 \
        VM_BREAK();                                                                                                    \
    } while (0)
#define FORITER_DEOPT()                                                                                                \
    do {                                                                                                               \
        if (i_k(inst)) { /* k=1：原指令是 FORLOOP（含数值循环状态），回退 FORLOOP 通用步进 */                          \
            quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code),                                                \
                          (Instruction)(inst & ~((1u << 15) | (0xFFu << 16))), OP_FORLOOP);                            \
            if (vm_forloop_step_generic(vm, proto, inst, pc, base, false) != 0)                                        \
                return ExecOutcome{VAL_NONE, 1};                                                                       \
        } else {                                                                                                       \
            quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), (Instruction)(inst & ~(0xFFu << 16)),           \
                          OP_FORITER);                                                                                 \
            if (vm_foriter_step_generic(vm, proto, inst, pc, base, false) != 0)                                        \
                return ExecOutcome{VAL_NONE, 1};                                                                       \
        }                                                                                                              \
        VM_BREAK();                                                                                                    \
    } while (0)

#define R(i) base[i]
#if defined(PYL_COMPUTED_GOTO) && !defined(PYL_VM_TRACE)
#define SYNC()                                                                                                         \
    do {                                                                                                               \
        ci = vm.co->ci;                                                                                                \
        base = ci->base;                                                                                               \
        proto = ci->proto;                                                                                             \
        cur_disp = vm.mon_active ? disp_mon : disp_fast;                                                               \
    } while (0)
#else
#define SYNC()                                                                                                         \
    do {                                                                                                               \
        ci = vm.co->ci;                                                                                                \
        base = ci->base;                                                                                               \
        proto = ci->proto;                                                                                             \
    } while (0)
#endif

// FCMP 比较分支统一收尾（泛型与 quickened 变体共用）：真分支跳过后续 JMP，假分支落 JMP exit。
#define FCMP_FINISH_TAIL(t_expr, reentered_var)                                                                        \
    if (t_expr) {                                                                                                      \
        if (__builtin_expect(vm.mon_active != 0, 0)) {                                                                 \
            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code), (uint32_t)(pc + 1 - proto->code), false);     \
            reentered_var = true;                                                                                      \
        }                                                                                                              \
        pc += 1;                                                                                                       \
    } else {                                                                                                           \
        base[i_c(inst)] = VAL_FALSE;                                                                                   \
    }                                                                                                                  \
    if (reentered_var) {                                                                                               \
        VM_BREAK();                                                                                                    \
    }                                                                                                                  \
    DISPATCH_NEXT()

    // 内建异常帧内展开：命中落点则从 handler 继续；越过本 execute 边界则返回错误态（不 throw）。
#define VM_RAISE_IN_VM_EXC(exc)                                                                                        \
    do {                                                                                                               \
        if (vm_raise_in_vm_exc(vm, (exc), ci, base, proto, pc, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0,    \
                               pause_depth0)) {                                                                        \
            ext = 0;                                                                                                   \
            VM_BREAK();                                                                                                \
        }                                                                                                              \
        return ExecOutcome{vm.err, 0};                                                                                 \
    } while (0)
#define VM_RAISE_IN_VM(kind, msg)                                                                                      \
    do {                                                                                                               \
        if (vm_raise_in_vm_msg(vm, (kind), (msg), ci, base, proto, pc, entry_ci, entry_co, roots_n0, addr_root_n0,     \
                               mon_cb0, pause_depth0)) {                                                               \
            ext = 0;                                                                                                   \
            VM_BREAK();                                                                                                \
        }                                                                                                              \
        return ExecOutcome{vm.err, 0};                                                                                 \
    } while (0)
#define VM_RAISE_IN_VM_FMT(kind, ...)                                                                                  \
    do {                                                                                                               \
        char _rbuf[512];                                                                                               \
        int _rn = snprintf(_rbuf, sizeof(_rbuf), __VA_ARGS__);                                                         \
        if (_rn < 0)                                                                                                   \
            _rbuf[0] = 0;                                                                                              \
        else if (_rn >= (int)sizeof(_rbuf))                                                                            \
            _rbuf[sizeof(_rbuf) - 1] = 0;                                                                              \
        VM_RAISE_IN_VM((kind), _rbuf);                                                                                 \
    } while (0)

// 原生调用边界捕获 PylThrown：直接在当前帧走 VM 异常落点，避免 C++ 展开穿过整个 pylV_execute 大帧。
// 调用点先 `bool _vm_landed = false;`，try 结束后由本宏完成落点分支（catch 内不间接 goto）。
// catch 点必须在所有局部 RAII 作用域之外；返回路径析构照常执行。
#define VM_CATCH_PYLTHROWN()                                                                                           \
    catch (const PylThrown &) {                                                                                        \
        _vm_landed = vm_land_current_error(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, pause_depth0, ci,  \
                                           base, proto, pc);                                                           \
        if (!_vm_landed)                                                                                               \
            return ExecOutcome{vm.err, 0};                                                                             \
    }                                                                                                                  \
    if (__builtin_expect(vm.err_pending && !_vm_landed, 0)) {                                                          \
        _vm_landed = vm_land_current_error(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, pause_depth0, ci,  \
                                           base, proto, pc);                                                           \
        if (!_vm_landed)                                                                                               \
            return ExecOutcome{vm.err, 0};                                                                             \
    }                                                                                                                  \
    if (_vm_landed) {                                                                                                  \
        ext = 0;                                                                                                       \
        VM_BREAK();                                                                                                    \
    }

// 数字与 str 混做不支持的二元运算：有同帧 try 时本地落点（免 C++ PylThrown 跨帧展开）。
// 条件由调用方给出（如 MUL 的数字×str 合法、MOD 的 str%x 合法，不能套用同一判据）；使用处必须有 bv/cv。
#define VM_LOCAL_BIN_NUM_STR_ERR(opstr, cond)                                                                          \
    do {                                                                                                               \
        if (__builtin_expect((cond), 0)) {                                                                             \
            uint32_t _bfault = (uint32_t)(pc - 1 - proto->code);                                                       \
            if (vm_local_raise_fmt(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_TYPE, _bfault, ci, base, proto,  \
                                   pc, "unsupported operand type(s) for " opstr ": '%s' and '%s'",                      \
                                   pyl_type_name(vm, bv), pyl_type_name(vm, cv))) {                                    \
                ext = 0;                                                                                               \
                VM_BREAK();                                                                                            \
            }                                                                                                          \
        }                                                                                                              \
    } while (0)

    for (;;) { // 外层重入环：异常展开后回到循环头部重新进入内层 dispatch
        try {
            if (inject_pending) {
                // 生成器 throw/close 注入：恢复点即异常点（直接回溯，不经非局部跳转）
                inject_pending = false;
                if (!vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0,
                                                 pause_depth0, false, ci, base, proto, pc)) {
                    return ExecOutcome{vm.err, 0};
                }
            }
            ext = 0; // 重入循环（首进 / 异常展开后 unwind 回跳）复位 EXTEND 累积
            for (;;) {
                if (__builtin_expect(vm.co && vm.co->green_mode && vm.co->green_due, 0)) {
                    if (pyl_green_preempt_take(vm, pc, ci))
                        return ExecOutcome{VAL_NONE, 1};
                }
#if defined(PYL_COMPUTED_GOTO) && !defined(PYL_VM_TRACE)
                Instruction inst = *pc;
                Op op = (Op)(inst & 0x7F);
                cur_disp = vm.mon_active ? disp_mon : disp_fast;
                pc++;
                goto *cur_disp[op];
            L_mon_head:
                {
                    ci->saved_pc = pc; // 监控活跃时保持每指令刷新（回调/帧对象读取 saved_pc）
                    uint32_t mon_off = (uint32_t)((pc - 1) - proto->code);
                    if (mon_instruction_head(vm, proto, ci, mon_off)) {
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                    }
                    cur_disp = vm.mon_active ? disp_mon : disp_fast;
                    goto *disp_fast[op];
                }
#else
                Instruction inst = *pc;
                ci->saved_pc = pc + 1;
                Op op = (Op)(inst & 0x7F);
                // 调试事件：LINE / INSTRUCTION（回调可能执行脚本并搬栈——重载 ci/base 后继续执行本条指令，
                // 不重新分发：INSTRUCTION 重复分发会自我循环）
                if (__builtin_expect(vm.mon_active != 0, 0)) {
                    uint32_t mon_off = (uint32_t)(pc - proto->code);
                    if (mon_instruction_head(vm, proto, ci, mon_off)) {
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                    }
                }
#ifdef PYL_VM_TRACE
                {
                    char tb[128];
                    int tn = snprintf(tb, sizeof(tb), "[vm] pc=%u op=%s A=%d B=%d C=%d\n", (uint32_t)(pc - proto->code),
                                      op_name(op), (int)i_a(inst), (int)i_b(inst), (int)i_c(inst));
                    if (tn > 0) {
                        if (tn > (int)sizeof(tb) - 1)
                            tn = (int)sizeof(tb) - 1;
                        _write(2, tb, (unsigned)tn);
                    }
                }
                {
                    extern thread_local uintptr_t pyl_dbg_dead_ptrs[512];
                    extern thread_local unsigned pyl_dbg_dead_n;
                    if (pyl_dbg_dead_n) {
                        char tb2[192];
                        unsigned cnt = pyl_dbg_dead_n < 512 ? pyl_dbg_dead_n : 512;
                        Coroutine *c0 = vm.co;
                        for (uint32_t si = 0; si < c0->vs.size; si++) {
                            Value sv = c0->vs.slots[si];
                            if (!v_is_ptr(sv))
                                continue;
                            uintptr_t sp = (uintptr_t)v_ptr(sv);
                            for (unsigned di = 0; di < cnt; di++)
                                if (pyl_dbg_dead_ptrs[di] == sp) {
                                    int tn2 = snprintf(tb2, sizeof(tb2),
                                                       "[vm] SENTINEL-HIT: dead-dict %p referenced by stack[%u]%s "
                                                       "top=%u (before op above)\n",
                                                       (void *)sp, si, (si >= c0->vs.top) ? " (ABOVE TOP)" : "",
                                                       c0->vs.top);
                                    if (tn2 > 0)
                                        _write(2, tb2, (unsigned)tn2);
                                    break;
                                }
                        }
                    }
                }
#endif
                pc++;
#ifdef PYL_COMPUTED_GOTO
                goto *disp[op];
#else
                goto switch_dispatch;
#endif
#ifndef PYL_COMPUTED_GOTO
            switch_dispatch:
                switch (op) {
#endif
#endif
                VM_CASE(MOVE) {
                    Value v = R(i_b(inst));
                    if (__builtin_expect(v == VAL_UNDEF && !i_k(inst), 0)) {
                        SAVE_PC();
                        chk_def(vm, v);
                    }
                    R(i_a(inst)) = v;
                    DISPATCH_NEXT(); // 纯寄存器操作：无分配/无重入，ci/base/proto 不可能变
                }
                VM_CASE(LOADK) {
                    uint32_t bx = i_bx(inst);
                    if (__builtin_expect(bx >= proto->nk, 0)) {
                        SAVE_PC();
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
                    }
                    R(i_a(inst)) = proto->k[bx];
                    DISPATCH_NEXT(); // 纯读常量
                }
                VM_CASE(LOADI) R(i_a(inst)) = v_int48(i_sbx(inst));
                DISPATCH_NEXT();
                VM_CASE(LOADNIL) {
                    // B=count：语句边界区间清零（B=0 为旧字节码的单寄存器形态，保持兼容）
                    uint32_t a = i_a(inst), cnt = i_b(inst);
                    if (cnt == 0) {
                        R(a) = VAL_NONE;
                        DISPATCH_NEXT();
                    }
                    for (uint32_t i = 0; i < cnt; i++)
                        base[a + i] = VAL_NONE;
                    DISPATCH_NEXT();
                }
                VM_CASE(LOADTRUE) R(i_a(inst)) = i_k(inst) ? VAL_FALSE : VAL_TRUE;
                DISPATCH_NEXT();

                VM_CASE(GETGLOBAL) {
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Dict *env = (Dict *)v_ptr(*fn->upvals[0]->slot);
                    Str *name = kname_at(vm, ci, pc, proto, i_bx(inst));
                    ICSlot *ic = ics_at_save(vm, ci, pc, proto, (uint32_t)(pc - 1 - proto->code));
                    if (env && ic_slot_live(vm, *ic) && ic->kind == 5 &&
                        ic->ver1 == env->gen && ic->key1 == ic_ptr_key((GCObject *)env) &&
                        ic->key2 == (uintptr_t)name) {
                        uint32_t ei = ic->aux;
                        if (env->entries && ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
                            vm.ic_hits++;
                            R(i_a(inst)) = env->entries[ei].v;
                            DISPATCH_NEXT(); // IC 命中：纯寄存器读，无重入
                        }
                    }
                    // IC：env+name+双版本 命中直取（kind3=builtins 回退/env gen；kind14=大 env 溢出用 version）
                    if (env && ic_slot_live(vm, *ic) && (ic->kind == 3 || ic->kind == 14) &&
                        ic->key1 == ic_ptr_key((GCObject *)env) && ic->key2 == (uintptr_t)name &&
                        ic->ver1 == (ic->kind == 14 ? env->version : env->gen) &&
                        ic->ver2 == vm.builtins->version) {
                        vm.ic_hits++;
                        R(i_a(inst)) = ic->val;
                        DISPATCH_NEXT(); // 同上
                    }
                    SAVE_PC();
                    Value out;
                    // globals 为 generic 时 dict_find_index_str 会重入键 __eq__（可清空/缩容/rehash env），
                    // 返回的裸下标 ei 在重入后不再可信 → 改用按内容查找并跳过基于下标的 IC 回填
                    // （审计-11 H8；builtins 回退路径不变）。
                    bool env_generic = env && env->generic;
                    int32_t ei = -1;
                    if (env_generic) {
                        bool got = dict_get_str(vm, ::pyl::root_arg(vm, env), name, &out);
                        base = ci->base;
                        name = (Str *)v_ptr(proto->k[i_bx(inst)]);
                        if (got) {
                            R(i_a(inst)) = out;
                            continue;
                        }
                    } else if (env) {
                        ei = dict_find_index_str(vm, ::pyl::root_arg(vm, env), name);
                    }
                    base = ci->base;
                    env = (Dict *)v_ptr(*((Function *)v_ptr(*ci->func))->upvals[0]->slot);
                    if (!env_generic && ei >= 0 && env && env->entries && (uint32_t)ei < env->esize) {
                        out = env->entries[ei].v;
                        if (env->esize <= 0xFFFF) { // 槽位化回填（key1=env 地址 + aux=下标；不持 GC 引用免 barrier）
                            ic->key1 = ic_ptr_key((GCObject *)env);
                            ic->aux = (uint32_t)ei;
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = env->gen;
                            ic->kind = 5;
                            ic_fill(vm, ic);
                        } else {
                            ic->key1 = ic_ptr_key((GCObject *)env);
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = env->version;
                            ic->ver2 = vm.builtins->version;
                            ic->val = out;
                            ic->kind = 14;
                            ic_fill(vm, ic);
                            gc_barrier(vm, (GCObject *)proto, out);
                        }
                        R(i_a(inst)) = out;
                    } else if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), name, &out)) {
                        // builtins->generic 时 dict_get_str 可重入键 __eq__（搬迁 GC + 搬栈）：先重载 base 与
                        // env 再回填 IC/写寄存器——旧 env 解引用与旧 base 写都是 from-space 悬垂访问。
                        // env 可为空（upvals[0] 未绑定字典）：上方查找已按空处理，回填 IC 也必须跳过，
                        // 否则 ic_ptr_key/env->version 直接解引用空指针。
                        base = vm.co->ci->base;
                        name = (Str *)v_ptr(proto->k[i_bx(inst)]);
                        env = (Dict *)v_ptr(*((Function *)v_ptr(*ci->func))->upvals[0]->slot);
                        if (env) {
                            ic->key1 = ic_ptr_key((GCObject *)env);
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = env->gen;
                            ic->ver2 = vm.builtins->version;
                            ic->val = out;
                            ic->kind = 3;
                            ic_fill(vm, ic);
                            gc_barrier(vm, (GCObject *)proto, out);
                        }
                        R(i_a(inst)) = out;
                    } else {
                        name = (Str *)v_ptr(proto->k[i_bx(inst)]);
                        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data);
                    }
                    continue;
                }
                VM_CASE(CALL_GLOBAL) {
                    uint32_t _a = i_a(inst), _b = i_b(inst);
                    uint32_t c9 = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    uint32_t pcidx = (uint32_t)(pc - 1 - proto->code);
                    Value out = VAL_NONE;
                    bool got = false;
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Dict *env = (Dict *)v_ptr(*fn->upvals[0]->slot);
                    Str *name = kname_at(vm, ci, pc, proto, c9);
                    ICSlot *ic = ics_at_save(vm, ci, pc, proto, pcidx);
                    if (env && ic_slot_live(vm, *ic) && ic->kind == 5 && ic->ver1 == env->gen &&
                        ic->key1 == ic_ptr_key((GCObject *)env) && ic->key2 == (uintptr_t)name) {
                        uint32_t ei = ic->aux;
                        if (env->entries && ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
                            vm.ic_hits++;
                            out = env->entries[ei].v;
                            got = true;
                        }
                    }
                    if (!got && env && ic_slot_live(vm, *ic) && (ic->kind == 3 || ic->kind == 14) &&
                        ic->key1 == ic_ptr_key((GCObject *)env) && ic->key2 == (uintptr_t)name &&
                        ic->ver1 == (ic->kind == 14 ? env->version : env->gen) &&
                        ic->ver2 == vm.builtins->version) {
                        vm.ic_hits++;
                        out = ic->val;
                        got = true;
                    }
                    if (!got) {
                        SAVE_PC();
                        out = vm_get_global_slow(vm, ci, base, proto, pcidx, c9);
                    }
                    ci = vm.co->ci;
                    base = ci->base;
                    base[_a] = out;
                    SAVE_PC();
                    inst = mk_iABC(OP_CALL, (int)_a, (int)_b, 0xFF); // 0xFF：复用全局 IC 槽，不参与调用点 IC
                    goto L_CALL;
                }
                VM_CASE(SETGLOBAL) {
                    Value val = R(i_a(inst));
                    if (__builtin_expect(val == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, val);
                    }
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Dict *env = (Dict *)v_ptr(*fn->upvals[0]->slot);
                    Str *name = kname_at(vm, ci, pc, proto, i_bx(inst));
                    ICSlot *ic = ics_at_save(vm, ci, pc, proto, (uint32_t)(pc - 1 - proto->code));
                    // kind9：全局写槽缓存（key1=env 地址，key2=name*，ver1=env->gen，aux=entry 下标）。
                    // 同键更新不改 gen（仅新键/清墓碑触发 rehash 才 ++）：命中直写 entries[ei].v，
                    // version++ 维持 GETGLOBAL kind3（builtins 值缓存）的失效依据。
                    if (env && ic_slot_live(vm, *ic) && ic->kind == 9 &&
                        ic->key1 == ic_ptr_key((GCObject *)env) && ic->key2 == (uintptr_t)name &&
                        ic->ver1 == env->gen) {
                        uint32_t ei = ic->aux;
                        if (ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
                            vm.ic_hits++;
                            env->entries[ei].v = val;
                            env->version++;
                            gc_barrier_chunk(vm, (GCObject *)env, ei >> 6, val); // 仅标该条目所在脏块
                            DISPATCH_NEXT();                                     // 纯载荷写 + 屏障：无分配/无重入
                        }
                    }
                    SAVE_PC();
                    if (!env)
                        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data); // upvals[0] 未绑定字典
                    dict_set_str(vm, ::pyl::root_arg(vm, env), name, val);
                    base = vm.co->ci->base; // dict_set_str 走既有键时常规路径不重入；泛型键 __eq__ 可重入，恒稳重取
                    name = (Str *)v_ptr(proto->k[i_bx(inst)]);
                    fn = (Function *)v_ptr(*ci->func);
                    env = (Dict *)v_ptr(*fn->upvals[0]->slot);
                    if (env && !env->generic && env->esize <= 0xFFFF) {
                        // 非 generic：dict_find_index_str 是纯 memcmp 快路径（无重入），裸 env 可安全回填
                        int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, env), name);
                        if (ei >= 0) {
                            ic->key1 = ic_ptr_key((GCObject *)env);
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = env->gen;
                            ic->aux = (uint32_t)ei;
                            ic->kind = 9;
                            ic_fill(vm, ic);
                        }
                    }
                    VM_BREAK();
                }
                VM_CASE(GETUPVAL) {
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Value v = *fn->upvals[i_b(inst)]->slot;
                    if (__builtin_expect(v == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, v);
                    }
                    R(i_a(inst)) = v;
                    DISPATCH_NEXT();
                }
                VM_CASE(SETUPVAL) {
                    Value val = R(i_a(inst));
                    if (__builtin_expect(val == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, val);
                    }
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Upvalue *u = fn->upvals[i_b(inst)];
                    *u->slot = val;
                    gc_barrier(vm, (GCObject *)u, val);
                    DISPATCH_NEXT();
                }

                VM_CASE(GETFIELD) {
                    Value obj = R(i_b(inst));
                    if (__builtin_expect(obj == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, obj);
                    }
#ifdef PYLUA_APICHECK
                    {
                        char wb[80];
                        snprintf(wb, sizeof(wb), "GETFIELD.%s.r%u", proto->name ? proto->name->data : "?",
                                 (unsigned)i_b(inst));
                        gc_apicheck_value(vm, obj, wb, &R(i_b(inst)));
                    }
#endif
                    uint32_t kx = (ext << 8) | i_c(inst);
                    ext = 0; // EXTEND 高位拼低 8 位；随即清零
                    uintptr_t fp_m = 0, fp_v = 0;
                    uint64_t ver_type = 0;
                    uint32_t ver_attrs = 0;
                    Str *name = kname_at(vm, ci, pc, proto, kx);
                    if (v_is_ptr(obj)) {
                        uint8_t o_tt = v_ptr(obj)->tt;
                        if (o_tt == T_DATETIME || o_tt == T_TIMEDELTA) {
                            Value dv;
                            if (pyl_dt_getattr(vm, obj, name, &dv)) {
                                R(i_a(inst)) = dv;
                                DISPATCH_NEXT();
                            }
                        }
                    }
                    ICSlot *ic = ics_at_save(vm, ci, pc, proto, (uint32_t)(pc - 1 - proto->code));
                    if (ic_slot_live(vm, *ic)) {
                        switch (ic->kind) {
                        case 6:
                        case 7: {
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                                Instance *in0 = (Instance *)v_ptr(obj);
                                if (!in0->attrs && ic->key2 == (uintptr_t)name && ic->key1 == ic_shape_key(in0) &&
                                    ic->ver1 == type_mro_stamp(vm, in0->type)) {
                                    if (ic->kind == 6) {
                                        uint32_t sl = ic->aux;
                                        Value sv = (in0->slots && sl < inst_cap(in0)) ? in0->slots[sl] : VAL_UNDEF;
                                        if (sv != VAL_UNDEF) {
                                            vm.ic_hits++;
                                            R(i_a(inst)) = sv;
                                            DISPATCH_NEXT();
                                        }
                                    } else if (ic->ver2 & 1) {
                                        SAVE_PC();
                                        vm.ic_hits++;
                                        Bound *b = (Bound *)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));
                                        b->self = obj;
                                        b->func = ic->val;
                                        gc_barrier(vm, (GCObject *)b, b->self);
                                        gc_barrier(vm, (GCObject *)b, b->func);
                                        vm.co->ci->base[i_a(inst)] = v_ptrv(b);
                                        DISPATCH_NEXT();
                                    } else {
                                        vm.ic_hits++;
                                        R(i_a(inst)) = ic->val;
                                        DISPATCH_NEXT();
                                    }
                                }
                            }
                            break;
                        }
                        case 12: {
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                                Instance *in12 = (Instance *)v_ptr(obj);
                                Type *t12 = in12->type;
                                if (ic->key1 == ic_ptr_key((const GCObject *)t12) && ic->key2 == (uintptr_t)name &&
                                    (uint32_t)(ic->ver1 >> 32) == vm.type_dict_epoch &&
                                    (uint32_t)ic->ver1 == (uint32_t)type_mro_stamp(vm, t12)) {
                                    bool gen12 = in12->attrs && in12->attrs->generic;
                                    DescrCacheEntry *ce =
                                        &t12->descr_cache[str_hash_lazy(name) & (TYPE_DESCR_CACHE_SLOTS - 1)];
                                    if (!gen12 && !vm_is_special_inst_attr(name) && ce->name == name &&
                                        ce->epoch == vm.type_dict_epoch && (ce->kind & TF_HAS_GET) &&
                                        ce->get_fn != VAL_UNDEF) {
                                        SAVE_PC();
                                        bool data12 = (ce->kind & (TF_HAS_SET | TF_HAS_DELETE)) != 0;
                                        if (data12 || inst_attrs_miss_str(vm, obj, name)) {
                                            vm.ic_hits++;
                                            Value r;
                                            if (v_is_ptr(ce->descr) && v_ptr(ce->descr)->tt == T_WRAPPER &&
                                                ((Wrapper *)v_ptr(ce->descr))->kind == W_PROPERTY &&
                                                ((Wrapper *)v_ptr(ce->descr))->a != VAL_NONE) {
                                                Value fget = ((Wrapper *)v_ptr(ce->descr))->a;
                                                if (vm.mon_any == 0 && v_is_ptr(fget) &&
                                                    v_ptr(fget)->tt == T_FUNCTION) {
                                                    Function *gf = (Function *)v_ptr(fget);
                                                    Proto *gp = gf->p;
                                                    if (!(gp->flags & PF_GENERATOR) && gp->numparams == 1 &&
                                                        !gp->is_vararg && !gp->has_kwargs && gp->nkwonly == 0) {
                                                        uint32_t ab = (uint32_t)(base - vm.co->vs.slots);
                                                        uint32_t ai[1] = {ab + (uint32_t)i_b(inst)};
                                                        Frame *nci = vm_push_cont(vm, gf, ai, 1,
                                                                                  ab + (uint32_t)i_a(inst));
                                                        ci = nci;
                                                        base = nci->base;
                                                        proto = nci->proto;
                                                        pc = proto->code;
                                                        DISPATCH_NEXT();
                                                    }
                                                }
                                                Value self = obj;
                                                r = pyl_call(vm, fget, &self, 1);
                                            } else {
                                                Value args[3] = {ce->descr, obj, v_ptrv(t12)};
                                                r = pyl_call(vm, ce->get_fn, args, 3);
                                            }
                                            base = vm.co->ci->base;
                                            vm.co->ci->base[i_a(inst)] = r;
                                            continue;
                                        }
                                    }
                                }
                            }
                            break;
                        }
                        case 13: {
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_MODULE) {
                                Module *m13 = (Module *)v_ptr(obj);
                                Dict *g13 = m13->globals;
                                if (g13 && !g13->generic && ic->key1 == ic_ptr_key((const GCObject *)m13) &&
                                    ic->key2 == (uintptr_t)name && ic->ver1 == g13->version) {
                                    vm.ic_hits++;
                                    R(i_a(inst)) = ic->val;
                                    DISPATCH_NEXT();
                                }
                            }
                            break;
                        }
                        case 1:
                        case 4:
                        case 2: {
                            bool gen_attrs = false;
                            if (v_is_ptr(obj)) {
                                GCObject *o = v_ptr(obj);
                                if (o->tt == T_INSTANCE) {
                                    Instance *in = (Instance *)o;
                                    fp_m = ic_ptr_key((const GCObject *)in->type);
                                    fp_v = ic_ptr_key((GCObject *)in);
                                    ver_type = type_mro_stamp(vm, in->type);
                                    ver_attrs = ic_attr_ver(in);
                                    gen_attrs = in->attrs && in->attrs->generic;
                                } else {
                                    uintptr_t sub = (o->tt == T_DICTVIEW) ? ((DictView *)o)->kind
                                                    : (o->tt == T_SET)    ? ((Set *)o)->frozen
                                                    : (o->tt == T_BOUND)
                                                        ? (uintptr_t)(v_is_ptr(((Bound *)o)->func) &&
                                                                      v_ptr(((Bound *)o)->func)->tt == T_FUNCTION)
                                                        : 0;
                                    fp_m = fp_v = (((uintptr_t)o->tt + 1) << 8) | (sub << 16) | 1;
                                }
                            } else {
                                fp_m = fp_v = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
                            }
                            if (ic->kind == 1 && !gen_attrs && ic->key1 == fp_m && ic->key2 == (uintptr_t)name &&
                                ic->ver1 == ver_type) {
                                SAVE_PC();
                                bool miss = inst_attrs_miss_str(vm, obj, name);
                                base = vm.co->ci->base;
                                obj = R(i_b(inst));
                                if (miss) {
                                    vm.ic_hits++;
                                    Bound *b = (Bound *)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));
                                    b->self = obj;
                                    b->func = ic->val;
                                    gc_barrier(vm, (GCObject *)b, b->self);
                                    gc_barrier(vm, (GCObject *)b, b->func);
                                    vm.co->ci->base[i_a(inst)] = v_ptrv(b);
                                    DISPATCH_NEXT();
                                }
                            } else if (ic->kind == 4 && v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE &&
                                       ic->key1 == fp_v && ic->key2 == (uintptr_t)name && ic->ver1 == ver_type &&
                                       ic->ver2 == ver_attrs) {
                                Instance *in = (Instance *)v_ptr(obj);
                                uint32_t ei = ic->aux;
                                if (in->attrs && ei < in->attrs->esize) {
                                    Entry &e = in->attrs->entries[ei];
                                    if (e.k == v_ptrv(name)) {
                                        vm.ic_hits++;
                                        R(i_a(inst)) = e.v;
                                        DISPATCH_NEXT();
                                    }
                                }
                            } else if (ic->kind == 2 && !gen_attrs && ic->key1 == fp_v && ic->key2 == (uintptr_t)name &&
                                       ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
                                SAVE_PC();
                                if (inst_attrs_miss_str(vm, obj, name)) {
                                    vm.ic_hits++;
                                    base = vm.co->ci->base;
                                    R(i_a(inst)) = ic->val;
                                    DISPATCH_NEXT();
                                }
                            }
                            break;
                        }
                        default:
                            break;
                        }
                    }
                    // 上方 inst_attrs_miss_str（generic attrs）可能已重入搬迁：寄存器槽是 obj 的唯一真相
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    name = (Str *)v_ptr(proto->k[kx]);
                    SAVE_PC();
                    Value raw;
                    int kind = pyl_lookup_attr(vm, obj, name, &raw);
                    // pyl_lookup_attr 可重入（attrs generic 的键 __eq__）：base/obj/name 须重取后再写回
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    name = (Str *)v_ptr(proto->k[kx]);
                    // 指纹/版本必须以重入后的现地址重算：fp_v/ver_attrs 是裸地址/代内版本，旧值配上
                    // 新 ic_addr_epoch 回填会让下一次同址新对象假命中（错值/错方法/写错槽）。
                    if (v_is_ptr(obj)) {
                        GCObject *o2 = v_ptr(obj);
                        if (o2->tt == T_INSTANCE) {
                            Instance *in2 = (Instance *)o2;
                            fp_m = ic_ptr_key((const GCObject *)in2->type);
                            fp_v = ic_ptr_key((GCObject *)in2);
                            ver_type = type_mro_stamp(vm, in2->type);
                            ver_attrs = ic_attr_ver(in2);
                        } else {
                            uintptr_t sub = (o2->tt == T_DICTVIEW) ? ((DictView *)o2)->kind
                                            : (o2->tt == T_SET)    ? ((Set *)o2)->frozen
                                            : (o2->tt == T_BOUND)
                                                ? (uintptr_t)(v_is_ptr(((Bound *)o2)->func) &&
                                                              v_ptr(((Bound *)o2)->func)->tt == T_FUNCTION)
                                                : 0;
                            fp_m = fp_v = (((uintptr_t)o2->tt + 1) << 8) | (sub << 16) | 1;
                        }
                    } else {
                        fp_m = fp_v = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
                    }
                    // pyl_lookup_attr 重入后按现对象重判 generic：键 __eq__ 可在查找中把字典置为 generic
                    // （或本就在 generic 表上查找），此后任何 IC 回填都会带重入前的陈旧指纹（审计-11 H5）。
                    bool gen_now = false;
                    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                        Instance *ing = (Instance *)v_ptr(obj);
                        gen_now = ing->attrs && ing->attrs->generic;
                    }
                    // B 轨：后置域改经恒稳 ci 下标写
                    if (kind == 1) {
                        Bound *b = (Bound *)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound)); // 建出即写回，不入根
                        b->self = obj;
                        b->func = raw;
                        gc_barrier(vm, (GCObject *)b, b->self); // OLD Bound → 幼年 self/func
                        gc_barrier(vm, (GCObject *)b, b->func);
                        vm.co->ci->base[i_a(inst)] = v_ptrv(b);
                        if (!gen_now) {
                            ic->key1 = fp_m;
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = ver_type;
                            ic->ver2 = ver_attrs; // 陈旧性修复配套：实例形状代一并入键（命中侧校验）
                            ic->val = raw;
                            ic->kind = 1;
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
                                // shape 快速模式：方法命中且实例布局不含该名 ⇒ kind7（ver2 bit0=绑定）
                                Instance *in = (Instance *)v_ptr(obj);
                                if (!in->attrs) {
                                    ic->key1 = ic_shape_key(in);
                                    ic->ver2 = 1;
                                    ic->kind = 7;
                                }
                            }
                            ic_fill(vm, ic);
                            gc_barrier(vm, (GCObject *)proto, raw);
                        }
                    } else if (kind == 2) {
                        vm.co->ci->base[i_a(inst)] = raw;
                        // generic attrs：慢路径查找已重入过用户代码，ic 可能被递归覆写/指纹已陈旧——不回填
                        if (gen_now)
                            continue;
                        // shape 快速模式：实例布局含该名 → kind6 槽直读；不含 → kind7 类属性值。
                        if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
                            Instance *in = (Instance *)v_ptr(obj);
                            if (!in->attrs) {
                                int32_t sl = in->shape ? shape_find_slot(in->shape, name) : -1;
                                ic->key1 = ic_shape_key(in);
                                ic->key2 = (uintptr_t)name;
                                ic->ver1 = ver_type;
                                ic->ver2 = 0;
                                if (sl >= 0) {
                                    ic->aux = (uint32_t)sl;
                                    ic->kind = 6;
                                } else {
                                    ic->val = raw;
                                    ic->kind = 7;
                                    gc_barrier(vm, (GCObject *)proto, raw);
                                }
                                ic_fill(vm, ic);
                                base = vm.co->ci->base; // pyl_lookup_attr 后重取（防御性：与下方慢路径同纪律）
                                continue;
                            }
                        }
                        // 实例 attrs 命中 → kind4（下标缓存；>65535 键或类属性命中落 kind2）
                        if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && ((Instance *)v_ptr(obj))->attrs) {
                            if (((Instance *)v_ptr(obj))->attrs->esize > 0xFFFF) {

                                base = vm.co->ci->base;
                                continue; // esize 超 65535 时不落 kind2，防覆写后返回陈旧值
                            }
                            int32_t ei =
                                dict_find_index_str(vm, ::pyl::root_arg(vm, ((Instance *)v_ptr(obj))->attrs), name);
                            // generic attrs 的键 __eq__ 可重入搬迁：raw 的真相已写入寄存器槽（上方已存）
                            name = (Str *)v_ptr(proto->k[kx]);
                            raw = vm.co->ci->base[i_a(inst)];
                            if (ei >= 0) {
                                ic->key1 = fp_v;
                                ic->aux = (uint32_t)ei;
                                ic->key2 = (uintptr_t)name;
                                ic->ver1 = ver_type;
                                ic->ver2 = ver_attrs;
                                ic->kind = 4;
                                ic_fill(vm, ic);

                                base = vm.co->ci->base;
                                continue;
                            }
                        }
                        ic->key1 = fp_v;
                        ic->key2 = (uintptr_t)name;
                        ic->ver1 = ver_type;
                        ic->ver2 = ver_attrs;
                        ic->val = raw;
                        ic->kind = 2;
                        ic_fill(vm, ic);
                        gc_barrier(vm, (GCObject *)proto, raw);
                    } else {
                        // 模块属性快路径：普通名字直接在模块 globals 里取（kind13 缓存值 + 版本校验），
                        // 免去 pyl_getattr 的完整分派；特殊名/未命中/__getattr__ 仍走慢路径保持语义。
                        if (v_is_ptr(obj) && v_ptr(obj)->tt == T_MODULE) {
                            Module *mm = (Module *)v_ptr(obj);
                            Dict *mg = mm->globals;
                            bool m_special = (name->len == 8 && memcmp(name->data, "__dict__", 8) == 0) ||
                                             (name->len == 15 && memcmp(name->data, "__annotations__", 15) == 0);
                            if (mg && !mg->generic && !m_special) {
                                int32_t mei = dict_find_index_str(vm, ::pyl::root_arg(vm, mg), name);
                                if (mei >= 0 && mg->entries && (uint32_t)mei < mg->esize) {
                                    Value mv = mg->entries[mei].v;
                                    base = vm.co->ci->base;
                                    R(i_a(inst)) = mv;
                                    ic->key1 = ic_ptr_key((const GCObject *)mm);
                                    ic->key2 = (uintptr_t)name;
                                    ic->ver1 = mg->version;
                                    ic->ver2 = 0;
                                    ic->val = mv;
                                    ic->kind = 13;
                                    ic_fill(vm, ic);
                                    gc_barrier(vm, (GCObject *)proto, mv);
                                    continue;
                                }
                            }
                        }
                        // 首次慢路径：脚本描述符直接调用并回填 kind12（省去 pyl_getattr 的完整分派）。
                        // 类 MRO 有 __getattr__ 时不缓存——描述符抛 AttributeError 需要走 __getattr__ 回落。
                        bool filled = false;
                        if (!gen_now && v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                            Type *td = ((Instance *)v_ptr(obj))->type;
                            bool special_attr = vm_is_special_inst_attr(name);
                            bool has_ga = type_find_attr(vm, td, pyl_rstr(vm, RID_GETATTR)) != VAL_UNDEF;
                            base = vm.co->ci->base; // pyl_rstr 首用可分配搬迁
                            obj = R(i_b(inst));
                            if (!special_attr && !has_ga && !pyl_type_has_custom_getattribute(vm, td) &&
                                v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && ((Instance *)v_ptr(obj))->type == td) {
                                Value descr, getf, setf, delf;
                                uint32_t dk;
                                if (pyl_descr_cache_get(vm, td, name, &descr, &getf, &setf, &delf, &dk) &&
                                    (dk & TF_HAS_GET)) {
                                    base = vm.co->ci->base;
                                    obj = base[i_b(inst)];
                                    name = (Str *)v_ptr(proto->k[kx]);
                                    bool data = (dk & (TF_HAS_SET | TF_HAS_DELETE)) != 0;
                                    if (data || inst_attrs_miss_str(vm, obj, name)) {
                                        uint32_t ep0 = vm.type_dict_epoch;
                                        Value args[3] = {descr, obj, v_ptrv(td)};
                                        Value r = pyl_call(vm, getf, args, 3);
                                        base = vm.co->ci->base; // 描述符可搬栈
                                        obj = base[i_b(inst)];
                                        name = (Str *)v_ptr(proto->k[kx]);
                                        vm.co->ci->base[i_a(inst)] = r;
                                        if (vm.type_dict_epoch == ep0 && v_is_ptr(obj) &&
                                            v_ptr(obj)->tt == T_INSTANCE && ((Instance *)v_ptr(obj))->type == td) {
                                            ic->key1 = fp_m;
                                            ic->key2 = (uintptr_t)name;
                                            ic->ver1 = ((uint64_t)ep0 << 32) | (uint64_t)(ver_type & 0xFFFFFFFFu);
                                            ic->ver2 = 0;
                                            ic->aux = 0;
                                            ic->kind = 12;
                                            ic_fill(vm, ic);
                                        }
                                        filled = true;
                                    }
                                }
                            }
                        }
                        if (!filled) {
                            name = (Str *)v_ptr(proto->k[kx]);
                            pyl_getattr(vm, obj, name, i_a(inst)); // 慢路径（含异常），不缓存——B 轨 dst 写回
                        }
                    }

                    base = vm.co->ci->base; // pyl_lookup_attr/pyl_getattr 可能搬栈
                    continue;
                }
                VM_CASE(EXTEND) {
                    // 属性指令名字常量下标的高位字节（EXTENDED_ARG 同型）。
                    if (__builtin_expect(ext > 0xFFFFu, 0)) {
                        SAVE_PC();
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: extended operand overflow");
                    }
                    ext = (ext << 8) | i_c(inst);
                    DISPATCH_NEXT();
                }
                VM_CASE(FCMPLT) {
                    Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
                    bool t, reentered = false;
                    if (v_is_int(av) && v_is_int(bv2)) {
                        t = v_int(av) < v_int(bv2);
                    } else if (v_is_double(av) && v_is_double(bv2)) {
                        t = v_dbl(av) < v_dbl(bv2);
                    } else {
                        SAVE_PC();
                        chk_def(vm, av);
                        chk_def(vm, bv2);                   // 慢路径不得把未初始化寄存器当值比较
                        pyl_cmp(vm, av, bv2, i_c(inst), 0); // B 轨 dst（ISLT 同款 cmpop=0）
                        base = vm.co->ci->base;             // 重取（用户 __lt__ 可搬栈）
                        t = base[i_c(inst)] == VAL_TRUE;
                        reentered = true;
                    }
                    if (t) {
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false); // 跳过后继 JMP
                            reentered = true;
                        }
                        pc += 1;
                    } else {
                        base[i_c(inst)] = VAL_FALSE;
                    }
                    if (reentered) {
                        VM_BREAK();
                    } // 回调/__lt__ 后栈基址/监控分发表可能变
                    DISPATCH_NEXT();
                }
                VM_CASE(FCMPLE) {
                    Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
                    bool t, reentered = false;
                    if (v_is_int(av) && v_is_int(bv2)) {
                        t = v_int(av) <= v_int(bv2);
                    } else if (v_is_double(av) && v_is_double(bv2)) {
                        t = v_dbl(av) <= v_dbl(bv2);
                    } else {
                        SAVE_PC();
                        chk_def(vm, av);
                        chk_def(vm, bv2);
                        pyl_cmp(vm, av, bv2, i_c(inst), 1);
                        base = vm.co->ci->base;
                        t = base[i_c(inst)] == VAL_TRUE;
                        reentered = true;
                    }
                    if (t) {
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false); // 跳过后继 JMP
                            reentered = true;
                        }
                        pc += 1;
                    } else {
                        base[i_c(inst)] = VAL_FALSE;
                    }
                    if (reentered) {
                        VM_BREAK();
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(FCMPGT) {
                    Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
                    bool t, reentered = false;
                    if (v_is_int(av) && v_is_int(bv2)) {
                        t = v_int(av) > v_int(bv2);
                    } else if (v_is_double(av) && v_is_double(bv2)) {
                        t = v_dbl(av) > v_dbl(bv2);
                    } else {
                        SAVE_PC();
                        chk_def(vm, av);
                        chk_def(vm, bv2);
                        pyl_cmp(vm, av, bv2, i_c(inst), 2);
                        base = vm.co->ci->base;
                        t = base[i_c(inst)] == VAL_TRUE;
                        reentered = true;
                    }
                    if (t) {
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false); // 跳过后继 JMP
                            reentered = true;
                        }
                        pc += 1;
                    } else {
                        base[i_c(inst)] = VAL_FALSE;
                    }
                    if (reentered) {
                        VM_BREAK();
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(FCMPGE) {
                    Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
                    bool t, reentered = false;
                    if (v_is_int(av) && v_is_int(bv2)) {
                        t = v_int(av) >= v_int(bv2);
                    } else if (v_is_double(av) && v_is_double(bv2)) {
                        t = v_dbl(av) >= v_dbl(bv2);
                    } else {
                        SAVE_PC();
                        chk_def(vm, av);
                        chk_def(vm, bv2);
                        pyl_cmp(vm, av, bv2, i_c(inst), 3);
                        base = vm.co->ci->base;
                        t = base[i_c(inst)] == VAL_TRUE;
                        reentered = true;
                    }
                    if (t) {
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false); // 跳过后继 JMP
                            reentered = true;
                        }
                        pc += 1;
                    } else {
                        base[i_c(inst)] = VAL_FALSE;
                    }
                    if (reentered) {
                        VM_BREAK();
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(FCMPEQ) {
                    Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
                    bool t, reentered = false;
                    if (v_is_int(av) && v_is_int(bv2)) {
                        t = v_int(av) == v_int(bv2);
                    } else if (v_is_double(av) && v_is_double(bv2)) {
                        t = v_dbl(av) == v_dbl(bv2);
                    } else {
                        SAVE_PC();
                        chk_def(vm, av);
                        chk_def(vm, bv2);
                        pyl_eq(vm, av, bv2, i_c(inst)); // B 轨 dst（ISEQ 同款）
                        base = vm.co->ci->base;
                        t = base[i_c(inst)] == VAL_TRUE;
                        reentered = true;
                    }
                    if (t) {
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false); // 跳过后继 JMP
                            reentered = true;
                        }
                        pc += 1;
                    } else {
                        base[i_c(inst)] = VAL_FALSE;
                    }
                    if (reentered) {
                        VM_BREAK();
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(FCMPNE) {
                    Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
                    bool t, reentered = false;
                    if (v_is_int(av) && v_is_int(bv2)) {
                        t = v_int(av) != v_int(bv2);
                    } else if (v_is_double(av) && v_is_double(bv2)) {
                        t = v_dbl(av) != v_dbl(bv2);
                    } else {
                        SAVE_PC();
                        chk_def(vm, av);
                        chk_def(vm, bv2);
                        pyl_ne(vm, av, bv2, i_c(inst)); // B 轨 dst（ISNE 同款）
                        base = vm.co->ci->base;
                        t = base[i_c(inst)] == VAL_TRUE;
                        reentered = true;
                    }
                    if (t) {
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false); // 跳过后继 JMP
                            reentered = true;
                        }
                        pc += 1;
                    } else {
                        base[i_c(inst)] = VAL_FALSE;
                    }
                    if (reentered) {
                        VM_BREAK();
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(TOSTR) { // k=0 str / k=1 repr
                    bool is_repr = i_k(inst) != 0;
                    Value v = R(i_b(inst));
                    if (__builtin_expect(v == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, v);
                    }
                    if (!is_repr && v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
                        R(i_a(inst)) = v; // str 直通（无 GC 点）
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    Str *s = nullptr; // R12：创建即 nullptr
                    if (v_is_int(v))
                        s = int_to_str(vm, v_int(v));
                    else if (v_is_double(v))
                        s = dbl_repr(vm, v_dbl(v));
                    else
                        s = is_repr ? pyl_repr(vm, v) : pyl_strvalue(vm, v); // 可重入（__repr__/__str__）——B 轨 dst
                    // pyl_strvalue/pyl_repr 后 base 可能陈旧：恒稳写（与 GETFIELD kind3 同型）
                    vm.co->ci->base[i_a(inst)] = v_ptrv(s);
                    VM_BREAK();
                }
                VM_CASE(SETFIELD) {
                    Value obj = R(i_b(inst));
                    if (__builtin_expect(obj == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, obj);
                    }
                    uint32_t kx = (ext << 8) | i_c(inst);
                    ext = 0; // EXTEND 高位拼低 8 位；随即清零
                    Str *name = kname_at(vm, ci, pc, proto, kx);
                    Value val = R(i_a(inst));
                    if (__builtin_expect(val == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, val);
                    }
                    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                        Instance *in = (Instance *)v_ptr(obj);
                        Type *t = in->type;
                        ICSlot *ic = ics_at_save(vm, ci, pc, proto, (uint32_t)(pc - 1 - proto->code));
                        if (ic_slot_live(vm, *ic)) {
                            uint64_t ver_type = type_mro_stamp(vm, t);
                            switch (ic->kind) {
                            case 6: {
                                if (!in->attrs && ic->key2 == (uintptr_t)name && ic->ver1 == ver_type &&
                                    ic->key1) {
                                    Shape *tgt = (Shape *)(ic->key1 & ~IC_PTR_BIT);
                                    uint32_t sl = ic->aux;
                                    bool direct = in->shape == tgt;
                                    bool trans = false;
                                    if (!direct) {
                                        trans = in->shape ? (in->shape == tgt->parent)
                                                          : (tgt->parent != nullptr &&
                                                             tgt->parent == in->type->shape_root);
                                        if (trans && !(tgt->key && (tgt->key == name || str_eq(tgt->key, name))))
                                            trans = false;
                                    }
                                    if (direct || trans) {
                                        if (trans && !in->slots) {
                                            in->slots = in->inline_slots;
                                            uint32_t cap = inst_inline_cap(in);
                                            for (uint32_t k = 0; k < cap; k++)
                                                in->slots[k] = VAL_UNDEF;
                                            inst_set_cap(in, cap);
                                        }
                                        if (in->slots && sl < inst_cap(in)) {
                                            if (trans) {
                                                // 新键/空布局转移：先提交 shape（含 OLD→幼年屏障），再写槽
                                                in->shape = tgt;
                                                gc_barrier(vm, (GCObject *)in, v_ptrv(tgt));
                                            }
                                            vm.ic_hits++;
                                            in->slots[sl] = val;
                                            in->attrs_version++;
                                            gc_barrier_chunk(vm, (GCObject *)in, sl >> 6, val);
                                            DISPATCH_NEXT();
                                        }
                                    }
                                }
                                break;
                            }
                            case 4: {
                                uint32_t ver_gen = ic_attr_ver(in);
                                if (ic->key1 == ic_ptr_key((GCObject *)in) && ic->key2 == (uintptr_t)name &&
                                    ic->ver1 == ver_type && ic->ver2 == ver_gen && !(in->attrs && in->attrs->generic)) {
                                    uint32_t ei = ic->aux;
                                    if (in->attrs && ei < in->attrs->esize) {
                                        Entry &e = in->attrs->entries[ei];
                                        if (e.k == v_ptrv(name)) {
                                            vm.ic_hits++;
                                            e.v = val;
                                            in->attrs->version++;
                                            gc_barrier_chunk(vm, (GCObject *)in->attrs, ei >> 6,
                                                             val); // 仅标该条目所在脏块
                                            DISPATCH_NEXT();
                                        }
                                    }
                                }
                                break;
                            }
                            case 13: {
                                if (!vm_is_special_inst_attr(name) && ic->key1 == ic_ptr_key((GCObject *)t) &&
                                    ic->key2 == (uintptr_t)name && (uint32_t)(ic->ver1 >> 32) == vm.type_dict_epoch &&
                                    (uint32_t)ic->ver1 == (uint32_t)ver_type) {
                                    DescrCacheEntry *ce =
                                        &t->descr_cache[str_hash_lazy(name) & (TYPE_DESCR_CACHE_SLOTS - 1)];
                                    if (ce->name == name && ce->epoch == vm.type_dict_epoch &&
                                        (ce->kind & TF_HAS_SET) && ce->set_fn != VAL_UNDEF) {
                                        SAVE_PC();
                                        vm.ic_hits++;
                                        if (v_is_ptr(ce->descr) && v_ptr(ce->descr)->tt == T_WRAPPER &&
                                            ((Wrapper *)v_ptr(ce->descr))->kind == W_PROPERTY) {
                                            Value fset = ((Wrapper *)v_ptr(ce->descr))->b;
                                            if (vm.mon_any == 0 && v_is_ptr(fset) &&
                                                v_ptr(fset)->tt == T_FUNCTION) {
                                                Function *sf = (Function *)v_ptr(fset);
                                                Proto *sp = sf->p;
                                                if (!(sp->flags & PF_GENERATOR) && sp->numparams == 2 &&
                                                    !sp->is_vararg && !sp->has_kwargs && sp->nkwonly == 0) {
                                                    uint32_t ab = (uint32_t)(base - vm.co->vs.slots);
                                                    uint32_t ai[2] = {ab + (uint32_t)i_b(inst), ab + (uint32_t)i_a(inst)};
                                                    Frame *nci = vm_push_cont(vm, sf, ai, 2, 0xFFFFFFFFu);
                                                    ci = nci;
                                                    base = nci->base;
                                                    proto = nci->proto;
                                                    pc = proto->code;
                                                    DISPATCH_NEXT();
                                                }
                                            }
                                        }
                                        pyl_descr_set_call_fn(vm, ce->descr, ce->set_fn, obj, val);
                                        base = vm.co->ci->base;
                                        continue;
                                    }
                                }
                                break;
                            }
                            default:
                                break;
                            }
                        }
                        SAVE_PC();
                        vm_op_setfield_inst_slow(vm, obj, name, val, ic);
                        VM_BREAK();
                    }
                    SAVE_PC();
                    vm_op_setfield_gen_slow(vm, obj, name, val);
                    VM_BREAK();
                }
                VM_CASE(GETTABLE) {
                    Value ov = base[i_b(inst)], kv = base[i_c(inst)];
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
                        List *l = (List *)v_ptr(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += l->size;
                        if (idx < 0 || idx >= (int64_t)l->size) {
                            if (__builtin_expect(vm.mon_any == 0, 1)) {
                                uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                                if (vm_local_raise_msg(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_INDEX,
                                                       "list index out of range", fault, ci, base, proto, pc)) {
                                    ext = 0;
                                    VM_BREAK();
                                }
                            }
                            VM_RAISE_IN_VM(EXC_INDEX, "list index out of range");
                        }
                        R(i_a(inst)) = l->items[idx];
                        DISPATCH_NEXT(); // list+int 快路径：纯寄存器/载荷读
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_TUPLE && v_is_int(kv)) {
                        Tuple *t = (Tuple *)v_ptr(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += t->len;
                        if (idx < 0 || idx >= (int64_t)t->len) {
                            if (__builtin_expect(vm.mon_any == 0, 1)) {
                                uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                                if (vm_local_raise_msg(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_INDEX,
                                                       "tuple index out of range", fault, ci, base, proto, pc)) {
                                    ext = 0;
                                    VM_BREAK();
                                }
                            }
                            VM_RAISE_IN_VM(EXC_INDEX, "tuple index out of range");
                        }
                        R(i_a(inst)) = t->items[idx];
                        DISPATCH_NEXT(); // tuple+int 快路径
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_STR && v_is_int(kv)) {
                        Value outv;
                        if (pyl_str_try_getitem(vm, (Str *)v_ptr(ov), v_int(kv), &outv)) {
                            R(i_a(inst)) = outv;
                            DISPATCH_NEXT(); // str[int] 热读：ASCII 单例/侧表缓存+单字符快建
                        }
                    }
                    if (v_is_ptr(ov) && (v_ptr(ov)->tt == T_BYTES || v_ptr(ov)->tt == T_BYTEARRAY) && v_is_int(kv)) {
                        uint32_t n = v_bl_len(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += (int64_t)n;
                        if (idx >= 0 && idx < (int64_t)n) {
                            R(i_a(inst)) = v_int48(v_bl_data(ov)[idx]);
                            DISPATCH_NEXT(); // bytes/bytearray[int]：纯 int48 返回
                        }
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_int(kv)) {
                        Value outv;
                        if (dict_try_get_fast((Dict *)v_ptr(ov), kv, &outv)) {
                            R(i_a(inst)) = outv;
                            DISPATCH_NEXT(); // dict[int] 热读：单次探测命中，纯寄存器写
                        }
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
                        Dict *d = (Dict *)v_ptr(ov);
                        Str *key = (Str *)v_ptr(kv);
                        ICSlot *ic = ics_at_save(vm, ci, pc, proto, (uint32_t)(pc - 1 - proto->code));
                        // kind10：dict[str] 读槽缓存（key1=dict 地址，key2=key*，ver1=dict->gen，aux=entry）。
                        // 值变更不 bump gen → 命中直读 entries[ei].v 恒为最新；新键/删除/rehash bump gen，
                        // 且命中还要求 entries[ei].k 与当前 key 同一对象——结构变动至多退化为未命中。
                        if (ic_slot_live(vm, *ic) && ic->kind == 10 &&
                            ic->key1 == ic_ptr_key((GCObject *)d) && ic->key2 == (uintptr_t)key && ic->ver1 == d->gen) {
                            uint32_t ei = ic->aux;
                            if (ei < d->esize && d->entries[ei].k == v_ptrv(key)) {
                                vm.ic_hits++;
                                R(i_a(inst)) = d->entries[ei].v;
                                DISPATCH_NEXT(); // 纯寄存器读：无分配/无重入
                            }
                        }
                        // 精确非 generic dict[str]：先走纯探测；未命中且当前帧有 try handler 时直接本地落点 KeyError
                        if (!d->generic) {
                            Value outv;
                            uint32_t ei = 0;
                            bool hit = dict_try_get_fast(d, kv, &outv, &ei);
                            if (!hit) {
                                // 探测环遇异型键（如 int/float 与 str 碰撞）：交回 str 专用探测（无用户代码）
                                if (dict_get_str(vm, ::pyl::root_arg(vm, d), key, &outv)) {
                                    base = vm.co->ci->base;
                                    d = (Dict *)v_ptr(base[i_b(inst)]);
                                    key = (Str *)v_ptr(base[i_c(inst)]);
                                    R(i_a(inst)) = outv;
                                    int32_t ei2 = dict_find_index_str(vm, ::pyl::root_arg(vm, d), key);
                                    if (ei2 >= 0) {
                                        ic->key1 = ic_ptr_key((GCObject *)d);
                                        ic->key2 = (uintptr_t)key;
                                        ic->ver1 = d->gen;
                                        ic->aux = (uint32_t)ei2;
                                        ic->kind = 10;
                                        ic_fill(vm, ic);
                                    }
                                    DISPATCH_NEXT();
                                }
                            } else {
                                // 非 generic：单次探测命中，随后从寄存器槽重取 d/key 回填 IC 再写目标槽
                                // （目标寄存器 A 可能复用 B/C，先写会覆盖字典/键）。
                                base = vm.co->ci->base;
                                d = (Dict *)v_ptr(base[i_b(inst)]);
                                key = (Str *)v_ptr(base[i_c(inst)]);
                                R(i_a(inst)) = outv;
                                ic->key1 = ic_ptr_key((GCObject *)d);
                                ic->key2 = (uintptr_t)key;
                                ic->ver1 = d->gen;
                                ic->aux = ei;
                                ic->kind = 10;
                                ic_fill(vm, ic);
                                DISPATCH_NEXT();
                            }
                            if (__builtin_expect(vm.mon_any == 0, 1)) {
                                uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                                if (vm_local_handler_covers(proto, fault)) {
                                    SAVE_PC();
                                    Str *r = pyl_repr(vm, kv);
                                    if (vm_local_raise_fmt(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_KEY,
                                                           fault, ci, base, proto, pc, "%s", r->data)) {
                                        ext = 0;
                                        VM_BREAK();
                                    }
                                }
                                // 当前帧无 handler：继续沿帧链展开，避免抛 C++ 异常
                                SAVE_PC();
                                Str *r = pyl_repr(vm, kv);
                                VM_RAISE_IN_VM_FMT(EXC_KEY, "%s", r->data);
                            }
                        }
                        SAVE_PC();
                        pyl_getitem(vm, ov, kv, i_a(inst)); // 慢路径（含 KeyError 语义）
                        base = vm.co->ci->base;
                        ov = base[i_b(inst)];
                        kv = base[i_c(inst)];
                        if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
                            d = (Dict *)v_ptr(ov);
                            key = (Str *)v_ptr(kv);
                            // generic 表走 dict_find_index → 键 __eq__ 可重入（搬迁 GC + 搬栈）：d 会在调用中失效。
                            // 非 generic 是纯 memcmp 快路径（无重入），才可在外层裸指针上回填 IC。
                            if (d->generic)
                                continue;
                            int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, d), key);
                            if (ei >= 0) {
                                ic->key1 = ic_ptr_key((GCObject *)d);
                                ic->key2 = (uintptr_t)key;
                                ic->ver1 = d->gen;
                                ic->aux = (uint32_t)ei;
                                ic->kind = 10;
                                ic_fill(vm, ic);
                            }
                        }
                        continue;
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DEQUE && v_is_int(kv)) {
                        Deque *dq = (Deque *)v_ptr(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += (int64_t)dq->size;
                        if (idx >= 0 && idx < (int64_t)dq->size) {
                            R(i_a(inst)) = dq->items[(dq->head + (uint32_t)idx) & (dq->cap - 1)];
                            DISPATCH_NEXT();
                        }
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DEFAULTDICT &&
                        (v_is_int(kv) || (v_is_ptr(kv) && v_ptr(kv)->tt == T_STR))) {
                        DefaultDict *dd = (DefaultDict *)v_ptr(ov);
                        if (dd->d && !dd->d->generic) {
                            Value out;
                            bool hit = dict_try_get_fast(dd->d, kv, &out);
                            if (!hit)
                                hit = dict_get(vm, ::pyl::root_arg(vm, dd->d), kv, &out);
                            if (hit) {
                                base = vm.co->ci->base;
                                ov = base[i_b(inst)];
                                kv = base[i_c(inst)];
                                R(i_a(inst)) = out;
                                DISPATCH_NEXT();
                            }
                            SAVE_PC();
                            Value mv = pyl_defaultdict_missing(vm, ov, kv);
                            base = vm.co->ci->base;
                            R(i_a(inst)) = mv;
                            VM_BREAK();
                        }
                    }
                    SAVE_PC();
                    chk_def(vm, R(i_b(inst)));
                    chk_def(vm, R(i_c(inst)));
                    if (vm.mon_any == 0 && v_is_ptr(ov) && v_ptr(ov)->tt == T_INSTANCE) {
                        Type *ot = ((Instance *)v_ptr(ov))->type;
                        Value f = type_find_attr(vm, ot, pyl_rstr(vm, RID_GETITEM));
                        base = vm.co->ci->base;
                        ov = base[i_b(inst)];
                        kv = base[i_c(inst)];
                        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                            Function *gf = (Function *)v_ptr(f);
                            Proto *gp = gf->p;
                            if (!(gp->flags & PF_GENERATOR) && gp->numparams == 2 && !gp->is_vararg &&
                                !gp->has_kwargs && gp->nkwonly == 0) {
                                uint32_t ab = (uint32_t)(base - vm.co->vs.slots);
                                uint32_t ai[2] = {ab + (uint32_t)i_b(inst), ab + (uint32_t)i_c(inst)};
                                Frame *nci = vm_push_cont(vm, gf, ai, 2, ab + (uint32_t)i_a(inst));
                                ci = nci;
                                base = nci->base;
                                proto = nci->proto;
                                pc = proto->code;
                                DISPATCH_NEXT();
                            }
                        }
                    }
                    pyl_getitem(vm, ov, kv, i_a(inst)); // B 轨 dst
                    base = vm.co->ci->base;             // 用户 __getitem__ 可搬栈
                    continue;
                }
                VM_CASE(SETTABLE) {
                    Value ov = R(i_a(inst)), kv = R(i_b(inst)), vv = R(i_c(inst));
                    if (__builtin_expect(vv == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, vv);
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
                        List *l = (List *)v_ptr(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += l->size;
                        if (idx < 0 || idx >= (int64_t)l->size) {
                            VM_RAISE_IN_VM(EXC_INDEX, "list assignment index out of range");
                        }
                        list_observe_val(l, vv);
                        l->items[idx] = vv;
                        gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)(idx >> 6), vv);
                        DISPATCH_NEXT(); // list+int 快路径：纯寄存器/载荷写
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_int(kv)) {
                        if (dict_try_set_fast(vm, (Dict *)v_ptr(ov), kv, vv) != 0)
                            DISPATCH_NEXT(); // dict[int] 热写：单次探测覆盖/插入（无分配）
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
                        Dict *d = (Dict *)v_ptr(ov);
                        Str *key = (Str *)v_ptr(kv);
                        ICSlot *ic = ics_at_save(vm, ci, pc, proto, (uint32_t)(pc - 1 - proto->code));
                        // kind11：dict[str] 写槽缓存（字段同 kind10）。命中直写 + version++（保持 dict
                        // 内容版本语义）+ 写屏障；结构变动（gen 变/条目身份不符）走一次性快探测。
                        if (ic_slot_live(vm, *ic) && ic->kind == 11 &&
                            ic->key1 == ic_ptr_key((GCObject *)d) && ic->key2 == (uintptr_t)key && ic->ver1 == d->gen) {
                            uint32_t ei = ic->aux;
                            if (ei < d->esize && d->entries[ei].k == v_ptrv(key)) {
                                vm.ic_hits++;
                                d->entries[ei].v = vv;
                                d->version++;
                                gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, vv);
                                DISPATCH_NEXT();
                            }
                        }
                        if (!d->generic) {
                            uint32_t ei = 0;
                            int sr = dict_try_set_fast(vm, d, kv, vv, &ei);
                            if (sr != 0) {
                                if (sr == 1) {
                                    ic->key1 = ic_ptr_key((GCObject *)d);
                                    ic->key2 = (uintptr_t)key;
                                    ic->ver1 = d->gen;
                                    ic->aux = ei;
                                    ic->kind = 11;
                                    ic_fill(vm, ic);
                                }
                                DISPATCH_NEXT();
                            }
                        }
                        SAVE_PC();
                        pyl_setitem(vm, ov, kv, vv);
                        base = vm.co->ci->base;
                        ov = base[i_a(inst)];
                        kv = base[i_b(inst)];
                        if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
                            d = (Dict *)v_ptr(ov);
                            key = (Str *)v_ptr(kv);
                            // 同 GETTABLE kind10：generic 表的查找可重入，裸 d 在调用中会失效
                            if (d->generic)
                                continue;
                            int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, d), key);
                            if (ei >= 0) {
                                ic->key1 = ic_ptr_key((GCObject *)d);
                                ic->key2 = (uintptr_t)key;
                                ic->ver1 = d->gen;
                                ic->aux = (uint32_t)ei;
                                ic->kind = 11;
                                ic_fill(vm, ic);
                            }
                        }
                        continue;
                    }
                    SAVE_PC();
                    chk_def(vm, R(i_a(inst)));
                    chk_def(vm, R(i_b(inst)));
                    pyl_setitem(vm, ov, kv, vv);
                    base = vm.co->ci->base; // 用户 __setitem__ 可搬栈
                    continue;
                }
                VM_CASE(SELF) {
                    Value obj = R(i_b(inst));
                    if (__builtin_expect(obj == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, obj);
                    }
                    uint32_t kx = (ext << 8) | i_c(inst);
                    ext = 0;
                    Str *name = kname_at(vm, ci, pc, proto, kx);
                    uintptr_t fp_m = 0;
                    uint64_t ver_type = 0;
                    uint32_t ver_attrs = 0;
                    ICSlot *ic = ics_at_save(vm, ci, pc, proto, (uint32_t)(pc - 1 - proto->code));
                    if (ic_slot_live(vm, *ic)) {
                        switch (ic->kind) {
                        case 6:
                        case 7: {
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                                Instance *in0 = (Instance *)v_ptr(obj);
                                if (!in0->attrs && ic->key2 == (uintptr_t)name && ic->key1 == ic_shape_key(in0) &&
                                    ic->ver1 == type_mro_stamp(vm, in0->type)) {
                                    if (ic->kind == 6) {
                                        uint32_t sl = ic->aux;
                                        Value sv = (in0->slots && sl < inst_cap(in0)) ? in0->slots[sl] : VAL_UNDEF;
                                        if (sv != VAL_UNDEF) {
                                            vm.ic_hits++;
                                            R(i_a(inst)) = sv;
                                            R(i_a(inst) + 1) = VAL_NOSELF;
                                            DISPATCH_NEXT();
                                        }
                                    } else {
                                        vm.ic_hits++;
                                        R(i_a(inst)) = ic->val;
                                        R(i_a(inst) + 1) = (ic->ver2 & 1) ? obj : VAL_NOSELF;
                                        DISPATCH_NEXT();
                                    }
                                }
                            }
                            break;
                        }
                        case 1: {
                            bool gen_attrs = false;
                            if (v_is_ptr(obj)) {
                                GCObject *o = v_ptr(obj);
                                if (o->tt == T_INSTANCE) {
                                    Instance *in = (Instance *)o;
                                    fp_m = ic_ptr_key((const GCObject *)in->type);
                                    ver_type = type_mro_stamp(vm, in->type);
                                    gen_attrs = in->attrs && in->attrs->generic;
                                } else {
                                    uintptr_t sub = (o->tt == T_DICTVIEW) ? ((DictView *)o)->kind
                                                    : (o->tt == T_SET)    ? ((Set *)o)->frozen
                                                    : (o->tt == T_BOUND)
                                                        ? (uintptr_t)(v_is_ptr(((Bound *)o)->func) &&
                                                                      v_ptr(((Bound *)o)->func)->tt == T_FUNCTION)
                                                        : 0;
                                    fp_m = (((uintptr_t)o->tt + 1) << 8) | (sub << 16) | 1;
                                }
                            } else {
                                fp_m = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
                            }
                            if (!gen_attrs && ic->key1 == fp_m && ic->key2 == (uintptr_t)name && ic->ver1 == ver_type) {
                                if (!(v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE)) {
                                    // 非实例（内建类型方法，如 str.split/list.append）：无实例字典遮蔽，
                                    // 省 SAVE_PC/inst_attrs_miss_str/重取 base，直接写回方法+self。
                                    vm.ic_hits++;
                                    R(i_a(inst)) = ic->val;
                                    R(i_a(inst) + 1) = obj;
                                    DISPATCH_NEXT();
                                }
                                SAVE_PC();
                                bool miss = inst_attrs_miss_str(vm, obj, name);
                                base = vm.co->ci->base;
                                obj = R(i_b(inst));
                                if (miss) {
                                    vm.ic_hits++;
                                    R(i_a(inst)) = ic->val;
                                    R(i_a(inst) + 1) = obj;
                                    DISPATCH_NEXT();
                                }
                            }
                            break;
                        }
                        case 15: { // OP_SELF on T_SUPER：缓存 MRO 命中原始函数（常规 bind 形态）
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_SUPER) {
                                Super *sp = (Super *)v_ptr(obj);
                                Type *obt = (v_is_ptr(sp->obj) && v_ptr(sp->obj)->tt == T_INSTANCE)
                                                ? ((Instance *)v_ptr(sp->obj))->type
                                                : nullptr;
                                if (!v_is_ptr(sp->bind) && obt && ic->key1 == ic_ptr_key((const GCObject *)sp->cls) &&
                                    ic->key2 == (uintptr_t)name && ic->ver1 == (uintptr_t)obt &&
                                    ic->ver2 == type_mro_stamp(vm, obt)) {
                                    vm.ic_hits++;
                                    R(i_a(inst)) = ic->val;
                                    R(i_a(inst) + 1) = sp->obj;
                                    DISPATCH_NEXT();
                                }
                            }
                            break;
                        }
                        case 16: { // OP_SELF on T_TYPE：classmethod/staticmethod/函数直查缓存
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TYPE) {
                                Type *t16 = (Type *)v_ptr(obj);
                                uint64_t ver16 = ((uint64_t)vm.type_dict_epoch << 32) |
                                                 (uint64_t)(type_mro_stamp(vm, t16) & 0xFFFFFFFFu);
                                if (ic->key1 == ic_ptr_key((const GCObject *)t16) && ic->key2 == (uintptr_t)name &&
                                    ic->ver1 == ver16) {
                                    vm.ic_hits++;
                                    R(i_a(inst)) = ic->val;
                                    R(i_a(inst) + 1) = (ic->ver2 & 1) ? obj : VAL_NOSELF;
                                    DISPATCH_NEXT();
                                }
                            }
                            break;
                        }
                        default:
                            break;
                        }
                    }
                    // super 代理 / 类方法直查（2026-12-26）：免 pyl_getattr 全状态机与 Bound 分配。
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    name = (Str *)v_ptr(proto->k[kx]);
                    if (v_is_ptr(obj)) {
                        GCObject *oo = v_ptr(obj);
                        if (oo->tt == T_SUPER) {
                            SAVE_PC();
                            Super *sp = (Super *)oo;
                            Value fn = VAL_UNDEF, sv = VAL_NONE;
                            if (pyl_super_method_lookup(vm, sp, name, &fn, &sv)) {
                                base = vm.co->ci->base;
                                obj = base[i_b(inst)];
                                name = (Str *)v_ptr(proto->k[kx]);
                                if (v_is_ptr(obj) && v_ptr(obj)->tt == T_SUPER) {
                                    sp = (Super *)v_ptr(obj);
                                    Type *obt = (v_is_ptr(sp->obj) && v_ptr(sp->obj)->tt == T_INSTANCE)
                                                    ? ((Instance *)v_ptr(sp->obj))->type
                                                    : nullptr;
                                    if (obt) {
                                        ic->key1 = ic_ptr_key((const GCObject *)sp->cls);
                                        ic->key2 = (uintptr_t)name;
                                        ic->ver1 = (uintptr_t)obt;
                                        ic->ver2 = type_mro_stamp(vm, obt);
                                        ic->val = fn;
                                        ic->kind = 15;
                                        ic_fill(vm, ic);
                                        gc_barrier(vm, (GCObject *)proto, fn);
                                    }
                                }
                                vm.co->ci->base[i_a(inst)] = fn;
                                vm.co->ci->base[i_a(inst) + 1] = sv;
                                continue;
                            }
                        } else if (oo->tt == T_TYPE) {
                            Type *t16 = (Type *)oo;
                            Type *mt16 = t16->meta ? t16->meta : vm.prim_types[PK_TYPE];
                            if (mt16 == vm.prim_types[PK_TYPE]) {
                                SAVE_PC();
                                Value cv = type_find_attr(vm, t16, name);
                                name = (Str *)v_ptr(proto->k[kx]);
                                Value rawf = VAL_UNDEF;
                                bool needs = false, ok = false;
                                if (v_is_ptr(cv)) {
                                    GCObject *cvo = v_ptr(cv);
                                    if (cvo->tt == T_WRAPPER) {
                                        Wrapper *w = (Wrapper *)cvo;
                                        if (w->kind == W_CLASSMETHOD) {
                                            rawf = w->a;
                                            needs = true;
                                            ok = true;
                                        } else if (w->kind == W_STATICMETHOD) {
                                            rawf = w->a;
                                            ok = true;
                                        }
                                    } else if (cvo->tt == T_FUNCTION || cvo->tt == T_NATIVE) {
                                        rawf = cv;
                                        ok = true;
                                    }
                                }
                                if (ok) {
                                    uint64_t ver16 = ((uint64_t)vm.type_dict_epoch << 32) |
                                                     (uint64_t)(type_mro_stamp(vm, t16) & 0xFFFFFFFFu);
                                    ic->key1 = ic_ptr_key((const GCObject *)t16);
                                    ic->key2 = (uintptr_t)name;
                                    ic->ver1 = ver16;
                                    ic->ver2 = needs ? 1u : 0u;
                                    ic->val = rawf;
                                    ic->kind = 16;
                                    ic_fill(vm, ic);
                                    gc_barrier(vm, (GCObject *)proto, rawf);
                                    base = vm.co->ci->base;
                                    obj = base[i_b(inst)];
                                    vm.co->ci->base[i_a(inst)] = rawf;
                                    vm.co->ci->base[i_a(inst) + 1] = needs ? obj : VAL_NOSELF;
                                    continue;
                                }
                            }
                        }
                    }
                    // 上方判断链可能已重入搬迁；进入慢路径前把 base/obj/name 重取到现态
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    name = (Str *)v_ptr(proto->k[kx]);
                    SAVE_PC();
                    Value raw;
                    int kind = pyl_lookup_attr(vm, obj, name, &raw);
                    // pyl_lookup_attr 可重入（attrs generic 的键 __eq__）：写回/绑定前重取 base、obj 与 name
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    name = (Str *)v_ptr(proto->k[kx]);
                    // 指纹/版本按重入后的现地址重算（同 GETFIELD：旧键 + 新地址代际 = 假命中）
                    if (v_is_ptr(obj)) {
                        GCObject *o2 = v_ptr(obj);
                        if (o2->tt == T_INSTANCE) {
                            Instance *in2 = (Instance *)o2;
                            fp_m = ic_ptr_key((const GCObject *)in2->type);
                            ver_type = type_mro_stamp(vm, in2->type);
                            ver_attrs = ic_attr_ver(in2);
                        } else {
                            uintptr_t sub = (o2->tt == T_DICTVIEW) ? ((DictView *)o2)->kind
                                            : (o2->tt == T_SET)    ? ((Set *)o2)->frozen
                                            : (o2->tt == T_BOUND)
                                                ? (uintptr_t)(v_is_ptr(((Bound *)o2)->func) &&
                                                              v_ptr(((Bound *)o2)->func)->tt == T_FUNCTION)
                                                : 0;
                            fp_m = (((uintptr_t)o2->tt + 1) << 8) | (sub << 16) | 1;
                        }
                    } else {
                        fp_m = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
                    }
                    // pyl_lookup_attr 重入后按现对象重判 generic：generic 表不回填 IC（审计-11 H5/H6）
                    bool gen_now = false;
                    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                        Instance *ing = (Instance *)v_ptr(obj);
                        gen_now = ing->attrs && ing->attrs->generic;
                    }
                    if (kind == 1) { // 类路径函数/native：绑定形态。写回经恒稳 ci
                        // 分配可为 GC 点搬栈——R 的缓存 base 在此不可信；与 GETFIELD 同纪律
                        vm.co->ci->base[i_a(inst)] = raw;
                        vm.co->ci->base[i_a(inst) + 1] = obj;
                        if (!gen_now) {
                            ic->key1 = fp_m;
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = ver_type;
                            ic->ver2 = ver_attrs;
                            ic->val = raw;
                            ic->kind = 1;
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
                                Instance *in = (Instance *)v_ptr(obj);
                                if (!in->attrs) {
                                    ic->key1 = ic_shape_key(in);
                                    ic->ver2 = 1;
                                    ic->kind = 7;
                                }
                            }
                            ic_fill(vm, ic);
                            gc_barrier(vm, (GCObject *)proto, raw);
                        }
                    } else if (kind == 2) { // 实例值/类值：无绑定（CPython：值调用不传 self）
                        vm.co->ci->base[i_a(inst)] = raw;
                        vm.co->ci->base[i_a(inst) + 1] = VAL_NOSELF;
                        if (!gen_now) {
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
                                Instance *in = (Instance *)v_ptr(obj);
                                if (!in->attrs) {
                                    int32_t sl = in->shape ? shape_find_slot(in->shape, name) : -1;
                                    ic->key1 = ic_shape_key(in);
                                    ic->key2 = (uintptr_t)name;
                                    ic->ver1 = ver_type;
                                    ic->ver2 = 0;
                                    if (sl >= 0) {
                                        ic->aux = (uint32_t)sl;
                                        ic->kind = 6;
                                    } else {
                                        ic->val = raw;
                                        ic->kind = 7;
                                        gc_barrier(vm, (GCObject *)proto, raw);
                                    }
                                    ic_fill(vm, ic);
                                }
                            }
                        }
                    } else { // property/classmethod/staticmethod/__getattr__ 等慢路径：全语义取值后无绑定
                        pyl_getattr(vm, obj, name, i_a(inst)); // B 轨 dst 写回（含异常）
                        vm.co->ci->base[i_a(inst) + 1] = VAL_NOSELF;
                    }

                    base = vm.co->ci->base; // 慢路径可重入用户代码
                    continue;
                }

                VM_CASE(NEWLIST) {
                    SAVE_PC();
                    // 按元素数构造：小列表字面量整个内联在对象里（单次分配）
                    uint32_t n = i_b(inst);
                    List *l = n ? pyl_new_list_n(vm, n) : pyl_new_list_tmp(vm);
                    if (n) {
                        // 源寄存器可能在构造期未赋值（crafted .plc / 半压帧残留）：不得把 VAL_UNDEF 收进容器
                        for (uint32_t i = 0; i < n; i++)
                            chk_def(vm, vm.co->ci->base[i_a(inst) + 1 + i]);
                        memcpy(l->items, vm.co->ci->base + i_a(inst) + 1, n * sizeof(Value));
                        l->size = n;
                        ListStrat st = v_is_int(l->items[0]) ? LIST_STRAT_INT48 : (v_is_double(l->items[0]) ? LIST_STRAT_DOUBLE : LIST_STRAT_GENERIC);
                        if (st == LIST_STRAT_INT48) {
                            for (uint32_t i = 1; i < n; i++)
                                if (!v_is_int(l->items[i])) {
                                    st = LIST_STRAT_GENERIC;
                                    break;
                                }
                        } else if (st == LIST_STRAT_DOUBLE) {
                            for (uint32_t i = 1; i < n; i++)
                                if (!v_is_double(l->items[i])) {
                                    st = LIST_STRAT_GENERIC;
                                    break;
                                }
                        }
                        list_set_strat(l, st);
                        // 列表可能以 OLD 出生（GCS_SWEEP/禁搬窗）：批量拷贝后补 OLD→幼年屏障
                        if (gc_fill_barrier_needed(vm, (GCObject *)l))
                            for (uint32_t i = 0; i < n; i++)
                                gc_barrier(vm, (GCObject *)l, l->items[i]);
                    }
                    vm.co->ci->base[i_a(inst)] = v_ptrv(l);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(LIST_APPEND) {
                    SAVE_PC();
                    Value lv = R(i_a(inst)), ev = R(i_b(inst));
                    chk_def(vm, ev);
                    if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
                        pyl_error(vm, EXC_RUNTIME, "LIST_APPEND expects list");
                    list_push(vm, (List *)v_ptr(lv), ev);
                    gc_safepoint_blocked(vm); // 分配 handler 尾随 safepoint（批量字面量逐项仍受控）
                    VM_BREAK();
                }
                VM_CASE(NEWTUPLE) {
                    uint32_t n = i_b(inst);
                    if (n == 0 && vm.empty_tuple) { // 空元组单例：零分配、无重入
                        R(i_a(inst)) = v_ptrv(vm.empty_tuple);
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    // 分配不搬栈；源与写回经恒稳 vm.co->ci 取（B 轨同型，CLOSURE 先例）
                    Tuple *t = (Tuple *)gc_alloc_tmp(vm, T_TUPLE, sizeof(Tuple) + n * sizeof(Value));
                    t->len = n;
                    t->hash_ok = 0;
                    t->hash = 0;
                    if (n) {
                        for (uint32_t i = 0; i < n; i++)
                            chk_def(vm, vm.co->ci->base[i_a(inst) + 1 + i]);
                        memcpy(t->items, vm.co->ci->base + i_a(inst) + 1, n * sizeof(Value));
                        // 元组可能以 OLD 出生（GCS_SWEEP/禁搬窗/超大）：批量拷贝后补 OLD→幼年屏障
                        if (gc_fill_barrier_needed(vm, (GCObject *)t))
                            for (uint32_t i = 0; i < n; i++)
                                gc_barrier(vm, (GCObject *)t, t->items[i]);
                    }
                    vm.co->ci->base[i_a(inst)] = v_ptrv(t);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(NEWDICT) {
                    SAVE_PC();
                    Dict *d = pyl_new_dict_tmp(vm);
                    uint32_t n = i_b(inst);
                    uint32_t cap = i_c(inst); // C=预留条目数（codegen 字面量；crafted .plc 恒 0）
                    if (n == 0 && cap <= DICT_INLINE_ECAP) {
                        R(i_a(inst)) = v_ptrv(d);
                        if (__builtin_expect(gc_backedge_due(vm), 0)) {
                            gc_safepoint_blocked(vm);
                            if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                                if (pyl_green_preempt_take(vm, pc, ci))
                                    return ExecOutcome{VAL_NONE, 1};
                            }
                            VM_BREAK();
                        }
                        DISPATCH_NEXT();
                    }
                    if (cap)
                        dict_reserve(vm, ::pyl::root_arg(vm, d), cap); // 纯 payload 分配：无 GC 点，d 不入根
                    if (n) {
                        // 本循环形态仅 crafted .plc 可达；dict_set 实例键重入下 d 与操作数均须护
                        uint32_t pin = gc_pin(vm, v_ptrv(d));
                        for (uint32_t i = 0; i < n; i++) { // B 轨：操作数经恒稳 ci 重取（重入可搬栈）
                            Value k = ci->base[i_a(inst) + 1 + i * 2];
                            Value v = ci->base[i_a(inst) + 2 + i * 2];
                            chk_def(vm, k);
                            chk_def(vm, v);
                            dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(vm.co->roots[pin])), k, v);
                        }
                        d = (Dict *)v_ptr(vm.co->roots[pin]);
                        gc_unpin(vm, pin);
                        ci->base[i_a(inst)] = v_ptrv(d);
                    } else {
                        R(i_a(inst)) = v_ptrv(d);
                    }
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(MISC) { // 冷指令二级分派：C=子操作码（MiscSub）
                    uint8_t sub = i_c(inst);
                    if (sub == MISC_NEWSET) {
                        SAVE_PC();
                        Set *s = pyl_new_set_tmp(vm, false);
                        if (i_b(inst))
                            dict_reserve(vm, ::pyl::root_arg(vm, s->items), i_b(inst)); // 字面量已知元素数（原 C 移入 B）
                        R(i_a(inst)) = v_ptrv(s); // pyl_new_set 内只有分配——不搬栈，缓存 base 有效
                        gc_safepoint_blocked(vm);
                        VM_BREAK();
                    } else if (sub == MISC_SET_INSERT) {
                        SAVE_PC();
                        Value ev = R(i_b(inst));
                        chk_def(vm, ev);
                        Value sv = R(i_a(inst));
                        if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_SET))
                            pyl_error(vm, EXC_RUNTIME, "SET_INSERT expects set");
                        Set *ss = (Set *)v_ptr(sv);
                        if (!ss->frozen && dict_try_set_fast(vm, ss->items, ev, VAL_NONE) != 0) {
                            // 快路径无分配/无重入：不触发分配 handler 尾部 safepoint（下一条分配指令仍会轮询）
                        } else {
                            set_add(vm, ::pyl::root_arg(vm, (Set *)v_ptr(sv)), ev);
                            gc_safepoint_blocked(vm); // 分配 handler 尾随 safepoint（set_add 可 rehash 分配）
                        }
                        VM_BREAK();
                    } else if (sub == MISC_RAISE) {
                        SAVE_PC();
                        if (!i_k(inst)) {
                            Value v = base[i_a(inst)];
                            chk_def(vm, v);
                            if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE && exc_is(vm, v, EXC_BASE)) {
                                if (__builtin_expect(vm.mon_any == 0, 1)) {
                                    uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                                    if (vm_try_land_same_frame(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, v, fault,
                                                               ci, base, proto, pc)) {
                                        ext = 0;
                                        VM_BREAK();
                                    }
                                }
                                VM_RAISE_IN_VM_EXC(v);
                            }
                            if (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE && type_is_exc_base(vm, (Type *)v_ptr(v))) {
                                Value exc_inst = pyl_call(vm, v, nullptr, 0);
                                if (v_is_ptr(exc_inst) && v_ptr(exc_inst)->tt == T_INSTANCE &&
                                    exc_is(vm, exc_inst, EXC_BASE)) {
                                    if (__builtin_expect(vm.mon_any == 0, 1)) {
                                        uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                                        if (vm_try_land_same_frame(vm, entry_co, roots_n0, addr_root_n0, mon_cb0,
                                                                   exc_inst, fault, ci, base, proto, pc)) {
                                            ext = 0;
                                            VM_BREAK();
                                        }
                                    }
                                    VM_RAISE_IN_VM_EXC(exc_inst);
                                }
                            }
                        }
                        vm_op_raise(vm, inst);
                    } else if (sub == MISC_RERAISE) {
                        SAVE_PC();
                        vm.mon_reraise = 1; // 调试：落点按 RERAISE 事件分发（而非 RAISE）
                        Value ev;
                        if (i_k(inst)) {
                            // 裸 raise：运行期取当前活跃异常（当前帧或调用链上 except/finally 处理中的异常）
                            ev = find_active_exc(vm);
                            if (ev == VAL_NONE)
                                VM_RAISE_IN_VM(EXC_RUNTIME, "No active exception to reraise");
                        } else {
                            ev = R(i_a(inst));
                            chk_def(vm, ev); // 异常寄存器可能未初始化
                        }
                        VM_RAISE_IN_VM_EXC(ev);
                    } else if (sub == MISC_YIELD_FROM) {
                        SAVE_PC();
                        uint32_t a = i_a(inst);
                        Value itv = base[a];
                        Value sendv = base[a + 1];
                        chk_def(vm, itv);
                        Value outv;
                        int st = pyl_yield_from_step(vm, itv, sendv, &outv);
                        base = vm.co->ci->base; // 子侧用户代码/GC 可搬栈
                        base[a + 2] = outv;
                        base[a + 3] = (st == 1) ? VAL_TRUE : VAL_FALSE;
                        VM_BREAK();
                    } else if (sub == MISC_YIELD) {
                        SAVE_PC();
                        Coroutine *co = vm.co;
                        if (!co->prev || (!vm.resume_top && !co->inline_foriter))
                            pyl_error(vm, EXC_RUNTIME, "yield outside generator");
                        if (!co->inline_foriter && vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
                            pyl_error(vm, EXC_RUNTIME, "cannot yield across a native call boundary");
                        Value yv = R(i_a(inst));
                        chk_def(vm, yv);
                        if (__builtin_expect(vm.mon_any != 0, 0)) {
                            mon_yield_event(vm, proto, (uint32_t)(pc - 1 - proto->code), yv); // 指令偏移（pc 已指向下一条）
                            ci = vm.co->ci;
                            base = ci->base;
                            proto = ci->proto;
                            yv = R(i_a(inst));
                        }
                        co->pc = pc;
                        co->ci = ci;
                        co->status = CO_SUSPENDED;
                        if (__builtin_expect(co->inline_foriter != 0, 1)) {
                            co->inline_foriter = 0;
                            if (!co->finalizer_registered && vm.gc.heap) {
                                vm.gc.heap->note_old_finalizable((GCObject *)co);
                                co->finalizer_registered = 1;
                            }
                            Coroutine *caller = co->prev;
                            co->prev = nullptr;
                            co->saved_last_exc = vm.last_exc;
                            gc_barrier(vm, (GCObject *)co, co->saved_last_exc);
                            vm.last_exc = caller->saved_last_exc;
                            caller->saved_last_exc = VAL_NONE;
                            caller->status = CO_RUNNING;
                            vm.co = caller;
                            caller->vs.slots[co->inline_ret_slot] = yv;
                            ci = caller->ci;
                            base = ci->base;
                            proto = ci->proto;
                            pc = caller->pc + 1;
                            DISPATCH_NEXT();
                        }
                        // 【2026-11-22 结构化退役】gc_suspend_touch 删除
                        co->yield_value = yv;
                        gc_barrier(vm, (GCObject *)co, co->yield_value);
                        co->err_flag = 0;
                        Coroutine *caller = co->prev;
                        caller->status = CO_RUNNING;
                        vm.co = caller;
                        // 正常让出：以状态码返回传递（不再走 C++ 异常展开），由 pyl_resume 统一收口。
                        return ExecOutcome{co->yield_value, 1};
                    } else if (sub == MISC_RESUMEVAL) {
                        R(i_a(inst)) = vm.co->resume_arg;
                        DISPATCH_NEXT();
                    } else if (sub == MISC_CLOSE) {
                        close_upvals_from(vm, base + i_a(inst));
                        DISPATCH_NEXT();
                    } else {
                        SAVE_PC();
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: bad MISC subop %d", (int)sub);
                    }
                }
                VM_CASE(DICT_INSERT) {
                    Value kv = R(i_b(inst)), vv = R(i_c(inst));
                    if (!(i_k(inst) && vv == VAL_UNDEF)) {
                        Value dv = R(i_a(inst));
                        // 字面量/类体插入：int48/str 键 + 非 generic + 无扩容需求时单次探测直写（无分配/无 safepoint）
                        if (kv != VAL_UNDEF && vv != VAL_UNDEF && v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT &&
                            dict_try_set_fast(vm, (Dict *)v_ptr(dv), kv, vv) != 0)
                            DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (!(i_k(inst) && vv == VAL_UNDEF)) {
                        chk_def(vm, kv);
                        chk_def(vm, vv);
                        Value dv = R(i_a(inst));
                        if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT))
                            pyl_error(vm, EXC_RUNTIME, "DICT_INSERT expects dict");
                        dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(dv)), kv, vv);
                    }
                    gc_safepoint_blocked(vm); // 分配 handler 尾随 safepoint（dict_set 可 rehash 分配）
                    VM_BREAK();
                }
                VM_CASE(SETDEF) { // k=0 位置默认表 / k=1 仅关键字默认表
                    SAVE_PC();
                    Value fnv = R(i_a(inst)), defv = R(i_b(inst));
                    if (!(v_is_ptr(fnv) && v_ptr(fnv)->tt == T_FUNCTION && v_is_ptr(defv) && v_ptr(defv)->tt == T_LIST))
                        pyl_error(vm, EXC_RUNTIME, i_k(inst) ? "SETKWDEF expects function and list"
                                                             : "SETDEF expects function and list");
                    Function *fn = (Function *)v_ptr(fnv);
                    if (i_k(inst))
                        fn->kw_defaults = (List *)v_ptr(defv);
                    else
                        fn->defaults = (List *)v_ptr(defv);
                    gc_barrier(vm, (GCObject *)fn, defv);
                    DISPATCH_NEXT();
                }

                VM_CASE(CLOSURE) {
                    SAVE_PC();
                    uint32_t bx = i_bx(inst);
                    if (bx >= proto->nprotos)
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: proto index out of range");
                    Proto *child = proto->protos[bx];
                    Function *fn =
                        (Function *)gc_alloc_tmp(vm, T_FUNCTION, sizeof(Function) + child->nupvals * sizeof(Upvalue *));
                    fn->p = child;
                    // fn 可能以 OLD 出生（GCS_PROPAGATE 窗口）：Proto 虽不可搬但可为幼年非 young 对象，
                    // 老函数持幼年 Proto 必须走写屏障（PROPAGATE 期同时是标记屏障）。
                    gc_barrier(vm, (GCObject *)fn, v_ptrv(child));
                    fn->nupvals = child->nupvals;
                    fn->defaults = nullptr;
                    fn->kw_defaults = nullptr;
                    fn->attrs = nullptr; // 函数属性字典：惰性建
                    fn->slots = nullptr; // 槽位属性覆写：惰性建
                    fn->upvals = (Upvalue **)((char *)fn + sizeof(Function));
                    Function *parent = (Function *)v_ptr(*ci->func);
                    // 半建 fn 在 find_open_upval 分配期间无根——分配不触发回收，无需 pin；槽下标经恒稳 ci 取（B 轨同型）
                    for (uint32_t i = 0; i < child->nupvals; i++) {
                        UpvalDesc *d = &child->upvals[i];
                        if (d->instack)
                            fn->upvals[i] = find_open_upval(vm, (uint32_t)(ci->base - vm.co->vs.slots) + d->idx);
                        else
                            fn->upvals[i] = parent->upvals[d->idx];
                    }
                    // fn 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：UPVAL 不可搬但可为幼年非 young 对象，
                    // 老函数持幼年 Upvalue 必须入记忆集（审计-11 C2）
                    if (gc_fill_barrier_needed(vm, (GCObject *)fn))
                        for (uint32_t i = 0; i < child->nupvals; i++)
                            gc_barrier(vm, (GCObject *)fn, v_ptrv(fn->upvals[i]));
                    ci->base[i_a(inst)] = v_ptrv(fn);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(CALL_PY_EXACT) {
                    SAVE_PC();
                    uint32_t fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
                    uint32_t nargs = (uint32_t)i_b(inst) - 1;
                    bool noself_skip = (nargs > 0 && i_k(inst) && vm.co->vs.slots[fi + 1] == VAL_NOSELF);
                    Value callee = vm.co->vs.slots[fi];
                    ICSlot *ic = call_ic_get(proto, inst);
                    if (__builtin_expect(!call_ic_match(vm, ic, 1, callee, nargs, noself_skip) || ic->key2 == 0, 0)) {
                        quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_CALL);
                        goto L_CALL;
                    }
                    Proto *p = (Proto *)ic->key2;
                    Coroutine *co = vm.co;
                    if (__builtin_expect(vm.mon_any != 0 || co->active_frames >= PYL_MAX_FRAME_DEPTH ||
                                             (vm.fiber_limits.max_frame_stack &&
                                              co->active_frames >= vm.fiber_limits.max_frame_stack) ||
                                             fi + 1 + p->maxstack > co->vs.size,
                                         0))
                        goto L_CALL; // 运行时条件暂不满足：直接走通用路径（保留特化）
                    if (noself_skip) {
                        if (nargs > 1)
                            memmove(vm.co->vs.slots + fi + 1, vm.co->vs.slots + fi + 2,
                                    (size_t)(nargs - 1) * sizeof(Value));
                        nargs -= 1;
                    }
                    Frame *nci = frame_stack_push_fast(vm, co->fs);
                    nci->func = co->vs.slots + fi;
                    nci->base = co->vs.slots + fi + 1;
                    nci->func_slot = fi;
                    nci->base_slot = fi + 1;
                    nci->proto = p;
                    nci->saved_pc = p->code;
                    nci->next = nullptr;
                    nci->prev = co->ci;
                    co->ci->next = nci;
                    co->ci = nci;
                    co->active_frames++;
                    nci->frame_top = fi + 1 + p->maxstack;
                    nci->entry_top = co->vs.top;
                    {
                        uint64_t dbg0 = 0;
                        memcpy(&nci->last_line, &dbg0, sizeof dbg0);
                    }
                    nci->init_self = VAL_NONE; nci->ret_active = 0;
                    for (uint32_t i = fi + 1 + nargs; i < nci->frame_top; i++)
                        co->vs.slots[i] = VAL_UNDEF;
                    if (nci->frame_top > co->vs.top) {
                        co->vs.top = nci->frame_top;
                        if (nci->frame_top > co->vs.dead_wm)
                            co->vs.dead_wm = nci->frame_top;
                    }
                    ci = nci;
                    base = nci->base;
                    proto = p;
                    pc = p->code;
                    DISPATCH_NEXT();
                }
                VM_CASE(CALL_NATIVE_FAST) {
                    SAVE_PC();
                    uint32_t fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
                    uint32_t nargs = (uint32_t)i_b(inst) - 1;
                    bool noself_skip = (nargs > 0 && i_k(inst) && vm.co->vs.slots[fi + 1] == VAL_NOSELF);
                    Value callee = vm.co->vs.slots[fi];
                    ICSlot *ic = call_ic_get(proto, inst);
                    if (__builtin_expect(!call_ic_match(vm, ic, 2, callee, nargs, noself_skip), 0)) {
                        quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_CALL);
                        goto L_CALL;
                    }
                    if (__builtin_expect(vm.mon_any != 0, 0))
                        goto L_CALL;
                    GCObject *co_ = v_ptr(callee);
                    uint32_t arg_off = noself_skip ? 2 : 1;
                    uint32_t eff_nargs = noself_skip ? (nargs - 1) : nargs;
                    if (int nfr = vm_try_native_fast(vm, (Native *)co_, fi, arg_off, eff_nargs)) {
                        if (nfr == 2)
                            VM_BREAK();
                        DISPATCH_NEXT();
                    }
                    stack_grow(vm, vm.co, fi + nargs + 2 + 64);
                    if (vm.co->vs.top < fi + nargs + 2)
                        stack_raise_top(vm.co, fi + nargs + 2, fi + 1 + nargs);
                    if (noself_skip)
                        vm.co->vs.slots[fi + 1] = vm.co->vs.slots[fi];
                    co_ = v_ptr(vm.co->vs.slots[fi]);
                    bool _vm_landed = false;
                    try {
                        vm_call_native_fast_store(vm, (Native *)co_, fi, arg_off, eff_nargs);
                    } VM_CATCH_PYLTHROWN()
                    if (vm.co->vs.top > vm.co->ci->frame_top)
                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                    gc_safepoint_blocked(vm);
                    if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                        if (pyl_green_preempt_take(vm, pc, ci))
                            return ExecOutcome{VAL_NONE, 1};
                    }
                    VM_BREAK();
                }
                VM_CASE(CALL) {
                    SAVE_PC();
                    // 畸形字节码：B=0 会让 nargs-1 无符号下溢（审计-11 L2）
                    if (__builtin_expect(i_b(inst) == 0, 0))
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: CALL with zero argument count");
                    // 调试：CALL 事件（在 IC/参数整理之前；回调可能搬栈，随后重算 fi）
                    if (__builtin_expect(vm.mon_any != 0, 0)) {
                        uint32_t fi0 = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
                        uint32_t n0 = (uint32_t)i_b(inst) - 1;
                        Value arg0 = vm.mon->missing;
                        uint32_t start = 1;
                        if (i_k(inst) && vm.co->vs.slots[fi0 + 1] == VAL_NOSELF)
                            start = 2;
                        if (n0 >= start)
                            arg0 = vm.co->vs.slots[fi0 + start];
                        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
                        if (mon_call_event(vm, proto, off0, vm.co->vs.slots[fi0], arg0)) {
                            ci = vm.co->ci;
                            base = ci->base;
                            proto = ci->proto;
                        }
                    }
                    uint32_t fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst); // 相对→绝对
                    uint32_t nargs = (uint32_t)i_b(inst) - 1;
                    bool noself_skip = (nargs > 0 && i_k(inst) && vm.co->vs.slots[fi + 1] == VAL_NOSELF);
                    const uint32_t ic_nargs = nargs;
                    const bool ic_noself = noself_skip;
                    Value callee = vm.co->vs.slots[fi];
                    chk_def(vm, callee);
                    if (v_is_ptr(callee) && !mon_c_events_active_fast(vm) && v_ptr(callee)->tt == T_NATIVE) {
                        if (__builtin_expect((uint8_t)i_c(inst) < 0xFE, 1))
                            call_ic_note(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, callee, 2, nullptr,
                                         ic_nargs, ic_noself);
                        GCObject *co_ = v_ptr(callee);
                        uint32_t arg_off = noself_skip ? 2 : 1;
                        uint32_t eff_nargs = noself_skip ? (nargs - 1) : nargs;
                        if (int nfr = vm_try_native_fast(vm, (Native *)co_, fi, arg_off, eff_nargs)) {
                            if (nfr == 2)
                                VM_BREAK();
                            DISPATCH_NEXT();
                        }
                        stack_grow(vm, vm.co, fi + nargs + 2 + 64);
                        if (vm.co->vs.top < fi + nargs + 2)
                            stack_raise_top(vm.co, fi + nargs + 2, fi + 1 + nargs);
                        if (noself_skip)
                            vm.co->vs.slots[fi + 1] = vm.co->vs.slots[fi]; // NativeFn 约定：slots[args_base - 1] == callee
                        co_ = v_ptr(vm.co->vs.slots[fi]);
                        uint32_t roots0 = vm.co->roots_n;
                        Value r;
                        bool _vm_landed = false;
                        try {
                            r = pyl_native_fast_invoke(vm, (Native *)co_, fi + arg_off, (int)eff_nargs,
                                                       Handle<Dict>());
                        } VM_CATCH_PYLTHROWN()
                        vm.co->roots_n = roots0;
                        vm.co->vs.slots[fi] = r;
                        if (vm.co->vs.top > vm.co->ci->frame_top)
                            stack_shrink_top(vm.co, vm.co->ci->frame_top);
                        gc_safepoint_blocked(vm);
                        if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                            if (pyl_green_preempt_take(vm, pc, ci))
                                return ExecOutcome{VAL_NONE, 1};
                        }
                        VM_BREAK();
                    }
                    if (noself_skip) {
                        if (nargs > 1)
                            memmove(vm.co->vs.slots + fi + 1, vm.co->vs.slots + fi + 2,
                                    (size_t)(nargs - 1) * sizeof(Value));
                        nargs -= 1;
                    }
                    if (v_is_ptr(callee) && !mon_c_events_active_fast(vm)) {
                        GCObject *co_ = v_ptr(callee);
                        if (co_->tt == T_FUNCTION) {
                            Function *fn = (Function *)co_;
                            if (!(fn->p->flags & PF_GENERATOR)) {
                                Proto *p = fn->p;
                                Coroutine *co = vm.co;
                                if (!vm.mon_any && nargs == p->numparams && !p->is_vararg && !p->has_kwargs &&
                                    p->nkwonly == 0 && co->active_frames < PYL_MAX_FRAME_DEPTH &&
                                    (!vm.fiber_limits.max_frame_stack ||
                                     co->active_frames < vm.fiber_limits.max_frame_stack) &&
                                    fi + 1 + p->maxstack <= co->vs.size) {
                                    if (__builtin_expect((uint8_t)i_c(inst) < 0xFE, 1))
                                        call_ic_note(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, callee, 1, p,
                                                     ic_nargs, ic_noself);
                                    Frame *nci = frame_stack_push_fast(vm, co->fs);
                                    nci->func = co->vs.slots + fi;
                                    nci->base = co->vs.slots + fi + 1;
                                    nci->func_slot = fi;
                                    nci->base_slot = fi + 1;
                                    nci->proto = p;
                                    nci->saved_pc = p->code;
                                    nci->next = nullptr;
                                    nci->prev = co->ci;
                                    co->ci->next = nci;
                                    co->ci = nci;
                                    co->active_frames++;
                                    nci->frame_top = fi + 1 + p->maxstack;
                                    nci->entry_top = co->vs.top;
                                    {
                                        uint64_t dbg0 = 0;
                                        memcpy(&nci->last_line, &dbg0, sizeof dbg0);
                                    }
                                    nci->init_self = VAL_NONE; nci->ret_active = 0;
                                    for (uint32_t i = fi + 1 + nargs; i < nci->frame_top; i++)
                                        co->vs.slots[i] = VAL_UNDEF;
                                    if (nci->frame_top > co->vs.top) {
                                        co->vs.top = nci->frame_top;
                                        if (nci->frame_top > co->vs.dead_wm)
                                            co->vs.dead_wm = nci->frame_top;
                                    }
                                    ci = nci;
                                    base = nci->base;
                                    proto = p;
                                    pc = p->code;
                                    DISPATCH_NEXT();
                                }
                                if (push_pyframe(vm, fi, fn, nargs, Handle<Dict>()) == PRE_PY_FRAME) {
                                    pc = vm.co->ci->proto->code;
                                    VM_BREAK();
                                }
                                gc_safepoint_blocked(vm);
                                VM_BREAK();
                            }
                        } else if (co_->tt == T_NATIVE) {
                            stack_grow(vm, vm.co, fi + nargs + 2 + 64);
                            if (vm.co->vs.top < fi + nargs + 2)
                                stack_raise_top(vm.co, fi + nargs + 2, fi + 1 + nargs);
                            uint32_t roots0 = vm.co->roots_n;
                            Value r;
                            bool _vm_landed = false;
                            try {
                                r = pyl_native_fast_invoke(vm, (Native *)co_, fi + 1, (int)nargs, Handle<Dict>());
                            } VM_CATCH_PYLTHROWN()
                            vm.co->roots_n = roots0;
                            vm.co->vs.slots[fi] = r;
                            if (vm.co->vs.top > vm.co->ci->frame_top)
                                stack_shrink_top(vm.co, vm.co->ci->frame_top);
                            gc_safepoint_blocked(vm);
                            if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                                if (pyl_green_preempt_take(vm, pc, ci))
                                    return ExecOutcome{VAL_NONE, 1};
                            }
                            VM_BREAK();
                        } else if (co_->tt == T_BOUND) {
                            Bound *b = (Bound *)co_;
                            if (b->h.flags & mm::OBJ_FLAG_CMPKEY)
                                pyl_error(vm, EXC_TYPE, "'KeyWrapper' object is not callable");
                            if (v_is_ptr(b->func)) {
                                GCObject *f2 = v_ptr(b->func);
                                if (f2->tt == T_FUNCTION && !(((Function *)f2)->p->flags & PF_GENERATOR)) {
                                    stack_grow(vm, vm.co, fi + nargs + 3 + 64);
                                    if (vm.co->vs.top < fi + nargs + 3)
                                        stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);
                                    if (nargs == 1)
                                        vm.co->vs.slots[fi + 2] = vm.co->vs.slots[fi + 1];
                                    else if (nargs)
                                        memmove(vm.co->vs.slots + fi + 2, vm.co->vs.slots + fi + 1,
                                                nargs * sizeof(Value));
                                    vm.co->vs.slots[fi + 1] = b->self;
                                    vm.co->vs.slots[fi] = b->func;
                                    Function *fn2 = (Function *)f2;
                                    Proto *p2 = fn2->p;
                                    Coroutine *co2 = vm.co;
                                    uint32_t total = nargs + 1;
                                    if (!vm.mon_any && total == p2->numparams && !p2->is_vararg && !p2->has_kwargs &&
                                        p2->nkwonly == 0 && co2->active_frames < PYL_MAX_FRAME_DEPTH &&
                                        (!vm.fiber_limits.max_frame_stack ||
                                         co2->active_frames < vm.fiber_limits.max_frame_stack) &&
                                        fi + 1 + p2->maxstack <= co2->vs.size) {
                                        Frame *nci = frame_stack_push_fast(vm, co2->fs);
                                        nci->func = co2->vs.slots + fi;
                                        nci->base = co2->vs.slots + fi + 1;
                                        nci->func_slot = fi;
                                        nci->base_slot = fi + 1;
                                        nci->proto = p2;
                                        nci->saved_pc = p2->code;
                                        nci->next = nullptr;
                                        nci->prev = co2->ci;
                                        co2->ci->next = nci;
                                        co2->ci = nci;
                                        co2->active_frames++;
                                        nci->frame_top = fi + 1 + p2->maxstack;
                                        nci->entry_top = co2->vs.top;
                                        {
                                            uint64_t dbg0 = 0;
                                            memcpy(&nci->last_line, &dbg0, sizeof dbg0);
                                        }
                                        nci->init_self = VAL_NONE; nci->ret_active = 0;
                                        for (uint32_t i = fi + 1 + total; i < nci->frame_top; i++)
                                            co2->vs.slots[i] = VAL_UNDEF;
                                        if (nci->frame_top > co2->vs.top) {
                                            co2->vs.top = nci->frame_top;
                                            if (nci->frame_top > co2->vs.dead_wm)
                                                co2->vs.dead_wm = nci->frame_top;
                                        }
                                        ci = nci;
                                        base = nci->base;
                                        proto = p2;
                                        pc = p2->code;
                                        DISPATCH_NEXT();
                                    }
                                    if (push_pyframe(vm, fi, fn2, total, Handle<Dict>()) == PRE_PY_FRAME) {
                                        ci = vm.co->ci;
                                        base = ci->base;
                                        proto = ci->proto;
                                        pc = proto->code;
                                        continue;
                                    }
                                    gc_safepoint_blocked(vm);
                                    VM_BREAK();
                                } else if (f2->tt == T_NATIVE) {
                                    stack_grow(vm, vm.co, fi + nargs + 3 + 64);
                                    if (vm.co->vs.top < fi + nargs + 3)
                                        stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);
                                    if (nargs == 1) // 常见单实参绑定调用：免 memmove 调用
                                        vm.co->vs.slots[fi + 2] = vm.co->vs.slots[fi + 1];
                                    else if (nargs)
                                        memmove(vm.co->vs.slots + fi + 2, vm.co->vs.slots + fi + 1,
                                                nargs * sizeof(Value));
                                    vm.co->vs.slots[fi + 1] = b->self;
                                    vm.co->vs.slots[fi] = b->func;
                                    if (vm_try_native_fast(vm, (Native *)f2, fi, 1, nargs + 1))
                                        VM_BREAK();
                                    uint32_t roots0 = vm.co->roots_n;
                                    Value r;
                                    bool _vm_landed = false;
                                    try {
                                        r = pyl_native_fast_invoke(vm, (Native *)f2, fi + 1, (int)nargs + 1,
                                                                   Handle<Dict>());
                                    } VM_CATCH_PYLTHROWN()
                                    vm.co->roots_n = roots0;
                                    vm.co->vs.slots[fi] = r;
                                    if (vm.co->vs.top > vm.co->ci->frame_top)
                                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                                    gc_safepoint_blocked(vm);
                                    if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                                        if (pyl_green_preempt_take(vm, pc, ci))
                                            return ExecOutcome{VAL_NONE, 1};
                                    }
                                    VM_BREAK();
                                }
                            }
                        } else if (co_->tt == T_PARTIAL && !vm.mon_any) {
                            Partial *pt = (Partial *)co_;
                            if (pt->kw == VAL_NONE && v_is_ptr(pt->fn)) {
                                GCObject *f2 = v_ptr(pt->fn);
                                uint32_t nbound = (v_is_ptr(pt->args) && v_ptr(pt->args)->tt == T_TUPLE)
                                                      ? ((Tuple *)v_ptr(pt->args))->len
                                                      : 0;
                                uint32_t total = nargs + nbound;
                                if (f2->tt == T_FUNCTION && !(((Function *)f2)->p->flags & PF_GENERATOR)) {
                                    Function *fn2 = (Function *)f2;
                                    Proto *p2 = fn2->p;
                                    Coroutine *co2 = vm.co;
                                    if (total == p2->numparams && !p2->is_vararg && !p2->has_kwargs &&
                                        p2->nkwonly == 0 && co2->active_frames < PYL_MAX_FRAME_DEPTH &&
                                        (!vm.fiber_limits.max_frame_stack ||
                                         co2->active_frames < vm.fiber_limits.max_frame_stack) &&
                                        fi + 1 + nbound + p2->maxstack <= co2->vs.size) {
                                        if (nbound) {
                                            if (nargs)
                                                memmove(co2->vs.slots + fi + 1 + nbound, co2->vs.slots + fi + 1,
                                                        nargs * sizeof(Value));
                                            Tuple *t = (Tuple *)v_ptr(pt->args);
                                            for (uint32_t i = 0; i < nbound; i++)
                                                co2->vs.slots[fi + 1 + i] = t->items[i];
                                        }
                                        co2->vs.slots[fi] = pt->fn;
                                        Frame *nci = frame_stack_push_fast(vm, co2->fs);
                                        nci->func = co2->vs.slots + fi;
                                        nci->base = co2->vs.slots + fi + 1;
                                        nci->func_slot = fi;
                                        nci->base_slot = fi + 1;
                                        nci->proto = p2;
                                        nci->saved_pc = p2->code;
                                        nci->next = nullptr;
                                        nci->prev = co2->ci;
                                        co2->ci->next = nci;
                                        co2->ci = nci;
                                        co2->active_frames++;
                                        nci->frame_top = fi + 1 + p2->maxstack;
                                        nci->entry_top = co2->vs.top;
                                        {
                                            uint64_t dbg0 = 0;
                                            memcpy(&nci->last_line, &dbg0, sizeof dbg0);
                                        }
                                        nci->init_self = VAL_NONE; nci->ret_active = 0;
                                        for (uint32_t i = fi + 1 + total; i < nci->frame_top; i++)
                                            co2->vs.slots[i] = VAL_UNDEF;
                                        if (nci->frame_top > co2->vs.top) {
                                            co2->vs.top = nci->frame_top;
                                            if (nci->frame_top > co2->vs.dead_wm)
                                                co2->vs.dead_wm = nci->frame_top;
                                        }
                                        ci = nci;
                                        base = nci->base;
                                        proto = p2;
                                        pc = p2->code;
                                        DISPATCH_NEXT();
                                    }
                                } else if (f2->tt == T_NATIVE) {
                                    stack_grow(vm, vm.co, fi + total + 2 + 64);
                                    if (vm.co->vs.top < fi + total + 2)
                                        stack_raise_top(vm.co, fi + total + 2, fi + 1 + nargs);
                                    pt = (Partial *)v_ptr(vm.co->vs.slots[fi]);
                                    f2 = v_ptr(pt->fn);
                                    if (nbound) {
                                        if (nargs)
                                            memmove(vm.co->vs.slots + fi + 1 + nbound, vm.co->vs.slots + fi + 1,
                                                    nargs * sizeof(Value));
                                        Tuple *t = (Tuple *)v_ptr(pt->args);
                                        for (uint32_t i = 0; i < nbound; i++)
                                            vm.co->vs.slots[fi + 1 + i] = t->items[i];
                                    }
                                    vm.co->vs.slots[fi] = pt->fn;
                                    uint32_t roots0 = vm.co->roots_n;
                                    Value r;
                                    bool _vm_landed = false;
                                    try {
                                        r = pyl_native_fast_invoke(vm, (Native *)f2, fi + 1, (int)total,
                                                                   Handle<Dict>());
                                    } VM_CATCH_PYLTHROWN()
                                    vm.co->roots_n = roots0;
                                    vm.co->vs.slots[fi] = r;
                                    if (vm.co->vs.top > vm.co->ci->frame_top)
                                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                                    gc_safepoint_blocked(vm);
                                    if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                                        if (pyl_green_preempt_take(vm, pc, ci))
                                            return ExecOutcome{VAL_NONE, 1};
                                    }
                                    VM_BREAK();
                                }
                            }
                        } else if (co_->tt == T_TYPE && !vm.mon_any) {
                            Type *t = (Type *)co_;
                            if (t->prim_kind == 0xFF && !(t->vm_flags & TF_HAS_NEW) &&
                                (t->meta == nullptr || t->meta == vm.prim_types[PK_TYPE]) &&
                                vm.meta_call_skip != callee && !type_is_meta(vm, t)) {
                                Value init = type_dunder_get(vm, t, &Type::d_init, TD_INIT, RID_INIT);
                                t = (Type *)v_ptr(vm.co->vs.slots[fi]);
                                if (init == VAL_UNDEF) {
                                    if (nargs == 0) {
                                        Instance *in = (Instance *)gc_alloc_tmp(vm, T_INSTANCE, sizeof(Instance));
                                        in->type = t;
                                        gc_note_instance_finalizable(vm, (GCObject *)in);
                                        gc_barrier(vm, (GCObject *)in, v_ptrv(t));
                                        in->attrs_version = 0;
                                        in->attrs = nullptr;
                                        vm.co->vs.slots[fi] = v_ptrv(in);
                                        if (vm.co->vs.top > vm.co->ci->frame_top)
                                            stack_shrink_top(vm.co, vm.co->ci->frame_top);
                                        gc_safepoint_blocked(vm);
                                        if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                                            if (pyl_green_preempt_take(vm, pc, ci))
                                                return ExecOutcome{VAL_NONE, 1};
                                        }
                                        VM_BREAK();
                                    }
                                } else if (v_is_ptr(init) && v_ptr(init)->tt == T_FUNCTION) {
                                    Function *fn2 = (Function *)v_ptr(init);
                                    Proto *p2 = fn2->p;
                                    Coroutine *co2 = vm.co;
                                    uint32_t total = nargs + 1;
                                    if (!(p2->flags & PF_GENERATOR) && total == p2->numparams && !p2->is_vararg &&
                                        !p2->has_kwargs && p2->nkwonly == 0 &&
                                        co2->active_frames < PYL_MAX_FRAME_DEPTH &&
                                        (!vm.fiber_limits.max_frame_stack ||
                                         co2->active_frames < vm.fiber_limits.max_frame_stack) &&
                                        fi + 1 + p2->maxstack <= co2->vs.size &&
                                        fi + nargs + 3 <= co2->vs.size) {
                                        {
                                            Root<Value> pinit(vm, init);
                                            Instance *in = (Instance *)gc_alloc_tmp(vm, T_INSTANCE, sizeof(Instance));
                                            in->type = t;
                                            gc_note_instance_finalizable(vm, (GCObject *)in);
                                            gc_barrier(vm, (GCObject *)in, v_ptrv(t));
                                            in->attrs_version = 0;
                                            in->attrs = nullptr;
                                            Value instv = v_ptrv(in);
                                            co2 = vm.co;
                                            for (uint32_t i = nargs; i >= 1; i--)
                                                co2->vs.slots[fi + 1 + i] = co2->vs.slots[fi + i];
                                            co2->vs.slots[fi + 1] = instv;
                                            co2->vs.slots[fi] = pinit.get();
                                            fn2 = (Function *)v_ptr(co2->vs.slots[fi]);
                                            p2 = fn2->p;
                                            Frame *nci = frame_stack_push_fast(vm, co2->fs);
                                            nci->func = co2->vs.slots + fi;
                                            nci->base = co2->vs.slots + fi + 1;
                                            nci->func_slot = fi;
                                            nci->base_slot = fi + 1;
                                            nci->proto = p2;
                                            nci->saved_pc = p2->code;
                                            nci->next = nullptr;
                                            nci->prev = co2->ci;
                                            co2->ci->next = nci;
                                            co2->ci = nci;
                                            co2->active_frames++;
                                            nci->frame_top = fi + 1 + p2->maxstack;
                                            nci->entry_top = co2->vs.top;
                                            {
                                                uint64_t dbg0 = 0;
                                                memcpy(&nci->last_line, &dbg0, sizeof dbg0);
                                            }
                                            nci->init_self = instv;
                                            ci_set_init_ret(nci);
                                            nci->ret_active = 0;
                                            for (uint32_t i = fi + 1 + total; i < nci->frame_top; i++)
                                                co2->vs.slots[i] = VAL_UNDEF;
                                            if (nci->frame_top > co2->vs.top) {
                                                co2->vs.top = nci->frame_top;
                                                if (nci->frame_top > co2->vs.dead_wm)
                                                    co2->vs.dead_wm = nci->frame_top;
                                            }
                                            ci = nci;
                                            base = nci->base;
                                            proto = p2;
                                            pc = p2->code;
                                        }
                                        DISPATCH_NEXT();
                                    }
                                }
                            }
                        }
                    }
                    int pre_rc;
                    bool _vm_landed = false;
                    try {
                        pre_rc = precall(vm, fi, nargs, Handle<Dict>());
                    } VM_CATCH_PYLTHROWN()
                    if (pre_rc == PRE_PY_FRAME) {
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                        pc = proto->code;
                        continue;
                    }
                    if (vm.co->vs.top > vm.co->ci->frame_top)
                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                    gc_safepoint_blocked(vm);
                    if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                        if (pyl_green_preempt_take(vm, pc, ci))
                            return ExecOutcome{VAL_NONE, 1};
                    }
                    VM_BREAK();
                }
                VM_CASE(CALL_LIST) {
                    SAVE_PC();
                    int pre_rc;
                    bool _vm_landed = false;
                    try {
                        pre_rc = vm_op_call_list(vm, inst, pc);
                    } VM_CATCH_PYLTHROWN()
                    if (pre_rc == PRE_PY_FRAME) {
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                        pc = proto->code;
                        VM_BREAK();
                    }
                    if (vm.co->vs.top > vm.co->ci->frame_top)
                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(CALL_KW) {
                    SAVE_PC();
                    uint32_t fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
                    uint32_t B = i_b(inst), C = i_c(inst);
                    if (B < C || ((B - C) & 1))
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: CALL_KW layout");
                    uint32_t nkwp = (B - C) / 2;
                    if (__builtin_expect(vm.mon_any != 0, 0)) {
                        uint32_t start = 1;
                        if (i_k(inst) && vm.co->vs.slots[fi + 1] == VAL_NOSELF)
                            start = 2;
                        Value arg0 = C >= start ? vm.co->vs.slots[fi + start] : vm.mon->missing;
                        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
                        if (mon_call_event(vm, proto, off0, vm.co->vs.slots[fi], arg0)) {
                            ci = vm.co->ci;
                            base = ci->base;
                            proto = ci->proto;
                            fi = (uint32_t)(base - vm.co->vs.slots) + i_a(inst);
                        }
                    }
                    Value callee = vm.co->vs.slots[fi];
                    chk_def(vm, callee);
                    uint32_t npos = C;
                    if (i_k(inst) && npos > 0 && vm.co->vs.slots[fi + 1] == VAL_NOSELF) {
                        if (npos > 1)
                            memmove(vm.co->vs.slots + fi + 1, vm.co->vs.slots + fi + 2,
                                    (size_t)(npos - 1) * sizeof(Value));
                        npos -= 1;
                    }
                    if (v_is_ptr(callee) && !mon_c_events_active_fast(vm) && v_ptr(callee)->tt == T_FUNCTION) {
                        Function *fn = (Function *)v_ptr(callee);
                        if (!(fn->p->flags & PF_GENERATOR)) {
                            Proto *p = fn->p;
                            Coroutine *co = vm.co;
                            // 预扩容：push_pyframe 内不再 stack_grow；kw 对另挂根槽（帧窗会被清空且与形参槽重叠）
                            stack_grow(vm, co, fi + 1 + p->maxstack + 4);
                            base = co->ci->base;
                            callee = vm.co->vs.slots[fi];
                            fn = (Function *)v_ptr(callee);
                            int kw_rc = 0;
                            if (nkwp <= 8) {
                                // 小型 kw 对就地拷到 C++ 栈：绑定到 Python 帧期间无 GC 点/无用户代码，
                                // 免 RootScope 逐对 pin（值只作副本传给 bind_args，不跨重入）。
                                Value kwbuf[16];
                                for (uint32_t i = 0; i < nkwp; i++) {
                                    kwbuf[2 * i] = vm.co->vs.slots[fi + 1 + C + 2 * i];
                                    kwbuf[2 * i + 1] = vm.co->vs.slots[fi + 2 + C + 2 * i];
                                }
                                kw_rc = push_pyframe_kwvec(vm, fi, fn, npos, nkwp ? kwbuf : nullptr, nkwp, false);
                            } else {
                                kw_rc = vm_call_kw_many(vm, fi, fn, npos, C, nkwp);
                            }
                            if (kw_rc == PRE_PY_FRAME) {
                                ci = vm.co->ci;
                                base = ci->base;
                                proto = ci->proto;
                                pc = proto->code;
                                continue;
                            }
                            gc_safepoint_blocked(vm);
                            VM_BREAK();
                        }
                    }
                    int pre_rc = 0;
                    bool _vm_landed = false;
                    try {
                        Root<Dict> kwr(vm, nkwp ? v_ptrv(pyl_new_dict(vm)) : VAL_NONE);
                        if (nkwp) {
                            for (uint32_t i = 0; i < nkwp; i++) {
                                Value kk = vm.co->vs.slots[fi + 1 + C + 2 * i];
                                Value vv = vm.co->vs.slots[fi + 2 + C + 2 * i];
                                if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                                    pyl_error(vm, EXC_TYPE, "keywords must be strings");
                                dict_set(vm, ::pyl::root_arg(vm, kwr), kk, vv);
                            }
                        }
                        pre_rc = precall(vm, fi, npos, kwr.handle());
                    } VM_CATCH_PYLTHROWN()
                    if (pre_rc == PRE_PY_FRAME) {
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                        pc = proto->code;
                        continue;
                    }
                    if (vm.co->vs.top > vm.co->ci->frame_top)
                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                    gc_safepoint_blocked(vm);
                    if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                        if (pyl_green_preempt_take(vm, pc, ci))
                            return ExecOutcome{VAL_NONE, 1};
                    }
                    VM_BREAK();
                }
                VM_CASE(TAILCALL) {
                    SAVE_PC();
                    if (vm_op_tailcall(vm, inst, pc)) {
                        pc = vm.co->ci->proto->code;
                        VM_BREAK();
                    }
                    VM_BREAK();
                }
                VM_CASE(RETURN) {
                    SAVE_PC();
                    Value result = R(i_a(inst));
                    if (__builtin_expect(result == VAL_UNDEF, 0))
                        chk_def(vm, result); // 监控事件也不得收到未初始化寄存器
                    if (__builtin_expect(vm.mon_any != 0, 0)) {
                        ci = vm.co->ci;
                        if (vm.mon_active) {
                            uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
                            mon_return_event(vm, proto, off0, result);
                            ci = vm.co->ci; // 回调可能搬栈/改栈顶：重载后重读返回值
                            base = ci->base;
                            proto = ci->proto;
                            result = R(i_a(inst));
                        }
                        if (vm.mon_frames)
                            mon_frame_pop(vm, ci);
                    }
                    if (__builtin_expect(vm.co->open_upvals != nullptr, 0))
                        close_upvals_from(vm, base);
                    Frame *done = ci;
                    // T_TYPE 原地 __init__ 帧：整体调用结果必须是 self（而非 __init__ 返回值），且 CPython
                    // 语义要求 __init__ 返回 None——非 None 必须先抛 TypeError，不能静默丢弃。
                    Value out = result;
                    bool bad_init_ret = false;
                    Value init_self_v = VAL_NONE;
                    if (__builtin_expect(ci_init_ret(done), 0)) {
                        if (__builtin_expect(result != VAL_NONE, 0)) {
                            // 消息在帧仍存活时成型：下面先出栈/清死区再抛——否则异常回溯时 vm.co->ci
                            // 仍是已返回的 __init__ 帧，它自己的 except TypeError 能捕获并继续执行（且
                            // mon_unwind_frame 会重复弹栈；审计-11 H7）。
                            bad_init_ret = true;
                            init_self_v = done->init_self;
                        }
                        out = done->init_self; // 独立根槽：base[0] 可能已被脚本改写/覆盖
                    }
                    Coroutine *co = vm.co;
                    co->ci = done->prev;
                    if (co->active_frames)
                        co->active_frames--;
                    co->ci->next = nullptr;
                    // 先收缩清死区（result 已提入局部；func
                    // 槽在清区内），后写回返回值——若先写后清会把刚落位的返回值清成 None（pyl_call 读回 None）。
                    if (co->ci == frame_stack_base(co->fs)) {
                        stack_shrink_top(co, (uint32_t)(done->func - co->vs.slots));
                    } else {
                        uint32_t old_top = co->vs.top;
                        uint32_t new_top = done->entry_top;
                        co->vs.top = new_top;
                        uint32_t clear_end = old_top > new_top ? old_top : new_top;
                        for (Value *s = done->base; s < co->vs.slots + clear_end; s++)
                            *s = VAL_NONE;
                    }
                    if (done->ret_active) {
                        if (done->ret_slot != 0xFFFFFFFFu)
                            co->vs.slots[done->ret_slot] = out;
                        if (done->func >= co->vs.slots + co->vs.top)
                            *done->func = VAL_NONE;
                    } else {
                        *done->func = out; // 写回 func 槽（归还节点前）
                    }
                    bool was_foriter_next = ci_foriter_next(done);
                    ci_free(vm, done);
                    if (__builtin_expect(bad_init_ret, 0))
                        vm_throw_init_ret_error(vm, init_self_v, result);
#ifdef PYL_VM_TRACE
                    {
                        char tb[160];
                        int tn = snprintf(tb, sizeof(tb), "[vm] RETURN pop: ci=%p entry=%p base=%p match=%d\n",
                                          (void *)co->ci, (void *)entry_ci, (void *)frame_stack_base(co->fs),
                                          (int)(co->ci == entry_ci || co->ci == frame_stack_base(co->fs)));
                        if (tn > 0) {
                            if (tn > (int)sizeof(tb) - 1)
                                tn = (int)sizeof(tb) - 1;
                            _write(2, tb, (unsigned)tn);
                        }
                    }
#endif

                    if (__builtin_expect(co->inline_foriter != 0 && co->ci == frame_stack_base(co->fs), 0)) {
                        co->inline_foriter = 0;
                        co->yield_value = out;
                        gc_barrier(vm, (GCObject *)co, out);
                        co->err_flag = 0;
                        co->status = CO_DEAD;
                        Coroutine *caller = co->prev;
                        co->prev = nullptr;
                        co_finalize_dead(vm, co);
                        vm.last_exc = caller->saved_last_exc;
                        caller->saved_last_exc = VAL_NONE;
                        caller->status = CO_RUNNING;
                        vm.co = caller;
                        ci = caller->ci;
                        base = ci->base;
                        proto = ci->proto;
                        pc = caller->pc;
                        DISPATCH_NEXT();
                    }
                    if (co->ci == entry_ci || co->ci == frame_stack_base(co->fs)) {
                        pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
                        return ExecOutcome{out, 0}; // init 帧：返回 self（pyl_call_kw(class) 直调路径）
                    }
                    SYNC();
                    // 纯 Python 递归（无循环/无分配）的回收安全点：每层 RETURN 兑现一次回边级轮询。
                    // 没有它，深递归拼接/大整数运算在无回边、无大分配时可能一路冲到底直到 OOM。
                    if (__builtin_expect(gc_backedge_due(vm), 0)) {
                        gc_safepoint_blocked(vm);
                        SYNC(); // gc_check 可经 drain 回调/缩容搬栈
                    }
                    pc = was_foriter_next ? (ci->saved_pc + 1) : ci->saved_pc;
                    if (__builtin_expect(vm.co->green_mode && vm.co->green_due, 0)) {
                        if (pyl_green_preempt_take(vm, pc, ci))
                            return ExecOutcome{VAL_NONE, 1};
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(ADDI) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_a(inst)]; // A=src+dst（B 字段是 iAsBx 立即数编码的一部分）
                    int64_t imm = i_sbx(inst);
                    bool done = false;
                    if (v_is_int(bv)) {
                        int64_t rr = v_int(bv) + imm;
                        if (i_fits48(rr)) {
                            R(_a) = v_int48(rr);
                            done = true;
                        }
                    } else if (v_is_double(bv)) {
                        R(_a) = v_dblv(v_dbl(bv) + (double)imm);
                        done = true;
                    }
                    if (done) {
                        DISPATCH_NEXT();
                    }                                  // 快路径纯寄存器（慢路径才可能重入）
                    SAVE_PC();
                    Value iv = v_int48(imm);           // 慢路径右操作数（±65535 恒在 int48 域）
                    pyl_arith(vm, OP_ADD, bv, iv, _a); // 🔴k 位在 iAsBx 中=立即数 bit0

                    VM_BREAK();
                }
                VM_CASE(SUBI) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_a(inst)]; // A=src+dst（B 字段是 iAsBx 立即数编码的一部分）
                    int64_t imm = i_sbx(inst);
                    bool done = false;
                    if (v_is_int(bv)) {
                        int64_t rr = v_int(bv) - imm;
                        if (i_fits48(rr)) {
                            R(_a) = v_int48(rr);
                            done = true;
                        }
                    } else if (v_is_double(bv)) {
                        R(_a) = v_dblv(v_dbl(bv) - (double)imm);
                        done = true;
                    }
                    if (done) {
                        DISPATCH_NEXT();
                    } // 快路径纯寄存器（慢路径才可能重入）
                    SAVE_PC();
                    Value iv = v_int48(imm);
                    pyl_arith(vm, OP_SUB, bv, iv, _a); // 🔴k 位不可读（同 ADDI）——原位走 ISUBI

                    VM_BREAK();
                }
                VM_CASE(MULI) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_a(inst)]; // A=src+dst（B 字段是 iAsBx 立即数编码的一部分）
                    int64_t imm = i_sbx(inst);
                    bool done = false;
                    if (v_is_int(bv)) {
                        // |int48| <= 2^47 且 |imm| <= 32768：乘积 <= 2^62 < INT64_MAX，int64 直乘恒不溢出
                        int64_t rr = v_int(bv) * imm;
                        if (i_fits48(rr)) {
                            R(_a) = v_int48(rr);
                            done = true;
                        }
                    } else if (v_is_double(bv)) {
                        R(_a) = v_dblv(v_dbl(bv) * (double)imm);
                        done = true;
                    }
                    if (done) {
                        DISPATCH_NEXT();
                    } // 快路径纯寄存器（慢路径才可能重入）
                    SAVE_PC();
                    Value iv = v_int48(imm);
                    pyl_arith(vm, OP_MUL, bv, iv, _a); // 🔴k 位不可读（同 ADDI）——原位走 IMULI

                    VM_BREAK();
                }
                // 原位变体：k 位不可用（iAsBx 的 bit15 与 Bx 重叠）——独立操作码。
                VM_CASE(IADDI) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_a(inst)]; // A=src+dst
                    Value iv = v_int48(i_sbx(inst));
                    if (v_is_int(bv)) {
                        int64_t rr = v_int(bv) + i_sbx(inst);
                        if (i_fits48(rr)) {
                            R(_a) = v_int48(rr);
                            DISPATCH_NEXT();
                        } // 纯寄存器，无重入
                    } else if (v_is_double(bv)) {
                        R(_a) = v_dblv(v_dbl(bv) + (double)i_sbx(inst));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    pyl_arith_inplace(vm, OP_ADD, bv, iv, _a);

                    VM_BREAK();
                }
                VM_CASE(ISUBI) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_a(inst)]; // A=src+dst
                    Value iv = v_int48(i_sbx(inst));
                    if (v_is_int(bv)) {
                        int64_t rr = v_int(bv) - i_sbx(inst);
                        if (i_fits48(rr)) {
                            R(_a) = v_int48(rr);
                            DISPATCH_NEXT();
                        } // 纯寄存器，无重入
                    } else if (v_is_double(bv)) {
                        R(_a) = v_dblv(v_dbl(bv) - (double)i_sbx(inst));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    pyl_arith_inplace(vm, OP_SUB, bv, iv, _a);

                    VM_BREAK();
                }
                VM_CASE(IMULI) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_a(inst)]; // A=src+dst
                    Value iv = v_int48(i_sbx(inst));
                    if (v_is_int(bv)) {
                        int64_t rr = v_int(bv) * i_sbx(inst);
                        if (i_fits48(rr)) {
                            R(_a) = v_int48(rr);
                            DISPATCH_NEXT();
                        } // 纯寄存器，无重入
                    } else if (v_is_double(bv)) {
                        R(_a) = v_dblv(v_dbl(bv) * (double)i_sbx(inst));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    pyl_arith_inplace(vm, OP_MUL, bv, iv, _a);

                    VM_BREAK();
                }
                VM_CASE(ADD) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) + v_int(cv))) {
                        R(_a) = v_int48(v_int(bv) + v_int(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) + v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_ptr(bv) && v_is_ptr(cv) && v_ptr(bv)->tt == T_STR && v_ptr(cv)->tt == T_STR) {
                        Str *sx = (Str *)v_ptr(bv), *sy = (Str *)v_ptr(cv);
                        uint64_t total64 = (uint64_t)sx->len + sy->len;
                        if (total64 <= 0x7FFFFFFFu) {
                            bool ascii = (sx->h.marked & GC_ASCII) && (sy->h.marked & GC_ASCII);
                            const uint64_t cps =
                                ascii ? 0 : (uint64_t)pyl_str_cplen_vm(vm, sx) + pyl_str_cplen_vm(vm, sy);
                            SAVE_PC();
                            Str *out = pyl_str_alloc(vm, (uint32_t)total64, !ascii);
                            if (sx->len)
                                memcpy(out->data, sx->data, sx->len);
                            if (sy->len)
                                memcpy(out->data + sx->len, sy->data, sy->len);
                            ascii = ascii || str_bytes_are_ascii(out->data, (uint32_t)total64);
                            R(_a) = v_ptrv(pyl_str_finalize(vm, out, (uint32_t)total64, ascii, (uint32_t)cps));
                            DISPATCH_NEXT();
                        }
                    }
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1)) {
                        bool bnum = v_is_int(bv) || v_is_double(bv);
                        bool cnum = v_is_int(cv) || v_is_double(cv);
                        bool bstr = v_is_ptr(bv) && v_ptr(bv)->tt == T_STR;
                        bool cstr = v_is_ptr(cv) && v_ptr(cv)->tt == T_STR;
                        if ((bnum && cstr) || (cnum && bstr)) {
                            uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                            if (vm_local_raise_fmt(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_TYPE, fault, ci,
                                                   base, proto, pc,
                                                   "unsupported operand type(s) for +: '%s' and '%s'",
                                                   pyl_type_name(vm, bv), pyl_type_name(vm, cv))) {
                                ext = 0;
                                VM_BREAK();
                            }
                        }
                    }
                    SAVE_PC();
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_ADD, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_ADD, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SUB) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) - v_int(cv))) {
                        R(_a) = v_int48(v_int(bv) - v_int(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) - v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("-",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_SUB, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_SUB, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(MUL) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        __int128 r = (__int128)v_int(bv) * v_int(cv); // 两 int48 积可达 ~2^94：128 位判界，界外回落
                        if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) {
                            R(_a) = v_int48((int64_t)r);
                            DISPATCH_NEXT();
                        }
                    } else if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) * v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_MUL, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_MUL, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(DIV) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_double(bv) && v_is_double(cv) && v_dbl(cv) != 0.0) {
                        R(_a) = v_dblv(v_dbl(bv) / v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) != 0) {
                        R(_a) = v_dblv((double)v_int(bv) / (double)v_int(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0 && __builtin_expect(vm.mon_any == 0, 1)) {
                        uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                        if (vm_local_raise_msg(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_ZERODIV,
                                               "division by zero", fault, ci, base, proto, pc)) {
                            ext = 0;
                            VM_BREAK();
                        }
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0)
                        VM_RAISE_IN_VM(EXC_ZERODIV, "division by zero");
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("/",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_DIV, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_DIV, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(IDIV) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) != 0) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        int64_t q = x / y, r = x % y;
                        if (r != 0 && ((r < 0) != (y < 0)))
                            q--;
                        if (i_fits48(q)) {
                            R(_a) = v_int48(q);
                            DISPATCH_NEXT();
                        }
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0 && __builtin_expect(vm.mon_any == 0, 1)) {
                        uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                        if (vm_local_raise_msg(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_ZERODIV,
                                               "integer division or modulo by zero", fault, ci, base, proto, pc)) {
                            ext = 0;
                            VM_BREAK();
                        }
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0)
                        VM_RAISE_IN_VM(EXC_ZERODIV, "integer division or modulo by zero");
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("//",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_IDIV, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_IDIV, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(MOD) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) != 0) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        int64_t r = x % y;
                        if (r != 0 && ((r < 0) != (y < 0)))
                            r += y;
                        R(_a) = v_int48(r);
                        DISPATCH_NEXT();
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0 && __builtin_expect(vm.mon_any == 0, 1)) {
                        uint32_t fault = (uint32_t)(pc - 1 - proto->code);
                        if (vm_local_raise_msg(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, EXC_ZERODIV,
                                               "integer division or modulo by zero", fault, ci, base, proto, pc)) {
                            ext = 0;
                            VM_BREAK();
                        }
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0)
                        VM_RAISE_IN_VM(EXC_ZERODIV, "integer division or modulo by zero");
                    SAVE_PC();
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_MOD, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_MOD, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(POW) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    SAVE_PC();
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_POW, base[i_b(inst)], base[i_c(inst)], _a);
                    else
                        pyl_arith(vm, OP_POW, base[i_b(inst)], base[i_c(inst)], _a);
                }
                VM_BREAK();
                VM_CASE(NEG) {
                    Value bv = base[i_b(inst)];
                    if (v_is_int(bv)) {
                        int64_t r = i_k(inst) ? v_int(bv) : -v_int(bv);
                        if (i_fits48(r)) {
                            R(i_a(inst)) = v_int48(r);
                            DISPATCH_NEXT();
                        }
                    } else if (v_is_double(bv)) {
                        R(i_a(inst)) = i_k(inst) ? bv : v_dblv(-v_dbl(bv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    pyl_unary(vm, i_k(inst) ? OP_ADD : OP_NEG, bv, i_a(inst));
                    VM_BREAK();
                } // B 轨 dst；k=1 一元 +
                VM_CASE(BAND) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int48(v_int(bv) & v_int(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("&",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_BAND, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_BAND, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(BOR) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int48(v_int(bv) | v_int(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("|",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_BOR, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_BOR, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(BXOR) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int48(v_int(bv) ^ v_int(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("^",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_BXOR, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_BXOR, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SHL) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        if (x >= 0 && y >= 0 && y < 48) {
                            __int128 r = (__int128)x << y;
                            if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) {
                                R(_a) = v_int48((int64_t)r);
                                DISPATCH_NEXT();
                            }
                        }
                    }
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("<<",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_SHL, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_SHL, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SHR) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) >= 0) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        R(_a) = v_int48(y >= 48 ? (x < 0 ? -1 : 0) : (x >> y));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (!i_k(inst) && __builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR(">>",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_SHR, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_SHR, bv, cv, _a);
                    VM_BREAK();
                }
                // ---- 窥孔优化常量运算变体：C|(k<<8)=常量池下标 ----
                VM_CASE(ADDK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) + v_int(cv))) {
                        R(_a) = v_int48(v_int(bv) + v_int(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) + v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_ptr(bv) && v_is_ptr(cv) && v_ptr(bv)->tt == T_STR && v_ptr(cv)->tt == T_STR) {
                        Str *sx = (Str *)v_ptr(bv), *sy = (Str *)v_ptr(cv);
                        uint64_t total64 = (uint64_t)sx->len + sy->len;
                        if (total64 <= 0x7FFFFFFFu) {
                            bool ascii = (sx->h.marked & GC_ASCII) && (sy->h.marked & GC_ASCII);
                            const uint64_t cps =
                                ascii ? 0 : (uint64_t)pyl_str_cplen_vm(vm, sx) + pyl_str_cplen_vm(vm, sy);
                            SAVE_PC();
                            Str *out = pyl_str_alloc(vm, (uint32_t)total64, !ascii);
                            if (sx->len)
                                memcpy(out->data, sx->data, sx->len);
                            if (sy->len)
                                memcpy(out->data + sx->len, sy->data, sy->len);
                            ascii = ascii || str_bytes_are_ascii(out->data, (uint32_t)total64);
                            R(_a) = v_ptrv(pyl_str_finalize(vm, out, (uint32_t)total64, ascii, (uint32_t)cps));
                            DISPATCH_NEXT();
                        }
                    }
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("+",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_ADD, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SUBK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) - v_int(cv))) {
                        R(_a) = v_int48(v_int(bv) - v_int(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) - v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("-",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_SUB, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(MULK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        __int128 r = (__int128)v_int(bv) * v_int(cv);
                        if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) {
                            R(_a) = v_int48((int64_t)r);
                            DISPATCH_NEXT();
                        }
                    } else if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) * v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    pyl_arith(vm, OP_MUL, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(DIVK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_double(bv) && v_is_double(cv) && v_dbl(cv) != 0.0) {
                        R(_a) = v_dblv(v_dbl(bv) / v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) != 0) {
                        R(_a) = v_dblv((double)v_int(bv) / (double)v_int(cv));
                        DISPATCH_NEXT();
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0)
                        VM_RAISE_IN_VM(EXC_ZERODIV, "division by zero");
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("/",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_DIV, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(IDIVK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) != 0) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        int64_t q = x / y, r = x % y;
                        if (r != 0 && ((r < 0) != (y < 0)))
                            q--;
                        if (i_fits48(q)) {
                            R(_a) = v_int48(q);
                            DISPATCH_NEXT();
                        }
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0)
                        VM_RAISE_IN_VM(EXC_ZERODIV, "integer division or modulo by zero");
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("//",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_IDIV, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(MODK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) != 0) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        int64_t r = x % y;
                        if (r != 0 && ((r < 0) != (y < 0)))
                            r += y;
                        R(_a) = v_int48(r);
                        DISPATCH_NEXT();
                    }
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) == 0)
                        VM_RAISE_IN_VM(EXC_ZERODIV, "integer division or modulo by zero");
                    SAVE_PC();
                    pyl_arith(vm, OP_MOD, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(BANDK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int48(v_int(bv) & v_int(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("&",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_BAND, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(BORK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int48(v_int(bv) | v_int(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("|",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_BOR, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(BXORK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int48(v_int(bv) ^ v_int(cv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("^",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_BXOR, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SHLK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        if (x >= 0 && y >= 0 && y < 48) {
                            __int128 r = (__int128)x << y;
                            if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) {
                                R(_a) = v_int48((int64_t)r);
                                DISPATCH_NEXT();
                            }
                        }
                    }
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR("<<",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_SHL, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SHRK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv) && v_int(cv) >= 0) {
                        int64_t x = v_int(bv), y = v_int(cv);
                        R(_a) = v_int48(y >= 48 ? (x < 0 ? -1 : 0) : (x >> y));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    if (__builtin_expect(vm.mon_any == 0, 1))
                        VM_LOCAL_BIN_NUM_STR_ERR(">>",
                                                 ((v_is_int(bv) || v_is_double(bv)) &&
                                                  (v_is_ptr(cv) && v_ptr(cv)->tt == T_STR)) ||
                                                     ((v_is_int(cv) || v_is_double(cv)) &&
                                                      (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)));
                    pyl_arith(vm, OP_SHR, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(ISEQK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int(bv) == v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dbl(bv) == v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_eq(vm, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(ISNEK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int(bv) != v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dbl(bv) != v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_ne(vm, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(ISLTK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int(bv) < v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dbl(bv) < v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, _a, 0);
                    VM_BREAK();
                }
                VM_CASE(ISLEK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int(bv) <= v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dbl(bv) <= v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, _a, 1);
                    VM_BREAK();
                }
                VM_CASE(ISGTK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int(bv) > v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dbl(bv) > v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, _a, 2);
                    VM_BREAK();
                }
                VM_CASE(ISGEK) {
                    uint32_t _a = i_a(inst);
                    uint32_t _k = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                    Value bv = base[i_b(inst)], cv = kconst_at_save(vm, ci, pc, proto, _k);
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(_a) = v_int(bv) >= v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dbl(bv) >= v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, _a, 3);
                    VM_BREAK();
                }
                VM_CASE(BNOT) {
                    Value bv = base[i_b(inst)];
                    if (v_is_int(bv)) {
                        R(i_a(inst)) = v_int48(~v_int(bv));
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    pyl_unary(vm, OP_BNOT, bv, i_a(inst));
                    VM_BREAK();
                } // B 轨 dst
                VM_CASE(NOT) {
                    Value bv = R(i_b(inst));
                    if (!v_is_ptr(bv) && bv != VAL_UNDEF) {
                        R(i_a(inst)) = v_truthy_raw(bv) ? VAL_FALSE : VAL_TRUE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    pyl_truthy(vm, bv, i_a(inst), true); // B 轨 dst（invert=true 写反转布尔）

                    VM_BREAK();
                }
                VM_CASE(ISNONE) {
                    Value bv = R(i_b(inst));
                    if (__builtin_expect(bv == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, bv);
                    }
                    R(i_a(inst)) = bv == VAL_NONE ? VAL_TRUE : VAL_FALSE;
                    DISPATCH_NEXT();
                }
                VM_CASE(TRYGETFIELD) { // ??. 全吞读取：k=0 属性 / k=1 下标；None/缺失 → None，其他异常照抛
                    uint32_t _a = i_a(inst);
                    Value obj = base[i_b(inst)];
                    if (i_k(inst)) {
                        SAVE_PC();
                        Value out;
                        chk_def(vm, obj);
                        chk_def(vm, base[i_c(inst)]);
                        pyl_trygetitem(vm, obj, base[i_c(inst)], &out, _a); // B 轨 dst
                        VM_BREAK();
                    }
                    uint32_t kx = (ext << 8) | i_c(inst);
                    ext = 0; // EXTEND 高位拼低 8 位；随即清零
                    Str *name = kname_at(vm, ci, pc, proto, kx);
                    Value out;
                    if (__builtin_expect(obj == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, obj);
                    }
                    SAVE_PC();
                    pyl_trygetattr(vm, obj, name, &out, _a); // B 轨 dst（ok?out:None）

                    VM_BREAK();
                }
                VM_CASE(LEN) {
                    Value v = R(i_b(inst));
                    if (v_is_ptr(v)) {
                        GCObject *o = v_ptr(v);
                        int64_t n = -1;
                        switch (o->tt) {
                        case T_LIST:
                            n = (int64_t)((List *)o)->size;
                            break;
                        case T_TUPLE:
                            n = (int64_t)((Tuple *)o)->len;
                            break;
                        case T_DICT:
                            n = (int64_t)((Dict *)o)->elive;
                            break;
                        case T_SET:
                            n = (int64_t)((Set *)o)->items->elive;
                            break;
                        case T_BYTES:
                            n = (int64_t)((Bytes *)o)->len;
                            break;
                        case T_BYTEARRAY:
                            n = (int64_t)((ByteArray *)o)->size;
                            break;
                        case T_STR:
                            if (o->marked & GC_ASCII) {
                                n = (int64_t)((Str *)o)->len;
                            }
                            break;
                        default:
                            break;
                        }
                        if (n >= 0) {
                            R(i_a(inst)) = v_int48(n);
                            DISPATCH_NEXT();
                        }
                    }
                    SAVE_PC();
                    pyl_len(vm, v, i_a(inst));
                }
                VM_BREAK(); // B 轨 dst（重载内物化 int）

                VM_CASE(CONCAT) {
                    SAVE_PC();
                    // k=1：codegen 展平的左结合 + 链（a+b+c）。k=0 保留 f-string 的 str() 拼接语义。
                    if (i_k(inst)) {
                        uint32_t b0 = i_b(inst), c0 = i_c(inst);
                        bool all_str = true, all_int = true, all_ascii = true;
                        uint64_t total = 0;
                        for (uint32_t r = b0; r <= c0; r++) {
                            Value v = vm.co->ci->base[r];
                            chk_def(vm, v);
                            if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
                                Str *s = (Str *)v_ptr(v);
                                total += s->len;
                                all_ascii = all_ascii && (s->h.marked & GC_ASCII) != 0;
                            } else {
                                all_str = false;
                            }
                            if (!v_is_int(v))
                                all_int = false;
                        }
                        if (all_str) { // 一次分配结果串，省掉每个中间串
                            if (total > 0x7FFFFFFFu)
                                pyl_error(vm, EXC_MEMORY, "string too large");
                            // ASCII 与否必须在分配前定：非 ASCII 结果的尾部要多分配码点长度槽。
                            // 顺手填值：拼接的码点数 = 各段码点数之和（各段的槽顺带算好）。
                            uint64_t cps = 0;
                            if (!all_ascii) {
                                for (uint32_t r = b0; r <= c0; r++)
                                    cps += pyl_str_cplen_vm(vm, (Str *)v_ptr(vm.co->ci->base[r]));
                            }
                            Str *out = (Str *)gc_alloc(vm, T_STR,
                                                       pyl_str_alloc_size((uint32_t)total, !all_ascii));
                            out->hash = 0;
                            out->len = (uint32_t)total;
                            uint32_t off = 0;
                            for (uint32_t r = b0; r <= c0; r++) {
                                Str *s = (Str *)v_ptr(vm.co->ci->base[r]);
                                if (s->len)
                                    memcpy(out->data + off, s->data, s->len);
                                off += s->len;
                            }
                            out->data[(uint32_t)total] = 0;
                            if (all_ascii)
                                out->h.marked |= GC_ASCII;
                            else
                                pyl_str_cp_hint(out, (uint32_t)cps);
                            vm.co->ci->base[i_a(inst)] = v_ptrv(out);
                            gc_safepoint_blocked(vm);
                            VM_BREAK();
                        }
                        if (all_int) { // 纯整数链：单趟累加（溢出退回两两 pyl_arith 走 bigint）
                            int64_t acc = 0;
                            bool ovf = false;
                            for (uint32_t r = b0; r <= c0; r++)
                                if (__builtin_add_overflow(acc, v_int(vm.co->ci->base[r]), &acc)) {
                                    ovf = true;
                                    break;
                                }
                            if (!ovf) {
                                vm.co->ci->base[i_a(inst)] = pyl_int(vm, acc);
                                gc_safepoint_blocked(vm);
                                VM_BREAK();
                            }
                        }
                        vm_op_concat_generic(vm, i_a(inst), b0, c0);
                        gc_safepoint_blocked(vm);
                        VM_BREAK();
                    }
                    vm_op_concat_slow(vm, i_a(inst), i_b(inst), i_c(inst));
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(IN) {
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (__builtin_expect(bv == VAL_UNDEF || cv == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, bv);
                        chk_def(vm, cv);
                    }
                    if (v_is_ptr(cv)) {
                        uint8_t ctt = v_ptr(cv)->tt;
                        if (ctt == T_DICT || ctt == T_SET) {
                            Dict *d = (ctt == T_DICT) ? (Dict *)v_ptr(cv) : ((Set *)v_ptr(cv))->items;
                            bool found = false;
                            if (!d) {
                                if (v_is_int(bv) || (v_is_ptr(bv) && v_ptr(bv)->tt == T_STR)) {
                                    R(i_a(inst)) = VAL_FALSE;
                                    DISPATCH_NEXT();
                                }
                            } else if (dict_try_has_fast(d, bv, &found)) {
                                R(i_a(inst)) = found ? VAL_TRUE : VAL_FALSE;
                                DISPATCH_NEXT();
                            }
                        }
                    }
                    SAVE_PC();
                    pyl_contains(vm, bv, cv, i_a(inst)); // B 轨 dst

                    VM_BREAK();
                }

                // pyl_cmp 返回 2 = NaN 无序
                VM_CASE(ISEQ) {
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(i_a(inst)) = v_int(bv) == v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT(); // 纯寄存器
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(i_a(inst)) = v_dbl(bv) == v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_ptr(bv) && v_is_ptr(cv) && v_ptr(bv)->tt == T_STR && v_ptr(cv)->tt == T_STR) {
                        Str *sa = (Str *)v_ptr(bv), *sb = (Str *)v_ptr(cv);
                        bool eq = sa == sb;
                        if (!eq && sa->len == sb->len) {
                            if (sa->len < 128)
                                eq = sa->len == 0 || memcmp(sa->data, sb->data, sa->len) == 0;
                            else
                                eq = ::pyl::simd::bytes_equal(sa->data, sb->data, sa->len);
                        }
                        R(i_a(inst)) = eq ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_eq(vm, bv, cv, i_a(inst)); // B 轨 dst
                    VM_BREAK();
                }
                VM_CASE(ISNE) {
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(i_a(inst)) = v_int(bv) != v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(i_a(inst)) = v_dbl(bv) != v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_ptr(bv) && v_is_ptr(cv) && v_ptr(bv)->tt == T_STR && v_ptr(cv)->tt == T_STR) {
                        Str *sa = (Str *)v_ptr(bv), *sb = (Str *)v_ptr(cv);
                        bool eq = sa == sb;
                        if (!eq && sa->len == sb->len) {
                            if (sa->len < 128)
                                eq = sa->len == 0 || memcmp(sa->data, sb->data, sa->len) == 0;
                            else
                                eq = ::pyl::simd::bytes_equal(sa->data, sb->data, sa->len);
                        }
                        R(i_a(inst)) = eq ? VAL_FALSE : VAL_TRUE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_ne(vm, bv, cv, i_a(inst)); // B 轨 dst
                    VM_BREAK();
                }
                VM_CASE(ISLT) {
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(i_a(inst)) = v_int(bv) < v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(i_a(inst)) = v_dbl(bv) < v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, i_a(inst), 0); // B 轨 dst（cmpop=0）
                    VM_BREAK();
                }
                VM_CASE(ISLE) {
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(i_a(inst)) = v_int(bv) <= v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(i_a(inst)) = v_dbl(bv) <= v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, i_a(inst), 1); // B 轨 dst（cmpop=1）
                    VM_BREAK();
                }
                VM_CASE(ISGT) {
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(i_a(inst)) = v_int(bv) > v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(i_a(inst)) = v_dbl(bv) > v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, i_a(inst), 2); // B 轨 dst（cmpop=2）
                    VM_BREAK();
                }
                VM_CASE(ISGE) {
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        R(i_a(inst)) = v_int(bv) >= v_int(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(i_a(inst)) = v_dbl(bv) >= v_dbl(cv) ? VAL_TRUE : VAL_FALSE;
                        DISPATCH_NEXT();
                    }
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, i_a(inst), 3); // B 轨 dst（cmpop=3）
                    VM_BREAK();
                }
                VM_CASE(ISID) {
                    Value bv = R(i_b(inst)), cv = R(i_c(inst));
                    SAVE_PC();
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    R(i_a(inst)) = bv == cv ? VAL_TRUE : VAL_FALSE;
                    DISPATCH_NEXT(); // 纯寄存器
                }

                VM_CASE(JMP) {
                    int32_t off = i_sj(inst);
                    bool mon_ran = false;
                    if (__builtin_expect(vm.mon_any != 0, 0)) {
                        uint32_t cur = (uint32_t)(pc - 1 - proto->code);
                        uint32_t dest = (uint32_t)(pc + off - proto->code);
                        mon_branch_event(vm, proto, cur, dest, true);
                        mon_ran = true;
                    }
                    pc += off;
                    if (off < 0 && __builtin_expect(gc_backedge_due(vm), 0)) {
                        ci->saved_pc = pc - off; // 回边故障点仍是 JMP 自身（pc 已移到目标）
                        gc_safepoint_blocked(vm);
                        if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                        VM_BREAK();
                    }
                    if (mon_ran) {
                        VM_BREAK();
                    } // 回调可触发 stack_grow：须经 SYNC 重取 ci/base/proto
                    if (off < 0) {
                        // 轻量模板 JIT：回边处按热度编译/进入循环区域；监控/剖析/green 模式保持解释执行。
                        uint32_t tgt = (uint32_t)(pc - proto->code);
                        uint32_t jmp_idx = (uint32_t)((int64_t)tgt - (int64_t)off - 1);
                        if (__builtin_expect(!(proto->jit_hot & 0x80000000u) && vm.mon_any == 0 && vm.mon_active == 0 &&
                                                 vm.prof == 0 && !(vm.co && vm.co->green_mode) && vm.err_pending == 0,
                                             1)) {
                            uint32_t next_pc = 0;
                            if (pyl_jit_try_run(vm, ci, proto, tgt, jmp_idx, &next_pc)) {
                                ci = vm.co->ci;
                                base = ci->base;
                                proto = ci->proto;
                                pc = proto->code + next_pc;
                                VM_BREAK();
                            }
                        }
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(JMPF) { // iAsBx：A=条件寄存器，sBx=偏移
                    Value cond = R(i_a(inst));
                    if (__builtin_expect(cond == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, cond);
                    }
                    bool truth;
                    bool reentered = false;
                    if (!v_is_ptr(cond)) {
                        truth = v_truthy_raw(cond);
                    } else {
                        SAVE_PC();
                        truth = pyl_truthy(vm, cond);
                        reentered = true;
                    }
                    if (!truth) {
                        int32_t off = i_sbx(inst);
                        if (__builtin_expect(vm.mon_any != 0, 0)) {
                            uint32_t cur = (uint32_t)(pc - 1 - proto->code);
                            mon_branch_event(vm, proto, cur, (uint32_t)(pc + off - proto->code), false);
                            reentered = true;
                        }
                        pc += off;
                        if (off < 0 && __builtin_expect(gc_backedge_due(vm), 0)) {
                            ci->saved_pc = pc - off; // 回边故障点仍是条件跳转自身
                            gc_safepoint_blocked(vm);
                            if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                            reentered = true;
                        }
                    }
                    if (reentered) {
                        VM_BREAK();
                    }
                    DISPATCH_NEXT();
                }
                VM_CASE(JMPT) {
                    Value cond = R(i_a(inst));
                    if (__builtin_expect(cond == VAL_UNDEF, 0)) {
                        SAVE_PC();
                        chk_def(vm, cond);
                    }
                    bool truth;
                    bool reentered = false;
                    if (!v_is_ptr(cond)) {
                        truth = v_truthy_raw(cond);
                    } else {
                        SAVE_PC();
                        truth = pyl_truthy(vm, cond);
                        reentered = true;
                    }
                    if (truth) {
                        int32_t off = i_sbx(inst);
                        if (__builtin_expect(vm.mon_any != 0, 0)) {
                            uint32_t cur = (uint32_t)(pc - 1 - proto->code);
                            mon_branch_event(vm, proto, cur, (uint32_t)(pc + off - proto->code), false);
                            reentered = true;
                        }
                        pc += off;
                        if (off < 0 && __builtin_expect(gc_backedge_due(vm), 0)) {
                            ci->saved_pc = pc - off; // 回边故障点仍是条件跳转自身
                            gc_safepoint_blocked(vm);
                            if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                            reentered = true;
                        }
                    }
                    if (reentered) {
                        VM_BREAK();
                    }
                    DISPATCH_NEXT();
                }

                VM_CASE(GETITER) {
                    SAVE_PC();
                    chk_def(vm, R(i_b(inst)));
                    if (!vm_getiter_inst_gen_fast(vm, base[i_b(inst)], i_a(inst)))
                        pyl_getiter(vm, base[i_b(inst)], i_a(inst)); // B 轨 dst

                    VM_BREAK();
                }
                VM_CASE(FORITER) {
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    if (__builtin_expect(vm.mon_any == 0 && !vm.prof, 1)) {
                        int frc = vm_foriter_try_fast(vm, inst, ci, base, proto, pc);
                        if (frc == 1)
                            DISPATCH_NEXT();
                        if (frc == 2)
                            return ExecOutcome{VAL_NONE, 1};
                    }
                    if (vm_foriter_step_generic(vm, proto, inst, pc, base, true) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }

                VM_CASE(FORPREP) {
                    SAVE_PC();
                    // 数值模式：源 T_RANGE → R[A..A+2] 落 cur/stop/step（int48 免装箱，越界 pyl_int 恒稳写）
                    uint32_t _a = i_a(inst);
                    Value srcv = R(_a);
                    chk_def(vm, srcv);
                    if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_RANGE) {
                        Range *r = (Range *)v_ptr(srcv);
                        if (r->step > 0 ? r->start >= r->stop : r->start <= r->stop) {
                            pc += i_sbx(inst); // 空循环：直达出口
                            VM_BREAK();
                        }
                        // 三状态槽写回：pyl_int 可分配可搬栈——一律经 ci->base 恒稳写（FORITER 越界同律）
                        int64_t vs[3] = {r->start, r->stop, r->step};
                        for (int i = 0; i < 3; i++)
                            vm.co->ci->base[_a + i] = i_fits48(vs[i]) ? v_int48(vs[i]) : pyl_int(vm, vs[i]);
                        VM_BREAK();
                    }
                    if (!vm_getiter_inst_gen_fast(vm, srcv, _a))
                        pyl_getiter(vm, srcv, _a); // B 轨 dst

                    VM_BREAK();
                }
                VM_CASE(FORLOOP) {
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    if (__builtin_expect(vm.mon_any == 0 && !vm.prof, 1)) {
                        int frc = vm_foriter_try_fast(vm, inst, ci, base, proto, pc);
                        if (frc == 1)
                            DISPATCH_NEXT();
                        if (frc == 2)
                            return ExecOutcome{VAL_NONE, 1};
                    }
                    if (vm_forloop_step_generic(vm, proto, inst, pc, base, true) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                // ---- quickened 循环：数值 int48 / list 迭代 / tuple 迭代 ----
                VM_CASE(FORLOOP_II) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _a = i_a(inst), _b = i_b(inst);
                    Value itv = base[_a];
                    if (v_is_int(itv)) {
                        Value stopv = base[_a + 1], stepv = base[_a + 2];
                        if (v_is_int(stopv) && v_is_int(stepv)) {
                            int64_t cur = v_int(itv), stop = v_int(stopv), step = v_int(stepv);
                            if (step > 0 ? cur >= stop : cur <= stop) {
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                                    base = vm.co->ci->base;
                                }
                                continue;
                            }
                            base[_b] = itv;
                            int64_t niv = cur + step;
                            if (i_fits48(niv))
                                base[_a] = v_int48(niv);
                            else {
                                SAVE_PC();
                                vm.co->ci->base[_a] = pyl_int(vm, niv);
                            }
                            bool reentered = false;
                            if (__builtin_expect(vm.mon_active != 0, 0)) {
                                mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                 (uint32_t)(pc + 1 - proto->code), false);
                                reentered = true;
                            }
                            pc += 1;
                            if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                ci->saved_pc = pc - 1; // 循环步进已 pc+=1：故障点回到本迭代指令
                                gc_safepoint_blocked(vm);
                                if (pyl_green_preempt_take(vm, pc, ci))
                                    return ExecOutcome{VAL_NONE, 1};
                                reentered = true;
                            }
                            if (reentered) {
                                VM_BREAK();
                            }
                            DISPATCH_NEXT();
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORLOOP);
                    if (vm_forloop_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(FORLOOP_LIST) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _a = i_a(inst), _b = i_b(inst);
                    Value itv = base[_a];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_LIST) {
                            List *l = (List *)v_ptr(it->src);
                            int64_t pos = it->pos;
                            if (pos < (int64_t)l->size) {
                                Value ev = l->items[pos];
                                it->pos = pos + 1;
                                base[_b] = ev;
                                bool reentered = false;
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                     (uint32_t)(pc + 1 - proto->code), false);
                                    reentered = true;
                                }
                                pc += 1;
                                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                    ci->saved_pc = pc - 1; // 循环步进已 pc+=1：故障点回到本迭代指令
                                    gc_safepoint_blocked(vm);
                                    if (pyl_green_preempt_take(vm, pc, ci))
                                        return ExecOutcome{VAL_NONE, 1};
                                    reentered = true;
                                }
                                if (reentered) {
                                    VM_BREAK();
                                }
                                DISPATCH_NEXT();
                            }
                            if (__builtin_expect(vm.mon_active != 0, 0))
                                mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                            VM_BREAK();
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORLOOP);
                    if (vm_forloop_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(FORLOOP_TUPLE) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _a = i_a(inst), _b = i_b(inst);
                    Value itv = base[_a];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_TUPLE) {
                            Tuple *t = (Tuple *)v_ptr(it->src);
                            int64_t pos = it->pos;
                            if (pos < (int64_t)t->len) {
                                Value ev = t->items[pos];
                                it->pos = pos + 1;
                                base[_b] = ev;
                                bool reentered = false;
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                     (uint32_t)(pc + 1 - proto->code), false);
                                    reentered = true;
                                }
                                pc += 1;
                                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                    ci->saved_pc = pc - 1; // 循环步进已 pc+=1：故障点回到本迭代指令
                                    gc_safepoint_blocked(vm);
                                    if (pyl_green_preempt_take(vm, pc, ci))
                                        return ExecOutcome{VAL_NONE, 1};
                                    reentered = true;
                                }
                                if (reentered) {
                                    VM_BREAK();
                                }
                                DISPATCH_NEXT();
                            }
                            if (__builtin_expect(vm.mon_active != 0, 0))
                                mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                            VM_BREAK();
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORLOOP);
                    if (vm_forloop_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(FORITER_LIST) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_LIST) {
                            List *l = (List *)v_ptr(it->src);
                            int64_t pos = it->pos;
                            if (pos < (int64_t)l->size) {
                                Value ev = l->items[pos];
                                it->pos = pos + 1;
                                base[_b] = ev;
                                bool reentered = false;
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                     (uint32_t)(pc + 1 - proto->code), false);
                                    reentered = true;
                                }
                                pc += 1;
                                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                    ci->saved_pc = pc - 1; // 循环步进已 pc+=1：故障点回到本迭代指令
                                    gc_safepoint_blocked(vm);
                                    if (pyl_green_preempt_take(vm, pc, ci))
                                        return ExecOutcome{VAL_NONE, 1};
                                    reentered = true;
                                }
                                if (reentered) {
                                    VM_BREAK();
                                }
                                DISPATCH_NEXT();
                            }
                            if (__builtin_expect(vm.mon_active != 0, 0))
                                mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                            VM_BREAK();
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORITER);
                    if (vm_foriter_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(FORITER_TUPLE) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_TUPLE) {
                            Tuple *t = (Tuple *)v_ptr(it->src);
                            int64_t pos = it->pos;
                            if (pos < (int64_t)t->len) {
                                Value ev = t->items[pos];
                                it->pos = pos + 1;
                                base[_b] = ev;
                                bool reentered = false;
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                     (uint32_t)(pc + 1 - proto->code), false);
                                    reentered = true;
                                }
                                pc += 1;
                                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                    ci->saved_pc = pc - 1; // 循环步进已 pc+=1：故障点回到本迭代指令
                                    gc_safepoint_blocked(vm);
                                    if (pyl_green_preempt_take(vm, pc, ci))
                                        return ExecOutcome{VAL_NONE, 1};
                                    reentered = true;
                                }
                                if (reentered) {
                                    VM_BREAK();
                                }
                                DISPATCH_NEXT();
                            }
                            if (__builtin_expect(vm.mon_active != 0, 0))
                                mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                            VM_BREAK();
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORITER);
                    if (vm_foriter_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(FORITER_BYTES) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_BYTES) {
                            Bytes *b = (Bytes *)v_ptr(it->src);
                            int64_t pos = it->pos;
                            if (pos < (int64_t)b->len) {
                                uint8_t ch = (uint8_t)b->data[pos];
                                it->pos = pos + 1;
                                base[_b] = v_int48(ch);
                                bool reentered = false;
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                     (uint32_t)(pc + 1 - proto->code), false);
                                    reentered = true;
                                }
                                pc += 1;
                                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                    ci->saved_pc = pc - 1; // 循环步进已 pc+=1：故障点回到本迭代指令
                                    gc_safepoint_blocked(vm);
                                    if (pyl_green_preempt_take(vm, pc, ci))
                                        return ExecOutcome{VAL_NONE, 1};
                                    reentered = true;
                                }
                                if (reentered) {
                                    VM_BREAK();
                                }
                                DISPATCH_NEXT();
                            }
                            if (__builtin_expect(vm.mon_active != 0, 0))
                                mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                            VM_BREAK();
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORITER);
                    if (vm_foriter_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(FORITER_STR) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_STR &&
                            (v_ptr(it->src)->marked & mm::OBJ_ASCII)) {
                            Str *s = (Str *)v_ptr(it->src);
                            int64_t pos = it->pos;
                            if (pos < (int64_t)s->len) {
                                uint8_t ch = (uint8_t)s->data[pos];
                                Str *cs = vm.small_char_strs[ch];
                                if (__builtin_expect(cs != nullptr, 1)) {
                                    it->pos = pos + 1;
                                    base[_b] = v_ptrv(cs);
                                    bool reentered = false;
                                    if (__builtin_expect(vm.mon_active != 0, 0)) {
                                        mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                         (uint32_t)(pc + 1 - proto->code), false);
                                        reentered = true;
                                    }
                                    pc += 1;
                                    if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                        ci->saved_pc = pc - 1;
                                        gc_safepoint_blocked(vm);
                                        if (pyl_green_preempt_take(vm, pc, ci))
                                            return ExecOutcome{VAL_NONE, 1};
                                        reentered = true;
                                    }
                                    if (reentered) {
                                        VM_BREAK();
                                    }
                                    DISPATCH_NEXT();
                                }
                            } else {
                                if (__builtin_expect(vm.mon_active != 0, 0))
                                    mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                                VM_BREAK();
                            }
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORITER);
                    if (vm_foriter_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(FORITER_BYTEARRAY) {
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_BYTEARRAY) {
                            ByteArray *ba = (ByteArray *)v_ptr(it->src);
                            int64_t pos = it->pos;
                            if (pos < (int64_t)ba->size && ba->data) {
                                uint8_t ch = ba->data[pos];
                                it->pos = pos + 1;
                                base[_b] = v_int48(ch);
                                bool reentered = false;
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                     (uint32_t)(pc + 1 - proto->code), false);
                                    reentered = true;
                                }
                                pc += 1;
                                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                    ci->saved_pc = pc - 1; // 循环步进已 pc+=1：故障点回到本迭代指令
                                    gc_safepoint_blocked(vm);
                                    if (pyl_green_preempt_take(vm, pc, ci))
                                        return ExecOutcome{VAL_NONE, 1};
                                    reentered = true;
                                }
                                if (reentered) {
                                    VM_BREAK();
                                }
                                DISPATCH_NEXT();
                            }
                            if (__builtin_expect(vm.mon_active != 0, 0))
                                mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                            VM_BREAK();
                        }
                    }
                    SAVE_PC();
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_FORITER);
                    if (vm_foriter_step_generic(vm, proto, inst, pc, base, false) != 0)
                        return ExecOutcome{VAL_NONE, 1};
                    VM_BREAK();
                }
                VM_CASE(SLICE_GET) { // dst=A；slice 三量在 A+1..A+3（缺省=VAL_NONE），obj=B
                    SAVE_PC();
                    uint32_t _a = i_a(inst);
                    Value ov = base[i_b(inst)];
                    Value stv = base[_a + 1], spv = base[_a + 2], sav = base[_a + 3];
                    chk_def(vm, ov);
                    chk_def(vm, stv);
                    chk_def(vm, spv);
                    chk_def(vm, sav);
                    if (sav == VAL_NONE && v_is_ptr(ov) &&
                        (stv == VAL_NONE || v_is_int(stv)) && (spv == VAL_NONE || v_is_int(spv))) {
                        uint8_t ott = v_ptr(ov)->tt;
                        if (ott == T_BYTES || (ott == T_STR && (v_ptr(ov)->marked & mm::OBJ_ASCII))) {
                            int64_t len = (ott == T_BYTES) ? (int64_t)((Bytes *)v_ptr(ov))->len
                                                         : (int64_t)((Str *)v_ptr(ov))->len;
                            int64_t lo = (stv == VAL_NONE) ? 0 : v_int(stv);
                            int64_t hi = (spv == VAL_NONE) ? len : v_int(spv);
                            if (lo < 0) { lo += len; if (lo < 0) lo = 0; }
                            else if (lo > len) lo = len;
                            if (hi < 0) { hi += len; if (hi < 0) hi = 0; }
                            else if (hi > len) hi = len;
                            uint32_t cnt = (hi > lo) ? (uint32_t)(hi - lo) : 0u;
                            if (ott == T_BYTES) {
                                Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + cnt);
                                b->len = cnt;
                                b->hash = 0;
                                if (cnt) {
                                    Bytes *srcb = (Bytes *)v_ptr(base[i_b(inst)]);
                                    memcpy(b->data, srcb->data + lo, cnt);
                                }
                                R(_a) = v_ptrv(b);
                                DISPATCH_NEXT();
                            } else {
                                if (cnt == (uint32_t)len) {
                                    R(_a) = base[i_b(inst)];
                                    DISPATCH_NEXT();
                                }
                                if (cnt > 64) {
                                    Str *ns = pyl_str_alloc(vm, cnt, false);
                                    Str *srcs = (Str *)v_ptr(base[i_b(inst)]);
                                    memcpy(ns->data, srcs->data + lo, cnt);
                                    R(_a) = v_ptrv(pyl_str_finalize(vm, ns, cnt, true));
                                } else {
                                    Str *srcs = (Str *)v_ptr(base[i_b(inst)]);
                                    R(_a) = v_ptrv(pyl_str_new_ascii(vm, srcs->data + lo, cnt));
                                }
                                DISPATCH_NEXT();
                            }
                        } else if (ott == T_LIST || ott == T_TUPLE) {
                            int64_t len = (ott == T_LIST) ? (int64_t)((List *)v_ptr(ov))->size
                                                        : (int64_t)((Tuple *)v_ptr(ov))->len;
                            int64_t lo = (stv == VAL_NONE) ? 0 : v_int(stv);
                            int64_t hi = (spv == VAL_NONE) ? len : v_int(spv);
                            if (lo < 0) {
                                lo += len;
                                if (lo < 0)
                                    lo = 0;
                            } else if (lo > len) {
                                lo = len;
                            }
                            if (hi < 0) {
                                hi += len;
                                if (hi < 0)
                                    hi = 0;
                            } else if (hi > len) {
                                hi = len;
                            }
                            uint32_t cnt = (hi > lo) ? (uint32_t)(hi - lo) : 0u;
                            if (ott == T_TUPLE) {
                                if (cnt == (uint32_t)len) {
                                    R(_a) = base[i_b(inst)];
                                    DISPATCH_NEXT();
                                }
                                if (cnt == 0) {
                                    R(_a) = v_ptrv(vm.empty_tuple);
                                    DISPATCH_NEXT();
                                }
                                Tuple *nt = pyl_new_tuple_n(vm, cnt);
                                Tuple *srct = (Tuple *)v_ptr(base[i_b(inst)]);
                                memcpy(nt->items, srct->items + lo, (size_t)cnt * sizeof(Value));
                                nt->len = cnt;
                                if (gc_fill_barrier_needed(vm, (GCObject *)nt)) {
                                    for (uint32_t i = 0; i < cnt; i++)
                                        gc_barrier(vm, (GCObject *)nt, nt->items[i]);
                                }
                                R(_a) = v_ptrv(nt);
                                DISPATCH_NEXT();
                            } else {
                                List *nl = pyl_new_list_n(vm, cnt);
                                List *srcl = (List *)v_ptr(base[i_b(inst)]);
                                if (cnt)
                                    memcpy(nl->items, srcl->items + lo, (size_t)cnt * sizeof(Value));
                                nl->size = cnt;
                                list_set_strat(nl, cnt ? list_strat(srcl) : LIST_STRAT_EMPTY);
                                if (cnt && gc_fill_barrier_needed(vm, (GCObject *)nl)) {
                                    for (uint32_t i = 0; i < cnt; i++)
                                        gc_barrier_chunk(vm, (GCObject *)nl, i >> 6, nl->items[i]);
                                }
                                R(_a) = v_ptrv(nl);
                                DISPATCH_NEXT();
                            }
                        }
                    }
                    Value fastv;
                    if (pyl_slice_get_fast(vm, ov, stv, spv, sav, &fastv)) {
                        R(i_a(inst)) = fastv; // 精确 str/bytes/bytearray 切片：免 Slice 对象与通用分派
                        DISPATCH_NEXT();
                    }
                    Slice *sl = pyl_new_slice(vm, stv, spv, sav);
                    base[_a] = v_ptrv(sl); // 切片对象在 pyl_getitem 期间由目标槽挂根
                    pyl_getitem(vm, base[i_b(inst)], base[_a], _a); // B 轨 dst
                    base = vm.co->ci->base;                     // 用户 __getitem__ 可搬栈
                    continue;
                }

                VM_CASE(UNPACK_SEQUENCE) { // k=0 顺序解包（C=元素数）/ k=1 星号解包（C=before|after<<4）
                    SAVE_PC();
                    uint32_t dst = i_a(inst), c = i_c(inst);
                    Value src = base[i_b(inst)];
                    chk_def(vm, src);
                    if (i_k(inst))
                        vm_unpack_ex(vm, src, c & 0x0F, (c >> 4) & 0x0F, dst);
                    else
                        vm_unpack_sequence(vm, src, c, dst);
                    VM_BREAK();
                }

                VM_CASE(FORITER_DICT) {
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_DICT) {
                            Dict *d = (Dict *)v_ptr(it->src);
                            if (d->gen != it->gen)
                                pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
                            while (it->pos < (int64_t)d->esize) {
                                Entry &e = d->entries[it->pos++];
                                if (e.k != VAL_UNDEF) {
                                    base[_b] = e.k;
                                    FORITER_YIELD_TAIL();
                                }
                            }
                            FORITER_STOP_TAIL();
                        }
                    }
                    FORITER_DEOPT();
                }
                VM_CASE(FORITER_DICT_KEYS) {
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_DICTVIEW &&
                            ((DictView *)v_ptr(it->src))->kind == 0) {
                            Dict *d = ((DictView *)v_ptr(it->src))->d;
                            if (d->gen != it->gen)
                                pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
                            while (it->pos < (int64_t)d->esize) {
                                Entry &e = d->entries[it->pos++];
                                if (e.k != VAL_UNDEF) {
                                    base[_b] = e.k;
                                    FORITER_YIELD_TAIL();
                                }
                            }
                            FORITER_STOP_TAIL();
                        }
                    }
                    FORITER_DEOPT();
                }
                VM_CASE(FORITER_DICT_VALUES) {
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_DICTVIEW &&
                            ((DictView *)v_ptr(it->src))->kind == 1) {
                            Dict *d = ((DictView *)v_ptr(it->src))->d;
                            if (d->gen != it->gen)
                                pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
                            while (it->pos < (int64_t)d->esize) {
                                Entry &e = d->entries[it->pos++];
                                if (e.k != VAL_UNDEF) {
                                    base[_b] = e.v;
                                    FORITER_YIELD_TAIL();
                                }
                            }
                            FORITER_STOP_TAIL();
                        }
                    }
                    FORITER_DEOPT();
                }
                VM_CASE(FORITER_DICT_ITEMS) {
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_DICTVIEW &&
                            ((DictView *)v_ptr(it->src))->kind == 2) {
                            Dict *d = ((DictView *)v_ptr(it->src))->d;
                            if (d->gen != it->gen)
                                pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
                            int64_t p = it->pos;
                            while (p < (int64_t)d->esize && d->entries[p].k == VAL_UNDEF)
                                p++;
                            if (p >= (int64_t)d->esize) {
                                it->pos = p;
                                FORITER_STOP_TAIL();
                            }
                            Entry e0 = d->entries[p];
                            if (__builtin_expect(vm.mon_active == 0 && (size_t)(pc + 1 - proto->code) < proto->ncode &&
                                                     i_op(pc[1]) == OP_UNPACK_SEQUENCE && i_k(pc[1]) == 0 &&
                                                     i_c(pc[1]) == 2 && i_b(pc[1]) == _b,
                                                 1)) {
                                Instruction next_inst = pc[1];
                                it->pos = p + 1;
                                uint32_t dst = i_a(next_inst);
                                base[dst] = e0.k;
                                base[dst + 1] = e0.v;
                                pc += 2;
                                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                    ci->saved_pc = pc - 1;
                                    gc_safepoint_blocked(vm);
                                    if (pyl_green_preempt_take(vm, pc, ci))
                                        return ExecOutcome{VAL_NONE, 1};
                                    VM_BREAK();
                                }
                                DISPATCH_NEXT();
                            }
                            Tuple *t = pyl_new_tuple_n(vm, 2);
                            Value *nb = vm.co->ci->base;
                            Value itv2 = nb[i_a(inst)];
                            if (!(v_is_ptr(itv2) && v_ptr(itv2)->tt == T_ITER)) {
                                FORITER_DEOPT();
                            }
                            Iter *it2 = (Iter *)v_ptr(itv2);
                            Dict *d2 = ((DictView *)v_ptr(it2->src))->d;
                            if (d2->gen != it2->gen)
                                pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
                            Entry e = d2->entries[p];
                            it2->pos = p + 1;
                            t->items[0] = e.k;
                            t->items[1] = e.v;
                            t->len = 2;
                            if (gc_fill_barrier_needed(vm, (GCObject *)t)) {
                                gc_barrier(vm, (GCObject *)t, e.k);
                                gc_barrier(vm, (GCObject *)t, e.v);
                            }
                            nb[_b] = v_ptrv(t);
                            FORITER_YIELD_TAIL();
                        }
                    }
                    FORITER_DEOPT();
                }
                VM_CASE(FORITER_RANGE) {
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    uint32_t _b = i_b(inst);
                    Value itv = base[i_a(inst)];
                    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                        Iter *it = (Iter *)v_ptr(itv);
                        if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_RANGE) {
                            Range *r = (Range *)v_ptr(it->src);
                            __int128 v = (__int128)r->start + (__int128)it->pos * (__int128)r->step;
                            bool done = r->step > 0 ? v >= (__int128)r->stop : v <= (__int128)r->stop;
                            if (!done) {
                                int64_t iv = (int64_t)v;
                                if (i_fits48(iv)) {
                                    it->pos += 1;
                                    base[_b] = v_int48(iv);
                                } else {
                                    vm.co->ci->base[_b] = pyl_int(vm, iv);
                                    Value *nb = vm.co->ci->base;
                                    Value itv2 = nb[i_a(inst)];
                                    if (v_is_ptr(itv2) && v_ptr(itv2)->tt == T_ITER)
                                        ((Iter *)v_ptr(itv2))->pos += 1;
                                }
                                FORITER_YIELD_TAIL();
                            }
                            FORITER_STOP_TAIL();
                        }
                    }
                    FORITER_DEOPT();
                }
                VM_CASE(FORITER_SPEC) { // C=子类型：0 ENUM / 1 ZIP / 2 REVERSED（k=1 时为 FORLOOP 特化）
                    SAVE_PC();
                    if (vm.prof)
                        prof_sample(vm);
                    uint8_t sub = i_c(inst);
                    if (sub == FIS_ENUM) {
                        uint32_t _b = i_b(inst);
                        Value itv = base[i_a(inst)];
                        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_NATITER) {
                            NatIter *ni = (NatIter *)v_ptr(itv);
                            if (ni->kind == 5 && ni->n == 1) {
                            Value inner = ni_its(ni)[0];
                            int64_t idx = ni->aux;
                            if (idx == INT64_MAX)
                                pyl_error(vm, EXC_OVERFLOW, "enumerate counter overflow");
                            if (i_fits48(idx) && vm_iter_fast_supported(inner)) {
                                if (__builtin_expect(vm.mon_active == 0 &&
                                                         (size_t)(pc + 1 - proto->code) < proto->ncode &&
                                                         i_op(pc[1]) == OP_UNPACK_SEQUENCE && i_k(pc[1]) == 0 &&
                                                         i_c(pc[1]) == 2 && i_b(pc[1]) == _b,
                                                     1)) {
                                    Value a;
                                    int r = vm_fast_iter_next(inner, &a);
                                    if (r < 0)
                                        FORITER_DEOPT();
                                    if (r == 0)
                                        FORITER_STOP_TAIL();
                                    ni->aux = idx + 1;
                                    uint32_t dst = i_a(pc[1]);
                                    base[dst] = v_int48(idx);
                                    base[dst + 1] = a;
                                    pc += 2;
                                    if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                        ci->saved_pc = pc - 1;
                                        gc_safepoint_blocked(vm);
                                        if (pyl_green_preempt_take(vm, pc, ci))
                                            return ExecOutcome{VAL_NONE, 1};
                                        VM_BREAK();
                                    }
                                    DISPATCH_NEXT();
                                }
                                Tuple *t = pyl_new_tuple_n(vm, 2);
                                Value *nb = vm.co->ci->base;
                                Value itv2 = nb[i_a(inst)];
                                if (!(v_is_ptr(itv2) && v_ptr(itv2)->tt == T_NATITER))
                                    FORITER_DEOPT();
                                NatIter *ni2 = (NatIter *)v_ptr(itv2);
                                Value a;
                                int r = vm_fast_iter_next(ni_its(ni2)[0], &a);
                                if (r < 0)
                                    FORITER_DEOPT();
                                if (r == 0)
                                    FORITER_STOP_TAIL();
                                ni2->aux = idx + 1;
                                t->items[0] = v_int48(idx);
                                t->items[1] = a;
                                t->len = 2;
                                if (gc_fill_barrier_needed(vm, (GCObject *)t))
                                    gc_barrier(vm, (GCObject *)t, a);
                                nb[_b] = v_ptrv(t);
                                FORITER_YIELD_TAIL();
                            }
                        }
                    }
                    FORITER_DEOPT();
                    } else if (sub == FIS_ZIP) {
                        uint32_t _b = i_b(inst);
                        Value itv = base[i_a(inst)];
                        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_NATITER) {
                            NatIter *ni = (NatIter *)v_ptr(itv);
                            if (ni->kind == 3 && ni->strict == 0 && ni->n >= 1 && ni->n <= 8) {
                            bool ok = true;
                            for (int32_t j = 0; j < ni->n && ok; j++)
                                ok = vm_iter_fast_supported(ni_its(ni)[j], ni->n);
                            if (ok) {
                                int32_t n = ni->n;
                                if (__builtin_expect(vm.mon_active == 0 &&
                                                         (size_t)(pc + 1 - proto->code) < proto->ncode &&
                                                         i_op(pc[1]) == OP_UNPACK_SEQUENCE && i_k(pc[1]) == 0 &&
                                                         i_c(pc[1]) == (uint32_t)n && i_b(pc[1]) == _b,
                                                     1)) {
                                    Value vals[8];
                                    bool stop = false;
                                    for (int32_t j = 0; j < n; j++) {
                                        int r = vm_fast_iter_next(ni_its(ni)[j], &vals[j]);
                                        if (r <= 0) {
                                            stop = true;
                                            break;
                                        }
                                    }
                                    if (!stop) {
                                        uint32_t dst = i_a(pc[1]);
                                        for (int32_t j = 0; j < n; j++)
                                            base[dst + j] = vals[j];
                                        pc += 2;
                                        if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                            ci->saved_pc = pc - 1;
                                            gc_safepoint_blocked(vm);
                                            if (pyl_green_preempt_take(vm, pc, ci))
                                                return ExecOutcome{VAL_NONE, 1};
                                            VM_BREAK();
                                        }
                                        DISPATCH_NEXT();
                                    }
                                    FORITER_STOP_TAIL();
                                }
                                Tuple *t = pyl_new_tuple_n(vm, (uint32_t)n);
                                Value *nb = vm.co->ci->base;
                                Value itv2 = nb[i_a(inst)];
                                if (!(v_is_ptr(itv2) && v_ptr(itv2)->tt == T_NATITER))
                                    FORITER_DEOPT();
                                NatIter *ni2 = (NatIter *)v_ptr(itv2);
                                Value vals[8];
                                bool stop = false;
                                for (int32_t j = 0; j < n; j++) {
                                    int r = vm_fast_iter_next(ni_its(ni2)[j], &vals[j]);
                                    if (r <= 0) {
                                        stop = true;
                                        break;
                                    }
                                }
                                if (!stop) {
                                    for (int32_t j = 0; j < n; j++)
                                        t->items[j] = vals[j];
                                    t->len = (uint32_t)n;
                                    if (gc_fill_barrier_needed(vm, (GCObject *)t)) {
                                        for (uint32_t j = 0; j < t->len; j++)
                                            gc_barrier(vm, (GCObject *)t, t->items[j]);
                                    }
                                    nb[_b] = v_ptrv(t);
                                    FORITER_YIELD_TAIL();
                                }
                                FORITER_STOP_TAIL();
                            }
                        }
                    }
                    FORITER_DEOPT();
                    } else if (sub == FIS_REVERSED) {
                        uint32_t _b = i_b(inst);
                        Value itv = base[i_a(inst)];
                        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_NATITER) {
                            NatIter *ni = (NatIter *)v_ptr(itv);
                            if (ni->kind == 6) {
                            int64_t idx = ni->aux;
                            if (idx >= 0) {
                                Value seq = ni_its(ni)[0];
                                if (v_is_ptr(seq)) {
                                    GCObject *so = v_ptr(seq);
                                    if (so->tt == T_LIST) {
                                        List *l = (List *)so;
                                        ni->aux = idx - 1;
                                        if (idx < (int64_t)l->size) {
                                            base[_b] = l->items[idx];
                                            FORITER_YIELD_TAIL();
                                        }
                                        FORITER_STOP_TAIL();
                                    } else if (so->tt == T_TUPLE) {
                                        Tuple *tp = (Tuple *)so;
                                        ni->aux = idx - 1;
                                        if (idx < (int64_t)tp->len) {
                                            base[_b] = tp->items[idx];
                                            FORITER_YIELD_TAIL();
                                        }
                                        FORITER_STOP_TAIL();
                                    } else if (so->tt == T_BYTES) {
                                        Bytes *b = (Bytes *)so;
                                        ni->aux = idx - 1;
                                        if (idx < (int64_t)b->len) {
                                            base[_b] = v_int48((uint8_t)b->data[idx]);
                                            FORITER_YIELD_TAIL();
                                        }
                                        FORITER_STOP_TAIL();
                                    } else if (so->tt == T_BYTEARRAY) {
                                        ByteArray *ba = (ByteArray *)so;
                                        ni->aux = idx - 1;
                                        if (idx < (int64_t)ba->size && ba->data) {
                                            base[_b] = v_int48(ba->data[idx]);
                                            FORITER_YIELD_TAIL();
                                        }
                                        FORITER_STOP_TAIL();
                                    } else if (so->tt == T_RANGE) {
                                        Range *r = (Range *)so;
                                        int64_t iv = (int64_t)((__int128)r->start + (__int128)r->step * idx);
                                        if (!i_fits48(iv))
                                            FORITER_DEOPT();
                                        ni->aux = idx - 1;
                                        base[_b] = v_int48(iv);
                                        FORITER_YIELD_TAIL();
                                    }
                                }
                            }
                            FORITER_STOP_TAIL();
                        }
                    }
                    FORITER_DEOPT();
                    } else {
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: bad FORITER subtype %d", (int)sub);
                    }
                }

#ifdef PYL_COMPUTED_GOTO
            bad_opcode:
                SAVE_PC();
                pyl_error(vm, EXC_RUNTIME, "invalid opcode %d", (int)op);
#else
                default:
                    SAVE_PC();
                    pyl_error(vm, EXC_RUNTIME, "invalid opcode %d", (int)op);
                } // switch
#endif
            } // inner for (;;)
        } catch (const PylThrown &) {
            if (vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0,
                                            pause_depth0, true, ci, base, proto, pc)) {
                ext = 0; // 处理器入口：EXTEND 累积作废
                continue;
            }
            return ExecOutcome{vm.err, 0};
        } catch (...) {
            // P0：非 PylThrown（std::bad_alloc/foreign）收口全局状态，再转成 PylThrown(MemoryError) 交给外层落点。
            pyl_addr_root_land(vm, addr_root_n0);
            if (vm.mon)
                vm.mon->in_cb_mask = mon_cb0;
            if (!vm.err_pending) {
                vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE;
                vm.err_pending = 1;
            }
            while (vm.co && vm.co != entry_co && vm.co->inline_foriter) {
                Coroutine *g = vm.co;
                g->inline_foriter = 0;
                g->yield_value = vm.err;
                gc_barrier(vm, (GCObject *)g, g->yield_value);
                g->err_flag = 1;
                g->status = CO_DEAD;
                Coroutine *caller = g->prev;
                g->prev = nullptr;
                co_finalize_dead(vm, g);
                if (caller) {
                    vm.co = caller;
                    vm.last_exc = caller->saved_last_exc;
                    caller->saved_last_exc = VAL_NONE;
                } else {
                    vm.co = entry_co;
                }
                vm.co->status = CO_RUNNING;
            }
            if (vm.co == entry_co)
                entry_co->roots_n = roots_n0;
            pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
            throw PylThrown{};
        }
    } // outer for
#undef R
#undef SYNC
#undef VM_DISPATCH
#undef VM_CASE
#undef VM_BREAK
#undef DISPATCH_NEXT
}

} // namespace pyl

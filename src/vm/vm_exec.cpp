// vm_exec.cpp — 寄存器 VM 主调度循环、Quickening 与内联缓存

#include "vm_internal.h"

namespace pyl {

static inline bool gc_backedge_due(VM &vm) {
    // GreenThread 安全点抢占 tick（仅 green_mode 协程生效）：每安全点 tick 计数，
    // 到期置 green_due 并返回 true，由回边分支调用 pyl_green_preempt_take 切回调度器。
    if (__builtin_expect(vm.co && vm.co->green_mode, 0)) {
        if (vm.co->green_ticks > 1) {
            vm.co->green_ticks--;
        } else {
            vm.co->green_ticks = vm.co->green_quantum ? vm.co->green_quantum : 1000;
            vm.co->green_due = 1;
            return true;
        }
    }
    GC &g = vm.gc;
    // Ctrl+C：信号处理器只置位，回边是紧循环里唯一稳定到达的安全点（审计-16 H6）。
    if (__builtin_expect(g.heap ? g.heap->peek_interrupt() : mm::InterruptSource::peek(), 0))
        return true;
    if (__builtin_expect(g.freeze || g.user_pause || !g.heap, 0))
        return false;
    mm::Heap &h = *g.heap;
    if (__builtin_expect(h.major_active(), 0))
        return true;
    if (__builtin_expect(g.oom_pending || g.stress, 0))
        return true;
    const size_t yu = h.young_used();
    if (yu > g.minor_threshold)
        return true;
    if (g.young_trigger && yu >= g.young_trigger)
        return true;
    if (g.payload_trigger && g.payload_bytes > g.payload_trigger)
        return true;
    if (h.can_drain_finalizers() || (vm.weak_pending_n && g.weak_drain_depth < 32))
        return true;
    const size_t old_real = h.old_bytes();
    if (g.old_limit_bytes && g.old_limit_armed && old_real >= g.old_limit_bytes)
        return true;
    if (g.major_min_minors && g.minor_since_major >= g.major_min_minors && (yu + old_real) >= g.major_min_bytes)
        return true;
    if (g.major_trigger_bytes && (yu + old_real + g.payload_bytes) >= g.major_trigger_bytes)
        return true;
    return false;
}

// ---- 指令名（反汇编用） ----
static const char *opnames[OP_COUNT] = {
    "MOVE",
    "LOADK",
    "LOADI",
    "LOADNIL",
    "LOADTRUE",
    "LOADFALSE",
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
    "CLOSE",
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
    "RAISE",
    "RERAISE",
    "YIELD",
    "RESUMEVAL",
    "NEWSET",
    "SET_INSERT",
    "SETKWDEF",
    "ISNONE",
    "TRYGETFIELD",
    "TRYGETTABLE",
    "TAILCALL",
    "EXTEND",
    "TOSTR",
    "TOREPR",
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
    "ADD_II",
    "SUB_II",
    "MUL_II",
    "ADD_FF",
    "SUB_FF",
    "MUL_FF",
    "GETTABLE_LIST_I",
    "SETTABLE_LIST_I",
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
                                                     uint8_t kind) {
    if (!p || pcidx >= p->ncode)
        return;
    uint8_t *qs = p->quick_state;
    if (!qs) {
        qs = (uint8_t *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)p->ncode);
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
        p->code[pcidx] = (Instruction)((inst & ~0x7Fu) | spec_op);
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
    st = (uint8_t)((st & QS_KIND) | (de << QS_DEOPT_SHIFT));
    if (de >= QS_DEOPT_THRESHOLD)
        st |= QS_SAT;
    qs[pcidx] = st; // hit 归零
}
static inline void quicken_try(VM &vm, Proto *p, uint32_t pcidx, Instruction inst, Op spec_op, uint8_t kind) {
    if (p && p->quick_state && pcidx < p->quick_cap && (p->quick_state[pcidx] & QS_SAT))
        return;
    quicken_maybe_specialize(vm, p, pcidx, inst, spec_op, kind);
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
    case OP_GETTABLE_LIST_I:
    case OP_SETTABLE_LIST_I:
        return true;
    default:
        return false;
    }
}
// 侧表懒分配：pc→紧凑槽号映射（uint16 足够：单 Proto 的 IC 指令数远小于 65535）+ 紧凑槽数组。
static ICSlot *ics_alloc(VM &vm, Proto *p) {
    uint16_t *map = (uint16_t *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)p->ncode * sizeof(uint16_t));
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
        t = (ICSlot *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)n * sizeof(ICSlot));
        if (!t) {
            vm.alloc_fn(vm.alloc_ud, map, 0, 0);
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
static __attribute__((always_inline)) inline ICSlot *ics_at(VM &vm, Proto *p, uint32_t pcidx) {
    if (!p->ic_map && !ics_alloc(vm, p)) {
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
                ic->val = (Value)(uint32_t)sl;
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
                ic->ver2 = ((uint64_t)in->attrs_version << 32) | (uint64_t)in->attrs->gen;
                ic->val = VAL_NONE;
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
            ic->val = VAL_UNDEF;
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
    CallInfo *ci = vm.co->ci;
    Value *base = ci->base;
    Proto *proto = ci->proto;
    uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
    chk_def(vm, vm.co->stack[fi]);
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
            fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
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
        vm.co->stack[fi + 1 + i] = la->items[i];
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
vm_handle_exception_landing(VM &vm, CallInfo *entry_ci, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                            uint32_t mon_cb0, uint32_t inl_n0, InlineResume *inl_top0, ResumeFrame *resume_top0,
                            uint32_t pause_depth0, bool do_land_roots, CallInfo *&ci, Value *&base, Proto *&proto,
                            Instruction *&pc) {
    if (do_land_roots) {
        pyl_addr_root_land(vm, addr_root_n0);
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        if (vm.co == entry_co)
            vm.co->roots_n = roots_n0;
        else if (vm.inl_top && vm.inl_top->gen == vm.co)
            vm.co->roots_n = vm.inl_top->gen_roots_n0;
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
        unwind_inline_resumes_to(vm, inl_top0, inl_n0, resume_top0, entry_co, vm.err);
        if (vm.co == entry_co) {
            while (vm.co->ci != entry_ci && vm.co->ci != &vm.co->base_ci) {
                CallInfo *bad = vm.co->ci;
                if (vm.mon_frames)
                    mon_frame_pop_dead(vm, bad);
                close_upvals_from(vm, bad->base);
                vm.co->ci = bad->prev;
                if (vm.co->active_frames)
                    vm.co->active_frames--;
                vm.co->ci->next = nullptr;
                stack_shrink_top(vm.co, (uint32_t)(bad->func - vm.co->stack));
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

__attribute__((noinline)) static int vm_op_tailcall(VM &vm, Instruction inst, Instruction *pc) {
    // 畸形字节码：B=0 会让 nargs-1 无符号下溢（审计-11 L2）
    if (i_b(inst) == 0)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: TAILCALL with zero argument count");
    CallInfo *ci = vm.co->ci;
    Value *base = ci->base;
    Proto *proto = ci->proto;
    // 调试：TAILCALL 同样按 CALL 事件分发
    if (__builtin_expect(vm.mon_any != 0, 0)) {
        uint32_t fi0 = (uint32_t)(base - vm.co->stack) + i_a(inst);
        uint32_t n0 = (uint32_t)i_b(inst) - 1;
        Value arg0 = vm.mon->missing;
        uint32_t start = 1;
        if (i_k(inst) && vm.co->stack[fi0 + 1] == VAL_NOSELF)
            start = 2;
        if (n0 >= start)
            arg0 = vm.co->stack[fi0 + start];
        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
        if (mon_call_event(vm, proto, off0, vm.co->stack[fi0], arg0)) {
            ci = vm.co->ci;
            base = ci->base;
            proto = ci->proto;
        }
    }
    uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
    uint32_t nargs = (uint32_t)i_b(inst) - 1;
    if (nargs > 0 && i_k(inst) && vm.co->stack[fi + 1] == VAL_NOSELF) {
        memmove(vm.co->stack + fi + 1, vm.co->stack + fi + 2, (size_t)(nargs - 1) * sizeof(Value));
        nargs -= 1;
    }
    Value fv = vm.co->stack[fi];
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
        if (co->stack_top < fi + nargs + 3)
            stack_raise_top(co, fi + nargs + 3, fi + nargs + 2);
        memmove(co->stack + fi + 2, co->stack + fi + 1, nargs * sizeof(Value));
        co->stack[fi + 1] = b->self;
        co->stack[fi] = b->func;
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
            nr = mon_native_call(vm, ((Native *)fo)->fn, fi + 1, (int)nargs, kw, fv, proto, coff);
        } else {
            nr = ((Native *)fo)->fn(vm, fi + 1, (int)nargs, kw);
        }
        co->roots_n = roots0;
        co->stack[fi] = nr;
        if (co->stack_top > co->ci->frame_top)
            stack_shrink_top(co, co->ci->frame_top);
        gc_safepoint_blocked(vm);
        return 0;
    }
    if (fo->tt == T_FUNCTION && !((((Function *)fo)->p->flags) & PF_GENERATOR)) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
            int mrc = precall(vm, fi, nargs, kw);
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
            uint32_t base_off = (uint32_t)(base - co->stack);
            uint32_t caller_fi = base_off - 1;
            Root<Value> saved_caller_fn(vm, co->stack[caller_fi]);
            {
                uint32_t old_end = fi + 1 + nargs;
                memmove(co->stack + caller_fi, co->stack + fi, (size_t)(1 + nargs) * sizeof(Value));
                uint32_t new_end = caller_fi + 1 + nargs;
                for (uint32_t i = base_off; i < old_end; i++)
                    if (i >= new_end)
                        co->stack[i] = VAL_NONE;
                fi = caller_fi;
            }
            stack_grow(vm, co, fi + 1 + p->maxstack);
            Proto *caller_proto = ci->proto;
            Instruction *caller_saved_pc = ci->saved_pc;
            uint32_t caller_frame_top = ci->frame_top;
            ci->proto = p;
            ci->base = co->stack + fi + 1;
            ci->saved_pc = p->code;
            ci->frame_top = fi + 1 + p->maxstack;
            {
                uint32_t args_end = fi + 1 + nargs;
                uint32_t shrink_to = args_end > ci->frame_top ? args_end : ci->frame_top;
                if (shrink_to < co->stack_top)
                    stack_shrink_top(co, shrink_to);
            }
            stack_raise_top(co, ci->frame_top, fi + 1 + nargs);
            for (uint32_t i = fi + 1 + nargs; i < ci->frame_top; i++)
                co->stack[i] = VAL_UNDEF;
            try {
                bind_args(vm, fi, fn, nargs, kw);
            } catch (...) {
                co->stack[caller_fi] = saved_caller_fn.get();
                ci->proto = caller_proto;
                ci->saved_pc = caller_saved_pc;
                ci->frame_top = caller_frame_top;
                if (co->stack_top < caller_frame_top)
                    stack_raise_top(co, caller_frame_top, co->stack_top);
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
                list_push(vm, la, co->stack[fi + 1 + i]);
            Coroutine *g = pyl_new_coroutine_tmp(vm, fv, ::pyl::root_arg<List>(vm, la));
            g->asyncgen = (((Function *)fo)->p->flags & PF_ASYNCGEN) ? 1 : 0;
            if (kw) {
                stack_grow(vm, g, la->size + 3);
                for (uint32_t i = 0; i <= la->size; i++)
                    g->stack[i] = VAL_NONE;
                g->stack[1 + la->size] = kw.value();
                stack_raise_top(g, 2 + la->size, 2 + la->size);
            }
            r = v_ptrv(g);
        } else {
            r = pyl_call_kw(vm, fv, co->stack + fi + 1, nargs, kw);
        }
        co->stack[fi] = r;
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

ExecOutcome pylV_execute(VM &vm, Instruction *pc0, CallInfo *entry_ci) {
    vm.reentry_seq++;                   // 传不钉契约：自此可能跑脚本（指令尾 gc_check 可重入）
    uint32_t pause_depth0 = vm.pause_n; // 活动 GcPause 守卫本层深度：出口断言/落点恢复
    // 内联 resume 池的本层水位：异常会跳过内联切回点的 inl_n--，落点按此行恢复
    uint32_t inl_n0 = vm.inl_n;
    InlineResume *inl_top0 = vm.inl_top;
    ResumeFrame *resume_top0 = vm.resume_top;
    Coroutine *entry_co = vm.co;
    uint32_t roots_n0 = entry_co->roots_n;  // 精确根水位：异常抛弃的 RootScope 在此收口
    uint32_t addr_root_n0 = vm.addr_root_n; // Root<Value> 水位：落点摘除被抛弃帧的局部根
    CallInfo *ci = vm.co->ci;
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
#define DISPATCH_NEXT()                                                                                                \
    do {                                                                                                               \
        inst = *pc;                                                                                                    \
        ci->saved_pc = pc + 1;                                                                                         \
        op = (Op)(inst & 0x7F);                                                                                        \
        pc++;                                                                                                          \
        goto *cur_disp[op];                                                                                            \
    } while (0)
#define VM_BREAK()                                                                                                     \
    do {                                                                                                               \
        ci = vm.co->ci;                                                                                                \
        base = ci->base;                                                                                               \
        proto = ci->proto;                                                                                             \
        cur_disp = vm.mon_active ? disp_mon : disp_fast;                                                               \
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
#endif
#else
#define VM_DISPATCH(op) goto switch_dispatch
#define VM_CASE(name) case OP_##name:
#define VM_BREAK()                                                                                                     \
    {                                                                                                                  \
        ci = vm.co->ci;                                                                                                \
        base = ci->base;                                                                                               \
        proto = ci->proto;                                                                                             \
        break;                                                                                                         \
    }
#define DISPATCH_NEXT() continue
#endif

#ifdef PYL_COMPUTED_GOTO
    static_assert(OP_COUNT == 92, "sync disp[] and 128-slot padding");
#define BAD8                                                                                                           \
    &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode
    static void *disp[128] = {
        &&L_MOVE,
        &&L_LOADK,
        &&L_LOADI,
        &&L_LOADNIL,
        &&L_LOADTRUE,
        &&L_LOADFALSE,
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
        &&L_CLOSE,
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
        &&L_RAISE,
        &&L_RERAISE,
        &&L_YIELD,
        &&L_RESUMEVAL,
        &&L_NEWSET,
        &&L_SET_INSERT,
        &&L_SETKWDEF,
        &&L_ISNONE,
        &&L_TRYGETFIELD,
        &&L_TRYGETTABLE,
        &&L_TAILCALL,
        &&L_EXTEND,
        &&L_TOSTR,
        &&L_TOREPR,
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
        &&L_ADD_II,
        &&L_SUB_II,
        &&L_MUL_II,
        &&L_ADD_FF,
        &&L_SUB_FF,
        &&L_MUL_FF,
        &&L_GETTABLE_LIST_I,
        &&L_SETTABLE_LIST_I,
        BAD8,
        BAD8,
        BAD8,
        BAD8,
        &&bad_opcode,
        &&bad_opcode,
        &&bad_opcode,
        &&bad_opcode,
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

    for (;;) { // 外层重入环：异常展开后回到循环头部重新进入内层 dispatch
        try {
            if (inject_pending) {
                // 生成器 throw/close 注入：恢复点即异常点（直接回溯，不经非局部跳转）
                inject_pending = false;
                if (!vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, inl_n0,
                                                 inl_top0, resume_top0, pause_depth0, false, ci, base, proto, pc)) {
                    return ExecOutcome{vm.err, 0};
                }
            }
            ext = 0; // 重入循环（首进 / 异常展开后 unwind 回跳）复位 EXTEND 累积
            for (;;) {
#if defined(PYL_COMPUTED_GOTO) && !defined(PYL_VM_TRACE)
                Instruction inst = *pc;
                ci->saved_pc = pc + 1;
                Op op = (Op)(inst & 0x7F);
                cur_disp = vm.mon_active ? disp_mon : disp_fast;
                pc++;
                goto *cur_disp[op];
            L_mon_head:
                {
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
                        for (uint32_t si = 0; si < c0->stacksize; si++) {
                            Value sv = c0->stack[si];
                            if (!v_is_ptr(sv))
                                continue;
                            uintptr_t sp = (uintptr_t)v_ptr(sv);
                            for (unsigned di = 0; di < cnt; di++)
                                if (pyl_dbg_dead_ptrs[di] == sp) {
                                    int tn2 = snprintf(tb2, sizeof(tb2),
                                                       "[vm] SENTINEL-HIT: dead-dict %p referenced by stack[%u]%s "
                                                       "top=%u (before op above)\n",
                                                       (void *)sp, si, (si >= c0->stack_top) ? " (ABOVE TOP)" : "",
                                                       c0->stack_top);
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
                    if (v == VAL_UNDEF && !i_k(inst))
                        chk_def(vm, v);
                    R(i_a(inst)) = v;
                    DISPATCH_NEXT(); // 纯寄存器操作：无分配/无重入，ci/base/proto 不可能变
                }
                VM_CASE(LOADK) {
                    uint32_t bx = i_bx(inst);
                    if (bx >= proto->nk)
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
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
                VM_CASE(LOADTRUE) R(i_a(inst)) = VAL_TRUE;
                DISPATCH_NEXT();
                VM_CASE(LOADFALSE) R(i_a(inst)) = VAL_FALSE;
                DISPATCH_NEXT();

                VM_CASE(GETGLOBAL) {
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Dict *env = (Dict *)v_ptr(*fn->upvals[0]->slot);
                    Str *name = kname(vm, proto, i_bx(inst));
                    ICSlot *ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
                    if (env && ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 5 &&
                        ic->ver1 == env->gen && ic->key1 == ic_ptr_key((GCObject *)env) &&
                        ic->key2 == (uintptr_t)name) {
                        uint32_t ei = ic->aux;
                        if (env->entries && ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
                            R(i_a(inst)) = env->entries[ei].v;
                            DISPATCH_NEXT(); // IC 命中：纯寄存器读，无重入
                        }
                    }
                    // IC：env+name+双版本 命中直取（kind3 值缓存——builtins 回退 aux=0 用 env->gen，大 env 溢出 aux=1 用
                    // env->version）
                    if (env && ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 3 &&
                        ic->key1 == ic_ptr_key((GCObject *)env) && ic->key2 == (uintptr_t)name &&
                        ic->ver1 == (ic->aux ? env->version : env->gen) && ic->ver2 == vm.builtins->version) {
                        R(i_a(inst)) = ic->val;
                        DISPATCH_NEXT(); // 同上
                    }
                    Value out;
                    // globals 为 generic 时 dict_find_index_str 会重入键 __eq__（可清空/缩容/rehash env），
                    // 返回的裸下标 ei 在重入后不再可信 → 改用按内容查找并跳过基于下标的 IC 回填
                    // （审计-11 H8；builtins 回退路径不变）。
                    bool env_generic = env && env->generic;
                    int32_t ei = -1;
                    if (env_generic) {
                        bool got = dict_get_str(vm, ::pyl::root_arg(vm, env), name, &out);
                        base = ci->base;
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
                            ic->val = VAL_NONE; // 从 kind=3 切换时不滞留旧 GC 引用
                            ic->kind = 5;
                            ic_fill(vm, ic);
                        } else {
                            ic->key1 = ic_ptr_key((GCObject *)env);
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = env->version;
                            ic->ver2 = vm.builtins->version;
                            ic->aux = 1;
                            ic->val = out;
                            ic->kind = 3;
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
                        env = (Dict *)v_ptr(*((Function *)v_ptr(*ci->func))->upvals[0]->slot);
                        if (env) {
                            ic->key1 = ic_ptr_key((GCObject *)env);
                            ic->key2 = (uintptr_t)name;
                            ic->ver1 = env->gen;
                            ic->ver2 = vm.builtins->version;
                            ic->aux = 0;
                            ic->val = out;
                            ic->kind = 3;
                            ic_fill(vm, ic);
                            gc_barrier(vm, (GCObject *)proto, out);
                        }
                        R(i_a(inst)) = out;
                    } else {
                        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data);
                    }
                    continue;
                }
                VM_CASE(SETGLOBAL) {
                    Value val = R(i_a(inst));
                    chk_def(vm, val);
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Dict *env = (Dict *)v_ptr(*fn->upvals[0]->slot);
                    Str *name = kname(vm, proto, i_bx(inst));
                    ICSlot *ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
                    // kind9：全局写槽缓存（key1=env 地址，key2=name*，ver1=env->gen，aux=entry 下标）。
                    // 同键更新不改 gen（仅新键/清墓碑触发 rehash 才 ++）：命中直写 entries[ei].v，
                    // version++ 维持 GETGLOBAL kind3（builtins 值缓存）的失效依据。
                    if (env && ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 9 &&
                        ic->key1 == ic_ptr_key((GCObject *)env) && ic->key2 == (uintptr_t)name &&
                        ic->ver1 == env->gen) {
                        uint32_t ei = ic->aux;
                        if (ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
                            env->entries[ei].v = val;
                            env->version++;
                            gc_barrier_chunk(vm, (GCObject *)env, ei >> 6, val); // 仅标该条目所在脏块
                            DISPATCH_NEXT();                                     // 纯载荷写 + 屏障：无分配/无重入
                        }
                    }
                    if (!env)
                        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data); // upvals[0] 未绑定字典
                    dict_set_str(vm, ::pyl::root_arg(vm, env), name, val);
                    base = vm.co->ci->base; // dict_set_str 走既有键时常规路径不重入；泛型键 __eq__ 可重入，恒稳重取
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
                            ic->val = VAL_NONE; // 不持 GC 引用
                            ic->kind = 9;
                            ic_fill(vm, ic);
                        }
                    }
                    VM_BREAK();
                }
                VM_CASE(GETUPVAL) {
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Value v = *fn->upvals[i_b(inst)]->slot;
                    chk_def(vm, v);
                    R(i_a(inst)) = v;
                    DISPATCH_NEXT();
                }
                VM_CASE(SETUPVAL) {
                    Value val = R(i_a(inst));
                    chk_def(vm, val);
                    Function *fn = (Function *)v_ptr(*ci->func);
                    Upvalue *u = fn->upvals[i_b(inst)];
                    *u->slot = val;
                    gc_barrier(vm, (GCObject *)u, val);
                    DISPATCH_NEXT();
                }

                VM_CASE(GETFIELD) {
                    Value obj = R(i_b(inst));
                    chk_def(vm, obj);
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
                    uint64_t ver_type = 0, ver_attrs = 0;
                    Str *name = kname(vm, proto, kx);
                    ICSlot *ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
                    if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic)) {
                        switch (ic->kind) {
                        case 6:
                        case 7: {
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                                Instance *in0 = (Instance *)v_ptr(obj);
                                if (!in0->attrs && ic->key2 == (uintptr_t)name && ic->key1 == ic_shape_key(in0) &&
                                    ic->ver1 == type_mro_stamp(vm, in0->type)) {
                                    if (ic->kind == 6) {
                                        uint32_t sl = (uint32_t)ic->val;
                                        Value sv = (in0->slots && sl < inst_cap(in0)) ? in0->slots[sl] : VAL_UNDEF;
                                        if (sv != VAL_UNDEF) {
                                            R(i_a(inst)) = sv;
                                            DISPATCH_NEXT();
                                        }
                                    } else if (ic->ver2 & 1) {
                                        Bound *b = (Bound *)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));
                                        b->self = obj;
                                        b->func = ic->val;
                                        gc_barrier(vm, (GCObject *)b, b->self);
                                        gc_barrier(vm, (GCObject *)b, b->func);
                                        vm.co->ci->base[i_a(inst)] = v_ptrv(b);
                                        DISPATCH_NEXT();
                                    } else {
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
                                        bool data12 = (ce->kind & (TF_HAS_SET | TF_HAS_DELETE)) != 0;
                                        if (data12 || inst_attrs_miss_str(vm, obj, name)) {
                                            Value args[3] = {ce->descr, obj, v_ptrv(t12)};
                                            Value r = pyl_call(vm, ce->get_fn, args, 3);
                                            base = vm.co->ci->base;
                                            vm.co->ci->base[i_a(inst)] = r;
                                            continue;
                                        }
                                    }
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
                                    ver_attrs = ((uint64_t)in->attrs_version << 32) |
                                                (uint64_t)(in->attrs ? in->attrs->gen : 0);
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
                                bool miss = inst_attrs_miss_str(vm, obj, name);
                                base = vm.co->ci->base;
                                obj = R(i_b(inst));
                                if (miss) {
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
                                        R(i_a(inst)) = e.v;
                                        DISPATCH_NEXT();
                                    }
                                }
                            } else if (ic->kind == 2 && !gen_attrs && ic->key1 == fp_v && ic->key2 == (uintptr_t)name &&
                                       ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
                                if (inst_attrs_miss_str(vm, obj, name)) {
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
                    Value raw;
                    int kind = pyl_lookup_attr(vm, obj, name, &raw);
                    // pyl_lookup_attr 可重入（attrs generic 的键 __eq__）：base/obj 须重取后再写回
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    // 指纹/版本必须以重入后的现地址重算：fp_v/ver_attrs 是裸地址/代内版本，旧值配上
                    // 新 ic_addr_epoch 回填会让下一次同址新对象假命中（错值/错方法/写错槽）。
                    if (v_is_ptr(obj)) {
                        GCObject *o2 = v_ptr(obj);
                        if (o2->tt == T_INSTANCE) {
                            Instance *in2 = (Instance *)o2;
                            fp_m = ic_ptr_key((const GCObject *)in2->type);
                            fp_v = ic_ptr_key((GCObject *)in2);
                            ver_type = type_mro_stamp(vm, in2->type);
                            ver_attrs =
                                ((uint64_t)in2->attrs_version << 32) | (uint64_t)(in2->attrs ? in2->attrs->gen : 0);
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
                                    ic->val = (Value)(uint32_t)sl;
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
                            raw = vm.co->ci->base[i_a(inst)];
                            if (ei >= 0) {
                                ic->key1 = fp_v;
                                ic->aux = (uint32_t)ei;
                                ic->key2 = (uintptr_t)name;
                                ic->ver1 = ver_type;
                                ic->ver2 = ver_attrs;
                                ic->val = VAL_NONE; // kind4 不持 GC 引用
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
                                    bool data = (dk & (TF_HAS_SET | TF_HAS_DELETE)) != 0;
                                    if (data || inst_attrs_miss_str(vm, obj, name)) {
                                        uint32_t ep0 = vm.type_dict_epoch;
                                        Value args[3] = {descr, obj, v_ptrv(td)};
                                        Value r = pyl_call(vm, getf, args, 3);
                                        base = vm.co->ci->base; // 描述符可搬栈
                                        obj = base[i_b(inst)];
                                        vm.co->ci->base[i_a(inst)] = r;
                                        if (vm.type_dict_epoch == ep0 && v_is_ptr(obj) &&
                                            v_ptr(obj)->tt == T_INSTANCE && ((Instance *)v_ptr(obj))->type == td) {
                                            ic->key1 = fp_m;
                                            ic->key2 = (uintptr_t)name;
                                            ic->ver1 = ((uint64_t)ep0 << 32) | (uint64_t)(ver_type & 0xFFFFFFFFu);
                                            ic->ver2 = 0;
                                            ic->val = VAL_UNDEF;
                                            ic->aux = 0;
                                            ic->kind = 12;
                                            ic_fill(vm, ic);
                                        }
                                        filled = true;
                                    }
                                }
                            }
                        }
                        if (!filled)
                            pyl_getattr(vm, obj, name, i_a(inst)); // 慢路径（含异常），不缓存——B 轨 dst 写回
                    }

                    base = vm.co->ci->base; // pyl_lookup_attr/pyl_getattr 可能搬栈
                    continue;
                }
                VM_CASE(EXTEND) {
                    // 属性指令名字常量下标的高位字节（EXTENDED_ARG 同型）。
                    if (ext > 0xFFFFu)
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: extended operand overflow");
                    ext = (ext << 8) | i_c(inst);
                    DISPATCH_NEXT();
                }
                VM_CASE(FCMPLT) {
                    Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
                    bool t, reentered = false;
                    if (v_is_int(av) && v_is_int(bv2))
                        t = v_int(av) < v_int(bv2);
                    else if (v_is_double(av) && v_is_double(bv2))
                        t = v_dbl(av) < v_dbl(bv2);
                    else {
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
                    if (v_is_int(av) && v_is_int(bv2))
                        t = v_int(av) <= v_int(bv2);
                    else if (v_is_double(av) && v_is_double(bv2))
                        t = v_dbl(av) <= v_dbl(bv2);
                    else {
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
                    if (v_is_int(av) && v_is_int(bv2))
                        t = v_int(av) > v_int(bv2);
                    else if (v_is_double(av) && v_is_double(bv2))
                        t = v_dbl(av) > v_dbl(bv2);
                    else {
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
                    if (v_is_int(av) && v_is_int(bv2))
                        t = v_int(av) >= v_int(bv2);
                    else if (v_is_double(av) && v_is_double(bv2))
                        t = v_dbl(av) >= v_dbl(bv2);
                    else {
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
                    if (v_is_int(av) && v_is_int(bv2))
                        t = v_int(av) == v_int(bv2);
                    else if (v_is_double(av) && v_is_double(bv2))
                        t = v_dbl(av) == v_dbl(bv2);
                    else {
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
                    if (v_is_int(av) && v_is_int(bv2))
                        t = v_int(av) != v_int(bv2);
                    else if (v_is_double(av) && v_is_double(bv2))
                        t = v_dbl(av) != v_dbl(bv2);
                    else {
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
                VM_CASE(TOSTR) {
                    Value v = R(i_b(inst));
                    chk_def(vm, v);
                    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
                        R(i_a(inst)) = v; // str 直通（无 GC 点）
                        VM_BREAK();
                    }
                    Str *s = nullptr; // R12：创建即 nullptr
                    if (v_is_int(v))
                        s = int_to_str(vm, v_int(v));
                    else if (v_is_double(v))
                        s = dbl_repr(vm, v_dbl(v));
                    else
                        s = pyl_strvalue(vm, v); // 可重入（实例 __str__）——B 轨 dst
                    // pyl_strvalue 后 base 可能陈旧：恒稳写（与 GETFIELD kind3 同型）
                    vm.co->ci->base[i_a(inst)] = v_ptrv(s);
                    VM_BREAK();
                }
                VM_CASE(TOREPR) {
                    Value v = R(i_b(inst));
                    chk_def(vm, v);
                    Str *s = nullptr; // R12：创建即 nullptr
                    if (v_is_int(v))
                        s = int_to_str(vm, v_int(v));
                    else if (v_is_double(v))
                        s = dbl_repr(vm, v_dbl(v));
                    else
                        s = pyl_repr(vm, v); // 可重入——B 轨 dst
                    vm.co->ci->base[i_a(inst)] = v_ptrv(s);

                    VM_BREAK();
                }
                VM_CASE(SETFIELD) {
                    Value obj = R(i_b(inst));
                    chk_def(vm, obj);
                    uint32_t kx = (ext << 8) | i_c(inst);
                    ext = 0; // EXTEND 高位拼低 8 位；随即清零
                    Str *name = kname(vm, proto, kx);
                    Value val = R(i_a(inst));
                    chk_def(vm, val);
                    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                        Instance *in = (Instance *)v_ptr(obj);
                        Type *t = in->type;
                        ICSlot *ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
                        if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic)) {
                            uint64_t ver_type = type_mro_stamp(vm, t);
                            switch (ic->kind) {
                            case 6: {
                                if (ic->key1 == ic_shape_key(in) && ic->key2 == (uintptr_t)name &&
                                    ic->ver1 == ver_type) {
                                    uint32_t sl = (uint32_t)ic->val;
                                    if (!in->attrs && in->slots && sl < inst_cap(in)) {
                                        in->slots[sl] = val;
                                        in->attrs_version++;
                                        gc_barrier_chunk(vm, (GCObject *)in, sl >> 6, val); // 仅标该槽所在脏块
                                        DISPATCH_NEXT();
                                    }
                                }
                                break;
                            }
                            case 4: {
                                uint64_t ver_gen =
                                    ((uint64_t)in->attrs_version << 32) | (uint64_t)(in->attrs ? in->attrs->gen : 0);
                                if (ic->key1 == ic_ptr_key((GCObject *)in) && ic->key2 == (uintptr_t)name &&
                                    ic->ver1 == ver_type && ic->ver2 == ver_gen && !(in->attrs && in->attrs->generic)) {
                                    uint32_t ei = ic->aux;
                                    if (in->attrs && ei < in->attrs->esize) {
                                        Entry &e = in->attrs->entries[ei];
                                        if (e.k == v_ptrv(name)) {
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
                        vm_op_setfield_inst_slow(vm, obj, name, val, ic);
                        VM_BREAK();
                    }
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
                        if (idx < 0 || idx >= (int64_t)l->size)
                            pyl_error(vm, EXC_INDEX, "list index out of range");
                        R(i_a(inst)) = l->items[idx];
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_GETTABLE_LIST_I, 0);
                        DISPATCH_NEXT(); // list+int 快路径：纯寄存器/载荷读
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
                        Dict *d = (Dict *)v_ptr(ov);
                        Str *key = (Str *)v_ptr(kv);
                        ICSlot *ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
                        // kind10：dict[str] 读槽缓存（key1=dict 地址，key2=key*，ver1=dict->gen，aux=entry）。
                        // 值变更不 bump gen → 命中直读 entries[ei].v 恒为最新；新键/删除/rehash bump gen，
                        // 且命中还要求 entries[ei].k 与当前 key 同一对象——结构变动至多退化为未命中。
                        if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 10 &&
                            ic->key1 == ic_ptr_key((GCObject *)d) && ic->key2 == (uintptr_t)key && ic->ver1 == d->gen) {
                            uint32_t ei = ic->aux;
                            if (ei < d->esize && d->entries[ei].k == v_ptrv(key)) {
                                R(i_a(inst)) = d->entries[ei].v;
                                DISPATCH_NEXT(); // 纯寄存器读：无分配/无重入
                            }
                        }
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
                                ic->val = VAL_NONE; // 值随 entries 变化，槽不持 GC 引用
                                ic->kind = 10;
                                ic_fill(vm, ic);
                            }
                        }
                        continue;
                    }
                    chk_def(vm, R(i_b(inst)));
                    chk_def(vm, R(i_c(inst)));
                    pyl_getitem(vm, ov, kv, i_a(inst)); // B 轨 dst
                    base = vm.co->ci->base;             // 用户 __getitem__ 可搬栈
                    continue;
                }
                VM_CASE(GETTABLE_LIST_I) {
                    uint32_t _a = i_a(inst);
                    Value ov = base[i_b(inst)], kv = base[i_c(inst)];
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
                        List *l = (List *)v_ptr(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += l->size;
                        if (idx < 0 || idx >= (int64_t)l->size)
                            pyl_error(vm, EXC_INDEX, "list index out of range");
                        R(_a) = l->items[idx];
                        DISPATCH_NEXT();
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_GETTABLE);
                    chk_def(vm, R(i_b(inst)));
                    chk_def(vm, R(i_c(inst)));
                    pyl_getitem(vm, ov, kv, _a);
                    base = vm.co->ci->base;
                    continue;
                }
                VM_CASE(SETTABLE) {
                    Value ov = R(i_a(inst)), kv = R(i_b(inst)), vv = R(i_c(inst));
                    chk_def(vm, vv);
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
                        List *l = (List *)v_ptr(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += l->size;
                        if (idx < 0 || idx >= (int64_t)l->size)
                            pyl_error(vm, EXC_INDEX, "list assignment index out of range");
                        l->items[idx] = vv;
                        gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)(idx >> 6), vv);
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SETTABLE_LIST_I, 0);
                        DISPATCH_NEXT(); // list+int 快路径：纯寄存器/载荷写
                    }
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
                        Dict *d = (Dict *)v_ptr(ov);
                        Str *key = (Str *)v_ptr(kv);
                        ICSlot *ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
                        // kind11：dict[str] 写槽缓存（字段同 kind10）。命中直写 + version++（保持 dict
                        // 内容版本语义）+ 写屏障；结构变动（gen 变/条目身份不符）走 dict_set 慢路径。
                        if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 11 &&
                            ic->key1 == ic_ptr_key((GCObject *)d) && ic->key2 == (uintptr_t)key && ic->ver1 == d->gen) {
                            uint32_t ei = ic->aux;
                            if (ei < d->esize && d->entries[ei].k == v_ptrv(key)) {
                                d->entries[ei].v = vv;
                                d->version++;
                                gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, vv);
                                DISPATCH_NEXT();
                            }
                        }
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
                                ic->val = VAL_NONE;
                                ic->kind = 11;
                                ic_fill(vm, ic);
                            }
                        }
                        continue;
                    }
                    chk_def(vm, R(i_a(inst)));
                    chk_def(vm, R(i_b(inst)));
                    pyl_setitem(vm, ov, kv, vv);
                    base = vm.co->ci->base; // 用户 __setitem__ 可搬栈
                    continue;
                }
                VM_CASE(SETTABLE_LIST_I) {
                    Value ov = R(i_a(inst)), kv = R(i_b(inst)), vv = R(i_c(inst));
                    chk_def(vm, vv);
                    if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
                        List *l = (List *)v_ptr(ov);
                        int64_t idx = v_int(kv);
                        if (idx < 0)
                            idx += l->size;
                        if (idx < 0 || idx >= (int64_t)l->size)
                            pyl_error(vm, EXC_INDEX, "list assignment index out of range");
                        l->items[idx] = vv;
                        gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)(idx >> 6), vv);
                        DISPATCH_NEXT();
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SETTABLE);
                    chk_def(vm, ov);
                    chk_def(vm, kv);
                    pyl_setitem(vm, ov, kv, vv);
                    base = vm.co->ci->base;
                    continue;
                }
                VM_CASE(SELF) {
                    Value obj = R(i_b(inst));
                    chk_def(vm, obj);
                    uint32_t kx = (ext << 8) | i_c(inst);
                    ext = 0;
                    Str *name = kname(vm, proto, kx);
                    uintptr_t fp_m = 0;
                    uint64_t ver_type = 0, ver_attrs = 0;
                    ICSlot *ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
                    if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic)) {
                        switch (ic->kind) {
                        case 6:
                        case 7: {
                            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                                Instance *in0 = (Instance *)v_ptr(obj);
                                if (!in0->attrs && ic->key2 == (uintptr_t)name && ic->key1 == ic_shape_key(in0) &&
                                    ic->ver1 == type_mro_stamp(vm, in0->type)) {
                                    if (ic->kind == 6) {
                                        uint32_t sl = (uint32_t)ic->val;
                                        Value sv = (in0->slots && sl < inst_cap(in0)) ? in0->slots[sl] : VAL_UNDEF;
                                        if (sv != VAL_UNDEF) {
                                            R(i_a(inst)) = sv;
                                            R(i_a(inst) + 1) = VAL_NOSELF;
                                            DISPATCH_NEXT();
                                        }
                                    } else {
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
                                bool miss = inst_attrs_miss_str(vm, obj, name);
                                base = vm.co->ci->base;
                                obj = R(i_b(inst));
                                if (miss) {
                                    R(i_a(inst)) = ic->val;
                                    R(i_a(inst) + 1) = obj;
                                    DISPATCH_NEXT();
                                }
                            }
                            break;
                        }
                        default:
                            break;
                        }
                    }
                    // 上方判断链可能已重入搬迁；进入慢路径前把 base/obj 重取到现态
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    Value raw;
                    int kind = pyl_lookup_attr(vm, obj, name, &raw);
                    // pyl_lookup_attr 可重入（attrs generic 的键 __eq__）：写回/绑定前重取 base 与 obj
                    base = vm.co->ci->base;
                    obj = base[i_b(inst)];
                    // 指纹/版本按重入后的现地址重算（同 GETFIELD：旧键 + 新地址代际 = 假命中）
                    if (v_is_ptr(obj)) {
                        GCObject *o2 = v_ptr(obj);
                        if (o2->tt == T_INSTANCE) {
                            Instance *in2 = (Instance *)o2;
                            fp_m = ic_ptr_key((const GCObject *)in2->type);
                            ver_type = type_mro_stamp(vm, in2->type);
                            ver_attrs =
                                ((uint64_t)in2->attrs_version << 32) | (uint64_t)(in2->attrs ? in2->attrs->gen : 0);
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
                                        ic->val = (Value)(uint32_t)sl;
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
                    List *l = pyl_new_list_tmp(vm);
                    uint32_t n = i_b(inst);
                    if (n) {
                        // 源寄存器可能在构造期未赋值（crafted .plc / 半压帧残留）：不得把 VAL_UNDEF 收进容器
                        for (uint32_t i = 0; i < n; i++)
                            chk_def(vm, vm.co->ci->base[i_a(inst) + 1 + i]);
                        list_reserve(vm, l, n);
                        memcpy(l->items, vm.co->ci->base + i_a(inst) + 1, n * sizeof(Value));
                        l->size = n;
                        // 列表可能以 OLD 出生（GCS_SWEEP/禁搬窗）：批量拷贝后补 OLD→幼年屏障
                        if (!gc_is_young_object(vm, (GCObject *)l))
                            for (uint32_t i = 0; i < n; i++)
                                gc_barrier(vm, (GCObject *)l, l->items[i]);
                    }
                    vm.co->ci->base[i_a(inst)] = v_ptrv(l);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(LIST_APPEND) {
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
                        if (!gc_is_young_object(vm, (GCObject *)t))
                            for (uint32_t i = 0; i < n; i++)
                                gc_barrier(vm, (GCObject *)t, t->items[i]);
                    }
                    vm.co->ci->base[i_a(inst)] = v_ptrv(t);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(NEWDICT) {
                    Dict *d = pyl_new_dict_tmp(vm);
                    uint32_t n = i_b(inst);
                    uint32_t cap = i_c(inst); // C=预留条目数（codegen 字面量；crafted .plc 恒 0）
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
                VM_CASE(NEWSET) {
                    Set *s = pyl_new_set_tmp(vm, false);
                    if (i_c(inst))
                        dict_reserve(vm, ::pyl::root_arg(vm, s->items), i_c(inst)); // 字面量已知元素数
                    R(i_a(inst)) = v_ptrv(s); // pyl_new_set 内只有分配——不搬栈，缓存 base 有效
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(DICT_INSERT) {
                    Value kv = R(i_b(inst)), vv = R(i_c(inst));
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
                VM_CASE(SET_INSERT) {
                    Value ev = R(i_b(inst));
                    chk_def(vm, ev);
                    Value sv = R(i_a(inst));
                    if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_SET))
                        pyl_error(vm, EXC_RUNTIME, "SET_INSERT expects set");
                    set_add(vm, ::pyl::root_arg(vm, (Set *)v_ptr(sv)), ev);
                    gc_safepoint_blocked(vm); // 分配 handler 尾随 safepoint（set_add 可 rehash 分配）
                    VM_BREAK();
                }
                VM_CASE(SETDEF) {
                    Value fnv = R(i_a(inst)), defv = R(i_b(inst));
                    if (!(v_is_ptr(fnv) && v_ptr(fnv)->tt == T_FUNCTION && v_is_ptr(defv) && v_ptr(defv)->tt == T_LIST))
                        pyl_error(vm, EXC_RUNTIME, "SETDEF expects function and list");
                    Function *fn = (Function *)v_ptr(fnv);
                    fn->defaults = (List *)v_ptr(defv);
                    gc_barrier(vm, (GCObject *)fn, defv);
                    VM_BREAK();
                }
                VM_CASE(SETKWDEF) {
                    Value fnv = R(i_a(inst)), defv = R(i_b(inst));
                    if (!(v_is_ptr(fnv) && v_ptr(fnv)->tt == T_FUNCTION && v_is_ptr(defv) && v_ptr(defv)->tt == T_LIST))
                        pyl_error(vm, EXC_RUNTIME, "SETKWDEF expects function and list");
                    Function *fn = (Function *)v_ptr(fnv);
                    fn->kw_defaults = (List *)v_ptr(defv);
                    gc_barrier(vm, (GCObject *)fn, defv);
                    VM_BREAK();
                }

                VM_CASE(CLOSURE) {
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
                            fn->upvals[i] = find_open_upval(vm, (uint32_t)(ci->base - vm.co->stack) + d->idx);
                        else
                            fn->upvals[i] = parent->upvals[d->idx];
                    }
                    // fn 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：UPVAL 不可搬但可为幼年非 young 对象，
                    // 老函数持幼年 Upvalue 必须入记忆集（审计-11 C2）
                    if (!gc_is_young_object(vm, (GCObject *)fn))
                        for (uint32_t i = 0; i < child->nupvals; i++)
                            gc_barrier(vm, (GCObject *)fn, v_ptrv(fn->upvals[i]));
                    ci->base[i_a(inst)] = v_ptrv(fn);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(CALL) {
                    // 畸形字节码：B=0 会让 nargs-1 无符号下溢（审计-11 L2）
                    if (i_b(inst) == 0)
                        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: CALL with zero argument count");
                    // 调试：CALL 事件（在 IC/参数整理之前；回调可能搬栈，随后重算 fi）
                    if (__builtin_expect(vm.mon_any != 0, 0)) {
                        uint32_t fi0 = (uint32_t)(base - vm.co->stack) + i_a(inst);
                        uint32_t n0 = (uint32_t)i_b(inst) - 1;
                        Value arg0 = vm.mon->missing;
                        uint32_t start = 1;
                        if (i_k(inst) && vm.co->stack[fi0 + 1] == VAL_NOSELF)
                            start = 2;
                        if (n0 >= start)
                            arg0 = vm.co->stack[fi0 + start];
                        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
                        if (mon_call_event(vm, proto, off0, vm.co->stack[fi0], arg0)) {
                            ci = vm.co->ci;
                            base = ci->base;
                            proto = ci->proto;
                        }
                    }
                    uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst); // 相对→绝对
                    uint32_t nargs = (uint32_t)i_b(inst) - 1;
                    if (nargs > 0 && i_k(inst) && vm.co->stack[fi + 1] == VAL_NOSELF) {
                        memmove(vm.co->stack + fi + 1, vm.co->stack + fi + 2, (size_t)(nargs - 1) * sizeof(Value));
                        nargs -= 1;
                    }
                    Value callee = vm.co->stack[fi];
                    chk_def(vm, callee);
                    if (v_is_ptr(callee) && !mon_c_events_active(vm)) {
                        GCObject *co_ = v_ptr(callee);
                        if (co_->tt == T_FUNCTION) {
                            Function *fn = (Function *)co_;
                            if (!(fn->p->flags & PF_GENERATOR)) {
                                Proto *p = fn->p;
                                Coroutine *co = vm.co;
                                if (!vm.mon_any && nargs == p->numparams && !p->is_vararg && !p->has_kwargs &&
                                    p->nkwonly == 0 && co->active_frames < PYL_MAX_FRAME_DEPTH &&
                                    fi + 1 + p->maxstack <= co->stacksize && vm.free_cis != nullptr) {
                                    CallInfo *nci = vm.free_cis;
                                    vm.free_cis = nci->next;
                                    nci->func = co->stack + fi;
                                    nci->base = co->stack + fi + 1;
                                    nci->proto = p;
                                    nci->saved_pc = p->code;
                                    nci->next = nullptr;
                                    nci->prev = co->ci;
                                    co->ci->next = nci;
                                    co->ci = nci;
                                    co->active_frames++;
                                    nci->frame_top = fi + 1 + p->maxstack;
                                    nci->entry_top = co->stack_top;
                                    {
                                        uint64_t dbg0 = 0;
                                        memcpy(&nci->last_line, &dbg0, sizeof dbg0);
                                    }
                                    nci->init_self = VAL_NONE;
                                    for (uint32_t i = fi + 1 + nargs; i < nci->frame_top; i++)
                                        co->stack[i] = VAL_UNDEF;
                                    if (nci->frame_top > co->stack_top) {
                                        co->stack_top = nci->frame_top;
                                        if (nci->frame_top > co->dead_wm)
                                            co->dead_wm = nci->frame_top;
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
                            // 内联 resume：next(gen) / 未绑定 send/throw（OP_SELF 形态）在 CALL
                            // 边界直接切进生成器循环。
                            PyResumeKind rk = pyl_resume_native_kind(((Native *)co_)->fn);
                            if (vm.mon_any == 0 && (rk == PY_RESUME_NEXT || rk == PY_RESUME_SEND ||
                                                    rk == PY_RESUME_THROW || rk == PY_RESUME_CLOSE)) {
                                if (rk == PY_RESUME_CLOSE) {
                                    if (nargs == 1 && v_is_ptr(vm.co->stack[fi + 1]) &&
                                        v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE &&
                                        inl_try_close_generator(vm, vm.co->stack[fi + 1], pc, (uint8_t)i_a(inst))) {
                                        pc = vm.co->pc;
                                        VM_BREAK();
                                    }
                                    // GeneratorExit 构造可重入：回落前刷新栈/帧与 callee 并复核类型
                                    ci = vm.co->ci;
                                    base = ci->base;
                                    proto = ci->proto;
                                    fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
                                    Value cv = vm.co->stack[fi];
                                    if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE)
                                        goto call_generic_precall;
                                    co_ = v_ptr(cv);
                                } else {
                                    Coroutine *rg = nullptr;
                                    Value rarg = VAL_NONE;
                                    if (rk == PY_RESUME_NEXT) {
                                        if (nargs == 1 && v_is_ptr(vm.co->stack[fi + 1]) &&
                                            v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE)
                                            rg = (Coroutine *)v_ptr(vm.co->stack[fi + 1]);
                                    } else if (rk == PY_RESUME_SEND) {
                                        if ((nargs == 1 || nargs == 2) && v_is_ptr(vm.co->stack[fi + 1]) &&
                                            v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE) {
                                            rg = (Coroutine *)v_ptr(vm.co->stack[fi + 1]);
                                            if (nargs == 2)
                                                rarg = vm.co->stack[fi + 2];
                                        }
                                    } else { // OP_SELF 未绑定 throw：ARG(0)=gen, ARG(1)=异常实例
                                        if (nargs == 2 && v_is_ptr(vm.co->stack[fi + 1]) &&
                                            v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE &&
                                            v_is_ptr(vm.co->stack[fi + 2]) &&
                                            v_ptr(vm.co->stack[fi + 2])->tt == T_INSTANCE) {
                                            rg = (Coroutine *)v_ptr(vm.co->stack[fi + 1]);
                                            rarg = vm.co->stack[fi + 2];
                                        }
                                    }
                                    if (rg && rk == PY_RESUME_THROW) {
                                        if (rg->status == CO_SUSPENDED && rg->gen_func == VAL_NONE) {
                                            rg->pending_exc = rarg;
                                            gc_barrier(vm, (GCObject *)rg, rarg);
                                        } else {
                                            rg = nullptr; // 未启动/已死/异常参数形式留给 native 完整语义
                                        }
                                    }
                                    if (rg) {
                                        InlineResume *ir = nullptr;
                                        const Value begin_arg = rk == PY_RESUME_SEND ? rarg : VAL_NONE;
                                        if (inl_resume_begin(vm, rg, pc, (uint8_t)i_a(inst), 1, (uint8_t)rk, begin_arg,
                                                             &ir)) {
                                            pc = rg->pc;
                                            VM_BREAK();
                                        }
                                        if (rk == PY_RESUME_THROW)
                                            rg->pending_exc = VAL_NONE;
                                    }
                                }
                            }
                            stack_grow(vm, vm.co, fi + nargs + 2 + 64);
                            if (vm.co->stack_top < fi + nargs + 2)
                                stack_raise_top(vm.co, fi + nargs + 2, fi + 1 + nargs);
                            uint32_t roots0 = vm.co->roots_n;
                            Value r = ((Native *)co_)->fn(vm, fi + 1, (int)nargs, Handle<Dict>());
                            vm.co->roots_n = roots0;
                            vm.co->stack[fi] = r;
                            if (vm.co->stack_top > vm.co->ci->frame_top)
                                stack_shrink_top(vm.co, vm.co->ci->frame_top);
                            gc_safepoint_blocked(vm);
                            VM_BREAK();
                        } else if (co_->tt == T_BOUND) {
                            Bound *b = (Bound *)co_;
                            if (v_is_ptr(b->func)) {
                                GCObject *f2 = v_ptr(b->func);
                                if (f2->tt == T_FUNCTION && !(((Function *)f2)->p->flags & PF_GENERATOR)) {
                                    stack_grow(vm, vm.co, fi + nargs + 3 + 64);
                                    if (vm.co->stack_top < fi + nargs + 3)
                                        stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);
                                    memmove(vm.co->stack + fi + 2, vm.co->stack + fi + 1, nargs * sizeof(Value));
                                    vm.co->stack[fi + 1] = b->self;
                                    vm.co->stack[fi] = b->func;
                                    if (push_pyframe(vm, fi, (Function *)f2, nargs + 1, Handle<Dict>()) ==
                                        PRE_PY_FRAME) {
                                        ci = vm.co->ci;
                                        base = ci->base;
                                        proto = ci->proto;
                                        pc = proto->code;
                                        continue;
                                    }
                                    gc_safepoint_blocked(vm);
                                    VM_BREAK();
                                } else if (f2->tt == T_NATIVE) {
                                    // 内联 resume：bound send/throw（GETFIELD 形态；await/yield-from/显式
                                    // g.send/g.throw） CALL 边界切入。
                                    PyResumeKind rk = pyl_resume_native_kind(((Native *)f2)->fn);
                                    if (vm.mon_any == 0 &&
                                        (rk == PY_RESUME_SEND || rk == PY_RESUME_THROW || rk == PY_RESUME_CLOSE)) {
                                        if (rk == PY_RESUME_CLOSE) {
                                            if (nargs == 0 && v_is_ptr(b->self) && v_ptr(b->self)->tt == T_COROUTINE) {
                                                if (inl_try_close_generator(vm, b->self, pc, (uint8_t)i_a(inst))) {
                                                    pc = vm.co->pc;
                                                    VM_BREAK();
                                                }
                                                // GeneratorExit 构造可重入：回落前刷新栈/帧与 callee 并复核类型
                                                ci = vm.co->ci;
                                                base = ci->base;
                                                proto = ci->proto;
                                                fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
                                                Value cv = vm.co->stack[fi];
                                                if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_BOUND)
                                                    goto call_generic_precall;
                                                b = (Bound *)v_ptr(cv);
                                                if (!v_is_ptr(b->func) || v_ptr(b->func)->tt != T_NATIVE)
                                                    goto call_generic_precall;
                                                f2 = v_ptr(b->func);
                                            }
                                        } else {
                                            Coroutine *rg = nullptr;
                                            Value rarg = VAL_NONE;
                                            if (rk == PY_RESUME_SEND) {
                                                if (nargs <= 1 && v_is_ptr(b->self) &&
                                                    v_ptr(b->self)->tt == T_COROUTINE) {
                                                    rg = (Coroutine *)v_ptr(b->self);
                                                    rarg = nargs == 1 ? vm.co->stack[fi + 1] : VAL_NONE;
                                                }
                                            } else {
                                                if (nargs == 1 && v_is_ptr(b->self) &&
                                                    v_ptr(b->self)->tt == T_COROUTINE &&
                                                    v_is_ptr(vm.co->stack[fi + 1]) &&
                                                    v_ptr(vm.co->stack[fi + 1])->tt == T_INSTANCE) {
                                                    rg = (Coroutine *)v_ptr(b->self);
                                                    rarg = vm.co->stack[fi + 1];
                                                    if (!(rg->status == CO_SUSPENDED && rg->gen_func == VAL_NONE))
                                                        rg = nullptr;
                                                }
                                            }
                                            if (rg) {
                                                if (rk == PY_RESUME_THROW) {
                                                    rg->pending_exc = rarg;
                                                    gc_barrier(vm, (GCObject *)rg, rarg);
                                                }
                                                InlineResume *ir = nullptr;
                                                const Value begin_arg = rk == PY_RESUME_SEND ? rarg : VAL_NONE;
                                                if (inl_resume_begin(vm, rg, pc, (uint8_t)i_a(inst), 1, (uint8_t)rk,
                                                                     begin_arg, &ir)) {
                                                    pc = rg->pc;
                                                    VM_BREAK();
                                                }
                                                if (rk == PY_RESUME_THROW)
                                                    rg->pending_exc = VAL_NONE;
                                            }
                                        }
                                    }
                                    stack_grow(vm, vm.co, fi + nargs + 3 + 64);
                                    if (vm.co->stack_top < fi + nargs + 3)
                                        stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);
                                    memmove(vm.co->stack + fi + 2, vm.co->stack + fi + 1, nargs * sizeof(Value));
                                    vm.co->stack[fi + 1] = b->self;
                                    vm.co->stack[fi] = b->func;
                                    uint32_t roots0 = vm.co->roots_n;
                                    Value r = ((Native *)f2)->fn(vm, fi + 1, (int)nargs + 1, Handle<Dict>());
                                    vm.co->roots_n = roots0;
                                    vm.co->stack[fi] = r;
                                    if (vm.co->stack_top > vm.co->ci->frame_top)
                                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                                    gc_safepoint_blocked(vm);
                                    VM_BREAK();
                                }
                            }
                        }
                    }
                call_generic_precall:;
                    int pre_rc = precall(vm, fi, nargs, Handle<Dict>());
                    if (pre_rc == PRE_PY_FRAME) {
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                        pc = proto->code;
                        continue;
                    }
                    if (vm.co->stack_top > vm.co->ci->frame_top)
                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(CALL_LIST) {
                    int pre_rc = vm_op_call_list(vm, inst, pc);
                    if (pre_rc == PRE_PY_FRAME) {
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                        pc = proto->code;
                        VM_BREAK();
                    }
                    if (vm.co->stack_top > vm.co->ci->frame_top)
                        stack_shrink_top(vm.co, vm.co->ci->frame_top);
                    gc_safepoint_blocked(vm);
                    VM_BREAK();
                }
                VM_CASE(TAILCALL) {
                    if (vm_op_tailcall(vm, inst, pc)) {
                        pc = vm.co->ci->proto->code;
                        VM_BREAK();
                    }
                    VM_BREAK();
                }
                VM_CASE(RETURN) {
                    Value result = R(i_a(inst));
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
                    close_upvals_from(vm, base);
                    CallInfo *done = ci;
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
                    if (co->ci == &co->base_ci) {
                        stack_shrink_top(co, (uint32_t)(done->func - co->stack));
                    } else {
                        uint32_t old_top = co->stack_top;
                        uint32_t new_top = done->entry_top;
                        co->stack_top = new_top;
                        uint32_t clear_end = old_top > new_top ? old_top : new_top;
                        for (Value *s = done->base; s < co->stack + clear_end; s++)
                            *s = VAL_NONE;
                    }
                    *done->func = out; // 写回 func 槽（归还节点前）
                    ci_free(vm, done);
                    if (__builtin_expect(bad_init_ret, 0))
                        vm_throw_init_ret_error(vm, init_self_v, result);
#ifdef PYL_VM_TRACE
                    {
                        char tb[160];
                        int tn = snprintf(tb, sizeof(tb), "[vm] RETURN pop: ci=%p entry=%p base=%p match=%d\n",
                                          (void *)co->ci, (void *)entry_ci, (void *)&co->base_ci,
                                          (int)(co->ci == entry_ci || co->ci == &co->base_ci));
                        if (tn > 0) {
                            if (tn > (int)sizeof(tb) - 1)
                                tn = (int)sizeof(tb) - 1;
                            _write(2, tb, (unsigned)tn);
                        }
                    }
#endif
                    if (co->ci == &co->base_ci && vm.inl_top && vm.inl_top->gen == co) {
                        InlineResume *ir = vm.inl_top;
                        uint8_t mode0 = ir->mode;
                        uint8_t op0 = ir->op;
                        co->status = CO_DEAD;
                        co->active_frames = 0;
                        co->err_flag = 0;
                        co->yield_value = VAL_NONE;
                        co->pending_exc = VAL_NONE;
                        co->resume_arg = VAL_NONE;
                        co->gen_func = VAL_NONE;
                        co->gen_args = nullptr;
                        if (mode0 == 1) {
                            if (op0 == PY_RESUME_NEXT) {
                                // next(gen) 耗尽：无返回值，返回调用方后在 CALL 点抛 StopIteration。
                                inl_resume_end(vm, ir, false, VAL_NONE);
                                ci = vm.co->ci;
                                base = ci->base;
                                proto = ci->proto;
                                pc = ir->caller_pc;
                                pyl_error(vm, EXC_STOPITER, "%s", "");
                            }
                            if (op0 == PY_RESUME_CLOSE) {
                                // close() 正常完成（含捕获 GeneratorExit 后 return）：恒返回 None。
                                inl_resume_end(vm, ir, true, VAL_NONE);
                                ci = vm.co->ci;
                                base = ci->base;
                                proto = ci->proto;
                                pc = ir->caller_pc;
                                VM_BREAK();
                            }
                            // send/await/yield-from/throw：耗尽返回生成器 return 值
                            inl_resume_end(vm, ir, true, out);
                            ci = vm.co->ci;
                            base = ci->base;
                            proto = ci->proto;
                            pc = ir->caller_pc;
                            VM_BREAK();
                        }
                        inl_resume_end(vm, ir, false, VAL_NONE);
                        ci = vm.co->ci;
                        base = ci->base;
                        proto = ci->proto;
                        pc = ir->caller_pc;
                        VM_BREAK();
                    }
                    if (co->ci == entry_ci || co->ci == &co->base_ci) {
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
                    pc = ci->saved_pc;
                    DISPATCH_NEXT();
                }
                VM_CASE(CLOSE) close_upvals_from(vm, base + i_a(inst));
                DISPATCH_NEXT();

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
                    pyl_arith_inplace(vm, OP_MUL, bv, iv, _a);

                    VM_BREAK();
                }
                VM_CASE(ADD) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) + v_int(cv))) {
                        R(_a) = v_int48(v_int(bv) + v_int(cv));
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD_II, 0);
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) + v_dbl(cv));
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD_FF, 1);
                        DISPATCH_NEXT();
                    }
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
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB_II, 0);
                        DISPATCH_NEXT();
                    }
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) - v_dbl(cv));
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB_FF, 1);
                        DISPATCH_NEXT();
                    }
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
                            quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL_II, 0);
                            DISPATCH_NEXT();
                        }
                    } else if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) * v_dbl(cv));
                        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL_FF, 1);
                        DISPATCH_NEXT();
                    }
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_MUL, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_MUL, bv, cv, _a);
                    VM_BREAK();
                }
                // ---- 自适应特化变体：int48 直算，失配/越界原位去特化回泛型（k 位随指令保留）----
                VM_CASE(ADD_II) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        int64_t r = v_int(bv) + v_int(cv); // 两 int48 之和恒在 i64 域
                        if (i_fits48(r)) {
                            R(_a) = v_int48(r);
                            DISPATCH_NEXT();
                        } // 纯寄存器：无需重载 ci/base/proto
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD);
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_ADD, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_ADD, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SUB_II) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        int64_t r = v_int(bv) - v_int(cv);
                        if (i_fits48(r)) {
                            R(_a) = v_int48(r);
                            DISPATCH_NEXT();
                        } // 纯寄存器：无需重载 ci/base/proto
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB);
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_SUB, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_SUB, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(MUL_II) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_int(bv) && v_is_int(cv)) {
                        __int128 r = (__int128)v_int(bv) * v_int(cv);
                        if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) {
                            R(_a) = v_int48((int64_t)r);
                            DISPATCH_NEXT(); // 纯寄存器
                        }
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL);
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_MUL, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_MUL, bv, cv, _a);
                    VM_BREAK();
                }
                // ---- 浮点特化变体：直接 double 运算，失配原位去特化回泛型 ----
                VM_CASE(ADD_FF) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) + v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD);
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_ADD, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_ADD, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(SUB_FF) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) - v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB);
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_SUB, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_SUB, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(MUL_FF) {
                    uint32_t _a = i_a(inst);
                    Value bv = base[i_b(inst)], cv = base[i_c(inst)];
                    if (v_is_double(bv) && v_is_double(cv)) {
                        R(_a) = v_dblv(v_dbl(bv) * v_dbl(cv));
                        DISPATCH_NEXT();
                    }
                    quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL);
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
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_MOD, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_MOD, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(POW) {
                    uint32_t _a = i_a(inst); // B 轨：dst 重载内写回（操作数按值先取）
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
                    if (i_k(inst))
                        pyl_arith_inplace(vm, OP_SHR, bv, cv, _a);
                    else
                        pyl_arith(vm, OP_SHR, bv, cv, _a);
                    VM_BREAK();
                }
                VM_CASE(BNOT) {
                    Value bv = base[i_b(inst)];
                    if (v_is_int(bv)) {
                        R(i_a(inst)) = v_int48(~v_int(bv));
                        DISPATCH_NEXT();
                    }
                    pyl_unary(vm, OP_BNOT, bv, i_a(inst));
                    VM_BREAK();
                } // B 轨 dst
                VM_CASE(NOT) {
                    Value bv = R(i_b(inst));
                    chk_def(vm, bv);
                    pyl_truthy(vm, bv, i_a(inst), true); // B 轨 dst（invert=true 写反转布尔）

                    VM_BREAK();
                }
                VM_CASE(ISNONE) {
                    Value bv = R(i_b(inst));
                    chk_def(vm, bv);
                    R(i_a(inst)) = bv == VAL_NONE ? VAL_TRUE : VAL_FALSE;
                    DISPATCH_NEXT();
                }
                VM_CASE(TRYGETFIELD) { // ??. 全吞取属性：None/缺失 → None；其他异常照常上抛
                    uint32_t kx = (ext << 8) | i_c(inst);
                    ext = 0; // EXTEND 高位拼低 8 位；随即清零
                    Str *name = kname(vm, proto, kx);
                    Value out;
                    uint32_t _a = i_a(inst);
                    chk_def(vm, base[i_b(inst)]);
                    pyl_trygetattr(vm, base[i_b(inst)], name, &out, _a); // B 轨 dst（ok?out:None）

                    VM_BREAK();
                }
                VM_CASE(TRYGETTABLE) { // ??. 全吞取下标：缺键/越界/不可下标 → None
                    Value out;
                    uint32_t _a = i_a(inst);
                    chk_def(vm, base[i_b(inst)]);
                    chk_def(vm, base[i_c(inst)]);
                    pyl_trygetitem(vm, base[i_b(inst)], base[i_c(inst)], &out, _a); // B 轨 dst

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
                            if (o->marked & GC_ASCII)
                                n = (int64_t)((Str *)o)->len;
                            break;
                        default:
                            break;
                        }
                        if (n >= 0) {
                            R(i_a(inst)) = v_int48(n);
                            DISPATCH_NEXT();
                        }
                    }
                    pyl_len(vm, v, i_a(inst));
                }
                VM_BREAK(); // B 轨 dst（重载内物化 int）

                VM_CASE(CONCAT) {
                    // k=1：codegen 展平的左结合 + 链（a+b+c）。k=0 保留 f-string 的 str() 拼接语义。
                    if (i_k(inst)) {
                        uint32_t b0 = i_b(inst), c0 = i_c(inst);
                        bool all_str = true, all_int = true;
                        uint64_t total = 0;
                        for (uint32_t r = b0; r <= c0; r++) {
                            Value v = vm.co->ci->base[r];
                            chk_def(vm, v);
                            if (v_is_ptr(v) && v_ptr(v)->tt == T_STR)
                                total += ((Str *)v_ptr(v))->len;
                            else
                                all_str = false;
                            if (!v_is_int(v))
                                all_int = false;
                        }
                        if (all_str) { // 一次分配结果串，省掉每个中间串
                            if (total > 0x7FFFFFFFu)
                                pyl_error(vm, EXC_MEMORY, "string too large");
                            Str *out = (Str *)gc_alloc(vm, T_STR, sizeof(Str) + (size_t)total + 1);
                            out->hash = 0;
                            out->len = (uint32_t)total;
                            bool ascii = true;
                            uint32_t off = 0;
                            for (uint32_t r = b0; r <= c0; r++) {
                                Str *s = (Str *)v_ptr(vm.co->ci->base[r]);
                                if (!(s->h.marked & GC_ASCII))
                                    ascii = false;
                                if (s->len)
                                    memcpy(out->data + off, s->data, s->len);
                                off += s->len;
                            }
                            out->data[(uint32_t)total] = 0;
                            if (ascii)
                                out->h.marked |= GC_ASCII;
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
                    chk_def(vm, R(i_b(inst)));
                    chk_def(vm, R(i_c(inst)));
                    pyl_contains(vm, base[i_b(inst)], base[i_c(inst)], i_a(inst)); // B 轨 dst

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
                    chk_def(vm, bv);
                    chk_def(vm, cv);
                    pyl_cmp(vm, bv, cv, i_a(inst), 3); // B 轨 dst（cmpop=3）
                    VM_BREAK();
                }
                VM_CASE(ISID) {
                    Value bv = R(i_b(inst)), cv = R(i_c(inst));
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
                        gc_safepoint_blocked(vm);
                        if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                        VM_BREAK();
                    }
                    if (mon_ran) {
                        VM_BREAK();
                    } // 回调可触发 stack_grow：须经 SYNC 重取 ci/base/proto
                    DISPATCH_NEXT();
                }
                VM_CASE(JMPF) { // iAsBx：A=条件寄存器，sBx=偏移
                    Value cond = R(i_a(inst));
                    chk_def(vm, cond);
                    bool truth;
                    bool reentered = false;
                    if (!v_is_ptr(cond)) {
                        truth = v_truthy_raw(cond);
                    } else {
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
                    chk_def(vm, cond);
                    bool truth;
                    bool reentered = false;
                    if (!v_is_ptr(cond)) {
                        truth = v_truthy_raw(cond);
                    } else {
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
                    chk_def(vm, R(i_b(inst)));
                    pyl_getiter(vm, base[i_b(inst)], i_a(inst)); // B 轨 dst

                    VM_BREAK();
                }
                VM_CASE(FORITER) { // 编码约定：iABC {A=迭代器, B=取值寄存器}；后随一条 JMP exit
                    if (vm.prof)
                        prof_sample(vm);
                    Value out;
                    uint32_t _b = i_b(inst);
                    {
                        Value itv = R(i_a(inst));
                        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
                            Iter *it = (Iter *)v_ptr(itv);
                            if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_RANGE) {
                                Range *r = (Range *)v_ptr(it->src);
                                __int128 v = (__int128)r->start + (__int128)it->pos * (__int128)r->step;
                                bool done = r->step > 0 ? v >= (__int128)r->stop : v <= (__int128)r->stop;
                                if (!done) {
                                    int64_t iv = (int64_t)v;
                                    if (i_fits48(iv)) {
                                        R(_b) = v_int48(iv); // 免装箱（无 GC 点——R 直写安全）
                                    } else {
                                        // 罕见越界：pyl_int 分配可搬栈——恒稳写（R(_b)=pyl_int(...) 在 C++17右先左后序下
                                        // lhs 经陈旧 base，REBASE 审计同型陷阱）
                                        vm.co->ci->base[_b] = pyl_int(vm, iv);
                                    }
                                    it->pos += 1;
                                    if (__builtin_expect(vm.mon_active != 0, 0)) { // 循环体方向分支（跳过 exit JMP）
                                        mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                         (uint32_t)(pc + 1 - proto->code), false);
                                        pc += 1;
                                        if (__builtin_expect(gc_backedge_due(vm), 0))
                                            gc_safepoint_blocked(vm);
                                            if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                                        VM_BREAK();
                                    }
                                    pc += 1;
                                    if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                        gc_safepoint_blocked(vm);
                                        if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                                        VM_BREAK();
                                    }
                                    DISPATCH_NEXT();
                                }
                                // 耗尽：落入下方通用路径（保持单一出口——JMP exit 协议不变）
                            } else if (v_is_ptr(it->src)) {
                                // 内联直迭代：list/tuple 逐元素读取（免每步跨 TU pyl_iternext + 函数指针分派）。
                                // 语义与 iter_builtin_next 逐条对齐：list 按下标/当前 size（无 mutation 检查）、tuple
                                // 同型。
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
                                        R(_b) = ev; // 纯寄存器写：无分配/无重入（items 读取在 GC 点之前）
                                        bool reentered = false;
                                        if (__builtin_expect(vm.mon_active != 0,
                                                             0)) { // 循环体方向分支（跳过 exit JMP）
                                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                             (uint32_t)(pc + 1 - proto->code), false);
                                            reentered = true;
                                        }
                                        pc += 1;
                                        // 回边 GC 轮询（与 FORLOOP 数值快路径同律：热循环唯一安全点）
                                        if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                            gc_safepoint_blocked(vm);
                                            if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                                            reentered = true;
                                        }
                                        if (reentered) {
                                            VM_BREAK();
                                        }
                                        DISPATCH_NEXT();
                                    }
                                }
                                // 非 list/tuple 或耗尽：落入下方通用路径
                            }
                        }
                    }
                    {
                        Value itv = R(i_a(inst));
                        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE && vm.mon_any == 0) {
                            Coroutine *g = (Coroutine *)v_ptr(itv);
                            InlineResume *ir = nullptr;
                            if (inl_resume_begin(vm, g, pc, _b, 0, PY_RESUME_NONE, VAL_NONE, &ir)) {
                                pc = g->pc; // 从挂起点续跑（VM_BREAK 的 SYNC 重取 ci/base/proto 为生成器帧）
                                VM_BREAK();
                            }
                        }
                    }
                    if (pyl_iternext(vm, R(i_a(inst)), &out, _b)) { // B 轨 dst：命中写 out（shrink 轮实踩位）
                        if (__builtin_expect(vm.mon_active != 0, 0))
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false);
                        pc += 1; // 有值：跳过随后的 JMP，进入循环体
                    } else if (__builtin_expect(vm.mon_active != 0, 0)) {
                        mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                    }

                    VM_BREAK(); // 耗尽：落入下一条 JMP（exit）
                }

                VM_CASE(FORPREP) {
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
                    pyl_getiter(vm, srcv, _a); // B 轨 dst

                    VM_BREAK();
                }
                VM_CASE(FORLOOP) {
                    // （skip-next：有值 pc+=1 进循环体，耗尽落入该 JMP——FORITER 同协议）
                    if (vm.prof)
                        prof_sample(vm); // 回边采样（FORITER 同律：热循环唯一安全点）
                    uint32_t _a = i_a(inst), _b = i_b(inst);
                    Value itv = R(_a);
                    // 模式判据：cur 为 int48 / Int64 箱 ⟺ 数值模式（FORPREP
                    // 数值形态落定；pyl_getiter产物恒非数值——iter(int) 在其层已
                    // TypeError，实例/惰性迭代器等均非数值位型）。🔴不得判 T_ITER：pyl_getiter 对带 __next__
                    // 的实例可原样返回实例本身（冒烟实锤——误判 T_ITER 会让自定义迭代器静默零圈）
                    if (v_is_int(itv) || (v_is_ptr(itv) && v_ptr(itv)->tt == T_INT64)) {
                        // 数值模式：R[A]=cur R[A+1]=stop R[A+2]=step（FORPREP 落定）
                        Value stopv = R(_a + 1), stepv = R(_a + 2);
                        if (v_is_int(itv) && v_is_int(stopv) && v_is_int(stepv)) {
                            int64_t cur = v_int(itv), stop = v_int(stopv), step = v_int(stepv);
                            if (step > 0 ? cur >= stop : cur <= stop) { // 耗尽：落 JMP exit
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                                    base = vm.co->ci->base; // 回调可搬栈
                                }
                                continue;
                            }
                            R(_b) = itv; // 循环变量 = cur 原值（位型搬运；先于下行 pyl_int，无搬栈风险）
                            // cur/step 均在 int48 域（|v| < 2^47）——int64 直加恒不溢出，免 __int128
                            int64_t niv = cur + step;
                            if (i_fits48(niv))
                                R(_a) = v_int48(niv); // 快路径无 GC 点（纯 R 写）——keep_trim 免（FORITER 快路径同律）
                            else {
                                vm.co->ci->base[_a] = pyl_int(vm, niv);
                            }
                            bool reentered = false;
                            if (__builtin_expect(vm.mon_active != 0, 0)) { // 循环体方向分支
                                mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                 (uint32_t)(pc + 1 - proto->code), false);
                                reentered = true;
                            }
                            pc += 1; // 有值：跳过随后的 JMP（exit）
                            if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                gc_safepoint_blocked(vm);
                                if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                                reentered = true;
                            }
                            if (reentered) {
                                VM_BREAK();
                            }
                            DISPATCH_NEXT();
                        }
                        // 箱化慢路径（cur/stop/step 任一 Int64 箱）：v_as_int64 读，比较步进同上。
                        int64_t cur, stop, step;
                        if (v_as_int64(vm, itv, &cur) && v_as_int64(vm, R(_a + 1), &stop) &&
                            v_as_int64(vm, R(_a + 2), &step)) {
                            if (step > 0 ? cur >= stop : cur <= stop) {
                                if (__builtin_expect(vm.mon_active != 0, 0)) {
                                    mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                                    base = vm.co->ci->base;
                                }
                                continue;
                            }
                            vm.co->ci->base[_b] = itv;
                            __int128 nc = (__int128)cur + (__int128)step;
                            if (step > 0 ? nc >= (__int128)stop : nc <= (__int128)stop) {
                                // 下一轮必耗尽（含 nc 越 INT64_MAX/INT64_MIN 的回绕边界）：直接置
                                // cur=stop，免溢出与多余装箱
                                vm.co->ci->base[_a] = vm.co->ci->base[_a + 1];
                            } else {
                                int64_t niv = (int64_t)nc; // 数学保证 INT64_MIN < nc < INT64_MAX
                                vm.co->ci->base[_a] = i_fits48(niv) ? v_int48(niv) : pyl_int(vm, niv); // 恒稳写
                            }
                            bool reentered = false;
                            if (__builtin_expect(vm.mon_active != 0, 0)) {
                                mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                 (uint32_t)(pc + 1 - proto->code), false);
                                reentered = true;
                            }
                            pc += 1;
                            if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                gc_safepoint_blocked(vm);
                                if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                                reentered = true;
                            }
                            if (reentered) {
                                VM_BREAK();
                            }
                            DISPATCH_NEXT();
                        }
                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                            mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                            base = vm.co->ci->base;
                        }
                        // 防御：状态损坏按耗尽退出（pc 不动 → 落入 JMP exit）
                        continue;
                    }
                    // 通用模式：R[A] = FORPREP 物化的迭代器（T_ITER / 实例 / 惰性迭代器等——pyl_iternext
                    // 按位型内部分派，与旧 FORITER 完全同律）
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
                                        R(_b) = ev;
                                        bool reentered = false;
                                        if (__builtin_expect(vm.mon_active != 0, 0)) {
                                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                                             (uint32_t)(pc + 1 - proto->code), false);
                                            reentered = true;
                                        }
                                        pc += 1;
                                        if (__builtin_expect(gc_backedge_due(vm), 0)) {
                                            gc_safepoint_blocked(vm);
                                            if (pyl_green_preempt_take(vm, pc, ci)) return ExecOutcome{VAL_NONE, 1};
                                            reentered = true;
                                        }
                                        if (reentered) {
                                            VM_BREAK();
                                        }
                                        DISPATCH_NEXT();
                                    }
                                }
                            }
                        } else if (io->tt == T_COROUTINE && vm.mon_any == 0) {
                            Coroutine *g = (Coroutine *)io;
                            InlineResume *ir = nullptr;
                            if (inl_resume_begin(vm, g, pc, _b, 0, PY_RESUME_NONE, VAL_NONE, &ir)) {
                                pc = g->pc; // 从挂起点续跑（VM_BREAK 的 SYNC 重取 ci/base/proto）
                                VM_BREAK();
                            }
                        }
                    }
                    Value out = VAL_NONE;
                    if (pyl_iternext(vm, itv, &out, _b)) { // B 轨 dst：命中写 out（shrink 轮实踩位）
                        if (__builtin_expect(vm.mon_active != 0, 0))
                            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                             (uint32_t)(pc + 1 - proto->code), false);
                        pc += 1; // 有值：跳过随后的 JMP（exit）
                    } else if (__builtin_expect(vm.mon_active != 0, 0)) {
                        mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
                    }

                    VM_BREAK(); // 耗尽：落入下一条 JMP（exit）
                }

                VM_CASE(RAISE) { vm_op_raise(vm, inst); }
                VM_CASE(RERAISE) {
                    vm.mon_reraise = 1; // 调试：落点按 RERAISE 事件分发（而非 RAISE）
                    Value ev;
                    if (i_k(inst)) {
                        // 裸 raise：运行期取当前活跃异常（当前帧或调用链上 except/finally 处理中的异常）
                        ev = find_active_exc(vm);
                        if (ev == VAL_NONE)
                            pyl_error(vm, EXC_RUNTIME, "No active exception to reraise");
                    } else {
                        ev = R(i_a(inst));
                        chk_def(vm, ev); // 异常寄存器可能未初始化
                    }
                    pyl_throw(vm, ev);
                }

                VM_CASE(YIELD) {
                    Coroutine *co = vm.co;
                    if (!co->prev || !vm.resume_top)
                        pyl_error(vm, EXC_RUNTIME, "yield outside generator");
                    if (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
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
                    // 【2026-11-22 结构化退役】gc_suspend_touch 删除
                    co->yield_value = yv;
                    gc_barrier(vm, (GCObject *)co, co->yield_value);
                    co->err_flag = 0;
                    if (vm.inl_top && vm.inl_top->gen == co && vm.resume_top == &vm.inl_top->rf) {
                        InlineResume *ir = vm.inl_top;
                        Value yv = co->yield_value;
                        co->yield_value = VAL_NONE; // 交棒：值由调用方帧持有（先取后清，见 inl_resume_end）
                        uint8_t mode0 = ir->mode;
                        if (mode0 == 1 && ir->op == (uint8_t)PY_RESUME_CLOSE) {
                            // close() 中生成器捕获 GeneratorExit 后仍 yield：同 m_gen_close 报 RuntimeError。
                            inl_resume_end(vm, ir, false, VAL_NONE);
                            ci = vm.co->ci;
                            base = ci->base;
                            proto = ci->proto;
                            pc = ir->caller_pc;
                            pyl_error(vm, EXC_RUNTIME, "generator ignored GeneratorExit");
                        }
                        inl_resume_end(vm, ir, true, yv);
                        ci = vm.co->ci; // 调用方帧（原 FORITER/FORLOOP 或 CALL 所在 ci）
                        base = ci->base;
                        proto = ci->proto;
                        pc = mode0 ? ir->caller_pc : ir->caller_pc + 1; // CALL 续下一条；FORITER 跳过 JMP
                        VM_BREAK();
                    }
                    Coroutine *caller = co->prev;
                    caller->status = CO_RUNNING;
                    vm.co = caller;
                    // 正常让出：以状态码返回传递（不再走 C++ 异常展开），由 pyl_resume 统一收口。
                    return ExecOutcome{co->yield_value, 1};
                }
                VM_CASE(RESUMEVAL) R(i_a(inst)) = vm.co->resume_arg;
                DISPATCH_NEXT();

#ifdef PYL_COMPUTED_GOTO
            bad_opcode:
                pyl_error(vm, EXC_RUNTIME, "invalid opcode %d", (int)op);
#else
                default:
                    pyl_error(vm, EXC_RUNTIME, "invalid opcode %d", (int)op);
                } // switch
#endif
            } // inner for (;;)
        } catch (const PylThrown &) {
            if (vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, inl_n0, inl_top0,
                                            resume_top0, pause_depth0, true, ci, base, proto, pc)) {
                ext = 0; // 处理器入口：EXTEND 累积作废
                continue;
            }
            return ExecOutcome{vm.err, 0};
        } catch (...) {
            // P0：非 PylThrown（std::bad_alloc/foreign）收口全局状态，再转成 PylThrown(MemoryError) 交给外层落点。
            pyl_addr_root_land(vm, addr_root_n0);
            if (vm.mon)
                vm.mon->in_cb_mask = mon_cb0;
            if (vm.co == entry_co)
                vm.co->roots_n = roots_n0;
            else if (vm.inl_top && vm.inl_top->gen == vm.co)
                vm.co->roots_n = vm.inl_top->gen_roots_n0;
            if (!vm.err_pending) {
                vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE;
                vm.err_pending = 1;
            }
            unwind_inline_resumes_to(vm, inl_top0, inl_n0, resume_top0, entry_co, vm.err);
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

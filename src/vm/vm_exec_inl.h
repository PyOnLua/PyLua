// vm_exec_inl.h — vm_exec.cpp 与 vm_exec_slow.cpp 共用的热路径内联小助手
#pragma once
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
    Coroutine *co = vm.co;
    if (__builtin_expect(co && co->green_mode, 0)) {
        if (__builtin_expect(co->green_due || co->green_budget_on || co->green_ticks <= 1, 0))
            return gc_backedge_due_slow(vm);
        co->green_ticks--;
        co->green_ticks_used++;
    }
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

static inline void vm_call_native_fast_store(VM &vm, Native *n, uint32_t fi, uint32_t arg_off,
                                             uint32_t eff_nargs) {
    uint32_t roots0 = vm.co->roots_n;
    Value r = pyl_native_fast_invoke(vm, n, fi + arg_off, (int)eff_nargs, Handle<Dict>());
    vm.co->roots_n = roots0;
    vm.co->vs.slots[fi] = r;
}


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
        if (dict_find_index_str_internal(vm, ::pyl::root_arg(vm, ad), name) >= 0) {
            fprintf(stderr, "pylua apicheck: Dict::key_bloom false negative for '%s'\n", name->data);
            abort();
        }
#endif
        return true;
    }
    return dict_find_index_str_internal(vm, ::pyl::root_arg(vm, ad), name) < 0;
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

} // namespace pyl

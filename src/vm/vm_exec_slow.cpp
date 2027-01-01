// vm_exec_slow.cpp — VM 冷路径助手（慢全局/拼接/异常落点/尾调用/解包/通用循环/关键字调用）
#include "vm_exec_inl.h"

namespace pyl {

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

PYL_MM_NOINLINE Value type_dunder_fill(VM &vm, Type *t, Value Type::*field, uint16_t bit, Rid rid) {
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

PYL_MM_NOINLINE Value vm_get_global_slow(VM &vm, Frame *&ci, Value *&base, Proto *&proto, uint32_t pcidx,
                                                uint32_t bx) {
    Function *fn = (Function *)v_ptr(*ci->func);
    Dict *env = (Dict *)v_ptr(*fn->upvals[0]->slot);
    Str *name = kname(vm, proto, bx);
    ICSlot *ic = ics_at(vm, proto, pcidx);
    Value out = VAL_NONE;
    bool env_generic = env && env->generic;
    int32_t ei = -1;
    if (env_generic) {
        bool got = dict_get_str_internal(vm, ::pyl::root_arg(vm, env), name, &out);
        base = ci->base;
        name = kname(vm, proto, bx);
        if (got)
            return out;
    } else if (env) {
        ei = dict_find_index_str_internal(vm, ::pyl::root_arg(vm, env), name);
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
    } else if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), name, &out)) {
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
PYL_MM_NOINLINE void vm_op_concat_slow(VM &vm, uint32_t a, uint32_t b, uint32_t c) {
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

__attribute__((noinline)) void vm_op_setfield_inst_slow(VM &vm, Value obj, Str *name, Value val, ICSlot *ic) {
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
            int32_t ei = INST()->attrs ? dict_find_index_str_internal(vm, ::pyl::root_arg(vm, INST()->attrs), NAME()) : -1;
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

__attribute__((noinline)) void vm_op_setfield_gen_slow(VM &vm, Value obj, Str *name, Value val) {
    Root<Value> lp_obj(RootLocalTag{}, vm, obj), lp_val(RootLocalTag{}, vm, val);
    pyl_setattr(vm, obj, name, val);
}

__attribute__((noinline)) int vm_op_call_list(VM &vm, Instruction inst, Instruction *pc) {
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

__attribute__((noinline)) void vm_op_concat_generic(VM &vm, uint32_t a, uint32_t b0, uint32_t c0) {
    Root<Value> rvr(vm, vm.co->ci->base[b0]);
    for (uint32_t r = b0 + 1; r <= c0; r++) {
        rvr.set(pyl_arith(vm, OP_ADD, rvr.get(), vm.co->ci->base[r]));
    }
    vm.co->ci->base[a] = rvr.get();
}

[[noreturn]] __attribute__((noinline)) void vm_op_raise(VM &vm, Instruction inst) {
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

__attribute__((noinline)) bool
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
                stack_shrink_top(vm.co, (vm.co->ci == frame_stack_base(vm.co->fs))
                                            ? (uint32_t)(bad->func - vm.co->vs.slots)
                                            : bad->entry_top);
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

bool vm_local_handler_covers(Proto *p, uint32_t fault) {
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
bool vm_try_land_same_frame(VM &vm, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                                   uint32_t mon_cb0, Value exc, uint32_t fault, Frame *&ci, Value *&base,
                                   Proto *&proto, Instruction *&pc, bool already_prepared) {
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
bool vm_local_raise_msg(VM &vm, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                               uint32_t mon_cb0, ExcKind kind, const char *msg, uint32_t fault, Frame *&ci,
                               Value *&base, Proto *&proto, Instruction *&pc) {
    ci->saved_pc = pc; // 同帧快路径可能构造异常/落点重入；统一刷新 saved_pc（调用方随后可能回退 pyl_error）
    if (!vm_local_handler_covers(ci->proto, fault))
        return false;
    Value exc = pyl_make_exc(vm, kind, msg);
    return vm_try_land_same_frame(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, exc, fault, ci, base, proto, pc);
}
bool vm_local_raise_fmt(VM &vm, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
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
bool vm_raise_in_vm_exc(VM &vm, Value exc, Frame *&ci, Value *&base, Proto *&proto, Instruction *&pc,
                               Frame *entry_ci, Coroutine *entry_co, uint32_t roots_n0, uint32_t addr_root_n0,
                               uint32_t mon_cb0, uint32_t pause_depth0) {
    ci->saved_pc = pc;
    vm.throw_count++;
    pyl_prepare_throw(vm, exc);
    return vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, pause_depth0, true,
                                       ci, base, proto, pc);
}
bool vm_raise_in_vm_msg(VM &vm, ExcKind kind, const char *msg, Frame *&ci, Value *&base, Proto *&proto,
                               Instruction *&pc, Frame *entry_ci, Coroutine *entry_co, uint32_t roots_n0,
                               uint32_t addr_root_n0, uint32_t mon_cb0, uint32_t pause_depth0) {
    ci->saved_pc = pc;
    Value exc = pyl_make_exc(vm, kind, msg);
    return vm_raise_in_vm_exc(vm, exc, ci, base, proto, pc, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0,
                              pause_depth0);
}
// 原生调用返回/抛错后统一落点：先试当前帧同帧快路径，否则走完整回溯；异常已由 pyl_throw/pyl_error_soft prepare。
bool vm_land_current_error(VM &vm, Frame *entry_ci, Coroutine *entry_co, uint32_t roots_n0,
                                  uint32_t addr_root_n0, uint32_t mon_cb0, uint32_t pause_depth0, Frame *&ci,
                                  Value *&base, Proto *&proto, Instruction *&pc) {
    Frame *orig_ci = ci;
    ci = vm.co->ci;
    base = ci->base;
    proto = ci->proto;
    if (proto && proto->code && !vm.mon_any && ci == orig_ci && pc > proto->code &&
        pc <= proto->code + proto->ncode) {
        uint32_t fault = (uint32_t)(pc - 1 - proto->code);
        if (vm_try_land_same_frame(vm, entry_co, roots_n0, addr_root_n0, mon_cb0, vm.err, fault, ci, base, proto, pc,
                                   true))
            return true;
    }
    return vm_handle_exception_landing(vm, entry_ci, entry_co, roots_n0, addr_root_n0, mon_cb0, pause_depth0, true,
                                       ci, base, proto, pc);
}

__attribute__((noinline)) int vm_op_tailcall(VM &vm, Instruction inst, Instruction *pc) {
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
        if (b->h.flags & mm::OBJ_FLAG_CMPKEY)
            pyl_error(vm, EXC_TYPE, "'KeyWrapper' object is not callable");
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

__attribute__((noinline, noreturn)) void vm_throw_init_ret_error(VM &vm, Value self, Value result) {
    const char *tn = "?";
    if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
        Type *st = ((Instance *)v_ptr(self))->type;
        if (st && st->name)
            tn = st->name->data;
    }
    pyl_error(vm, EXC_TYPE, "%s() should return None, not '%s'", tn, pyl_type_name(vm, result));
}

// UNPACK_SEQUENCE：目标连续寄存器 [dst, dst+n)；exact tuple/list 直拷，其余走通用迭代。
void vm_unpack_sequence(VM &vm, Value src, uint32_t n, uint32_t dst) {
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
void vm_unpack_ex(VM &vm, Value src, uint32_t before, uint32_t after, uint32_t dst) {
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
int vm_foriter_step_generic(VM &vm, Proto *proto, Instruction inst, Instruction *&pc, Value *&base,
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

int vm_forloop_step_generic(VM &vm, Proto *proto, Instruction inst, Instruction *&pc, Value *&base,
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

PYL_MM_NOINLINE __attribute__((cold)) int vm_call_kw_many(VM &vm, uint32_t fi, Function *fn, uint32_t npos,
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

} // namespace pyl

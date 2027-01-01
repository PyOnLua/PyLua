// vm_call.cpp — 参数绑定、帧压栈、调用协议与原生保护调用

#include "vm_internal.h"

namespace pyl {

// 参数绑定：positional/defaults/*args/**kwargs/仅关键字（Python 语义）帧布局契约
static void missing_names(char *buf, size_t cap, const char *const *names, uint32_t n) {
    size_t off = 0;
    buf[0] = 0;
    for (uint32_t i = 0; i < n && off + 1 < cap; i++) {
        const char *sep = (i == 0) ? "" : (i == n - 1 ? (n == 2 ? " and " : ", and ") : ", ");
        int w = snprintf(buf + off, cap - off, "%s'%s'", sep, names[i]);
        if (w < 0)
            break;
        off += (size_t)w;
        if (off >= cap) {
            off = cap - 1;
            buf[off] = 0;
        }
    }
}

static void bind_args_impl(VM &vm, uint32_t func_idx, Function *fn, uint32_t nargs, Handle<Dict> kw,
                           const Value *kwpairs, uint32_t nkwp, uint32_t kw_roots_wm = UINT32_MAX) {
    Coroutine *co = vm.co;
    Proto *p = fn->p;
    const uint32_t fb = func_idx + 1;
    uint32_t params = p->numparams;
    // 函数对象可搬：fn 形参只在无 GC 点的取用中经 FN() 从被调槽重取，不跨重入调用缓存
    auto FN = [&]() -> Function * { return (Function *)v_ptr(co->vs.slots[func_idx]); };
    auto kw_count = [&]() -> uint32_t { return nkwp ? nkwp : (kw && kw->elive ? kw->esize : 0); };
    auto kw_at = [&](uint32_t i, Value *kk, Value *vv) -> bool {
        if (kw_roots_wm != UINT32_MAX) {
            *kk = co->roots[kw_roots_wm + 2 * i];
            *vv = co->roots[kw_roots_wm + 2 * i + 1];
            return true;
        }
        if (kwpairs) {
            *kk = kwpairs[2 * i];
            *vv = kwpairs[2 * i + 1];
            return true;
        }
        if (!kw || kw->entries[i].k == VAL_UNDEF)
            return false;
        *kk = kw->entries[i].k;
        *vv = kw->entries[i].v;
        return true;
    };

    if (nargs > params && !p->is_vararg)
        pyl_error(vm, EXC_TYPE, "%s() takes %u positional argument%s but %u %s given",
                  p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), params,
                  params == 1 ? "" : "s", nargs, nargs == 1 ? "was" : "were");

    uint32_t np = nargs < params ? nargs : params;
    uint32_t filled = np; // 已填充位置形参数（供 kw 补齐后免缺参/默认值多轮扫描）
    // 快路径：实参恰等于位置形参，无关键字/可变/仅关键字——实参已在槽位，零拷贝。
    // 有默认值也不影响：位置实参已给全，默认值本就不会被取用（旧版在此多退一次慢路径）。
    if (nargs == params && !kw && nkwp == 0 && !p->is_vararg && !p->has_kwargs && p->nkwonly == 0) {
        for (uint32_t i = params; i < p->maxstack; i++)
            co->vs.slots[fb + i] = VAL_UNDEF;
        return;
    }
    // 纯 **kwargs 函数（如 def f(**kw)）：只建字典+直填字符串键，免参数匹配/缺参/默认值各轮扫描
    if (params == 0 && nargs == 0 && !p->is_vararg && p->has_kwargs && p->nkwonly == 0) {
        const uint32_t kcnt = kw_count();
        Dict *kd = pyl_new_dict(vm);
        co->vs.slots[fb] = v_ptrv(kd);
        if (kcnt)
            dict_reserve(vm, ::pyl::root_arg(vm, kd), kcnt);
        for (uint32_t i = 0; i < kcnt; i++) {
            Value kk, vv;
            if (!kw_at(i, &kk, &vv))
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            dict_set_str_internal(vm, ::pyl::root_arg(vm, kd), (Str *)v_ptr(kk), vv);
        }
        for (uint32_t i = 1; i < p->maxstack; i++)
            co->vs.slots[fb + i] = VAL_UNDEF;
        return;
    }
    uint32_t firstfree;
    if (p->is_vararg) {
        uint32_t extra = nargs > params ? nargs - params : 0;
        // 源下标在分配之后才换成栈指针（pyl_new_tuple 拷贝自 co->vs.slots；分配不搬栈，保留为稳健写法——历史：emergency
        // 回收时期 gc_alloc 可能搬栈）
        Tuple *t = (Tuple *)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + extra * sizeof(Value));
        t->len = extra;
        t->hash_ok = 0;
        t->hash = 0;
        if (extra) {
            memcpy(t->items, co->vs.slots + func_idx + 1 + params, extra * sizeof(Value));
            // 超大 vararg 元组（>16KiB）或 GCS_SWEEP/禁搬窗出生即 OLD：需补 OLD→幼年屏障
            if (gc_fill_barrier_needed(vm, (GCObject *)t))
                for (uint32_t i = 0; i < extra; i++)
                    gc_barrier(vm, (GCObject *)t, t->items[i]);
        }
        for (uint32_t i = 0; i < np; i++)
            co->vs.slots[fb + i] = co->vs.slots[func_idx + 1 + i];
        co->vs.slots[fb + params] = v_ptrv(t);
        firstfree = params + 1;
    } else {
        for (uint32_t i = 0; i < np; i++)
            co->vs.slots[fb + i] = co->vs.slots[func_idx + 1 + i];
        firstfree = params;
    }
    for (uint32_t i = np; i < params; i++)
        co->vs.slots[fb + i] = VAL_UNDEF;
    if (p->has_kwargs) {
        Dict *kd = pyl_new_dict(vm);
        Value kv = v_ptrv(kd);
        if (nkwp > 0)
            dict_reserve(vm, ::pyl::root_arg(vm, kd), nkwp);
        co->vs.slots[fb + firstfree] = kv;
        firstfree++;
    }
    uint32_t nkw = p->nkwonly;
    for (uint32_t j = 0; j < nkw; j++)
        co->vs.slots[fb + firstfree + j] = VAL_UNDEF;
    if (kw || nkwp) {
        // 仅位置形参（`/` 之前，PEP 570）不按名匹配关键字实参：没有 **kw 时报错（命中名排序后列全，CPython 同文案 "'a,
        // b'"）
        if (p->nposonly && !p->has_kwargs) {
            const char *hits[256] = {};
            uint32_t nhits = 0;
            const uint32_t kcnt = kw_count();
            for (uint32_t i = 0; i < kcnt && nhits < 256; i++) {
                Value kk, vv;
                if (!kw_at(i, &kk, &vv))
                    continue;
                if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                    continue; // 非串键交给下方循环报错
                for (uint32_t j = 0; j < p->nposonly && j < p->nparam_names; j++)
                    if (p->param_names[j] == (Str *)v_ptr(kk) || str_eq(p->param_names[j], (Str *)v_ptr(kk))) {
                        hits[nhits++] = ((Str *)v_ptr(kk))->data;
                        break;
                    }
            }
            if (nhits) {
                for (uint32_t i = 1; i < nhits; i++) { // 插入排序（名字个数 ≤ 形参数）：CPython 按名字序列出
                    const char *h = hits[i];
                    uint32_t k = i;
                    while (k > 0 && strcmp(hits[k - 1], h) > 0) {
                        hits[k] = hits[k - 1];
                        k--;
                    }
                    hits[k] = h;
                }
                char joined[480];
                size_t jl = 0;
                for (uint32_t i = 0; i < nhits && jl + 2 < sizeof joined; i++) {
                    if (i) {
                        joined[jl++] = ',';
                        joined[jl++] = ' ';
                    }
                    size_t l = strlen(hits[i]);
                    if (l > sizeof joined - jl - 1)
                        l = sizeof joined - jl - 1;
                    memcpy(joined + jl, hits[i], l);
                    jl += l;
                }
                joined[jl] = 0;
                pyl_error(vm, EXC_TYPE, "%s() got some positional-only arguments passed as keyword arguments: '%s'",
                          p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), joined);
            }
        }
        const uint32_t kcnt = kw_count();
        for (uint32_t i = 0; i < kcnt; i++) { // nogc: 每轮只调 dict_set，本轮不产出对象
            Value kk, vv;
            if (!kw_at(i, &kk, &vv))
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *name = (Str *)v_ptr(kk);
            bool matched = false;
            if (p->param_names) {
                for (uint32_t j = p->nposonly; j < params && j < p->nparam_names; j++) {
                    if (p->param_names[j] == name || str_eq(p->param_names[j], name)) {
                        if (j < np)
                            pyl_error(vm, EXC_TYPE, "%s() got multiple values for argument '%s'",
                                      p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"),
                                      name->data);
                        bool was_undef = co->vs.slots[fb + j] == VAL_UNDEF;
                        co->vs.slots[fb + j] = vv;
                        if (was_undef)
                            filled++;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched && p->kwonly_names) {
                for (uint32_t j = 0; j < nkw && j < p->nkwonly; j++) {
                    if (p->kwonly_names[j] == name || str_eq(p->kwonly_names[j], name)) {
                        co->vs.slots[fb + firstfree + j] = vv;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                if (p->has_kwargs) {
                    dict_set_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(co->vs.slots[fb + params + (p->is_vararg ? 1 : 0)])),
                                 name, vv);
                } else {
                    pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%s'",
                              p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), name->data);
                }
            }
        }
    }
    // 全部位置/仅位置形参已填满（典型：f(a, b=, c=) 用关键字补齐）/ 仅位置实参 + 默认值补齐：
    // 立即清尾窗返回，跳过下方要求/仅关键字缺失复查与默认值补填的多轮扫描。
    if (!p->is_vararg && !p->has_kwargs && p->nkwonly == 0) {
        bool done = filled == params;
        bool no_kw = !kw && nkwp == 0;
        if (!done && no_kw && filled < params) {
            Function *fnow = FN();
            List *defs = fnow ? fnow->defaults : nullptr;
            uint32_t ndef = defs ? defs->size : 0;
            uint32_t req = params > ndef ? params - ndef : 0;
            if (filled >= req) {
                // 仅位置实参连续填前 filled 个槽；其余必填已被覆盖，仅缺尾部默认参数
                if (ndef) {
                    uint32_t start = ndef >= params ? 0 : params - ndef;
                    for (uint32_t i = start; i < params; i++)
                        if (co->vs.slots[fb + i] == VAL_UNDEF)
                            co->vs.slots[fb + i] = defs->items[i - start];
                }
                done = true;
            }
        }
        if (done) {
            for (uint32_t i = params; i < p->maxstack; i++)
                co->vs.slots[fb + i] = VAL_UNDEF;
            return;
        }
    }
    // 无默认值可补的位置形参缺失报 TypeError（有默认的槽位由下方取用 defaults 填上）
    {
        Function *fnow = FN();
        List *defs0 = fnow ? fnow->defaults : nullptr;
        uint32_t ndef_now0 = defs0 ? defs0->size : 0;
        uint32_t req = params > ndef_now0 ? params - ndef_now0 : 0;
        if (req > 0) {
            const char *rmiss[256] = {};
            uint32_t rn = 0;
            for (uint32_t i = 0; i < req && rn < 256; i++) {
                if (co->vs.slots[fb + i] != VAL_UNDEF)
                    continue;
                const char *pname = "?";
                if (p->param_names && i < p->nparam_names && p->param_names[i])
                    pname = p->param_names[i]->data;
                rmiss[rn++] = pname;
            }
            if (rn) {
                char names[480];
                missing_names(names, sizeof names, rmiss, rn);
                pyl_error(vm, EXC_TYPE, "%s() missing %u required positional argument%s: %s",
                          p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), rn,
                          rn == 1 ? "" : "s", names);
            }
        }
    }
    // 无默认值（掩码位未置）的仅关键字形参缺失同样报 TypeError。
    auto kwdef_has_bit = [&](Value mask_val, uint32_t j) -> bool {
        int64_t m = 0;
        if (v_as_int64(vm, mask_val, &m))
            return j < 32 && ((((uint32_t)m) >> j) & 1u) != 0;
        if (v_is_ptr(mask_val) && v_ptr(mask_val)->tt == T_BYTES) {
            Bytes *b = (Bytes *)v_ptr(mask_val);
            return (j >> 3) < b->len && ((((uint8_t)b->data[j >> 3]) >> (j & 7)) & 1u) != 0;
        }
        return false;
    };
    if (nkw > 0) {
        Function *fnow = FN();
        List *kd = fnow ? fnow->kw_defaults : nullptr;
        Value mask_val = (kd && kd->size > 0) ? kd->items[0] : VAL_NONE;
        const char *kmiss[256] = {};
        uint32_t kn = 0;
        for (uint32_t j = 0; j < nkw && kn < 256; j++) {
            if (co->vs.slots[fb + firstfree + j] != VAL_UNDEF)
                continue;
            if (kwdef_has_bit(mask_val, j))
                continue;
            const char *kname = "?";
            if (p->kwonly_names && j < p->nkwonly && p->kwonly_names[j])
                kname = p->kwonly_names[j]->data;
            kmiss[kn++] = kname;
        }
        if (kn) {
            char names[480];
            missing_names(names, sizeof names, kmiss, kn);
            pyl_error(vm, EXC_TYPE, "%s() missing %u required keyword-only argument%s: %s",
                      p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), kn,
                      kn == 1 ? "" : "s", names);
        }
    }
    // 默认值已在 def 处求值一次、以值入表（CPython 同；2026-12-21 取代 v0.11 的调用期 thunk 求值）：
    // 此处只做取用，循环内无 GC 点、不跑用户代码——函数当前的 defaults/kw_defaults 取一次即可。
    // 表里的值原样绑定（哪怕本身是函数，也不调用）。
    {
        Function *fnow = FN();
        List *defs = fnow ? fnow->defaults : nullptr;
        uint32_t ndef_now = defs ? defs->size : 0;
        if (ndef_now) {
            uint32_t start = ndef_now >= params ? 0 : params - ndef_now;
            for (uint32_t i = np < start ? start : np; i < params; i++)
                if (co->vs.slots[fb + i] == VAL_UNDEF)
                    co->vs.slots[fb + i] = defs->items[i - start];
        }
        List *kd = fnow ? fnow->kw_defaults : nullptr;
        if (kd && kd->size) {
            Value mask_val = kd->items[0];
            uint32_t dpos = 1;
            for (uint32_t j = 0; j < nkw; j++) {
                if (!kwdef_has_bit(mask_val, j))
                    continue;
                if (co->vs.slots[fb + firstfree + j] == VAL_UNDEF)
                    co->vs.slots[fb + firstfree + j] = dpos < kd->size ? kd->items[dpos] : VAL_NONE;
                dpos++;
            }
        }
    }
    for (uint32_t i = firstfree + nkw; i < p->maxstack; i++)
        co->vs.slots[fb + i] = VAL_UNDEF;
}

void bind_args(VM &vm, uint32_t func_idx, Function *fn, uint32_t nargs, Handle<Dict> kw) {
    bind_args_impl(vm, func_idx, fn, nargs, kw, nullptr, 0);
}

static int push_pyframe_impl(VM &vm, uint32_t func_idx, Function *fn, uint32_t nargs, Handle<Dict> kw,
                             const Value *kwpairs, uint32_t nkwp, bool init_ret, uint32_t kw_roots_wm = UINT32_MAX) {
    Coroutine *co = vm.co;
    Proto *p = fn->p;
    check_frame_push_depth(vm, co, "push_pyframe");
    stack_grow(vm, co, func_idx + 1 + p->maxstack);
    Frame *ci = ci_alloc(vm);
    ci->func = co->vs.slots + func_idx;
    ci->base = co->vs.slots + func_idx + 1;
    ci->func_slot = func_idx;
    ci->base_slot = func_idx + 1;
    ci->proto = p;
    ci->saved_pc = p->code;
    ci->next = nullptr;
    ci->prev = co->ci;
    co->ci->next = ci;
    co->ci = ci;
    co->active_frames++;
    ci->frame_top = func_idx + 1 + p->maxstack;
    ci->entry_top = co->vs.top; // 压帧前顶（precall 已保证 ≥ func+nargs+2：调用区完整入根）
    // 调试元数据清零（last_line+mon_id 相邻，一次 8 字节写；PY_START 在首条指令头惰性分发）
    {
        uint64_t dbg0 = 0;
        memcpy(&ci->last_line, &dbg0, sizeof dbg0);
    }
    // T_TYPE 原地 __init__ 帧：self 在 bind_args 之前读（`def __init__(*args)` 会把整个实参区
    // 打包进 base[0]，之后取就变成 tuple）。该槽已链入 co->ci，bind_args 内默认值 thunk 触发
    // 的 GC 会经 gc_trav_coroutine 的 init_self 根就地改写它。
    ci->init_self = init_ret ? co->vs.slots[func_idx + 1] : VAL_NONE;
    ci->ret_active = 0;
    if (init_ret) {
        ci_set_init_ret(ci);
        ci->flags |= 0x01;
    }
    // 快路径：定参无关键字无变参——直接单趟写 VAL_UNDEF 并抬升 stack_top，跳过 VAL_NONE 预清和 bind_args。
    if (nargs == p->numparams && !(kw && kw->elive) && nkwp == 0 && !p->is_vararg && !p->has_kwargs && p->nkwonly == 0) {
        const uint32_t from = func_idx + 1 + nargs;
        for (uint32_t i = from; i < ci->frame_top; i++)
            co->vs.slots[i] = VAL_UNDEF;
        if (ci->frame_top > co->vs.top) {
            co->vs.top = ci->frame_top;
            if (ci->frame_top > co->vs.dead_wm)
                co->vs.dead_wm = ci->frame_top;
        }
        return PRE_PY_FRAME;
    }
    // P0 抬升契约：帧窗 [args_end, frame_top) 即刻清窗——默认值 thunk 嵌套 pyl_call（含 gc_check 安全点）发生在
    // bind_args 尾清之前，未写区曾以旧帧残留充当活根
    stack_raise_top(co, ci->frame_top, func_idx + 1 + nargs);
    bind_args_impl(vm, func_idx, fn, nargs, kw, kwpairs, nkwp, kw_roots_wm);
    return PRE_PY_FRAME;
}

int push_pyframe(VM &vm, uint32_t func_idx, Function *fn, uint32_t nargs, Handle<Dict> kw, bool init_ret) {
    return push_pyframe_impl(vm, func_idx, fn, nargs, kw, nullptr, 0, init_ret);
}
int push_pyframe_kwvec(VM &vm, uint32_t func_idx, Function *fn, uint32_t nargs, const Value *kwpairs, uint32_t nkwp,
                       bool init_ret) {
    return push_pyframe_impl(vm, func_idx, fn, nargs, Handle<Dict>(), kwpairs, nkwp, init_ret);
}
int push_pyframe_kwroots(VM &vm, uint32_t func_idx, Function *fn, uint32_t nargs, uint32_t kw_roots_wm, uint32_t nkwp,
                         bool init_ret) {
    return push_pyframe_impl(vm, func_idx, fn, nargs, Handle<Dict>(), nullptr, nkwp, init_ret, kw_roots_wm);
}

// bytes/bytearray 共体
int precall(VM &vm, uint32_t func_idx, uint32_t nargs, Handle<Dict> kw, uint32_t hops) {
    if (hops > 1000)
        pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded while calling a Python object");
    CallDepthGuard call_depth_guard(vm, "precall");
    ReentryGuard reentry_guard(vm, "precall", false);
    Coroutine *co = vm.co;
    stack_grow(vm, co, func_idx + nargs + 2 + 64);
    // 参数区必须计入 stack_top
    stack_raise_top(co, func_idx + nargs + 2, func_idx + 1 + nargs);
    Value f = co->vs.slots[func_idx];
    if (f == VAL_UNDEF)
        pyl_error(vm, EXC_NAME, "local variable referenced before assignment");
    if (!v_is_ptr(f))
        pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
    GCObject *o = v_ptr(f);
    switch (o->tt) {
    case T_WEAKREF: {
        co->vs.slots[func_idx] = ((WeakRef *)o)->referent;
        return PRE_NATIVE_DONE;
    }
    case T_NATIVE: {
        // native 调用边界 = RootScope 边界：fn 内为了跨 pyl_call 挂的临时根在返回时全部释放；
        // 返回值先写入扫描栈槽（co->vs.slots[func_idx]）再收口，因此不会悬空。
        uint32_t roots0 = co->roots_n;
        Value r;
        if (__builtin_expect(vm.mon != nullptr && vm.mon->profile_c_active != 0, 0)) {
            Proto *cp = vm.co->ci->proto;
            uint32_t coff = 0;
            if (cp && cp->code && vm.co->ci->saved_pc > cp->code)
                coff = (uint32_t)(vm.co->ci->saved_pc - cp->code) - 1;
            r = mon_native_call(vm, (Native *)o, func_idx + 1, (int)nargs, kw, f, cp, coff);
        } else {
            r = pyl_native_fast_invoke(vm, (Native *)o, func_idx + 1, (int)nargs, kw);
        }
        co->vs.slots[func_idx] = r;
        co->roots_n = roots0;
        return PRE_NATIVE_DONE;
    }
    case T_LRU: {
        uint32_t roots0 = co->roots_n;
        Value r = lru_call(vm, func_idx, (int)nargs, kw);
        co->vs.slots[func_idx] = r;
        co->roots_n = roots0;
        return PRE_NATIVE_DONE;
    }
    case T_PARTIAL: {
        Partial *pt = (Partial *)o;
        Value fn = pt->fn;
        Value args = pt->args;
        Value bkw = pt->kw;
        uint32_t nbound =
            (v_is_ptr(args) && v_ptr(args)->tt == T_TUPLE) ? ((Tuple *)v_ptr(args))->len : 0;
        bool has_call_kw = kw && kw->elive;
        bool has_bound_kw = v_is_ptr(bkw) && v_ptr(bkw)->tt == T_DICT && ((Dict *)v_ptr(bkw))->elive;
        Root<Value> pfn(vm, fn);
        Root<Value> pargs(vm, args);
        Root<Value> pbkw(vm, bkw);
        Handle<Dict> outkw = kw;
        Root<Dict> merged(vm, VAL_NONE);
        if (has_bound_kw || has_call_kw) {
            merged.set(v_ptrv(pyl_new_dict(vm)));
            Root<Value> pk(vm, VAL_NONE), pv(vm, VAL_NONE); // 两个循环复用根槽
            if (has_bound_kw) {
                for (uint32_t i = 0;; i++) {
                    Dict *kd = (Dict *)v_ptr(pbkw.get());
                    if (!kd->entries || i >= kd->esize)
                        break;
                    if (kd->entries[i].k == VAL_UNDEF)
                        continue;
                    Value k = kd->entries[i].k, v = kd->entries[i].v;
                    pk.rebind(k);
                    pv.rebind(v);
                    dict_set(vm, ::pyl::root_arg(vm, merged), pk.get(), pv.get());
                }
            }
            if (has_call_kw) {
                for (uint32_t i = 0; i < kw->esize; i++) {
                    Value k, v;
                    {
                        NoGCGuard ng(vm);
                        Dict *kwc = kw.raw(ng);
                        k = kwc->entries[i].k;
                        v = kwc->entries[i].v;
                    }
                    if (k == VAL_UNDEF)
                        continue;
                    pk.rebind(k);
                    pv.rebind(v);
                    dict_set(vm, ::pyl::root_arg(vm, merged), pk.get(), pv.get());
                }
            }
            outkw = merged.handle();
        }
        stack_grow(vm, co, func_idx + 1 + nbound + nargs + 64);
        stack_raise_top(co, func_idx + nbound + nargs + 2, func_idx + 1 + nbound + nargs);
        if (nbound) {
            memmove(co->vs.slots + func_idx + 1 + nbound, co->vs.slots + func_idx + 1, nargs * sizeof(Value));
            Tuple *t = (Tuple *)v_ptr(pargs.get());
            for (uint32_t i = 0; i < nbound; i++)
                co->vs.slots[func_idx + 1 + i] = t->items[i];
        }
        co->vs.slots[func_idx] = pfn.get();
        uint32_t total = nargs + nbound;
        Value target = co->vs.slots[func_idx];
        if (v_is_ptr(target) && v_ptr(target)->tt == T_FUNCTION &&
            !(((Function *)v_ptr(target))->p->flags & PF_GENERATOR))
            return push_pyframe(vm, func_idx, (Function *)v_ptr(target), total, outkw);
        return precall(vm, func_idx, total, outkw, hops + 1);
    }
    case T_BOUND: {
        Bound *b = (Bound *)o;
        if (b->h.flags & mm::OBJ_FLAG_CMPKEY)
            pyl_error(vm, EXC_TYPE, "'KeyWrapper' object is not callable");
        memmove(vm.co->vs.slots + func_idx + 2, vm.co->vs.slots + func_idx + 1, nargs * sizeof(Value));
        vm.co->vs.slots[func_idx + 1] = b->self;
        vm.co->vs.slots[func_idx] = b->func;
        // 绑定原生方法的快路（list.append / dict.get / deque.append 等）：免二次 precall 递归
        if (!(kw && kw->elive) && v_is_ptr(b->func) && v_ptr(b->func)->tt == T_NATIVE &&
            vm_try_native_fast(vm, (Native *)v_ptr(b->func), func_idx, 1, nargs + 1))
            return PRE_NATIVE_DONE;
        if (v_is_ptr(b->func) && v_ptr(b->func)->tt == T_FUNCTION &&
            !(((Function *)v_ptr(b->func))->p->flags & PF_GENERATOR))
            return push_pyframe(vm, func_idx, (Function *)v_ptr(b->func), nargs + 1, kw);
        return precall(vm, func_idx, nargs + 1, kw, hops + 1);
    }
    case T_FUNCTION: {
        Function *fn = (Function *)o;
        if (fn->p->flags & PF_GENERATOR) { // 生成器：创建即挂起，不执行
            if (nargs <= 12) {
                // 小参/零参生成器：实参直接写入协程初始 16 槽栈，免分配临时 List 对象
                Coroutine *g = pyl_new_coroutine_tmp(vm, f, Handle<List>());
                g->asyncgen = (fn->p->flags & PF_ASYNCGEN) ? 1 : 0;
                g->stackless = 1;
                g->gen_nargs = (uint16_t)nargs;
                for (uint32_t i = 0; i < nargs; i++) {
                    Value av = co->vs.slots[func_idx + 1 + i];
                    g->vs.slots[1 + i] = av;
                    gc_barrier(vm, (GCObject *)g, av);
                }
                uint32_t top_need = 1 + nargs;
                if (kw) {
                    g->vs.slots[1 + nargs] = kw.value();
                    gc_barrier(vm, (GCObject *)g, kw.value());
                    top_need = 2 + nargs;
                }
                if (top_need > g->vs.top)
                    stack_raise_top(g, top_need, top_need);
                co->vs.slots[func_idx] = v_ptrv(g);
                gc_safepoint_blocked(vm);
                return PRE_NATIVE_DONE;
            }
            // 以下 la / g 建出即写回栈槽（g 引用 la），其间只有分配——不入根（_tmp）
            List *la = pyl_new_list_tmp(vm);
            // la 到被 g->gen_args 接住之前只有 push/pyl_new_coroutine_tmp 的分配——不是 GC 点
            for (uint32_t i = 0; i < nargs; i++)
                list_push(vm, la, co->vs.slots[func_idx + 1 + i]);
            Coroutine *g = pyl_new_coroutine_tmp(vm, f, ::pyl::root_arg<List>(vm, la));
            g->asyncgen = (fn->p->flags & PF_ASYNCGEN) ? 1 : 0;
            g->stackless = 1; // 普通生成器/async 协程：无 FiberContext 快速路径
            if (kw) {
                // 首帧 bind_args 消费——曾整体丢掉致 await a2(1, y=2) 的 y 落默认参
                stack_grow(vm, g, la->size + 3);
                // P0：初栈/扩容段已 nil 填充（pyl_new_coroutine_tmp/stack_grow），占位区[0..size] 不再是未初始化
                // malloc——纯抬升即可
                g->vs.slots[1 + la->size] = kw.value();
                gc_barrier(vm, (GCObject *)g, kw.value());
                stack_raise_top(g, 2 + la->size, 2 + la->size);
            }
            co->vs.slots[func_idx] = v_ptrv(g);
            gc_safepoint_blocked(vm); // 调用点是显式 safepoint（生成器创建/类型构造）
            return PRE_NATIVE_DONE;
        }
        return push_pyframe(vm, func_idx, fn, nargs, kw);
    }
    case T_WRAPPER: {
        Wrapper *w = (Wrapper *)o;
        if (w->kind == W_STATICMETHOD) { // staticmethod 可自调（3.10+）：解包原函数
            co->vs.slots[func_idx] = w->a;
            return precall(vm, func_idx, nargs, kw, hops + 1);
        }
        if (w->kind == W_CLASSMETHOD) // CPython 同：classmethod 对象不可自调（须经属性访问绑定）
            pyl_error(vm, EXC_TYPE, "'classmethod' object is not callable");
        pyl_error(vm, EXC_TYPE, "'property' object is not callable");
    }
    case T_TYPE: {
        Type *t = (Type *)o;
        bool skip_meta_call = vm.meta_call_skip == f;
        vm.meta_call_skip = VAL_UNDEF;
        if (t->prim_kind != 0xFF) {
            uint32_t roots0 = co->roots_n;
            Value pr = prim_type_call(vm, t, func_idx + 1, (int)nargs, kw);
            co->vs.slots[func_idx] = pr;
            co->roots_n = roots0;
            return PRE_NATIVE_DONE;
        }
        Type *mt = t->meta ? t->meta : vm.prim_types[PK_TYPE];
        if (mt != vm.prim_types[PK_TYPE] && !skip_meta_call) {
            Value cf = VAL_UNDEF;
            Type *definer = nullptr;
            for (uint32_t i = 0; i < mt->nmro; i++) {
                if (mt->mro[i]->dict &&
                    dict_get_str_internal(vm, ::pyl::root_arg(vm, mt->mro[i]->dict), pyl_rstr(vm, RID_CALL), &cf)) {
                    definer = mt->mro[i];
                    break;
                }
            }
            if (cf != VAL_UNDEF && v_is_ptr(cf) && definer != vm.prim_types[PK_TYPE] && definer != vm.object_type) {
                uint8_t cft = v_ptr(cf)->tt;
                if (cft == T_WRAPPER) {
                    Wrapper *w = (Wrapper *)v_ptr(cf);
                    if (w->kind == W_STATICMETHOD) {
                        co->vs.slots[func_idx] = w->a;
                        return precall(vm, func_idx, nargs, kw, hops + 1);
                    }
                    if (w->kind == W_CLASSMETHOD) {
                        memmove(vm.co->vs.slots + func_idx + 2, vm.co->vs.slots + func_idx + 1, nargs * sizeof(Value));
                        vm.co->vs.slots[func_idx + 1] = v_ptrv(mt);
                        vm.co->vs.slots[func_idx] = w->a;
                        return precall(vm, func_idx, nargs + 1, kw, hops + 1);
                    }
                    if (w->kind == W_PROPERTY) {
                        if (w->a == VAL_NONE)
                            pyl_error(vm, EXC_ATTRIBUTE, "property '__call__' of '%s' object has no getter",
                                      t->name ? t->name->data : "type");
                        Value tv = v_ptrv(t);
                        Value resolved = pyl_call(vm, w->a, &tv, 1);
                        co->vs.slots[func_idx] = resolved;
                        return precall(vm, func_idx, nargs, kw, hops + 1);
                    }
                }
                if (cft == T_FUNCTION) {
                    memmove(vm.co->vs.slots + func_idx + 2, vm.co->vs.slots + func_idx + 1, nargs * sizeof(Value));
                    vm.co->vs.slots[func_idx + 1] = v_ptrv(t);
                    vm.co->vs.slots[func_idx] = cf;
                    return precall(vm, func_idx, nargs + 1, kw, hops + 1);
                }
                if (cft == T_TYPE || cft == T_NATIVE || cft == T_BOUND || cft == T_INSTANCE) {
                    co->vs.slots[func_idx] = cf;
                    return precall(vm, func_idx, nargs, kw, hops + 1);
                }
            }
        }
        // 元类（class M(type)）
        if (type_is_meta(vm, t)) {
            co->vs.slots[func_idx] = pyl_create_class_as(vm, v_ptrv(t), func_idx + 1, (int)nargs, kw);
            return PRE_NATIVE_DONE;
        }
        // UAF 修复：下方 stack[func_idx]=instv 会摘除 Type 的唯一栈根（表达式形态 type('X',,{}) 直调时 callee
        // 槽即全部引用）
        // nopin: in 经 instv = v_ptrv(in) 写入 co->vs.slots[func_idx]（栈槽即根），其间没有 GC 点
        Root<Value> pt(vm, v_ptrv(t)); // 同一 pin 槽（top=func_idx+nargs+2），守卫形态
        Value instv;
        if (t->vm_flags & TF_HAS_NEW) {
            // 用户自定义了 __new__（隐式静态方法，建类时已包成 staticmethod）：以 (cls, *args, **kwds)调用。
            Value newf = type_find_attr(vm, t, pyl_rstr(vm, RID_NEW));
            if (v_is_ptr(newf) && v_ptr(newf)->tt == T_WRAPPER)
                newf = ((Wrapper *)v_ptr(newf))->a;
            stack_grow(vm, co, func_idx + nargs + 3);
            for (uint32_t i = nargs; i >= 1; i--)
                co->vs.slots[func_idx + 1 + i] = co->vs.slots[func_idx + i]; // 实参右移一位，最高写到 func_idx+nargs+1
            co->vs.slots[func_idx + 1] = v_ptrv(t);
            Value obj = kw ? pyl_call_kw(vm, newf, co->vs.slots + func_idx + 1, nargs + 1, kw)
                           : pyl_call(vm, newf, co->vs.slots + func_idx + 1, nargs + 1);
            co->vs.slots[func_idx] = obj;
            bool is_inst = false;
            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
                Type *ot = ((Instance *)v_ptr(obj))->type;
                for (uint32_t i = 0; i < ot->nmro && !is_inst; i++)
                    is_inst = ot->mro[i] == t;
            }
            if (!is_inst) {
                gc_safepoint_blocked(vm);
                return PRE_NATIVE_DONE;
            }
            // 实参移回原位（func_idx+1..func_idx+nargs）：下方 __init__ 的移位逻辑按原布局取实参
            for (uint32_t i = 1; i <= nargs; i++)
                co->vs.slots[func_idx + i] = co->vs.slots[func_idx + 1 + i];
            instv = obj;
        } else {
            Instance *in = (Instance *)gc_alloc_tmp(vm, T_INSTANCE, sizeof(Instance));
            in->type = t;
            gc_note_instance_finalizable(vm, (GCObject *)in);
            // 实例可能以 OLD 出生（GCS_SWEEP/禁搬窗）而类仍是幼年非搬 Type：补 OLD→幼年屏障
            gc_barrier(vm, (GCObject *)in, v_ptrv(t));
            in->attrs_version = 0;
            in->attrs = nullptr;
            instv = v_ptrv(in);
            co->vs.slots[func_idx] = instv;
        }
        Type *inst_t = ((Instance *)v_ptr(instv))->type;
        Value init = type_find_attr(vm, inst_t, pyl_rstr(vm, RID_INIT));
        instv = co->vs.slots[func_idx];
        Type *cls = (Type *)v_ptr(pt.get()); // 重入后从 Root 槽重取（Type 非搬运，防御性）
        // 内置/默认异常构造快路：继承 BaseException.__init__ 且无自定义 __setattr__/args 属性时，
        // 直接把 args 元组写入 shape 槽，免压 Python __init__ 帧执行 self.args = args。
        if (init == vm.exc_default_init && vm.exc_default_init != VAL_UNDEF && !(cls->vm_flags & TF_HAS_NEW) &&
            !pyl_type_has_custom_setattr(vm, inst_t) && !(kw && kw->elive) &&
            type_find_attr(vm, inst_t, pyl_rstr(vm, RID_ARGS)) == VAL_UNDEF) {
            instv = co->vs.slots[func_idx];
            bool is_exc = false;
            for (uint32_t mi = 0; mi < inst_t->nmro; mi++)
                if (inst_t->mro[mi] == vm.exc_types[EXC_BASE]) {
                    is_exc = true;
                    break;
                }
            if (is_exc) {
                Value atv = v_ptrv(pyl_new_tuple(vm, nargs ? co->vs.slots + func_idx + 1 : nullptr, nargs));
                pyl_exc_set_args(vm, instv, atv);
                gc_safepoint_blocked(vm);
                return PRE_NATIVE_DONE;
            }
        }
        if (init != VAL_UNDEF) {
            instv = co->vs.slots[func_idx];
            // __init__(self, ...)：实例作为首参
            stack_grow(vm, co, func_idx + nargs + 3);
            for (uint32_t i = nargs; i >= 1; i--)
                co->vs.slots[func_idx + 1 + i] = co->vs.slots[func_idx + i];
            co->vs.slots[func_idx + 1] = instv;
            // 原地压 __init__ 帧（免嵌套 pylV_execute 落点）：仅纯脚本函数且非生成器。
            // 布局与普通调用一致：callee 槽=__init__、+1=self、+2..=实参；新帧打 CI_INIT_RET，
            // OP_RETURN 以 base[0]（self）替换返回值。生成器/原生/绑定等罕见形态仍走 pyl_call。
            if (v_is_ptr(init) && v_ptr(init)->tt == T_FUNCTION &&
                !(((Function *)v_ptr(init))->p->flags & PF_GENERATOR)) {
                co->vs.slots[func_idx] = init; // callee 槽换成 __init__（类由 Root<Value>/实例 type 持有）
                if (push_pyframe(vm, func_idx, (Function *)v_ptr(init), nargs + 1, kw, true) == PRE_PY_FRAME) {
                    return PRE_PY_FRAME; // 解释器循环直接续跑 __init__ 帧（CI_INIT_RET/self 已由 push 设置）
                }
            }
            Value iret;
            // 与解释器 CI_INIT_RET 收尾同语义：__init__ 返回非 None 必须 TypeError（CPython 同）。
            if (kw)
                iret = pyl_call_kw(vm, init, co->vs.slots + func_idx + 1, nargs + 1, kw);
            else
                iret = pyl_call(vm, init, co->vs.slots + func_idx + 1, nargs + 1);
            if (iret != VAL_NONE) {
                // cls 由 Root<Value> 钉住（非搬运），名称指针在 pyl_error 的 vsnprintf 阶段即被消费
                pyl_error(vm, EXC_TYPE, "%s() should return None, not '%s'", cls->name ? cls->name->data : "?", // nonmoving
                          pyl_type_name(vm, iret));
            }
        } else if ((nargs > 0 || (kw && kw->elive)) && !(cls->vm_flags & TF_HAS_NEW)) {
            // CPython object.__init__ 同型：__new__ 与 __init__ 都没覆盖时多余实参才报错
            pyl_error(vm, EXC_TYPE, "%s() takes no arguments", cls->name ? cls->name->data : "type");
        }
        gc_safepoint_blocked(vm);
        return PRE_NATIVE_DONE;
    }
    case T_INSTANCE: {
        Instance *in = (Instance *)o;
        Value c = type_find_attr(vm, in->type, pyl_rstr(vm, RID_CALL));
        if (c == VAL_UNDEF) {
            f = co->vs.slots[func_idx];
            pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
        }
        Value self = co->vs.slots[func_idx];
        in = (Instance *)v_ptr(self);
        if (v_is_ptr(c)) {
            uint8_t ctt = v_ptr(c)->tt;
            if (ctt == T_WRAPPER) {
                Wrapper *w = (Wrapper *)v_ptr(c);
                if (w->kind == W_STATICMETHOD) {
                    co->vs.slots[func_idx] = w->a;
                    return precall(vm, func_idx, nargs, kw, hops + 1);
                }
                if (w->kind == W_CLASSMETHOD) {
                    co->vs.slots[func_idx] = w->a;
                    for (uint32_t i = nargs; i >= 1; i--)
                        co->vs.slots[func_idx + 1 + i] = co->vs.slots[func_idx + i];
                    co->vs.slots[func_idx + 1] = v_ptrv(in->type);
                    return precall(vm, func_idx, nargs + 1, kw, hops + 1);
                }
                if (w->kind == W_PROPERTY) {
                    if (w->a == VAL_NONE)
                        pyl_error(vm, EXC_ATTRIBUTE, "property '__call__' of '%s' object has no getter",
                                  in->type->name ? in->type->name->data : "object");
                    Value resolved = pyl_call(vm, w->a, &self, 1);
                    co->vs.slots[func_idx] = resolved;
                    return precall(vm, func_idx, nargs, kw, hops + 1);
                }
            } else if (ctt == T_FUNCTION || ctt == T_LRU) {
                co->vs.slots[func_idx] = c;
                for (uint32_t i = nargs; i >= 1; i--)
                    co->vs.slots[func_idx + 1 + i] = co->vs.slots[func_idx + i];
                co->vs.slots[func_idx + 1] = self;
                return precall(vm, func_idx, nargs + 1, kw, hops + 1);
            } else {
                Root<Value> pc(vm, c);
                if (pyl_descr_kind(vm, pc.get()) & TF_HAS_GET) {
                    Value cur_c = pc.get();
                    Value cur_self = co->vs.slots[func_idx];
                    Type *ct = v_ptr(cur_c)->tt == T_INSTANCE ? ((Instance *)v_ptr(cur_c))->type : nullptr;
                    Value gfn = ct ? type_find_attr(vm, ct, pyl_str_c(vm, "__get__")) : VAL_UNDEF;
                    if (gfn != VAL_UNDEF) {
                        cur_c = pc.get();
                        cur_self = co->vs.slots[func_idx];
                        Value owner = v_ptrv(((Instance *)v_ptr(cur_self))->type);
                        Value resolved = VAL_NONE;
                        if (v_is_ptr(gfn) && v_ptr(gfn)->tt == T_WRAPPER) {
                            Wrapper *gw = (Wrapper *)v_ptr(gfn);
                            if (gw->kind == W_STATICMETHOD) {
                                Value sargs[2] = {cur_self, owner};
                                resolved = pyl_call(vm, gw->a, sargs, 2);
                            } else if (gw->kind == W_CLASSMETHOD) {
                                Value cargs[3] = {v_ptrv(ct), cur_self, owner};
                                resolved = pyl_call(vm, gw->a, cargs, 3);
                            } else {
                                Value gargs[3] = {cur_c, cur_self, owner};
                                resolved = pyl_call(vm, gfn, gargs, 3);
                            }
                        } else {
                            Value gargs[3] = {cur_c, cur_self, owner};
                            resolved = pyl_call(vm, gfn, gargs, 3);
                        }
                        co->vs.slots[func_idx] = resolved;
                        return precall(vm, func_idx, nargs, kw, hops + 1);
                    }
                }
                c = pc.get();
            }
        }
        co->vs.slots[func_idx] = c;
        return precall(vm, func_idx, nargs, kw, hops + 1);
    }
    case T_PLUGIN: {
        // v5：插件对象 __call__ 钩子。宿主设置 ext 帧上下文供 api->arg/nargs/kwarg；
        // 钩子内经 raise_exception 抛错 → 本地落点恢复上下文后重抛。
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, call) || !hk->call)
            pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
        uint32_t roots0 = co->roots_n;
        Value pr = pyl_ext_plugin_call(vm, po, func_idx + 1, (int)nargs, kw);
        co->vs.slots[func_idx] = pr;
        co->roots_n = roots0;
        return PRE_NATIVE_DONE;
    }
    default:
        pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
    }
}

// 异常逃出 execute 时，把本轮内联 resume 打开的生成器逐层关闭并切回入口协程。
// 只关闭停在 stop_top 之上的层：stop_top 及以下属于外层 execute，由外层帧回溯处理。
// ---- 通用调用入口 ----
// 精确根：pyl_call_kw 的返回值在返回后【不再被 VM 保活】。调用方若要在下一个 safepoint
// 之后继续使用，必须写入扫描区或 RootScope。native call 边界由 precall 的 RootScope 收口。
Value pyl_call(VM &vm, Value f, Value *args, uint32_t nargs) {
#ifdef PYLUA_APICHECK
    gc_apicheck_note_caller(__builtin_return_address(0)); // 诊断：pyl_call 的调用点
#endif
    PYL_APICHECK_VALUE(vm, f, "pyl_call.f");
    return pyl_call_kw(vm, f, args, nargs, Handle<Dict>());
}

// 调用状态内核（不抛 Python 错误）：0=成功 out=返回值；1=错误 out=异常值（vm.err 同步）。
// 仅 wrap 真正的 C++ PylThrown（precall/bind_args 等边界错误）为状态；普通脚本错误由
// pylV_execute 以 err_pending 返回，避免 pyl_call_kw→pyl_pcall 的二次 throw/catch。
int pyl_call_status(VM &vm, Value f, Value *args, uint32_t nargs, Handle<Dict> kw, Value *out) {
    PYL_APICHECK_VALUE(vm, f, "pyl_call_kw.f");
    CallDepthGuard call_depth_guard(vm, "pyl_call_kw");
    ReentryGuard reentry_guard(vm, "pyl_call_kw", false);
    Coroutine *co = vm.co;
    uint32_t top = co->vs.top;
    uint32_t roots0 = co->roots_n;
    // 「传不钉」契约：从进入本函数到下方 stack_raise_top 之间不得有任何重入（脚本执行/GC）——f
    // 与全部实参在那之后才成根。
#ifdef PYLUA_APICHECK
    uint32_t reentry_seq0 = vm.reentry_seq;
#endif
    // ⚠️-5 修复：实参可别名本协程栈内区间（precall T_TYPE/ TAILCALL 传 co->vs.slots+fi+1）
    Value *old_blk = (args && args >= co->vs.slots && args + nargs <= co->vs.slots + co->vs.size) ? co->vs.slots : nullptr;
    stack_grow(vm, co, top + nargs + 2 + 64);
    if (old_blk)
        args += (co->vs.slots - old_blk);
    co->vs.slots[top] = f;
    for (uint32_t i = 0; i < nargs; i++)
        co->vs.slots[top + 1 + i] = args[i];
    stack_raise_top(co, top + 1 + nargs, top + 1 + nargs);
    gc_assert_allowed(vm, "pyl_call_kw"); // 实参已成根后才能进入可 GC 调用
#ifdef PYLUA_APICHECK
    if (vm.reentry_seq != reentry_seq0) { // 传不钉契约：实参成根之前不得有任何重入
        fprintf(stderr, "[apicheck] pyl_call_kw: 实参成根之前发生重入（违反传不钉契约）\n");
        abort();
    }
#endif
    Frame *entry = co->ci;
    Value r = VAL_NONE;
    try {
        NativeDepthGuard native_guard(vm);
        // 纯脚本定参无 kw 快路：pyl_call_status 入口已做 CallDepthGuard/ReentryGuard，
        // 直接 push_pyframe 免 precall 二次守卫/分派（property/dunder/C 回调热路径）。
        bool simple_script = false;
        Function *sfn = nullptr;
        if (!(kw && kw->elive) && vm.mon_any == 0) {
            Value fv = co->vs.slots[top];
            if (v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION) {
                Function *f0 = (Function *)v_ptr(fv);
                Proto *p0 = f0->p;
                if (!(p0->flags & PF_GENERATOR) && nargs == p0->numparams && !p0->is_vararg && !p0->has_kwargs &&
                    p0->nkwonly == 0) {
                    simple_script = true;
                    sfn = f0;
                }
            }
        }
        int pr = simple_script ? push_pyframe(vm, top, sfn, nargs, Handle<Dict>())
                               : precall(vm, top, nargs, kw);
        if (pr == PRE_PY_FRAME) {
            // pylV_execute 正常路径把 PylThrown 收口为返回值；只有回溯诊断等极端路径会再抛。
            // 计数由 RAII 在异常路径也回退，否则 native/exec 深度永久漂移。
            ExecDepthGuard exec_guard(vm);
            ExecOutcome ex = pylV_execute(vm, co->ci->proto->code, entry);
            if (ex.yielded) { // 非生成器帧路径不应 yield；防御性按错误处理
                if (!vm.err_pending) {
                    vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE;
                    vm.err_pending = 1;
                }
            }
            r = ex.val;
        } else {
            r = co->vs.slots[top];
        }
        // 脚本帧的 RETURN 把返回值暂居在 *done->func
        if (co->vs.top == top)
            co->vs.slots[top] = VAL_NONE;
        stack_shrink_top(co, top);
    } catch (const PylThrown &) {
        if (vm.co == co) {
            while (co->ci && co->ci != entry) {
                Frame *bad = co->ci;
                if (vm.mon_frames)
                    mon_frame_pop_dead(vm, bad);
                close_upvals_from(vm, bad->base);
                co->ci = bad->prev;
                if (co->active_frames)
                    co->active_frames--;
                if (co->ci)
                    co->ci->next = nullptr;
                ci_free(vm, bad);
            }
            if (co->vs.top > top)
                stack_shrink_top(co, top);
        }
        co->roots_n = roots0;
        *out = vm.err;
        return 1;
    }
    if (vm.err_pending) {
        *out = vm.err;
        return 1;
    }
    *out = r;
    return 0;
}

Value pyl_call_kw(VM &vm, Value f, Value *args, uint32_t nargs, Handle<Dict> kw) {
    Value r = VAL_NONE;
    if (pyl_call_status(vm, f, args, nargs, kw, &r) != 0) {
        pyl_prepare_throw(vm, vm.err);
        throw PylThrown{};
    }
    return r;
}

// 落点收口：catch 到 PylThrown 后调本函数恢复 VM 状态
__attribute__((noinline)) void pyl_land_recover(VM &vm, Coroutine *entry_co, Frame *entry_ci, uint32_t entry_top,
                                                uint32_t entry_roots_n, uint32_t pause_depth0, uint32_t addr_root_n0) {
    (void)pause_depth0;
    // Root<Value> 先收口：被异常展开抛弃的帧里的 &局部 已失效，必须在任何可能再跑 GC/用户
    // 代码之前摘链（已退栈帧的节点随析构摘除，这里按水位兜底清理落点帧遗留节点）。
    if (vm.gc.heap)
        vm.gc.heap->errors().clear();
    // 注意：不能在这里按 abi_temp_floor 截断。pyl_land_recover 的落点可能在外层插件帧内部
    // （如 f_parse 内的 pcall_native），截断会把外层仍存活的临时句柄作废。各自帧在正常返回
    // 时释放；异常抛弃的帧由最外层插件入口/宿主 pcall 收口。
    // P0/H-12：不在此清空 vm.ext_self——被捕获的引擎内部 pyl_pcall（钩子/描述符/排序回调）
    // 不应破坏外层插件帧的 self 上下文；真正抛弃插件帧时由 ext_trampoline/pyl_ext_plugin_call
    // 的 catch 恢复各自保存的 save_self。
    if (vm.co == entry_co) { // 防御：协程切换病理下不动（resume 侧自管）
        pyl_addr_root_land(vm, addr_root_n0);
        Coroutine *co = vm.co;
        co->roots_n = entry_roots_n;                           // 精确根：被抛弃帧里的 RootScope 全部作废
        while (co->ci != entry_ci && co->ci != frame_stack_base(co->fs)) { // 弹全部半压帧（unwind 同型）
            Frame *bad = co->ci;
            if (vm.mon_frames)
                mon_frame_pop(vm, bad); // nogc: 仅 dict 查找/删除，不执行脚本、不入根
            close_upvals_from(vm, bad->base);
            co->ci = bad->prev;
            if (co->active_frames)
                co->active_frames--;
            co->ci->next = nullptr;
            ci_free(vm, bad);
        }
        stack_shrink_top(co, entry_top);
    }
}

// pcall 落点恢复（pyl_pcall / pyl_pcall_native 共用）：catch 到 PylThrown 后调本函数。
__attribute__((noinline)) static int pcall_land(VM &vm, Coroutine *entry_co, Frame *entry_ci, uint32_t entry_top,
                                                uint32_t entry_roots_n, Value *out, uint32_t pause_depth0,
                                                uint32_t addr_root_n0) {
    pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_depth0, addr_root_n0);
    *out = vm.err;
    vm_clear_err_pending(vm); // 错误已被本层消费，防止残留污染后续调用
    pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall");
    return 1;
}

int pyl_pcall(VM &vm, Value f, Value *args, uint32_t nargs, Value *out) {
    CallDepthGuard call_depth_guard(vm, "pyl_pcall");
    ReentryGuard reentry_guard(vm, "pyl_pcall", false);
    gc_assert_allowed(vm, "pyl_pcall");
    PYL_APICHECK_VALUE(vm, f, "pyl_pcall.f");
    // F1快照：precall/push_pyframe 的 bind_args 抛错窗（缺参/坏 kw/默认值 thunk）未经 execute unwind 直接落本帧
    Coroutine *volatile entry_co = vm.co;
    Frame *volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_depth0 = vm.pause_n; // 活动 GcPause 守卫深度
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    uint32_t volatile mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;
    try {
        Value r = VAL_NONE;
        if (pyl_call_status(vm, f, args, nargs, Handle<Dict>(), &r) != 0) {
            if (vm.mon)
                vm.mon->in_cb_mask = mon_cb0;
            return pcall_land(vm, entry_co, entry_ci, entry_top, entry_roots_n, out, pause_depth0, addr_root_n0);
        }
        *out = r;
    } catch (const PylThrown &) {
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        return pcall_land(vm, entry_co, entry_ci, entry_top, entry_roots_n, out, pause_depth0, addr_root_n0);
    } catch (...) {
        // 非 PylThrown（std::bad_alloc 等）：同一落点收口后原样上抛。
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_depth0, addr_root_n0);
        vm_clear_err_pending(vm);
        throw;
    }
    vm_clear_err_pending(vm);
    pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall");
    return 0;
}

// 原生保护调用：在 pyl_pcall 同款落点下运行一段原生序列 fn(vm, ud)
int pyl_pcall_native(VM &vm, void (*fn)(VM &, void *), void *ud, Value *out) {
    CallDepthGuard call_depth_guard(vm, "pyl_pcall_native");
    ReentryGuard reentry_guard(vm, "pyl_pcall_native", false);
    gc_assert_allowed(vm, "pyl_pcall_native");
    Coroutine *volatile entry_co = vm.co;
    Frame *volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_depth0 = vm.pause_n; // 活动 GcPause 守卫深度
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    uint32_t volatile mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;
    try {
        fn(vm, ud); // 精确根：fn 内的临时根由调用方 native 帧 / 宿主 RootScope 收口
        // 错误码版 raise：C 回调正常返回但置了 pending —— 必须在清 err_pending 之前转抛，
        // 否则错误被静默吞掉（ctypes 闭包封送、make_struct 构造段都走这条路径）。
        if (vm.err_pending)
            throw PylThrown{};
    } catch (const PylThrown &) {
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        return pcall_land(vm, entry_co, entry_ci, entry_top, entry_roots_n, out, pause_depth0, addr_root_n0);
    } catch (...) {
        // 同 pyl_pcall：非 PylThrown 也要收口后再抛（回收链路里的 fn 可能抛 bad_alloc）
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_depth0, addr_root_n0);
        vm_clear_err_pending(vm);
        throw;
    }
    vm_clear_err_pending(vm);
    pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall_native");
    return 0;
}

} // namespace pyl

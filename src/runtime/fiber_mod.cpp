// fiber_mod.cpp — 用户级 fiber 模块（阶段3/4 基础）
// 复用栈式 Coroutine/FiberContext：Fiber(fn,*args,**kw) 创建、resume/yield_/current/alive。

#include "stdlib_internal.h"

namespace pyl {

static Value nf_fiber(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "Fiber() missing target callable");
    Value fv = vm.co->stack[args_base];
    if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION))
        pyl_error(vm, EXC_TYPE, "Fiber target must be a Python function");
    Function *fn = (Function *)v_ptr(fv);
    List *la = pyl_new_list_tmp(vm);
    for (int i = 1; i < nargs; ++i)
        list_push(vm, la, vm.co->stack[args_base + i]);
    Coroutine *g = pyl_new_coroutine_tmp(vm, fv, ::pyl::root_arg<List>(vm, la));
    g->asyncgen = (fn->p->flags & PF_ASYNCGEN) ? 1 : 0;
    if (kw) {
        stack_ensure(vm, g, la->size + 3);
        g->stack[1 + la->size] = kw.value();
        stack_raise_top(g, 2 + la->size, 2 + la->size);
    }
    return v_ptrv(g);
}

static Value nf_resume(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->stack[args_base]) &&
                       v_ptr(vm.co->stack[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "resume() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->stack[args_base]);
    Value arg = nargs >= 2 ? vm.co->stack[args_base + 1] : VAL_NONE;
    bool err = false;
    Value r = pyl_resume(vm, co, arg, &err);
    if (err)
        pyl_throw(vm, r);
    return r;
}

static Value nf_yield(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Coroutine *co = vm.co;
    if (co == &vm.main_co || !co->prev || !co->fiber_ctx || !co->prev->fiber_ctx)
        pyl_error(vm, EXC_RUNTIME, "yield_ outside fiber");
    if (co->no_switch_depth > 0)
        pyl_error(vm, EXC_RUNTIME, "cannot switch during NoSwitchGuard");
    Value val = nargs >= 1 ? vm.co->stack[args_base] : VAL_NONE;
    Coroutine *caller = co->prev;
    co->yield_value = val;
    gc_barrier(vm, (GCObject *)co, val);
    co->err_flag = 0;
    co->status = CO_SUSPENDED;
    caller->status = CO_RUNNING;
    vm.co = caller;
    co->fiber_ctx->switch_to(*caller->fiber_ctx);
    vm.co = co;
    co->status = CO_RUNNING;
    return co->resume_arg;
}

static Value nf_current(VM &vm, uint32_t, int, Handle<Dict>) {
    if (!vm.co || vm.co == &vm.main_co)
        return VAL_NONE;
    return v_ptrv(vm.co);
}

static Value nf_alive(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->stack[args_base]) &&
                       v_ptr(vm.co->stack[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "alive() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->stack[args_base]);
    return co->status != CO_DEAD ? VAL_TRUE : VAL_FALSE;
}

static Value nf_enable_preempt(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->stack[args_base]) &&
                       v_ptr(vm.co->stack[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "_enable_preempt() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->stack[args_base]);
    uint32_t ticks = 1000;
    if (nargs >= 2) {
        int64_t v = 0;
        Value tv = vm.co->stack[args_base + 1];
        if (v_is_int(tv))
            v = v_int(tv);
        if (v > 0)
            ticks = (uint32_t)v;
    }
    co->green_mode = 1;
    co->green_due = 0;
    co->green_quantum = ticks;
    co->green_ticks = ticks;
    return VAL_NONE;
}

static Dict *ensure_fiber_locals(VM &vm) {
    Coroutine *co = vm.co;
    if (!co)
        return nullptr;
    if (!co->fiber_locals) {
        Dict *d = pyl_new_dict(vm);
        co->fiber_locals = d;
        gc_barrier(vm, (GCObject *)co, v_ptrv(d));
    }
    return co->fiber_locals;
}

static Value nf_local_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "fiber.local_set(key, value) requires 2 arguments");
    Dict *d = ensure_fiber_locals(vm);
    if (!d)
        pyl_error(vm, EXC_RUNTIME, "fiber.local_set: no current fiber");
    Root<Value> rk(RootLocalTag{}, vm, vm.co->stack[args_base]);
    Root<Value> rv(RootLocalTag{}, vm, vm.co->stack[args_base + 1]);
    Root<Dict> rd(vm, d);
    dict_set(vm, rd.handle(), rk.get(), rv.get());
    return VAL_NONE;
}

static Value nf_local_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.local_get(key[, default]) requires key");
    Coroutine *co = vm.co;
    Dict *d = co ? co->fiber_locals : nullptr;
    if (!d)
        return nargs >= 2 ? vm.co->stack[args_base + 1] : VAL_NONE;
    Root<Value> rk(RootLocalTag{}, vm, vm.co->stack[args_base]);
    Root<Dict> rd(vm, d);
    Value out = VAL_NONE;
    if (dict_get(vm, rd.handle(), rk.get(), &out))
        return out;
    return nargs >= 2 ? vm.co->stack[args_base + 1] : VAL_NONE;
}

static Value nf_local_delete(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.local_delete(key) requires key");
    Coroutine *co = vm.co;
    Dict *d = co ? co->fiber_locals : nullptr;
    if (!d)
        return VAL_FALSE;
    Root<Value> rk(RootLocalTag{}, vm, vm.co->stack[args_base]);
    Root<Dict> rd(vm, d);
    bool removed = dict_del(vm, rd.handle(), rk.get());
    if (vm.co && vm.co->fiber_locals != d) {
        // dict_del 可重入但不应替换 fiber_locals；防御式刷新
    }
    return removed ? VAL_TRUE : VAL_FALSE;
}

static Value nf_local_clear(VM &vm, uint32_t, int, Handle<Dict>) {
    if (vm.co)
        vm.co->fiber_locals = nullptr;
    return VAL_NONE;
}

void rt_register_fiber(VM &vm) {
    Module *m = stdlib_new_module(vm, "fiber");
    stdlib_mod_fn(vm, m, "Fiber", nf_fiber);
    stdlib_mod_fn(vm, m, "create", nf_fiber);
    stdlib_mod_fn(vm, m, "resume", nf_resume);
    stdlib_mod_fn(vm, m, "yield_", nf_yield);
    stdlib_mod_fn(vm, m, "suspend", nf_yield);
    stdlib_mod_fn(vm, m, "current", nf_current);
    stdlib_mod_fn(vm, m, "alive", nf_alive);
    stdlib_mod_fn(vm, m, "_enable_preempt", nf_enable_preempt);
    stdlib_mod_fn(vm, m, "local_set", nf_local_set);
    stdlib_mod_fn(vm, m, "local_get", nf_local_get);
    stdlib_mod_fn(vm, m, "local_delete", nf_local_delete);
    stdlib_mod_fn(vm, m, "local_clear", nf_local_clear);
    // getattr(fiber, 'yield') 形式（Python 语法不能直接写 fiber.yield）
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "yield", nf_yield);
}

} // namespace pyl

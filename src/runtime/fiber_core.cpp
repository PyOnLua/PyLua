// fiber_core.cpp — Fiber 基础原语、局部存储与模块注册
#include "fiber_internal.h"

namespace pyl {

void ensure_event_registered(VM &vm, Coroutine *co) {
    if (co && co->fiber_id == 0)
        pyl_event_register(vm, co);
}

Value nf_fiber(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "Fiber() missing target callable");
    Value fv = vm.co->vs.slots[args_base];
    if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION))
        pyl_error(vm, EXC_TYPE, "Fiber target must be a Python function");
    // Function 可搬：目标标志位在取指针的同一 GC 自由窗口内读完，此后不再保存裸 Function*。
    bool is_asyncgen = (((Function *)v_ptr(fv))->p->flags & PF_ASYNCGEN) != 0;
    RootScope scope(vm);
    RootScope::Slot fslot = scope.slot(fv);
    Root<List> rla(vm, pyl_new_list_tmp(vm));
    for (int i = 1; i < nargs; ++i)
        list_push(vm, rla, vm.co->vs.slots[args_base + i]);
    Coroutine *g = pyl_new_coroutine_tmp(vm, scope.get(fslot), rla.handle());
    ensure_event_registered(vm, g); // 用户 fiber/GreenThread 需稳定 fiber_id（事件/诊断/等待登记）
    g->asyncgen = is_asyncgen ? 1 : 0;
    if (kw) {
        NoGCGuard ng(vm); // 扩栈/写槽不产生 GC 点：窗口内从根槽重取参数列表现地址
        List *la = rla.raw(ng);
        uint32_t n = la->size;
        stack_ensure(vm, g, n + 3);
        g->vs.slots[1 + n] = kw.value();
        stack_raise_top(g, 2 + n, 2 + n);
    }
    return v_ptrv(g);
}

// 切出前置守卫（与 vm_exec.cpp 的 OP_YIELD 同口径）：原生函数经 pyl_call_status 回调脚本期间
// （native_depth 高于本恢复边界）不得切出当前 Fiber。挂起的原生帧仍持有地址锚根与按地址键控的
// 全局状态，而 pyl_resume 返回时会按水位摘除地址锚根——恢复者一侧一旦发生搬迁即悬垂。
// 必须在登记等待（rt->waits / WaitQueue / aio watch）之前调用：守卫抛错不得留下半登记状态。
void fiber_check_not_nested(VM &vm) {
    if (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
        pyl_error(vm, EXC_RUNTIME, "cannot yield across a native call boundary");
}

Value nf_resume(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "resume() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    Value arg = nargs >= 2 ? vm.co->vs.slots[args_base + 1] : VAL_NONE;
    bool err = false;
    Value r = pyl_resume(vm, co, arg, &err);
    if (err)
        pyl_throw(vm, r);
    return r;
}

inline Coroutine *enclosing_stackful_caller(Coroutine *caller) {
    while (caller && caller->stackless)
        caller = caller->prev;
    return caller;
}

Value nf_yield(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Coroutine *co = vm.co;
    Coroutine *caller = co ? co->prev : nullptr;
    Coroutine *caller_stackful = enclosing_stackful_caller(caller);
    if (co == &vm.main_co || !caller || !co->fiber_ctx || !caller_stackful || !caller_stackful->fiber_ctx)
        pyl_error(vm, EXC_RUNTIME, "yield_ outside fiber");
    if (co->no_switch_depth > 0)
        pyl_error(vm, EXC_RUNTIME, "cannot switch during NoSwitchGuard");
    fiber_check_not_nested(vm);
    Value val = nargs >= 1 ? vm.co->vs.slots[args_base] : VAL_NONE;
    co->yield_value = val;
    gc_barrier(vm, (GCObject *)co, val);
    if (vm.gc.heap)
        vm.gc.heap->note_old_finalizable((GCObject *)co);
    co->err_flag = 0;
    co->status = CO_SUSPENDED;
    caller->status = CO_RUNNING;
    vm.co = caller;
    co->fiber_ctx->switch_to(*caller_stackful->fiber_ctx, true);
    vm.co = co;
    co->status = CO_RUNNING;
    if (vm.err_pending)
        throw PylThrown{};
    return co->resume_arg;
}

Value nf_stackless(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "_stackless() expected Coroutine");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    return co->stackless ? VAL_TRUE : VAL_FALSE;
}

Value nf_current(VM &vm, uint32_t, int, Handle<Dict>) {
    if (!vm.co || vm.co == &vm.main_co)
        return VAL_NONE;
    return v_ptrv(vm.co);
}

Value nf_alive(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "alive() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    return co->status != CO_DEAD ? VAL_TRUE : VAL_FALSE;
}

Value nf_enable_preempt(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "_enable_preempt() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    uint32_t ticks = 1000;
    if (nargs >= 2) {
        int64_t v = 0;
        Value tv = vm.co->vs.slots[args_base + 1];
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

Value nf_defer(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.defer(callback) requires callback");
    Coroutine *co = vm.co;
    if (!co)
        pyl_error(vm, EXC_RUNTIME, "fiber.defer: no current fiber");
    Root<Value> rcb(vm, vm.co->vs.slots[args_base]);
    if (!co->fiber_cleanup) {
        List *l = pyl_new_list(vm);
        co->fiber_cleanup = l;
        gc_barrier(vm, (GCObject *)co, v_ptrv(l));
    }
    Root<List> rl(vm, co->fiber_cleanup);
    {
        NoGCGuard ng(vm);
        list_push(vm, rl.raw(ng), rcb.get());
    }
    return VAL_NONE;
}

Value nf_vm_state(VM &vm, uint32_t, int, Handle<Dict>) {
    static const char *names[] = {"Running", "Stopping", "Cancelling", "Draining", "Destroying", "Stopped"};
    uint8_t st = vm.shutdown_state;
    const char *n = st <= VMS_STOPPED ? names[st] : "?";
    return v_ptrv(pyl_str_c(vm, n));
}

Dict *ensure_fiber_locals(VM &vm) {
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

Value nf_local_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "fiber.local_set(key, value) requires 2 arguments");
    Dict *d = ensure_fiber_locals(vm);
    if (!d)
        pyl_error(vm, EXC_RUNTIME, "fiber.local_set: no current fiber");
    Value kv = vm.co->vs.slots[args_base];
    Value vv = vm.co->vs.slots[args_base + 1];
    Root<Value> rk(vm, kv);
    Root<Value> rv(vm, vv);
    Root<Dict> rd(vm, d);
    dict_set(vm, rd.handle(), rk.get(), rv.get());
    return VAL_NONE;
}

Value nf_local_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.local_get(key[, default]) requires key");
    Coroutine *co = vm.co;
    Dict *d = co ? co->fiber_locals : nullptr;
    if (!d)
        return nargs >= 2 ? vm.co->vs.slots[args_base + 1] : VAL_NONE;
    Value kv = vm.co->vs.slots[args_base];
    Root<Value> rk(vm, kv);
    Root<Dict> rd(vm, d);
    Value out = VAL_NONE;
    if (dict_get(vm, rd.handle(), rk.get(), &out))
        return out;
    return nargs >= 2 ? vm.co->vs.slots[args_base + 1] : VAL_NONE;
}

Value nf_local_delete(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.local_delete(key) requires key");
    Coroutine *co = vm.co;
    Dict *d = co ? co->fiber_locals : nullptr;
    if (!d)
        return VAL_FALSE;
    Value kv = vm.co->vs.slots[args_base];
    Root<Value> rk(vm, kv);
    Root<Dict> rd(vm, d);
    bool removed = dict_del(vm, rd.handle(), rk.get());
    return removed ? VAL_TRUE : VAL_FALSE;
}

Value nf_local_clear(VM &vm, uint32_t, int, Handle<Dict>) {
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
    stdlib_mod_fn(vm, m, "_stackless", nf_stackless);
    stdlib_mod_fn(vm, m, "_enable_preempt", nf_enable_preempt);
    stdlib_mod_fn(vm, m, "local_set", nf_local_set);
    stdlib_mod_fn(vm, m, "local_get", nf_local_get);
    stdlib_mod_fn(vm, m, "local_delete", nf_local_delete);
    stdlib_mod_fn(vm, m, "local_clear", nf_local_clear);
    stdlib_mod_fn(vm, m, "defer", nf_defer);
    stdlib_mod_fn(vm, m, "vm_state", nf_vm_state);
    stdlib_mod_fn(vm, m, "_sched_add", nf_sched_add);
    stdlib_mod_fn(vm, m, "_sched_run", nf_sched_run);
    stdlib_mod_fn(vm, m, "_sched_wait", nf_sched_wait);
    stdlib_mod_fn(vm, m, "_sched_sleep", nf_sched_sleep);
    stdlib_mod_fn(vm, m, "_sched_state", nf_sched_state);
    stdlib_mod_fn(vm, m, "_sched_wait_info", nf_sched_wait_info);
    stdlib_mod_fn(vm, m, "_sched_stats", nf_sched_stats);
    stdlib_mod_fn(vm, m, "_sched_metrics", nf_sched_metrics);
    stdlib_mod_fn(vm, m, "_wq_new", nf_wq_new);
    stdlib_mod_fn(vm, m, "_wq_wait", nf_wq_wait);
    stdlib_mod_fn(vm, m, "_wq_wait_event", nf_wq_wait_event);
    stdlib_mod_fn(vm, m, "_wq_set_active", nf_wq_set_active);
    stdlib_mod_fn(vm, m, "_wq_wake", nf_wq_wake);
    stdlib_mod_fn(vm, m, "_wq_wake_all", nf_wq_wake_all);
    stdlib_mod_fn(vm, m, "_wq_waiting", nf_wq_waiting);
    stdlib_mod_fn(vm, m, "_wq_count", nf_wq_count);
    stdlib_mod_fn(vm, m, "_io_wait", nf_io_wait);
    stdlib_mod_fn(vm, m, "_external_wait", nf_external_wait);
    stdlib_mod_fn(vm, m, "_sched_timer_add", nf_sched_timer_add);
    stdlib_mod_fn(vm, m, "_sched_timer_cancel", nf_sched_timer_cancel);
    stdlib_mod_fn(vm, m, "_sched_set_aging", nf_sched_set_aging);
    stdlib_mod_fn(vm, m, "_sched_set_priority", nf_sched_set_priority);
    stdlib_mod_fn(vm, m, "_sched_set_deadline", nf_sched_set_deadline);
    stdlib_mod_fn(vm, m, "_sched_set_budget", nf_sched_set_budget);
    stdlib_mod_fn(vm, m, "_sched_cancel", nf_sched_cancel);
    stdlib_mod_fn(vm, m, "_sched_config", nf_sched_config);
    stdlib_mod_fn(vm, m, "_sched_trace", nf_sched_trace);
    stdlib_mod_fn(vm, m, "_sched_trace_clear", nf_sched_trace_clear);
    stdlib_mod_fn(vm, m, "_sched_deadlock_info", nf_sched_deadlock_info);
    stdlib_mod_fn(vm, m, "_sched_wait_graph", nf_sched_wait_graph);
    stdlib_mod_fn(vm, m, "_fiber_frames", nf_fiber_frames);
    stdlib_mod_fn(vm, m, "_sched_fiber_info", nf_sched_fiber_info);
    stdlib_mod_fn(vm, m, "_event_handle", nf_event_handle);
    stdlib_mod_fn(vm, m, "_event_wait_token", nf_event_wait_token);
    stdlib_mod_fn(vm, m, "_event_post", nf_event_post);
    stdlib_mod_fn(vm, m, "_event_dispatch", nf_event_dispatch);
    stdlib_mod_fn(vm, m, "_event_pending", nf_event_pending);
    stdlib_mod_fn(vm, m, "_pending_flags", nf_pending_flags);
    stdlib_mod_fn(vm, m, "_mailbox_pop", nf_mailbox_pop);
    stdlib_mod_fn(vm, m, "_set_limit", nf_set_limit);
    stdlib_mod_fn(vm, m, "_limits_all", nf_limits_all);
    // getattr(fiber, 'yield') 形式（Python 语法不能直接写 fiber.yield）
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "yield", nf_yield);
}

} // namespace pyl

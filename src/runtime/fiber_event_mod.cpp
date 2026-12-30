// fiber_event_mod.cpp — Fiber 事件分发、跨线程唤醒与限额控制
#include "fiber_internal.h"

namespace pyl {

int event_priority(FiberEventType t) {
    switch (t) {
    case FiberEventType::CANCEL:
    case FiberEventType::THROW:
    case FiberEventType::INTERRUPT:
        return 0;
    case FiberEventType::WAKE:
    case FiberEventType::TASK_COMPLETED:
    case FiberEventType::TASK_FAILED:
    case FiberEventType::TIMEOUT:
        return 1;
    case FiberEventType::CONFIG_CHANGED:
        return 2;
    case FiberEventType::USER_MESSAGE:
        return 3;
    }
    return 4;
}

bool event_wake_waiting(VM &vm, Coroutine *co, FiberEvent &ev) {
    GreenRt *rt = green_rt(vm);
    for (size_t i = 0; i < rt->waits.size(); ++i) {
        GreenWait &w = rt->waits[i];
        if (w.waiter != co)
            continue;
        if (ev.wait_token != 0 && w.token != ev.wait_token)
            return false;
        uint8_t kind = 0;
        Value wake = VAL_NONE;
        switch (ev.type) {
        case FiberEventType::TASK_COMPLETED:
            wake = pyl_int(vm, (int64_t)ev.payload.a);
            break;
        case FiberEventType::TASK_FAILED:
            wake = pyl_make_exc(vm, EXC_RUNTIME, "fiber task failed");
            kind = 1;
            break;
        case FiberEventType::CANCEL:
            wake = pyl_make_exc(vm, EXC_RUNTIME, "fiber cancelled");
            kind = 1;
            break;
        case FiberEventType::THROW:
            wake = pyl_make_exc(vm, EXC_RUNTIME, "fiber event throw");
            kind = 1;
            break;
        case FiberEventType::TIMEOUT:
        case FiberEventType::WAKE:
            wake = (ev.type == FiberEventType::WAKE && w.mode == 9) ? pyl_int(vm, 1) : VAL_NONE;
            break;
        default:
            wake = pyl_int(vm, (int64_t)ev.payload.a);
            break;
        }
        w.node.status = WaitStatus::COMPLETED;
        w.node.result_kind = kind ? WaitCompleteKind::FAILED : WaitCompleteKind::COMPLETED;
        w.node.result_a = ev.payload.a;
        w.node.result_b = ev.payload.b;
        WaitCompleteKind wk = WaitCompleteKind::COMPLETED;
        if (ev.type == FiberEventType::TIMEOUT)
            wk = WaitCompleteKind::TIMEOUT;
        else if (ev.type == FiberEventType::CANCEL)
            wk = WaitCompleteKind::CANCELLED;
        else if (kind)
            wk = WaitCompleteKind::FAILED;
        green_wake_waiter(vm, w, wake, kind, wk);
        green_drop_wait(vm, rt, i);
        return true;
    }
    return false;
}

void event_deliver_one(VM &vm, VMEventDispatcher &d, FiberEvent &ev) {
    auto it = d.registry.find(ev.target.id);
    if (it == d.registry.end() || it->second.generation != ev.target.generation ||
        !it->second.co || it->second.co->status == CO_DEAD) {
        ev.payload.clear();
        return;
    }
    Coroutine *co = it->second.co;
    RootScope scope(vm);
    co = scope.keep_nonmoving(co);
    if (ev.type == FiberEventType::CONFIG_CHANGED)
        d.config_version = ev.payload.a;
    if (co->green_state == 3) {
        if (ev.wait_token != 0 && ev.wait_token != co->green_wait_token) {
            ev.payload.clear(); // 迟到事件：token 不匹配，忽略
            return;
        }
        bool wakes_wait = (ev.wait_token != 0) ||
                          (ev.type != FiberEventType::USER_MESSAGE && ev.type != FiberEventType::CONFIG_CHANGED);
        if (wakes_wait && event_wake_waiting(vm, co, ev)) {
            ev.payload.clear();
            return;
        }
    }
    if ((uint8_t)ev.type < 32)
        co->pending_event_flags |= (1u << (uint8_t)ev.type);
    if (!co->event_mailbox)
        co->event_mailbox = new FiberMailbox();
    co->event_mailbox->capacity = vm.fiber_limits.max_mailbox ? vm.fiber_limits.max_mailbox : 256;
    if (co->event_mailbox->capacity == 0)
        co->event_mailbox->capacity = 1;
    if (ev.type == FiberEventType::TASK_COMPLETED || ev.type == FiberEventType::USER_MESSAGE)
        ev.vm_value = pyl_int(vm, (int64_t)ev.payload.a);
    else if (ev.type == FiberEventType::TASK_FAILED)
        ev.vm_value = pyl_make_exc(vm, EXC_RUNTIME, "fiber task failed");
    if (v_is_ptr(ev.vm_value))
        gc_barrier(vm, (GCObject *)co, ev.vm_value);
    // 所有权随移动移交 mailbox（容量满时由 push 的形参析构释放）；此后不得再触碰 ev。
    (void)co->event_mailbox->push(std::move(ev));
}

void pyl_event_register(VM &vm, Coroutine *co) {
    if (!co)
        return;
    if (!vm.event_disp) {
        vm.event_disp = new VMEventDispatcher();
        if (vm.fiber_limits.max_pending_events)
            vm.event_disp->queue->set_capacity(vm.fiber_limits.max_pending_events);
    }
    VMEventDispatcher &d = *vm.event_disp;
    if (co->fiber_id == 0) {
        co->fiber_id = d.next_fiber_id++;
        co->fiber_generation = d.next_generation++;
    }
    d.registry[co->fiber_id] = VMEventDispatcher::Entry{co->fiber_generation, co};
}

void pyl_event_unregister(VM &vm, Coroutine *co) {
    if (!co)
        return;
    if (vm.event_disp) {
        VMEventDispatcher &d = *vm.event_disp;
        auto it = d.registry.find(co->fiber_id);
        if (it != d.registry.end() && it->second.co == co)
            d.registry.erase(it);
    }
    if (co->event_mailbox) {
        // 接管所有权并先置空字段：~FiberMailbox 随容器析构清空事件（各 payload 由属主释放）。
        std::unique_ptr<FiberMailbox> mb(co->event_mailbox);
        co->event_mailbox = nullptr;
    }
    co->fiber_id = 0;
    co->fiber_generation = 0;
    co->green_wait_token = 0;
    co->pending_event_flags = 0;
}

void pyl_event_destroy(VM &vm) {
    if (vm.event_disp) {
        if (vm.event_disp->queue)
            vm.event_disp->queue->close();
        delete vm.event_disp;
        vm.event_disp = nullptr;
    }
}

bool pyl_event_has_pending(VM &vm) {
    return vm.event_disp && vm.event_disp->queue->size() != 0;
}

int pyl_event_dispatch(VM &vm) {
    if (!vm.event_disp)
        return 0;
    VMEventDispatcher &d = *vm.event_disp;
    if (d.dispatching)
        return 0;
    FiberEvent tmp;
    std::vector<FiberEvent> batch;
    while (d.queue->pop(tmp)) {
        tmp.sequence = ++d.sequence;
        batch.push_back(std::move(tmp)); // 所有权移交 batch
    }
    if (batch.empty())
        return 0;
    d.dispatching = true;
    std::stable_sort(batch.begin(), batch.end(), [](const FiberEvent &a, const FiberEvent &b) {
        return event_priority(a.type) < event_priority(b.type);
    });
    int n = 0;
    try {
        for (auto &ev : batch) {
            event_deliver_one(vm, d, ev);
            n++;
        }
    } catch (...) {
        // 未投递事件的 payload 随 batch 析构释放；已入 mailbox 的在移交时已清空属主字段。
        d.dispatching = false;
        throw;
    }
    d.dispatching = false;
    return n;
}

bool pyl_event_post_raw(VM &vm, uint64_t target_id, uint32_t target_gen, uint8_t type, uint64_t a,
                        uint64_t b, uint64_t wait_token) {
    if (!vm.event_disp)
        return false;
    FiberEvent ev;
    ev.type = (FiberEventType)type;
    ev.target.id = target_id;
    ev.target.generation = target_gen;
    ev.payload.a = a;
    ev.payload.b = b;
    ev.wait_token = wait_token;
    return vm.event_disp->queue->push(std::move(ev));
}

std::shared_ptr<ExternalEventQueue> pyl_event_queue_shared(VM &vm) {
    if (!vm.event_disp) {
        vm.event_disp = new VMEventDispatcher();
        if (vm.fiber_limits.max_pending_events)
            vm.event_disp->queue->set_capacity(vm.fiber_limits.max_pending_events);
    }
    return vm.event_disp->queue;
}

ExternalEventQueue *pyl_event_queue_handle(VM &vm) {
    return pyl_event_queue_shared(vm).get();
}

bool pyl_event_queue_post(ExternalEventQueue &queue, uint64_t target_id, uint32_t target_gen, uint8_t type,
                          uint64_t a, uint64_t b, uint64_t wait_token) {
    FiberEvent ev;
    ev.type = (FiberEventType)type;
    ev.target.id = target_id;
    ev.target.generation = target_gen;
    ev.payload.a = a;
    ev.payload.b = b;
    ev.wait_token = wait_token;
    return queue.push(std::move(ev));
}

uint64_t arg_u64(VM &vm, uint32_t args_base, int nargs, int idx, uint64_t def) {
    if (idx >= nargs)
        return def;
    Value v = vm.co->vs.slots[args_base + idx];
    if (v_is_int(v))
        return (uint64_t)v_int(v);
    if (v_is_double(v))
        return (uint64_t)v_dbl(v);
    return def;
}

Value nf_event_handle(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_event_handle(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_event_handle");
    ensure_event_registered(vm, co);
    Value vals[2] = {pyl_int(vm, (int64_t)co->fiber_id), pyl_int(vm, (int64_t)co->fiber_generation)};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}

Value nf_event_wait_token(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_event_wait_token(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_event_wait_token");
    return pyl_int(vm, (int64_t)co->green_wait_token);
}

Value nf_event_post(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "_event_post(id, generation, type[, a[, b[, wait_token]]])");
    if (!vm.event_disp)
        vm.event_disp = new VMEventDispatcher();
    FiberEvent ev;
    ev.target.id = arg_u64(vm, args_base, nargs, 0);
    ev.target.generation = (uint32_t)arg_u64(vm, args_base, nargs, 1);
    uint64_t raw_type = arg_u64(vm, args_base, nargs, 2);
    if (raw_type > (uint64_t)FiberEventType::INTERRUPT)
        pyl_error(vm, EXC_VALUE, "_event_post: invalid event type");
    ev.type = (FiberEventType)raw_type;
    ev.payload.a = arg_u64(vm, args_base, nargs, 3);
    ev.payload.b = arg_u64(vm, args_base, nargs, 4);
    ev.wait_token = arg_u64(vm, args_base, nargs, 5);
    bool ok = vm.event_disp->queue->push(std::move(ev));
    return ok ? VAL_TRUE : VAL_FALSE;
}

Value nf_event_dispatch(VM &vm, uint32_t, int, Handle<Dict>) {
    return pyl_int(vm, (int64_t)pyl_event_dispatch(vm));
}

Value nf_event_pending(VM &vm, uint32_t, int, Handle<Dict>) {
    return pyl_event_has_pending(vm) ? VAL_TRUE : VAL_FALSE;
}

Value nf_pending_flags(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_pending_flags(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_pending_flags");
    return pyl_int(vm, (int64_t)co->pending_event_flags);
}

uint32_t *fiber_limit_field(VM &vm, const char *name) {
    FiberLimits &l = vm.fiber_limits;
    if (!strcmp(name, "max_fibers")) return &l.max_fibers;
    if (!strcmp(name, "max_ready")) return &l.max_ready;
    if (!strcmp(name, "max_mailbox")) return &l.max_mailbox;
    if (!strcmp(name, "max_pending_events")) return &l.max_pending_events;
    if (!strcmp(name, "max_value_stack")) return &l.max_value_stack;
    if (!strcmp(name, "max_frame_stack")) return &l.max_frame_stack;
    if (!strcmp(name, "max_c_stack")) return &l.max_c_stack;
    if (!strcmp(name, "max_group_concurrency")) return &l.max_group_concurrency;
    if (!strcmp(name, "max_native_queue")) return &l.max_native_queue;
    return nullptr;
}

Value nf_set_limit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_set_limit(name, value)");
    Value kv = vm.co->vs.slots[args_base];
    if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "_set_limit(name, value): name must be str");
    // Str 可搬：在取指针的同一 GC 自由窗口内取出名字；此后只有整型比较与限值写入（不产生 GC 点）。
    const char *name = ((Str *)v_ptr(kv))->data;
    Value vv = vm.co->vs.slots[args_base + 1];
    if (!v_is_int(vv))
        pyl_error(vm, EXC_TYPE, "_set_limit(name, value): value must be int");
    int64_t val = v_int(vv);
    if (val < 0 || val > (int64_t)UINT32_MAX)
        pyl_error(vm, EXC_VALUE, "_set_limit: value must be in [0, 4294967295]");
    uint32_t *f = fiber_limit_field(vm, name);
    if (!f)
        pyl_error(vm, EXC_VALUE, "unknown fiber limit: %s", name);
    *f = (uint32_t)val;
    if (!strcmp(name, "max_pending_events") && vm.event_disp)
        vm.event_disp->queue->set_capacity((size_t)val);
    if (!strcmp(name, "max_native_queue"))
        pyl_blocking_set_queue_limit(vm, (uint64_t)val);
    return VAL_NONE;
}

Value nf_limits_all(VM &vm, uint32_t, int, Handle<Dict>) {
    FiberLimits &l = vm.fiber_limits;
    Value vals[9] = {pyl_int(vm, l.max_fibers), pyl_int(vm, l.max_ready), pyl_int(vm, l.max_mailbox),
                     pyl_int(vm, l.max_pending_events), pyl_int(vm, l.max_value_stack),
                     pyl_int(vm, l.max_frame_stack), pyl_int(vm, l.max_c_stack),
                     pyl_int(vm, l.max_group_concurrency), pyl_int(vm, l.max_native_queue)};
    return v_ptrv(pyl_new_tuple(vm, vals, 9));
}

Value nf_mailbox_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_mailbox_pop(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_mailbox_pop");
    if (!co->event_mailbox || co->event_mailbox->empty())
        return VAL_NONE;
    FiberEvent ev;
    if (!co->event_mailbox->pop(ev))
        return VAL_NONE;
    Value vmval = ev.vm_value;
    Root<Value> rv(vm, vmval);
    Value vals[6] = {pyl_int(vm, (int64_t)(uint8_t)ev.type), pyl_int(vm, (int64_t)ev.sequence),
                     pyl_int(vm, (int64_t)ev.wait_token), pyl_int(vm, (int64_t)ev.payload.a),
                     pyl_int(vm, (int64_t)ev.payload.b), rv.get()};
    ev.payload.clear();
    return green_new_value_tuple(vm, vals, 6);
}


Value nf_external_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    double timeout_s = -1.0;
    if (nargs >= 1) {
        Value tv = vm.co->vs.slots[args_base];
        if (tv != VAL_NONE) {
            if (v_is_double(tv))
                timeout_s = v_dbl(tv);
            else if (v_is_int(tv))
                timeout_s = (double)v_int(tv);
            else
                pyl_error(vm, EXC_TYPE, "_external_wait(timeout): number or None expected");
            if (timeout_s < 0.0 || timeout_s != timeout_s)
                pyl_error(vm, EXC_VALUE, "_external_wait(timeout): timeout must be >= 0");
        }
    }
    int err = 0;
    int rc = fiber_external_wait_impl(vm, timeout_s, &err);
    if (rc < 0) {
        if (vm.err_pending)
            throw PylThrown{};
        if (err == PYL_FIBER_WAIT_ERR_NOT_GREEN || err == PYL_FIBER_WAIT_ERR_CANNOT_SUSPEND)
            pyl_error(vm, EXC_RUNTIME, "_external_wait outside GreenThread");
        pyl_error(vm, EXC_RUNTIME, "_external_wait failed");
    }
    return pyl_int(vm, rc);
}


} // namespace pyl

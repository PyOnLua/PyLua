// ts_sync.cpp — thread_shared 同步原语（Mutex / RWLock / Spinlock / Semaphore / Event / Condition / Barrier / Latch / Counter）
#include "thread_shared_internal.h"

namespace pyl {
static ThreadSharedRegion *ts_sync_alloc_begin(VM &vm, uint32_t kind, bool has_name, const char *nm, SharedObj **out_s) {
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, kind, 1, 0, 0, 0, 0, (uint64_t)TS_SYNC_CTRL_BYTES, has_name ? nm : nullptr);
    r->tc = 'B';
    *out_s = s;
    return r;
}

static Value ts_sync_alloc_finish(VM &vm, SharedObj *s, ThreadSharedRegion *r, bool has_name,
                                    uint64_t bind_mutex_id = 0, ThreadSharedRegion *bind_mutex = nullptr) {
    ts_register_region(vm, r, has_name, bind_mutex_id, bind_mutex);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

Value n_ts_create_mutex(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_mutex() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_mutex");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_mutex");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_MUTEX, has_name, nm, &s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    c->state = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_recursive_mutex(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_recursive_mutex() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_recursive_mutex");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_recursive_mutex");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_RECURSIVE_MUTEX, has_name, nm, &s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    c->state = 0;
    c->depth = 0;
    c->owner_token = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_rwlock(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_rwlock() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_rwlock");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_rwlock");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_RWLOCK, has_name, nm, &s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    c->state = 0;
    c->reader_count = 0;
    c->waiting_writers = 0;
    c->writer_owner = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_spinlock(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_spinlock() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_spinlock");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_spinlock");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_SPINLOCK, has_name, nm, &s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    c->state = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_semaphore(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "create_semaphore() takes at most 3 arguments (%d given)", nargs);
    int64_t value = 1;
    if (nargs >= 1) {
        if (!v_as_int64(vm, TSARG(0), &value))
            pyl_error(vm, EXC_TYPE, "semaphore value must be an integer");
        if (value < 0)
            pyl_error(vm, EXC_VALUE, "semaphore value must be >= 0");
    }
    int64_t maxv = 0;
    if (nargs >= 2) {
        Value mv = TSARG(1);
        if (mv != VAL_NONE && mv != VAL_UNDEF) {
            if (!v_as_int64(vm, mv, &maxv))
                pyl_error(vm, EXC_TYPE, "semaphore max_value must be an integer or None");
            if (maxv <= 0 || maxv < value)
                pyl_error(vm, EXC_VALUE, "semaphore max_value must be >= value and > 0");
        }
    }
    Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_semaphore");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_semaphore");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_SEMAPHORE, has_name, nm, &s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    c->count = (uint64_t)value;
    c->max_value = (uint64_t)maxv;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_event(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_event() takes at most 2 arguments (%d given)", nargs);
    bool manual = true;
    if (nargs >= 1) {
        Value mv = TSARG(0);
        if (!v_is_bool(mv))
            pyl_error(vm, EXC_TYPE, "event manual must be bool");
        manual = (mv == VAL_TRUE);
    }
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_event");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_event");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r =
        ts_sync_alloc_begin(vm, manual ? SHARED_KIND_EVENT_MANUAL : SHARED_KIND_EVENT_AUTO, has_name, nm, &s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    c->set = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_condition(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_condition() missing required argument 'lock'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_condition() takes at most 2 arguments (%d given)", nargs);
    Value lv = TSARG(0);
    if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "condition lock must be a thread_shared Mutex or RecursiveMutex");
    SharedObj *ls = (SharedObj *)v_ptr(lv);
    if (ls->kind != SHARED_KIND_MUTEX && ls->kind != SHARED_KIND_RECURSIVE_MUTEX)
        pyl_error(vm, EXC_TYPE, "condition lock must be a Mutex or RecursiveMutex, not %s", ts_kind_name(ls->kind));
    ThreadSharedRegion *mr = ts_region_of(ls);
    uint64_t mid = mr->id;
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_condition");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_condition");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_CONDITION, has_name, nm, &s);
    TsConditionCtrl *c = ts_ctrl_of<TsConditionCtrl>(r);
    c->seq = 0;
    c->mutex_id = mid;
    // condition 额外持有绑定 mutex 的 region 引用：与注册同锁原子递增，避免并发销毁竞态
    return ts_sync_alloc_finish(vm, s, r, has_name, mid, mr);
}

Value n_ts_create_barrier(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_barrier() missing required argument 'parties'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_barrier() takes at most 2 arguments (%d given)", nargs);
    int64_t parties = 0;
    if (!v_as_int64(vm, TSARG(0), &parties))
        pyl_error(vm, EXC_TYPE, "barrier parties must be an integer");
    if (parties < 1 || parties > 0x3FFFFFFFll)
        pyl_error(vm, EXC_VALUE, "barrier parties must be in [1, 2^30)");
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_barrier");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_barrier");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_BARRIER, has_name, nm, &s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    c->parties = (uint32_t)parties;
    c->arrived = 0;
    c->generation = 0;
    c->waiting = 0;
    c->broken = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_latch(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_latch() missing required argument 'count'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_latch() takes at most 2 arguments (%d given)", nargs);
    int64_t count = 0;
    if (!v_as_int64(vm, TSARG(0), &count))
        pyl_error(vm, EXC_TYPE, "latch count must be an integer");
    if (count < 0 || count > 0xFFFFFFFFll)
        pyl_error(vm, EXC_VALUE, "latch count must be in [0, 2^32-1]");
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_latch");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_latch");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_LATCH, has_name, nm, &s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    c->remaining = (uint32_t)count;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

Value n_ts_create_counter(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_counter() takes at most 2 arguments (%d given)", nargs);
    int64_t value = 0;
    if (nargs >= 1) {
        Value vv = TSARG(0);
        if (vv != VAL_NONE && vv != VAL_UNDEF) {
            if (!v_as_int64(vm, vv, &value))
                pyl_error(vm, EXC_TYPE, "counter value must be an integer");
        }
    }
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_counter");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_counter");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_COUNTER, has_name, nm, &s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    c->value = value;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}


static SharedObj *ts_sync_event_self(VM &vm, uint32_t args_base, const char *who) {
    SharedObj *s = ts_self_obj_impl(vm, args_base, who, 0xFFFFFFFFu);
    if (s->kind != SHARED_KIND_EVENT_MANUAL && s->kind != SHARED_KIND_EVENT_AUTO)
        pyl_error(vm, EXC_TYPE, "%s requires an Event block, not %s", who, ts_kind_name(s->kind));
    return s;
}

Value m_ts_sync_mutex_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "mutex.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "mutex.acquire", SHARED_KIND_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->state == 0) {
        c->state = 1;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->state == 0; });
    if (wr == 1) {
        c->state = 1;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_mutex_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "mutex.release", 0);
    SharedObj *s = ts_self_obj(vm, "mutex.release", SHARED_KIND_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (c->state != 1)
            bad = true;
        else {
            c->state = 0;
            park->cv.notify_one();
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked Mutex");
    return VAL_NONE;
}

Value m_ts_sync_mutex_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "mutex.locked", 0);
    SharedObj *s = ts_self_obj(vm, "mutex.locked", SHARED_KIND_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->state != 0 ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_sync_recursive_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "rlock.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "rlock.acquire", SHARED_KIND_RECURSIVE_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->state == 0) {
        c->state = 1;
        c->owner_token = me;
        c->depth = 1;
        return VAL_TRUE;
    }
    if (c->state == 1 && c->owner_token == me) {
        c->depth++;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->state == 0; });
    if (wr == 1) {
        c->state = 1;
        c->owner_token = me;
        c->depth = 1;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_recursive_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rlock.release", 0);
    SharedObj *s = ts_self_obj(vm, "rlock.release", SHARED_KIND_RECURSIVE_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (c->state != 1 || c->owner_token != me || c->depth == 0)
            bad = true;
        else {
            c->depth--;
            if (c->depth == 0) {
                c->owner_token = 0;
                c->state = 0;
                park->cv.notify_one();
            }
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked or unowned RecursiveMutex");
    return VAL_NONE;
}

Value m_ts_sync_recursive_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rlock.locked", 0);
    SharedObj *s = ts_self_obj(vm, "rlock.locked", SHARED_KIND_RECURSIVE_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->state != 0 ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_sync_spin_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "spinlock.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "spinlock.acquire", SHARED_KIND_SPINLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    std::atomic_ref<uint32_t> st(c->state);
    uint64_t spins = 0;
    for (;;) {
        uint32_t s = st.load(std::memory_order_acquire);
        if (s == 0) {
            uint32_t exp = 0;
            if (st.compare_exchange_weak(exp, 1, std::memory_order_acq_rel, std::memory_order_acquire))
                return VAL_TRUE;
            continue;
        }
        if (!blocking)
            return VAL_FALSE;
        if (g_shutdown.load(std::memory_order_acquire))
            pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
        if (!to.infinite && std::chrono::steady_clock::now() >= to.deadline)
            return VAL_FALSE;
        // 竞争标记：1=仅持有，2=有等待者（release 见 2 才唤醒，避免无竞争 release 系统调用）
        if (s == 1) {
            uint32_t exp = 1;
            (void)st.compare_exchange_weak(exp, 2, std::memory_order_acq_rel, std::memory_order_acquire);
        }
        spins++;
        if (spins < 64) {
            ts_cpu_pause();
            continue;
        }
        if ((spins & 255) == 0)
            pyl_gc_poll(vm);
        uint32_t cur = st.load(std::memory_order_acquire);
        if (cur == 2) {
            uint32_t ms = 5;
            if (!to.infinite) {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(to.deadline - std::chrono::steady_clock::now());
                if (rem.count() <= 0)
                    return VAL_FALSE;
                if (rem.count() < (int64_t)ms)
                    ms = (uint32_t)rem.count() ? (uint32_t)rem.count() : 1u;
            }
            ts_os_wait_u32(&c->state, 2, ms);
        } else if (cur == 1) {
            std::this_thread::yield();
        }
    }
}

Value m_ts_sync_spin_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "spinlock.release", 0);
    SharedObj *s = ts_self_obj(vm, "spinlock.release", SHARED_KIND_SPINLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    std::atomic_ref<uint32_t> st(c->state);
    uint32_t old = st.exchange(0, std::memory_order_acq_rel);
    if (old == 0)
        pyl_error(vm, EXC_RUNTIME, "release unlocked SpinLock");
    if (old == 2)
        ts_os_wake_u32_all(&c->state);
    return VAL_NONE;
}

Value m_ts_sync_spin_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "spinlock.locked", 0);
    SharedObj *s = ts_self_obj(vm, "spinlock.locked", SHARED_KIND_SPINLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    return std::atomic_ref<uint32_t>(c->state).load(std::memory_order_acquire) != 0 ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_sync_sem_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "semaphore.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "semaphore.acquire", SHARED_KIND_SEMAPHORE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->count > 0) {
        c->count--;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->count > 0; });
    if (wr == 1) {
        c->count--;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_sem_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t n = 1;
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "semaphore.release() takes at most 1 argument (%d given)", nargs - 1);
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &n))
            pyl_error(vm, EXC_TYPE, "semaphore release count must be an integer");
        if (n <= 0)
            pyl_error(vm, EXC_VALUE, "semaphore release count must be > 0");
    }
    SharedObj *s = ts_self_obj(vm, "semaphore.release", SHARED_KIND_SEMAPHORE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    auto park = ts_get_park(r);
    bool overflow = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        uint64_t add = (uint64_t)n;
        if (c->max_value && (uint64_t)n > c->max_value - c->count)
            overflow = true;
        else {
            c->count += add;
            if (add == 1)
                park->cv.notify_one();
            else
                park->cv.notify_all();
        }
    }
    if (overflow)
        pyl_error(vm, EXC_VALUE, "semaphore released too many times");
    return VAL_NONE;
}

Value m_ts_sync_sem_value(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "semaphore.value", 0);
    SharedObj *s = ts_self_obj(vm, "semaphore.value", SHARED_KIND_SEMAPHORE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    auto park = ts_get_park(r);
    uint64_t v;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        v = c->count;
    }
    if (v > (uint64_t)INT64_MAX)
        return v_ptrv(bi_from_u64(vm, v));
    return pyl_int(vm, (int64_t)v);
}

Value m_ts_sync_event_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "event.set", 0);
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.set");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    if (s->kind == SHARED_KIND_EVENT_MANUAL) {
        c->set = 1;
        park->cv.notify_all();
    } else if (c->set == 0) {
        c->set = 1;
        park->cv.notify_one();
    }
    return VAL_NONE;
}

Value m_ts_sync_event_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "event.clear", 0);
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.clear");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    c->set = 0;
    return VAL_NONE;
}

Value m_ts_sync_event_is_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "event.is_set", 0);
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.is_set");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->set != 0 ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_sync_event_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "event.wait");
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.wait");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    bool manual = (s->kind == SHARED_KIND_EVENT_MANUAL);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->set != 0) {
        if (!manual)
            c->set = 0;
        return VAL_TRUE;
    }
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->set != 0; });
    if (wr == 1) {
        if (!manual)
            c->set = 0;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_rw_read_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "rwlock.read_acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "rwlock.read_acquire", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    auto can_read = [&] { return !(c->state & TS_RW_STATE_WRITER_HELD) && c->waiting_writers == 0; };
    if (can_read()) {
        c->reader_count++;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, can_read);
    if (wr == 1) {
        c->reader_count++;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_rw_read_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rwlock.read_release", 0);
    SharedObj *s = ts_self_obj(vm, "rwlock.read_release", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (c->reader_count == 0)
            bad = true;
        else {
            c->reader_count--;
            if (c->reader_count == 0 && c->waiting_writers > 0)
                park->cv.notify_all();
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked read lock");
    return VAL_NONE;
}

template <typename ParkT> struct TsRwWriteGuard {
    std::unique_lock<std::mutex> &lk;
    TsRwLockCtrl *c = nullptr;
    ParkT *park = nullptr;
    bool active = true;
    ~TsRwWriteGuard() {
        if (!active)
            return;
        if (!lk.owns_lock())
            lk.lock();
        c->waiting_writers--;
        if (c->waiting_writers == 0)
            c->state &= ~TS_RW_STATE_WRITERS_WAIT;
        park->cv.notify_all();
    }
};

Value m_ts_sync_rw_write_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "rwlock.write_acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "rwlock.write_acquire", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (!(c->state & TS_RW_STATE_WRITER_HELD) && c->reader_count == 0 && c->waiting_writers == 0) {
        c->state |= TS_RW_STATE_WRITER_HELD;
        c->writer_owner = me;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    c->waiting_writers++;
    c->state |= TS_RW_STATE_WRITERS_WAIT;
    TsRwWriteGuard<std::remove_reference_t<decltype(*park)>> rwg{lk, c, park.get()};
    int wr = ts_park_wait(vm, *park, lk, to, [&] {
        return !(c->state & TS_RW_STATE_WRITER_HELD) && c->reader_count == 0;
    });
    rwg.active = false;
    if (wr == 1) {
        c->waiting_writers--;
        if (c->waiting_writers == 0)
            c->state &= ~TS_RW_STATE_WRITERS_WAIT;
        c->state |= TS_RW_STATE_WRITER_HELD;
        c->writer_owner = me;
        return VAL_TRUE;
    }
    c->waiting_writers--;
    if (c->waiting_writers == 0)
        c->state &= ~TS_RW_STATE_WRITERS_WAIT;
    park->cv.notify_all();
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_rw_write_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rwlock.write_release", 0);
    SharedObj *s = ts_self_obj(vm, "rwlock.write_release", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (!(c->state & TS_RW_STATE_WRITER_HELD) || c->writer_owner != me)
            bad = true;
        else {
            c->state &= ~TS_RW_STATE_WRITER_HELD;
            c->writer_owner = 0;
            park->cv.notify_all();
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked or unowned write lock");
    return VAL_NONE;
}

Value m_ts_sync_cond_lock(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "condition.lock", 0);
    SharedObj *s = ts_self_obj(vm, "condition.lock", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    uint64_t mid = cc->mutex_id;
    SharedObj *out = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(out);
    ThreadSharedRegion *mr = nullptr;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_id.find(mid);
        if (it != reg.by_id.end() && it->second && it->second->magic == TS_REGION_MAGIC) {
            mr = it->second;
            mr->refs++;
        }
    }
    if (!mr)
        pyl_error(vm, EXC_VALUE, "condition bound lock is gone");
    ts_handle_fill(out, mr);
    return v_ptrv(out);
}

// condition 绑定的 Mutex/RecursiveMutex：释放当前持有（recursive 保存并清深度）
static bool ts_cond_bound_release(VM &vm, ThreadSharedRegion *mr, uint64_t me, bool &rec, uint32_t &saved_depth) {
    (void)vm;
    rec = (mr->kind == SHARED_KIND_RECURSIVE_MUTEX);
    if (mr->kind != SHARED_KIND_MUTEX && !rec)
        return false;
    auto park = ts_get_park(mr);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (mr->kind == SHARED_KIND_MUTEX) {
            TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(mr);
            if (c->state != 1)
                bad = true;
            else {
                c->state = 0;
                park->cv.notify_one();
            }
        } else {
            TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
            if (c->state != 1 || c->owner_token != me || c->depth == 0)
                bad = true;
            else {
                saved_depth = c->depth;
                c->state = 0;
                c->owner_token = 0;
                c->depth = 0;
                park->cv.notify_one();
            }
        }
    }
    return !bad;
}

// condition wait 重新获取绑定锁：1=成功，-1=shutdown，0=其他失败
static int ts_cond_bound_reacquire(VM &vm, ThreadSharedRegion *mr, uint64_t me, bool allow_poll = true) {
    auto park = ts_get_park(mr);
    std::unique_lock<std::mutex> lk(park->mu);
    TsTimeout inf;
    if (mr->kind == SHARED_KIND_RECURSIVE_MUTEX) {
        TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
        if (c->state == 1 && c->owner_token == me) {
            c->depth++;
            return 1;
        }
        int wr = ts_park_wait(vm, *park, lk, inf, [&] { return c->state == 0; }, allow_poll);
        if (wr == 1) {
            c->state = 1;
            c->owner_token = me;
            c->depth = 1;
            return 1;
        }
        return wr == -1 ? -1 : 0;
    }
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(mr);
    if (c->state == 0) {
        c->state = 1;
        return 1;
    }
    int wr = ts_park_wait(vm, *park, lk, inf, [&] { return c->state == 0; }, allow_poll);
    if (wr == 1) {
        c->state = 1;
        return 1;
    }
    return wr == -1 ? -1 : 0;
}

template <typename ParkT> struct TsCondWaiterGuard {
    TsConditionCtrl *cc = nullptr;
    ParkT *park = nullptr;
    bool active = true;
    ~TsCondWaiterGuard() {
        if (!active)
            return;
        std::lock_guard<std::mutex> lk(park->mu);
        if (cc->waiters > 0)
            cc->waiters--;
        if (cc->wake_credits > cc->waiters)
            cc->wake_credits = cc->waiters;
    }
};

struct TsCondRelockGuard {
    VM &vm;
    ThreadSharedRegion *mr = nullptr;
    uint64_t me = 0;
    bool rec = false;
    uint32_t saved_depth = 0;
    bool active = true;
    ~TsCondRelockGuard() {
        if (!active)
            return;
        try {
            int ra = ts_cond_bound_reacquire(vm, mr, me, false);
            if (ra == 1 && rec) {
                auto mpark = ts_get_park(mr);
                std::lock_guard<std::mutex> lk(mpark->mu);
                TsRecursiveMutexCtrl *mc = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
                if (mc->state == 1 && mc->owner_token == me)
                    mc->depth = saved_depth;
            }
        } catch (...) {
        }
    }
};

Value m_ts_sync_cond_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "condition.wait");
    SharedObj *s = ts_self_obj(vm, "condition.wait", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    ThreadSharedRegion *mr = nullptr;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_id.find(cc->mutex_id);
        if (it != reg.by_id.end() && it->second && it->second->magic == TS_REGION_MAGIC)
            mr = it->second;
    }
    if (!mr)
        pyl_error(vm, EXC_VALUE, "condition bound lock is gone");
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    uint64_t captured = 0;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        captured = cc->seq;
        cc->waiters++;
    }
    TsCondWaiterGuard<std::remove_reference_t<decltype(*park)>> cwg{cc, park.get()};
    bool rec = false;
    uint32_t saved_depth = 0;
    if (!ts_cond_bound_release(vm, mr, me, rec, saved_depth))
        pyl_error(vm, EXC_RUNTIME, "cannot wait on un-acquired Condition lock");
    TsCondRelockGuard crg{vm, mr, me, rec, saved_depth};
    int wr = 0;
    {
        std::unique_lock<std::mutex> lk(park->mu);
        wr = ts_park_wait(vm, *park, lk, to, [&] { return cc->seq != captured || cc->wake_credits > 0; });
        if (wr == 1 && cc->seq == captured && cc->wake_credits > 0)
            cc->wake_credits--;
        else if (wr == 1 && cc->seq != captured && cc->wake_credits > 0)
            park->cv.notify_one();
        if (cc->waiters > 0)
            cc->waiters--;
        if (cc->wake_credits > cc->waiters)
            cc->wake_credits = cc->waiters;
        cwg.active = false;
    }
    crg.active = false;
    int ra = ts_cond_bound_reacquire(vm, mr, me);
    if (ra == 1 && rec) {
        auto mpark = ts_get_park(mr);
        std::lock_guard<std::mutex> lk(mpark->mu);
        TsRecursiveMutexCtrl *mc = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
        if (mc->state == 1 && mc->owner_token == me)
            mc->depth = saved_depth;
    }
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    if (ra == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    if (ra != 1)
        pyl_error(vm, EXC_RUNTIME, "condition lock reacquire failed");
    if (wr == 1)
        return VAL_TRUE;
    return VAL_FALSE;
}

Value m_ts_sync_cond_notify(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t n = 1;
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "condition.notify() takes at most 1 argument (%d given)", nargs - 1);
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &n))
            pyl_error(vm, EXC_TYPE, "condition notify count must be an integer");
        if (n < 0)
            pyl_error(vm, EXC_VALUE, "condition notify count must be >= 0");
    }
    SharedObj *s = ts_self_obj(vm, "condition.notify", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    if (n > 0 && cc->waiters > cc->wake_credits) {
        uint64_t avail = (uint64_t)(cc->waiters - cc->wake_credits);
        uint64_t grant = (uint64_t)n < avail ? (uint64_t)n : avail;
        cc->wake_credits += grant;
        if (grant == 1) {
            park->cv.notify_one();
        } else if (grant >= 64) {
            park->cv.notify_all();
        } else {
            for (uint64_t i = 0; i < grant; i++)
                park->cv.notify_one();
        }
    }
    return VAL_NONE;
}

Value m_ts_sync_cond_notify_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "condition.notify_all", 0);
    SharedObj *s = ts_self_obj(vm, "condition.notify_all", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    cc->seq++;
    cc->wake_credits = 0;
    park->cv.notify_all();
    return VAL_NONE;
}

template <typename ParkT> struct TsBarrierWaitGuard {
    std::unique_lock<std::mutex> &lk;
    TsBarrierCtrl *c = nullptr;
    ParkT *park = nullptr;
    bool active = true;
    ~TsBarrierWaitGuard() {
        if (!active)
            return;
        if (!lk.owns_lock())
            lk.lock();
        if (c->waiting > 0)
            c->waiting--;
        c->arrived = 0;
        c->broken = 1;
        c->generation++;
        park->cv.notify_all();
    }
};

Value m_ts_sync_barrier_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "barrier.wait");
    SharedObj *s = ts_self_obj(vm, "barrier.wait", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->broken)
        return VAL_FALSE;
    uint32_t idx = c->arrived++;
    if (c->arrived == c->parties) {
        c->arrived = 0;
        c->generation++;
        park->cv.notify_all();
        return pyl_int(vm, (int64_t)idx);
    }
    uint32_t mygen = c->generation;
    c->waiting++;
    TsBarrierWaitGuard<std::remove_reference_t<decltype(*park)>> bwg{lk, c, park.get()};
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->broken != 0 || c->generation != mygen; });
    bwg.active = false;
    if (wr == 1) {
        bool broken = c->broken != 0;
        c->waiting--;
        if (broken)
            return VAL_FALSE;
        return pyl_int(vm, (int64_t)idx);
    }
    // 超时或 shutdown：标记 broken 唤醒其他等待者
    c->waiting--;
    c->arrived = 0;
    c->broken = 1;
    c->generation++;
    park->cv.notify_all();
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_barrier_reset(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "barrier.reset", 0);
    SharedObj *s = ts_self_obj(vm, "barrier.reset", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    if (c->waiting == 0) {
        c->arrived = 0;
        c->broken = 0;
        c->generation++;
    } else {
        c->arrived = 0;
        c->broken = 1;
        c->generation++;
        park->cv.notify_all();
    }
    return VAL_NONE;
}

Value m_ts_sync_barrier_parties(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "barrier.parties", 0);
    SharedObj *s = ts_self_obj(vm, "barrier.parties", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return pyl_int(vm, (int64_t)c->parties);
}

Value m_ts_sync_barrier_broken(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "barrier.broken", 0);
    SharedObj *s = ts_self_obj(vm, "barrier.broken", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->broken != 0 ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_sync_latch_count_down(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t n = 1;
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "latch.count_down() takes at most 1 argument (%d given)", nargs - 1);
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &n))
            pyl_error(vm, EXC_TYPE, "latch count_down value must be an integer");
        if (n <= 0)
            pyl_error(vm, EXC_VALUE, "latch count_down value must be > 0");
    }
    SharedObj *s = ts_self_obj(vm, "latch.count_down", SHARED_KIND_LATCH);
    ThreadSharedRegion *r = ts_region_of(s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if ((uint64_t)n > (uint64_t)c->remaining)
            bad = true;
        else {
            c->remaining -= (uint32_t)n;
            if (c->remaining == 0)
                park->cv.notify_all();
        }
    }
    if (bad)
        pyl_error(vm, EXC_VALUE, "latch count_down exceeds remaining count");
    return VAL_NONE;
}

Value m_ts_sync_latch_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "latch.wait");
    SharedObj *s = ts_self_obj(vm, "latch.wait", SHARED_KIND_LATCH);
    ThreadSharedRegion *r = ts_region_of(s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->remaining == 0)
        return VAL_TRUE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->remaining == 0; });
    if (wr == 1)
        return VAL_TRUE;
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

Value m_ts_sync_latch_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "latch.count", 0);
    SharedObj *s = ts_self_obj(vm, "latch.count", SHARED_KIND_LATCH);
    ThreadSharedRegion *r = ts_region_of(s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return pyl_int(vm, (int64_t)c->remaining);
}

Value m_ts_sync_counter_load(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "counter.load", 0);
    SharedObj *s = ts_self_obj(vm, "counter.load", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    int64_t v = std::atomic_ref<int64_t>(c->value).load(std::memory_order_seq_cst);
    return pyl_int(vm, v);
}

Value m_ts_sync_counter_store(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "counter.store() missing required argument 'value'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "counter.store() takes 1 argument (%d given)", nargs - 1);
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(1), &v))
        pyl_error(vm, EXC_TYPE, "counter value must be an integer");
    SharedObj *s = ts_self_obj(vm, "counter.store", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    std::atomic_ref<int64_t>(c->value).store(v, std::memory_order_seq_cst);
    return VAL_NONE;
}

Value m_ts_sync_counter_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "counter.add() takes at most 1 argument (%d given)", nargs - 1);
    int64_t delta = 1;
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &delta))
            pyl_error(vm, EXC_TYPE, "counter delta must be an integer");
    }
    SharedObj *s = ts_self_obj(vm, "counter.add", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    int64_t oldv = std::atomic_ref<int64_t>(c->value).fetch_add(delta, std::memory_order_seq_cst);
    return pyl_int(vm, oldv);
}

Value m_ts_sync_counter_exchange(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "counter.exchange() missing required argument 'value'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "counter.exchange() takes 1 argument (%d given)", nargs - 1);
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(1), &v))
        pyl_error(vm, EXC_TYPE, "counter value must be an integer");
    SharedObj *s = ts_self_obj(vm, "counter.exchange", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    int64_t oldv = std::atomic_ref<int64_t>(c->value).exchange(v, std::memory_order_seq_cst);
    return pyl_int(vm, oldv);
}

Value m_ts_sync_counter_cas(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "counter.cas() missing required arguments 'old' and 'new'");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "counter.cas() takes 2 arguments (%d given)", nargs - 1);
    int64_t oldv = 0, newv = 0;
    if (!v_as_int64(vm, ARG(1), &oldv) || !v_as_int64(vm, ARG(2), &newv))
        pyl_error(vm, EXC_TYPE, "counter cas values must be integers");
    SharedObj *s = ts_self_obj(vm, "counter.cas", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    bool ok = std::atomic_ref<int64_t>(c->value).compare_exchange_strong(oldv, newv,
                                                                          std::memory_order_seq_cst);
    return ok ? VAL_TRUE : VAL_FALSE;
}

#undef TSARG

} // namespace pyl

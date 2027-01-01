// blocking_mod.cpp — NATIVE_BLOCKING Worker 池接线、任务表与 await 轮询支持

#include "stdlib_internal.h"
#include "../core/fiber_worker.h"
#include "../core/fiber_event.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <thread>
#include <unordered_map>

namespace pyl {

struct BlockingJob {
    BlockingNativeFn fn = nullptr;
    uint32_t nargs = 0;
    Value args[8] = {VAL_NONE, VAL_NONE, VAL_NONE, VAL_NONE, VAL_NONE, VAL_NONE, VAL_NONE, VAL_NONE};
};

struct BlockingEntry {
    uint8_t state = 0; // 0=pending 1=completed 2=failed
    uint64_t result = 0;
    int error = 0;
    uint64_t target_id = 0;
    uint32_t target_gen = 0;
};

struct BlockingState {
    std::mutex mu;
    std::unordered_map<uint64_t, BlockingEntry> tasks;
    std::deque<uint64_t> ready; // 已完成 task_id（_take_ready 顺序消费）
    uint64_t pump_id = 0;
    uint32_t pump_gen = 0;
    // 调度器事件队列的非拥有观察句柄（pump 登记时由 VM 线程取得；worker 只经它投递）。
    // 队列属于 VMEventDispatcher：vm_destroy 先 pyl_blocking_destroy 再 pyl_event_destroy，句柄恒先于队列失效。
    ExternalEventQueue *event_queue = nullptr;
    void *wake = nullptr; // origin VM AioWake 引用（asyncio 空闲 poll 唤醒）
    uint64_t next_id = 1;
    FiberWorkerPool pool{4, 1024};
    bool started = false;
};

static BlockingState *blocking_state(VM &vm) {
    if (!vm.blocking_rt) {
        // 局部 unique_ptr 持有到写入 VM 状态槽为止：warm/ref 期间抛错不泄漏状态对象。
        std::unique_ptr<BlockingState> st(new BlockingState());
        if (vm.fiber_limits.max_native_queue)
            st->pool.set_max_queue(vm.fiber_limits.max_native_queue);
        void *w = pyl_aio_warm(vm);
        if (w) {
            pyl_aio_wake_ref(w);
            st->wake = w;
        }
        vm.blocking_rt = st.release();
    }
    return (BlockingState *)vm.blocking_rt;
}

// arg 是提交方经 FiberWorkerPool 透传的回调参数（void* 入口）：此处一次性取回 BlockingJob 所有权，
// 由局部 unique_ptr 在所有出口释放。
static void blocking_job_run(void *arg, void **result, int *errp) {
    std::unique_ptr<BlockingJob> job((BlockingJob *)arg);
    Value out = VAL_NONE;
    int err = 0;
    if (!job || !job->fn)
        err = 2;
    else
        err = job->fn(job->args, job->nargs, &out);
    // Worker 只允许返回立即数（指针值不得跨线程回到 VM）
    if (err == 0 && v_is_ptr(out))
        err = 3;
    *result = (void *)(uintptr_t)(err == 0 ? out : VAL_NONE);
    *errp = err;
}

static void blocking_job_done(uint64_t task_id, bool ok, void *result, int error, void *ud) {
    BlockingState *st = (BlockingState *)ud;
    uint64_t out = (uint64_t)(uintptr_t)result;
    uint64_t pid = 0;
    uint32_t pgen = 0;
    void *wake = nullptr;
    ExternalEventQueue *event_queue = nullptr;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        auto it = st->tasks.find(task_id);
        if (it == st->tasks.end())
            return;
        it->second.state = ok ? 1 : 2;
        it->second.result = out;
        it->second.error = ok ? 0 : (error ? error : 1);
        st->ready.push_back(task_id);
        pid = st->pump_id;
        pgen = st->pump_gen;
        wake = st->wake;
        event_queue = st->event_queue;
        // 无 pump 时仍保留原 target 字段用于旧事件路径（脚本侧不再依赖）
    }
    // worker 线程：只经 pump 登记时取得的队列句柄投递，不读 VM（vm.event_disp 无同步）。
    if (event_queue && pid)
        pyl_event_queue_post(*event_queue, pid, pgen, (uint8_t)FiberEventType::WAKE, 0, 0, 0);
    if (wake)
        pyl_aio_wake(wake);
}

Native *pyl_reg_blocking_native(VM &vm, Handle<Dict> target, const char *name, BlockingNativeFn fn,
                                uint32_t flags) {
    Native *n = pyl_reg_native(vm, target, name, nullptr);
    n->flags = flags | NF_BLOCKING;
    n->mode = NATIVE_BLOCKING;
    n->block_fn = fn;
    return n;
}

Value pyl_native_invoke(VM &vm, Native *n, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (!n)
        pyl_error(vm, EXC_TYPE, "native function is null");
    // P1：单 Native 调用预算/安全点 tick（长循环内部仍须显式 pyl_gc_poll；此处覆盖调用次数预算）
    if (vm.co && vm.co->green_mode)
        pyl_green_safepoint_tick(vm);
    if (n->mode != NATIVE_BLOCKING)
        return n->fn(vm, args_base, nargs, kw);
    if (!n->block_fn)
        pyl_error(vm, EXC_RUNTIME, "blocking native has no worker function");
    if (nargs < 0 || nargs > 8)
        pyl_error(vm, EXC_TYPE, "blocking native supports at most 8 positional arguments");
    if (kw) {
        bool has_kw = false;
        {
            NoGCGuard ng(vm); // 只读一次成员：不产生 GC 点
            Dict *kd = kw.raw(ng);
            has_kw = (kd && kd->elive != 0);
        }
        if (has_kw)
            pyl_error(vm, EXC_TYPE, "blocking native does not accept keyword arguments");
    }

    // job 由 unique_ptr 持有到提交成功为止；提交成功即移交 worker（blocking_job_run 释放）。
    std::unique_ptr<BlockingJob> job(new BlockingJob());
    job->fn = n->block_fn;
    job->nargs = (uint32_t)nargs;
    for (int i = 0; i < nargs; ++i) {
        Value v = vm.co->vs.slots[args_base + i];
        if (v_is_ptr(v))
            pyl_error(vm, EXC_TYPE, "blocking native only accepts immediate arguments");
        job->args[i] = v;
    }
    BlockingState *st = blocking_state(vm);
    if (vm.fiber_limits.max_native_queue)
        st->pool.set_max_queue(vm.fiber_limits.max_native_queue);
    if (!st->started) {
        if (!st->pool.start())
            pyl_error(vm, EXC_RUNTIME, "blocking worker pool failed to start");
        st->started = true;
    }
    uint64_t task_id = 0;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        task_id = st->next_id++;
        BlockingEntry e;
        e.target_id = vm.co ? vm.co->fiber_id : 0;
        e.target_gen = vm.co ? vm.co->fiber_generation : 0;
        st->tasks[task_id] = e;
    }
    if (!st->pool.submit(task_id, blocking_job_run, job.get(), blocking_job_done, st)) {
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->tasks.erase(task_id);
        }
        pyl_error(vm, EXC_RUNTIME, "blocking native worker queue full");
    }
    (void)job.release();
    // 若 script blocking 模块已加载，自动包装成可 await / gather 的协程；否则返回 task id。
    Value mv;
    if (dict_get_str_internal(vm, ::pyl::root_arg<Dict>(vm, vm.modules), pyl_str_c(vm, "blocking"), &mv) &&
        v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE) {
        Module *m = (Module *)v_ptr(mv);
        Value wrap;
        if (dict_get_str_internal(vm, ::pyl::root_arg<Dict>(vm, m->globals), pyl_str_c(vm, "_wrap"), &wrap) &&
            v_is_ptr(wrap)) {
            Root<Value> rwrap(vm, wrap);
            Value argv[1] = {pyl_int(vm, (int64_t)task_id)};
            return pyl_call(vm, rwrap.get(), argv, 1);
        }
    }
    return pyl_int(vm, (int64_t)task_id);
}

int pyl_blocking_poll(VM &vm, uint64_t task_id, uint64_t *out, int *err) {
    if (!vm.blocking_rt)
        return 2;
    BlockingState *st = (BlockingState *)vm.blocking_rt;
    std::lock_guard<std::mutex> lk(st->mu);
    auto it = st->tasks.find(task_id);
    if (it == st->tasks.end()) {
        if (err)
            *err = 2;
        return 2;
    }
    if (it->second.state == 0)
        return 0;
    int state = it->second.state;
    if (out)
        *out = it->second.result;
    if (err)
        *err = it->second.error;
    st->tasks.erase(it);
    if (st->ready.size() > st->tasks.size() * 2 + 64) {
        std::deque<uint64_t> compacted;
        for (uint64_t id : st->ready) {
            if (st->tasks.find(id) != st->tasks.end())
                compacted.push_back(id);
        }
        st->ready.swap(compacted);
    }
    return state;
}

namespace {
// 同步阻塞调用请求：refs 由调用方与 worker 各持一份（异常退出/取消时由 worker 收尾释放）。
// GreenThread 协作路径下由 worker 完成回调向 ExternalEventQueue 投递 FiberEvent(WAKE) 唤醒
// 挂在 GreenWait(mode=9) 上的当前 Fiber；非 GreenThread 仍走 condition_variable 阻塞等待。
struct SyncBlockReq {
    int (*fn)(void *) = nullptr;
    void *ud = nullptr;
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    int rc = 0;
    std::atomic<int> refs{2};
    std::atomic<bool> cancelled{false};
    bool async = false;
    uint64_t target_id = 0;
    uint32_t target_gen = 0;
    ExternalEventQueue *event_queue = nullptr;
    void *wake = nullptr;
};
static void sync_req_release(SyncBlockReq *req) {
    if (req && req->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete req;
}
static void sync_job_run(void *arg, void **result, int *errp) {
    SyncBlockReq *req = (SyncBlockReq *)arg;
    int rc = req && req->fn ? req->fn(req->ud) : -1;
    if (req) {
        std::lock_guard<std::mutex> lk(req->mu);
        req->rc = rc;
    }
    *result = nullptr;
    *errp = 0;
}
static void sync_job_done(uint64_t, bool, void *, int, void *ud) {
    SyncBlockReq *req = (SyncBlockReq *)ud;
    bool async = false;
    uint64_t tid = 0;
    uint32_t gen = 0;
    ExternalEventQueue *q = nullptr;
    void *wake = nullptr;
    {
        std::lock_guard<std::mutex> lk(req->mu);
        req->done = true;
        req->cv.notify_all(); // 非 GreenThread 等待者 / 取消与回退兜底
        async = req->async;
        tid = req->target_id;
        gen = req->target_gen;
        q = req->event_queue;
        wake = req->wake;
    }
    if (async) {
        // worker 线程只投递外部事件队列，不触碰 VM；取消或重试超限时主动退出避免死锁。
        if (q && tid) {
            for (int tries = 0; tries < 100 && !req->cancelled.load(std::memory_order_acquire); ++tries) {
                if (pyl_event_queue_post(*q, tid, gen, (uint8_t)FiberEventType::WAKE, 0, 0, 0))
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (wake)
            pyl_aio_wake(wake);
    }
    sync_req_release(req);
}
} // namespace

int pyl_blocking_run_sync(VM &vm, int (*fn)(void *), void *ud, int *err) {
    if (err)
        *err = 0;
    if (!fn) {
        if (err)
            *err = 1;
        return -1;
    }
    BlockingState *st = blocking_state(vm);
    if (vm.fiber_limits.max_native_queue)
        st->pool.set_max_queue(vm.fiber_limits.max_native_queue);
    if (!st->started) {
        if (!st->pool.start()) {
            if (err)
                *err = 1;
            return -1;
        }
        st->started = true;
    }
    Coroutine *cur = vm.co;
    bool green = cur && cur != &vm.main_co && cur->green_mode && !cur->stackless && cur->prev && cur->fiber_ctx &&
                 cur->no_switch_depth == 0 && !(vm.resume_top && vm.native_depth > vm.resume_top->native_depth);
    ExternalEventQueue *event_queue = nullptr;
    if (green) {
        if (cur->fiber_id == 0)
            pyl_event_register(vm, cur);
        event_queue = pyl_event_queue_handle(vm);
    }
    uint64_t task_id = 0;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        task_id = st->next_id++;
    }
    std::unique_ptr<SyncBlockReq> owner(new SyncBlockReq());
    SyncBlockReq *req = owner.get();
    req->fn = fn;
    req->ud = ud;
    if (green) {
        req->async = true;
        req->target_id = cur->fiber_id;
        req->target_gen = cur->fiber_generation;
        req->event_queue = event_queue;
        req->wake = st->wake;
    }
    if (!st->pool.submit(task_id, sync_job_run, req, sync_job_done, req)) {
        if (err)
            *err = 1;
        return -1;
    }
    owner.release(); // worker 持一份 ref；调用方持另一份
    int rc = -1;
    if (green) {
        for (;;) {
            int werr = 0;
            int wr = pyl_fiber_external_wait(vm, -1.0, &werr);
            if (wr >= 0) {
                std::lock_guard<std::mutex> lk(req->mu);
                if (req->done) {
                    rc = req->rc;
                    sync_req_release(req);
                    if (err)
                        *err = 0;
                    return rc;
                }
                // 虚假或无关 WAKE：worker 尚未写完 rc，继续等待直至 req->done。
                continue;
            }
            break;
        }
        // 取消/异常唤醒或不可挂起兜底：必须等 worker 完成后再返回，保证调用方栈上的
        // fn/ud（ABI blocking_call 同步契约）在 worker 运行期始终有效。
        req->cancelled.store(true, std::memory_order_release);
        {
            std::unique_lock<std::mutex> lk(req->mu);
            req->cv.wait(lk, [&] { return req->done; });
            rc = req->rc;
        }
        sync_req_release(req);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return -1;
        }
        if (err)
            *err = 0;
        return rc;
    }
    {
        std::unique_lock<std::mutex> lk(req->mu);
        req->cv.wait(lk, [&] { return req->done; });
        rc = req->rc;
    }
    sync_req_release(req);
    if (err)
        *err = 0;
    return rc;
}

void pyl_blocking_set_queue_limit(VM &vm, uint64_t limit) {
    if (vm.blocking_rt)
        ((BlockingState *)vm.blocking_rt)->pool.set_max_queue((size_t)limit);
}

void pyl_blocking_destroy(VM &vm) {
    if (!vm.blocking_rt)
        return;
    // 先摘 VM 状态槽，再由局部 unique_ptr 释放：清理期间抛错也不留悬垂槽、不泄漏。
    std::unique_ptr<BlockingState> st((BlockingState *)vm.blocking_rt);
    vm.blocking_rt = nullptr;
    st->pool.shutdown();
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->tasks.clear();
        st->ready.clear();
    }
    if (st->wake) {
        pyl_aio_wake_unref(st->wake);
        st->wake = nullptr;
    }
}

// ---- _blocking 模块（测试/宿主演示用阻塞 Worker 函数）----
static int block_delay_fn(const Value *args, uint32_t nargs, Value *out) {
    if (nargs < 1 || !v_is_int(args[0]))
        return 2;
    int64_t ms = v_int(args[0]);
    if (ms < 0)
        return 3;
    if (ms > 30000)
        ms = 30000;
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    *out = nargs >= 2 ? args[1] : VAL_NONE;
    return 0;
}

static Value bl_poll(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_blocking._poll(task_id)");
    Value idv = vm.co->vs.slots[args_base];
    if (!v_is_int(idv))
        pyl_error(vm, EXC_TYPE, "_blocking._poll(task_id): int expected");
    uint64_t out = 0;
    int err = 0;
    int st = pyl_blocking_poll(vm, (uint64_t)v_int(idv), &out, &err);
    Value vals[2];
    vals[0] = pyl_int(vm, st);
    if (st == 1)
        vals[1] = (Value)out;
    else if (st == 2)
        vals[1] = pyl_int(vm, err);
    else
        vals[1] = VAL_NONE;
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}

static Value bl_take_ready(VM &vm, uint32_t, int, Handle<Dict>) {
    if (!vm.blocking_rt)
        return VAL_NONE;
    BlockingState *st = (BlockingState *)vm.blocking_rt;
    uint64_t tid = 0;
    int state = 0;
    uint64_t out = 0;
    int err = 0;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        for (;;) {
            if (st->ready.empty())
                return VAL_NONE;
            tid = st->ready.front();
            st->ready.pop_front();
            auto it = st->tasks.find(tid);
            if (it == st->tasks.end())
                continue; // 已被 _poll 消费
            if (it->second.state == 0)
                continue;
            state = it->second.state;
            out = it->second.result;
            err = it->second.error;
            st->tasks.erase(it);
            break;
        }
    }
    Value vals[3];
    vals[0] = pyl_int(vm, (int64_t)tid);
    vals[1] = pyl_int(vm, state);
    vals[2] = state == 1 ? (Value)out : pyl_int(vm, err);
    return v_ptrv(pyl_new_tuple(vm, vals, 3));
}

static Value bl_set_pump(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_blocking._set_pump(fiber_id, generation)");
    uint64_t fid = v_is_int(vm.co->vs.slots[args_base]) ? (uint64_t)v_int(vm.co->vs.slots[args_base]) : 0;
    uint64_t gen = v_is_int(vm.co->vs.slots[args_base + 1]) ? (uint64_t)v_int(vm.co->vs.slots[args_base + 1]) : 0;
    // 队列句柄只能在 VM 线程取得：先取再进锁（取消登记 fid=0 时清掉句柄）。
    ExternalEventQueue *event_queue = fid ? pyl_event_queue_handle(vm) : nullptr;
    BlockingState *st = fid ? blocking_state(vm) : (BlockingState *)vm.blocking_rt;
    if (st) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->pump_id = fid;
        st->pump_gen = (uint32_t)gen;
        st->event_queue = event_queue;
    }
    return VAL_NONE;
}

void rt_register_blocking(VM &vm) {
    Module *m = stdlib_new_module(vm, "_blocking");
    pyl_reg_blocking_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "run_delay", block_delay_fn,
                            NF_BLOCKING);
    stdlib_mod_fn(vm, m, "_poll", bl_poll);
    stdlib_mod_fn(vm, m, "_take_ready", bl_take_ready);
    stdlib_mod_fn(vm, m, "_set_pump", bl_set_pump);
}

} // namespace pyl

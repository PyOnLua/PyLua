// executor_mod.cpp — _fiber_executor 原生内核（常驻 worker VM 线程池 + thread_shared 任务队列）
// 跨线程只传序列化字节/纯 C++ 数据；结果存源 VM 侧完成表，FiberEvent WAKE 唤醒 pump fiber，
// 同时 AioWake 唤醒 asyncio 空闲循环。脚本前端 stdlib/executor.pyl。

#include "stdlib_internal.h"
#include "../core/fiber_event.h"
#include "../core/thread_shared_internal.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pyl {

struct CompletedEnt {
    uint64_t task_id = 0;
    bool ok = false;
    std::string payload;
};

struct ExecutorCore {
    uint64_t id = 0;
    uint32_t max_payload = 0;
    uint32_t queue_slot_size = 0;
    // 任务队列属主（thread_shared 队列的 C 句柄，自定义删除器 RAII）；worker 侧经注册表借用。
    struct QueueDeleter {
        void operator()(void *q) const noexcept {
            if (q)
                pyl_ts_internal_queue_destroy(q);
        }
    };
    std::unique_ptr<void, QueueDeleter> queue;
    std::string script_dir;
    std::vector<std::thread> workers;
    std::mutex mu;
    std::mutex join_mu;
    std::condition_variable job_cv;
    std::condition_variable comp_cv;
    uint32_t pending_jobs = 0;
    bool stopping = false;
    bool stopped = false;
    bool broken = false;
    bool destroyed = false;
    uint64_t next_task_id = 1;
    uint64_t pump_id = 0;
    uint32_t pump_gen = 0;
    // 调度器事件队列的非拥有观察句柄（set_pump 时由 VM 线程取得；worker 只经它投递）。
    // 队列属于 VMEventDispatcher：vm_destroy 先 pyl_fiber_executor_destroy 再 pyl_event_destroy。
    ExternalEventQueue *event_queue = nullptr;
    // origin VM AioWake 引用（pyl_aio_warm + pyl_aio_wake_ref 取得；RAII 释放引用）。
    struct WakeReleaser {
        void operator()(void *w) const noexcept {
            if (w)
                pyl_aio_wake_unref(w);
        }
    };
    std::unique_ptr<void, WakeReleaser> aio_wake;
    std::deque<CompletedEnt> completed;

    ExecutorCore() = default;
    ExecutorCore(const ExecutorCore &) = delete;
    ExecutorCore &operator=(const ExecutorCore &) = delete;
    ~ExecutorCore(); // 定义在 ex_stop_and_join 之后：属主销毁执行器的唯一收口
};

namespace {

struct ExRegistry {
    std::mutex mu;
    std::unordered_map<uint64_t, std::shared_ptr<ExecutorCore>> cores;
    uint64_t next_id = 1;
};

static ExRegistry &ex_reg() {
    // 故意泄漏到进程结束，避免静态析构顺序问题。
    static ExRegistry *r = new ExRegistry();
    return *r;
}

struct FiberExecRuntime {
    VM *vm = nullptr; // 非拥有：回指源 VM
    std::unordered_map<uint64_t, std::shared_ptr<ExecutorCore>> cores; // 属主
};

static std::shared_ptr<ExecutorCore> ex_find(uint64_t id) {
    ExRegistry &reg = ex_reg();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.cores.find(id);
    return it == reg.cores.end() ? nullptr : it->second;
}

static void ex_wake_origin(ExecutorCore &core) {
    uint64_t pid = 0;
    uint32_t pgen = 0;
    void *wake = nullptr;
    ExternalEventQueue *event_queue = nullptr;
    {
        std::lock_guard<std::mutex> lk(core.mu);
        if (core.stopping || core.destroyed)
            return;
        pid = core.pump_id;
        pgen = core.pump_gen;
        wake = core.aio_wake.get();
        event_queue = core.event_queue;
    }
    // 可能从 worker 线程调用：只经 set_pump 登记时取得的队列句柄投递，不读 VM（vm.event_disp 无同步）。
    if (event_queue && pid)
        pyl_event_queue_post(*event_queue, pid, pgen, (uint8_t)FiberEventType::WAKE, 0, 0, 0);
    if (wake)
        pyl_aio_wake(wake);
}

struct WorkerStart {
    ExecutorCore *core = nullptr; // 非拥有：源 VM 销毁执行器前必先 join 本 worker
    uint64_t exec_id = 0;
    std::string script_dir;
};

// worker VM 属主（vm_create/vm_destroy 是 C API 的一对出入口）。
struct WorkerVmDeleter {
    void operator()(VM *v) const noexcept { vm_destroy(v); }
};

// ws 由 unique_ptr 持有：线程构造失败时随 thread 内部副本析构释放，启动成功后在本函数出口释放。
// worker VM 同样 RAII：保持“先销毁 worker VM、再通知源 VM 失败”的原有顺序。
static void worker_thread_entry(std::unique_ptr<WorkerStart> ws) {
    ExecutorCore *core = ws->core;
    std::unique_ptr<VM, WorkerVmDeleter> vm(vm_create());
    int rc = 2;
    if (vm) {
        if (!ws->script_dir.empty())
            pyl_set_script_dir(*vm, ws->script_dir.c_str());
        char src[256];
        snprintf(src, sizeof(src), "import executor\nexecutor._worker_loop(%llu)\n",
                 (unsigned long long)ws->exec_id);
        rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<executor-worker>");
        vm.reset();
    }
    if (rc != 0) {
        bool notify = false;
        {
            std::lock_guard<std::mutex> lk(core->mu);
            if (!core->stopping && !core->destroyed) {
                core->broken = true;
                core->comp_cv.notify_all();
                notify = true;
            }
        }
        if (notify)
            ex_wake_origin(*core);
    }
}

static void ex_stop_and_join(ExecutorCore &core, bool join) {
    {
        std::lock_guard<std::mutex> lk(core.mu);
        core.stopping = true;
    }
    core.job_cv.notify_all();
    if (join) {
        std::lock_guard<std::mutex> jl(core.join_mu);
        for (auto &t : core.workers) {
            if (t.joinable())
                t.join();
        }
        core.workers.clear();
        {
            std::lock_guard<std::mutex> lk(core.mu);
            core.stopped = true;
            core.comp_cv.notify_all();
        }
    }
}

static Value ex_make_result_tuple(VM &vm, bool ok, const std::string &payload) {
    if (payload.size() > 0xFFFFFFFFull)
        pyl_error(vm, EXC_MEMORY, "executor result too large");
    Value b = v_ptrv(pyl_new_bytes(vm, (const uint8_t *)payload.data(), (uint32_t)payload.size()));
    Root<Value> rb(vm, b);
    Value vok = pyl_int(vm, ok ? 1 : 0);
    Root<Value> rok(vm, vok);
    Value vals[2] = {rok.get(), rb.get()};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}

// ---------------- 原生模块函数 ----------------
static uint64_t arg_u64(VM &vm, uint32_t ab, int nargs, int idx, uint64_t def) {
    if (idx >= nargs)
        return def;
    Value v = vm.co->vs.slots[ab + idx];
    if (v_is_int(v))
        return (uint64_t)v_int(v);
    return def;
}

static Value ex_create(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "executor create(workers, max_pending, slot_size)");
    if (!v_is_int(vm.co->vs.slots[ab]) || !v_is_int(vm.co->vs.slots[ab + 1]) ||
        !v_is_int(vm.co->vs.slots[ab + 2]))
        pyl_error(vm, EXC_TYPE, "executor create expects integer arguments");
    int64_t workers = v_int(vm.co->vs.slots[ab]);
    int64_t max_pending = v_int(vm.co->vs.slots[ab + 1]);
    int64_t max_payload = v_int(vm.co->vs.slots[ab + 2]);
    if (workers < 1 || workers > 256)
        pyl_error(vm, EXC_VALUE, "executor workers must be in [1, 256]");
    if (max_pending < 1 || max_pending > (1 << 20))
        pyl_error(vm, EXC_VALUE, "executor max_pending must be in [1, 2^20]");
    if (max_payload < 1 || max_payload > (1 << 24))
        pyl_error(vm, EXC_VALUE, "executor slot_size must be in [1, 16777216]");
    if (max_payload > 0xFFFFFFFFll - 8)
        pyl_error(vm, EXC_VALUE, "executor slot_size too large");
    uint32_t qslot = (uint32_t)max_payload + 8u; // 8B task_id 头
    // core 由 unique_ptr 持有到移交源 VM 的 FiberExecRuntime::cores 为止：任一失败出口（含 worker
    // 线程构造失败）都经 ~ExecutorCore 完成 join 与释放。
    auto core = std::make_shared<ExecutorCore>();
    core->max_payload = (uint32_t)max_payload;
    core->queue_slot_size = qslot;
    core->script_dir = vm.script_dir ? vm.script_dir : "";
    core->queue.reset(pyl_ts_internal_queue_create(vm, (uint32_t)max_pending, qslot));
    core->aio_wake.reset(pyl_aio_warm(vm));
    if (core->aio_wake)
        pyl_aio_wake_ref(core->aio_wake.get());
    ExRegistry &reg = ex_reg();
    uint64_t exec_id = 0;
    {
        std::lock_guard<std::mutex> lk(reg.mu);
        exec_id = reg.next_id++;
        if (exec_id == 0)
            exec_id = reg.next_id++;
        core->id = exec_id;
        reg.cores[exec_id] = core;
    }
    bool failed = false;
    try {
        for (int64_t i = 0; i < workers; ++i) {
            std::unique_ptr<WorkerStart> ws(new WorkerStart());
            ws->core = core.get();
            ws->exec_id = exec_id;
            ws->script_dir = core->script_dir;
            core->workers.emplace_back(worker_thread_entry, std::move(ws));
        }
    } catch (...) {
        failed = true;
    }
    if (failed) {
        ex_stop_and_join(*core, true);
        {
            std::lock_guard<std::mutex> lk(reg.mu);
            reg.cores.erase(exec_id);
        }
        core.reset(); // ~ExecutorCore：join 幂等；随后释放 AioWake 引用与任务队列
        pyl_throw_oom(vm, 1024);
    }
    FiberExecRuntime *rt = (FiberExecRuntime *)vm.fiber_exec_rt;
    if (!rt) {
        rt = new FiberExecRuntime();
        rt->vm = &vm;
        vm.fiber_exec_rt = rt;
    }
    rt->cores[exec_id] = std::move(core);
    return pyl_int(vm, (int64_t)exec_id);
}

static Value ex_submit(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "executor submit(exec_id, payload)");
    int64_t idv = 0;
    if (!v_as_int64(vm, vm.co->vs.slots[ab], &idv) || idv <= 0)
        pyl_error(vm, EXC_TYPE, "executor id must be an integer");
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    if (!pyl_buffer_view(vm, vm.co->vs.slots[ab + 1], &p, &n))
        pyl_error(vm, EXC_TYPE, "executor payload must be bytes-like");
    std::shared_ptr<ExecutorCore> core = ex_find((uint64_t)idv);
    if (!core)
        pyl_error(vm, EXC_RUNTIME, "executor is closed");
    if (n > core->max_payload)
        pyl_error(vm, EXC_VALUE, "executor task payload exceeds slot_size");
    std::string frame;
    try {
        frame.resize((size_t)n + 8u);
    } catch (...) {
        pyl_throw_oom(vm, (size_t)n + 8u);
    }
    if (n && p)
        memcpy(&frame[8], p, n);
    // 锁内只做判定并入队：pyl_error 会分配、可触发 GC（终结器里再 submit 同一执行器会对非递归锁
    // 自锁死），一律出锁后再抛。
    enum { OK = 0, SHUT_DOWN, BROKEN, TOO_LARGE, QUEUE_FULL } outcome = OK;
    uint64_t tid = 0;
    {
        std::lock_guard<std::mutex> lk(core->mu);
        if (core->stopping || core->destroyed) {
            outcome = SHUT_DOWN;
        } else if (core->broken) {
            outcome = BROKEN;
        } else {
            tid = core->next_task_id;
            memcpy(&frame[0], &tid, 8);
            int rc = pyl_ts_internal_queue_push(core->queue.get(), (const uint8_t *)frame.data(),
                                                (uint32_t)frame.size());
            if (rc == 0) {
                core->next_task_id = tid + 1;
                core->pending_jobs++;
                core->job_cv.notify_one();
            } else if (rc == 2) {
                outcome = TOO_LARGE;
            } else {
                outcome = QUEUE_FULL; // 队列满
            }
        }
    }
    if (outcome == SHUT_DOWN)
        pyl_error(vm, EXC_RUNTIME, "executor is shut down");
    if (outcome == BROKEN)
        pyl_error(vm, EXC_RUNTIME, "executor worker failed");
    if (outcome == TOO_LARGE)
        pyl_error(vm, EXC_VALUE, "executor task payload exceeds slot_size");
    if (outcome == QUEUE_FULL)
        return pyl_int(vm, 0);
    return pyl_int(vm, (int64_t)tid);
}

static Value ex_next_job(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "executor next_job(exec_id)");
    uint64_t exec_id = arg_u64(vm, ab, nargs, 0, 0);
    std::shared_ptr<ExecutorCore> core = ex_find(exec_id);
    if (!core)
        return VAL_NONE;
    uint64_t tid = 0;
    std::string payload;
    {
        std::unique_lock<std::mutex> lk(core->mu);
        for (;;) {
            if (core->broken)
                return VAL_NONE;
            if (core->pending_jobs == 0) {
                if (core->stopping)
                    return VAL_NONE;
                core->job_cv.wait(lk);
                continue;
            }
            std::string job;
            int rc = pyl_ts_internal_queue_pop(core->queue.get(), job);
            if (rc != 0) {
                // 理论上 pending_jobs 与队列一致；异常时让出以免忙等
                if (core->stopping && core->pending_jobs == 0)
                    return VAL_NONE;
                core->job_cv.wait_for(lk, std::chrono::milliseconds(1));
                continue;
            }
            if (core->pending_jobs > 0)
                core->pending_jobs--;
            if (job.size() < 8)
                continue;
            memcpy(&tid, job.data(), 8);
            payload.assign(job.data() + 8, job.size() - 8);
            break;
        }
    }
    Value b = v_ptrv(pyl_new_bytes(vm, (const uint8_t *)payload.data(), (uint32_t)payload.size()));
    Root<Value> rb(vm, b);
    Value vt = pyl_int(vm, (int64_t)tid);
    Root<Value> rt(vm, vt);
    Value vals[2] = {rt.get(), rb.get()};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}

static Value ex_complete(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 4)
        pyl_error(vm, EXC_TYPE, "executor complete(exec_id, task_id, ok, payload)");
    uint64_t exec_id = arg_u64(vm, ab, nargs, 0, 0);
    uint64_t tid = arg_u64(vm, ab, nargs, 1, 0);
    int64_t ok = v_is_int(vm.co->vs.slots[ab + 2]) ? v_int(vm.co->vs.slots[ab + 2]) : 0;
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    if (!pyl_buffer_view(vm, vm.co->vs.slots[ab + 3], &p, &n))
        pyl_error(vm, EXC_TYPE, "executor complete payload must be bytes-like");
    std::shared_ptr<ExecutorCore> core = ex_find(exec_id);
    if (!core)
        return VAL_NONE;
    CompletedEnt ent;
    ent.task_id = tid;
    ent.ok = (ok != 0);
    try {
        ent.payload.assign((const char *)p, (size_t)n);
    } catch (...) {
        ent.ok = false;
        ent.payload.clear();
    }
    {
        std::lock_guard<std::mutex> lk(core->mu);
        core->completed.push_back(std::move(ent));
        core->comp_cv.notify_all();
    }
    ex_wake_origin(*core);
    return VAL_NONE;
}

static Value ex_set_pump(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "executor set_pump(exec_id, fiber_id, generation)");
    uint64_t exec_id = arg_u64(vm, ab, nargs, 0, 0);
    uint64_t fid = arg_u64(vm, ab, nargs, 1, 0);
    uint64_t gen = arg_u64(vm, ab, nargs, 2, 0);
    std::shared_ptr<ExecutorCore> core = ex_find(exec_id);
    if (!core)
        return VAL_NONE;
    // 队列句柄只能在 VM 线程取得：先取再进锁（取消登记 fid=0 时清掉句柄）。
    ExternalEventQueue *event_queue = fid ? pyl_event_queue_handle(vm) : nullptr;
    std::lock_guard<std::mutex> lk(core->mu);
    core->pump_id = fid;
    core->pump_gen = (uint32_t)gen;
    core->event_queue = event_queue;
    return VAL_NONE;
}

static Value ex_take_one(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "executor take_one(exec_id)");
    uint64_t exec_id = arg_u64(vm, ab, nargs, 0, 0);
    std::shared_ptr<ExecutorCore> core = ex_find(exec_id);
    if (!core)
        return VAL_NONE;
    CompletedEnt ent;
    bool have = false;
    {
        std::lock_guard<std::mutex> lk(core->mu);
        if (!core->completed.empty()) {
            ent = std::move(core->completed.front());
            core->completed.pop_front();
            have = true;
        }
    }
    if (!have)
        return VAL_NONE;
    if (ent.payload.size() > 0xFFFFFFFFull)
        pyl_error(vm, EXC_MEMORY, "executor result too large");
    Value b = v_ptrv(pyl_new_bytes(vm, (const uint8_t *)ent.payload.data(), (uint32_t)ent.payload.size()));
    Root<Value> rb(vm, b);
    Value vt = pyl_int(vm, (int64_t)ent.task_id);
    Root<Value> rt(vm, vt);
    Value vok = pyl_int(vm, ent.ok ? 1 : 0);
    Root<Value> rok(vm, vok);
    Value vals[3] = {rt.get(), rok.get(), rb.get()};
    return v_ptrv(pyl_new_tuple(vm, vals, 3));
}

static Value ex_wait_result(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "executor wait_result(exec_id, task_id, timeout)");
    uint64_t exec_id = arg_u64(vm, ab, nargs, 0, 0);
    uint64_t tid = arg_u64(vm, ab, nargs, 1, 0);
    Value tv = vm.co->vs.slots[ab + 2];
    bool has_timeout = !(tv == VAL_NONE);
    double timeout_s = 0.0;
    if (has_timeout) {
        if (!v_as_double_chk(vm, tv, &timeout_s))
            pyl_error(vm, EXC_TYPE, "executor wait timeout must be a number or None");
        if (timeout_s < 0.0 || timeout_s != timeout_s)
            pyl_error(vm, EXC_VALUE, "executor wait timeout must be >= 0");
        if (timeout_s > 1e9)
            timeout_s = 1e9;
    }
    std::shared_ptr<ExecutorCore> core = ex_find(exec_id);
    if (!core)
        pyl_error(vm, EXC_RUNTIME, "executor is closed");
    CompletedEnt ent;
    bool have = false;
    bool not_done = false;
    bool broken = false;
    {
        std::unique_lock<std::mutex> lk(core->mu);
        double clamped_s = (has_timeout && timeout_s > 0.0) ? timeout_s : 0.0;
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::microseconds((int64_t)(clamped_s * 1e6));
        for (;;) {
            for (auto it = core->completed.begin(); it != core->completed.end(); ++it) {
                if (it->task_id == tid) {
                    ent = std::move(*it);
                    core->completed.erase(it);
                    have = true;
                    break;
                }
            }
            if (have)
                break;
            if (core->stopped || core->destroyed) {
                not_done = true;
                break;
            }
            if (core->broken) {
                // worker VM 启动失败/崩溃后不会再有结果：无超时的等待不得在此永久挂起。
                broken = true;
                break;
            }
            if (has_timeout) {
                if (timeout_s <= 0.0 || std::chrono::steady_clock::now() >= deadline) {
                    not_done = true;
                    lk.unlock();
                    pyl_error(vm, EXC_TIMEOUT, "executor result timeout");
                }
                core->comp_cv.wait_until(lk, deadline);
            } else {
                core->comp_cv.wait(lk);
            }
        }
    }
    if (broken)
        pyl_error(vm, EXC_RUNTIME, "executor worker failed");
    if (not_done || !have)
        pyl_error(vm, EXC_RUNTIME, "executor result unavailable");
    return ex_make_result_tuple(vm, ent.ok, ent.payload);
}

static Value ex_shutdown(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "executor shutdown(exec_id, wait)");
    uint64_t exec_id = arg_u64(vm, ab, nargs, 0, 0);
    int64_t wait = v_is_int(vm.co->vs.slots[ab + 1]) ? v_int(vm.co->vs.slots[ab + 1]) : 1;
    std::shared_ptr<ExecutorCore> core = ex_find(exec_id);
    if (!core)
        return VAL_NONE;
    ex_stop_and_join(*core, wait != 0);
    // 2026-12-25：wait 路径保留 core 到 Python 侧 _collect_completed() 取完结果；
    // 随后由 shutdown() 调 release(exec_id) 摘除（此前在此直接 erase，导致 shutdown 后
    // 已完成的 Future.result() 看不到 take_one 结果而报 "executor is closed"）。
    return VAL_NONE;
}

static Value ex_release(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "executor release(exec_id)");
    uint64_t exec_id = arg_u64(vm, ab, nargs, 0, 0);
    std::shared_ptr<ExecutorCore> core;
    {
        std::lock_guard<std::mutex> lk(ex_reg().mu);
        auto it = ex_reg().cores.find(exec_id);
        if (it != ex_reg().cores.end()) {
            core = it->second;
            ex_reg().cores.erase(it);
        }
    }
    if (vm.fiber_exec_rt) {
        auto *rt = (FiberExecRuntime *)vm.fiber_exec_rt;
        if (!core) {
            auto it = rt->cores.find(exec_id);
            if (it != rt->cores.end())
                core = it->second;
        }
        rt->cores.erase(exec_id);
    }
    if (core)
        ex_stop_and_join(*core, true);
    return VAL_NONE;
}

static Value ex_call(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "executor call(fn, args[, kwargs])");
    Value fv = vm.co->vs.slots[ab];
    Value av = vm.co->vs.slots[ab + 1];
    Value kv = nargs >= 3 ? vm.co->vs.slots[ab + 2] : VAL_NONE;
    std::vector<Value> items;
    if (av != VAL_NONE) {
        if (v_is_ptr(av) && v_ptr(av)->tt == T_LIST) {
            Root<List> rl(vm, (List *)v_ptr(av));
            NoGCGuard ng(vm); // 只读拷贝窗口：不产生 GC 点
            List *l = rl.raw(ng);
            items.assign(l->items, l->items + l->size);
        } else if (v_is_ptr(av) && v_ptr(av)->tt == T_TUPLE) {
            Root<Tuple> rtup(vm, (Tuple *)v_ptr(av));
            NoGCGuard ng(vm);
            Tuple *t = rtup.raw(ng);
            items.assign(t->items, t->items + t->len);
        } else {
            pyl_error(vm, EXC_TYPE, "executor call args must be a list or tuple");
        }
    }
    Root<Value> rf(vm, fv);
    if (kv == VAL_NONE)
        return pyl_call(vm, rf.get(), items.empty() ? nullptr : items.data(), (uint32_t)items.size());
    if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "executor call kwargs must be a dict or None");
    Root<Dict> rkw(vm, (Dict *)v_ptr(kv));
    return pyl_call_kw(vm, rf.get(), items.empty() ? nullptr : items.data(), (uint32_t)items.size(), rkw.handle());
}

static Value ex_mod_classes(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "mod_classes(module)");
    Value mv = vm.co->vs.slots[ab];
    if (!(v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE))
        pyl_error(vm, EXC_TYPE, "mod_classes expects module");
    Root<Module> pm(vm, (Module *)v_ptr(mv));
    Root<Dict> out(vm, pyl_new_dict(vm));
    for (uint32_t i = 0;; i++) {
        Value ek, ev;
        {
            // 单轮只读取槽（不产生 GC 点）；dict_set 可重入，故每轮经根槽重取 globals 现地址。
            NoGCGuard ng(vm);
            Dict *g = pm->globals;
            if (!g || i >= g->esize)
                break;
            ek = g->entries[i].k;
            ev = g->entries[i].v;
        }
        if (ek == VAL_UNDEF || ev == VAL_UNDEF)
            continue;
        if (v_is_ptr(ev) && v_ptr(ev)->tt == T_TYPE) {
            Root<Value> rek(vm, ek);
            Root<Value> rev(vm, ev);
            dict_set(vm, ::pyl::root_arg(vm, out), rek.get(), rev.get());
        }
    }
    return v_ptrv(out);
}

} // namespace

// 属主（源 VM）销毁执行器的唯一收口：先停并 join 全部 worker（它们经注册表/WorkerStart 持有本对象的
// 非拥有指针），随后成员按 RAII 释放 AioWake 引用与任务队列。调用方须先把执行器从 ExRegistry 摘除。
ExecutorCore::~ExecutorCore() { ex_stop_and_join(*this, true); }

// ---------------- 生命周期导出（pyl.h 声明） ----------------
void pyl_fiber_executor_destroy(VM &vm) {
    // 先摘 VM 状态槽，再由局部 unique_ptr 释放运行时状态。
    std::unique_ptr<FiberExecRuntime> rt((FiberExecRuntime *)vm.fiber_exec_rt);
    if (!rt)
        return;
    vm.fiber_exec_rt = nullptr;
    ExRegistry &reg = ex_reg();
    for (auto &kv : rt->cores) {
        ExecutorCore *core = kv.second.get();
        ex_stop_and_join(*core, true); // 先停/join 执行器 workers（会 post 事件/唤醒 aio），再销毁底座
        {
            std::lock_guard<std::mutex> lk(reg.mu);
            reg.cores.erase(kv.first);
        }
    }
    // ~ExecutorCore：join 幂等；随后释放 AioWake 引用与任务队列。
    rt->cores.clear();
}

void rt_register_fiber_executor(VM &vm) {
    Module *m = stdlib_new_module(vm, "_fiber_executor");
    stdlib_mod_fn(vm, m, "create", ex_create);
    stdlib_mod_fn(vm, m, "submit", ex_submit);
    stdlib_mod_fn(vm, m, "next_job", ex_next_job);
    stdlib_mod_fn(vm, m, "complete", ex_complete);
    stdlib_mod_fn(vm, m, "set_pump", ex_set_pump);
    stdlib_mod_fn(vm, m, "take_one", ex_take_one);
    stdlib_mod_fn(vm, m, "wait_result", ex_wait_result);
    stdlib_mod_fn(vm, m, "shutdown", ex_shutdown);
    stdlib_mod_fn(vm, m, "release", ex_release);
    stdlib_mod_fn(vm, m, "call", ex_call);
    stdlib_mod_fn(vm, m, "mod_classes", ex_mod_classes);
}

} // namespace pyl

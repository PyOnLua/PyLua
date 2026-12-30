#pragma once
// fiber_worker.h — Blocking Native 隔离 Worker 池（阶段10基础）
// 纯 C++ 数据/任务在 Worker 线程执行；完成后通过 completion 回调（VM 主线程可转
// ExternalEventQueue TASK_COMPLETED/TASK_FAILED）通知，不在 Worker 线程触碰 VM/GC 对象。

#include "fiber_event.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace pyl {

class FiberWorkerPool {
public:
    // 完成回调在 Worker 线程触发；payload 所有权交给接收方（已做纯 C++ 数据）。
    using Completion = void (*)(uint64_t task_id, bool ok, void *result, int error_code, void *ud);

    FiberWorkerPool(size_t max_workers = 4, size_t max_queue = 1024);
    ~FiberWorkerPool();

    FiberWorkerPool(const FiberWorkerPool &) = delete;
    FiberWorkerPool &operator=(const FiberWorkerPool &) = delete;

    bool start();
    // 返回 false：未启动/队列满（背压）。arg 是回调入口 fn 的不透明参数（C 风格 void* 入口）：池只
    // 透传、不解引用、不管理其生命周期——所有权约定由提交方与 fn 自定（如 blocking_mod 的 BlockingJob：
    // 提交成功即移交，fn 入口一次性接管并由 RAII 释放）。
    bool submit(uint64_t task_id, void (*fn)(void *, void **, int *), void *arg, Completion done, void *ud);
    void shutdown();
    void set_max_queue(size_t max_queue);
    bool running() const;

    size_t pending() const;
    size_t active() const;
    size_t completed() const;
    size_t rejected() const;
    size_t peak_queue() const;
    void on_task_done();

private:
    struct Task {
        uint64_t id = 0;
        void (*fn)(void *, void **, int *) = nullptr;
        void *arg = nullptr;
        Completion done = nullptr;
        void *ud = nullptr;
    };
    void worker_loop();

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Task> queue_;
    std::vector<std::thread> workers_;
    size_t max_workers_ = 4;
    size_t max_queue_ = 1024;
    size_t active_ = 0;
    size_t completed_ = 0;
    size_t rejected_ = 0;
    size_t peak_queue_ = 0;
    bool running_ = false;
    bool stopping_ = false;
};

} // namespace pyl

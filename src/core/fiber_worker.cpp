// fiber_worker.cpp — Blocking Native Worker 池实现

#include "fiber_worker.h"

namespace pyl {

FiberWorkerPool::FiberWorkerPool(size_t max_workers, size_t max_queue)
    : max_workers_(max_workers ? max_workers : 1), max_queue_(max_queue ? max_queue : 1) {}

FiberWorkerPool::~FiberWorkerPool() { shutdown(); }

bool FiberWorkerPool::start() {
    std::unique_lock<std::mutex> lk(mu_);
    if (running_)
        return true;
    stopping_ = false;
    running_ = true;
    try {
        for (size_t i = 0; i < max_workers_; ++i)
            workers_.emplace_back([this]() { worker_loop(); });
    } catch (...) {
        stopping_ = true;
        running_ = false;
        std::vector<std::thread> to_join;
        to_join.swap(workers_);
        lk.unlock();
        cv_.notify_all();
        for (auto &t : to_join) {
            if (t.joinable())
                t.join();
        }
        throw;
    }
    return true;
}

bool FiberWorkerPool::submit(uint64_t task_id, void (*fn)(void *, void **, int *), void *arg,
                             Completion done, void *ud) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_ || stopping_ || !fn) {
            rejected_++;
            return false;
        }
        if (queue_.size() >= max_queue_) {
            rejected_++; // 背压
            return false;
        }
        Task t;
        t.id = task_id;
        t.fn = fn;
        t.arg = arg;
        t.done = done;
        t.ud = ud;
        queue_.push_back(t);
        if (queue_.size() > peak_queue_)
            peak_queue_ = queue_.size();
    }
    cv_.notify_one();
    return true;
}

namespace {
struct WorkerActiveGuard {
    FiberWorkerPool *self = nullptr;
    ~WorkerActiveGuard() {
        if (self)
            self->on_task_done();
    }
};
} // namespace

void FiberWorkerPool::on_task_done() {
    std::lock_guard<std::mutex> lk(mu_);
    active_--;
    completed_++;
}

void FiberWorkerPool::worker_loop() {
    for (;;) {
        Task t;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this]() { return stopping_ || !queue_.empty(); });
            if (stopping_ && queue_.empty())
                return;
            t = queue_.front();
            queue_.pop_front();
            active_++;
        }
        WorkerActiveGuard ag{this};
        void *result = nullptr;
        int err = 0;
        t.fn(t.arg, &result, &err);
        if (t.done)
            t.done(t.id, err == 0, result, err, t.ud);
    }
}

void FiberWorkerPool::shutdown() {
    std::vector<std::thread> joiners;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!running_)
            return;
        stopping_ = true;
        running_ = false;
        joiners.swap(workers_);
    }
    cv_.notify_all();
    for (auto &t : joiners) {
        if (t.joinable())
            t.join();
    }
}

void FiberWorkerPool::set_max_queue(size_t max_queue) {
    std::lock_guard<std::mutex> lk(mu_);
    max_queue_ = max_queue ? max_queue : 1;
}

bool FiberWorkerPool::running() const {
    std::lock_guard<std::mutex> lk(mu_);
    return running_;
}
size_t FiberWorkerPool::pending() const {
    std::lock_guard<std::mutex> lk(mu_);
    return queue_.size();
}
size_t FiberWorkerPool::active() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_;
}
size_t FiberWorkerPool::completed() const {
    std::lock_guard<std::mutex> lk(mu_);
    return completed_;
}
size_t FiberWorkerPool::rejected() const {
    std::lock_guard<std::mutex> lk(mu_);
    return rejected_;
}
size_t FiberWorkerPool::peak_queue() const {
    std::lock_guard<std::mutex> lk(mu_);
    return peak_queue_;
}

} // namespace pyl

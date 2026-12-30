// fiber_event.cpp — 事件队列与定时器实现

#include "fiber_event.h"

#include <chrono>

namespace pyl {

ExternalEventQueue::~ExternalEventQueue() { close(); }

// push 即移交事件所有权：容量满或已关闭时形参析构释放 payload。
bool ExternalEventQueue::push(FiberEvent ev) {
    std::lock_guard<std::mutex> lk(mu_);
    if (closed_)
        return false;
    if (capacity_ && q_.size() >= capacity_) {
        dropped_++;
        return false;
    }
    q_.push_back(std::move(ev));
    approx_size_.store(q_.size(), std::memory_order_release);
    cv_.notify_one();
    return true;
}

bool ExternalEventQueue::wait_for_event(uint64_t timeout_ns) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!q_.empty())
        return true;
    if (timeout_ns == 0)
        return false;
    cv_.wait_for(lk, std::chrono::nanoseconds(timeout_ns), [this]() { return !q_.empty(); });
    return !q_.empty();
}

bool ExternalEventQueue::wait_for_event_indefinite() {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [this]() { return !q_.empty(); });
    return !q_.empty();
}

bool ExternalEventQueue::pop(FiberEvent &out) {
    std::lock_guard<std::mutex> lk(mu_);
    if (q_.empty())
        return false;
    out = std::move(q_.front());
    q_.pop_front();
    approx_size_.store(q_.size(), std::memory_order_release);
    return true;
}

size_t ExternalEventQueue::pop_all(std::vector<FiberEvent> &out) {
    std::lock_guard<std::mutex> lk(mu_);
    size_t n = q_.size();
    if (n == 0)
        return 0;
    out.reserve(out.size() + n);
    for (auto &ev : q_)
        out.push_back(std::move(ev));
    q_.clear();
    approx_size_.store(0, std::memory_order_release);
    return n;
}

size_t ExternalEventQueue::size() const {
    std::lock_guard<std::mutex> lk(mu_);
    return q_.size();
}
void ExternalEventQueue::set_capacity(size_t cap) {
    std::lock_guard<std::mutex> lk(mu_);
    capacity_ = cap;
}
uint64_t ExternalEventQueue::dropped() const {
    std::lock_guard<std::mutex> lk(mu_);
    return dropped_;
}
void ExternalEventQueue::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    q_.clear(); // 元素析构释放各自 payload
    approx_size_.store(0, std::memory_order_release);
}
void ExternalEventQueue::close() {
    std::lock_guard<std::mutex> lk(mu_);
    closed_ = true;
    q_.clear();
    approx_size_.store(0, std::memory_order_release);
    cv_.notify_all();
}

uint64_t TimerService::now_ns() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

void TimerService::bubble_up(size_t i) {
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (heap_[p].deadline_ns <= heap_[i].deadline_ns)
            break;
        std::swap(heap_[p], heap_[i]);
        i = p;
    }
}
void TimerService::bubble_down(size_t i) {
    for (;;) {
        size_t l = i * 2 + 1, r = l + 1, m = i;
        if (l < heap_.size() && heap_[l].deadline_ns < heap_[m].deadline_ns)
            m = l;
        if (r < heap_.size() && heap_[r].deadline_ns < heap_[m].deadline_ns)
            m = r;
        if (m == i)
            break;
        std::swap(heap_[i], heap_[m]);
        i = m;
    }
}
void TimerService::remove_cancelled() {
    size_t w = 0;
    for (size_t i = 0; i < heap_.size(); ++i) {
        if (!heap_[i].cancelled)
            heap_[w++] = heap_[i];
    }
    heap_.resize(w);
    cancelled_count_ = 0;
    for (size_t i = heap_.size() / 2; i > 0; --i)
        bubble_down(i - 1);
}

uint64_t TimerService::add(uint64_t delay_ns, uint64_t interval_ns, uint64_t now) {
    if (now == 0)
        now = now_ns();
    TimerEntry e;
    e.id = next_id_++;
    e.deadline_ns = (delay_ns > UINT64_MAX - now) ? UINT64_MAX : now + delay_ns;
    e.interval_ns = interval_ns;
    heap_.push_back(e);
    bubble_up(heap_.size() - 1);
    return e.id;
}

bool TimerService::cancel(uint64_t id) {
    for (auto &e : heap_) {
        if (e.id == id && !e.cancelled) {
            e.cancelled = true;
            ++cancelled_count_;
            if (cancelled_count_ >= 64 && cancelled_count_ * 2 >= heap_.size())
                remove_cancelled();
            return true;
        }
    }
    return false;
}

void TimerService::poll(uint64_t now, std::vector<TimerEntry> &out) {
    if (now == 0)
        now = now_ns();
    if (!heap_.empty() && (heap_.front().cancelled || (cancelled_count_ >= 64 && cancelled_count_ * 2 >= heap_.size()))) {
        remove_cancelled();
    }
    while (!heap_.empty() && heap_.front().deadline_ns <= now) {
        TimerEntry e = heap_.front();
        heap_[0] = heap_.back();
        heap_.pop_back();
        if (!heap_.empty())
            bubble_down(0);
        if (e.cancelled) {
            if (cancelled_count_ > 0)
                --cancelled_count_;
            continue;
        }
        out.push_back(e);
        if (e.interval_ns) {
            e.deadline_ns = (e.interval_ns > UINT64_MAX - now) ? UINT64_MAX : now + e.interval_ns;
            heap_.push_back(e);
            bubble_up(heap_.size() - 1);
        }
    }
}

size_t TimerService::size() const { return heap_.size(); }

bool TimerService::next_deadline(uint64_t &out) const {
    if (heap_.empty())
        return false;
    if (!heap_[0].cancelled) {
        out = heap_[0].deadline_ns;
        return true;
    }
    bool found = false;
    uint64_t best = 0;
    for (const auto &e : heap_) {
        if (e.cancelled)
            continue;
        if (!found || e.deadline_ns < best) {
            best = e.deadline_ns;
            found = true;
        }
    }
    if (found)
        out = best;
    return found;
}

} // namespace pyl

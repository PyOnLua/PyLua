#pragma once
// fiber_event.h — FiberEvent / Mailbox / WaitState / ExternalEventQueue / TimerService 基础
// 事件只由 VM 主线程修改 Fiber/FiberMailbox/WaitState；外部线程只向 ExternalEventQueue 提交。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "../mm/value.h"

namespace pyl {

enum class FiberEventType : uint8_t {
    WAKE = 0,
    CANCEL,
    THROW,
    TASK_COMPLETED,
    TASK_FAILED,
    CONFIG_CHANGED,
    USER_MESSAGE,
    TIMEOUT,
    INTERRUPT
};

struct FiberHandle {
    uint64_t id = 0;
    uint32_t generation = 0;
    bool valid() const { return id != 0; }
    bool operator==(const FiberHandle &o) const { return id == o.id && generation == o.generation; }
    bool operator!=(const FiberHandle &o) const { return !(*this == o); }
};

// 附加数据释放器：持创建时给定的释放函数（空 = 不拥有数据）。须定义在命名空间作用域——GCC 对
// “嵌套在属主类里的删除器类型”求值 is_default_constructible 得到 false，unique_ptr 的默认构造会被
// 判为不可用；也不可直接用函数指针做删除器（libstdc++ 不提供其默认构造）。
struct EventDataDeleter {
    void (*fn)(void *) = nullptr;
    void operator()(void *p) const noexcept {
        if (fn)
            fn(p);
    }
};

// 外部事件 payload 只放纯 C++ 数据/句柄；不得携带 VM Value/GCObject*。
// 附加数据（data）的所有权由 RAII 唯一持有：EventPayload 只移动不拷贝，析构经创建时给定的
// 释放函数回收；入队 / 入 mailbox 即移交所有权，原持有者不得再触碰。VM 主线程消费后负责释放或转换。
struct EventPayload {
    uint64_t a = 0; // task_id / config_version / message_id / error_code
    uint64_t b = 0; // wait_token / flags
    using Owner = std::unique_ptr<void, EventDataDeleter>;
    Owner data;

    EventPayload() = default;
    EventPayload(const EventPayload &) = delete;
    EventPayload &operator=(const EventPayload &) = delete;
    EventPayload(EventPayload &&) noexcept = default;
    EventPayload &operator=(EventPayload &&) noexcept = default;
    // 移交一份附加数据的唯一所有权（release 为空 = 不拥有）。
    void attach(void *p, void (*release)(void *)) noexcept { data = Owner(p, EventDataDeleter{release}); }
    void clear() noexcept {
        a = b = 0;
        data.reset();
    }
};

struct FiberEvent {
    FiberEventType type = FiberEventType::WAKE;
    FiberHandle target;
    uint64_t sequence = 0;
    uint64_t wait_token = 0;
    EventPayload payload;
    // 仅 VM 主线程在投递到 Mailbox 后写入（外部线程必须保持 VAL_NONE）；GC 扫描此槽。
    mm::Value vm_value = mm::VAL_NONE;
};

// 简单 FIFO Mailbox（VM 主线程独占；容量上限/背压由调用方检查）。事件只移动：push 即移交所有权。
struct FiberMailbox {
    std::deque<FiberEvent> events;
    uint32_t capacity = 0; // 0 = 无界（仅调试/早期）
    size_t dropped = 0;

    bool push(FiberEvent ev) {
        if (capacity && events.size() >= capacity) {
            dropped++;
            return false; // 形参析构时释放 payload
        }
        events.push_back(std::move(ev));
        return true;
    }
    bool empty() const { return events.empty(); }
    size_t size() const { return events.size(); }
    bool pop(FiberEvent &out) {
        if (events.empty())
            return false;
        out = std::move(events.front());
        events.pop_front();
        return true;
    }
    void clear() { events.clear(); } // 元素析构释放各自 payload
};

enum class WaitStatus : uint8_t { PENDING = 0, COMPLETED, CANCELLED };

enum class FiberWaitType : uint8_t {
    WAIT_NONE = 0,
    WAIT_FUTURE,
    WAIT_MESSAGE,
    WAIT_TIMER,
    WAIT_EVENT,
    WAIT_JOIN,
    WAIT_ANY_OF,
    WAIT_ALL,
    WAIT_SELECT,
    WAIT_QUEUE,
    WAIT_IO
};

enum class WaitCompleteKind : uint8_t { NONE = 0, COMPLETED, CANCELLED, TIMEOUT, FAILED };

// WaitNode 单次完成协议：注册 → 再检查源是否已完成 → 置 WAITING；完成只允许 PENDING→COMPLETED 一次。
struct WaitNode {
    FiberHandle fiber;
    uint64_t token = 0;
    WaitStatus status = WaitStatus::PENDING;
    WaitCompleteKind result_kind = WaitCompleteKind::NONE;
    uint64_t source_id = 0;
    uint64_t error_code = 0;
    uint64_t result_a = 0;
    uint64_t result_b = 0;
    EventPayload result;
};

struct FiberWaitState {
    FiberWaitType type = FiberWaitType::WAIT_NONE;
    uint64_t token = 0;
    uint32_t pending_count = 0;
    uint32_t completed_count = 0;
    std::vector<WaitNode *> sources;
    WaitCompleteKind result_kind = WaitCompleteKind::NONE;
    uint64_t result_a = 0;
    uint64_t result_b = 0;

    void clear() {
        sources.clear();
        type = FiberWaitType::WAIT_NONE;
        token = 0;
        pending_count = completed_count = 0;
        result_kind = WaitCompleteKind::NONE;
        result_a = result_b = 0;
    }
    // 尝试完成一个等待节点：仅 PENDING→COMPLETED 一次；token 不匹配/已取消返回 false。
    bool complete(WaitNode &node, uint64_t event_token, uint64_t a, uint64_t b,
                  WaitCompleteKind kind = WaitCompleteKind::COMPLETED) {
        if (node.status != WaitStatus::PENDING || node.token != event_token)
            return false;
        node.status = WaitStatus::COMPLETED;
        node.result_kind = kind;
        node.result_a = a;
        node.result_b = b;
        return true;
    }
    void cancel_node(WaitNode &node) {
        if (node.status == WaitStatus::PENDING)
            node.status = WaitStatus::CANCELLED;
    }
};

// 跨线程外部事件队列：MPSC 入口；可限容量；仅 VM 主线程消费。
class ExternalEventQueue {
public:
    explicit ExternalEventQueue(size_t capacity = 0) : capacity_(capacity) {}
    ~ExternalEventQueue();

    // 外部线程调用。容量满返回 false（背压）；payload 归队列所有。
    bool push(FiberEvent ev);
    // VM 主线程调用：取出一条（FIFO）。空返回 false。
    bool pop(FiberEvent &out);
    // VM 主线程调用：一次性取出全部待处理事件，减少锁与条件判断开销。
    size_t pop_all(std::vector<FiberEvent> &out);
    bool empty_fast() const noexcept { return approx_size_.load(std::memory_order_acquire) == 0; }
    size_t size() const;
    uint64_t dropped() const;
    void clear();
    void close();
    void set_capacity(size_t cap);
    // 调度器空闲等待：队列已有事件立即 true；否则最多等待 timeout_ns，被外部 push 唤醒。
    bool wait_for_event(uint64_t timeout_ns);
    // 无限等待直到有事件入队或队列已有事件（跨线程事件驱动的调度器空转）。
    bool wait_for_event_indefinite();

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<FiberEvent> q_;
    std::atomic<size_t> approx_size_{0};
    size_t capacity_ = 0;
    uint64_t dropped_ = 0;
    bool closed_ = false;
};

// 简单 TimerService：单调时钟 Min-Heap；单次/周期；取消；无每 Timer OS 线程。
class TimerService {
public:
    struct TimerEntry {
        uint64_t id = 0;
        uint64_t deadline_ns = 0;
        uint64_t interval_ns = 0; // 0=单次
        bool cancelled = false;
    };

    uint64_t add(uint64_t delay_ns, uint64_t interval_ns = 0, uint64_t now_ns = 0);
    bool cancel(uint64_t id);
    // 取出所有到期 timer（按 deadline 顺序）；now_ns=0 表示取当前 steady_clock。
    void poll(uint64_t now_ns, std::vector<TimerEntry> &out);
    size_t size() const;
    // 最近一个未取消 timer 的 deadline；无 timer 返回 false。
    bool next_deadline(uint64_t &out) const;
    static uint64_t now_ns();

private:
    uint64_t next_id_ = 1;
    size_t cancelled_count_ = 0;
    std::vector<TimerEntry> heap_;
    void bubble_up(size_t i);
    void bubble_down(size_t i);
    void remove_cancelled();
};

} // namespace pyl

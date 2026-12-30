#pragma once

#include "stdlib_internal.h"
#include "../core/fiber_event.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <thread>
#include <unordered_map>
#include <functional>
#include <utility>
#include <vector>
#include <string>

namespace pyl {

struct VMEventDispatcher {
    struct Entry {
        uint32_t generation = 0;
        Coroutine *co = nullptr;
    };
    std::shared_ptr<ExternalEventQueue> queue = std::make_shared<ExternalEventQueue>();
    std::unordered_map<uint64_t, Entry> registry;
    uint64_t next_fiber_id = 1;
    uint32_t next_generation = 1;
    uint64_t sequence = 0;
    uint64_t config_version = 0;
    bool dispatching = false;
};


enum GreenTraceEv : uint8_t {
    GT_RUN = 1,
    GT_PREEMPT = 2,
    GT_YIELD = 3,
    GT_WAIT = 4,
    GT_DONE = 5,
    GT_FAIL = 6,
    GT_TIMEOUT = 7,
    GT_SPAWN = 8,
    GT_CANCEL = 9,
    GT_DEADLOCK = 10
};

struct GreenWait {
    Coroutine *waiter = nullptr;
    uint8_t mode = 0; // 0=join, 1=wait_any, 2=wait_all, 3=sleep, 4=select
    std::vector<Coroutine *> targets;
    uint64_t token = 0;
    uint64_t deadline_ns = 0;
    uint64_t timer_id = 0;
    uint64_t queue_id = 0; // mode=5：原生 WaitQueue id
    uint64_t io_token = 0; // mode=7：aio 就绪登记 token
    intptr_t io_fd = 0;
    uint32_t io_mask = 0;
    WaitNode node;       // 等待注册节点（token/单次完成协议）
    FiberWaitState state; // WaitState 可观测协议（type/token/pending/completed/result）
};

struct GreenTimer {
    uint64_t id = 0;       // TimerService entry id
    uint32_t root_idx = 0; // vm fiber module _timer_roots 列表索引（[cb, args_list]）
};

struct GreenWaitQueue {
    std::deque<Coroutine *> waiters;
    bool external = false; // 可被跨线程 FiberEvent 唤醒的等待队列（调度器空闲时不得判死锁）
    bool active = false;   // 外部等待是否代表在途工作（false=休眠，不阻止 run() 返回）
};

struct GreenTraceEntry {
    uint64_t seq = 0;
    uint64_t fiber_id = 0;
    uint8_t event = 0;
    uint32_t arg = 0;
};

struct GreenRt {
    std::deque<Coroutine *> ready;
    std::vector<GreenWait> waits;
    std::vector<GreenTimer> timers_callbacks;
    std::vector<uint32_t> free_timer_roots;
    std::unordered_map<uint64_t, GreenWaitQueue> wait_queues;
    uint64_t next_queue_id = 1;
    uint32_t wq_since_sweep = 0; // 自上次空闲清扫以来新建的 WaitQueue 数（每 512 个清扫一次）
    uint64_t next_io_token = 0x4000000000000000ull; // Fiber IO 专属高命名空间
    TimerService timers;
    bool running = false;
    uint64_t next_token = 1;
    uint64_t ready_peak = 0;
    uint64_t completed = 0;
    uint64_t failed = 0;
    // P1 最小可观测性
    uint64_t yield_count = 0;
    uint64_t preempt_count = 0;
    uint64_t wait_count = 0;
    uint64_t timeout_count = 0;
    uint64_t context_switches = 0;
    uint64_t deadlock_count = 0;
    std::string deadlock_info;
    // P1 最小 Priority / Deterministic / Trace 支撑（不做完整 Replay/Span）
    uint64_t rng_state = 1;
    uint64_t aging_epoch = 0;
    uint32_t aging_interval = 8; // 每 8 次调度降低 1 级有效优先级（0=关闭 Aging）
    uint8_t deterministic = 0;
    uint8_t trace_enabled = 0;
    uint64_t trace_seq = 0;
    std::vector<GreenTraceEntry> trace;
};


Value nf_fiber(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
void fiber_check_not_nested(VM &vm);
Value nf_resume(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_yield(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_stackless(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_current(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_alive(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_enable_preempt(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_defer(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_vm_state(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_local_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_local_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_local_delete(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_local_clear(VM &vm, uint32_t, int, Handle<Dict>);
bool green_has_active_external_wait(GreenRt *rt);
bool green_has_non_external_wait(GreenRt *rt);
bool green_has_io_wait(GreenRt *rt);
int green_io_event_cb(void *ud, int64_t token, int status, const char *data, uint32_t len);
uint64_t green_now_ns();
void green_trace(VM &vm, GreenRt *rt, Coroutine *co, uint8_t ev, uint32_t arg = 0);
Value green_context_capture(VM &vm);
void green_context_set_current(VM &vm, Value ctx);
Value green_timer_roots(VM &vm, bool create);
void ensure_event_registered(VM &vm, Coroutine *co);
Coroutine *enclosing_stackful_caller(Coroutine *caller);
GreenRt *green_rt(VM &vm);
Coroutine *as_coro_arg(VM &vm, uint32_t slot, const char *who);
void green_timer_clear_root(VM &vm, uint32_t idx);
bool green_timer_invoke(VM &vm, uint32_t root_idx, Value *err_out);
Value green_new_value_tuple(VM &vm, const Value *vals, uint32_t n);
void green_timer_erase(VM &vm, GreenRt *rt, uint64_t id);
bool green_done(Coroutine *co);
std::string green_wait_graph_text(GreenRt *rt, std::string *cycle_out = nullptr,
                                         bool *has_cycle = nullptr);
void green_wake_waiter(VM &vm, GreenWait &w, Value value, uint8_t kind,
                              WaitCompleteKind wk = WaitCompleteKind::NONE);
void green_drop_wait(VM &vm, GreenRt *rt, size_t i);
bool green_drop_wait_by_token(VM &vm, GreenRt *rt, Coroutine *co, uint64_t token);
uint64_t green_secs_to_ns(double secs);
void fiber_check_can_suspend(VM &vm, Coroutine *cur);
Value green_suspend_current(VM &vm, Coroutine *cur);
Value nf_sched_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_run(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_sched_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_sleep(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_io_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
int green_plugin_wait_precheck(VM &vm, Coroutine *cur, int *err);
int fiber_event_wait_impl(VM &vm, intptr_t fd, uint32_t mask, double timeout_s, int *err);
int fiber_external_wait_impl(VM &vm, double timeout_s, int *err);
void green_wq_sweep_idle(GreenRt *rt);
Value nf_wq_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
int green_wq_wake_impl(VM &vm, GreenRt *rt, uint64_t qid, uint32_t count, Value value);
Value nf_wq_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_wq_wait_event(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_wq_set_active(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_wq_wake(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_wq_wake_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_wq_waiting(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_wq_count(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_sched_timer_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_timer_cancel(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_wait_info(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_state(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_stats(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_sched_metrics(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_sched_set_aging(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_set_priority(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_set_deadline(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_set_budget(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_cancel(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_config(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_trace(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_trace_clear(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_sched_wait_graph(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_fiber_frames(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_fiber_info(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_sched_deadlock_info(VM &vm, uint32_t, int, Handle<Dict>);
int pyl_fiber_event_wait(VM &vm, intptr_t fd, uint32_t mask, double timeout_s, int *err);
int pyl_fiber_external_wait(VM &vm, double timeout_s, int *err);
void pyl_green_cancel_fiber(VM &vm, Coroutine *co, const char *reason);
void rt_fiber_green_destroy(VM &vm);
void rt_fiber_green_mark_roots(VM &vm);
int event_priority(FiberEventType t);
bool event_wake_waiting(VM &vm, Coroutine *co, FiberEvent &ev);
void event_deliver_one(VM &vm, VMEventDispatcher &d, FiberEvent &ev);
void pyl_event_register(VM &vm, Coroutine *co);
void pyl_event_unregister(VM &vm, Coroutine *co);
void pyl_event_destroy(VM &vm);
bool pyl_event_has_pending(VM &vm);
int pyl_event_dispatch(VM &vm);
bool pyl_event_post_raw(VM &vm, uint64_t target_id, uint32_t target_gen, uint8_t type, uint64_t a,
                        uint64_t b, uint64_t wait_token);
bool pyl_event_queue_post(ExternalEventQueue &queue, uint64_t target_id, uint32_t target_gen, uint8_t type,
                          uint64_t a, uint64_t b, uint64_t wait_token);
uint64_t arg_u64(VM &vm, uint32_t args_base, int nargs, int idx, uint64_t def = 0);
Value nf_event_handle(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_event_wait_token(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_event_post(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_event_dispatch(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_event_pending(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_pending_flags(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_set_limit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_limits_all(VM &vm, uint32_t, int, Handle<Dict>);
Value nf_mailbox_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value nf_external_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

} // namespace pyl

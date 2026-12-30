// fiber_scheduler.cpp — FIFO GreenThread 调度器骨架（阶段6基础）

#include "fiber_scheduler.h"

namespace pyl {

bool scheduler_init(GreenScheduler &s, FiberCore *main, uint32_t quantum) {
    if (!main || !main->fiber_ctx || !main->fiber_ctx->valid())
        return false;
    s.main_fiber = main;
    s.ready.clear();
    s.quantum = quantum ? quantum : 1;
    s.switch_count = s.yield_count = s.preempt_count = 0;
    s.completed_count = s.failed_count = 0;
    s.running = true;
    return true;
}

bool scheduler_add(GreenScheduler &s, FiberCore *f) {
    if (!s.running || !f || !f->fiber_ctx || !f->fiber_ctx->valid())
        return false;
    if (f->status != FB_NEW)
        return false;
    f->kind = FK_GREEN;
    f->status = FB_READY;
    f->sched.quantum = s.quantum;
    f->sched.quantum_left = s.quantum;
    s.ready.push_back(f);
    return true;
}

bool scheduler_yield(GreenScheduler &s) {
    FiberCore *cur = fiber_current();
    if (!cur || cur->kind != FK_GREEN || cur == s.main_fiber)
        return false;
    if (cur->no_switch_depth > 0 || cur->held_lock_count > 0)
        return false;
    Value resumed = VAL_NONE;
    if (!fiber_runtime_yield(VAL_NONE, &resumed))
        return false;
    cur->sched.quantum_left = cur->sched.quantum;
    s.yield_count++;
    s.switch_count++;
    return true;
}

bool scheduler_tick(GreenScheduler &s, uint32_t ticks) {
    FiberCore *cur = fiber_current();
    if (!cur || cur->kind != FK_GREEN || cur == s.main_fiber)
        return false;
    if (cur->sched.quantum_left > ticks)
        cur->sched.quantum_left -= ticks;
    else
        cur->sched.quantum_left = 0;
    if (cur->sched.quantum_left > 0)
        return false;
    if (cur->no_switch_depth > 0 || cur->held_lock_count > 0)
        return false;
    Value resumed = VAL_NONE;
    if (!fiber_runtime_yield(VAL_NONE, &resumed))
        return false;
    cur->sched.preempt_count++;
    s.preempt_count++;
    cur->sched.quantum_left = cur->sched.quantum;
    s.switch_count++;
    return true;
}

void scheduler_run(GreenScheduler &s) {
    if (!s.main_fiber)
        return;
    s.running = true;
    while (!s.ready.empty()) {
        FiberCore *g = s.ready.front();
        s.ready.pop_front();
        if (g->status != FB_READY)
            continue;
        g->sched.run_count++;
        fiber_runtime_resume(g, VAL_NONE);
        s.switch_count++;
        if (g->status == FB_SUSPENDED) {
            g->status = FB_READY;
            g->sched.ready_since = s.switch_count;
            s.ready.push_back(g);
        } else if (g->status == FB_COMPLETED) {
            s.completed_count++;
        } else if (g->status == FB_FAILED || g->status == FB_CANCELLED) {
            s.failed_count++;
        }
    }
}

bool scheduler_idle(const GreenScheduler &s) { return s.ready.empty(); }

FiberCore *scheduler_current_green(const GreenScheduler &s) {
    FiberCore *cur = fiber_current();
    if (cur && cur != s.main_fiber && cur->kind == FK_GREEN)
        return cur;
    return nullptr;
}

} // namespace pyl

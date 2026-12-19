// fiber_scheduler_smoke.cpp — 阶段6 基础冒烟：FIFO GreenThread + 显式 yield + 安全点 tick 抢占
#include "../src/vm/fiber_scheduler.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace pyl;

struct Worker {
    GreenScheduler *sched = nullptr;
    int id = 0;
    int loops = 0;
    int tick = 0;
    int yields = 0;
    std::vector<int> *log = nullptr;
};

static void worker_entry(FiberCore *f) {
    Worker *w = (Worker *)f->host_entry_arg;
    for (int i = 0; i < w->loops; ++i) {
        if (w->log)
            w->log->push_back(w->id);
        w->tick++;
        // 安全点抢占 tick：每步调用，quantum 到期自动让出。
        if (scheduler_tick(*w->sched, 1)) {
            // 被抢占后恢复继续。
        }
        if ((i + 1) % 2 == 0) {
            if (scheduler_yield(*w->sched))
                w->yields++;
        }
    }
    f->result = (Value)(w->id * 1000 + w->loops);
}

int main() {
    FiberCore main_f;
    if (!fiber_set_current_main(&main_f))
        return std::printf("FAIL main\n"), 1;
    GreenScheduler sched;
    if (!scheduler_init(sched, &main_f, 2))
        return std::printf("FAIL init\n"), 1;

    Worker wa{&sched, 1, 6, 0, 0, nullptr};
    Worker wb{&sched, 2, 6, 0, 0, nullptr};
    std::vector<int> log;
    wa.log = &log;
    wb.log = &log;
    FiberCore fa, fb;
    fa.host_entry_arg = &wa;
    fb.host_entry_arg = &wb;
    if (!fiber_runtime_create(&fa, FK_GREEN, &worker_entry, 256 * 1024, 64 * 1024) ||
        !fiber_runtime_create(&fb, FK_GREEN, &worker_entry, 256 * 1024, 64 * 1024))
        return std::printf("FAIL create\n"), 1;
    if (!scheduler_add(sched, &fa) || !scheduler_add(sched, &fb))
        return std::printf("FAIL add\n"), 1;
    if (scheduler_idle(sched))
        return std::printf("FAIL not idle\n"), 1;

    scheduler_run(sched);
    if (sched.completed_count != 2 || sched.failed_count != 0 || log.size() != 12)
        return std::printf("FAIL completed %llu %llu %zu\n", (unsigned long long)sched.completed_count,
                           (unsigned long long)sched.failed_count, log.size()),
               1;
    if (fa.result != (Value)1006 || fb.result != (Value)2006)
        return std::printf("FAIL results\n"), 1;
    if (sched.preempt_count == 0 || wa.yields == 0 || wb.yields == 0)
        return std::printf("FAIL preempt/yield counts %llu %d %d\n",
                           (unsigned long long)sched.preempt_count, wa.yields, wb.yields),
               1;
    // quantum=2 时应发生交替推进（两个 worker 的 log 交错）。
    bool interleaved = false;
    for (size_t i = 1; i < log.size(); ++i)
        if (log[i] != log[i - 1])
            interleaved = true;
    if (!interleaved)
        return std::printf("FAIL fairness interleave\n"), 1;
    if (!scheduler_idle(sched))
        return std::printf("FAIL final idle\n"), 1;

    fiber_runtime_destroy(&fa);
    fiber_runtime_destroy(&fb);
    std::printf("fiber_scheduler_smoke PASS\n");
    return 0;
}

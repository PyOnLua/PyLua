#pragma once
// fiber_scheduler.h — 单线程 GreenThread FIFO 调度器与 Safepoint 抢占 tick 骨架
// 执行机制（FiberCore/FiberContext）与调度策略分离；阶段6基础实现，后续接入 VM safepoint。

#include "vm_fiber.h"

#include <cstdint>
#include <deque>

namespace pyl {

struct GreenScheduler {
    FiberCore *main_fiber = nullptr;
    std::deque<FiberCore *> ready;
    uint32_t quantum = 1000;
    uint64_t switch_count = 0;
    uint64_t yield_count = 0;
    uint64_t preempt_count = 0;
    uint64_t completed_count = 0;
    uint64_t failed_count = 0;
    bool running = false;
};

// 初始化调度器（main 必须已 fiber_set_current_main）。
bool scheduler_init(GreenScheduler &s, FiberCore *main, uint32_t quantum = 1000);

// 把已创建的 GreenThread Fiber 加入就绪队列。
bool scheduler_add(GreenScheduler &s, FiberCore *f);

// 运行就绪队列直到为空或 stop()。同一时刻只运行一个 GreenThread。
void scheduler_run(GreenScheduler &s);

// 在 GreenThread 内主动让出：切回 main/scheduler，状态置 READY 入队尾；恢复返回 true。
bool scheduler_yield(GreenScheduler &s);

// Safepoint tick 钩子：每个投机安全点调用；累计 tick 达到 quantum 时尝试抢占。
// 返回 true 表示本次发生了抢占让出；调用方恢复后继续执行。
bool scheduler_tick(GreenScheduler &s, uint32_t ticks = 1);

// 查询当前 GreenThread 是否运行中/是否就绪队列为空。
bool scheduler_idle(const GreenScheduler &s);
FiberCore *scheduler_current_green(const GreenScheduler &s);

} // namespace pyl

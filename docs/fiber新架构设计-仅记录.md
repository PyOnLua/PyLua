## Context

把目标明确为 **Fiber Execution Engine + Cooperative Scheduler + Event Runtime + Structured Task Runtime**，并按 P0/P1/P2 控制本次全量迁移边界；Fiber 是**可复用执行单元**，不是 GreenThread 的子类——generator / asyncgen / 用户 Fiber / GreenThread 共用同一套 C 栈、ValueStack、FrameStack、GC Root、异常、Yield/Resume、Native 恢复机制，差异仅在创建方式、生命周期、调度策略与公开 API。执行机制与调度策略彻底分离：Fiber 负责执行，Scheduler 负责谁运行，WaitSet 负责等什么，Mailbox 负责收消息，FiberGroup 负责任务关系，EventDispatcher 负责事件路由。

保留此前全部硬门禁：三层 VM/Fiber/Scheduler 架构；四类资源不可互相替代（ValueStack/FrameStack/Native C Stack/FiberExecState）；Fiber 为非移动 GC 对象；独立 `FiberContext` 平台层且**不引入 Boost**；Close/RAII 逐层正常返回；`NativeFlags`；`NoSwitchGuard` 独立于 `NoGCGuard`；协作式 Safepoint 抢占（非信号/非毫秒）；旧 `Coroutine`/`pyl_resume`/`InlineResume` 全量删除且无兼容双轨。

---

## 一、P0：本次全量迁移纳入

### 1. Fiber 内核与全量替换

- `Fiber` 独立持有 `ValueStack`、`FrameStack`（连续帧栈、槽下标寻址）、`FiberContext`（C 栈）、`FiberExecState`、`FiberMailbox`、`FiberWaitState`；新增 `FiberScheduling { priority, quantum, quantum_left, ready_since, run_count, preempt_count }` 预留。
- `FiberStatus` 只表示生命周期：`NEW/READY/RUNNING/SUSPENDED/WAITING/CLOSING/COMPLETED/FAILED/CANCELLED/DEAD`。
- `FiberContext`：Windows Win32 Fiber API（不重复分配 C 栈）；Linux/POSIX 受控 `ucontext` 或自研汇编；macOS 独立后端；接入 ASan/UBSan/Valgrind 栈切换标注；C 栈首次恢复时按需创建。
- Close 流程：`CLOSING` → 注入 `GeneratorExit` → 执行脚本 `finally`/Cleanup Registry → Native 通过 `pyl_call_status()` 错误状态逐层正常返回 → C++ RAII 析构 → 切出后在调度器/非当前上下文释放 C 栈 → `DEAD`。重复 close 幂等；关闭期间再 yield 报错；GC 原子阶段只发现入队，不执行用户代码。
- **删除旧引擎**：`Coroutine`、`CallInfo`/`free_cis`、`pyl_resume`、`ResumeFrame`、`InlineResume`、`vm.inl_*`、`inl_resume_*`、`co_die_exit`、`co_finalize_dead` 及 `vm_exec.cpp` 生成器内联快路径/旧诊断计数。
- 生成器：`PF_GENERATOR` 返回 `FB_NEW` 生成器 Fiber；`next/send/throw/close`、`FORITER`、`pyl_iternext`、异步生成器协议统一走 Fiber resume/throw/close；`OP_YIELD` 挂起切回 caller，恢复后继续，`OP_RESUMEVAL` 保留。
- `async def/await/async with/async for` 仍编译为生成器式状态机，但运行体为 Fiber；`asyncio.Task.__step/__wakeup` 触发 Fiber 切换；事件循环安全点 drain 外部事件/Timer/WaitSet。尾调用、异常表、traceback、monitoring、Frame、cProfile 全部迁移到 FrameStack/当前 Fiber。
- `NativeFlags`：`NF_MAY_GC / NF_MAY_YIELD / NF_MAY_REENTER / NF_BLOCKING / NF_NO_SWITCH / NF_THREAD_SAFE`；外部 `.pil` 默认 `NF_NO_SWITCH`；长期 Native 循环必须 `pyl_gc_poll()`；`NF_THREAD_SAFE` 仅声明实现线程安全，不放宽单线程 VM 约束。

### 2. GreenThreads 与 Safepoint 抢占

- 模块 `greenthread`（别名 `green`，并可在 `fiber` 导出）：`GreenThread`、`spawn`、`yield_`、`resume/throw/close`、`current`、`run/run_until_complete/schedule`、`wait_event`、`all/dump/stats/dump_stacks`、`set_switch_interval/get_switch_interval`。
- 单线程单调度器 FIFO ReadyQueue（侵入链，切换路径零 GC 分配）；同一时刻仅一个 Green Thread 执行；每个 Green Thread 独立 ValueStack/FrameStack/C 栈/roots/traceback/WaitState/Mailbox/Context。
- 抢占在回边 poll、`OP_SAFEPOINT`、调用/返回安全点、Native `pyl_gc_poll()` 递减 `quantum_left`；归零且允许切换时先完成安全点 GC/事件处理，保存 pc/FrameStack/FiberExecState，置 `READY` 队尾并切调度器；恢复后从安全点后继续，不抛异常、不丢帧、保持 `try/finally`/局部变量。`NoSwitchGuard`/`CLOSING`/异常展开/GC 临界区延迟 `preempt_pending`。无 poll 的 Native 循环不可抢占；tick 非毫秒（文档明确）。

### 3. Event Runtime / Task Runtime

- `FiberEvent { type, FiberHandle target(id+generation), sequence, wait_token, payload }`；类型：`WAKE/CANCEL/THROW/TASK_COMPLETED/TASK_FAILED/CONFIG_CHANGED/USER_MESSAGE/TIMEOUT/INTERRUPT`。
- **分类存储**：`TASK_COMPLETED/FAILED` 有序可靠队列；`USER_MESSAGE` FIFO Mailbox；`CONFIG_CHANGED` 版本合并；`CANCEL` 高优先级持久标志/原因；`INTERRUPT` 原子标志；`TIMER` 定时器结构。不能全塞进单一 FIFO。
- 外部线程只向 VM 级 `ExternalEventQueue` 提交纯 C++ payload（POD/引用计数缓冲区/持久句柄），不得传裸 `Value/GCObject*/Value*`；VM 主线程 `VMEventDispatcher` 校验 handle/token、转换 Value、释放 payload、路由 Mailbox/WaitState；Fiber 状态/栈只由 VM 主线程修改，每 Fiber 不加锁。
- 优先级：P0 `CANCEL/THROW`（安全点处理，不直接释放 C 栈/改 FrameStack）；P1 `TASK_COMPLETED/TIMEOUT`；P2 `CONFIG_CHANGED`；P3 `USER_MESSAGE`；P4 普通调度。
- `VMEventDispatcher` 在安全点/事件循环 drain 点消费外部队列；与现有 `aio`/`threads` 跨线程 post/wake 接入同一入口。
- `VMConfig { version, 不可变快照 }`；`CONFIG_CHANGED` 多版本合并只保证 Fiber 看到最新，`config_version_seen` 在安全点/恢复前应用。
- `FiberMailbox`：容量/背压/FIFO 保留顺序；存入的 VM Value 发写屏障并纳入 Fiber GC 扫描/释放；外部 payload 所有权/析构/复制规则明确。
- WaitSet：`wait_one/wait_any/wait_all/wait_timeout/select/join`；`FiberWaitState` 支持多 `WaitSource`、pending/completed、token；现有 `await future` 统一到底层 WaitState；所有等待必须支持取消注册，超时/取消/Fiber 死亡时移除全部注册。
- `TimerService`：单调 steady clock、初始 Min-Heap（可替换后端）、单次/周期/取消、大量定时器不建每 Timer OS 线程；到期由调度器/事件循环转换 `TIMEOUT` 事件。
- `FiberGroup/TaskGroup`：与 Fiber 分离，`id/parent/owner/children/active_count/first_exception/flags`；父等全部/任一子；父取消传播子；子未捕获异常按策略取消其他子；父结束禁止遗留未管理子任务；`async with TaskGroup` 脚本包装。
- `CancellationToken`：`cancel(reason=None)`、`token`、`is_cancelled()`、`check_cancelled()`、父子/组合传播、原因保存、清理阶段屏蔽普通取消、超时取消、重复取消幂等；取消走安全点协作检查与正常清理，不直接释放 C 栈。严格区分 `cancel()`/`close()`/`throw()`。

### 4. 新增 P0：Fiber-aware Synchronization（协程级同步）

普通 `std::mutex` 不得用于跨 `yield` 持锁；新增基于 Fiber 等待队列/WaitSet 的协程同步原语（不阻塞 OS Thread）：

- `FiberMutex`、`FiberRecursiveMutex`（owner + depth）、`FiberSemaphore`、`FiberCondition`、`FiberRWLock`、`FiberBarrier`；事件通知原语实现为 `SyncEvent`/`FiberEventPrimitive`（避免与消息 `FiberEvent` 冲突）。
- 基于 Fiber 等待队列/WaitState：等待者入队、释放时按公平策略唤醒（FIFO）、取消/超时安全移除、Fiber 关闭时清理等待节点；`FiberCondition` 基于同一 mutex 的等待/通知（notify_one/all）。
- Fiber 增加 `held_lock_count`（锁状态检查/诊断）与 `no_switch_depth`；`NoSwitchGuard` 仅用于短暂 Native 临界区，跨异步等待持锁必须用 FiberMutex。
- 脚本 API：`await mutex.acquire()` / `mutex.release()`、`await lock.acquire()`、`with/async with` 兼容上下文、`await sem.acquire()`、`await event.wait()`、`await cond.wait()`、`rwlock.read_lock()/write_lock()`、`await barrier.wait()`。

### 5. 新增 P0：Backpressure / 队列上限

- VM 级 `RuntimeLimits`/`greenthread.configure(...)`：`max_fibers`、`max_ready`、`max_mailbox`、`max_pending_events`、`max_value_stack`、`max_frame_stack`、单 Fiber 最大 C 栈、每组最大并发、Native 阻塞任务队列容量；全部队列从第一版起有明确容量策略，不默认无限增长。
- 超限策略可选/明确：创建 Fiber 阻塞或抛 `CapacityError`；`await scheduler.wait_capacity()` 等待容量；Mailbox 满时背压/阻塞发送/报错由 API 显式选择；事件队列满触发背压；统计暴露当前/峰值。
- 每类 Fiber 默认栈规格：Main 用宿主线程栈；Generator/Async 小型按需；GreenThread 动态提交独立栈；特殊 Native Fiber 可配置更大栈。

### 6. 新增 P0：Wait Registration 竞争与 Lost Wakeup

- 每个等待使用独立 `WaitNode { FiberHandle fiber; uint64_t token; WaitStatus status(PENDING/COMPLETED/CANCELLED); Value result; }`。
- 协议固定：创建 WaitNode → 注册事件源 → **注册后再次检查源是否已完成**（防 Lost Wakeup）→ Fiber 才置 `WAITING`；事件完成只允许把 WaitNode 从 `PENDING` 转为 `COMPLETED` 一次；唤醒时校验 token 与等待节点身份。
- 同一 Fiber 不可重复入 ReadyQueue（ReadyQueue 成员标志/状态机校验）；迟到事件不能唤醒新等待；`wait_any` 仅一个 WaitNode 胜出，其余标记 `CANCELLED` 并取消注册/按迟到丢弃；取消、超时、任务完成按事件优先级/注册顺序明确胜出规则；Fiber 死亡/关闭时取消全部注册，无泄漏/无重复恢复。

### 7. 新增 P0：Blocking Native 隔离规则

- `NativeMode { NATIVE_SYNC, NATIVE_COOPERATIVE, NATIVE_BLOCKING }`：
  - `SYNC`：短时间计算，当前 Fiber 直接执行；
  - `COOPERATIVE`：长循环/可轮询，必须定期 `pyl_gc_poll()`，响应 GC、调度、取消；
  - `BLOCKING`：可能长时间阻塞的 I/O/系统调用，禁止在 VM 主线程直接执行；投递专用 Worker Thread 池/任务队列，完成后经 `ExternalEventQueue` 投递 `TASK_COMPLETED/TASK_FAILED`，脚本侧 `await` 返回 Future/WaitState。
- 注册时声明 `NativeFlags`/`NativeMode`；静态诊断与运行时检查拒绝在 VM 主线程直接调用未标记的 `BLOCKING` Native；Worker 池任务队列受 Backpressure 上限；Worker 只处理纯 C++ 数据，不创建/修改 VM Value/GC 对象。

### 8. 新增 P0：Fiber Stack Pool / Guard Page

- `FiberStackAllocator`：`allocate(requested)`、`release(stack)`、`trim()`、`get_stats()`；reserve/commit 分离、Guard Page、按大小分类池、死亡栈缓存复用、空闲定期释放、高水位统计、栈溢出检测。
- 平台上下文层提供 ASan/UBSan/Valgrind 栈切换通知；各 Fiber 类型使用不同默认栈规格；池本身线程/VM 归属清晰。

### 9. 新增 P0：Fiber Local / Context Variables 基础

- `fiber_local.set/get/delete`（每 Fiber 独立存储，非 C++ `thread_local`）与 `ContextVar`（逻辑异步任务上下文，支持 copy/reset/传播策略）分离。
- 明确五层作用域：C++ Thread Local（OS Thread）、VM Worker Local、Fiber Local、ContextVar、VM Global。
- 审计线程级状态：`errno`、`GetLastError()`、浮点舍入模式/异常状态、线程级 Native 库 TLS；不全部虚拟化，但明确哪些随 OS Thread 共享、哪些在 Fiber 切换时保存/恢复或显式禁止依赖。

### 10. 新增 P0：观测/统计基础

- Fiber 字段/统计：ID、Parent ID、创建时间、最近运行时间、累计指令、Yield/Preempt 次数、Waiting 时间、Frame 深度、C Stack/ValueStack 峰值、异常次数、等待源、运行/等待/就绪耗时。
- 脚本接口：`greenthread.all()/current/dump()/stats()/dump_stacks()`；`dump_stacks` 按 RUNNING/WAITING/READY 等输出所有 Fiber 的脚本调用栈。
- 预留 P1 `FiberTracing` 基础字段（trace_id/span_id/parent_span_id、native duration 统计）；P1 完善。

---

## 二、P1 / P2 边界

- **P1（先预留结构/接口，内核稳定后实现）**：
  - `Deterministic Scheduler`：固定 scheduler seed、switch trace 记录（RUNNING/PREEMPTED/YIELD）、强制/随机切换点压力、事件顺序重放；当前预留 seed/trace 钩子与配置接口。
  - `Fiber Tracing`：Trace/Span ID、Run/Waiting/Ready Queue/GC Pause/Native Duration 细分与跨 Fiber 链展示；当前先记录基础字段。
  - `Channel`（Buffered/Unbuffered/Broadcast、独立对象不绑定 Fiber 内部、FIFO/容量/关闭/背压/多生产多消费）。
  - `Priority / Weighted RR + Aging`（当前 FIFO，调度字段与优先级队列挂接点预留）。
  - `Deadline/Watchdog` 与 Resource Limits（CPU 指令预算、墙钟 Deadline、单 Native 调用预算、ValueStack/FrameStack/C 栈/分配上限；依赖 safepoint + `pyl_gc_poll`，不保证任意位置实时中断）。
  - 等待图/死锁诊断、TaskGroup 高级异常策略、Broadcast Event、Fiber Supervisor（失败策略/自动重启）。
- **P2（不纳入）**：Snapshot/Replay（仅未来诊断快照，不承诺完整 C/VM 执行状态可恢复/跨进程迁移）、Scheduler Policy Plugin、Work Stealing、Fiber 跨 OS Thread 迁移、实时优先级、Actor、复杂 Select/Channel 组合。

---

## 三、实施阶段（每阶段独立可编译提交，最终单内核）

| 阶段 | 内容                                                         |
| ---- | ------------------------------------------------------------ |
| 1    | `FiberContext` 平台抽象、主线程转换、C 栈 reserve/commit/guard/sanitizer |
| 2    | 非移动 `Fiber` + ValueStack + FrameStack + FiberExecState + Root/GC 扫描 + FiberStackAllocator |
| 3    | 删除旧 Coroutine/ResumeFrame/InlineResume，接主 VM           |
| 4    | Generator / yield from                                       |
| 5    | async / asyncgen / asyncio                                   |
| 6    | GreenThread + FIFO Scheduler + FiberScheduling + 观测/统计   |
| 7    | FiberEvent/Mailbox/WaitState/WaitNode/ExternalEventQueue/VMEventDispatcher/VMConfig/TimerService |
| 8    | FiberGroup/TaskGroup、CancellationToken、WaitSet、ContextVar/FiberLocal、Cleanup Registry、VMShutdownState、Backpressure/RuntimeLimits |
| 9    | FiberMutex/Recursive/Semaphore/Condition/RWLock/Barrier/SyncEvent + held_lock_count |
| 10   | NativeMode/Blocking Native Worker 隔离 + `pyl_gc_poll` 规则 + NoSwitchGuard |
| 11   | Safepoint 抢占 + 事件优先级/延迟事件 + wait registration 竞争/取消注册 |
| 12   | Close/RAII、GC 移动、栈溢出、TLS 审计、静态门禁与全量回归    |

---

## 四、涉及文件

- 核心：`src/mm/value.h`、`src/pyl.h`、`src/vm/vm_internal.h`、新增/重写 `src/vm/vm_fiber.cpp`、`src/vm/fiber_ctx.*`、`src/vm/fiber_stack.*`、`src/vm/vm_exec.cpp`、`vm_call.cpp`、`vm_exc.cpp`、`vm_coro.cpp`。
- 事件/调度/运行时：新增 `src/core/fiber_runtime.*`（FiberManager、FiberGroup、WaitNode/WaitSet、CancellationToken、RuntimeLimits、FiberStackAllocator 接口）、`src/core/event_queue.*`（ExternalEventQueue/Dispatcher/VMConfig/TimerService）、`src/core/fiber_sync.*`（FiberMutex 等）。
- 模块/API：新增 `src/runtime/fiber_mod.cpp`、`green_mod.cpp`、`event_mod.cpp`、`timer_mod.cpp`、`task_mod.cpp`、`sync_mod.cpp`；`runtime_internal.h`/`stdlib_internal.h`/bootstrap 注册。
- GC/对象/生命周期：`src/core/gc.cpp`、`object.cpp`、`obj_proto.cpp`、`src/runtime/rt_lifecycle.cpp`、`monitoring.cpp`、`methods_seq.cpp`、`rt_async_match.cpp`。
- 编译器：`src/compiler/cg_func_class.cpp`、`cg_expr.cpp`、`cg_stmt.cpp`、`serial.cpp` 适配 FrameStack/Fiber，保持脚本语法不新增。
- 门禁/测试/文档：`tools/trav_check.py`、`reentry_ptr_check.py`、`safepoint_check.py`；`tests/test_all.cpp`；新增 `tests/suite/826_fiber_*`；更新 `docs/语言规范.md`、`docs/标准库说明.md`、`docs/已知问题.md`、`docs/ABI-v6异步扩展计划.md`。

---

## 五、测试与验收

- 全量现有 `tests/suite`、`tests/test_all.cpp`、`./build.sh check` 全绿；`./build.sh release/debug/apicheck`；`PYLUA_GC_STRESS`/`PYLUA_GC_POISON`；ASan/UBSan/Valgrind 上下文切换。
- RAII/Close：lock_guard/自定义析构跨 yield/GeneratorExit 正常析构；重复 close 幂等；GC 不可达清理执行 finally/defer；VMShutdown 顺序；Native 回调 `sorted(key=...)` 内挂起与错误逐层返回。
- GreenThread/Safepoint：多 Green Thread 隔离、FIFO、显式 yield/resume、回边/`OP_SAFEPOINT`/`pyl_gc_poll` 公平交替、无 poll 不抢占、try/finally/深栈/生成器内抢占恢复完整；C 栈 Guard Page/递归超限；10000 未启动生成器不分配 C 栈、栈池复用与统计。
- 事件/等待：跨线程 ExternalEventQueue→Dispatcher→WaitState；Lost Wakeup 双检查；wait_token 迟到事件丢弃；WaitNode 仅完成一次；ReadyQueue 不重复入队；wait_any 单一胜出、其余取消注册；USER_MESSAGE FIFO/背压；CONFIG_CHANGED 版本合并；事件优先级；Mailbox Value GC 根扫描；payload 所有权释放。
- Task：TaskGroup 父子取消/异常策略/无遗留子任务/等待任一；CancellationToken 传播/原因/幂等/屏蔽/超时且 cancel/close/throw 区分；TimerService 单次/周期/取消/大量定时器/单调时钟；ContextVar 与 FiberLocal 隔离及传播；统计与 `dump_stacks()`。
- 同步：`FiberMutex/Recursive/Semaphore/Condition/RWLock/Barrier/SyncEvent` 跨 yield 等待不阻塞 OS Thread、FIFO 公平唤醒、取消/超时清理、条件变量配合 mutex、held_lock_count 检查。
- 背压：max_fibers/max_ready/mailbox/events/stack/task-group 并发/native 队列上限生效；`scheduler.wait_capacity()`；队列满策略与峰值统计。
- Blocking Native：`NATIVE_BLOCKING` 不在 VM 主线程执行，经 Worker 池完成并回到 Dispatcher/WaitState；`NATIVE_COOPERATIVE` 长循环 `pyl_gc_poll` 响应 GC/抢占/取消；`NF_NO_SWITCH`/NoSwitchGuard 阻止切换；静态/运行时诊断拒绝违规调用。

## 非目标

- 不引入 Boost 或第三方上下文库；不保留旧 Coroutine/InlineResume/双轨路径。
- 不实现 P1/P2 功能本身（仅预留接口/字段）；不引入多 OS 线程共享 VM/GIL、信号抢占、阻塞 Native 自动让出（BLOCKING 必须显式 Worker 隔离）、不改 Python 脚本语法、不承诺 Fiber/GreenThread 可序列化、插件 ABI v9 不新增槽位（外部 Native 默认不可切换）。



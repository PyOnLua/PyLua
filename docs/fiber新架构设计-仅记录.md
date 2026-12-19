## Context

把当前迁移目标从“Fiber 内核 + 事件系统”提升为 **VM 级轻量 Task Runtime**，并严格按 P0 / P1 / P2 分层控制本次边界：

- **本次（P0）纳入**：全新 Fiber 内核（独立 `ValueStack` + `FrameStack` + Native C Stack + `FiberExecState`、无 Boost）、全量删除旧 `Coroutine`/`pyl_resume`/`InlineResume`、无例外 RAII Close、GreenThread FIFO Scheduler、协作式 Safepoint 抢占、FiberEvent/Mailbox/WaitState/VMEventDispatcher/ExternalEventQueue/Config version、以及 **FiberGroup/TaskGroup、CancellationToken、WaitSet（wait_any/wait_all/select/join）、TimerService、Context Variables、NativeFlags、调度统计监控、Cleanup Registry、VMShutdown 状态机**。
- **后续（P1，内核稳定后）实现但本次先预留结构**：Channel（独立对象，不绑定 Fiber 内部结构）、Fiber Priority/Weighted RR + Aging、Deadline/Watchdog、等待图死锁诊断、TaskGroup 高级异常策略、Broadcast Event。
- **后续（P2）不纳入**：Work Stealing、Fiber 跨 OS Thread 迁移、实时优先级、Actor、复杂 Select/Channel 组合。
- 既有硬门禁保持：Fiber 非移动、值/帧/C 栈/执行状态分离、`NoSwitchGuard` 独立于 `NoGCGuard`、事件仅 VM 主线程修改 Fiber 状态、外部 payload 不得携带裸 VM `Value`、GC 原子阶段不执行用户代码、不引入 Boost/第三方上下文库。

## 一、Fiber 执行内核（P0）

- `Fiber` 为非移动 GC 对象，独立拥有 `ValueStack`、`FrameStack`、`FiberContext`（C 栈）、`FiberExecState`、`FiberMailbox`、`FiberWaitState`，以及调度字段 `FiberScheduling { priority, quantum, quantum_left, ready_since, run_count, preempt_count }`（初期 FIFO，字段与 Aging 策略接口先预留）。
- `FiberStatus` 仅表示生命周期：`NEW / READY / RUNNING / SUSPENDED / WAITING / CLOSING / COMPLETED / FAILED / CANCELLED / DEAD`。完成原因与取消原因不得混入状态枚举。
- `FiberContext` 抽象：Windows 用 Win32 Fiber API（`ConvertThreadToFiberEx`/`CreateFiberEx`/`SwitchToFiber`/`DeleteFiber`，不重复分配 C 栈）；Linux/POSIX 用受控 `ucontext` 或自研汇编；macOS 独立汇编/本地后端；接入 ASan 栈切换标注。C 栈按需在首次恢复时创建，reserve/commit 分离、Guard Page、可配置、死亡入池复用。**禁止删除当前运行 Fiber。**
- Close/RAII：`close()` 置 `CLOSING`、注入 `GeneratorExit`、恢复执行脚本 `finally` 与 Cleanup Registry、Native 通过 `pyl_call_status()` 错误状态逐层**正常返回**并完成 C++ RAII 析构，最后切出后在调度器上下文释放 C 栈；取消/关闭不依赖 C++ 异常跨 Native 帧展开，重复 close 幂等。
- `NativeFlags` 扩展：`NF_MAY_GC / NF_MAY_YIELD / NF_MAY_REENTER / NF_BLOCKING / NF_NO_SWITCH / NF_THREAD_SAFE`；外部 `.pil` 默认 `NF_NO_SWITCH`；长循环 Native 必须调用 `pyl_gc_poll()`；`NF_THREAD_SAFE` 仅声明实现线程安全，不改变单线程 VM 约束。
- `NoSwitchGuard` 独立 RAII，每 Fiber 维护 `no_switch_depth`；`fiber_can_switch = no_switch_depth==0 && !closing && !exception_unwinding && !gc_critical`；显式 yield 在守卫内报错，抢占延迟到下一合法安全点；挂起 Fiber 持有 no-GC 区时暂停 GC 以免破坏其不变量。
- 除 `FiberStatus`/Event/ExecState 外再分离：`FiberStorage`（Fiber Local Storage）与 `ContextVar`（逻辑异步任务上下文，支持复制/重置/传播；禁止用 C++ `thread_local` 冒充 Fiber Local）。

## 二、Generator / Async 全量迁移（P0）

- 删除 `Coroutine`、`CallInfo`/`free_cis`、`pyl_resume`、`ResumeFrame`、`InlineResume`、`vm.inl_*`、`inl_resume_*`、`co_die_exit`、`co_finalize_dead` 及 `vm_exec.cpp` 全部生成器内联快路径和旧诊断计数。
- `PF_GENERATOR` 返回 `FB_NEW` 生成器 Fiber（首次恢复建 C 栈）；`next/send/throw/close`、`FORITER`、`pyl_iternext`、异步生成器协议统一走 Fiber resume/throw/close；`OP_YIELD` 挂起并切回 caller，恢复后继续，`OP_RESUMEVAL` 读取恢复值；`yield from`/`await` lowering 语义不变。
- `async def`/`await`/`async with`/`async for` 仍编译为生成器式状态机，但运行体为 Fiber；`asyncio.Task.__step/__wakeup` 的 send/throw 触发 Fiber 切换；事件循环安全点 drain 外部事件、Timer 到期与 WaitSet 完成。
- 尾调用、异常表、`__traceback__`、`sys.monitoring`、Frame、cProfile 全部改用 `FrameStack`/当前 Fiber；移除 InlineResume 相关测试断言，不保留兼容分支。

## 三、Green Threads / Safepoint 抢占（P0）

- `greenthread`（别名 `green`，并可在 `fiber` 导出）提供 `GreenThread`、`spawn`、`yield_`、`resume/throw/close`、`current`、`run/run_until_complete/schedule`、`wait_event`、`all`、`dump`、`stats`、`dump_stacks`、`set_switch_interval/get_switch_interval`。
- 每 Green Thread 独立 ValueStack/FrameStack/C 栈/roots/traceback/WaitState/Mailbox/Context；单线程单调度器 FIFO ReadyQueue（侵入链，切换路径零 GC 分配）。
- Safepoint 抢占：回边 poll、`OP_SAFEPOINT`、调用/返回安全点、Native `pyl_gc_poll()` 递减 `quantum_left`；归零且可切换时先处理 GC/事件，再保存现场置 `READY` 队尾切调度器，恢复后从安全点后继续，不丢帧/不抛异常/不破坏 finally。不可切换状态延迟 `preempt_pending`。无 poll 的 Native 循环不可抢占；`switch_interval` 明确为安全点 tick 而非毫秒。

## 四、事件与 Task Runtime（P0）

### 1. 事件存储分类

- `FiberEvent { type, FiberHandle target, sequence, wait_token, payload }`；`FiberHandle = { id, generation }` 防 ID 复用误投递。
- 事件按类别独立存储，不全部塞入一个 FIFO：`TASK_COMPLETED/TASK_FAILED` 有序可靠队列；`USER_MESSAGE` FIFO Mailbox（容量/背压/不丢消息）；`CONFIG_CHANGED` 版本号合并；`CANCEL` 高优先级持久标志/原因；`INTERRUPT` 原子标志；`TIMER` 定时器结构。
- 外部线程只提交纯 C++ payload 到 VM 级 `ExternalEventQueue`（MPSC + 线程安全唤醒），不得传裸 `Value`/`GCObject*`/`Value*`；VM 主线程 `VMEventDispatcher` 校验 handle/wait_token、转换 Value、释放 payload、路由 Mailbox/WaitState。User message 必须 FIFO；配置只保证最终最新版本。
- 所有等待完成必须支持**取消注册**；`wait_any()` 多个同时完成时只有一个获胜，其余注册安全移除或作为迟到事件按 token 丢弃，避免泄漏、误唤醒、重复恢复。

### 2. WaitSet 与 TimerService

- `FiberWaitState` 支持单源与等待集合：`type`（`WAIT_NONE/FUTURE/MESSAGE/TIMER/EVENT/JOIN/WAIT_ANY/WAIT_ALL/SELECT`）、`token`、`pending_count/completed_count`、`WaitSource* sources`、`result/result_slot`；提供 `wait_one/wait_any/wait_all/wait_timeout/select/join`，并与现有 `await future` 统一到底层 WaitState。
- `TimerService`：单调时钟（steady clock）、初始 Min-Heap 或可替换后端、单次/周期定时器、取消、大量定时器不创建每 Timer 线程；到期待办由调度器/事件循环 poll 转换为 `TIMEOUT` 事件/唤醒等待 Fiber。

### 3. 任务组与取消

- `FiberGroup` 与 Fiber 分离：`id、parent、owner、children、active_count、first_exception、flags`；支持父等待全部/任意子任务、父取消传播到子、子未捕获异常按策略取消其他子、父结束禁止遗留未管理子任务。脚本层提供 `TaskGroup`/`async with` 包装。
- `CancellationToken`：`cancel(reason=None)`、`token`、`is_cancelled()`、`check_cancelled()`、可嵌套/组合子 token；语义为**协作式检查（安全点）**、父到子传播、保存原因、清理阶段可屏蔽普通取消、超时自动取消、重复取消幂等、强制关闭走正常恢复与异常清理而绝不直接释放 C 栈。严格区分 `cancel()`（请求取消）、`close()`（关闭清理）、`throw()`（向挂起执行流注入异常）。
- `CONFIG_CHANGED` 绑定 `VMConfig { version, 不可变快照 }`，Fiber 在安全点/恢复前比较 `config_version_seen` 应用最新配置，不保存可变全局配置裸指针。

### 4. 清理、关闭与观测

- `Cleanup Registry`：`fiber.defer(cb)`/Fiber 清理链在正常完成、异常、取消、GC 不可达、嵌套关闭、VM 关闭时执行；统一流程：Active → Completion/Exception/Cancel/GC → 入关闭队列 → 注入 GeneratorExit/Cleanup → 执行 finally/defer/Native 清理 → 取消等待注册 → 释放 C 栈 → 释放 ValueStack/FrameStack → `DEAD`。GC 原子阶段只发现并入队，不执行用户代码。
- `VMShutdownState`：`Running/Stopping/Cancelling/Draining/Destroying/Stopped`；VM 关闭按序取消任务、处理完成事件、关闭挂起 Fiber、清理 Native Continuation，最后释放执行栈与共享堆。
- 监控：Fiber 记录 ID、Parent ID、创建时间、最近运行时间、累计指令、Yield 次数、Preempt 次数、Waiting 时间、Frame 深度、C Stack/ValueStack 峰值、异常次数；提供 `greenthread.all/current/dump/stats/dump_stacks`（输出 RUNNING/WAITING/READY 等所有 Fiber 的脚本调用栈）。

## 五、P1 / P2 边界

- **P1（本次仅预留结构/接口，不实现功能）**：
  - `Channel`（Buffered/Unbuffered/Broadcast，独立对象、FIFO/容量/关闭/背压/多生产多消费；不绑定 Fiber 内部结构，便于未来跨 VM）。
  - `Priority/Weighted RR + Aging`（现阶段 FIFO，`FiberScheduling` 字段与优先级队列挂接点已留）。
  - `Deadline/Watchdog`（CPU 指令预算、墙钟 Deadline、单 Native 调用预算、ValueStack/FrameStack/C 栈/分配上限；依赖安全点和 Native `pyl_gc_poll`，不保证任意位置实时中断）。
  - 等待图/死锁诊断、TaskGroup 高级异常策略、Broadcast Event。
- **P2**：Work Stealing、Fiber 跨 OS Thread 迁移、实时优先级、Actor、复杂 Select/Channel 组合。

## 六、实施阶段（每阶段独立可编译提交，最终单内核）

| 阶段 | 内容                                                         |
| ---- | ------------------------------------------------------------ |
| 1    | `FiberContext` 平台抽象、C 栈 reserve/commit/guard/sanitizer/栈池、主线程转换 |
| 2    | 非移动 `Fiber` + ValueStack + FrameStack + FiberExecState + Root/GC 扫描 |
| 3    | 删除旧 Coroutine/ResumeFrame/InlineResume 符号与路径，接主 VM |
| 4    | Generator / `yield from`                                     |
| 5    | async / asyncgen / asyncio                                   |
| 6    | GreenThread + FIFO Scheduler + FiberScheduling 预留 + 统计/监控 |
| 7    | FiberEvent / Mailbox / WaitState / ExternalEventQueue / VMEventDispatcher / VMConfig / TimerService |
| 8    | FiberGroup/TaskGroup、CancellationToken、WaitSet(wait_any/wait_all/select/join)、ContextVar/FiberStorage、Cleanup Registry、VMShutdownState |
| 9    | Safepoint 抢占 + 事件优先级/延迟事件 + wait_token 竞争与取消注册 |
| 10   | NativeFlags、NoSwitchGuard、Close/RAII、GC 移动/栈溢出完整审计 |
| 11   | 静态门禁与全量回归                                           |

## 七、涉及文件

- 核心：`src/mm/value.h`、`src/pyl.h`、`src/vm/vm_internal.h`、新增/重写 `src/vm/vm_fiber.cpp`、`src/vm/fiber_ctx.*`、`src/vm/vm_exec.cpp`、`vm_call.cpp`、`vm_exc.cpp`、`vm_coro.cpp`。
- GC/对象/生命周期：`src/core/gc.cpp`、`object.cpp`、`obj_proto.cpp`、`src/runtime/rt_lifecycle.cpp`、`monitoring.cpp`、`methods_seq.cpp`、`rt_async_match.cpp`。
- 模块/API：新增 `src/runtime/fiber_mod.cpp`、`green_mod.cpp`、`event_mod.cpp`（或并入 fiber/green）、`timer_mod.cpp`、`task_mod.cpp`；`runtime_internal.h`/`stdlib_internal.h`/bootstrap 注册。
- 编译器/序列化：`src/compiler/cg_func_class.cpp`、`cg_expr.cpp`、`cg_stmt.cpp`、`serial.cpp` 适配 Fiber/FrameStack，保持脚本语法不新增。
- 门禁/测试/文档：`tools/trav_check.py`、`reentry_ptr_check.py`、`safepoint_check.py`；`tests/test_all.cpp`；新增 `tests/suite/826_fiber_*`；更新 `docs/语言规范.md`、`docs/标准库说明.md`、`docs/已知问题.md`、`docs/ABI-v6异步扩展计划.md`。

## 八、测试与验收

- 全量现有套件：`./build.sh release/debug/apicheck`、`./build/pylua --test-suite tests/suite`、`./build/tests`、`./build.sh check` 全绿；`PYLUA_GC_STRESS`/`PYLUA_GC_POISON`；ASan/UBSan/Valgrind 上下文切换。
- RAII/Close：lock_guard、自定义析构跨 yield/GeneratorExit 正常析构；重复 close 幂等；GC 不可达清理执行 finally/defer；VM 关闭状态机顺序与 Native Continuation/栈释放；Native 回调（如 `sorted(key=...)`）内挂起与错误状态逐层返回。
- NoSwitchGuard/NoGCGuard 独立；临界区不切换；C 栈 Guard Page/递归超限；10000 未启动生成器不分配 C 栈、死亡后栈池复用。
- 事件：跨线程 TASK_COMPLETED 经 ExternalEventQueue→Dispatcher→WaitState；迟到 Task 100 完成在等待 Task 200 时因 wait_token 被丢弃；CANCEL/THROW 只在安全点生效且不直接释放 C 栈；USER_MESSAGE FIFO/容量/背压；CONFIG_CHANGED 多版本合并；优先级；Mailbox Value GC 根扫描；所有等待取消注册无泄漏。
- Task Runtime：TaskGroup 父子取消/异常策略/无遗留子任务/等待任一；CancellationToken 原因/幂等/屏蔽/超时/传播且 cancel/close/throw 区分；wait_any 竞争只一个赢家、wait_all/select/join；TimerService 单次/周期/取消/大量定时器/单调时钟；ContextVar 传播/复制/重置与 Fiber Local 隔离；统计与 `dump_stacks()` 输出。
- Safepoint 抢占：回边/`OP_SAFEPOINT`/`pyl_gc_poll` 公平交替，无 poll 不抢占，try/finally/深栈/生成器内抢占恢复完整。

## 非目标

- 不引入 Boost 或第三方上下文库；不保留旧 Coroutine/InlineResume/双轨执行路径。
- 不实现 P1/P2 功能本身（只留接口/结构挂接点）；不引入多 OS 线程共享 VM/GIL、信号抢占或阻塞 Native 自动让出；不改 Python 脚本语法；Fiber/GreenThread 不承诺可序列化；插件 ABI v9 不新增槽位（外部 Native 默认不可切换）。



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



## Context

目标：完成 **Fiber Execution Engine + Cooperative Scheduler + Event Runtime + Structured Task Runtime** 的全量迁移。Fiber 是可复用执行单元，不是 GreenThread 子类；generator / asyncgen / 用户 Fiber / GreenThread 共用 C 栈、ValueStack、FrameStack、GC Root、异常、Yield/Resume、Native 恢复机制，差异仅在创建方式、生命周期、调度策略与公开 API。执行机制与调度策略分离：Fiber 执行，Scheduler 决定谁运行，WaitSet 决定等什么，Mailbox 收消息，FiberGroup 管任务关系，EventDispatcher 路由事件。

**不保留 ABI 兼容**：允许修改 `.pil` 插件 ABI、宿主 C++ API 与内部头布局；ABI 升级到新版本（不复用 v9），所有 `.pil` 按新头重建，旧 `.pil` 加载期明确拒绝，构建系统自动失效旧缓存。

硬门禁：
- 三层 VM/Fiber/Scheduler；ValueStack、FrameStack、Native C Stack、FiberExecState 四类资源不可互相替代。
- Fiber 为非移动 GC 对象；平台上下文抽象不引入 Boost/第三方上下文库。
- Close/RAII 逐层正常返回，不直接释放挂起 C 栈；`NativeFlags`/`NativeMode`；`NoSwitchGuard` 独立于 `NoGCGuard`。
- 协作式 Safepoint 抢占（非信号/非毫秒）；旧 `Coroutine`/`pyl_resume`/`InlineResume` 全量删除，无双轨兼容。
- OS Thread 状态按 Fiber 虚拟化（`errno`、`GetLastError()`、浮点控制状态等），Fiber Local/ContextVar/GC Root 各自独立。

---

## 一、Fiber 内核与全量替换（P0）

### 1. Fiber 核心

- `Fiber` 独立持有 `ValueStack`、`FrameStack`（连续帧栈、槽下标寻址）、`FiberContext`（C 栈）、`FiberExecState`、`FiberThreadState`、`FiberMailbox`、`FiberWaitState`；预留 `FiberScheduling { priority, quantum, quantum_left, ready_since, run_count, preempt_count }`。
- `FiberStatus` 仅表示生命周期：`NEW/READY/RUNNING/SUSPENDED/WAITING/CLOSING/COMPLETED/FAILED/CANCELLED/DEAD`；完成原因/取消原因不混入状态。
- `FiberContext`：Windows Win32 Fiber API（不重复分配 C 栈）；Linux/POSIX 受控 `ucontext` 或自研汇编；macOS 独立后端；接入 ASan/UBSan/Valgrind 栈切换通知；C 栈首次恢复按需创建；禁止删除当前运行 Fiber。
- Close/RAII：`close()` 置 `CLOSING` → 注入 `GeneratorExit` → 脚本 `finally`/Cleanup Registry → Native 通过 `pyl_call_status()` 错误状态逐层正常返回 → C++ RAII 析构 → 切出后在调度器/非当前上下文释放 C 栈 → `DEAD`；重复 close 幂等；关闭期间再 yield 报错；GC 原子阶段只发现入队，不执行用户代码；取消/关闭不依赖 C++ 异常跨 Native 帧展开。
- 删除旧引擎：`Coroutine`、`CallInfo`/`free_cis`、`pyl_resume`、`ResumeFrame`、`InlineResume`、`vm.inl_*`、`inl_resume_*`、`co_die_exit`、`co_finalize_dead` 及 `vm_exec.cpp` 生成器内联快路径/旧诊断计数。
- 生成器：`PF_GENERATOR` 返回 `FB_NEW` 生成器 Fiber；`next/send/throw/close`、`FORITER`、`pyl_iternext`、异步生成器协议统一走 Fiber resume/throw/close；`OP_YIELD` 挂起切回 caller，恢复后继续，`OP_RESUMEVAL` 保留。
- `async def/await/async with/async for` 仍编译为生成器式状态机，运行体为 Fiber；`asyncio.Task.__step/__wakeup` 触发 Fiber 切换；事件循环安全点 drain 外部事件/Timer/WaitSet。尾调用、异常表、traceback、monitoring、Frame、cProfile 全部迁移到 FrameStack/当前 Fiber。
- `NoSwitchGuard` 独立 RAII；`fiber_can_switch = no_switch_depth==0 && !closing && !exception_unwinding && !gc_critical`；显式 yield 在守卫内报错，抢占延迟；挂起 Fiber 持有 no-GC 区时 GC 资格检查暂停 GC。
- `NativeFlags`：`NF_MAY_GC / NF_MAY_YIELD / NF_MAY_REENTER / NF_BLOCKING / NF_NO_SWITCH / NF_THREAD_SAFE`；外部 `.pil` 默认 `NF_NO_SWITCH`；长循环必须 `pyl_gc_poll()`。

### 2. OS Thread State 虚拟化

新增每 Fiber 的 `FiberThreadState`，在每次切换保存/恢复：

```cpp
struct FiberThreadState {
  int saved_errno;
#ifdef _WIN32
  DWORD saved_last_error;
#endif
  // 浮点控制/状态（按平台和上下文后端能力保存）
  uint32_t mxcsr;      // x86_64/x86 SSE/AVX
  uint16_t x87_cw;     // x87 control word（若适用）
  // 其他经审计需要虚拟化的线程级状态
};
```

- `errno`：切换前保存到当前 Fiber，切换到目标后恢复目标值；确保上下文切换代码本身不会覆盖已保存值（保存顺序在平台调用前，恢复在目标恢复点最后执行）。
- Windows `GetLastError()`：同上保存/恢复；使用 `FIBER_FLAG_FLOAT_SWITCH`（x86 尤其必须；x64 按平台能力配置）确保浮点状态随 Win32 Fiber 保存。
- 浮点控制状态：Windows 通过 `FIBER_FLAG_FLOAT_SWITCH`；POSIX `ucontext` 后确认/补充保存 `mxcsr` 与 x87 控制字，自研汇编后端显式保存/恢复；浮点异常状态/舍入模式按平台定义；不同平台编译期/运行期验证。
- C++ `thread_local` **不自动虚拟化**，明确为 OS Thread 共享；Fiber Local 由 VM 管理（`FiberStorage`），ContextVar 为逻辑任务上下文，GC Root 按 Fiber 独立管理；五层作用域文档化：C++ Thread Local、VM Worker Local、Fiber Local、ContextVar、VM Global。
- 审计其他线程级状态：`errno`、`GetLastError()`、浮点环境、线程级 Native 库 TLS、locale/信号屏蔽（ucontext 信号掩码策略需明确）；不依赖未声明虚拟化的线程状态。
- 新建 Fiber 的初始线程状态：在首次恢复前从创建者快照/按平台约定初始化并文档化；主 Fiber 保存宿主线程进入 VM 时的原始状态，`vm_destroy` 恢复宿主线程状态。
- 验证：Native 回调内切换 Fiber 后 `errno`/`GetLastError()`/浮点舍入模式不被其他 Fiber 污染；恢复后原值保持不变；C++ `thread_local` 共享行为按文档测试。

### 3. GreenThreads 与 Safepoint 抢占

- 模块 `greenthread`（别名 `green`，可在 `fiber` 导出）：`GreenThread`、`spawn`、`yield_`、`resume/throw/close`、`current`、`run/run_until_complete/schedule`、`wait_event`、`all/dump/stats/dump_stacks`、`set_switch_interval/get_switch_interval`、`configure`。
- 单线程单调度器 FIFO ReadyQueue（侵入链，切换零 GC 分配）；同一时刻仅一个 Green Thread 执行；每 Fiber 独立 ValueStack/FrameStack/C 栈/roots/traceback/WaitState/Mailbox/Context。
- Safepoint 抢占：回边 poll、`OP_SAFEPOINT`、调用/返回安全点、Native `pyl_gc_poll()` 递减 `quantum_left`；归零且可切换时先完成安全点 GC/事件处理，保存 pc/FrameStack/FiberExecState，当前置 `READY` 队尾切调度器，恢复后从安全点后继续，不抛异常/不丢帧/保持 `try/finally`/局部变量；不可切换状态延迟 `preempt_pending`。无 poll 的 Native 循环不可抢占；`switch_interval` 为安全点 tick，非毫秒。

### 4. Event Runtime / Task Runtime

- `FiberEvent { type, FiberHandle target(id+generation), sequence, wait_token, payload }`；类型：`WAKE/CANCEL/THROW/TASK_COMPLETED/TASK_FAILED/CONFIG_CHANGED/USER_MESSAGE/TIMEOUT/INTERRUPT`。
- 事件分类存储：`TASK_COMPLETED/FAILED` 有序可靠队列；`USER_MESSAGE` FIFO Mailbox；`CONFIG_CHANGED` 版本合并；`CANCEL` 高优先级持久标志/原因；`INTERRUPT` 原子标志；`TIMER` 定时器结构。
- 外部线程只向 VM 级 `ExternalEventQueue`（MPSC+唤醒）提交纯 C++ payload（POD/引用计数缓冲区/持久句柄），禁止裸 `Value/GCObject*/Value*`；VM 主线程 `VMEventDispatcher` 校验 handle/token、转换 Value、释放 payload、路由 Mailbox/WaitState；Fiber 状态/栈仅 VM 主线程修改，每 Fiber 不加锁；现有 `aio`/`threads` 跨线程 post/wake 接同一入口。
- 优先级：P0 `CANCEL/THROW`（安全点处理，不直接释放 C 栈/改 FrameStack）；P1 `TASK_COMPLETED/TIMEOUT`；P2 `CONFIG_CHANGED`；P3 `USER_MESSAGE`；P4 普通调度。
- `VMConfig { version, 不可变快照 }`；`CONFIG_CHANGED` 合并为最新版本，Fiber 在安全点/恢复前按 `config_version_seen` 应用。
- Mailbox：容量/背压/FIFO；存入的 VM Value 发写屏障并纳入 Fiber GC 扫描/释放；外部 payload 所有权/析构规则明确。
- WaitSet：`wait_one/wait_any/wait_all/wait_timeout/select/join`；`FiberWaitState` 多 `WaitSource`、pending/completed、token；`await future` 统一到底层 WaitState；所有等待支持取消注册，超时/取消/死亡移除全部注册。
- `TimerService`：单调 steady clock、初始 Min-Heap（可替换后端）、单次/周期/取消、大量定时器不建每 Timer 线程；到期转 `TIMEOUT`。
- `FiberGroup/TaskGroup`：与 Fiber 分离，`id/parent/owner/children/active_count/first_exception/flags`；父等全部/任一子；父取消传播子；子异常按策略取消其他子；父结束禁止遗留未管理子任务；脚本 `async with TaskGroup`。
- `CancellationToken`：`cancel(reason=None)`、`token`、`is_cancelled()`、`check_cancelled()`、父子/组合传播、原因保存、清理阶段屏蔽普通取消、超时取消、重复取消幂等；协作式安全点检查、正常清理、不直接释放 C 栈；严格区分 `cancel()/close()/throw()`。

### 5. 同步 / 背压 / Wait Registration / Blocking Native

- **Fiber-aware Synchronization**：基于 Fiber 等待队列/WaitSet 的 `FiberMutex`、`FiberRecursiveMutex`（owner+depth）、`FiberSemaphore`、`FiberCondition`、`FiberRWLock`、`FiberBarrier`、`SyncEvent`（避免与消息 `FiberEvent` 冲突）；FIFO 公平唤醒、取消/超时安全移除、关闭清理、Condition 配套 mutex；Fiber 记录 `held_lock_count`；`NoSwitchGuard` 仅用于短暂 Native 临界区，跨异步等待持锁必须用 FiberMutex。
- **Backpressure / RuntimeLimits**：`max_fibers`、`max_ready`、`max_mailbox`、`max_pending_events`、`max_value_stack`、`max_frame_stack`、单 Fiber 最大 C 栈、每组最大并发、Native 阻塞队列容量；所有队列有容量策略；超限阻塞/抛 `CapacityError`/`await scheduler.wait_capacity()`/显式背压策略；统计当前/峰值；每类 Fiber 默认栈规格（Main 宿主栈、Generator/Async 小型按需、GreenThread 动态提交、特殊 Native 可配）。
- **Wait Registration 竞争与 Lost Wakeup**：每次等待独立 `WaitNode { FiberHandle fiber; uint64_t token; WaitStatus(PENDING/COMPLETED/CANCELLED); Value result; }`；协议：创建→注册→**注册后再次检查源是否已完成**→才置 `WAITING`；完成仅 PENDING→COMPLETED 一次；唤醒校验 token/节点身份；同一 Fiber 不重复入 ReadyQueue；迟到事件不唤醒新等待；`wait_any` 仅一个胜出，其余 CANCELLED 并取消注册；取消/超时/完成按事件优先级/注册顺序明确胜出；Fiber 死亡/关闭取消全部注册。
- **Blocking Native 隔离**：`NativeMode { SYNC, COOPERATIVE, BLOCKING }`；SYNC 短计算直接执行；COOPERATIVE 长循环必须 `pyl_gc_poll()`；BLOCKING 禁止 VM 主线程直接执行，投递 Worker Thread 池/队列，完成经 `ExternalEventQueue` 投递 `TASK_COMPLETED/TASK_FAILED`，脚本 `await` 返回 Future/WaitState；静态/运行时检查拒绝违规；Worker 队列受背压；Worker 只处理纯 C++ 数据；Worker 池关闭纳入 VM shutdown。
- **Fiber Stack Pool / Guard Page**：`FiberStackAllocator` 的 `allocate/release/trim/get_stats`；reserve/commit 分离、Guard Page、大小分类池、死亡栈缓存复用、空闲释放、高水位统计、栈溢出检测；Sanitizer 栈切换通知。
- **Fiber Local / Context Variables**：`fiber_local.set/get/delete` 与 `ContextVar`（copy/reset/传播策略）分离；五层作用域明确；OS Thread 状态按 `FiberThreadState` 虚拟化；线程级 Native TLS 等明确共享/恢复规则。
- **观测/统计**：ID、Parent ID、创建/最近运行时间、累计指令、Yield/Preempt 次数、Waiting 时间、Frame 深度、C Stack/ValueStack 峰值、异常次数、等待源、Run/Waiting/ReadyQueue 时间；`greenthread.all/current/dump/stats/dump_stacks`；预留 trace_id/span_id/parent_span_id/ Native Duration。

---

## 二、P1 / P2 边界

- **P1（预留结构/接口，内核稳定后实现）**：Deterministic Scheduler（固定 seed、switch trace、强制/随机切换点、事件顺序重放）、Fiber Tracing（Trace/Span ID、细分耗时、跨 Fiber 链）、Channel（Buffered/Unbuffered/Broadcast，独立对象）、Priority/Weighted RR + Aging、Deadline/Watchdog 与 Resource Limits（CPU 指令预算、墙钟 Deadline、单 Native 调用预算、栈/内存上限，依赖 safepoint+`pyl_gc_poll`）、等待图/死锁诊断、TaskGroup 高级异常策略、Broadcast Event、Fiber Supervisor。
- **P2（不纳入）**：Snapshot/Replay（未来仅诊断快照，不承诺完整执行状态恢复/跨进程迁移）、Scheduler Policy Plugin、Work Stealing、Fiber 跨 OS Thread 迁移、实时优先级、Actor、复杂 Select/Channel 组合。

---

## 三、ABI 与插件重建（不保留兼容）

- `src/host/pylua_ext.h` 升级新 ABI 版本（不复用 v9）：允许调整 `pyl_value`/句柄布局、槽位顺序与数量；新增/变更 NativeFlags/NativeMode、外部事件/线程安全完成投递、Blocking Native 注册与 Worker 完成通知、运行时配置查询等能力；不保留旧槽兼容别名。
- `src/host/pylua_api.h` 宿主 C++ API 同步升级（RuntimeLimits/Timer/事件投递/Fiber 管理查询等）。
- 加载器严格校验 ABI 版本与布局签名，旧 `.pil` 报明确 ABI mismatch；不提供兼容转换。
- 构建系统在 ABI 变化时自动失效 `build/Lib/pil-cache` 与旧 `.pil`，用新头重建全部 `.pil`；`PIL=all` 纳入迁移/CI 门禁；同步更新 ABI 工具与 embed 产物。
- 重建仓内插件：`_ctypes`、`_socket`、`_ssl`、`_sqlite3`、`_mariadb`、`_psycopg`、`pyexpat`、`_complex`、`_hashlib`、`_aes_gcm_siv`、`_redis`、`testext`/`testcxx`/`badlayout` 等；更新 `src/ext/*`、示例、ABI 布局断言、`插件开发.md`/`嵌入指南.md`。

---

## 四、实施阶段（每阶段可编译提交，最终单内核）

| 阶段 | 内容                                                         |
| ---- | ------------------------------------------------------------ |
| 1    | `FiberContext` 平台抽象、主线程转换、C 栈 reserve/commit/guard/sanitizer、`FiberThreadState` 保存恢复基础 |
| 2    | 非移动 `Fiber` + ValueStack + FrameStack + FiberExecState + Root/GC 扫描 + FiberStackAllocator |
| 3    | 删除旧 Coroutine/ResumeFrame/InlineResume，接主 VM           |
| 4    | Generator / yield from                                       |
| 5    | async / asyncgen / asyncio                                   |
| 6    | GreenThread + FIFO Scheduler + FiberScheduling + 观测/统计   |
| 7    | FiberEvent/Mailbox/WaitState/WaitNode/ExternalEventQueue/VMEventDispatcher/VMConfig/TimerService |
| 8    | FiberGroup/TaskGroup、CancellationToken、WaitSet、ContextVar/FiberLocal、Cleanup Registry、VMShutdownState、Backpressure/RuntimeLimits |
| 9    | FiberMutex/Recursive/Semaphore/Condition/RWLock/Barrier/SyncEvent + held_lock_count |
| 10   | NativeMode/Blocking Native Worker 隔离 + `pyl_gc_poll` + NoSwitchGuard + OS Thread State 完整验证 |
| 11   | Safepoint 抢占 + 事件优先级/延迟事件 + wait registration 竞争/取消注册 |
| 12   | 新 ABI 与全部 `.pil`/宿主 API 重建；Close/RAII、GC 移动、栈溢出、TLS 审计、静态门禁与全量回归 |

---

## 五、涉及文件

- 核心：`src/mm/value.h`、`src/pyl.h`、`src/vm/vm_internal.h`、新增/重写 `src/vm/vm_fiber.cpp`、`src/vm/fiber_ctx.*`、`src/vm/fiber_stack.*`、`src/vm/vm_exec.cpp`、`vm_call.cpp`、`vm_exc.cpp`、`vm_coro.cpp`。
- 运行时：新增 `src/core/fiber_runtime.*`（FiberManager、FiberGroup、WaitNode/WaitSet、CancellationToken、RuntimeLimits、FiberStackAllocator）、`src/core/event_queue.*`（ExternalEventQueue/Dispatcher/VMConfig/TimerService）、`src/core/fiber_sync.*`。
- 模块：新增 `src/runtime/fiber_mod.cpp`、`green_mod.cpp`、`event_mod.cpp`、`timer_mod.cpp`、`task_mod.cpp`、`sync_mod.cpp`；bootstrap 注册。
- GC/对象/生命周期：`src/core/gc.cpp`、`object.cpp`、`obj_proto.cpp`、`src/runtime/rt_lifecycle.cpp`、`monitoring.cpp`、`methods_seq.cpp`、`rt_async_match.cpp`。
- 编译器：`src/compiler/cg_func_class.cpp`、`cg_expr.cpp`、`cg_stmt.cpp`、`serial.cpp` 适配。
- ABI/插件/宿主：`src/host/pylua_ext.h`、`pylua_ext.hpp`、`pylua_api.h`、`src/ext/*`、`examples/*`、`build.sh`、`CMakeLists.txt`、ABI/embed 工具与插件测试。
- 门禁/测试/文档：`tools/trav_check.py`、`reentry_ptr_check.py`、`safepoint_check.py`；`tests/test_all.cpp`；新增 `tests/suite/826_fiber_*`；更新相关 docs。

---

## 六、测试与验收

- 全量现有 `tests/suite`、`tests/test_all.cpp`、`./build.sh check`；`release/debug/apicheck`；`PYLUA_GC_STRESS`/`PYLUA_GC_POISON`；ASan/UBSan/Valgrind 上下文切换。
- OS Thread State：Native 回调/多层切换后 `errno`、`GetLastError()`、浮点舍入模式/异常状态不串 Fiber；主 Fiber 与宿主线程恢复原始状态；Windows `FIBER_FLAG_FLOAT_SWITCH` 验证；C++ `thread_local` 共享行为按文档。
- RAII/Close：lock_guard/自定义析构跨 yield/GeneratorExit 正常析构；重复 close 幂等；GC 关闭 finally/defer；VMShutdown 顺序；Native `sorted(key=...)` 内挂起与错误逐层返回。
- GreenThread/Safepoint：隔离/FIFO/显式 yield/resume；回边/`OP_SAFEPOINT`/`pyl_gc_poll` 公平交替；无 poll 不抢占；try/finally/深栈/生成器内抢占恢复完整；Guard Page/递归超限；10000 未启动生成器不建 C 栈、栈池复用/统计。
- 事件/等待：ExternalEventQueue→Dispatcher→WaitState；Lost Wakeup 双检查；wait_token 迟到丢弃；WaitNode 仅完成一次；ReadyQueue 不重复；wait_any 单胜出/其余取消注册；USER_MESSAGE FIFO/背压；CONFIG_CHANGED 版本合并；优先级；Mailbox Value GC 根扫描；payload 所有权释放。
- Task：TaskGroup 父子取消/异常策略/无遗留子任务/等待任一；CancellationToken 传播/原因/幂等/屏蔽/超时且 cancel/close/throw 区分；TimerService 单次/周期/取消/大量定时器/单调时钟；ContextVar/FiberLocal 隔离传播；统计与 dump_stacks。
- 同步/背压/Blocking：FiberMutex 等跨 yield 等待不阻塞 OS Thread/FIFO/取消清理/held_lock_count；RuntimeLimits 与 wait_capacity；BLOCKING Native 经 Worker 池与 Dispatcher/WaitState；COOPERATIVE 长循环 poll；NF_NO_SWITCH/NoSwitchGuard；违规调用静态/运行时拒绝。
- ABI：旧 `.pil` 明确拒绝；`PIL=all` 重建全部仓内插件；插件/宿主示例、apicheck、布局断言、embed 构建与插件测试全绿。

## 非目标

- 不引入 Boost 或第三方上下文库；不保留旧 Coroutine/InlineResume/双轨路径；不保留旧 `.pil` ABI 兼容。

- 不实现 P1/P2 功能本身（仅预留）；不引入多 OS 线程共享 VM/GIL、信号抢占、阻塞 Native 自动让出（BLOCKING 必须 Worker 隔离）、不改 Python 脚本语法、不承诺 Fiber/GreenThread 可序列化。

  

## 实施方式（按最新要求）

- **先实现代码功能，按阶段推进**：沿用已确认的全新 Fiber 内核架构（非移动 Fiber、独立 ValueStack/FrameStack/Native C Stack/FiberThreadState、平台 FiberContext 无 Boost、OS Thread 状态虚拟化、Generator/async 全量迁移、GreenThread + Safepoint 抢占、Event/Mailbox/WaitState/Dispatcher/Timer、FiberGroup/CancellationToken/WaitSet/ContextVar/Cleanup/VMShutdown、FiberMutex 等同步原语、Backpressure、WaitNode 竞争处理、NativeMode/Blocking Native、Stack Pool、观测统计、新 ABI 不兼容并重建所有 `.pil`）。
- **每阶段只做最小冒烟验证并提交 git**：阶段代码完成后做该阶段可编译检查 + 针对该阶段的最小冒烟用例，然后单独提交；不在每阶段跑全量 suite/tests/check。
- **P0 全部完成后**：统一执行全量回归（`./build.sh release/debug/apicheck`、`--test-suite tests/suite`、`tests`、`check`、GC Stress/Poison、新 ABI 重建全部 `.pil` 与插件/宿主示例）并修复回归。
- 当前分支为 `orm`，工作树干净；按阶段直接在当前分支提交，不推送，除非另行指示。

## 阶段顺序

1. `FiberContext` 平台抽象（Win32 Fiber API/POSIX ucontext 或自研汇编，无 Boost）、主线程转换、C 栈 reserve/commit/guard/Sanitizer hooks、`FiberThreadState`（`errno`/`GetLastError`/浮点控制状态）保存恢复。
2. 非移动 `Fiber`、独立 `ValueStack`/`FrameStack`/`FiberExecState`、Root/GC 扫描适配、`FiberStackAllocator`（按需 C 栈/栈池/Guard Page）。
3. 删除旧 `Coroutine`/`CallInfo`/`pyl_resume`/`ResumeFrame`/`InlineResume`/`vm.inl_*` 及生成器内联路径，接入主 VM 执行与关闭/RAII 流程。
4. Generator / `yield from` / `send`/`throw`/`close` 迁移到 Fiber；`OP_YIELD` Fiber 挂起实现。
5. `async`/`await`/async generator/`asyncio` 全量走 Fiber 路径；`Task.__step`/`__wakeup` 切换机制。
6. 单线程 GreenThread + FIFO Scheduler + `FiberScheduling` 预留 + 观测统计（all/current/dump/stats/dump_stacks）。
7. FiberEvent/Mailbox/WaitState/WaitNode/ExternalEventQueue/VMEventDispatcher/VMConfig/TimerService（wait_token、优先级、配置版本合并）。
8. FiberGroup/TaskGroup、CancellationToken、WaitSet（wait_any/wait_all/select/join）、ContextVar/FiberLocal、Cleanup Registry、VMShutdownState、RuntimeLimits/Backpressure。
9. Fiber 同步原语：FiberMutex/RecursiveMutex/Semaphore/Condition/RWLock/Barrier/SyncEvent + `held_lock_count`。
10. `NativeFlags`/`NativeMode`（SYNC/COOPERATIVE/BLOCKING）、Blocking Native Worker 池与 ExternalEventQueue 完成投递、`pyl_gc_poll` 规则、`NoSwitchGuard`。
11. Safepoint 抢占（回边/`OP_SAFEPOINT`/调用返回安全点/`pyl_gc_poll` tick）、事件延迟处理、WaitNode 取消注册/Lost Wakeup 双检查竞争处理。
12. 新 ABI 版本（不复用 v9）与 `pylua_ext.h`/`pylua_ext.hpp`/`pylua_api.h` 更新、全部仓内 `.pil` 重建（`_ctypes`/`_socket`/`_ssl`/`_sqlite3`/`_mariadb`/`_psycopg`/`pyexpat`/`_complex`/`_hashlib`/`_aes_gcm_siv`/`_redis`/测试插件）、构建缓存失效与旧 `.pil` 版本拒绝。

## 关键约束（编码时执行）

- 三层架构与四类资源严格分离；Fiber 非移动；关闭/取消走注入 `GeneratorExit` + Native 逐层正常返回 + RAII 析构，不直接释放挂起 C 栈。
- `NoSwitchGuard` 独立于 `NoGCGuard`；事件只由 VM 主线程修改 Fiber 状态/栈，外部线程仅提交纯 C++ payload；Mailbox 内 VM Value 纳入 GC 根扫描。
- Safepoint 抢占是协作式安全点抢占，Native 长循环依赖 `pyl_gc_poll()`；`switch_interval` 按 tick 不按毫秒。
- 每阶段新增最小冒烟测试（新增/更新 `tests/suite` 脚本或必要时 `tests/test_all.cpp` 小用例），但暂不跑全量回归。
- 阶段 12 及 P0 完成后执行整体测试与回归修复后再汇总；P1/P2（Channel、Deterministic Scheduler、Tracing 完整、Priority/Aging、Deadline/Watchdog、死锁诊断、Supervisor、Snapshot/Plugin 等）本轮只预留结构，不实现功能。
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

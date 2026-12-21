# 代码审核：Fiber VM 与 GC 内存管理（2026-12-21）

- **范围**：`src/`（不含 `src/ext`）中基于 Fiber 的 VM 执行/调度子系统与 GC 内存管理。
- **基线**：分支 `fiber`，HEAD `8442870`，工作区 clean。探针用 `build/pylua.exe`（07:58 构建，晚于全部源码最后修改时间 07:56，与 HEAD 一致）。
- **方式**：只读。未改任何源码/测试/文档；探针写在仓库外 `C:\Temp\audit_fiber_1221\`，共 7 个，均 ≤ 20 行。
- **结论**：**FATAL 1 项、HIGH 3 项、MEDIUM 7 项**，另有 LOW/PERF/DOC 与 2 条已排除疑点。FATAL 与 3 条 HIGH 均有探针坐实。
- **后续**：同日按 §7 顺序执行修复，F-01/H-01/H-02/H-03/测试盲区与 M-01…M-05、M-07 均已提交（M-06 的触发前提被 F-01 消除），见 §8。

---

## 1. 覆盖度（如实声明）

### 1.1 逐行通读

| 文件 | 说明 |
|---|---|
| `src/vm/fiber_ctx.{h,cpp}`、`fiber_stack.h`、`fiber_core.{h,cpp}`、`fiber_scheduler.{h,cpp}`、`vm_fiber.{h,cpp}`、`vm_internal.h` | Fiber 平台层全部 |
| `src/vm/vm_coro.cpp` | `pyl_resume`/`coroutine_entry_body`/协程与帧栈 |
| `src/runtime/fiber_mod.cpp` | 全部 2323 行：用户 fiber、GreenThread 调度器、WaitQueue、事件/mailbox、限额 |
| `src/runtime/blocking_mod.cpp`、`src/core/fiber_worker.{h,cpp}`、`src/core/fiber_event.{h,cpp}` | 阻塞桥、工作线程池、事件队列/定时器 |
| `src/runtime/executor_mod.cpp` | Fiber 任务执行器 |
| `src/mm/gc.cpp` | 收集器主体全部（分配/标记/搬迁/记忆集/屏障/minor/major/终结器/弱引用） |
| `src/pyl.h` 相关段 | `FiberCore`/`FiberExecState`/`FrameStack`、守卫（`NoGCGuard`/`CallDepthGuard`/`NoSwitchGuard`）、`Root`/`RootScope`/地址锚根 |

### 1.2 大部分通读

| 文件 | 已读 | 未读 |
|---|---|---|
| `src/core/gc.cpp`（2329 行） | 1–1139、1390–2480：uid 侧表、全部 `gc_trav_*`、`gc_trav_coroutine`、`gc_rescan_coroutines_minor`、`gc_mark_roots`、终结/弱回调钩子、`gc_before_sweep`、`gc_free_coroutine`、分配 facade、阈值、`gc_check`/`gc_minor`/`gc_full` | 1140–1390（池销毁/payload 记账）、2480 之后（配置面） |
| `stdlib/greenthread.pyl` | `GreenThread`/`spawn`/`run` 段 + `_ALL`/`_BY_ID` 全部引用点 | 其余脚本层同步原语 |
| `src/runtime/rt_lifecycle.cpp` | `vm_destroy` 全部、`vm_bootstrap` | 其余 |

### 1.3 只读了指定函数

`src/mm/immix.cpp`（`begin_collection`/`sweep`/`finish_collection`/`clear_marks`）、`src/mm/old_space.cpp`（`begin_sweep`/`sweep_step`/`finish_sweep` 开头）、`src/core/repr.cpp`（list/tuple repr 的地址锚根段）、`src/vm/vm_exec.cpp`（`OP_YIELD` 处理器）、`src/runtime/methods_seq.cpp`（`pyl_gen_close_for_gc`）、`src/core/aio.cpp`（`pyl_aio_unwatch` 尾段/`release_owner`/`mark_posts`/`drain_posts`）。

### 1.4 未审（仅 grep，未读）

`src/mm/{roots,conservative,interrupt,allocator,error}.*`、`immix.cpp` 的分配路径、`old_space.cpp` 其余、`src/core/gc.cpp` 1140–1390、`src/vm/vm_exec.cpp` 其余 ~3400 行与全部安全点位置、`vm_call.cpp`/`vm_exc.cpp`/`vm_arith.cpp`、`src/core/{channel,thread_shared,obj_*,strfind,…}`、`src/runtime/*` 其余、`src/compiler`、`tools/` 门禁脚本。

> 注意：`PYLUA_GC_STRESS=1` 走的是 `gc_full`（major），现有全部 GC 压力测试都**测不到"仅 minor 搬迁"**与 Fiber 挂起帧的组合——本次 FATAL 正是这个盲区。（已在 `4d52e71` 补 `gc.collect_minor()` 与 `PYLUA_GC_STRESS_MINOR=1`，见 §8。）

---

## 2. FATAL

### F-01 从原生回调内部切出 Fiber 没有守卫：挂起原生帧的地址锚根被摘除 → use-after-move / 类型混淆

**位置**
- `src/runtime/fiber_mod.cpp:65-83` `nf_yield`（`fiber.yield_`/`fiber.suspend`），`switch_to` 在 :79
- `src/runtime/fiber_mod.cpp:716-731` `green_suspend_current`（`_sched_wait`/`_sched_sleep`/`_wq_wait`/`_wq_wait_event`/`_io_wait` 的公共挂起点），`switch_to` 在 :724
- 对照：`src/vm/vm_exec.cpp:3632-3633` 的 `OP_YIELD` **有**同款守卫：

```cpp
if (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
    pyl_error(vm, EXC_RUNTIME, "cannot yield across a native call boundary");
```

**机理**
1. 生成器的 `OP_YIELD` 只会在该协程自己的最外层 `pylV_execute` 出现，且被上面的守卫拦住嵌套；但 `nf_yield`/`green_suspend_current` 是普通原生函数，可从任何"原生 → 脚本回调"里调用（`__repr__`/`__str__`/`__eq__`/`__hash__`/`sorted` 的 key、描述符 `__get__`、`json.dumps(default=)`、`re.sub` 回调、弱回调 drain、监控回调……全仓约 250 处带地址锚根的重入点）。
2. 此时 Fiber 的 C 栈上仍挂着原生帧（例如 `src/core/repr.cpp:264` 的 `Root<Value> pself(RootLocalTag{}, vm, v)`）。锚节点在 VM 全局链 `vm.addr_roots` 上，本来会被 GC 正常扫描。
3. 切回恢复者后，`pyl_resume` 无条件执行 `pyl_addr_root_land(vm, addr_root_n0)`（`src/vm/vm_coro.cpp:912`，实现在 `src/pyl.h:2837-2854`）：把水位以上的锚节点**全部**摘除并置 `p = nullptr`——设计初衷是清理"被抛弃的帧"，但这里帧还活着，只是随 Fiber 挂起。
4. 恢复者随后触发年轻代搬迁，这些局部 `Value` 不再被回写；Fiber 恢复后原生帧用陈旧指针继续执行。另外按**地址**键控的全局重入守卫（`repr_active_push(o)`）也会因对象搬迁 + 地址复用而串味。

**探针**（普通模式，无任何 GC 环境开关）

`p02_yield_native.py`——600 个 `fiber.Fiber`，函数体 `repr([A()])`，`A.__repr__` 里 `fiber.yield_()`；恢复者做一轮年轻代分配后逐个恢复：

```
BAD 47 [A(), 340290, 340291, 340292]      ← 挂起的 repr 帧读到被重新分配的无关列表
BAD 49 [A(), 340295, 340296, 340297]
StopIteration                             ← 第 17 个 Fiber 状态被破坏，resume 直接抛
EXIT=1
```

`p03_green_native.py`——同一形态走 GreenThread（`__repr__` 里 `gt.sleep(0.02)`，另起一个 churn 线程）：

```
done 300 bad= 244
BAD (64, '[...]')  …                      ← 300 个线程 244 个结果错误
```

**影响**：公开脚本 API（`fiber.yield_`、`greenthread.sleep/join/Channel.recv/锁.acquire` 等）在任意日志/格式化/排序回调里调用即可触发；结果是读已重新分配的内存、错误返回值、Fiber 状态损坏。属内存安全问题。

**建议**：两个直接 `switch_to` 入口加与 `OP_YIELD` 同口径的嵌套守卫并报 `cannot yield across a native call boundary`；把 `switch_to` 调用点纳入 `reentry_ptr_check.py` 的重入调用清单；长期方案是 `pyl_resume` 按 Fiber 保存/恢复 `addr_roots` 链段，而不是按全局水位摘除。p02/p03 可直接作回归用例。

---

## 3. HIGH

### H-01 C++ 调度器与事件注册表持有裸 `Coroutine*` 但不是 GC 根；协程释放时不清理这些表

**位置**：`src/runtime/fiber_mod.cpp:273-302`（`GreenRt::ready`/`waits[].waiter|targets`/`wait_queues[].waiters`）、`:18-30` 与 `:2039-2053`（`VMEventDispatcher::registry`）；`src/core/gc.cpp:1262-1298`（`gc_free_coroutine` 只摘 `co_roots` 与事件注册表，不动调度器表）。`gc.cpp` 中没有任何对 `vm.green_rt`/`vm.event_disp` 的根枚举。

**探针** `p05_sched_root.py`：`fiber._sched_add(f)` 后丢弃句柄 → `gc.collect()` ×2 → 用 12 万个 bytes 填充老年代空洞 → `fiber._sched_run()`：

```
CRASH code=0xc0000005
EXIT=-1073741819
```

同一根因的相邻路径：以 CO_SUSPENDED 被终结的协程（`pyl_gen_close_for_gc` 注入 GeneratorExit）若在 `finally` 里再次等待，会以"已终结 + SUSPENDED"状态留在 `rt->waits`，随后被清扫 → 定时器到期时 `green_wake_waiter` 向已释放对象写入并入队。

**现状**：`greenthread.pyl` 路径没有崩，只是因为 `_ALL` 永不释放线程（见 H-02）——C++ 层的存活性完全依赖一个脚本层列表。

**建议**：在 `gc_mark_roots` 增加枚举调度器表与注册表的钩子（协程非移动，只需保活），或至少在 `gc_free_coroutine`/`gc_before_sweep` 里摘表；`gc_is_finalizable` 对 CO_NEW 协程的语义需一并明确。

### H-02 `greenthread.pyl` 的 `_ALL`/`_BY_ID` 永不清理：已结束 GreenThread 常驻 + `spawn()` O(n²)

**位置**：`stdlib/greenthread.pyl:7-8`、`:399-400`（只增）、`:484-491`（`spawn` 每次全表扫描 `x.alive()`）、`:519`、`:663`、`:724`。

**探针** `p07_all.py`（3000 个立即返回的线程）：

```
spawn_s=2.36 run_s=0.04
registry_total=3000 finished_thread_still_alive=True
```

- 每个 GreenThread 连同其 `Fiber`（含 `FiberContext`：1MB 保留 / 64KB 起提交的栈）、context、结果/异常在 VM 生命周期内永不释放。
- `spawn` 的 O(n²)：3000 次耗时是实际运行这些线程的 ~60 倍。
- `_BY_ID` 以 `id(self._ft)`（对象地址）为键，目前靠"永不释放"避免地址复用串味；一旦修掉泄漏，`gt.current()` 会返回错误对象。

**建议**：完成即从 `_ALL`/`_BY_ID` 摘除（或改弱引用）；`spawn` 的 alive 计数改用已有的 `vm.fiber_live_count`；`_BY_ID` 改用单调递增序号。

### H-03 WaitQueue 表只增不删

**位置**：`src/runtime/fiber_mod.cpp:1372-1387` `nf_wq_new` → `rt->wait_queues[id] = …`。全仓无 `wait_queues.erase/clear`。

每个 `Future()`（`greenthread.pyl:96`）、`WaitSet()`（`:248`）、Channel/各类 Fiber 锁都各自 `_wq_new()`，每个对象在 VM 生命周期内固定泄漏一个 `unordered_map` 节点 + 一个 `deque`。asyncio 这类每任务/每 await 建 Future 的负载会无界增长。

**建议**：提供 `_wq_destroy` 并在脚本层对象释放/关闭时调用，或改为引用计数。

---

## 4. MEDIUM

| 编号 | 问题 | 位置 |
|---|---|---|
| M-01 | 调度器把唤醒值拷到未根局部 `arg` 后立刻清根 `co->green_wake = VAL_NONE`，之后才跨 `green_context_set_current`（首次调用会分配）传给 `pyl_resume`。当前靠"该调用稳态不分配"侥幸成立，违反"未根返回值立即写入扫描区"契约。 | `fiber_mod.cpp:1067-1082` |
| M-02 | `ex_wait_result` 的等待循环不检查 `core->broken`：worker VM 启动失败/崩溃后，`timeout=None` 的等待永久挂起且不响应中断。 | `executor_mod.cpp:446-471` |
| M-03 | `ex_submit` 在持有 `core->mu` 时调用会分配/可触发 GC 的 `pyl_error`；终结器里再 `submit()` 同一执行器会对非递归锁自锁死。 | `executor_mod.cpp:276-295` |
| M-04 | `pyl_event_dispatch` 异常路径对 `batch` 中**已成功入 mailbox** 的事件再次 `payload.clear()` → 双重释放（仅 OOM 路径可达）。 | `fiber_mod.cpp:2110-2115` vs `:2035` |
| M-05 | `fiber_run_cleanup` 在 `coroutine_entry_body` 的 try 之外调用 `pyl_call_status`，而后者的 `CallDepthGuard` 位于其自身 try 之前、可直接抛 `PylThrown`。深度恰在上限附近的带 `fiber.defer` 的 Fiber 结束时，异常逃出 Fiber 入口 → `win_fiber_entry` 的 `catch(...)` → `std::abort()`。 | `vm_coro.cpp:671-690`、`:808`；`vm_call.cpp:1190-1191` vs `:1217`；`fiber_ctx.cpp:183-192` |
| M-06 | 挂起 Fiber 被回收时不展开原生帧：`gc_free_coroutine` 直接 `DeleteFiber`/`munmap` 丢弃 C 栈。停在原生帧里的 Fiber 一旦被回收，其帧上的 C++ 堆缓冲（`StrBuf` 等）、`FILE*`、持有的互斥量永不释放，按地址键控的全局守卫（`repr_active`）永不弹出。 | `gc.cpp:1287-1291` |
| M-07 | 工作线程完成回调从非 VM 线程读 `vm.event_disp`（普通指针，无同步）后 `queue.push`。`vm_destroy` 顺序是对的（先 join 再销毁事件），但与惰性创建/销毁之间存在数据竞争窗口。 | `blocking_mod.cpp:94-95`、`executor_mod.cpp:94-95`、`fiber_mod.cpp:2120-2132` |

---

## 5. LOW / PERF / DOC

- **L-01** `FiberContext::destroy()` 对当前运行上下文静默返回（`fiber_ctx.cpp:413-416`），但三处调用方随后无条件 `delete`：`impl` 与 OS Fiber 泄漏、`ConvertFiberToThread()` 永不执行。`vm_destroy` 必中——`pyl_fiber_ctx_destroy_main`（`rt_lifecycle.cpp:769`）销毁的正是当前上下文。
- **L-02** `nf_event_post` 不校验 `type`，随后 `co->pending_event_flags \|= (1u << (uint8_t)ev.type)`（`fiber_mod.cpp:2023`）对 ≥32 的移位是 UB。
- **L-03** `fiber._enable_preempt` 接受任意 `T_COROUTINE`；作用于 stackless 生成器时，抢占被当作一次 `yield None` 注入数据流（`fiber_mod.cpp:107-126`）。
- **L-04** `_sched_timer_add` 的 `_timer_roots` 槽位只置 `None` 不复用（`fiber_mod.cpp:434-442`、`:1632-1636`），一次性定时器累积空洞。
- **L-05** `FiberWorkerPool::start()` 先置 `running_ = true` 再建线程；线程创建抛异常时 `pyl_native_invoke` 泄漏 `job`，且后续 `start()` 直接返回 true 而无 worker，任务永不执行。`shutdown()` 先排空队列再 join：`vm_destroy` 可被最多 `max_queue`×30s 的 `_blocking.run_delay` 阻塞。`fiber_worker.cpp:12-21`、`:74-89`。
- **L-06** `gc_trav_coroutine` 把 `co->caller` 当强引用标记（`gc.cpp:550-551`），而 `fiber_runtime_resume` 会把它设为 `&vm.main_co`——该路径目前无产品引用，一旦启用会把主协程当堆对象压入灰栈。
- **L-07** POSIX 后端 `g_posix_start` 是普通静态（`fiber_ctx.cpp:197`），多 OS 线程并发创建 Fiber 会竞争；macOS 的 `swapcontext` 已弃用。本机为 Windows，未验证。
- **P-01** 每个协程创建都执行 `pyl_thread_shared_new_owner_token()`（原子自增）+ `pyl_event_register`（`unordered_map` 插入）（`vm_coro.cpp:429`、`:445`）；stackless 轮之后普通生成器/生成器表达式仍走这条路径。
- **P-02** 调度器每次取就绪线程对 `ready` 扫三遍（`fiber_mod.cpp:1030-1062`）。
- **D-01 死代码/死机制**：`GreenScheduler`、`fiber_runtime_*`、`fiber_set_current_main`、`fiber_current`、`FiberStackAllocator` 在 `src/` 内零引用（只有 `tests/*_smoke.cpp`）；`NoSwitchGuard` 全仓零实例化、`fiber_can_switch` 未被调用（`nf_yield`/`pyl_green_preempt_take` 里的 `no_switch_depth` 检查因此恒为 0）；`vm.gc.exec_depth`、`vm.shutdown_state` 只写不读（"分阶段关闭"仅 `fiber.vm_state()` 可观测）；`FiberCore::ex/sched/entry/args/kw/result/host_entry` 仅为死路径服务，却被 `gc_trav_coroutine` 与 `gc_rescan_coroutines_minor` 每轮遍历。
- **D-02** 注释过期：`fiber_core.h:16`"阶段3将改为 VM alloc_fn / 精确根策略"；`executor_mod.cpp:517` 行格式（`{    if`）。

---

## 6. 已排除的疑点（记录以免重查）

| 疑点 | 排除依据 |
|---|---|
| `gc_rescan_coroutines_minor`（`gc.cpp:576-665`）不扫 `co->open_upvals`，疑似 minor 误收幼年 Upvalue | `T_UPVAL` 不在 `gc_type_movable`（`gc.cpp:1625-1653`），`Heap::allocate_impl` 对非移动类型 `force_old`（`mm/gc.cpp:358-359`）——Upvalue 恒出生老年代，minor 不会回收。探针 `p01` 正常/压力模式均通过。 |
| Fiber 在函数体顶层 `fiber.yield_()` 挂起后，major 收尾的 `gc_shrink_suspended_stacks` realloc 值栈，`pylV_execute` 缓存的 `base` 悬垂 | `pylV_execute` 在原生调用返回后本就从 `ci->base` 重同步（普通重入同样要求）。探针 `p06` 返回正确。 |
| GC 根模型对 Fiber 的基本处理 | 干净切出点（`OP_YIELD`、安全点抢占、`coroutine_entry_body` 循环）下 C 栈无残留 GC 指针；`Root`/`RootScope` 槽按协程分区并被 trav/rescan 覆盖；运行链 `vm.co`+`prev` 显式挂根；`NoGCGuard` 等计数型守卫跨 Fiber 按总和保持一致。未发现问题。 |

---

## 7. 建议的修复顺序

1. **F-01**：`nf_yield` 与 `green_suspend_current` 加嵌套守卫（改动约 4 行）+ p02/p03 入 suite。这是唯一能从公开 API 造成内存破坏的项。
2. **H-01**：调度器表纳入 GC 根枚举或在协程释放时摘表 + p05 入 suite。
3. **H-02 / H-03**：脚本层注册表完成即摘除、`spawn` 计数改用 `fiber_live_count`、WaitQueue 增加销毁入口。
4. **测试盲区**：增加"仅 minor 搬迁"的压力档（当前 `PYLUA_GC_STRESS` 只触发 `gc_full`），专门覆盖"挂起 Fiber × 年轻代搬迁"。
5. MEDIUM 批次：M-05（把 `fiber_run_cleanup` 纳入 try）、M-02/M-03（executor 等待与锁内抛错）、M-01、M-07。（初稿此处把 `fiber_run_cleanup` 误写为 M-04；M-04 是事件派发异常路径的双重清理，执行时一并修复，见 §8。）

---

## 8. 修复状态（2026-12-21，按 §7 顺序执行）

分支 `fiber`，自 `8442870` 起 12 个修复/特性提交（另加本报告的 docs 提交；均未 push），每个缺陷一个提交。本轮未改 `src/pyl.h`。

| 项 | 提交 | 修复内容 | 回归用例（括号内为修复前的阴性对照） |
|---|---|---|---|
| F-01 | `6324049` | `fiber_check_not_nested()`（与 `OP_YIELD` 同判据）接入 `fiber.yield_`、`green_suspend_current` 以及所有登记等待/监听的原语（登记之前）；executor 本地任务改为脚本层直接调用 | 862（`fiber-repr NO-RAISE`）；827 同步新口径 |
| M-05 | `43400d6` | `fiber_run_cleanup` 的 `pyl_call_status` 纳入 try：`PylThrown` 静默丢弃、外来异常按 MemoryError 收口 | `tests: fiber_cleanup_depth_limit`（`fiber entry escaped unknown exception` → abort） |
| H-01 | `50c6daa` | `gc_mark_roots` 调 `rt_fiber_green_mark_roots()`，把调度器表（ready / waits 的 waiter 与 targets / wait_queues 的 waiters）里的协程显式挂根 | 863（`0xC0000005`） |
| H-03 | `aca91ea` | `nf_wq_new` 每新建 512 个队列清扫一次无等待者的非 external 队列；`_wq_wait` 对已回收 id 按需重建；新增 `fiber._wq_count()` | 865 |
| H-02 | `715857b` | 注册表只登记未完成线程；`spawn` O(1) 计数；`wait_any`/`select` 按实参身份映射 | 864（注册表不摘除；旧异常被第二次 `run()` 重抛） |
| 测试盲区 | `4d52e71` | `gc.collect_minor()`、`gc.stress_minor_on()`、`PYLUA_GC_STRESS_MINOR=1`（`gc.stress == 2`：每个安全点一次 minor，不触发 major） | 866 |
| M-01 | `9e3e1ad` | `nf_sched_run` 先做上下文切换/计数/trace，再把唤醒值从 `co->green_wake` 取走直传 `pyl_resume` | 无确定性复现（见下） |
| M-02 | `8b647a3` | `ex_wait_result` 等待循环检查 `core->broken` → `RuntimeError("executor worker failed")` | `tests: executor_broken_wait`（用旧 executor 目标文件重链：永久挂起） |
| M-03 | `342bd70` | `ex_submit` 锁内只判定/入队，出锁后再 `pyl_error` | 无确定性复现（见下） |
| M-04 | `d52bc75` | 事件成功入 mailbox 后清空批内副本的 payload 所有权字段（派发循环的异常收尾不再双重 release） | 无法自动化（见下） |
| M-07 | `1c4f2b5` | `pyl_event_queue_handle(VM&)` + `pyl_event_queue_post(handle, …)`（声明在 `stdlib_internal.h`）；blocking/executor 在 pump 登记时由 VM 线程取得句柄，worker 只经句柄投递 | 数据竞争无确定性复现；pump 路径由 839/852/855 与 `tests: fiber_executor` 行为覆盖 |
| M-06 | 未单独修 | 触发前提是"Fiber 停在原生帧里时被回收"：该切出形态已被 F-01 拒绝；经调度器登记的挂起协程被 H-01 挂根，不会再被 GC 终结。若将来重新允许原生帧内切出，须重评 | — |

**编号更正**：§4 表中 M-04 = 事件派发异常路径双重清理、M-05 = `fiber_run_cleanup` 在 try 之外。§7 第 5 条初稿把后者误写为 "M-04"，提交 `43400d6` 的说明沿用了该写法（实际修复的是 M-05）。本轮两者均已修复。

**无法自动化的项及原因**：

- M-01：`green_context_set_current` 稳态不分配，只有该调用恰好触发 GC 时才暴露，需故障注入才能确定性复现。行为覆盖：828–864 的全部调度器唤醒路径（含 minor 压力档冒烟）。
- M-03：需要"`pyl_error` 构造异常实例时触发 GC，且终结器里再次 `submit` 同一执行器"，不改引擎无法确定性构造。行为覆盖：852/855、`tests: fiber_executor`、`tests: executor_broken_wait`。
- M-04：需要 OOM 恰好落在同一批事件派发中途，且事件 payload 带 `release` 函数——仓内目前没有任何生产者设置 `payload.data/release`（`pyl_event_post_raw`/`_event_post` 都不设），实际不可达。
- M-07：数据竞争（本机无 TSan）。行为覆盖见上表。

**行为变更（需知悉）**：

1. Fiber / GreenThread 只能在 Fiber 体层级切出。原生函数回调脚本期间（`sorted`/`map` 的 key、`__repr__`、比较回调等）调用 `fiber.yield_()`、`gt.sleep()`、`gt.yield_()`、`Future.wait()` 等一律抛 `RuntimeError("cannot yield across a native call boundary")`，与生成器 `OP_YIELD` 的既有口径一致。827 原先断言的"在 `sorted` 的 key 回调里 `fiber.yield_()`"属于该路径，已改为脚本层等价用例 + 拒绝断言。
2. `executor.Executor(workers=0)` 在 GreenThread 内提交的本地任务改为脚本层直接调用任务函数（不再经原生 `_ex.call` 跳板）；任务体内的协作等待语义不变。
3. greenthread：`gt.all()` 只返回未完成线程；`stats()['total']` 仍是累计创建数；失败且未受监督的线程异常只由下一次 `run()` 抛出一次（此前每次 `run()` 都重抛）；`max_fibers` 按"登记在册的未完成线程数"判定（达到上限时先同步一遍，排除已跑完但尚未被观察到的线程）。
4. 已被空闲回收的 WaitQueue id 在 `_wq_wait` 时按需重建；从未签发的 id 仍抛 `ValueError`。external 队列（pump 用）不参与回收。
5. 新增 `gc.collect_minor()`、`gc.stress_minor_on()`、`fiber._wq_count()`、环境变量 `PYLUA_GC_STRESS_MINOR`。

**门禁结果**：

| 轮次 | 并行 suite | `build/tests` | `build.sh check` |
|---|---|---|---|
| 第 1 轮（F-01、M-05） | 675 / 0 | 40379 / 0 / 26 skipped | PASS |
| 第 2 轮（H-01、H-03、H-02） | 678 / 0 | 40379 / 0 / 26 | PASS |
| 第 3 轮（测试盲区、M-01/02/03/04/07） | 679 / 0 | 40382 / 0 / 26 | PASS |

附加：第 3 轮在 `PYLUA_GC_STRESS_MINOR=1` 下用 `--test-suite`（`PYLUA_SUITE_ONLY`）跑 826–866，41 / 0。

**未处理（不在 §7 顺序内）**：L-01…L-07、P-01/P-02、D-01/D-02。

---

## 附：探针清单

| 文件 | 目的 | 结果 |
|---|---|---|
| `p01_open_upval.py` | 开放 upvalue × minor | 通过（疑点排除） |
| `p02_yield_native.py` | 原生回调内 `fiber.yield_` | 复现：读到无关列表 / Fiber 状态损坏 |
| `p03_green_native.py` | 原生回调内 `gt.sleep` | 复现：300 中 244 结果错误 |
| `p04_green_root.py` | `greenthread.spawn` 丢弃句柄 × GC | 通过（靠 `_ALL` 撑住） |
| `p05_sched_root.py` | 调度器裸指针 × GC × 堆复用 | 复现：0xC0000005 |
| `p06_shrink.py` | 挂起 Fiber 值栈收缩 | 通过（疑点排除） |
| `p07_all.py` | `_ALL` 泄漏 / `spawn` 复杂度 | 复现：泄漏 + O(n²) |

探针目录：`C:\Temp\audit_fiber_1221\`。

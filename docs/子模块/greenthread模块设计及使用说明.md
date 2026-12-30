# greenthread 模块设计及使用说明

> 范围：PyOnLua 单线程协作式绿色线程调度器 `greenthread`（兼容短别名 `green`）——架构分层、调度生命周期、`Future`/`WaitSet`、定时器与 I/O 等待、协作式同步原语、`Channel` 通道、`FiberGroup`/`TaskGroup`/`CancellationToken`/`Supervisor` 结构化并发以及诊断观测接口。
> 口径：**纯脚本前端 + 原生 `fiber` 内核**；全部调度、等待队列（`WaitQueue`）、定时器、事件与 I/O 轮询由底层原生模块 `fiber` 提供，上层语义与接口封装在 `stdlib/greenthread.pyl`（`stdlib/green.pyl` 通过 `from greenthread import *` 提供兼容别名）。
> 主要源码：`stdlib/greenthread.pyl`、`stdlib/green.pyl`、`src/runtime/fiber_mod.cpp`、`src/core/fiber_event.h`。
> 回归用例：`tests/suite/828_greenthread_smoke.pyl`、`829_greenthread_preempt_smoke.pyl`、`830_greenthread_sync_smoke.pyl`、`832_greenthread_wait_smoke.pyl`、`833_greenthread_timer_smoke.pyl`、`834_greenthread_error_smoke.pyl`、`835_greenthread_contextvar_smoke.pyl`、`856_greenthread_future.pyl`、`864_greenthread_registry.pyl`。
> 相关：[fiber 模块](fiber.md)、[fibersocket 模块](fibersocket.md)、[blocking 模块](blocking.md)、[executor 使用说明](executor使用说明与示例.md)、[asyncio 使用说明](asyncio使用说明与示例.md)、[Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)、[标准库说明](../标准库说明.md)。

---

## 1. 定位与设计

### 1.1 分层架构

```text
业务代码
  ├─ 调度与任务：spawn / run / run_until_complete / join / wait_all / wait_any / select / sleep / yield_
  ├─ 异步组合：Future / WaitSet / wait_any_future / Timer / delay (sleep_future)
  ├─ 协作同步：FiberMutex / FiberRecursiveMutex / FiberSemaphore / FiberEvent /
  │           FiberCondition / FiberRWLock / FiberBarrier
  ├─ 通道通信：Channel / ChannelClosedError
  ├─ 结构化并发：FiberGroup (TaskGroup) / CancellationToken / Supervisor
  └─ 配置与诊断：configure / limits / stats / trace / diagnose_deadlock / wait_graph / dump_stacks
        ▼
stdlib/greenthread.pyl（纯脚本前端；stdlib/green.pyl 为 from greenthread import *）
  ├─ 线程注册表（_ALL / _BY_ID）、未受监督错误捕获（_FIRST_ERROR）、容量配额（_LIMITS）
  ├─ contextvars.copy_context() 每线程上下文隔离
  └─ asyncio 桥接钩子（Future.__await__ + register_future_source）
        ▼
原生内核 fiber（src/runtime/fiber_mod.cpp + src/core/fiber_event.h）
  ├─ 栈式纤程与切换：Fiber / resume / yield_
  ├─ 原生调度与定时：_sched_add / _sched_run / _sched_wait / _sched_sleep / _sched_timer_*
  ├─ 原生等待队列：_wq_new / _wq_wait / _wq_wake / _wq_wake_all
  ├─ 异步 I/O 与事件：_io_wait / _event_handle / _sched_cancel / _sched_wait_graph
  └─ 跨模块协同：blocking / executor（跨线程 Future）与 asyncio（无栈协程 await）
```

- **单线程协作式调度**：所有 `GreenThread` 运行在创建它们的同一个 OS 线程 / VM 中，不开启全局 STW 或多线程锁竞争。`sleep`、`wait_fd`、锁/信号量/通道等待均通过原生 `WaitState` / `WaitQueue` 挂起当前 Fiber 并让出执行权，不会阻塞 OS 线程。
- **无函数染色**：`GreenThread` 底层是带独立 C 栈的栈式 `fiber.Fiber`，业务函数使用普通 `def` 即可在任意脚本调用深度挂起与恢复，无需整条调用链改为 `async def`。

### 1.2 注册表与生命周期

- **精简注册表（防泄漏）**：模块级 `_ALL`（`seq -> GreenThread`）与 `_BY_ID`（`id(fiber) -> GreenThread`）**只登记尚未完成的线程**。一旦线程结束（正常完成、异常退出或被取消），`_sync()` / `_finish()` 会立即调用 `_forget()` 将其从 `_ALL` 和 `_BY_ID` 中摘除，把 `GreenThread` 与底层 `Fiber`（含独立 C 栈）的生命周期完全交还给 GC。
- **累计创建数**：`stats()['total']` 读取 `_CREATED[0]`，记录累计创建的线程总数，不受摘除影响。
- **未受监督错误（`_FIRST_ERROR`）**：如果一个任务以异常结束且没有任何调用方通过 `join`/`wait_all`/`resume` 观察过该异常，同时它也不属于 `Supervisor`（`_supervised == False`），`_forget()` 会将第一个此类异常暂存到 `_FIRST_ERROR[0]`；当 `run()` 结束并退出调度循环时，若 `_FIRST_ERROR[0]` 非空，会将其抛出一次并清空。
- **容量上限与 `CapacityError`**：`_LIMITS` 默认包含 `max_fibers=10000`、`max_ready=5000`、`max_group_concurrency=0`（0 表示不限）等配额。`spawn()` 在达到 `max_fibers` 时会先调用 `_prune_done()` 清理已完成但未观察的线程，若仍超限或 `max_ready` 超限，则抛出 `CapacityError`（`RuntimeError` 子类）。

### 1.3 能力边界

- **已支持**：单线程协作式并发、优先级/截止时间/时间片预算/防饥饿老化（aging）、确定性调度与 trace、死锁环路检测与栈快照导出、`Future` 组合与 `asyncio` `await` 互通、7 种协作同步原语、无缓冲/有界 `Channel`、`TaskGroup` 与级联 `CancellationToken`、`Supervisor` 失败重启。
- **不支持**：跨 OS 线程迁移 `GreenThread`（跨线程 CPU/阻塞工作请用 `executor` 或 `blocking`）；`spawn()` 传递用户自定义关键字参数；在调度器外部（主协程中）直接调用 `join`/`wait_all`/`wait_any`/`select`/`FiberGroup.join` 等等待原语。

---

## 2. 核心机制与接口详解

### 2.1 调度入口与 `GreenThread`

#### 模块级调度函数

| 接口 | 说明 |
|---|---|
| `spawn(fn, *args, priority=0)` | 创建并登记新的 `GreenThread`，复制当前 `contextvars` 上下文并加入就绪队列；仅识别 `priority` 关键字参数 |
| `run()` | 在主执行上下文运行调度器直到所有就绪/等待/定时任务结束；结束时清理已完结线程并抛出首个未受监督错误；不可重入 |
| `run_until_complete(fn, *args)` | 便捷入口：`spawn(fn, *args)` + `run()`，并返回 `fn` 的最终结果 |
| `yield_(value=None)` | 主动让出当前 Fiber 的执行权 |
| `current()` | 返回当前正在执行的 `GreenThread`；主上下文中返回 `None` |
| `all()` | 返回当前仍登记在册（尚未摘除）的 `GreenThread` 列表快照 |
| `wait_capacity()` | 若当前存活数达到 `max_fibers` 上限，先 `_prune_done()` 再循环 `yield_()` 让出，直到容量可用返回 `True` |

#### `GreenThread` 对象接口

- **调度提示与取消**（均支持链式调用返回 `self`）：
  - `set_priority(priority)`：设置调度优先级。
  - `set_deadline(seconds)`：设置相对截止时间（秒）。
  - `set_budget(ticks)`：设置时间片预算（tick 数）。
  - `cancel(reason=None) -> bool`：请求取消线程并记录可选原因，挂起处会收到取消异常。
- **状态与结果查询**：
  - `alive() -> bool`：同步状态后判断是否仍在运行或未结束。
  - `done`（属性）：同步底层调度状态并返回是否已完成。
  - `result`（属性）：未完成抛 `RuntimeError('green thread not finished')`；若任务失败则重抛其异常；否则返回结果。
  - `error`（属性）：返回任务异常（无异常或未完成返回 `None`）。
  - `future() -> Future`：返回一个在线程结束时解析的 `Future`，便于放入 `WaitSet` 或被 `asyncio` `await`。
  - `resume(value=None)`：向挂起的底层 Fiber 手动恢复执行（通常由调度器驱动，一般业务无需直接调用）。

### 2.2 等待、`Future` 与 `WaitSet`

#### 线程等待函数

| 接口 | 说明 |
|---|---|
| `join(t, timeout=None)` | 挂起当前线程等待单个 `GreenThread` 完成并返回其结果；任务失败时在调用处抛出其异常 |
| `wait_all(*threads, timeout=None)` | 等待全部线程完成（支持传多个位置参数或单个 `list`/`tuple`），返回结果列表 |
| `wait_any(*threads, timeout=None)` | 等待任一线程完成，返回该 `GreenThread`；超时返回 `None` |
| `select(threads, timeout=None)` | 等待任一线程完成，返回当前已完成的 `GreenThread` 列表；超时返回 `[]` |
| `wait_state(t)` | 返回底层等待协议状态元组 `(type, token, pending, completed, result_kind, a, b)` |

#### `Future` 原语

`Future` 是 `greenthread`、`blocking`、`executor` 与 `asyncio` 共享的完成通知原语，底层通过 `fiber._wq_new()` 创建原生等待队列：

- **状态流转**：`PENDING` → `set_result(value)` / `set_exception(exc)` / `cancel()`（置为 `CancelledError`）。完成后不可再次完成，重复 `set_result`/`set_exception` 抛 `RuntimeError`，`cancel()` 返回 `False`。
- **查询与等待**：
  - `done() -> bool`、`cancelled() -> bool`
  - `wait(timeout=None) -> bool`：在 `GreenThread` 内通过 `fiber._wq_wait` 协作挂起；在调度器外部仅当实现挂载了 `_blocking_waiter`（如跨线程 `Future`）时可用，否则抛 `RuntimeError`。
  - `result(timeout=None)`、`exception(timeout=None)`：等待完成并返回结果/异常，超时抛 `TimeoutError`。
- **回调与桥接**：
  - `add_done_callback(cb)` / `remove_done_callback(cb)`：完成后依次触发回调，回调内异常打印至 `stderr` 而不中断后续回调。
  - `__await__()`：支持在 `async def` 协程中直接 `await fut`（自动挂载 `_ensure_future_async_hooks()` 将完成事件排入 `asyncio` 事件循环）。
  - `register_future_source(key, drain, waiting=None)` / `unregister_future_source(key)`：供外部异步源（如线程池/`executor`）向 `asyncio` 桥接注册 drain 与等待判定钩子。

#### `WaitSet` 与 `wait_any_future`

- `WaitSet()`：单线程协作式多源等待集合。
  - `add(source, tag=None)` / `add_future(fut, tag=None)`：接收 `Future` 或实现 `.future()` 的对象（如 `GreenThread`）。
  - `discard(source) -> int` / `clear()`：移除等待源并注销回调。
  - `wait(timeout=None) -> list[(tag, Future)]`：等待至少一个源完成；超时返回 `[]`。
  - `wait_one(timeout=None) -> (tag, Future) | None`：返回首个完成的 `(tag, Future)`。
- `wait_any_future(*futures, timeout=None) -> Future | None`：临时构造 `WaitSet` 等待任一 `Future` 完成并自动清理。

### 2.3 定时器与 I/O 等待

| 接口 | 说明 |
|---|---|
| `sleep(seconds)` | 协作式休眠，底层走 `fiber._sched_sleep(float(seconds))`，不阻塞 OS 线程 |
| `Timer(delay, callback, args=(), interval=0.0)` | 原生 `TimerService` 驱动的单次或周期定时器（不额外创建 `GreenThread`）；通过 `.start()` 启动、`.cancel()` 取消 |
| `delay(seconds)` / `sleep_future(seconds)` | 返回在 `seconds` 秒后完成的 `Future`，支持 `cancel()` 取消底层 `Timer` |
| `wait_fd(fd, mask=1, timeout=None)` | 协作式等待文件描述符就绪（`mask`: `1`=可读、`2`=可写、`3`=任一），返回就绪位掩码，超时抛 `TimeoutError` |
| `wait_readable(fd, timeout=None)` | 等待 `fd` 可读，成功返回 `True`，超时抛 `TimeoutError` |
| `wait_writable(fd, timeout=None)` | 等待 `fd` 可写，成功返回 `True`，超时抛 `TimeoutError` |

### 2.4 协作式同步原语

所有同步原语均基于 `fiber._wq_new()` / `_wq_wait` / `_wq_wake` / `_wq_wake_all` 实现，锁争用时挂起当前 Fiber 并让出 CPU，支持 `timeout` 参数（超时返回 `False`，非法负数抛 `ValueError`）：

| 原语 | 关键方法 | 说明 |
|---|---|---|
| `FiberMutex` | `acquire(blocking=True, timeout=None)`、`release()`、`locked()`、支持 `with` | 非递归协作互斥锁；未持锁释放抛 `RuntimeError` |
| `FiberRecursiveMutex` | 同 `FiberMutex`（支持重入计数） | 同一 `GreenThread` 可多次 `acquire`，需匹配次数 `release` |
| `FiberSemaphore(value=1)` | `acquire(blocking=True, timeout=None)`、`release(n=1)`、支持 `with` | 计数信号量，适合限制资源并发访问数 |
| `FiberEvent` | `set()`、`clear()`、`is_set()`、`wait(timeout=None)` | 广播事件通知原语（语义同 `threading.Event`） |
| `FiberCondition(lock)` | `wait(timeout=None)`、`notify(n=1)`、`notify_all()` | 条件变量；`wait` 时释放传入锁并在唤醒后重新加锁 |
| `FiberRWLock` | `acquire_read(timeout=None)`、`release_read()`、`acquire_write(timeout=None)`、`release_write()` | 协作式读写锁，支持多读者并发或单写者独占 |
| `FiberBarrier(parties)` | `wait(timeout=None)` | 屏障同步：集齐 `parties` 个线程后统一放行 |

### 2.5 通道通信（`Channel`）

`Channel(maxsize=0)` 提供 Fiber 间的 FIFO 消息传递与背压控制：

- **模式**：`maxsize <= 0` 时为**无缓冲会合模式**（发送方与接收方配对交接）；`maxsize > 0` 时为**有界缓冲队列**，满时发送挂起、空时接收挂起。
- **同步与异步接口**：
  - `send(item)` / `put(item)`、`recv()` / `get()`：阻塞等待直到发送完成或收到数据。
  - `send_future(item) -> Future`、`recv_future() -> Future`：立即返回 `Future`，可配合 `WaitSet` 实现多通道 `select`。
  - `send_nowait(item) -> bool`、`recv_nowait() -> Any | None`：非阻塞尝试（缓冲满返回 `False`；无数据且未关闭返回 `None`）。
- **状态与关闭**：
  - `qsize()`、`empty()`、`full()`、`closed`。
  - `close()`：关闭通道。之后已等待或新发起的接收操作会抛出 `EOFError`（无缓冲队列耗尽后），发送操作会抛出 `ChannelClosedError`（`RuntimeError` 子类）。

### 2.6 结构化并发与容错

- **`FiberGroup(max_concurrency=None)`（别名 `TaskGroup`）**：
  - `spawn(fn, *args, **kwargs)`：派生子线程加入组中。若配置了 `max_concurrency`（或全局 `max_group_concurrency` > 0）且当前存活子线程数已达上限，直接抛出 `CapacityError`（**不自动排队**）。
  - `join(timeout=None) -> BaseException | None`：等待全部子线程完成，记录并返回 `first_error`（无错误返回 `None`）。
  - `wait_any(timeout=None)`、`cancel_all()` / `cancel()`。
  - 上下文管理器（`with TaskGroup() as g:`）：退出时自动调用 `join()`，若块内无外部异常且存在 `first_error`，则抛出 `first_error`。
- **`CancellationToken`**：
  - `child()`：派生子令牌，父令牌取消时级联取消所有子令牌。
  - `bind(thread)`：将 `GreenThread` 绑定到令牌（若令牌已取消则立即取消该线程）。
  - `cancel(reason=None)`、`is_cancelled()`、`check_cancelled()`、`reason`。
- **`Supervisor(max_restarts=3)`**：
  - `spawn(fn, *args, **kwargs)`：派生受监督的子线程（标记 `_supervised = True`，失败时不写入全局 `_FIRST_ERROR`）。
  - `start()`（别名 `run()`）：启动内部监督驱动线程，持续轮询子线程；当某子线程异常退出且重启次数未超过 `max_restarts` 时，使用原函数与参数重新 `spawn`；超过上限则抛出 `RuntimeError('supervisor restart limit exceeded')`。
  - `stop()`、`join(timeout=None)`。

### 2.7 调度配置与观测诊断

- **配置与配额**：
  - `configure(seed=..., deterministic=..., trace=..., aging=..., **limits)`：配置随机种子、确定性调度开关、trace 开关、防饥饿老化间隔，以及 `_LIMITS` 中的各项上限（`max_fibers`、`max_ready`、`max_mailbox`、`max_pending_events`、`max_value_stack`、`max_frame_stack`、`max_c_stack`、`max_group_concurrency`、`max_native_queue`），未知键抛 `TypeError`。
  - `limits()`：返回当前 `_LIMITS` 字典副本。
  - `set_aging(interval)` / `get_aging()`：设置/读取防饥饿老化间隔（默认 `8`）。
  - `set_switch_interval(n)` / `get_switch_interval()`：设置/读取新线程的协作时间片 tick 间隔（默认 `1000`，至少 `1`）。
- **统计与追踪**：
  - `stats()`：返回包含 `total`、`ready`、`waiting`、`completed`、`failed`、`running`、`ready_peak`、`preempted`、`yielded`、`context_switches`、`timeouts`、`timers`、`trace_events`、`deadlocks`、`aging_interval` 的字典。
  - `trace(limit=0)` / `clear_trace()`：读取或清空调度追踪事件。
- **死锁与栈诊断**：
  - `diagnose_deadlock()`：返回 `{'count', 'info', 'cycle', 'cycle_path', 'graph'}`。
  - `wait_graph()`：返回等待图及环路信息 `{'cycle', 'cycle_path', 'graph'}`。
  - `dump_stacks()` / `format_stacks()`：导出所有存活 `GreenThread` 的栈帧、等待类型、优先级、运行/抢占次数或格式化为可读文本。

---

## 3. 使用示例

### 示例 3.1 基础并发与 `wait_all` / `wait_any`

```python
import greenthread as gt

def worker(name, sec):
    gt.sleep(sec)
    return name + ":" + str(sec)

def main():
    t1 = gt.spawn(worker, "slow", 0.03)
    t2 = gt.spawn(worker, "fast", 0.005)
    first = gt.wait_any(t1, t2)
    all_res = gt.wait_all(t1, t2)
    return first.result, all_res

print(gt.run_until_complete(main))
```

预期输出：

```text
('fast:0.005', ['slow:0.03', 'fast:0.005'])
```

### 示例 3.2 结构化并发：`TaskGroup` 与 `CancellationToken`

```python
import greenthread as gt

def job(n, tok):
    tok.bind(gt.current())
    try:
        gt.sleep(0.01 * n)
        return n * 10
    except RuntimeError:
        return "cancelled-" + str(n)

def main():
    tok = gt.CancellationToken()
    def stopper():
        gt.sleep(0.015)
        tok.cancel("timeout")

    with gt.TaskGroup() as g:
        t1 = g.spawn(job, 1, tok)
        t2 = g.spawn(job, 5, tok)
        g.spawn(stopper)
    return t1.result, t2.result, tok.reason

print(gt.run_until_complete(main))
```

预期输出：

```text
(10, 'cancelled-5', 'timeout')
```

### 示例 3.3 `Channel` 生产者-消费者与 `WaitSet` 多路复用

```python
import greenthread as gt

def main():
    ch = gt.Channel(maxsize=2)
    got = []

    def producer():
        for i in range(3):
            ch.send(i)
        ch.close()

    def consumer():
        while True:
            try:
                got.append(ch.recv())
            except EOFError:
                break

    with gt.TaskGroup() as g:
        g.spawn(producer)
        g.spawn(consumer)

    # WaitSet 等待多个 Future / delay
    ws = gt.WaitSet()
    ws.add(gt.delay(0.005), "timer")
    fut = gt.Future()
    gt.spawn(lambda: (gt.sleep(0.02), fut.set_result("ok")))
    ws.add(fut, "work")
    tag, done_f = ws.wait_one()
    ws.clear()
    return got, tag

print(gt.run_until_complete(main))
```

预期输出：

```text
([0, 1, 2], 'timer')
```

### 示例 3.4 协作式同步原语（信号量限流 + 事件通知）

```python
import greenthread as gt

def main():
    sem = gt.FiberSemaphore(2)
    ev = gt.FiberEvent()
    active = [0]
    peak = [0]

    def task(i):
        with sem:
            active[0] += 1
            if active[0] > peak[0]:
                peak[0] = active[0]
            gt.sleep(0.005)
            active[0] -= 1
            if i == 2:
                ev.set()
        return i

    ts = [gt.spawn(task, i) for i in range(4)]
    ev.wait()
    res = gt.wait_all(ts)
    return sorted(res), peak[0]

print(gt.run_until_complete(main))
```

预期输出：

```text
([0, 1, 2, 3], 2)
```

### 示例 3.5 `Future` 与 `asyncio` 桥接、`Supervisor` 与诊断快照

```python
import asyncio
import greenthread as gt

# 1) Supervisor 失败自愈
attempts = [0]
def flaky():
    attempts[0] += 1
    if attempts[0] == 1:
        raise RuntimeError("transient")
    return "recovered"

sup = gt.Supervisor(max_restarts=2)
sup.spawn(flaky)
sup.start()
gt.run()

# 2) asyncio 中直接 await greenthread.Future（由事件循环或外部 future_source 完成）
async def async_main():
    f = gt.Future()
    loop = asyncio.get_event_loop()
    loop.call_later(0.005, lambda: f.set_result(42))
    val = await f
    return val

print(attempts[0], sup.restarts, asyncio.run(async_main()), gt.stats()['total'] >= 2)
```

预期输出：

```text
2 1 42 True
```

---

## 4. 限制、常见陷阱与最佳实践

1. **调度器内外调用边界**：
   - `join`、`wait_all`、`wait_any`、`select`、`sleep`、`wait_fd`、`WaitSet.wait`、同步原语的阻塞 `acquire/wait`、`Channel.send/recv` 以及 `with TaskGroup()` 均**必须在 `GreenThread` 内部执行**（例如包在 `gt.run_until_complete(main)` 里）。在主上下文直接等待会报 `RuntimeError`（`_sched_wait outside GreenThread`）。
   - `gt.run()` 不可在调度器运行期间或 `async def` 协程内嵌套调用。
2. **`spawn` 参数限制**：
   - `spawn(fn, *args, priority=0)` 与 `FiberGroup.spawn` **只转发位置参数 `*args`**，除 `priority` 外的关键字参数都会抛 `TypeError`。需要传递关键字参数或调用绑定方法时，请使用包装函数或 `lambda`。
   - 底层 `fiber.Fiber` 要求目标必须是 Python 函数，不能直接传入原生 C 函数或内置绑定方法。
3. **`TaskGroup` 并发上限与异常传播**：
   - `TaskGroup(max_concurrency=N)` 在当前存活数达到 `N` 时会**直接抛出 `CapacityError`**，不会自动排队；如需“大量任务按固定并发数排队执行”，请配合 `FiberSemaphore(N)` 或固定数量的 worker 从 `Channel` 取任务。
   - `TaskGroup.__exit__` 目前仅等待所有子线程 `join()` 并上报首个错误，**不会自动取消其余仍在运行的兄弟线程**；需要 fail-fast 时应配合 `CancellationToken` 显式调用 `cancel_all()`。
4. **不可跨越原生回调边界切出**：
   - 严禁在原生函数回调脚本的上下文（如 `sorted(..., key=...)`、`__repr__`、`__eq__`、`__hash__`）内部调用 `sleep`、`yield_` 或等待原语，否则会触发 `RuntimeError: cannot yield across a native call boundary`（零时长 `sleep(0)` 除外）。
5. **Channel 与迭代协议**：
   - 当前 `Channel` 未实现 `__iter__` / `__next__` 及上下文管理器协议，消费端需通过 `while True: try: item = ch.recv() except EOFError: break` 循环读取。
6. **单线程 VM 归属**：
   - `GreenThread`、`Future`、`Channel`、锁等对象及模块注册表均属于创建它们的当前 VM，严禁跨 OS 线程共享；跨线程场景请使用 `executor`、`blocking` 或 `thread_shared`。

---

## 5. 相关文档

- [fiber 模块设计与使用说明](fiber.md)
- [fibersocket 模块设计与使用说明](fibersocket.md)
- [blocking 模块设计与使用说明](blocking.md)
- [executor 使用说明与示例](executor使用说明与示例.md)
- [asyncio 使用说明与示例](asyncio使用说明与示例.md)
- [Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)
- [标准库说明](../标准库说明.md)

# executor 使用说明与示例

本文面向使用 `executor` 模块的脚本作者，详细说明 **本线程同一 VM 内调用**、**跨线程独立 VM 调用**、以及 **FiberEvent 事件** 三条主线，并给出可直接运行的示例、边界条件和排错清单。

适用实现：`fiber` 分支，脚本前端 `stdlib/executor.pyl` + 原生模块 `src/runtime/executor_mod.cpp`（`_fiber_executor`）+ 通用 `greenthread.Future`（`stdlib/greenthread.pyl`）。Fiber/GreenThread 基础见 [Fiber_用户态纤程_使用示例.md](../Fiber_用户态纤程_使用示例.md)。

> 一句话理解：
>
> - `executor.Executor(workers=0)`：**不创建新线程**，在当前线程、当前 VM 内执行任务；可以是任意 callable，也可以在当前 GreenThread 里以本地 Fiber 协作运行。
> - `executor.Executor(workers=N)`（N > 0）：创建 **N 个常驻 worker OS 线程**，每个线程持有 **完全独立的 VM**；任务函数必须是可导入的模块级函数，参数/结果经 `serialize` 拷贝传输；返回的 `greenthread.Future` 由源 VM 的 pump Fiber 经 **原生 FiberEvent(WAKE)** 事件唤醒完成。
> - 业务代码通常只接触 `Executor` / `submit` / `Future`；`fiber._event_*`、`fiber._wq_*` 是原生桥接/内部机制，普通脚本不需要直接调用。

---

## 0. 选型速查

| 需求 | 推荐写法 | 说明 |
| --- | --- | --- |
| 本线程内同步执行一个函数，或临时包一层 lambda/闭包 | `Executor(workers=0)` | 不创建线程/VM；不在 Fiber 中时 `submit` 内联同步执行 |
| 本线程内多个任务协作并发（任务体内可 `gt.sleep`/`Future.wait`） | `Executor(workers=0)` + `greenthread` 调度器 | 任务作为本地 Fiber 运行，单线程协作切换 |
| CPU 重活、阻塞 I/O、`time.sleep` 放到其他线程并行 | `Executor(workers=N)` + 模块级函数 | 真并行；worker 是独立 OS 线程 + 独立 VM |
| 跨线程结果对象、回调、超时、`await` | `greenthread.Future`（`submit` 返回值） | 两种模式统一返回 `Future` |
| 同一 VM 内纤程之间通知 | `greenthread.FiberEvent` / `Future` / `Channel` | 协作式，仅同一 VM、同一 OS 线程 |
| 跨 VM 线程阻塞式互斥/事件/计数 | `thread_shared.Mutex/Event/Counter/...` | 会阻塞当前 VM 的整个 OS 线程，不跨进程 |
| 大块数据跨 VM 零拷贝/少拷贝传递 | `thread_shared` 的 `Buffer`/`Array`/`Queue`/`SharedMap` | 传 region id 或 name，不把大数据塞进 `slot_size` |
| 长期存活、有状态、双向通信的隔离工作线程 | `threads` 模块 | `executor` 是任务池（每次提交一个函数调用），`threads` 更像独立 VM 服务 |

---

## 1. 两种执行模式的本质区别

这是使用 `executor` 时最重要的区分，先看总表：

| 维度 | `workers=0`：本线程同 VM | `workers>0`：跨线程独立 VM |
| --- | --- | --- |
| 线程 / VM | 调用方所在线程、同一个 VM | N 个常驻 worker OS 线程，每个线程 `vm_create()` 一个独立 VM |
| 任务函数要求 | 任意 callable：函数、lambda、闭包、绑定方法、局部函数 | **可导入的模块级函数**（`__module__` + `__qualname__`）；拒绝 lambda/闭包/局部函数/绑定方法 |
| 参数 / 结果 | 直接引用传值，不序列化 | 经 `serialize` v4 序列化拷贝；只支持可序列化值 |
| 对象共享 | 同一 GC 堆，可直接读写共享的 list/dict/对象 | 各自独立 GC 堆/解释器状态；**不能共享 Python 对象**；大块数据走 `thread_shared` |
| 模块全局状态 | 同一份模块状态 | **每个 worker VM 各自导入一份模块**；模块全局变量不共享，任务可能落到不同 worker |
| 执行上下文 | 非 Fiber 上下文：内联同步；GreenThread 内：作为本地 Fiber 协作运行 | worker VM 的 **主执行上下文**（`fiber.current() is None`）；任务体内可自行启动该 worker VM 的 `greenthread` 调度器或 `fiber.Fiber` |
| 并发性 | 单线程协作；CPU 密集任务会占住当前线程 | 真并行；一个 worker 阻塞不影响其他 worker 和源 VM |
| 结果通知 | 本地直接 `Future.set_result/set_exception` | worker `complete` 写源 VM 完成表 → 投递原生 `FiberEvent(WAKE)` + `AioWake` → pump Fiber 收割 → 完成 Future |
| 异常 | 任务原始异常对象进入 `Future` | 包装为 `executor.RemoteTaskError`（`remote_type`/`remote_message`/`traceback`/`task_id`） |
| 限制 | 无队列/载荷限制 | `max_pending` 限制排队数（满抛 `ExecutorBusy`）；序列化后的任务载荷超过 `slot_size` 抛 `ValueError` |
| 关闭 | `shutdown()` 只置停止标志 | `shutdown(wait=True)` 停止接收、处理排队任务、join worker、收集结果并释放 |
| 典型场景 | 统一任务接口、本地回调、测试、与 Fiber 协作的轻任务 | 并行 CPU、阻塞库调用、`time.sleep`、隔离不安全的全局状态 |

### 1.1 “同线程 VM 内调用”与“跨线程 VM 调用”的边界

- **同线程 VM 内**（`workers=0`）：
  - 任务和调用方在同一个 VM 中，共享同一个 GC 堆、模块表、全局变量、`contextvars`、`fiber_local`、`Fiber`/`Future` 对象。
  - 任务内可以直接修改调用方的对象（例如往共享 `list` 追加），不需要序列化。
  - 在 GreenThread 内提交时，任务运行在**本地 Fiber**中，因此任务体内可以 `gt.sleep`、`gt.yield_`、`Future.wait` 等；但这些切换只发生在当前线程的协作调度器内。
- **跨线程 VM 调用**（`workers>0`）：
  - 每个 worker 线程有独立 VM、独立 GC 堆、独立模块表、独立 Fiber 调度器。
  - 跨 VM 边界只传递两类东西：
    1. `serialize` 可编码的值（拷贝语义，结果也是拷贝回来）；
    2. `thread_shared` 共享区 id / name（进程内共享内存，零拷贝或受控拷贝）。
  - 不能把 `Fiber`、`GreenThread`、`Future`、`Channel`、`WaitSet`、`thread_shared` 包装对象（应传 `id`/`name`）等对象跨 VM 传递。
  - 源 VM 里的 Fiber 和 worker VM 里的 Fiber 是**两套调度器**，彼此不共享等待队列；源 VM 的等待由 pump Fiber 和 `FiberEvent(WAKE)` 驱动。

---

## 2. API 速查

### 2.1 `executor.Executor`

```python
import executor

ex = executor.Executor(workers=0, max_pending=256, slot_size=65536)
```

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `workers` | `0` | `0` = 本线程同 VM 模式；`>0` = 常驻 worker 线程数（脚本校验 `>=0`，原生校验 `1..256`） |
| `max_pending` | `256` | 仅 `workers>0` 生效：任务队列容量，范围 `[1, 2^20]`；队列满时 `submit` 抛 `ExecutorBusy` |
| `slot_size` | `65536` | 仅 `workers>0` 生效：单个任务**序列化载荷**上限（字节），范围 `[16, 2^24]`；超限抛 `ValueError` |

> `max_pending` / `slot_size` 在 `workers=0` 时也会被保存，但不参与本地执行校验。`workers>0` 时 `max_pending` 和 `slot_size` 在构造时校验，非法值抛 `ValueError`。

方法：

| 方法 | 说明 |
| --- | --- |
| `submit(fn, *args, **kwargs)` | 非阻塞提交任务，返回 `greenthread.Future`；本地模式在非 Fiber 上下文可能已经同步完成 |
| `is_remote()` | `workers>0` 返回 `True`，`workers=0` 返回 `False` |
| `shutdown(wait=True)` | 停止接收新任务；`wait=True` 等待在途/排队任务完成并回收结果；`wait=False` 仅发停止信号 |
| `with Executor(...) as ex:` | 退出时自动 `shutdown(True)` |

### 2.2 `submit` 的校验与异常

| 条件 | 模式 | 抛出 |
| --- | --- | --- |
| `fn` 不可调用 | 两种 | `TypeError('executor task target must be callable')` |
| `fn` 缺少字符串 `__module__` / `__qualname__` | `workers>0` | `TypeError('worker task requires an importable module-level function')` |
| `fn` 是 lambda / 闭包 / 局部函数（`<locals>`、`<lambda>`、含 `<`） | `workers>0` | `ValueError('worker task requires an importable module-level function (no lambda/closure); use workers=0 for local callables')` |
| `fn` 是绑定方法（`__self__` 非空） | `workers>0` | `ValueError('worker task cannot be a bound method; submit a module-level function')` |
| 序列化后的任务载荷超过 `slot_size` | `workers>0` | `ValueError('executor task payload exceeds slot_size')` |
| 任务队列满 | `workers>0` | `executor.ExecutorBusy('executor task queue is full')` |
| 执行器已 `shutdown` | 两种 | `RuntimeError('executor is shut down')` |
| worker 线程池损坏（启动/崩溃） | `workers>0` | `RuntimeError('executor worker failed')`（可能在 `submit` 或 `wait_result` 路径抛出） |
| `workers` / `max_pending` / `slot_size` 越界 | `workers>0` | `ValueError`（构造时） |

注意：

- `workers>0` 时，`submit` 会先在调用线程执行 `serialize.dumps((args, kwargs))` 和 `serialize.dumps((mod, qual, args_ser))`；如果参数不可序列化，异常直接从 `submit` 抛出，而不是进入 Future。
- 任务函数内部抛出的异常不会从 `submit` 抛出，而是进入 Future：本地模式为原始异常；worker 模式为 `RemoteTaskError`。
- `workers>0` 时，任务载荷大小限制的是**整个序列化信封** `(mod, qual, args_ser)`，不是单纯 `args`；实际可用参数空间会略小于 `slot_size`。**结果大小不受 `slot_size` 限制**（结果经完成表回传，可大于 `slot_size`；极大结果仍建议走 `thread_shared` 避免拷贝与内存峰值）。

### 2.3 `greenthread.Future`（两种模式统一返回）

```python
f = ex.submit(fn, *args, **kwargs)

f.done()                  # 是否已完成（成功/失败/取消）
f.cancelled()             # 是否被本地 cancel()
f.result(timeout=None)    # 成功返回值；失败/取消重新抛异常；超时抛 TimeoutError
f.exception(timeout=None) # 返回异常对象或 None；超时抛 TimeoutError
f.wait(timeout=None)      # 返回 True/False；超时返回 False
f.add_done_callback(cb)   # 完成/取消时同步派发；已完成则立即调用 cb(f)
f.remove_done_callback(cb)
f.cancel()                # 仅把 Future 标记为取消（见下方说明）
await f                   # asyncio 中直接 await（见 4.7）
```

关键语义：

- **状态机**：`PENDING -> 完成 / 失败 / 取消`；重复 `set_result`/`set_exception` 抛 `RuntimeError`；取消后不可再完成。
- **多等待者**：多个 Fiber 可以同时 `wait/result` 同一个 Future；完成时经原生 WaitQueue 唤醒全部等待者。
- **回调**：按注册顺序同步派发；回调抛异常会打印到 stderr（`Exception in Future callback: ...`），不破坏完成状态和其他回调。worker 模式的回调在**源 VM 线程**上由 pump/collect 路径触发。
- **取消的边界**：`f.cancel()` 只修改本地 Future 状态并唤醒等待者；**不会中止已经提交或正在执行的 worker 任务**。任务仍会排队/运行，完成后结果被丢弃。`result()` 在取消后抛 `CancelledError`。
- **阻塞等待 vs 协作等待**：
  - 在 GreenThread 内调用 `wait/result/exception`：协作挂起当前 Fiber，不阻塞 OS 线程。
  - 在非 Fiber 上下文（主执行上下文）调用：
    - `workers>0` 的 executor Future 挂了 `_blocking_waiter`，会调用原生 `_ex.wait_result` 在完成表上阻塞等待（阻塞当前 OS 线程，直到完成/超时）。
    - 普通 `gt.Future()` 没有 `_blocking_waiter`，在主上下文调用 `wait()` 会抛 `RuntimeError('Future.wait() outside a GreenThread is not supported')`；需要 `gt.run_until_complete(...)` 包一层。
    - `workers=0` 的本地 Future 在非 Fiber 上下文由 `submit` 内联执行，返回时已经完成，所以直接 `result()` 即可。

### 2.4 `shutdown` 与生命周期

- `workers=0`：`shutdown()` 只置 `_stopping=True`；之后 `submit` 抛 `RuntimeError`。没有线程/资源需要回收。
- `workers>0`：
  - `shutdown(wait=True)`（默认）：停止接收新任务，通知 worker 处理完队列中已有任务后退出并 `join`，源 VM 侧收集已完成结果并唤醒等待者，最后释放执行器（`_ex.release`）。**已经完成的 Future 在 shutdown 之后仍可 `result()` 取值**。
  - `shutdown(wait=False)`：仅置停止标志并通知；worker 处理完排队任务后自行退出；之后可再次调用 `shutdown(wait=True)` 做 `join`/收集/释放。不等待时，尚未收集的结果可能仍留在完成表，直到后续 `shutdown(wait=True)` 或执行器销毁。
  - 执行器对象随源 VM 销毁时，原生 `pyl_fiber_executor_destroy` 会强制停止并 join 所有 worker。
  - `submit` 必须在**创建 Executor 的源 VM 线程**上调用；不要跨 VM 共享/传递 `Executor` 对象。

### 2.5 原生内核 `_fiber_executor` 与设计要点

- **分层**：原生内核 `_fiber_executor`（`src/runtime/executor_mod.cpp`，惰性注册）不直接面向脚本；脚本前端 `stdlib/executor.pyl` 提供 `Executor`/`submit`/`shutdown`、pump Fiber 与 worker 循环。`Executor` 两种执行模式（`workers=0` 本线程/本 VM、`workers>0` 常驻 worker VM 线程池）的统一结果原语是 `greenthread.Future`。
- **原生接口**：`create/submit/next_job/complete/set_pump/take_one/wait_result/shutdown/release/call/mod_classes`。
  - `create(workers, max_pending, slot_size)` 创建执行器核心、`thread_shared` 任务队列槽环与 `AioWake` 引用，并启动 worker 线程；
  - `set_pump(exec_id, fiber_id, generation)` 向执行器核心登记源 VM 事件队列观察句柄与 pump Fiber 句柄；
  - `submit/next_job/complete` 负责入队、取任务、写完成表，并由 worker 完成后投递 `FiberEvent(WAKE)` + `AioWake`；
  - `take_one` / `wait_result` 分别供 pump Fiber 收割完成表与主上下文阻塞等待；
  - `call` 在 worker VM 内调用任务函数；`mod_classes` 扫描任务模块中的类供 `serialize` 解码；
  - `release` 从注册表摘除并释放队列/唤醒引用；`shutdown` 停止接收新任务并回收 worker。
- **设计边界**：worker 与源 VM 只交换 `serialize` v4 可编码值或 `thread_shared` 共享区 `id`/`name`，不在 worker 线程触碰源 VM 的 GC 对象；`Executor` 对象属于源 VM，不能跨 VM 传递；源 VM 销毁时由 `pyl_fiber_executor_destroy` 兜底停止并 join worker。
- **生命周期**：`Executor` 支持 `with`，退出调用 `shutdown(wait=True)`；`__del__` 仅作兜底，建议显式关闭。`workers=0` 的 `shutdown` 只置停止标志。

---

## 3. 本线程 VM 内的调用（`workers=0`）

### 3.1 语义

`workers=0` 时 `submit` 有两种执行路径，由当前是否处于 GreenThread 决定：

1. **非 Fiber 上下文（主执行上下文）**：
   - `submit` 直接内联调用 `fn(*args, **kwargs)`，返回时 Future 已完成。
   - 任务异常被捕获并写入 Future（`set_exception`），**不会从 `submit` 抛出**。
   - 适合同步调用、统一接口、简单回调；不会创建新线程或 Fiber。
2. **GreenThread 内**（`fiber.current() is not None`）：
   - `submit` 通过 `greenthread.spawn(_exec_local_entry, ...)` 创建本地 GreenThread/Fiber，返回处于 PENDING 的 Future。
   - 任务体内可以正常使用 `gt.sleep`、`gt.yield_`、`Future.wait` 等协作等待（因为任务体位于 Fiber 体层级，而不是原生回调边界内）。
   - 只有调度器运行/让出时任务才会推进；在当前任务里调用 `fut.result()` 会协作挂起，直到子任务完成。

### 3.2 示例 A：主上下文内联执行

```python
import executor
import greenthread as gt

ex = executor.Executor(workers=0)

def double(x):
    return x * 2

def boom():
    raise ValueError('local-bad')

f = ex.submit(double, 21)
print('inline', isinstance(f, gt.Future), f.done(), f.result())
# 输出：inline True True 42

fe = ex.submit(boom)
print('exc', fe.done(), type(fe.exception()).__name__, str(fe.exception()))
# 输出：exc True ValueError local-bad

# 已完成 Future 注册回调会立即调用
f.add_done_callback(lambda ff: print('cb', ff.result()))
# 输出：cb 42

ex.shutdown()
```

### 3.3 示例 B：GreenThread 内协作执行（本地 Fiber）

```python
import greenthread as gt
import executor

ex = executor.Executor(workers=0)
order = []

def task(n):
    order.append('s' + str(n))
    gt.sleep(0.01)
    order.append('e' + str(n))
    return n * 10

def main():
    f1 = ex.submit(task, 1)
    f2 = ex.submit(task, 2)
    print('start-done', f1.done(), f2.done())   # False False
    v1 = f1.result()                            # 协作等待，不阻塞 OS 线程
    v2 = f2.result()
    print('result', v1, v2)                     # 10 20
    print('order', order)                       # ['s1', 's2', 'e1', 'e2']（协作调度，两个任务都先开始）
    return True

gt.run_until_complete(main)
ex.shutdown()
```

说明：

- 两个本地任务都在同一个 GreenThread 调度器内协作运行；`gt.sleep` 让出后另一个任务得以开始。
- 任务之间共享同一 VM 的对象（上面的 `order` 列表直接共享）。
- 如果任务体内执行阻塞调用（例如 `time.sleep(0.2)`），它会阻塞整个源线程/调度器——本地模式不提供真并行；阻塞任务应使用 `workers>0`。

### 3.4 示例 C：任意 callable 与共享对象

```python
import executor

ex = executor.Executor(workers=0)

factor = 3
print(ex.submit(lambda x: x * factor, 5).result())   # 15：闭包可用

class Adder:
    def __init__(self, base):
        self.base = base
    def add(self, x):
        return self.base + x

obj = Adder(10)
print(ex.submit(obj.add, 5).result())               # 15：绑定方法可用

bucket = []
def collect(x):
    bucket.append(x)
    return len(bucket)

print(ex.submit(collect, 'a').result(), bucket)     # 1 ['a']：同 VM 直接共享对象
ex.shutdown()
```

这些在 `workers>0` 模式下都会被拒绝或无法按预期工作：lambda/绑定方法没有可导入的模块级身份，闭包/共享对象也无法跨 VM 直接访问。

### 3.5 与 `asyncio` 的边界

- `workers=0` 的本地任务依赖 **GreenThread 调度器** 才能协作推进；在纯 `asyncio.run(...)` 的异步主流程中不要用 `Executor(workers=0)` 去等待需要调度的本地任务（事件循环不会驱动 `greenthread` 调度器，可能导致空转/死锁或 `Event loop is empty` 类错误）。
- 在 `async def` 中需要 `await` 跨线程结果时，使用 `Executor(workers>0)`（见 4.7），或使用 `blocking` 模块。
- 如果确实在 `async def` 里调用 `workers=0` 的 `submit` 且当前不在 Fiber 中，任务会同步内联执行完，Future 立即完成；这不会并发，也不能在任务里直接 `gt.sleep`。

---

## 4. 跨线程独立 VM 的调用（`workers>0`）

### 4.1 执行模型与调用链

```text
源 VM 线程（创建 Executor 的线程）                  worker OS 线程（每个线程一个独立 VM）
┌─────────────────────────────────────┐           ┌──────────────────────────────────────┐
│ ex.submit(fn, *args, **kwargs)      │           │ worker_thread_entry:                 │
│   ├─ _check_remote_fn(fn)           │           │   vm_create()                        │
│   ├─ serialize.dumps((args, kwargs))│           │   pyl_set_script_dir(源 VM 的目录)    │
│   └─ serialize.dumps((mod, qual,    │           │   pyl_run_source("import executor;   │
│                       args_ser))    │           │                  executor._worker_loop(id)") │
│   → _ex.submit(exec_id, payload)    │           │                                      │
│   → thread_shared.Queue 槽环 push   │  ───────► │ _worker_loop:                        │
│                                     │  任务队列  │   next_job(exec_id)（条件变量唤醒）   │
│                                     │           │   serialize.loads → __import__(mod)  │
│                                     │           │   _resolve_qual(m, qual)             │
│                                     │           │   serialize.loads(args_ser, cls表)   │
│                                     │           │   _ex.call(fn, args, kwargs)         │
│                                     │           │   serialize.dumps(result)            │
│                                     │  ◄─────── │   _ex.complete(exec_id, tid, ok, out)│
│ _ex.complete:                       │  完成表    │                                      │
│   写 completed 队列                  │           └──────────────────────────────────────┘
│   ex_wake_origin():                 │
│     pyl_event_queue_post(WAKE) ─────┼──► 源 VM ExternalEventQueue（目标 = pump Fiber 句柄）
│     pyl_aio_wake(aio_wake) ─────────┼──► 唤醒 asyncio 空闲 poll
│                                     │
│ pump Fiber（常驻 GreenThread）：     │
│   _collect_completed():             │
│     _ex.take_one(exec_id) 循环      │
│     serialize.loads(payload)        │
│     Future.set_result / set_exception
│     → 唤醒 Future 等待者 / 派发回调   │
└─────────────────────────────────────┘
```

要点：

- 任务队列复用 `thread_shared.Queue` 的无锁 MPMC 槽环；空闲 worker 阻塞在 `ExecutorCore` 的条件变量上，不忙等。
- 结果落在源 VM 侧的完成表（原生 `std::deque<CompletedEnt>`，payload 为 owned bytes，不限制大小）；源 VM 线程通过 `_ex.take_one`（Fiber/pump 路径）或 `_ex.wait_result`（主上下文阻塞路径）读取。
- worker 完成后投递 `FiberEventType::WAKE` 到源 VM 事件队列，并调用 `AioWake`；不会从 worker 线程直接触碰源 VM 的 GC 对象。

### 4.2 任务函数要求

`workers>0` 时，任务函数必须满足：

1. **可导入的模块级函数**：`__module__` 和 `__qualname__` 是字符串，不含 `<locals>` / `<lambda>` / `<`，且不是绑定方法。
2. **在 worker VM 中可导入**：worker VM 继承源 VM 的 `script_dir`，并沿用进程环境（如 `PYLUAPATH`）。任务函数所在的模块必须能通过 `__import__(modname)` 找到。
3. **不要在入口脚本的 `__main__` 中定义任务函数**：源脚本里定义的模块级函数，其 `__module__` 是 `'__main__'`；worker VM 的 `__main__` 是 worker 自己的引导脚本，`__import__('__main__')` 后找不到你的函数。必须把任务函数放到一个真正的 `.pyl` 模块文件中。

反例（会失败）：

```python
# entry.pyl
import executor

def add(a, b):          # __module__ == '__main__'
    return a + b

with executor.Executor(workers=1) as ex:
    try:
        print(ex.submit(add, 1, 2).result(3.0))
    except executor.RemoteTaskError as e:
        print(type(e).__name__, e)
        # RemoteTaskError: remote task failed: AttributeError: module '__main__' has no attribute 'add'
```

正确做法：把 `add` 放到 `jobs.pyl`，入口脚本 `import jobs` 后 `ex.submit(jobs.add, 1, 2)`。

其他注意：

- **模块全局状态隔离**：每个 worker VM 首次执行该模块任务时会各自 `__import__(modname)`，因此模块级变量、缓存、连接对象都是**每个 worker VM 各自一份**。多次提交可能落在不同 worker 上，不能依赖“上一次任务修改的模块全局变量”。需要跨任务/跨 worker 状态时使用 `thread_shared` 或把状态通过参数/返回值传递。
- **函数内部可以定义局部函数/类**：限制只针对被 `submit` 的顶层函数身份；worker 任务函数内部自己创建的嵌套函数、`fiber.Fiber`、`greenthread` 任务都在 worker VM 内部使用，不跨 VM 传输，因此合法。
- **自定义类实例**：参数/结果中的自定义类实例遵循 `serialize` v4 契约（实例类通过 `__module__.__qualname__` 定位；需要 `__getstate__`/`__setstate__` 与无参构造等，见 `serialize` 文档/实现）；任务模块中定义的类会被 worker 侧 `_cls_table(m)` 自动加入类表，其它模块的类需按 `serialize` 规则注册/导入。不要把 `Fiber`、`GreenThread`、`Future`、`Channel`、`WaitSet` 等运行期对象放进参数或返回值。

### 4.3 参数、结果、大小限制与共享区

- 参数与返回值走 `serialize` v4（二进制）：`dumps` 返回 `bytes`，`loads` 只收 `bytes`/`bytearray`。
- `slot_size` 只限制**提交时的任务载荷**：`serialize.dumps((mod, qual, args_ser))` 的长度。超过时 `submit` 抛 `ValueError`。
- **结果大小不受 `slot_size` 限制**：worker 的 `serialize.dumps(res)` 经 `_ex.complete` 写入完成表，再由 `_ex.take_one` 取回；但大结果仍然要复制、占用内存，超大结果建议经 `thread_shared` 传递。
- `max_pending` 限制队列中等待的任务数（队列满 `submit` 抛 `ExecutorBusy`）；已弹出并正在执行的任务不占队列槽。
- 大块数据传递：使用 `thread_shared` 的 `Buffer`/`Array`/`Queue`/`SharedMap`，在源 VM 创建后把 `ts.id(block)` 或 name 传给 worker，worker 侧 `ts.attach(id)` / `ts.open(name)` 打开。共享区在 GC 堆外，可零拷贝/原子访问；**共享区只放原生字节/标量，不放 Python 对象**。

### 4.4 示例 D：基本任务、关键字参数、并发、错误、回调

假设同目录有可导入模块 `jobs.pyl`：

```python
# jobs.pyl
import time
import thread_shared


def add(a, b):
    return a + b


def add_kw(a, b=10):
    return a + b


def sleep_add(delay, value):
    time.sleep(delay)       # 阻塞当前 worker 线程，不影响源 VM
    return value


def fail(msg):
    raise ValueError(msg)


def make_bytes(n):
    return b'x' * n


def shared_add(map_id, key, delta):
    m = thread_shared.attach(map_id)
    return m.add_i64(key, delta)
```

主脚本：

```python
import executor
import jobs

with executor.Executor(workers=4, max_pending=16, slot_size=65536) as ex:
    # 基本调用与关键字参数
    f = ex.submit(jobs.add, 2, 3)
    print('basic', f.result(5.0))                       # 5
    print('kw', ex.submit(jobs.add_kw, 1, b=5).result(5.0))  # 6

    # 4 个阻塞任务在 4 个 worker 上并行
    fs = [ex.submit(jobs.sleep_add, 0.15, i) for i in range(4)]
    print('parallel', [f.result(5.0) for f in fs])      # [0, 1, 2, 3]

    # worker 异常 -> RemoteTaskError
    try:
        ex.submit(jobs.fail, 'boom').result(5.0)
    except executor.RemoteTaskError as e:
        print('remote-err', e.remote_type, e.remote_message, len(e.traceback) > 0, e.task_id)
        # remote-err ValueError boom True <task_id>

    # 回调：已完成时立即调用；未完成时在源 VM 线程完成时调用
    cbs = []
    early = ex.submit(jobs.add, 4, 5)
    early.add_done_callback(lambda ff: cbs.append(ff.result(5.0)))
    print('cb', early.result(5.0), cbs)                 # cb 9 [9]
```

说明：

- `RemoteTaskError` 是 `RuntimeError` 子类，属性：
  - `remote_type`：worker 侧异常类型名（`type(e).__name__`，字符串）
  - `remote_message`：`str(e)`
  - `traceback`：worker 侧 `traceback.format_exc()` 字符串（失败时可能为空串）
  - `task_id`：该 Executor 内部任务 id
  - `str(e)` 形如 `'remote task failed: ValueError: boom'`
- worker 侧异常类型不会重建为原类，只保留类型名/消息/回溯字符串。
- 结果 `b'x' * 100000` 这种大于 `slot_size` 的结果可以正常返回；但提交 `b'x' * 70000` 作为参数会因序列化信封超过 `slot_size` 抛 `ValueError`。

### 4.5 示例 E：大块数据与 `thread_shared`

```python
# jobs.pyl（续）
import thread_shared


def shared_add(map_id, key, delta):
    m = thread_shared.attach(map_id)
    return m.add_i64(key, delta)


def read_buffer(region_id, n):
    buf = thread_shared.attach(region_id)
    return bytes(memoryview(buf)[:n])
```

```python
import executor
import jobs
import thread_shared as ts

with executor.Executor(workers=2, max_pending=8) as ex:
    # SharedMap：传 region id，worker 侧 attach 后原子累加
    m = ts.shared_map(64, 4096)
    fm = ex.submit(jobs.shared_add, ts.id(m), 'count', 5)
    print('shared-map', fm.result(5.0), m.load_i64('count'))   # 0 5

    # Buffer：零拷贝共享区传 id
    buf = ts.buffer(4096)
    mv = memoryview(buf)
    mv[:4] = b'abcd'
    print('buffer', ex.submit(jobs.read_buffer, ts.id(buf), 4).result(5.0))  # b'abcd'

    # 结果可大于 slot_size
    big = ex.submit(jobs.make_bytes, 100000)
    bv = big.result(5.0)
    print('big-result', len(bv), bv[0], bv[99999])             # 100000 120 120

    # 参数过大 -> ValueError
    try:
        ex.submit(jobs.make_bytes, 70000)
    except ValueError as e:
        print('too-large', str(e))                             # executor task payload exceeds slot_size
```

> 说明：`memoryview` 赋值/切片在共享区上的具体行为与限制见 [线程共享数据结构](../线程共享数据结构.md)。共享区释放时机由引用计数/`unlink` 决定，worker 使用期间源 VM 不要提前释放/解除名字。

### 4.6 跨线程 VM 里的 Fiber 函数调用

“跨线程 VM 的 fiber 函数调用”要分清两层：

1. **跨 VM 边界没有“直接函数调用”**：`submit(fn, ...)` 只是把 `(模块名, 限定名, 序列化参数)` 发给 worker VM，worker VM 在自己的解释器/GC 堆中导入并调用它。函数里使用的 `fiber`/`greenthread` 对象都属于 **worker VM 自己**。
2. **worker 任务入口运行在 worker VM 的主执行上下文**：`fiber.current()` 为 `None`，任务函数本身不是 GreenThread。因此：
   - 任务函数里直接调用 `gt.sleep(0.01)` / `fiber.yield_()` 会失败：
     - `gt.sleep` → `RuntimeError: _sched_sleep outside GreenThread`
     - `fiber.yield_` → 主纤程不能切出
   - 如果任务需要 Fiber/GreenThread 协作，必须在任务内部**启动 worker VM 自己的调度器**：
     - `gt.run_until_complete(inner)` / `gt.run()` 驱动该 worker VM 的 GreenThread 调度器；
     - 或手动 `fiber.Fiber(body)` + `resume()` 驱动栈式 Fiber。
   - 这些内部 Fiber 的 `gt.sleep`/`Future`/`Channel`/`fiber_local` 只在 worker VM 内有效；不能把它们返回给源 VM。
   - 返回源 VM 的必须是可 `serialize` 的普通值（如 `int`/`list`/`dict`/`bytes`）。

示例 F：worker 模块里的 fiber 函数：

```python
# fiber_jobs.pyl
import fiber


def manual_fiber():
    def body():
        v = fiber.yield_(10)     # 第一次 resume 返回 10
        return v + 1             # 第二次 resume(4) 返回 5
    ft = fiber.Fiber(body)
    a = ft.resume()
    b = ft.resume(4)
    return [a, b, fiber.alive(ft)]   # [10, 5, False]


def fiber_sum(n):
    import greenthread as gt

    def worker(i):
        gt.sleep(0.005)          # 在 worker VM 的 GreenThread 内协作等待
        return i

    def main():
        ts = [gt.spawn(worker, i) for i in range(n)]
        return sum(gt.wait_all(ts))

    return gt.run_until_complete(main)   # 在 worker VM 内驱动调度器
```

```python
import executor
import fiber_jobs

with executor.Executor(workers=3) as ex:
    print(ex.submit(fiber_jobs.manual_fiber).result(5.0))   # [10, 5, False]
    fs = [ex.submit(fiber_jobs.fiber_sum, 4) for _ in range(3)]
    print([f.result(5.0) for f in fs])                      # [6, 6, 6]
```

对比总结：

| 场景 | 调用发生在哪 | 能否直接用 `gt.sleep`/`fiber.yield_` | 结果如何回传 |
| --- | --- | --- | --- |
| 源 VM 的 GreenThread 内 `ex.submit`（`workers=0`） | 源 VM 的本地 Fiber | 能（任务本身是 Fiber 体） | 同 VM 对象直接通过 Future 返回 |
| 源 VM 的 `async def` 中 `await ex.submit`（`workers>0`） | worker VM 主上下文 | 不能直接调用；需任务内 `gt.run_until_complete` | `serialize` 拷贝到源 VM，再由 asyncio 桥接 |
| worker VM 任务内 `gt.run_until_complete(...)` 的子任务 | worker VM 的 GreenThread | 能（在 worker VM 调度器内） | 由 worker 任务汇总为普通值后序列化返回 |
| worker VM 任务内 `fiber.Fiber` 手动 `resume` | worker VM 的栈式 Fiber | 能（`fiber.yield_`） | 同上 |

> 常见错误：把源 VM 里依赖 `gt.sleep` 的“fiber 函数”直接交给 `workers>0` 的 `submit`，worker 报 `RemoteTaskError: RuntimeError: _sched_sleep outside GreenThread`。修法：用 `workers=0`（同 VM 协作）、或在 worker 任务内用 `gt.run_until_complete(...)` 包一层、或把阻塞等待换成 `time.sleep`（阻塞 worker 线程但不影响源 VM）。

### 4.7 `asyncio` 集成：`await` executor Future

`greenthread.Future.__await__` 会懒桥接一个 `asyncio.Future`；完成时把结果/异常转发过去。`executor` 在 `_start_pump` 中调用 `greenthread.register_future_source(self, self._drain_source, self._wait_source)`，asyncio 事件循环每轮调用 `_fiber_future_drain()`（收割完成表），空闲时把 `_fiber_future_waiting()` 纳入 poll 条件；worker 完成时 `AioWake` 唤醒空闲 poll。因此可以直接 `await fut`、`asyncio.gather(...)`、`asyncio.wait_for(...)`。

```python
import asyncio
import executor
import jobs

ex = executor.Executor(workers=3, max_pending=16)

async def main():
    v = await ex.submit(jobs.add, 1, 2)
    print('await-direct', v)                         # 3

    vals = await asyncio.gather(
        ex.submit(jobs.add, 3, 4),
        ex.submit(jobs.add, 5, 6),
    )
    print('await-gather', vals)                      # [7, 11]

    try:
        await ex.submit(jobs.fail, 'async-bad')
    except executor.RemoteTaskError as e:
        print('await-err', e.remote_type, e.remote_message)

    # 三个 0.12s 阻塞任务在 3 个 worker 并行，约 0.12s 完成
    r = await asyncio.gather(
        ex.submit(jobs.sleep_add, 0.12, 1),
        ex.submit(jobs.sleep_add, 0.12, 2),
        ex.submit(jobs.sleep_add, 0.12, 3),
    )
    print('await-parallel', r)                       # [1, 2, 3]

    # wait_for 超时只取消 asyncio 侧等待，不取消 worker 任务；之后仍可 await 取结果
    f = ex.submit(jobs.sleep_add, 0.12, 42)
    try:
        await asyncio.wait_for(f, 0.02)
    except TimeoutError:
        print('await-timeout TimeoutError')
    print('await-after-timeout', await f)            # 42

    return True

asyncio.run(main())
ex.shutdown(True)
```

注意：

- `asyncio.wait_for(fut, timeout)` 超时或 `asyncio.Task.cancel()` 只取消桥接的 asyncio Future/Task，不会取消底层 executor 任务；`fut` 之后仍可 `await`/`result()` 取结果（任务可能仍在排队/运行）。
- 在 `asyncio.run` 场景应使用 `workers>0`；不要用 `Executor(workers=0)` 在纯 asyncio 事件循环里等待本地 Fiber 任务（见 3.5）。
- 在 asyncio 事件循环内提交任务时，`submit` 本身是同步的（序列化 + 入队），不会阻塞等待结果。

### 4.8 关闭、销毁与资源

- 推荐 `with executor.Executor(workers=N) as ex:` 或显式 `ex.shutdown(True)`，确保 worker 线程被 join、队列和 AioWake 引用被释放。
- `shutdown(wait=True)` 的语义：
  1. 置 `stopping=True`，拒绝新 `submit`（`RuntimeError('executor is shut down')`）；
  2. worker 继续从队列取任务直到 `pending_jobs == 0` 再退出（已排队任务会被处理，不会丢弃）；
  3. join 所有 worker；
  4. 源 VM 侧收集已完成结果并解析对应 Future，唤醒等待者/派发回调；
  5. 释放执行器（从注册表摘除并释放队列/AioWake 引用）。
- `shutdown(wait=False)` 只发停止信号；worker 异步退出，排队任务仍会被处理；未 join 的线程会在后续 `shutdown(wait=True)` 或 VM 销毁时 join。
- 已 `shutdown(wait=True)` 后，已完成 Future 的 `result()` 仍可读取；对未完成且因异常无法完成的 Future 会得到错误。
- 多个 `Executor` 实例互相独立；各自有 worker 线程池与队列。`workers` 数量根据任务类型选择：CPU 密集/阻塞 I/O 可接近 CPU 核数或阻塞并发度；注意每个 worker 是一个完整 VM（有内存开销），不要无限制创建。

### 4.9 与 `threads` 模块的分工

| 需求 | 用 `executor` | 用 `threads` |
| --- | --- | --- |
| 一次提交一个函数调用、要返回值/Future | ✅ 主场景 | 需自己写循环/通道协议 |
| 大量短任务、并行 CPU/阻塞库调用 | ✅ 常驻 worker 池、队列背压 | 可行但需自行管理任务分发 |
| 长生命周期、有状态的独立 VM 服务 | 不擅长（模块状态每 worker 独立且不保证固定） | ✅ `threads.spawn` + `Channel` 双向通信 |
| 需要把大块数据跨线程共享 | 用 `thread_shared` id/name | 同样用 `thread_shared` 或 channel |
| 跨线程取消/中断 | 只支持本地 Future 取消（不中止任务） | 需自定义协议/共享标志 |

---

## 5. FiberEvent 事件机制与使用

### 5.1 先分清三个容易混淆的“事件”

| 名称 | 所在位置 | 作用范围 | 用途 |
| --- | --- | --- | --- |
| `greenthread.FiberEvent` | `stdlib/greenthread.pyl` | 同一 VM、同一 OS 线程内的 GreenThread 之间 | 类似 `threading.Event` 的协作通知原语（`set/clear/is_set/wait`） |
| 原生 `FiberEvent` 消息/事件 | `src/core/fiber_event.h` + `src/runtime/fiber_mod.cpp` | VM 事件队列 + 跨线程 `ExternalEventQueue` | 执行器/阻塞桥接的完成唤醒、取消/异常/消息投递；脚本通过 `fiber._event_*`/`_wq_*` 观察或底层驱动 |
| `thread_shared.Event` | `stdlib/thread_shared.pyl` | 同进程多个 VM 线程之间 | 跨 VM 阻塞式事件（阻塞整个 VM 的 OS 线程），与 Fiber 协作无关 |

普通业务代码优先使用高层原语：

- 同 VM 内等待另一个 Fiber：`greenthread.Future`、`Channel`、`FiberEvent`、`FiberMutex` 等；
- 跨 VM 等待任务结果：`executor` 返回的 `Future`（内部已经封装好 FiberEvent 唤醒）；
- 跨 VM 阻塞同步：`thread_shared` 同步对象；
- 只有实现新的原生桥接模块或调试事件运行时，才需要直接使用 `fiber._event_*` / `_wq_*`。

### 5.2 `greenthread.FiberEvent`（同 VM 协作事件）

```python
import greenthread as gt

ev = gt.FiberEvent()
log = []

def waiter():
    ev.wait()             # 协作挂起；超时版本 wait(timeout) 超时返回 False
    log.append('notified')

def setter():
    gt.sleep(0.01)
    ev.set()              # 置位并唤醒所有等待者

def main():
    t1 = gt.spawn(waiter)
    t2 = gt.spawn(setter)
    gt.join(t1)
    gt.join(t2)
    return ev.is_set(), log

print(gt.run_until_complete(main))   # (True, ['notified'])
```

语义与限制：

- `set()` 置位并 `_wq_wake_all`；`clear()` 清位；`is_set()` 读取；`wait(timeout=None)` 等待置位，超时返回 `False`。
- 只能在**同一 VM 的 GreenThread 内**使用；底层是当前 VM 的 `WaitQueue` id，不能跨线程/跨 VM 传递。
- `set()` 从另一个 OS 线程直接调用是不安全的（VM 对象无跨线程保护）；跨线程通知请用 `thread_shared.Event` 或让 worker 完成 Future 来唤醒。
- 与原生消息 `FiberEvent` 只是名字相近：`greenthread.FiberEvent` 是脚本层同步原语，不是消息队列事件。

### 5.3 原生 `FiberEvent` 消息/事件

原生事件结构（C++）大致为：

```text
FiberEvent {
  type:   FiberEventType (uint8)
  target: FiberHandle { id, generation }
  sequence, wait_token
  payload: { a, b, data }
  vm_value（仅 VM 主线程投递到 mailbox 后写入，供 GC 扫描）
}
```

事件类型与投递行为：

| 值 | 名称 | 唤醒等待者时的值 | 投递到 mailbox 的 `vm_value` | 是否唤醒等待中的 Fiber（`wait_token==0` 时） |
| --- | --- | --- | --- | --- |
| 0 | `WAKE` | `None` | `None` | 是 |
| 1 | `CANCEL` | 抛 `RuntimeError('fiber cancelled')` | `None` | 是（等待标记 CANCELLED） |
| 2 | `THROW` | 抛 `RuntimeError('fiber event throw')` | `None` | 是（等待标记 FAILED） |
| 3 | `TASK_COMPLETED` | `int(payload.a)` | `int(payload.a)` | 是 |
| 4 | `TASK_FAILED` | 抛 `RuntimeError('fiber task failed')` | 异常对象 | 是（等待标记 FAILED） |
| 5 | `CONFIG_CHANGED` | 不唤醒（`wait_token==0` 时） | `None`；更新 `config_version` | 否（有显式 `wait_token` 时按 token 投递） |
| 6 | `USER_MESSAGE` | 不唤醒（`wait_token==0` 时） | `int(payload.a)` | 否（有显式 `wait_token` 时按 token 投递） |
| 7 | `TIMEOUT` | `None` | `None` | 是（等待标记 TIMEOUT） |
| 8 | `INTERRUPT` | `int(payload.a)` | `None` | 是 |

优先级（`pyl_event_dispatch` 一批事件内稳定排序）：

1. `CANCEL` / `THROW` / `INTERRUPT`
2. `WAKE` / `TASK_COMPLETED` / `TASK_FAILED` / `TIMEOUT`
3. `CONFIG_CHANGED`
4. `USER_MESSAGE`

投递规则（`event_deliver_one`）：

- 目标按 `(fiber_id, generation)` 查注册表；目标不存在、generation 不匹配或已死亡则丢弃。
- 如果目标 Fiber 正处于等待状态（`green_state == 3`）：
  - 事件带非零 `wait_token` 且与当前 `green_wait_token` 不匹配 → 丢弃（迟到事件）；
  - `wake_waiting` 为真（`wait_token != 0`，或类型不是 `USER_MESSAGE`/`CONFIG_CHANGED`）→ 尝试唤醒该 Fiber 的等待节点，把值/异常交给等待点，事件被消费，不进 mailbox；
  - 否则落到 mailbox。
- 非等待中的目标（或未唤醒等待）：设置 `pending_event_flags |= 1 << type`，并把事件放入该 Fiber 的 `FiberMailbox`（容量由 `max_mailbox` 控制；满则丢弃并计数）。

脚本可观察/驱动的低层入口（**内部 API，不是稳定公共接口**）：

| 函数 | 说明 |
| --- | --- |
| `fiber._event_handle(ft)` | 返回 `(fiber_id, generation)`；`ft` 必须是 `Fiber`/底层 Coroutine 对象（`GreenThread` 需传其 `_ft`，或直接传 `fiber.current()`） |
| `fiber._event_wait_token(ft)` | 返回当前等待 token（未等待时为 0） |
| `fiber._event_post(id, gen, type[, a[, b[, wait_token]]])` | 向**当前 VM** 的事件队列投递事件；返回 `True/False`（队列满/容量限制时 `False`）；不会同步派发 |
| `fiber._event_dispatch()` | 手动派发当前 VM 事件队列中的事件，返回处理条数；调度器循环/`pyl_gc_poll` 也会自动派发 |
| `fiber._event_pending()` | 当前 VM 事件队列是否非空 |
| `fiber._pending_flags(ft)` | 目标 Fiber 的待处理事件位图 |
| `fiber._mailbox_pop(ft)` | 从目标 Fiber mailbox 弹出一条事件，返回 6 元组 `(type, sequence, wait_token, a, b, vm_value)`；空返回 `None` |

> 上表各 `ft` 参数均为 `Fiber`/底层 Coroutine 对象；如果手里是 `greenthread.GreenThread`，传其 `_ft`（或直接传 `fiber.current()`）。

事件队列是**每个 VM 独立**的 `ExternalEventQueue`（在 `VMEventDispatcher` 内）。`fiber._event_post` 只把事件放进当前 VM 的队列；脚本不能直接向另一个 VM 的队列投递。跨线程投递（如 executor worker）由原生模块在 VM 线程上取得队列句柄后，调用 C++ `pyl_event_queue_post` 完成；worker 线程不触碰 VM/GC 对象。

队列与 mailbox 容量：

- `max_pending_events`：事件队列容量（`ExternalEventQueue::push` 满时返回 `False`，`_event_post` 返回 `False`）；`0` 表示不限。
- `max_mailbox`：每 Fiber mailbox 容量；`0` 时默认 256；满时事件被丢弃并计入 dropped。
- 可通过 `greenthread.configure(max_pending_events=..., max_mailbox=...)` 或 `fiber._set_limit(...)` 设置；相关测试见 `tests/suite/840_resource_limits_smoke.pyl`。

### 5.4 `executor` 如何使用 FiberEvent（完整流程）

以 `Executor(workers>0)` 为例，把“跨线程 VM 调用”和“事件”串起来：

1. **构造执行器**（源 VM 线程）：
   - `_ex.create(workers, max_pending, slot_size)` 创建 `ExecutorCore`、`thread_shared.Queue` 槽环、`AioWake` 引用，并启动 N 个 worker 线程（每个线程 `vm_create()` 独立 VM，运行 `import executor; executor._worker_loop(exec_id)`）。
   - 脚本侧 `_start_pump()`：
     - `greenthread.register_future_source(self, self._drain_source, self._wait_source)` 注册 asyncio 完成源钩子；
     - `self._pump_wq = fiber._wq_new(True)` 创建 **external 等待队列**；
     - `self._pump_fiber = greenthread.spawn(_exec_pump_entry, self)` 创建常驻 pump Fiber。
   - pump Fiber 启动后调用 `_ex.set_pump(exec_id, fiber_id, generation)`，把源 VM 的事件队列句柄、目标 Fiber 句柄登记到 `ExecutorCore`（`event_queue` 是 VM 线程取得的非拥有观察句柄；worker 只经它投递）。
2. **提交任务**（源 VM 线程）：
   - `_set_pump_active(True)` → `fiber._wq_set_active(_pump_wq, True)`：告诉调度器“有跨线程在途工作”，空闲时不要误判死锁，应阻塞在 `ExternalEventQueue` 上等待事件；
   - `_ex.submit(exec_id, payload)` 把序列化任务推入队列并唤醒一个 worker；返回 `task_id`；脚本登记 `_futures[task_id] = Future`，`_pending += 1`。
3. **worker 执行并完成**（worker VM 线程）：
   - `_worker_loop` 取出任务、导入/解析函数、反序列化参数、`_ex.call(fn, args, kwargs)`、序列化结果/异常；
   - `_ex.complete(exec_id, task_id, ok, payload)`：把 `CompletedEnt` 压入 `completed` 队列，`comp_cv.notify_all()`；随后调用 `ex_wake_origin`：
     - 若未 stopping/destroyed：向源 VM 的 `ExternalEventQueue` 投递 `FiberEventType::WAKE`（目标 = pump Fiber 的 `(id, gen)`）；
     - 调用 `pyl_aio_wake(aio_wake)` 唤醒 asyncio 空闲 poll。
4. **源 VM 调度器收到事件**：
   - 调度器循环顶部 / `pyl_gc_poll` 安全点调用 `pyl_event_dispatch`：弹出队列事件、按优先级稳定排序、`event_deliver_one` 找到 pump Fiber；
   - pump Fiber 此时通常挂在 `fiber._wq_wait_event(_pump_wq)` 上（`green_state == 3`），`WAKE` 事件匹配等待并唤醒它（值 `None`）；
   - 如果事件比 pump 的等待更早到达（例如 pump 正在处理上一批完成项、或尚未进入 `_wq_wait_event`），事件先落入 pump 的 mailbox；下次进入 `_wq_wait_event` 时先检查 mailbox，非空则清掉并立即返回，不会丢唤醒。
5. **pump Fiber 收割完成项**：
   - `_pump_loop` 循环调用 `_collect_completed()`：
     - 循环 `_ex.take_one(exec_id)` 取 `(task_id, ok, payload)`；
     - 找到 `_futures[task_id]`，`_pending -= 1`；
     - `_resolve_future`：成功则 `serialize.loads(payload)` → `fut.set_result`；失败则 `_decode_remote_error` → `fut.set_exception(RemoteTaskError)`；
     - `_pending <= 0` 时 `_set_pump_active(False)`；
   - 然后再次 `fiber._wq_wait_event(_pump_wq)` 等待下一批事件。
6. **不同等待上下文的路径**：
   - **源 VM 主上下文**（非 Fiber）调用 `fut.result(timeout)`：不依赖 pump 事件，走 `_blocking_fetch` → `_ex.wait_result(exec_id, task_id, timeout)` 在 `comp_cv` 上阻塞等待完成表；完成后在源 VM 线程 `_resolve_future`。因此即使没有 GreenThread 调度器运行，主上下文也能阻塞取结果（但会阻塞当前 OS 线程）。
   - **GreenThread 内**调用 `fut.result()`/`wait()`：Future 等待者在 `fiber._wq_wait` 上协作挂起；pump Fiber 收到 `WAKE` 后收割并 `set_result`，`_wq_wake_all` 唤醒所有 Future 等待者；调度器继续运行。
   - **asyncio** 中 `await fut`：`Future.__await__` 创建 asyncio Future 并注册完成回调；asyncio 循环每轮 `_fiber_future_drain()` 调用 `_drain_source()`（`_collect_completed`）收割，空闲 poll 时 `_fiber_future_waiting()` 看到 `_pending > 0` 会继续等待；worker 的 `AioWake` 唤醒 poll。
7. **停止**：
   - `shutdown(wait=True)`：`_ex.shutdown` 停止/join workers；源 VM 侧 `_collect_completed` 收尾；`_set_pump_active(False)`；`fiber._wq_wake_all(_pump_wq)` 让 pump 退出；`pump_fiber.join()`；最后 `_ex.release(exec_id)` 摘除注册表并释放。
   - 若 pump 尚未启动（`_pump_started == False`），`shutdown` 会直接清理并 `release`。
8. **早期完成/竞态保护**：
   - 若完成项在 Future 登记前被 pump 收割，脚本暂存到 `_early[task_id]`；`submit` 返回前检查 `_early` 并立即解析 Future；
   - 若事件先于 pump 等待到达，由 `_wq_wait_event` 的 mailbox 检查兜底；
   - 若 `pump` 正在等待且队列无事件，调度器 `nf_sched_run` 在存在 active external wait 且无 timer 时阻塞在 `ExternalEventQueue::wait_for_event_indefinite()`；仅有休眠的 external wait（`active=False`，例如空闲 executor pump）时允许 `run()/run_until_complete` 正常返回，不会卡住。

> 结论：使用 `executor` 时**不需要手动处理 FiberEvent**。理解这条链路主要用于排查“为什么不唤醒 / 为什么 run 不返回 / 为什么 Future 卡住”，以及编写新的原生桥接模块时复用同一套模式。

### 5.5 示例 G：脚本层投递并观察原生事件（基础）

```python
import fiber

def f():
    yield 1
    return 2

ft = fiber.Fiber(f)
print('resume', ft.resume())          # 1

h = fiber._event_handle(ft)
print('handle', h[0] > 0, h[1] > 0)   # True True

# 投递 TASK_COMPLETED(3)，payload.a = 42；只是入队，尚未派发
print('post', fiber._event_post(h[0], h[1], 3, 42))   # True
print('pending', fiber._event_pending())              # True

print('dispatch', fiber._event_dispatch())            # 1
ev = fiber._mailbox_pop(ft)
print('mailbox', ev[0], ev[3], ev[5])                 # 3 42 42
print('flags', fiber._pending_flags(ft) != 0)         # True
print('pending-after', fiber._event_pending())        # False
```

说明：

- 这里目标 Fiber 没有在等待，所以事件进入 mailbox，并设置 `pending_event_flags`。
- 若目标正在等待且事件类型/`wait_token` 匹配，事件会直接唤醒等待者而不是进 mailbox。

### 5.6 示例 H：`WAKE` 事件唤醒等待中的 GreenThread

```python
import fiber
import greenthread as gt

q = fiber._wq_new()
got = []
holder = [None]

def waiter():
    got.append(('woke', fiber._wq_wait(q)))   # 在 WaitQueue 上协作挂起

def poster():
    h = fiber._event_handle(holder[0]._ft)
    gt.sleep(0.01)                            # 确保 waiter 已挂起
    fiber._event_post(h[0], h[1], 0)          # 0 = WAKE

def main():
    holder[0] = gt.spawn(waiter)
    gt.spawn(poster)
    gt.join(holder[0])

gt.run_until_complete(main)
print(got)                                    # [('woke', None)]
```

要点：

- `WAKE` 唤醒等待者时传入 `None`；`_wq_wait` 返回该值。
- 事件带 `wait_token` 时可精确匹配某一次等待；token 不匹配的迟到事件会被忽略（见 `tests/suite/838_event_wait_token_smoke.pyl`）。
- `TASK_COMPLETED` 会唤醒并传入 `int(payload.a)`；`CANCEL`/`THROW`/`TASK_FAILED` 会以异常唤醒等待者。

### 5.7 示例 I：external WaitQueue + pump Fiber 模式（内部机制示意）

executor 与 blocking 共用同一套跨线程唤醒模式，核心骨架如下（伪代码/简化版，实际见 `stdlib/executor.pyl` 与 `stdlib/blocking.pyl`）：

```python
import fiber
import greenthread as gt

# 在 VM 线程创建 external 等待队列；external 队列带 active 语义，不参与空闲回收
pump_wq = fiber._wq_new(True)

def pump():
    cur = fiber.current()
    hid = fiber._event_handle(cur)
    # 把 (fiber_id, generation) 登记到原生模块；原生模块在 VM 线程取得事件队列句柄
    native_set_pump(hid[0], hid[1])
    try:
        while True:
            drain_completed()              # 从原生完成表取结果、解析 Future
            fiber._wq_wait_event(pump_wq)  # 事件先到则清 mailbox 立即返回；否则挂起等 WAKE
    finally:
        native_set_pump(0, 0)

# 提交任务时：标记有在途工作，调度器空闲时阻塞等事件而不是判死锁
fiber._wq_set_active(pump_wq, True)
pump_thread = gt.spawn(pump)

# 无在途工作时：允许 run()/run_until_complete 正常返回
fiber._wq_set_active(pump_wq, False)
```

各原语职责：

- `fiber._wq_new(True)`：创建 external 等待队列。
- `fiber._wq_set_active(q, True/False)`：标记该 external 队列是否有在途工作。
  - `active=True` 且调度器无 timer 可等时，`nf_sched_run` 阻塞在 `ExternalEventQueue::wait_for_event_indefinite()`；
  - 同时有 Fiber I/O 等待时，aio poll 超时被限制为最多 10ms，分片回看外部事件队列；
  - 仅有 `active=False` 的 external 等待时，不阻止 `run()/run_until_complete` 返回。
- `fiber._wq_wait_event(q)`：只能在 GreenThread 内调用；挂起前检查当前 Fiber mailbox，非空则清空并立即返回（事件早到不丢）；否则登记到 external 等待队列并挂起；`WAKE` 等事件通过 `event_wake_waiting` 唤醒它。
- 原生侧 `pyl_event_queue_post(queue, id, gen, type, a, b, token)`：worker 线程唯一允许的投递方式；`queue` 句柄必须由 VM 线程取得并在 `set_pump` 时登记保存，worker 不得解引用 VM。

> 这套模式只应由原生桥接模块/执行器实现使用；普通脚本请直接用 `executor`/`blocking`/`Future`。

### 5.8 使用建议与禁忌

- **不要混淆**：`greenthread.FiberEvent` 是同一 VM 内的协作事件；原生 `FiberEvent` 是内部事件消息；`thread_shared.Event` 是跨 VM 的阻塞式事件。
- **普通脚本不要直接调用 `fiber._event_*` / `_wq_*`**：它们是内部/调试/桥接 API，接口可能随实现调整；业务请用 `Future`/`WaitSet`/`Channel`/`FiberEvent` 等公开原语。
- **不要跨 OS 线程调用脚本层对象**：`greenthread.FiberEvent.set()`、`fiber._event_post`、`Future.set_result` 等都在所属 VM 线程执行；跨线程只能通过原生队列/共享区/`threads` 通道。
- **`_event_post` 只投递到当前 VM 队列**，不会同步派发；需要调度器循环或 `_event_dispatch()` 才生效。`wait_token` 不匹配的迟到事件会被丢弃，这是防止旧等待误唤醒的保护。
- **在 Fiber 内等待用协作原语**：`Future.wait/result`、`_wq_wait`、`_wq_wait_event`、`FiberEvent.wait` 等；不要在持有这些等待期间阻塞 OS 锁（`threading.Lock`/`std::mutex`/`thread_shared.Mutex`），否则会卡住整个 VM 线程。
- **不要用 `_wq_wait_event` 之外的方式等待 external 队列**：普通 `_wq_wait` 不会消费 mailbox 的“事件早到”兜底，也不会被 `WAKE` 事件按同样路径唤醒。
- **事件队列/mailbox 容量**：高频投递大量 `USER_MESSAGE` 等事件时注意 `max_pending_events`/`max_mailbox` 上限，满时事件会被丢弃（`_event_post` 返回 `False` 或 mailbox dropped 计数增加）。

---

## 6. 常见问题与排错

| 现象 / 异常 | 原因 | 处理 |
| --- | --- | --- |
| `RemoteTaskError: remote task failed: AttributeError: module '__main__' has no attribute 'xxx'` | 任务函数定义在入口脚本 `__main__`，worker VM 无法导入 | 把任务函数放到可导入的 `.pyl` 模块中 |
| `ValueError: worker task requires an importable module-level function ...` | 提交了 lambda/闭包/局部函数/绑定方法 | 改用模块级函数；或改用 `workers=0` |
| `ValueError: worker task cannot be a bound method; ...` | 提交了 `obj.method` | 改为模块级函数并把对象作为参数（需可序列化）或使用 `workers=0` |
| `RemoteTaskError: RuntimeError: _sched_sleep outside GreenThread` | worker 任务里直接调用 `gt.sleep`/协作等待 | 在 worker 任务内用 `gt.run_until_complete(...)` 包一层；或改用 `time.sleep`/阻塞调用；或改用 `workers=0` |
| `ValueError: executor task payload exceeds slot_size` | 参数序列化后超过 `slot_size` | 提高 `slot_size`，或把大块数据放进 `thread_shared` 传 `id`/name |
| `executor.ExecutorBusy: executor task queue is full` | 排队任务数达到 `max_pending` | 等待已有任务完成、降低提交速率、增大 `max_pending` 或 worker 数 |
| `RuntimeError: executor is shut down` | 已调用 `shutdown()` 后继续 `submit` | 在关闭前提交；需要新任务请新建 Executor |
| `RuntimeError: executor worker failed` | worker 线程启动/VM 执行失败（`core->broken`） | 检查 worker 初始化环境/模块；重建 Executor；查看 stderr/日志 |
| `RuntimeError: Future.wait() outside a GreenThread is not supported` | 在主上下文等待普通 `gt.Future` | 用 `gt.run_until_complete(...)` 包一层；executor worker Future 支持主上下文阻塞等待 |
| `Event loop is empty` / 卡住（asyncio 中 `workers=0`） | 纯 asyncio 循环不驱动 GreenThread 调度器 | asyncio 场景改用 `workers>0` 或 `blocking` |
| `asyncio.wait_for` 超时后任务还在跑 | 超时/取消只影响 asyncio 桥接 Future | 设计上不中止 worker 任务；如需停止用共享取消标志/自定义协议 |
| 多次任务看到不同模块全局变量值 | 每个 worker VM 各自导入模块，且任务可能落到不同 worker | 不依赖模块全局状态；用返回值或 `thread_shared` 传递状态 |
| 任务结果 `Future` 一直 PENDING（GreenThread 中等待） | 当前没有调度器在运行（未 `gt.run/run_until_complete`），或 pump 未启动/等待错误 | 在 GreenThread 调度器中等待；检查 `Executor(workers>0)` 是否在源 VM 线程创建；用 `fut.result(timeout)` 排查 |
| 主上下文 `fut.result()` 阻塞很久 | 主上下文阻塞路径会占住源 OS 线程，且任务可能排队/慢 | 可设 `timeout`；或移到 GreenThread/asyncio 中协作/异步等待 |
| `shutdown(wait=True)` 后结果仍可读 | 预期行为：wait 路径先收集完成表再释放 | 正常；之后不能 `submit` |
| 自定义类参数/结果在 worker 侧报反序列化错误 | 类未按 `serialize` 契约定义/注册，或 `__module__.__qualname__` 在 worker 不可导入 | 确认模块可导入、类有 `__getstate__/__setstate__` 与无参构造；参考 `serialize` 文档与 `executor_worker_mod.pyl` |

排错建议：

- 用 `fut.result(timeout)` / `fut.wait(timeout)` 加超时，避免无限阻塞。
- 用 `gt.run_until_complete(main)` 在调度器内等待，配合 `gt.dump_stacks()`/`gt.format_stacks()` 查看 Fiber 等待状态。
- 确认任务函数不在 `__main__`、不依赖模块全局可变状态；先用 `jobs.add(1, 2)` 这种最小模块级函数验证 worker 环境。
- 大块数据先确认走 `thread_shared`；任务载荷过大时 `submit` 会立刻抛 `ValueError`，不会进入队列。

---

## 7. 参考与测试

- 源码：
  - `stdlib/executor.pyl`：脚本前端（`Executor`、`RemoteTaskError`、`ExecutorBusy`、pump/完成表收割、worker 循环）。
  - `src/runtime/executor_mod.cpp`：原生 `_fiber_executor`（`create/submit/next_job/complete/set_pump/take_one/wait_result/shutdown/release/call/mod_classes`）。
  - `stdlib/greenthread.pyl`：通用 `Future`、`WaitSet`、`FiberEvent`、调度器。
  - `src/runtime/fiber_mod.cpp`、`src/core/fiber_event.h/.cpp`：事件队列、FiberEvent 派发、external WaitQueue、TimerService。
  - `stdlib/blocking.pyl`、`stdlib/thread_shared.pyl`：同类桥接与跨 VM 共享区。
- 设计/说明文档：
  - [Fiber_用户态纤程_使用示例.md](../Fiber_用户态纤程_使用示例.md)
  - [asyncio使用说明与示例.md](asyncio使用说明与示例.md)
  - [线程共享数据结构.md](../线程共享数据结构.md)
  - [thread_shared 模块](thread_shared.md)
  - [serialize 模块](serialize_序列化.md)
- 回归测试（`tests/suite/`）：
  - `852_executor_local.pyl`：`workers=0` 内联/GreenThread 协作、回调、异常、Future 基础语义。
  - `853_executor_workers.pyl`：worker 线程池、序列化传参、并发、错误、回调、`thread_shared`、大小限制、Fiber 协作等待、关闭语义。
  - `854_executor_events.pyl`：无 timer 等外部事件、事件先到、多等待者、预完成结果、关闭后结果。
  - `855_executor_asyncio_await.pyl`：asyncio `await`/`gather`/异常/超时/取消、上下文管理器。
  - `856_greenthread_future.pyl`：通用 Future 多等待者/超时/异常/取消/回调/Timer。
  - `837_event_runtime_smoke.pyl`、`838_event_wait_token_smoke.pyl`、`840_resource_limits_smoke.pyl`：原生事件投递、mailbox、wait_token、事件容量限制。
  - 辅助模块 `executor_worker_mod.pyl`：可导入模块级任务函数示例。
  - `974_executor_ergonomics.pyl`、`976_mt_spill_main_shared.pyl`、`977_executor_worker_decorator.pyl`：高阶并发 API、`TaskGroup`/`pool.task_group`、Auto-Spill、`__main__` 支持与 `@worker`/`@parallel`。

---

## 8. 高阶并发 API 与易用性特性

除底层 `Executor.submit()` 外，`executor` 提供了一组降低多线程样板代码的易用接口：

- **批量并行与流式消费**：
  - `pool.map(fn, iterable, timeout=None, chunksize=1)` / `pool.starmap(fn, iterable, timeout=None)` / `pool.gather(*calls, timeout=None)`。
  - 模块级默认常驻池快捷函数：`executor.run(fn, *args, **kwargs)`、`executor.pmap(fn, iterable, workers=None, ...)`、`executor.gather(*calls, workers=None, ...)`、`executor.get_default_executor(workers=None)`、`executor.shutdown_default(wait=True)`。
  - `executor.as_completed(futures, timeout=None)`：按完成顺序逐个产出 `Future`（GreenThread 内走 `WaitSet` 协作等待，主线程内轮询收集）。
- **结构化并发 `TaskGroup` / `pool.task_group`**：
  ```python
  import executor as ex

  # 1) 模块级 TaskGroup（复用默认池或指定 workers=N）
  with ex.TaskGroup(timeout=5.0) as g:
      f1 = g.submit(heavy_a, 1)
      f2 = g.submit(heavy_b, 2)

  # 2) 绑定已有 Executor 实例
  with ex.Executor(workers=4) as pool:
      with pool.task_group(timeout=5.0) as g:
          res = g.map(heavy_a, [1, 2, 3, 4])
  ```
- **自动背压（`backpressure=True`）**：默认在队列满时等待腾位（Fiber 内协作休眠、主线程短暂休眠），不再直接抛出 `ExecutorBusy`；需要非阻塞快速失败时可调用 `pool.submit_nowait(...)` 或构造 `Executor(..., backpressure=False)`。
- **大对象自动零拷贝溢出（`auto_spill=True, spill_threshold=32768`）**：超过阈值的 `bytes`/`bytearray`/`memoryview` 参数以及 `thread_shared.SharedQueue`/`SharedBuffer`/`SharedCounter` 实例会自动经共享区传递与还原，无需手动拆箱 `region_id`。
- **单文件 `__main__` 顶层函数支持**：入口脚本中的顶层函数可直接提交给 `Executor` / `TaskGroup` / `pmap` / `@worker`（worker VM 会以隔离模块名加载入口文件，确保 `if __name__ == '__main__':` 不重入）。
- **`@executor.worker` / `@executor.parallel` 装饰器**：
  ```python
  import executor as ex

  @ex.worker
  def square(x):
      return x * x

  if __name__ == '__main__':
      print(square(5))                  # 25（本地同步直调）
      print(square.submit(6).result())  # 36（提交到默认池）
      print(square.map([1, 2, 3, 4]))   # [1, 4, 9, 16]（多核并行映射）
  ```

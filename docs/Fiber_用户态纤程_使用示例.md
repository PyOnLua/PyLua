# Fiber **协程/用户态纤程**使用示例

本文面向使用 PyOnLua Fiber 协程/纤程能力的脚本作者，按“低层原语 → 调度器 → 并发原语 → 结构化并发 → 上下文/清理 → I/O 与阻塞桥接 → 调度观测 → 边界”的顺序给出多个可直接运行的示例与详细说明。示例基于当前 `fiber` 分支实现，核心写法已在 `build/pylua.exe` 上验证；涉及模块级 worker 函数的示例需要把函数放在可导入的 `.pyl` 文件中。

> 分层原则：日常业务优先使用 `greenthread`（或 `asyncio`/`executor`/`blocking`）；`fiber` 模块是更底层的执行原语，适合实现调度器、同步原语、调试器或特殊控制流。

---
## 架构介绍

从当前实现看，PyOnLua 里的 `fiber` **本质上属于“栈式协程（stackful coroutine）”，也就是通常说的纤程（fiber）**，而不是无栈协程。

更准确地说，项目里是两套形态共用同一套协程执行内核：

- **`fiber.Fiber` / `GreenThread`：栈式协程 = 纤程**
  - 每个实例有独立的 C 栈（`fiber_stack` / `FiberContext`），通过上下文切换协作挂起/恢复；
  - 可以在任意脚本调用深度 `yield_`，不需要像生成器那样把调用链改写成状态机；
  - 运行在同一个 OS 线程内，由 `greenthread` 调度器协作调度，不是内核线程。
- **普通生成器 / `async def` 协程：无栈协程（stackless coroutine）**
  - `fiber._stackless(obj)` 为 `True`，不分配独立 C 栈，走生成器状态机快速路径；
  - 也是 `Coroutine` 对象，与 Fiber 共用 ValueStack、FrameStack、GC 根、异常和恢复机制。

所以按术语二分：

| 概念 | 项目中的对应 |
| --- | --- |
| 无栈协程 | 生成器、`async/await`、异步生成器 |
| 栈式协程 / 纤程 | `fiber.Fiber`、`GreenThread` |
| 调度方式 | 单线程协作式调度（非 OS 抢占；`priority/budget/deadline` 只是协作调度器在安全点的时间片/预算控制） |

	**因此，对外叫它“协程”没有问题；从底层执行模型和挂起能力来说，它更精确的定位是**用户态纤程（stackful fiber）。**
---
## 0. 分层与选择速查

| 层次 | 模块 | 典型用途 | 关键 API |
| --- | --- | --- | --- |
| 语言层 | 内建语法 | 生成器、`yield from`、`async/await`、`async with/for` | `yield`、`send/throw/close`、`async def` |
| 低层纤程 | `fiber` | 手工挂起/恢复、实现自定义调度/原语、调试 | `Fiber`、`resume`、`yield_`、`current`、`alive`、`local_*`、`defer`、`vm_state` |
| 调度器 | `greenthread` | 单线程协作式任务、Future/WaitSet、定时、同步、Channel、Group/Supervisor | `spawn`、`run`、`join`、`wait_any`、`sleep`、`Future`、`WaitSet`、`Channel`、`FiberGroup` |
| 线程桥接 | `blocking`、`executor` | 把阻塞调用/CPU 任务放到 worker 线程，结果回传为 Future | `blocking.run_delay`、`executor.Executor` |
| 异步语法桥 | `asyncio` | `await` Fiber Future、与 asyncio 事件循环混用 | `await fut`、`asyncio.gather`、`wait_for` |

---

## 1. 低层 `fiber`：手工 `resume` / `yield_`

### 示例 1.1 基本双向传值

```python
import fiber

def worker(x):
    print("worker start", x)
    a = fiber.yield_(x + 1)       # 第一次挂起，把 x+1 交给 resume 的调用方
    print("worker got", a)
    b = fiber.yield_(a + 2)       # 第二次挂起，等待下一个 resume 参数
    return b + 3                  # 返回最终结果

ft = fiber.Fiber(worker, 10)
print("current-main", fiber.current())   # 主协程中返回 None
print("r1", ft.resume())                 # 11
print("r2", ft.resume(100))              # 102
print("r3", ft.resume(200))              # 203（最终返回值）
print("alive", fiber.alive(ft))          # False
```

运行结果：

```text
current-main None
worker start 10
r1 11
worker got 100
r2 102
worker got 200
r3 203
alive False
```

说明：

- `fiber.Fiber(fn, *args, **kwargs)` 创建栈式 Fiber；目标必须是 Python 函数（不能是原生函数/绑定方法）。
- `ft.resume(value)` 启动或恢复 Fiber，返回本次 `yield_` 的值；Fiber 正常返回时返回最终返回值；Fiber 抛异常时在 `resume` 调用处抛出。
- `fiber.yield_(value)` 把值交回调用 `resume` 的一方，同时返回下一次 `resume` 传入的参数。
- `fiber.current()` 在主纤程/非 Fiber 上下文返回 `None`，在 Fiber 内返回当前 Fiber 对象。
- `fiber.alive(ft)` 判断 Fiber 是否尚未结束（`CO_DEAD` 之外均为 `True`）。

### 示例 1.2 脚本回调允许切出，原生回调禁止切出

```python
import fiber

def key(x):
    v = fiber.yield_(x)
    return v

# 脚本层自己写的排序：key 由脚本代码调用，属于“Fiber 体层级”，可以切出。
def mysort(xs, key):
    ys = list(xs)
    ks = []
    for y in ys:
        ks.append(key(y))
    i = 1
    n = len(ys)
    while i < n:
        j = i
        while j > 0 and ks[j - 1] > ks[j]:
            t = ys[j - 1]
            ys[j - 1] = ys[j]
            ys[j] = t
            t = ks[j - 1]
            ks[j - 1] = ks[j]
            ks[j] = t
            j = j - 1
        i = i + 1
    return ys

def g():
    return mysort([3, 1, 2], key=key)

ft2 = fiber.Fiber(g)
print("s1", ft2.resume())    # 3
print("s2", ft2.resume(30))  # 1
print("s3", ft2.resume(10))  # 2
print("s4", ft2.resume(20))  # [1, 2, 3]

# 原生 sorted 的 key 回调跨越“原生 → 脚本”边界：不允许切出。
def h():
    return sorted([3, 1, 2], key=key)

ft3 = fiber.Fiber(h)
try:
    ft3.resume()
    print("s5", "NO-RAISE")
except RuntimeError as e:
    print("s5", str(e))       # cannot yield across a native call boundary
print("s6", fiber.alive(ft3), sorted([3, 1, 2]))
```

说明：

- 切出点只能在脚本执行体顶层或脚本调用的脚本函数内；`sorted(key=...)`、`__repr__`、`__eq__` 等由原生实现回调脚本的边界内禁止 `yield_`/`sleep`（零时长 `sleep(0)` 不切换，属于快路径）。
- 被拒绝的切出不会污染 Fiber 状态；该 Fiber 以异常结束并变为 `alive == False`。
- 需要挂起时，优先把原生库替换为“脚本层循环 + 协作等待”，或把回调改成显式状态机/生产者-消费者结构。

---

## 2. 生成器、`yield from` 与 `async/await`

### 示例 2.1 生成器协议与 `yield from`

```python
import fiber

def inner():
    v = yield "i1"
    return v + 1

def outer():
    r = yield from inner()
    yield r

o = outer()
print("yield-from", o.send(None), o.send(9), o.send(None))

def gclose():
    try:
        yield 1
    finally:
        print("cleanup")

gc1 = gclose()
print("gclose", gc1.send(None), gc1.close())

def g1():
    x = yield 1
    y = yield x + 1
    return y + 10

g = g1()
print("stackless", fiber._stackless(g))     # True：普通生成器不分配独立 C 栈
print("g1", g.send(None), g.send(5), g.send(7))
```

说明：

- 普通生成器、`async def` 纤程/异步生成器采用无栈快速路径（`fiber._stackless(obj) == True`），不分配独立 C 栈；`fiber.Fiber(...)` 创建的是栈式 Fiber（`_stackless` 为 `False`），可在任意脚本调用深度挂起。
- 生成器支持 `send`、`throw`、`close`；`close()` 会向挂起点注入 `GeneratorExit` 并执行 `finally` 清理。
- 生成器与 Fiber 共用同一套 ValueStack/FrameStack/GC 根/异常/恢复机制，可以在 Fiber 内自由混用。

### 示例 2.2 `async/await`、`async with`、`async for`

```python
import asyncio

async def worker(n):
    await asyncio.sleep(0)
    return n * 2

async def main():
    r = await asyncio.gather(worker(2), worker(3))
    print("async", r)

asyncio.run(main())
```

说明：

- `async def`/`await` 编译为生成器状态机，但运行体由 Fiber 执行；`async with` 走 `__aenter__/__aexit__`，`async for` 走 `__aiter__/__anext__`，异常、`break`、`finally` 语义与 CPython 对齐。
- `asyncio.run` 会驱动事件循环；在 `async def` 内可以 `await` 实现了 `__await__` 的对象（如 `greenthread.Future`、`executor` 返回的 Future）。

---

## 3. `greenthread` 调度器基础

### 示例 3.1 创建、运行、等待

```python
import greenthread as gt

def task(name, delay):
    print("start", name)
    gt.sleep(delay)
    print("end", name)
    return name + "-done"

def main():
    t1 = gt.spawn(task, "A", 0.01)
    t2 = gt.spawn(task, "B", 0.01)
    # 在 GreenThread 内等待，避免阻塞调度器
    print("join", gt.join(t1), gt.join(t2))
    return gt.wait_all(t1, t2)

print("result", gt.run_until_complete(main))
```

说明：

- `gt.spawn(fn, *args, priority=0)` 把任务加入调度器；任务函数只接收位置参数，关键字参数只识别 `priority`（需要关键字参数时用包装函数）。
- `gt.run()` 在**主执行上下文**运行调度器直到就绪/等待/定时任务全部结束；不能在调度器内部或 `async` 纤程里再次调用。
- `gt.run_until_complete(fn, *args)` = `spawn(fn, *args) + run() + 返回结果`，适合脚本入口。
- `gt.join(t, timeout=None)` 返回任务结果；任务失败时抛出其异常。
- `gt.wait_all(*threads, timeout=None)` 等待全部完成，返回结果列表；任一失败则抛出异常。`gt.wait_any(*threads, timeout=None)` 返回第一个完成的 `GreenThread`，超时返回 `None`。
- `gt.select(threads, timeout=None)` 返回当前已完成的 `GreenThread` 列表，超时返回 `[]`。

### 示例 3.2 任务异常与调度器收尾

```python
import greenthread as gt

def bad():
    gt.sleep(0.001)
    raise ValueError("boom")

def main():
    t = gt.spawn(bad)
    try:
        gt.join(t)
    except ValueError as e:
        print("caught in main", e)
        return "handled"
    return "unexpected"

print(gt.run_until_complete(main))
```

说明：

- 在 GreenThread 内 `join` 失败任务会把异常重新抛到当前任务，便于 `try/except` 收口。
- 未被任何 `join`/`wait_all` 观察到的任务异常会记录为“首个未受监督错误”，由下一次 `gt.run()` 在调度器结束后抛出一次并清空；需要显式监督时用 `FiberGroup`/`Supervisor` 或自己 `join`。

---

## 4. `Future`、`WaitSet`、定时器与 `Channel`

### 示例 4.1 通用 Future

```python
import greenthread as gt

def main():
    fut = gt.Future()
    log = []

    def on_done(f):
        log.append("done:%s" % (f.result(),))

    fut.add_done_callback(on_done)
    print("before", fut.done(), fut.cancelled())

    def resolver():
        gt.sleep(0.01)
        fut.set_result(42)

    t = gt.spawn(resolver)
    print("wait", fut.wait(1.0))        # True：Fiber 内协作等待
    print("result", fut.result())       # 42
    print("cb", log)                    # ['done:42']
    gt.join(t)

    # 超时与取消
    f2 = gt.Future()
    print("timeout", f2.wait(0.005))    # False
    print("cancel", f2.cancel(), f2.cancelled(), f2.done())
    try:
        f2.result()
    except CancelledError as e:
        print("cancelled-result", str(e))

gt.run_until_complete(main)
```

说明：

- `Future` 状态：`PENDING -> 完成/失败/取消`；`set_result`/`set_exception`/`cancel` 后唤醒所有等待者并派发回调；重复完成抛 `RuntimeError`。
- `wait(timeout)` 返回 `True/False`；`result(timeout)` 超时抛 `TimeoutError`，失败/取消时重新抛出异常；`exception(timeout)` 返回异常对象。
- `add_done_callback(cb)` 在已完成时立即回调；`remove_done_callback(cb)` 撤销尚未触发的登记。
- 在非 Fiber 上下文调用 `wait()` 会走 `_blocking_waiter`（例如 executor 的 worker Future），普通 `Future` 在主线程等待会报 `Future.wait() outside a GreenThread is not supported`。

### 示例 4.2 `WaitSet` 多源等待与 `delay`

```python
import greenthread as gt

def main():
    f1 = gt.delay(0.02)
    f2 = gt.delay(0.05)
    ws = gt.WaitSet()
    ws.add(f1, "fast")
    ws.add(f2, "slow")
    got = ws.wait(timeout=1.0)          # [(tag, Future), ...]
    print("wait-set", got[0][0], got[0][1] is f1)
    ws.clear()

    # 任一完成；超时返回 None
    a = gt.delay(0.01)
    b = gt.delay(0.05)
    first = gt.wait_any_future(a, b, timeout=1.0)
    print("any", first is a)

gt.run_until_complete(main)
```

说明：

- `WaitSet.add(source, tag=None)` 接受 `Future` 或实现 `future()` 的对象（如 `GreenThread`、`blocking.Task`、`Channel` 返回的 Future）。
- `WaitSet.wait(timeout)` 返回所有已完成项；`wait_one()` 返回第一项或 `None`；`discard/clear` 会撤销未触发回调。
- `gt.delay(seconds)` 返回 `Future`，由原生 TimerService 驱动，不创建 OS 线程或每定时器一个 GreenThread；`gt.sleep(seconds)` 是协作式等待，直接挂起当前 GreenThread。
- `gt.Timer(delay, callback, args=(), interval=0.0).start()` 可用于周期/单次定时回调；`cancel()` 取消。

### 示例 4.3 `Channel` 生产者-消费者

```python
import greenthread as gt

def producer(ch, n):
    for i in range(n):
        ch.send(i)
    ch.close()

def consumer(ch):
    out = []
    try:
        while True:
            out.append(ch.recv())
    except EOFError:
        return out

def main():
    ch = gt.Channel(2)            # maxsize=2 有缓冲；0 为会合式无缓冲
    p = gt.spawn(producer, ch, 5)
    c = gt.spawn(consumer, ch)
    gt.join(p)
    return gt.join(c)

print("channel", gt.run_until_complete(main))   # [0, 1, 2, 3, 4]
```

说明：

- `Channel(maxsize=0)` 无缓冲，`send` 会挂起直到有接收者；`maxsize>0` 缓冲区满时发送挂起；`close()` 后等待接收者收到 `EOFError`，发送方得到 `ChannelClosedError`。
- `send_nowait/recv_nowait` 不挂起：失败时分别返回 `False`/`None`（关闭后抛异常）；`send_future/recv_future` 返回 `Future`，便于与 `WaitSet` 组合。
- `put/get` 是 `send/recv` 的别名；通道等待与 `CancellationToken`/`GreenThread.cancel` 可协作取消（被取消时抛 `RuntimeError`）。

---

## 5. 纤程级同步原语

### 示例 5.1 Mutex 保护共享状态

```python
import greenthread as gt

mutex = gt.FiberMutex()
shared = [0]
inside = [0]
errors = []

def worker(n):
    for i in range(n):
        with mutex:                    # __enter__ 协作 acquire，__exit__ release
            inside[0] += 1
            if inside[0] != 1:
                errors.append("overlap")
            shared[0] += 1
            gt.yield_()                # 持有锁期间主动让出
            inside[0] -= 1
        # 退出 with 后释放

def main():
    t1 = gt.spawn(worker, 20)
    t2 = gt.spawn(worker, 20)
    gt.join(t1)
    gt.join(t2)
    return shared[0], len(errors), mutex.locked()

print(gt.run_until_complete(main))     # (40, 0, False)
```

说明：

- `FiberMutex` 支持 `acquire(blocking=True, timeout=None)`、`release()`、`locked()`、上下文管理器；`timeout` 超时返回 `False`，不抛异常。
- 这些原语都通过原生等待队列挂起，不阻塞 OS 线程；**不要在 `yield`/`sleep` 跨过 `threading.Lock` 或 `std::mutex` 持有期**，否则会阻塞调度器或造成跨线程死锁。
- 另有 `FiberRecursiveMutex`（同 owner 可重入）、`FiberSemaphore(value)`（`release(n)` 唤醒 n 个等待者）、`FiberEvent`（`set/clear/is_set/wait(timeout)`）、`FiberCondition(lock)`（`wait/notify/notify_all`，等待前自动释放锁、唤醒后重新获取）、`FiberRWLock`（`acquire_read/release_read/acquire_write/release_write`）、`FiberBarrier(parties)`。

### 示例 5.2 Semaphore 限流、Event 通知、Barrier 汇合

```python
import greenthread as gt

sem = gt.FiberSemaphore(2)
ev = gt.FiberEvent()
barrier = gt.FiberBarrier(3)
active = [0]
peak = [0]

def task(i):
    with sem:
        active[0] += 1
        if active[0] > peak[0]:
            peak[0] = active[0]
        gt.sleep(0.01)
        active[0] -= 1
    barrier.wait()                 # 三个任务都到达后一起继续
    if i == 0:
        ev.set()                   # 通知等待者
    return i

def waiter():
    ev.wait()
    return "notified"

def main():
    ts = [gt.spawn(task, i) for i in range(3)]
    w = gt.spawn(waiter)
    gt.join(w)
    vals = gt.wait_all(ts)
    return sorted(vals), peak[0]

print(gt.run_until_complete(main))  # ([0, 1, 2], 2)
```

说明：

- 信号量/事件/条件变量/屏障的等待都支持 `timeout`（超时返回 `False` 或 `None`），不会忙等。
- 条件变量示例：`cond = gt.FiberCondition(gt.FiberMutex())`；等待方 `cond.wait(timeout)`，通知方持有同一把锁调用 `notify()`/`notify_all()`。
- `FiberRWLock` 为读者优先/写者互斥实现，适合读多写少的数据结构保护；不要与 `with` 混用不匹配的 acquire/release。

---

## 6. 结构化并发：`FiberGroup`、`Supervisor`、`CancellationToken`

### 示例 6.1 `FiberGroup` / `TaskGroup`

```python
import greenthread as gt

def work(i):
    gt.sleep(0.01)
    return i * 10

def main():
    with gt.FiberGroup(max_concurrency=2) as g:
        a = g.spawn(work, 1)
        b = g.spawn(work, 2)
    # __exit__ 会 join 所有子任务
    return a.result, b.result, g.first_error

print(gt.run_until_complete(main))   # (10, 20, None)
```

说明：

- `FiberGroup.spawn(fn, *args)` 返回子 `GreenThread`；`active_count` 跟踪存活数；`max_concurrency` 或全局 `max_group_concurrency` 限制并发，**达到上限时 `spawn` 直接抛 `CapacityError`**（不自动排队）。
- `FiberGroup.join(timeout=None)` 等待所有子任务，返回 `first_error`（不主动抛）；`with FiberGroup()` 退出时若没有外部异常且存在 `first_error` 则抛出它。
- 子任务失败时，异常会经 `with`/`join` 暴露，同时作为“未受监督错误”由调度器收尾时上报一次；因此通常让异常从 `run_until_complete(...)` 直接抛出即可：
  ```python
  def bad(i):
      raise ValueError("bad-%d" % i)
  # run_until_complete 最终抛 ValueError: bad-...
  ```
- `TaskGroup = FiberGroup` 是别名；`cancel_all()`/`cancel()` 取消仍存活的子任务。
- 注意 `join()`/上下文退出需要在 GreenThread 内执行（例如放在 `gt.run_until_complete(...)` 的任务函数中）；在调度器外直接 `with FiberGroup()` 会报 `_sched_wait outside GreenThread`。

### 示例 6.2 `CancellationToken`

```python
import greenthread as gt

def main():
    tok = gt.CancellationToken()
    log = []

    def worker():
        tok.bind(gt.current())        # 把当前 GreenThread 绑定到 token
        try:
            gt.sleep(0.05)
            log.append("finished")
        except RuntimeError as e:
            log.append("cancelled:%s" % str(e))

    def canceller():
        gt.sleep(0.005)
        tok.cancel("user stop")

    t = gt.spawn(worker)
    c = gt.spawn(canceller)
    gt.join(t)
    gt.join(c)
    return log, tok.is_cancelled(), tok.reason

print(gt.run_until_complete(main))
```

说明：

- `CancellationToken.child()` 创建子 token；父取消会递归传播到子 token 和通过 `bind(thread)` 绑定的 GreenThread。
- `cancel(reason)` 会取消等待中的任务（挂起处收到 `RuntimeError("fiber cancelled")`）；任务内 `try/except` 可以捕获并做清理；未捕获则成为任务错误。
- `check_cancelled()` 主动检查并抛 `RuntimeError("cancelled: ...")`；`reason` 读取取消原因。

### 示例 6.3 `Supervisor` 失败重启

```python
import greenthread as gt

calls = [0]

def flaky():
    calls[0] += 1
    if calls[0] == 1:
        raise RuntimeError("boom")
    return "fixed"

sup = gt.Supervisor(max_restarts=2)
ft = sup.spawn(flaky)
sup.start()
gt.run()
print("supervisor", calls[0], sup.restarts)   # 2 1
```

说明：

- `Supervisor(max_restarts=N)` 监督子任务；子任务失败后按 `max_restarts` 重启，超过上限时驱动任务抛出 `RuntimeError('supervisor restart limit exceeded')`。
- `sup.start()` 启动监督驱动任务（需 `gt.run()` 驱动）；`sup.stop()` 停止驱动；适合需要“常驻 worker 失败自愈”的简单场景，不提供复杂策略树。

---

## 7. 每 Fiber 上下文与清理

### 示例 7.1 `fiber_local` / `FiberLocal`

```python
import greenthread as gt
import fiber_local

fl = fiber_local.FiberLocal("unset")
seen = []

def worker(name):
    fl.value = name
    fiber_local.set("tag", name + "-tag")
    gt.yield_()
    seen.append((name, fl.value, fiber_local.get("tag")))

gt.spawn(worker, "A")
gt.spawn(worker, "B")
gt.run()
print(sorted(seen))                       # [('A', 'A', 'A-tag'), ('B', 'B', 'B-tag')]
print(fl.value, fiber_local.get("tag", "none"))   # unset none
```

说明：

- `fiber.local_set/local_get/local_delete/local_clear` 把键值存放在当前 `Coroutine::fiber_locals` 字典中，GC 托管、随 Fiber 存活；主纤程中 `local_get(key, default)` 返回默认值。
- `fiber_local.FiberLocal(default)` 用 `id(self)` 生成唯一键，提供 `.get/.set/.reset/.value`；适合请求 ID、用户身份、事务对象等跨 `yield/await` 传递的上下文。
- 每个 GreenThread 启动时会捕获 `contextvars.copy_context()`，修改在子任务内隔离；需要在父子任务间共享可变状态时用显式参数/Channel，不要依赖上下文变量。

### 示例 7.2 `contextvars` 隔离

```python
import contextvars
import greenthread as gt

cv = contextvars.ContextVar("cv", default="root")
cv.set("parent")

def worker():
    cv.set("child")
    gt.sleep(0.001)
    return cv.get()

def main():
    t = gt.spawn(worker)
    gt.join(t)
    return t.result, cv.get()

print(gt.run_until_complete(main))        # ('child', 'parent')
```

说明：

- GreenThread 构造时复制当前 context；子任务内 `cv.set` 不影响父任务。需要把父任务的新值传给后续任务时，应在 `spawn` 前设置或显式传参。

### 示例 7.3 `fiber.defer` 与 `try/finally`

```python
import fiber

out = []

def f():
    fiber.defer(lambda: out.append("c1"))
    fiber.defer(lambda: out.append("c2"))
    yield 1
    return 2

ft = fiber.Fiber(f)
print("r1", ft.resume())
print("r2", ft.resume())
print("clean", out)                # ['c2', 'c1']：逆序执行

def g():
    fiber.defer(lambda: out.append("err"))
    yield 1
    raise ValueError("x")

gg = fiber.Fiber(g)
print("g1", gg.resume())
try:
    gg.resume()
except ValueError as e:
    print("caught", str(e))
print("clean2", out)               # ['c2', 'c1', 'err']
```

说明：

- `fiber.defer(callback)` 登记当前 Fiber 的清理回调；Fiber 正常返回、抛异常结束、或被 GC 回收时**逆序**执行（后登记先执行），回调异常静默丢弃。
- 生成器/Fiber 内的 `try/finally` 在正常结束、异常展开和 `close()`/GC 关闭时都会执行；需要“无论何种退出都释放资源”时优先 `try/finally`，`defer` 适合低层 Fiber 代码。
- 未恢复的栈式 Fiber 若仍持有挂起帧，被 GC 回收时也会执行清理；不要依赖 `defer` 做跨进程/跨线程副作用。

---

## 8. 协作 I/O 等待与阻塞桥接

### 示例 8.1 `wait_fd` / `wait_readable` / `wait_writable`

```python
import greenthread as gt
import socket

a, b = socket.socketpair()
a.setblocking(False)
b.setblocking(False)

def sender():
    gt.sleep(0.02)
    b.sendall(b"hi")

def main():
    try:
        gt.wait_readable(a.fileno(), 0.01)
        print("unexpected ready")
    except TimeoutError:
        print("io-timeout")

    t = gt.spawn(sender)
    print("readable", gt.wait_readable(a.fileno(), 1.0))
    print("recv", a.recv(16))
    gt.join(t)
    return True

print("io-main", gt.run_until_complete(main))
a.close()
b.close()
```

说明：

- `gt.wait_fd(fd, mask=1, timeout=None)`：`mask` 1=可读、2=可写、3=任一；返回就绪方向位（1/2），超时抛 `TimeoutError`；`wait_readable/wait_writable` 是对应便捷封装。
- 底层走 `fiber._io_wait` 注册 aio ReadyWatch，调度器空闲时直接驱动 aio poll 并在就绪时唤醒 Fiber；不阻塞 OS 线程，也不使用轮询。
- 只对可 poll 的非阻塞 fd/句柄使用；不要在等待期间关闭/复用 fd。需要跨线程等待时使用 `blocking`/`executor`。

### 示例 8.2 `blocking.run_delay` 与通用 Future 桥接

```python
import greenthread as gt
import blocking

def main():
    f = blocking.run_delay(20, 42)          # 原生阻塞 worker，20ms 后返回 42
    print("blocking", f.result(1.0))        # 42

    f1 = blocking.run_delay(20, 1)
    f2 = blocking.run_delay(20, 2)
    got = gt.wait_any_future(f1, f2, timeout=1.0)
    print("any", got is f1 or got is f2)
    print("both", f1.result(1.0) + f2.result(1.0))
    return True

gt.run_until_complete(main)
```

说明：

- `blocking.run_delay(ms, value)` 返回 `greenthread.Future`；worker 完成后通过完成队列 + `FiberEvent(WAKE)` 唤醒 pump Fiber（同时 `AioWake` 唤醒 asyncio 空闲 poll），无需轮询。
- `blocking.Task` 是对旧接口的兼容包装，提供 `.future()`/`__await__`；在 Fiber 内用 `result()/wait()`，在 asyncio 内直接 `await`（见 [839_blocking_native_await_smoke.pyl](/D:/RSocket/PyOnLua/tests/suite/839_blocking_native_await_smoke.pyl)）。
- 阻塞型第三方库调用（`time.sleep`、阻塞 I/O、CPU 重活）应走 `blocking`/`executor` 的 worker 线程，而不是在 VM 主线程直接阻塞，否则整个调度器停转。

---

## 9. `Executor` 与 `asyncio` 集成

> 更详细的 `executor` 说明（本线程同 VM / 跨线程独立 VM / FiberEvent 事件机制与排错）见 [executor 使用说明与示例](子模块/executor使用说明与示例.md)。

### 示例 9.1 `workers=0` 本线程执行

```python
import greenthread as gt
import executor

ex = executor.Executor(workers=0)

def double(x):
    return x * 2

def inner(n):
    gt.sleep(0.01)
    return n * 10

def main():
    f = ex.submit(double, 21)             # 在 GreenThread 内以本地 Fiber 协作执行
    print("first", f.result())            # 42
    f1 = ex.submit(inner, 1)
    f2 = ex.submit(inner, 2)
    print("two", f1.result(), f2.result())
    ex.shutdown()
    return True

gt.run_until_complete(main)
```

说明：

- `workers=0` 表示本线程执行：在 GreenThread 内提交时任务作为本地 Fiber 协作运行，任务体内可以 `gt.sleep`/`Future.wait`；不在 Fiber 内则内联同步执行。
- 任意可调用对象（lambda、闭包、绑定方法）都可用；结果统一返回 `greenthread.Future`，支持 `result(timeout)`、回调、`await`（在 GreenThread 场景）。
- `shutdown(wait=True)` 停止接收新任务；`with Executor(...)` 退出时自动 `shutdown(True)`。

### 示例 9.2 `workers>0` 常驻 worker 线程

假设同目录有可导入模块 `jobs.py`：

```python
# jobs.py
import time

def add(a, b):
    return a + b

def sleep_add(seconds, value):
    time.sleep(seconds)
    return value
```

主脚本：

```python
import executor
import jobs

with executor.Executor(workers=4, max_pending=16, slot_size=65536) as ex:
    fut = ex.submit(jobs.add, 1, 2)
    print("remote", fut.result(5.0))      # 3

    # 4 个阻塞任务并行在 4 个 worker 上执行
    fs = [ex.submit(jobs.sleep_add, 0.15, i) for i in range(4)]
    vals = [f.result(5.0) for f in fs]
    print("parallel", vals)               # [0, 1, 2, 3]
```

说明：

- `workers>0` 会创建 N 个常驻 worker OS 线程，每个线程持有独立 VM；任务函数必须是**可导入的模块级函数**（`__module__` + `__qualname__`，不能是 lambda/闭包/绑定方法/局部函数），参数与结果经 `serialize` v4 传输。
- 任务队列复用 `thread_shared.Queue` 槽环；`max_pending` 限制排队数，队列满时 `submit` 抛 `ExecutorBusy`；序列化后 payload 超过 `slot_size` 抛 `ValueError`（大块数据用 `thread_shared` 共享区传 id）。
- worker 内失败会包装为 `executor.RemoteTaskError`（含 `remote_type/remote_message/traceback/task_id`）；`shutdown(wait=True)` 等待在途任务完成，`with` 自动收尾。
- 在 GreenThread 内可以 `fut.result(timeout)` 协作等待；在 `async def` 内可以直接 `await fut` / `await asyncio.gather(...)`（见示例 9.3）。

### 示例 9.3 `asyncio` 中 `await` 执行器/阻塞 Future

```python
import asyncio
import executor
import jobs

ex = executor.Executor(workers=3, max_pending=16)

async def main():
    v = await ex.submit(jobs.add, 1, 2)
    vals = await asyncio.gather(
        ex.submit(jobs.sleep_add, 0.12, 1),
        ex.submit(jobs.sleep_add, 0.12, 2),
        ex.submit(jobs.sleep_add, 0.12, 3),
    )
    print("await", v, vals)
    return v, vals

print(asyncio.run(main()))
ex.shutdown(True)
```

说明：

- `greenthread.Future.__await__` 会创建 asyncio Future 并在完成时转发结果/异常；`executor`/`blocking` 注册完成源，事件循环每轮 drain 并在空闲时等待完成源，因此 `await fut`、`gather`、`wait_for` 都可用。
- `asyncio.wait_for(fut, timeout)` 超时只会取消 asyncio 侧等待，不会取消底层 worker 任务（`fut` 仍可在之后 `await` 取结果）；`asyncio.Task.cancel()` 同理只取消桥接任务。
- 注意：`Executor(workers=0)` 的本地任务需要 GreenThread 调度器驱动，**不要**在纯 `asyncio.run` 中用它来跨线程等待（事件循环不会运行 `greenthread` 调度器，会报 `Event loop is empty (deadlock...)`）；在 asyncio 场景使用 `workers>0`，或在 Fiber 调度器内使用 `workers=0`。

---

## 10. 调度控制、抢占、背压与确定性

### 示例 10.1 优先级、预算、截止时间与抢占

```python
import greenthread as gt

def cpu(name, n):
    s = 0
    for i in range(n):
        s += i
    return name

def main():
    t1 = gt.spawn(cpu, "low", 200000, priority=10)    # 数值越小优先级越高
    t2 = gt.spawn(cpu, "high", 200000, priority=0)
    t1.set_priority(5)
    gt.join(t1)
    gt.join(t2)
    return t1.result, t2.result

print("priority", gt.run_until_complete(main))   # ('low', 'high')

# 预算/截止时间超限会抛 TimeoutError（在 VM 安全点检查）
def bounded():
    def loop():
        s = 0
        for i in range(1000000):
            s += i
        return s
    t = gt.spawn(loop)
    t.set_budget(100)              # 小预算，故意触发超限
    return gt.join(t)

try:
    print("bounded", gt.run_until_complete(bounded))
except TimeoutError as e:
    print("bounded", str(e))
```

说明：

- `gt.spawn(..., priority=n)` 或 `GreenThread.set_priority(n)`：数值 0 最高、255 最低；调度器结合 `aging` 防止低优先级饥饿（`gt.set_aging(interval)` / `gt.get_aging()`）。
- `set_budget(ticks)` 设置指令预算（`ticks<=0` 关闭）；预算耗尽抛 `TimeoutError('fiber instruction budget exceeded')`。`set_deadline(seconds)` 设置相对启动时刻的截止时间（`<=0` 清除）；到期抛 `TimeoutError('fiber deadline exceeded')`。二者都在 VM 安全点检查。
- 抢占（quantum 到期）只是让出，不抛异常：`gt.set_switch_interval(n)` 设置 `spawn` 默认 quantum（默认 1000），低层 `fiber._enable_preempt(ft, ticks)` 可为单个 `fiber.Fiber` 开启抢占模式并设置 quantum。
- `gt.configure(seed=7, deterministic=True, trace=True, aging=8)`：确定性调度（同优先级按种子伪随机选择）、启用 trace、设置 aging 间隔；`gt.configure(max_fibers=..., max_ready=..., ...)` 设置全局限值。

### 示例 10.2 背压与容量限制

```python
import greenthread as gt

gt.configure(max_fibers=1, max_ready=4)

def hold():
    gt.yield_()

t = gt.spawn(hold)
try:
    gt.spawn(hold)
    print("cap", "FAIL")
except gt.CapacityError as e:
    print("cap", str(e))              # max_fibers reached

gt.run()
print("limits", gt.limits()["max_fibers"], gt.limits()["max_ready"])
```

说明：

- `gt.configure` 支持的限值：`max_fibers`、`max_ready`、`max_mailbox`、`max_pending_events`、`max_value_stack`、`max_frame_stack`、`max_c_stack`、`max_group_concurrency`、`max_native_queue`；`limits()` 返回当前字典。
- 超过 `max_fibers`/`max_ready`/`max_group_concurrency` 时 `spawn`/`FiberGroup.spawn` 抛 `CapacityError`；`max_pending_events` 限制外部事件队列容量；`max_native_queue` 限制阻塞任务队列。
- 低层可用 `fiber._set_limit(name, value)`、`fiber._limits_all()`；这些是原生限值的直接入口。

---

## 11. 观测、诊断与调试

### 示例 11.1 `stats` / `trace` / `wait_graph` / `dump_stacks`

```python
import greenthread as gt

def worker(i):
    gt.sleep(0.02)
    return i

def monitor():
    gt.sleep(0.005)
    print("stacks", gt.format_stacks())      # 各 Fiber 状态、等待类型/令牌、帧列表
    print("wait-graph", gt.wait_graph()["cycle"])
    return True

def main():
    gt.configure(trace=True, deterministic=True, seed=7)
    gt.clear_trace()
    ts = [gt.spawn(worker, i) for i in range(3)]
    m = gt.spawn(monitor)
    gt.join(m)
    gt.wait_all(ts)
    print("stats", gt.stats()["total"], gt.stats()["completed"])
    print("trace", len(gt.trace(10)))        # (seq, fiber_id, event, arg) 最近 10 条
    print("deadlock", gt.diagnose_deadlock()["count"])
    return True

gt.run_until_complete(main)
```

说明：

- `gt.stats()` 返回累计创建/就绪/等待/完成/失败/抢占/切换/超时/定时器/trace 事件/死锁等计数；`gt.all()` 返回尚未完成的线程。
- `gt.trace(limit=0)` 返回调度 trace 事件列表，事件码 1..10 分别对应 RUN/PREEMPT/YIELD/WAIT/DONE/FAIL/TIMEOUT/SPAWN/CANCEL/DEADLOCK；需先 `gt.configure(trace=True)`；`gt.clear_trace()` 清空。
- `gt.wait_graph()` 返回等待图（`cycle`/`cycle_path`/`graph`）；`gt.diagnose_deadlock()` 额外返回死锁计数与信息；调度器检测到环时 `run()` 抛 `RuntimeError('deadlock detected: ...')`。
- `gt.dump_stacks()`/`gt.format_stacks()` 给出每个存活线程的 `fiber_id`、generation、state、priority、运行/抢占次数、等待类型/令牌和 `(函数名, 行号)` 帧；`gt.wait_state(t)` 返回当前等待节点的 `(type, token, pending, completed, result_kind, a, b)`。
- `fiber._fiber_frames(ft)` 直接取指定 Fiber 的帧列表；`fiber._sched_fiber_info(ft)` 返回 `fiber_id/generation/state/priority/run_count/preempt_count/ready_since/wait_token`；可用于调试器、异步调用栈展示。

### 示例 11.2 低层等待队列与事件桥接

```python
import fiber

def worker(q):
    return fiber._wq_wait(q)       # 在 Fiber 内挂起，等待唤醒值

def waker(q):
    fiber._wq_wake(q, 1, "wake-value")
    return "woke"

q = fiber._wq_new()                # 普通等待队列
co = fiber.Fiber(worker, q)
co2 = fiber.Fiber(waker, q)
# 低层调度：登记到 ready 表后由 _sched_run 驱动
fiber._sched_add(co, 1000)
fiber._sched_add(co2, 1000)
fiber._sched_run()
print("low-level", fiber._sched_state(co)[1])   # wake-value
```

说明：

- `fiber._wq_new([external])` 创建等待队列；`_wq_wait(q[, timeout])` 挂起当前 GreenThread，`_wq_wake(q, count, value)`/`_wq_wake_all(q, value)` 唤醒等待者并传递 value；`_wq_waiting(q)`/`_wq_count()` 观测。
- 等待队列没有独立于等待者的状态（无等待者时的 wake 会丢失），因此 waker 必须在等待者挂起之后运行；上面的例子通过调度顺序保证这一点。
- `external=True` 的队列可被跨线程事件唤醒：`fiber._wq_wait_event(q)` 配合 `_wq_set_active(q, True/False)` 表示在途工作，调度器不会误判死锁；这是 `executor`/`blocking` pump Fiber 的底层机制。
- 跨线程事件通道：`fiber._event_handle(fiber)` 取 `(fiber_id, generation)`，`fiber._event_post(id, gen, type[, a[, b[, wait_token]]])` 投递事件，`_event_dispatch()` 派发，`_event_pending()`/`_mailbox_pop(ft)`/`_pending_flags(ft)` 观测；一般脚本不需要直接使用，除非实现新的原生桥接模块。

---

## 12. 生命周期、优雅停机与边界

### 示例 12.1 清理与 VM 状态

```python
import fiber
import greenthread as gt

log = []

def task():
    fiber.defer(lambda: log.append("cleanup"))
    try:
        gt.sleep(0.01)
        return "ok"
    finally:
        log.append("finally")

print("state", fiber.vm_state())       # Running
print("task", gt.run_until_complete(task))
print("log", log)                      # ['finally', 'cleanup']
```

说明：

- `fiber.vm_state()` 返回 VM 停机状态：`Running`/`Stopping`/`Cancelling`/`Draining`/`Destroying`/`Stopped`；用于长循环/后台任务检查是否应提前退出。
- `try/finally` 先于 `defer` 回调执行；Fiber 异常结束、正常返回、被取消、被 GC 回收都会触发清理。
- 需要协作取消时结合 `CancellationToken`/`GreenThread.cancel(reason)`；取消会让等待中的任务以 `RuntimeError` 退出，任务应在 `try/except` 或 `finally` 中释放资源。

### 示例 12.2 必须遵守的边界（反例）

```python
import fiber
import greenthread as gt

# 1) 主纤程不能 yield
try:
    fiber.yield_(1)
except RuntimeError as e:
    print("main-yield", str(e))

# 2) 原生回调边界内不能切出
class A:
    def __repr__(self):
        fiber.yield_("x")
        return "A"

def body():
    return repr([A()])

f = fiber.Fiber(body)
try:
    f.resume()
except RuntimeError as e:
    print("native-boundary", str(e))

# 3) 栈式生成器不能被调度器调度
def gen():
    yield 1

try:
    fiber._sched_add(gen(), 100)
except RuntimeError as e:
    print("stackless-sched", str(e))

# 4) 非 Fiber 上下文不能使用协作等待
def wait_here():
    gt.sleep(0.01)

try:
    wait_here()
except RuntimeError as e:
    print("outside-green", str(e))
```

说明（当前框架不支持的用法/约束）：

- `fiber.yield_`/`suspend` 只能在非 main 的栈式 Fiber 内使用；主纤程和普通生成器（stackless）不能直接作为调度目标。
- 不能在原生→脚本回调边界内切出（`cannot yield across a native call boundary`）：`sorted(key=...)`、`__repr__`、`__eq__`、`__hash__` 等回调禁止 `yield_`/`sleep(>0)`/`wait_fd`；`NoSwitchGuard` 范围内禁止切换。
- `Fiber`/`GreenThread` 不可序列化；不支持跨 OS 线程共享 VM；外部原生插件 ABI 默认不允许在 native 侧切换；阻塞调用必须显式走 `blocking`/`executor` worker，不做自动让出。
- `Fiber` 目标必须是 Python 函数；`gt.spawn` 只接受位置参数和 `priority` 关键字。
- `Future.wait()`/`WaitSet.wait()`/`GreenThread.join()`/`FiberGroup.join()` 等协作等待必须在 GreenThread 内调用（顶层可用 `gt.run_until_complete` 包一层）；`gt.run()` 只能在主执行上下文调用。
- `asyncio.run` 中不要使用 `Executor(workers=0)` 等待本地任务（没有 GreenThread 调度器驱动，会死锁）；asyncio 场景用 `workers>0` 或 `blocking`。
- 在 `yield`/`sleep` 持有期间不要持有 `threading.Lock`/`std::mutex` 等 OS 阻塞锁；纤程间互斥使用 `FiberMutex` 等协作原语。
- C/C++ 的 `thread_local`、`errno`、Windows `GetLastError()` 等属于 OS 线程状态，不随 Fiber 隔离/虚拟化；Fiber 切换不会为它们逐 Fiber 保存恢复。依赖这些状态的第三方库不要在调用中途 `yield`/`await`，需要隔离时放到 `blocking`/`executor` 的 worker 线程。

---

## 12.5 快捷语法糖 `spawn fn(...)` 与高阶结构化并发

PyOnLua 提供编译器软关键字 `spawn call_expr`（即时求值实参，简单易用）以及 `greenthread` 高阶原语（`TaskGroup`、`pmap`、`gather`、`race`、`@gt.main`、`with gt.timeout(...)`），详见 [纤程语法糖设计与使用文档](纤程_语法糖_设计及使用文档.md)：

```python
import greenthread as gt

def fetch(x, scale=1):
    gt.sleep(0.01)
    return x * scale

# 1) 快捷 spawn 语法糖（即时求值实参，适合简短脚本或紧跟 gather/join）
tasks = [spawn fetch(i, scale=10) for i in range(4)]
print([gt.join(t) for t in tasks])

# 2) 高并发业务推荐：使用 TaskGroup / pmap / gather 管住生命周期
with gt.TaskGroup(limit=10, timeout=5.0) as g:
    res = gt.pmap(lambda i: fetch(i, scale=2), range(20), concurrency=5)
```

> [!WARNING]
> **`spawn` 没有严格的生命周期管理**：`spawn fn(...)` 派生的是脱离 `TaskGroup` 的裸纤程，数量较小时问题不大。在请求级高并发业务中用多了容易导致**孤儿任务泄漏、超时/失败漏取消、未观测异常**，不严谨。高并发业务应使用 `with gt.TaskGroup(...)` / `gt.pmap` / `gt.gather` / `gt.race` 管住生命周期。

---

## 13. 场景速查

| 场景 | 推荐写法 |
| --- | --- |
| 把一个回调/递归/状态机写成顺序代码 | `fiber.Fiber` + `resume/yield_`（注意脚本回调边界） |
| 流式产出/委托 | 生成器 `yield`/`yield from` |
| 异步网络/事件循环 | `asyncio` + `await`（可桥接 `Future`/`executor`/`blocking`） |
| 并发任务、定时、超时 | `gt.spawn` / `spawn fn(...)` + `gt.sleep`/`gt.delay`/`WaitSet` |
| 高并发批量任务/生命周期管理 | `with gt.TaskGroup(limit=..., timeout=...)`、`gt.pmap`、`gt.gather`、`gt.race`（参见 [纤程语法糖文档](纤程_语法糖_设计及使用文档.md)） |
| 生产者-消费者 | `gt.Channel` |
| 纤程间互斥/限流/通知 | `FiberMutex`/`FiberSemaphore`/`FiberEvent`/`FiberCondition`/`FiberBarrier` |
| 任务组失败收口 | `FiberGroup`/`TaskGroup`、`CancellationToken` |
| 常驻任务失败重启 | `Supervisor` |
| 请求级上下文 | `fiber_local`/`FiberLocal`、`contextvars` |
| 资源释放 | `try/finally` + `fiber.defer`（逆序） |
| 等待 fd 就绪 | `gt.wait_fd/wait_readable/wait_writable` |
| 阻塞库/CPU 重活 | `blocking`/`executor`（asyncio 中用 `workers>0`） |
| 公平调度/防饿死 | `priority` + `aging` + `budget`/`deadline` |
| 背压 | `gt.configure(max_fibers/max_ready/...)` + `CapacityError` |
| 死锁/卡顿排查 | `gt.dump_stacks()/format_stacks()/wait_graph()/diagnose_deadlock()`、`gt.trace()` |

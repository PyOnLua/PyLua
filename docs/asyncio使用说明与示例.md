# asyncio 使用说明与示例

本文面向使用 `asyncio` 模块的脚本作者，详细介绍 PyOnLua 的异步处理架构（无栈协程 → 事件循环 → 原生 aio 后端 → 跨模块事件源）、常用 API、完整示例、取消/超时/异常语义，以及与 CPython `asyncio` 的差异和限制。

适用实现：`fiber` 分支，`stdlib/asyncio.pyl`、`src/core/aio.cpp`、`src/runtime/rt_async_match.cpp`。相关文档：[使用说明](使用说明.md)、[多线程使用说明与示例](多线程使用说明与示例.md)、[executor使用说明与示例](executor使用说明与示例.md)、[Fiber_用户态纤程_使用示例](Fiber_用户态纤程_使用示例.md)、[ABI-v6异步扩展计划](ABI-v6异步扩展计划.md)。

> 一句话理解：
>
> - PyOnLua 的 `async def` 是**无栈协程**（编译为生成器状态机），`await` 就是让出点；`Task` 是协程驱动器，`_EventLoop` 是纯调度器。
> - 事件循环基于**每 VM 的原生 aio 底座**：Windows = IOCP + WSAPoll 就绪线程，Linux/Android = epoll，macOS/BSD = kqueue，其余 POSIX = select 后备；支持异步 TCP socket、外部 fd 就绪回调、跨线程唤醒/投递（`aio_wake`/`aio_post`）、`threads`/`executor`/`blocking` 完成源。
> - 事件循环是**单线程协作**的：不要在 `async def` 中调用阻塞的 `time.sleep`、阻塞 socket、`threads.recv/join` 或 `thread_shared` 阻塞锁；跨线程/阻塞任务用异步 socket、`threads.arecv/ajoin`、`executor`/`blocking` Future 或 `aio_post`。

---

## 0. 速查与选择

| 需求 | 推荐方式 | 说明 |
| --- | --- | --- |
| 单线程异步网络/定时/并发任务 | `asyncio` | 无栈协程 + 事件循环；单线程协作 |
| 同线程可任意深度挂起（栈式协程/纤程） | `fiber` / `greenthread` | 独立 C 栈；与 `asyncio` 不同模型 |
| 把阻塞/CPU 任务放其他线程 | `executor` / `blocking` / `threads` | `await` 其 Future，或 `await threads.arecv/ajoin` |
| 跨 VM 线程通信 | `threads` + `channel`；`thread_shared` | 见 [多线程使用说明与示例](多线程使用说明与示例.md) |
| 异步 TCP 客户端/服务端 | `open_connection`/`start_server`/`sock_*`/`open_stream` | 仅 TCP/IPv4；服务端默认仅 127.0.0.1 环回 |
| 等待外部 fd（如数据库 socket）可读/可写 | `loop.add_reader/add_writer` | 只登记就绪，不读不写不关闭 |
| 插件/原生线程向事件循环投递回调 | ABI `aio_post` + `aio_wake`（或 `aio_watch_cb`） | 普通脚本用 `threads`/`executor` 即可 |

---

## 1. 异步处理架构

### 1.1 分层总览

```text
┌─────────────────────────────────────────────────────────────────────────┐
│ 语言层：async def / await / async with / async for / async generator    │
│   async def 编译为生成器状态机（无独立 C 栈）                              │
│   await X  → 挂起当前协程，把 X（awaitable/Future）交给 Task 驱动          │
│   async with → __aenter__/__aexit__；async for → __aiter__/__anext__     │
└───────────────────────────────┬─────────────────────────────────────────┘
                                │ Task.__step / __wakeup (send/throw)
┌───────────────────────────────▼─────────────────────────────────────────┐
│ 调度层：stdlib/asyncio.pyl                                               │
│   Handle（回调 + contextvars 快照）                                      │
│   Future（loop-attached；回调经 loop.call_soon 派发）                     │
│   Task（协程驱动器；__step/__wakeup；取消 _fut_waiter/_must_cancel）      │
│   _EventLoop（_ready FIFO + _scheduled 定时器最小堆 + 异常处理器）         │
│   Event/Lock/Semaphore/Condition/Queue（单线程协作原语）                  │
│   异步 socket API：open_connection/start_server/sock_*/open_stream       │
└───────────────────────────────┬─────────────────────────────────────────┘
                                │ 每轮 _run_once：drain → timer → ready / poll
┌───────────────────────────────▼─────────────────────────────────────────┐
│ 原生 aio 底座：src/core/aio.cpp（每 VM 一个 AioState，懒创建）            │
│   平台后端：Win=IOCP(+WSAPoll 就绪线程) / Linux=epoll / BSD=kqueue /     │
│            其余 POSIX=select 后备                                        │
│   pending watcher（connect/recv/send/accept）→ 完成事件                   │
│   ready 登记（add_reader/writer、aio_watch/aio_watch_cb）→ 就绪事件 3/4   │
│   事件队列 events + 就绪回调队列 fires                                     │
│   AioWake：跨线程唤醒/投递（IOCP wake_ov / POSIX self-pipe）              │
└───────────────────────────────┬─────────────────────────────────────────┘
                                │ 跨线程/跨模块事件源
┌───────────────────────────────▼─────────────────────────────────────────┐
│ threads._drain/_waiting（arecv/ajoin）                                   │
│ greenthread.Future 完成源（executor/blocking 的 Future await）            │
│ 插件 aio_post 队列（__aio_drain_posts）                                   │
│ 外部 fd 就绪登记（add_reader/add_writer）                                 │
└─────────────────────────────────────────────────────────────────────────┘
```

核心特点：

- **每个 VM 一个事件循环、一个 aio 底座**；每个 OS 线程/VM 内单线程执行，没有 GIL，也没有跨线程共享 Python 对象。
- **无栈协程**：`async def` 编译为生成器（帧即状态机），`await` 只能出现在 `async def` / 异步生成器内；挂起发生在 `await` 点，不是任意调用深度（任意深度挂起请用 `fiber.Fiber`/`greenthread`）。
- **事件循环是纯调度器**：不创建每定时器线程；定时器是 `heapq` 最小堆；I/O 就绪由原生 poll 统一等待；空闲时阻塞在 poll 上，跨线程事件可提前唤醒。
- **跨模块完成源统一收割**：`threads` 的 `arecv/ajoin`、`greenthread.Future`（executor/blocking）、插件 `aio_post` 都在 `_run_once` 顶部 drain；空闲 poll 时把它们的等待状态纳入阻塞条件。

### 1.2 协程模型：无栈协程 vs Fiber

| 维度 | `async def`（无栈协程） | `fiber.Fiber` / `GreenThread`（栈式纤程） |
| --- | --- | --- |
| 实现 | 编译为生成器状态机；`await` = `yield` | 独立 C 栈；上下文切换 |
| 挂起能力 | 只能在 `await` 点挂起 | 可在任意脚本调用深度 `yield_`/`sleep` |
| 调度器 | `asyncio._EventLoop`（Task 驱动） | `greenthread`/`fiber` 调度器 |
| 与生成器关系 | 普通生成器/`async` 协程共用恢复机制；async 生成器有 `__aiter__/__anext__/asend/athrow/aclose` | 栈式 Fiber 不能作为生成器被 `send` |
| 典型用途 | 异步网络/定时、结构化并发 | 需要任意深度挂起、自定义调度/同步原语 |

异步生成器与语法支持：

- `async with`：`__aenter__` / `__aexit__`（支持异常传播/抑制、`break`/`return` 触发的内联退出）。
- `async for`：`__aiter__` / `__anext__` / `StopAsyncIteration`；支持 `break`/`else`/嵌套、体内 `try/except` 与 `await`。
- 异步生成器：`async def` 内 `yield`；支持 `__aiter__`、`__anext__`、`asend`、`athrow`、`aclose`，以及异步推导式（`[x async for x in agen()]`、`{...}`、`(...)`）。
- `await` 的对象必须是可等待对象（协程、`asyncio.Future`、实现 `__await__` 的对象，如 `greenthread.Future`）；如果协程 `yield` 出的不是 `Future`，Task 会以 `RuntimeError('coroutine yielded non-Future: ...')` 失败。

### 1.3 事件循环 `_run_once` 的一轮

`_EventLoop._run_once()` 是事件循环的核心，每轮按固定顺序推进：

1. **跨模块完成源 drain（非阻塞）**：
   - `__aio_drain_posts()`：执行插件/跨线程 `aio_post` 排队的回调（在事件循环线程）；
   - `_threads_drain()`：收割 `threads.arecv/ajoin` 已就绪的 channel 消息/线程结果，完成对应 asyncio Future；
   - `_fiber_future_drain()`：收割 `greenthread.Future` 完成源（`executor`/`blocking` 的 Future 等）。
2. **定时器到期**：把 `_scheduled` 最小堆中 `when <= now` 的 Handle 弹出放入 `_ready`（取消的 Handle 惰性跳过），并记录最近未到期时刻 `nearest`。
3. **压缩 ready 队列**：`_ready` 用 list + 读游标 `_ri` 避免 `pop(0)` 搬移；已消费前缀过半时压缩。
4. **无就绪回调时进入空转等待**：
   - 计算 `timeout_ms`：有 `nearest` 则到最近定时器（向上取整毫秒），否则 `-1` 无限等待；
   - 若 `__aio_pending() > 0`（有在途 aio socket 操作或就绪登记），或 `threads` 有挂起等待，或 Fiber Future 源有等待：调用 `__aio_poll_take(timeout_ms)` 阻塞在原生 poll 上；返回的事件经 `_aio_dispatch` 注入 Future/回调队列；跨线程 `aio_wake`/`aio_post`/`threads` 完成会提前唤醒；
   - 否则先做一次非阻塞 `__aio_poll_take(0)`（POSIX 同步快路径，捕获已就绪事件）；
   - 若只有定时器：`__aio_poll_take(timeout_ms)`（纯定时等待也走 poll，这样跨线程 `aio_post/aio_wake` 能提前唤醒，而不是死睡）；
   - 若既无 ready、无 timer、无在途 aio、无挂起等待源：抛 `RuntimeError('Event loop is empty (deadlock: no ready/timer callbacks)')`。
5. **有就绪回调**：取 `_ready[_ri]` 执行 `Handle._run()`（切换回 Handle 创建时捕获的 `contextvars` 上下文）；回调抛出的 `BaseException` 被捕获并交给 `loop.call_exception_handler(...)`，默认打印到 stderr，循环继续。

```text
_run_once()
  ├─ __aio_drain_posts()        # 插件/跨线程 aio_post
  ├─ threads._drain()           # arecv/ajoin 完成
  ├─ _fiber_future_drain()      # executor/blocking/greenthread Future 完成
  ├─ move due timers → ready
  ├─ ready 非空? ──是──► 执行一个 Handle（异常 → exception handler）
  │                └─否──► __aio_pending / threads waiting / fiber waiting?
  │                          ├─是 → __aio_poll_take(timeout) → _aio_dispatch → return
  │                          └─否 → __aio_poll_take(0) 快路径
  │                                  ├─有事件 → dispatch → return
  │                                  ├─有 timer → poll(timeout) → return
  │                                  └─否则 → RuntimeError('Event loop is empty ...')
  └─ 下一轮
```

### 1.4 `Future` / `Task` 驱动机制

**`Future`（loop-attached）**：

- 状态：PENDING → 完成（`set_result`）或失败（`set_exception`）或取消（`cancel`）；重复完成抛 `RuntimeError('future already done')`。
- `result()` / `exception()` 未完成时抛 `RuntimeError('future not done')`；取消后 `result()` 抛 `CancelledError`。
- 完成回调：`add_done_callback(fn, *, context=None)`；回调**不立即执行**，而是通过 `loop.call_soon` 排队（若 Future 已完成也走 `call_soon`）；每个回调带 `contextvars` 快照。
- `__await__`：`yield self` 把自身交给 Task；恢复时返回 `self.result()`（异常在此抛出）。

**`Task`（Future 子类，协程驱动器）**：

- 构造时捕获当前 `contextvars` 上下文，并把 `__step(None)` 通过 `call_soon` 排入 ready 队列（任务在下一轮开始执行）；同时登记到 `loop._tasks` 集合，便于 `asyncio.run` 收尾取消。
- `__step(v)`：切到任务上下文 → `coro.send(v)`（或 `coro.throw(CancelledError())` 若 `_must_cancel`）：
  - 抛 `StopIteration` → 协程 `return` 值作为任务结果 `set_result`；
  - 抛其他异常 → `_settle(e)` → `set_exception(e)`（若为 `CancelledError` 置 `_cancelled=True`）；
  - 正常返回 `r`：若协程仍存活，`r` 必须是 `Future`；挂上 `add_done_callback(self.__wakeup)` 并记录 `_fut_waiter = r`（`_must_cancel` 竞态时立即 `r.cancel()`）；若协程已结束，`r` 是 return 值。
- `__wakeup(fut)`：等待的 Future 完成时被回调；若 `_must_cancel` 则以 `CancelledError` 作为注入异常，否则取 `fut.exception()`；有异常则 `coro.throw(e)`，否则 `coro.send(fut.result())`，再走 `_post` 三态（继续挂新 Future / 结束 / 异常）。
- `cancel()`：已结束返回 `False`；有 `_fut_waiter` 时尝试取消它，否则置 `_must_cancel=True`；取消会在挂起点以 `CancelledError` 注入，任务可 `try/except` 清理后继续或退出。
- 回调异常不会逃出事件循环：Handle 执行异常统一交给 exception handler；Task 自身异常保存在 Task 中，在 `await`/`result()`/`gather`/`run` 时暴露。

### 1.5 原生 aio 后端（`src/core/aio.cpp`）

**每 VM 状态（`AioState`，懒创建）**：

- `pending`：`token -> Watcher*`，挂起中的 connect/recv/send/accept 操作；每个操作有 token，完成时产生 `AioEvent{token, status, payload}`。
- `events`：待脚本消费的完成/就绪事件队列（status：`0=ok`、`1=eof`、`2=err`、`3=读就绪`、`4=写就绪`）。
- POSIX：`fds: fd -> FdEntry`，包含操作 watcher（`rd`/`wr`）与就绪登记（`rdy`），共享 poller 兴趣位；`pollfd`（epoll/kqueue fd）或 select 后备。
- Windows：`iocp`（CreateIoCompletionPort）、`pending`、`ready: fd -> vector<ReadyWatch>`（WSAPoll 就绪表）、`ready_thread`（独立就绪轮询线程，把 WSAPoll 命中经 PQCS 投递到 IOCP，事件循环线程只阻塞在 GQCS 上，不再固定 2ms 分片）；`wake_ov`/`ready_ov` 哨兵。
- `fires`：`aio_watch_cb` 就绪回调待执行队列（poll 内产生，`pyl_aio_poll_take` 内执行）。
- `wake`（`AioWake`）：跨线程唤醒/投递端点，独立引用计数 + `closed` 标志 + `posts` 队列。

**平台后端**：

| 平台 | 后端 | 说明 |
| --- | --- | --- |
| Windows | IOCP + WSAPoll 就绪线程 | socket 非阻塞 + ConnectEx/AcceptEx/WSARecv/WSASend 重叠 I/O；就绪登记（`add_reader/writer`、`aio_watch`）由独立线程 `WSAPoll` 轮询并经 PQCS 投递 `ready_ov`；**仅支持 socket**，非 socket 在注册期返回失败；就绪线程起不来时退回 2ms 分片探测 |
| Linux / Android | epoll | `epoll_create1` + `epoll_wait`；非阻塞 socket；就绪型操作在 poll 后执行一次 syscall 转完成；就绪登记与操作 watcher 共享 `fd` 兴趣集 |
| macOS / BSD | kqueue | `kqueue` + `kevent`（`EVFILT_READ`/`EVFILT_WRITE`）；同上 |
| 其他 POSIX | select 后备 | `fd_set` 位图，受 `FD_SETSIZE` 限制；越界 fd 注册失败/报错 |

**非阻塞 socket 操作**：

- `__net_socket/listen/connect/recv/send/accept/close/port` → `pyl_aio_*`；socket 创建时即设为非阻塞。
- 服务端 `start_server(port=0)` 只绑定 `INADDR_LOOPBACK`（127.0.0.1，安全默认），返回 `(listener_fd, actual_port)`；只支持 IPv4 TCP。
- 客户端 `open_connection(host, port)`：host 先 `inet_pton(AF_INET)`，失败则同步 `getaddrinfo(AF_INET)`（**DNS 解析可能阻塞事件循环**）；返回裸 fd（int），不是 StreamReader/Writer。
- `sock_recv(fd, maxlen=65536)` 返回 bytes，EOF 返回 `b''`；`sock_sendall(fd, data)` 发完才完成（str 按 UTF-8 原样发；Windows 重叠全量 / POSIX 残余 watch 推进）；`sock_close(fd)` 关闭并取消该 fd 挂起操作（挂起等待方得到错误完成）。
- 取消补偿：`sock_recv` 等待方被取消时，原生完成包若已带走数据/EOF，脚本按 fd 暂存到 `_RECV_LEFT`/`_RECV_EOF`，下一次 `sock_recv` 先消费，避免“取消一次读吃掉后续字节”。

**跨线程唤醒与投递（`AioWake`）**：

- `pyl_aio_warm(vm)`：**仅 owner（VM）线程**调用，懒初始化 aio 底座并返回 `AioWake*` 句柄（幂等）；跨线程使用前调用 `pyl_aio_wake_ref` 增加引用，线程退出/对象释放时 `pyl_aio_wake_unref`。
- `pyl_aio_wake(handle)`：**任意线程**调用，向目标 VM 的事件循环投递一次唤醒（Windows `PostQueuedCompletionStatus(wake_ov)`；POSIX 写 self-pipe `wake_wfd`），使阻塞中的 poll 提前返回。
- `pyl_aio_post(handle, owner, fn, user, payload, flags)`：**任意线程**把回调排入 `AioWake.posts` 并唤醒循环；事件循环线程在每轮 `_run_once` 顶部通过 `__aio_drain_posts` → `pyl_aio_drain_posts` 逐条执行回调（保护式调用，异常恢复 VM 上下文后抛出）；GC 通过 `pyl_aio_mark_posts` 枚举 posts 保持 payload 根；`pyl_aio_release_owner` 按 owner 丢弃排队回调。
- 生命周期：`vm_destroy` 调用 `pyl_aio_destroy`：先在锁内置 `wake->closed=true`（之后任意线程的 `wake/post` 安全返回失败，不触碰即将释放的 IOCP/FD），再 unref wake、停止 Windows 就绪线程、取消/等待在途 IOCP 完成包、关闭 pollfd/self-pipe；之后 `gc_free_all` 里插件 free 再跑。

**就绪登记（外部 fd / 插件）**：

- `pyl_aio_watch(owner, fd, mask, token, flags)` / `pyl_aio_watch_cb(..., fn, user)`：**仅 owner 线程**调用；`mask` 为 `PYL_AIO_READ(1)` / `PYL_AIO_WRITE(2)`；flags：`PYL_AIO_ONESHOT(1)` 触发一次自动摘除，`PYL_AIO_LEVEL(2)` 保持登记。
- 无回调登记默认 **one-shot**（事件进脚本事件队列，避免插件无消费者时空转）；`add_reader/add_writer` 显式传 LEVEL 保持电平触发语义。
- 有回调登记默认 **LEVEL**，就绪时回调在循环线程执行（token 经 `arg(0)` 传入），回调内需自行消费/unwatch。
- `owner` 为插件对象 `self` 时，插件对象被 GC 回收会触发 `pyl_aio_release_owner` 自动摘除其登记、丢弃其 `fires`/`posts`（不调用插件代码）；脚本 `add_reader` 的 `owner=NULL`。
- 同一 fd 可同时登记多个 `(mask, token)` 与多个操作 watcher；同一 token 单次 poll 至多产生一个事件/回调。
- `add_reader/add_writer` 回调通过 `loop.call_soon` 入队（不是 poll 内就地重入），与 CPython 语义一致；`remove_reader/remove_writer` 返回是否摘除成功；fd 关闭后的陈旧登记在 poll 错误路径被摘除/报错，不崩循环。

**与 Fiber 调度器共享底座**：`greenthread.wait_fd`/`fiber._io_wait` 在 GreenThread 调度器空闲时直接调用 `pyl_aio_poll_events` 消费 Fiber 专属 token 事件（保留其他事件）；asyncio 事件循环使用 `__aio_poll_take`。同一个 VM 线程内二者不应同时驱动（同一 OS 线程只能运行一个循环/调度器）。

### 1.6 跨模块异步集成

- **`threads.arecv/ajoin`**：`threads` 模块在 `asyncio` 上挂 `_threads_drain/_waiting`；`_run_once` 顶部调用 `_drain` 收割已就绪的 channel 消息/线程结果，空闲 poll 时 `_threads_waiting()` 为真会把 poll 纳入阻塞条件；子线程 send/结束/关闭 channel 时通过 `pyl_aio_wake` 唤醒 poll。详见 [多线程使用说明与示例](多线程使用说明与示例.md)。
- **`greenthread.Future`（executor/blocking）**：`greenthread.Future.__await__` 创建 asyncio Future 并注册完成回调；`greenthread.register_future_source(key, drain, waiting)` 注册完成源，`asyncio._fiber_future_drain/_waiting` 在 `_run_once` 中调用；executor/blocking worker 完成时 `pyl_aio_wake` 唤醒 poll。`asyncio.wait_for` 超时只取消桥接 Future，不会取消底层 worker 任务。
- **插件/原生事件桥**：ABI v6 起提供 `aio_watch/aio_watch_cb/aio_unwatch/aio_warm/aio_wake/aio_wake_ref/aio_wake_unref/aio_post/aio_running`（当前 ABI 更高版本保持兼容）；插件可在任意线程 `aio_post` 回调到循环线程，或用 `aio_watch(_cb)` 登记 fd 就绪；详见 [插件开发](插件开发.md) 与 [ABI-v6异步扩展计划](ABI-v6异步扩展计划.md)。

---

## 2. API 速查

### 2.1 入口与事件循环

```python
import asyncio

asyncio.run(coro)                 # 新建事件循环运行协程直到完成；收尾取消残余任务/定时器
loop = asyncio.get_running_loop() # 当前运行中的循环；不在循环中抛 RuntimeError
loop = asyncio.get_event_loop()   # 当前循环；没有则新建（CPython 3.12 已弃用该自动创建行为）
loop = asyncio.new_event_loop()   # 新建独立循环（通常用 asyncio.run 即可）
t = asyncio.create_task(coro, name=None, context=None)  # 在当前/已有循环上创建 Task
t = asyncio.ensure_future(aw)     # Future 原样返回；可等待对象包装为 Task
```

| `_EventLoop` 方法 | 说明 |
| --- | --- |
| `call_soon(callback, *args, context=None)` | 排入下一轮 ready 队列，返回可 `cancel()` 的 `Handle`；捕获 contextvars 快照 |
| `call_later(delay, callback, *args, context=None)` | 延迟 `delay` 秒（相对 `loop.time()`）执行，返回 `Handle` |
| `call_at(when, callback, *args, context=None)` | 绝对时间 `when`（epoch 秒，`loop.time()` 口径）执行 |
| `create_future()` | 创建绑定本循环的 `asyncio.Future` |
| `add_reader(fd, callback, *args)` / `add_writer(fd, callback, *args)` | 登记外部 fd 可读/可写就绪（电平触发）；回调经 `call_soon` 入队；失败抛 `OSError` |
| `remove_reader(fd)` / `remove_writer(fd)` | 摘除登记，返回 `True/False` |
| `run_forever()` | 循环运行直到 `stop()`；不能在已运行的循环中调用 |
| `run_until_complete(aw)` | 运行直到 `aw` 完成并返回结果；一般用 `asyncio.run` 代替 |
| `stop()` | 请求停止循环（当前回调结束后退出） |
| `is_running()` | 是否正在运行 |
| `time()` | `time.time()`（wall clock 秒） |
| `set_exception_handler(handler)` / `get_exception_handler()` | 自定义回调异常处理器 `handler(loop, context)`；`None` 用默认 |
| `default_exception_handler(context)` / `call_exception_handler(context)` | 默认打印到 stderr；自定义处理器抛错时回退默认 |

`asyncio.run(coro)` 的收尾（`finally`）：

- 取消 `loop._tasks` 中所有未完成 Task；
- 取消并清空 `_scheduled` 定时器；
- 最多执行 1000 轮 `_run_once` 让被取消任务的 `finally` 跑完（仅 ready 队列，不等待远未来定时器）；
- 摘除所有 `_readers`/`_writers` 登记；清空全局 `_running_loop`/`_loop`；
- 若在运行中的事件循环里再次调用 `asyncio.run()` → `RuntimeError('asyncio.run() cannot be called from a running event loop')`。

### 2.2 `Future` 与 `Task`

| 成员 | 说明 |
| --- | --- |
| `Future(*, loop=None)` | 创建 loop-attached Future；默认取当前 `get_event_loop()` |
| `get_loop()` / `done()` / `cancelled()` | 查询循环/状态 |
| `set_result(v)` / `set_exception(e)` | 完成；已完成后再次调用抛 `RuntimeError('future already done')` |
| `result()` / `exception()` | 未完成抛 `RuntimeError('future not done')`；`result()` 失败/取消时重抛异常 |
| `cancel()` | PENDING → CANCELLED（`_exc = CancelledError()`，`cancelled()=True`）；已 done 返回 `False` |
| `add_done_callback(fn, *, context=None)` | 完成时经 `loop.call_soon` 派发（已完成也排队）；`fn(future)` |
| `await fut` | `__await__` yield 自身给 Task，恢复时返回 `result()` |
| `Task(coro, *, loop=None, context=None)` | 协程驱动器；创建时捕获 context；`call_soon(__step)` 启动 |
| `Task.cancel()` | 已结束返回 `False`；取消 `_fut_waiter` 或置 `_must_cancel` 延迟到下一 `__step` 抛 `CancelledError` |
| `Task.get_name()` / `set_name(name)` / `get_context()` | 名称与上下文 |

### 2.3 组合与取消

| API | 语义 |
| --- | --- |
| `sleep(delay, result=None)` | `delay<=0` 用 `call_soon` 让出一轮；`>0` 用 `call_later` 定时；返回 `result`；取消时撤销定时器 Handle |
| `gather(*aws)` | 并发等待多个 awaitable，返回结果列表（保持参数顺序）；空参数返回已完成的 `[]`；**首个异常立即传播**（无 `return_exceptions`）；取消 gather 会取消所有未完成子任务 |
| `ensure_future(aw)` | `Future` 直接返回；可等待对象先 `__await__()` 再包装 `Task` |
| `wait_for(aw, timeout)` | 等待至多 `timeout` 秒：超时 `task.cancel()` 并等待；若任务最终被取消则抛 `TimeoutError`；任务先完成/失败则原样返回/抛出；`timeout=None` 直接 `await aw`；`timeout<=0` 立即尝试取消；外部取消会撤销定时器并取消内层任务 |
| `shield(aw)` | 外层取消不传染内层 Task：shield 被取消时内层继续跑完（结果弃置）；内层正常完成/失败照常透传 |
| `TaskGroup(loop=None)` | 显式结构化并发：`tg.create_task(coro)`；`await tg.join()` 等待全部；任一任务以非 `CancelledError` 失败会取消其余兄弟，全部结束后抛 `asyncio.ExceptionGroup`；空组直接返回；重复 `join()` 抛 `RuntimeError`；不支持 `async with` 形状（显式 `join`） |
| `asyncio.ExceptionGroup(message, exceptions)` | `asyncio` 重新导出的异常组类型（含 `message`/`exceptions` 属性）；`str` 为 `"message (N sub-exceptions)"` |

### 2.4 单线程协作原语与队列

所有原语都是**同一事件循环内**协作语义，不是 OS 线程锁；跨 VM 线程请用 `threads`/`thread_shared`。

| 类 | 主要方法 | 语义 |
| --- | --- | --- |
| `Event` | `set()/clear()/is_set()/await wait()` | `wait()` 返回 `True`；`set` 唤醒全部等待者 |
| `Lock` | `locked()/await acquire()/release()/async with` | 非递归互斥；`release` 把所有权直接交接给下一个等待者（取消安全：已交接给被取消等待者的锁会被 `release` 转交） |
| `Semaphore(value=1)` | `locked()/await acquire()/release()/async with` | 计数信号量；`value<0` 抛 `ValueError`；取消时已授予许可转交下一个等待者 |
| `BoundedSemaphore(value=1)` | 同上 | `release` 超过初始值抛 `ValueError` |
| `Condition(lock=None)` | `locked()/await acquire()/release()/await wait()/await wait_for(pred,timeout=None)/notify(n=1)/notify_all()/async with` | `wait()` 释放锁、等待、唤醒后重新获取锁；取消时仍尽力重新获取后抛 `CancelledError` |
| `Queue(maxsize=0)` | `qsize()/empty()/full()/put_nowait(item)/await put(item)/get_nowait()/await get()/task_done()/await join()` | 有界/无界 FIFO；`QueueFull`/`QueueEmpty`；`task_done` 配对 `put`，未完成归零唤醒 `join()`；无内建超时（用 `wait_for`） |
| `LifoQueue` / `PriorityQueue` | 继承 `Queue` | LIFO / 堆优先级（元素需可比较） |

### 2.5 异步 socket 与流

```python
import asyncio

# TCP 客户端（返回裸 fd，不是 (reader, writer)）
fd = await asyncio.open_connection(host, port)

# TCP 服务端（仅 127.0.0.1 IPv4；port=0 自动分配）
lfd, port = asyncio.start_server(0)
cfd = await asyncio.sock_accept(lfd)

# 收发
await asyncio.sock_sendall(fd, b'hello')     # str 按 UTF-8 原样发；bytes 原样
data = await asyncio.sock_recv(fd, 65536)    # bytes；EOF 返回 b''
asyncio.sock_close(fd)

# 流封装（encoding=None 产/收 bytes；encoding='utf-8'/'gbk' 产/收 str）
reader, writer = await asyncio.open_stream(host, port, encoding=None, errors='strict')
line = await reader.readline()
await writer.write(b'hi\n')                  # sendall 全量等待，drain 为 no-op
writer.close()
```

| API | 说明 |
| --- | --- |
| `open_connection(host, port)` | 创建非阻塞 IPv4 TCP 连接，返回 fd；失败/取消自动关闭 socket；host 解析失败或 DNS 阻塞会影响循环（同步 `getaddrinfo`） |
| `start_server(port=0)` | 环回监听（仅 127.0.0.1），返回 `(listener_fd, 实际端口)`；无 Server 对象/无回调 accept 模型 |
| `sock_accept(lfd)` | 接受一个连接，返回 conn fd |
| `sock_recv(fd, maxlen=65536)` | 接收一次，返回 bytes；EOF `b''`；错误抛 `OSError` |
| `sock_sendall(fd, data)` | 全部发出才完成（str 按 UTF-8；bytes/bytearray/memoryview）；返回发送字节数（int） |
| `sock_close(fd)` | 关闭 fd；挂起操作得到错误完成；清理 `_RECV_LEFT/_RECV_EOF` |
| `open_stream(host, port, encoding=None, errors='strict')` | 返回 `(StreamReader, StreamWriter)` |
| `StreamReader.read(n=-1)` | **忽略 `n`，一直读到 EOF**；`encoding` 非空返回 str，否则 bytes |
| `StreamReader.readline()` | 按 `b'\n'` 字节行界读一行（含换行）；多字节编码尾字节不含 0x0A 的编码安全，utf-16/32 不适用 |
| `StreamWriter.write(data)` | 全量发送（encoding 非空且 data 为 str 时先编码）；`drain()` no-op；`close()` 关闭 fd |

### 2.6 异常处理

- **回调异常**（`call_soon`/`call_later` 的 Handle、Future 完成回调、`add_reader` 回调等）：`_run_once` 捕获 `BaseException` 后调用 `loop.call_exception_handler({'message': 'Exception in callback ...', 'exception': e, 'handle': h})`；默认处理器打印到 stderr 后继续循环；自定义处理器 `handler(loop, context)` 抛错时回退默认处理器。
- **Task 异常**：保存在 Task/Future 中，不会自动终止循环；在 `await task`/`task.result()`/`asyncio.run` 时抛出；`gather` 首个异常传播；`TaskGroup.join` 汇总为 `ExceptionGroup`。
- **`asyncio.run` 未捕获异常**：从 `run()` 抛出；残余任务在收尾被取消（其 `finally` 尽量执行）。
- **`Future` 异常**：`set_exception` 后 `await`/`result` 重抛；`exception()` 返回异常对象（未完成抛 RuntimeError）。

### 2.7 与 CPython `asyncio` 的差异 / 限制

| 项 | PyOnLua 实现 |
| --- | --- |
| 协程实现 | 无栈协程（生成器状态机），不是 CPython 的 Task 协程对象实现细节；语义对齐主要接口 |
| `open_connection` | 返回裸 **int fd**，不是 `(StreamReader, StreamWriter)`；需要流用 `open_stream` |
| `start_server` | 返回 `(listener_fd, port)`，仅 127.0.0.1 IPv4 TCP；没有 Server 对象/`serve_forever`/`create_server` 回调模型 |
| `gather` | 不支持 `return_exceptions=True`；首个异常立即传播；取消会取消全部子任务 |
| `TaskGroup` | 显式 `create_task` + `await tg.join()`；不支持 `async with TaskGroup()` 形状；异常类型为 `asyncio.ExceptionGroup` |
| 缺失/未提供 | `as_completed`、`to_thread`、`run_coroutine_threadsafe`、`timeout` 上下文管理器、`asyncio.create_subprocess_*`、`open_unix_connection`、UDP/datagram、TLS/SSL 异步流等（需要时可用同步模块 + `executor`/`blocking`/`threads`） |
| 异步 socket 范围 | 仅 IPv4 TCP；`start_server` 仅环回；Windows 就绪登记仅 socket（WSAPoll）；POSIX select 后备受 `FD_SETSIZE` 限制 |
| DNS | `open_connection` 内 host 解析同步调用 `getaddrinfo`，可能阻塞事件循环 |
| 流 API | `StreamReader.read(n)` 忽略 `n` 读到 EOF；`readline` 按字节换行；`StreamWriter.drain` no-op；无 `wait_closed` |
| 循环原语 | `Event/Lock/Semaphore/Condition/Queue` 仅同一事件循环内有效，非线程安全；跨线程用 `threads`/`thread_shared` |
| 事件循环对象 | `_EventLoop` 无公开 `close()`；用 `asyncio.run` 自动收尾；`new_event_loop` 可手动 `run_until_complete` |
| `get_event_loop` | 无循环时自动创建（CPython 3.12 已弃用自动创建；本实现保留以兼容旧脚本）；推荐在协程内用 `get_running_loop` |
| 上下文 | `Task`/`Handle` 捕获并切换 `contextvars`；子任务上下文隔离 |
| 线程安全 | 事件循环/原语/Future 只能在所属 VM 线程访问；跨线程通过 `threads.arecv/ajoin`、executor/blocking Future、`aio_post` |

---

## 3. 使用示例

### 3.1 基础：`run` / `await` / `sleep(0)` / `create_task` / `gather`

```python
import asyncio

async def hello():
    return 42

print(asyncio.run(hello()))        # 42

log = []

async def worker(name, n):
    log.append(name + str(n))
    await asyncio.sleep(0)         # 让出一轮：同轮就绪的其他任务可运行
    return name

async def main():
    t1 = asyncio.create_task(worker('A', 1))
    t2 = asyncio.create_task(worker('B', 1))
    r = await asyncio.gather(t1, t2)   # 结果按参数顺序，与完成顺序无关
    return r

print(asyncio.run(main()))         # ['A', 'B']
print(log)                         # ['A1', 'B1']（sleep(0) 前先执行）
```

`asyncio.sleep(0)` 用 `call_soon` 让出当前轮；`sleep(0.05)` 用定时器堆；`gather` 并发等待并保持结果顺序。

### 3.2 `Future` + `call_soon`

```python
import asyncio

async def main():
    loop = asyncio.get_running_loop()
    f = loop.create_future()
    loop.call_soon(f.set_result, 'done')
    print('before', f.done())      # False
    v = await f
    print('after', v, f.done())    # done True

    # 完成回调经 call_soon 排队（不是同步立即执行）
    order = []
    g = loop.create_future()
    g.add_done_callback(lambda fut: order.append('cb:' + fut.result()))
    loop.call_soon(g.set_result, 'x')
    order.append('before-await')
    await g
    await asyncio.sleep(0)
    print(order)                   # ['before-await', 'cb:x']

asyncio.run(main())
```

### 3.3 取消、`wait_for` 与 `shield`

```python
import asyncio

async def slow():
    await asyncio.sleep(0.05)
    return 'slow-done'

async def main():
    # 超时：取消内层任务；若最终取消生效则抛 TimeoutError
    try:
        await asyncio.wait_for(slow(), 0.01)
    except TimeoutError:
        print('wait_for timeout')  # wait_for timeout

    # shield：外层超时取消 shield，但内层继续跑完
    inner = asyncio.create_task(slow())
    try:
        await asyncio.wait_for(asyncio.shield(inner), 0.01)
    except TimeoutError:
        print('shield timeout')    # shield timeout
    print('inner', await inner)    # inner slow-done

    # 手动取消 Task
    t = asyncio.create_task(slow())
    await asyncio.sleep(0)
    print('cancel', t.cancel())    # cancel True
    try:
        await t
    except asyncio.CancelledError:
        print('task cancelled')    # task cancelled

asyncio.run(main())
```

要点：

- `wait_for(aw, timeout)` 超时会 `cancel()` 内层任务并等待其结束；若任务在超时前已正常完成/失败，按终态返回/抛出；若任务捕获 `CancelledError` 后仍返回结果，则返回该结果（与 CPython 语义一致）。
- `shield(aw)` 保护内层不被外层取消传染；外层取消时内层结果被弃置，内层继续执行。
- 取消在挂起点（`await` 的 Future）注入 `CancelledError`；任务可在 `try/except CancelledError`/`finally` 中清理，但除非明确重新抛出，否则取消可能被吞掉。

### 3.4 `TaskGroup` 与 `ExceptionGroup`

```python
import asyncio

async def ok(n):
    await asyncio.sleep(0)
    return n

async def bad():
    await asyncio.sleep(0)
    raise ValueError('tg-bad')

async def main():
    tg = asyncio.TaskGroup()
    a = tg.create_task(ok(1))
    b = tg.create_task(ok(2))
    await tg.join()
    print('ok', a.result(), b.result())      # ok 1 2

    tg2 = asyncio.TaskGroup()
    tg2.create_task(bad())
    tg2.create_task(asyncio.sleep(1))        # 兄弟任务会被取消
    try:
        await tg2.join()
    except asyncio.ExceptionGroup as eg:
        print('err', len(eg.exceptions), type(eg.exceptions[0]).__name__)
        # err 1 ValueError

asyncio.run(main())
```

`TaskGroup` 是显式 `create_task` + `await join()` 形状；任一子任务以非 `CancelledError` 失败时立即取消其余未完成子任务，全部结束后以 `ExceptionGroup` 抛出；被兄弟取消产生的 `CancelledError` 不进入异常组。

### 3.5 原语与 `Queue` 生产者-消费者

```python
import asyncio

async def main():
    ev = asyncio.Event()
    q = asyncio.Queue(maxsize=1)
    lk = asyncio.Lock()

    async def producer():
        for i in range(3):
            await q.put(i)          # 满时等待消费者取走
        await q.put(None)           # 结束哨兵
        ev.set()

    async def consumer():
        out = []
        while True:
            v = await q.get()       # 空时等待生产者
            q.task_done()           # 每个 put 都要配对 task_done（含哨兵）
            if v is None:
                break
            out.append(v)
        await q.join()              # 等待所有已 put 项 task_done
        return out

    async def guard():
        async with lk:              # Lock 支持 async with
            await asyncio.sleep(0)
            return 'locked'

    p = asyncio.create_task(producer())
    c = asyncio.create_task(consumer())
    g = await guard()
    vals = await c
    await p
    await ev.wait()
    print(vals, g, ev.is_set())     # [0, 1, 2] locked True

asyncio.run(main())
```

### 3.6 `async with` / `async for` / 异步生成器 / 异步推导式

```python
import asyncio

class Ctx:
    async def __aenter__(self):
        return 'ctx'
    async def __aexit__(self, et, ev, tb):
        return False

async def agen(n):
    for i in range(n):
        await asyncio.sleep(0)
        yield i

async def main():
    out = []
    async with Ctx() as c:
        async for x in agen(3):
            out.append((c, x))
    print(out)                              # [('ctx', 0), ('ctx', 1), ('ctx', 2)]

    ag = agen(2)
    print(ag.__aiter__() is ag)             # True
    print(await ag.__anext__())             # 0
    print(await ag.asend(None))             # 1
    try:
        await ag.__anext__()
    except StopAsyncIteration:
        print('stop')                       # stop

    print([x * 2 async for x in agen(3) if x != 1])   # [0, 4]
    print({x: x * x async for x in agen(3)})          # {0: 0, 1: 1, 2: 4}

asyncio.run(main())
```

### 3.7 异步 TCP 回显与流

```python
import asyncio

async def echo_main():
    lfd, port = asyncio.start_server(0)              # 仅 127.0.0.1，自动端口
    ct = asyncio.create_task(asyncio.open_connection('127.0.0.1', port))
    afd = await asyncio.sock_accept(lfd)
    cfd = await ct

    await asyncio.sock_sendall(cfd, b'ping')
    d = await asyncio.sock_recv(afd, 100)            # b'ping'
    await asyncio.sock_sendall(afd, b'pong-' + d)
    r = await asyncio.sock_recv(cfd, 100)            # b'pong-ping'
    asyncio.sock_close(afd)
    asyncio.sock_close(cfd)
    asyncio.sock_close(lfd)
    return r

print(asyncio.run(echo_main()))                      # b'pong-ping'

async def stream_main():
    lfd, port = asyncio.start_server(0)

    async def server():
        afd = await asyncio.sock_accept(lfd)
        rd, wr = asyncio.StreamReader(afd), asyncio.StreamWriter(afd)
        line = await rd.readline()                   # 读到 b'hi\n'
        await wr.write(b'echo:' + line)
        wr.close()

    st = asyncio.create_task(server())
    rd, wr = await asyncio.open_stream('127.0.0.1', port)
    await wr.write(b'hi\n')
    line = await rd.readline()
    wr.close()
    await st
    asyncio.sock_close(lfd)
    return line

print(asyncio.run(stream_main()))                    # b'echo:hi\n'
```

### 3.8 `add_reader` / `add_writer` 外部 fd 就绪

用于非 `asyncio` 创建的 fd（如同步 socket、数据库驱动持有的连接 socket）；只登记就绪，不读不写不关闭：

```python
import asyncio
import socket

def pair():
    a, b = socket.socketpair()
    a.setblocking(False)
    b.setblocking(False)
    return a, b

async def main():
    loop = asyncio.get_running_loop()
    a, b = pair()
    fut = loop.create_future()

    def on_read():
        d = a.recv(64)                  # 回调在循环线程执行；自己消费数据
        if d and not fut.done():
            fut.set_result(d)

    loop.add_reader(a.fileno(), on_read)
    b.sendall(b'ext')
    v = await fut
    ok = loop.remove_reader(a.fileno())
    a.close()
    b.close()
    return v, ok

print(asyncio.run(main()))              # (b'ext', True)
```

注意：Windows 下 `add_reader/add_writer` 只接受 socket；POSIX 下由 epoll/kqueue/select 驱动；`remove_*` 后不再触发；fd 关闭后陈旧登记会被清理/报错，不会让循环崩溃。

### 3.9 `contextvars` 隔离

```python
import asyncio
import contextvars

cv = contextvars.ContextVar('cv', default='root')

async def task(name):
    cv.set(name)
    await asyncio.sleep(0)
    return cv.get()

async def main():
    cv.set('parent')
    a = asyncio.create_task(task('child-a'))
    b = asyncio.create_task(task('child-b'))
    r = await asyncio.gather(a, b)
    return r, cv.get()

print(asyncio.run(main()))              # (['child-a', 'child-b'], 'parent')
```

Task 在创建时捕获当前 context，`__step/__wakeup` 切换为任务自己的 context；Handle（`call_soon/call_later`）也捕获创建时的 context 并在执行时切回；父子任务互不污染。

### 3.10 自定义异常处理器

```python
import asyncio

seen = []

async def main():
    loop = asyncio.get_running_loop()
    loop.set_exception_handler(lambda l, ctx: seen.append(ctx.get('message')))
    loop.call_soon(lambda: 1 / 0)       # 回调异常不终止循环
    await asyncio.sleep(0.01)
    return len(seen) > 0

print(asyncio.run(main()))              # True
```

默认处理器把异常打印到 stderr（`Exception in callback ...` + 异常类型/消息）并继续循环；自定义处理器抛错时回退默认处理器。

### 3.11 与 `threads` / `executor` 集成

**`threads.arecv/ajoin`**（`mt_worker` 等辅助模块示例见 [多线程使用说明与示例](多线程使用说明与示例.md)）：

```python
import asyncio
import threads

async def main():
    ch = threads.channel()
    t = threads.spawn('mt_worker.echo', args=('ok',), channels=(ch,))
    v = await threads.arecv(ch)         # 子线程 send 后唤醒事件循环
    r = await threads.ajoin(t)
    print(v, r)                         # ok! 42

    # 多通道 gather
    chs = [threads.channel() for _ in range(3)]
    ts = [threads.spawn('mt_worker.sum_n', args=(5,), channels=(chs[i],)) for i in range(3)]
    vs = await asyncio.gather(*[threads.arecv(c) for c in chs])
    rs = await asyncio.gather(*[threads.ajoin(x) for x in ts])
    print(vs, rs)

asyncio.run(main())
```

**`executor` / `blocking` Future**（`jobs` 模块示例见 [executor使用说明与示例](executor使用说明与示例.md)）：

```python
import asyncio
import executor
import jobs

ex = executor.Executor(workers=3, max_pending=16)

async def main():
    v = await ex.submit(jobs.add, 1, 2)            # 3
    vals = await asyncio.gather(
        ex.submit(jobs.sleep_add, 0.12, 1),
        ex.submit(jobs.sleep_add, 0.12, 2),
        ex.submit(jobs.sleep_add, 0.12, 3),
    )                                              # [1, 2, 3] 并行
    return v, vals

print(asyncio.run(main()))
ex.shutdown(True)
```

注意：

- `asyncio.wait_for(ex.submit(...), timeout)` 超时只取消 asyncio 侧桥接等待，**不会取消底层 worker 任务**；Future 仍可在之后 `await`/`result()` 取结果。
- `blocking.run_delay(ms, value)` 返回通用 `greenthread.Future`，同样可 `await`/`gather`/`wait_for`。
- 在 `asyncio.run` 中不要用 `Executor(workers=0)` 等待本地 Fiber 任务（没有 GreenThread 调度器驱动）；跨线程任务用 `workers>0` 或 `blocking`。

### 3.12 反例：不要阻塞事件循环

```python
import asyncio
import time
import threads

# ❌ 错误：在 async def 中直接阻塞，整个事件循环停转
async def bad():
    time.sleep(1)
    return await asyncio.sleep(0.01)

# ✅ 方案 A：用异步 socket / asyncio.sleep / 异步原语
# ✅ 方案 B：把阻塞调用放 worker 线程，再 await Future
#   f = blocking.run_delay(1000, 42); v = await f
#   f = ex.submit(jobs.blocking_call); v = await f
# ✅ 方案 C：用 threads 子 VM + arecv/ajoin
```

不要在 `async def` 中调用：`time.sleep`、阻塞 socket `recv/send`、`threads.send/recv/join`（阻塞版）、`thread_shared` 的阻塞 `acquire/wait`、`subprocess.run` 等同步阻塞调用；它们会卡住同 VM 的所有协程和 I/O。

---

## 4. 常见问题与排错

| 现象 / 异常 | 原因 | 处理 |
| --- | --- | --- |
| `RuntimeError: Event loop is empty (deadlock: no ready/timer callbacks)` | 等待了不会完成的东西：没有 timer、无在途 aio 操作、无 threads/fiber 等待源，却 `await` 一个永不完成的 Future；或忘记 `create_task`/`call_soon` | 检查等待源是否已登记（`create_task`、`call_soon`、`sleep`、`sock_*`、`threads.arecv/ajoin`、executor Future）；给等待加 `wait_for` 超时 |
| `RuntimeError: asyncio.run() cannot be called from a running event loop` | 在 `async def`/事件循环内再次调用 `asyncio.run()` | 在已运行循环内直接 `await`；`run` 只在顶层调用一次 |
| `RuntimeError: no running event loop` | 在循环外调用 `get_running_loop()`/`create_task()` | 在 `async def` 内使用，或用 `asyncio.run` 启动 |
| `RuntimeError: coroutine yielded non-Future: ...` | `await` 了不可等待对象，或协程 `yield` 了非 Future | 只 `await` 协程/Future/实现 `__await__` 的对象 |
| `TimeoutError` 后任务仍在运行 | `wait_for` 取消后任务捕获了 `CancelledError` 并继续/返回；或 `asyncio.wait_for(executor Future)` 只取消桥接 | 任务内应尊重取消并重新抛出或清理；worker 任务用共享取消标志/协议 |
| `Future.result()` 报 `RuntimeError('future not done')` | 未 `await`/未完成就同步取结果 | 在协程中 `await`；或确认 Future 已完成 |
| 回调异常刷 stderr 但循环没停 | 默认异常处理器捕获回调异常并继续 | 正常行为；可 `set_exception_handler` 收集/记录；任务异常用 `await`/`gather`/`TaskGroup` 收口 |
| `add_reader` 抛 `OSError` | fd 已关闭/不可等待；Windows 非 socket；POSIX select 后备 fd≥FD_SETSIZE | 确认 fd 有效且非阻塞；Windows 仅 socket；POSIX 优先 epoll/kqueue；重新注册前先 `remove_*` |
| `open_connection` 卡住/事件循环卡顿 | host 解析同步 `getaddrinfo`（DNS 阻塞） | 使用 IP 字面量或提前解析；把 DNS 放到 `executor`/`threads` |
| `start_server` 连不上 | 只监听 127.0.0.1（IPv4 环回），无公网/其他网卡绑定 | 本机回环测试可用；对外服务需其他方案/同步 socket |
| 大块发送/接收表现异常 | `sock_sendall` 全量等待；`StreamReader.read(n)` 忽略 n 一直读到 EOF | 分块用 `sock_recv(fd, maxlen)` 循环；`readline` 按 `\n` 行界；大块数据注意内存 |
| 在 `async def` 中调 `threads.recv`/`join` 卡住 | 阻塞调用卡住事件循环 | 用 `threads.arecv/ajoin`；阻塞工作放 `executor`/`threads` |
| 多个 `asyncio.run` 复用对象出错 | 每个 `run` 新建/关闭循环；旧循环的 Future/Task/Queue 绑定旧循环 | 每次 `run` 使用新对象；跨 run 共享状态用普通数据或 `thread_shared` |
| `threading.Lock`/`threading.Event` 无效 | `threading` 是占位模块 | 同 VM 协程用 `asyncio.Lock/Event`；同 VM Fiber 用 `greenthread.Fiber*`；跨 VM 用 `thread_shared` |
| 子任务/回调泄漏导致退出慢 | `asyncio.run` 会取消残余任务并跑 `finally`（最多 1000 轮 ready），但忽略取消/长阻塞仍会拖延 | 任务内及时响应取消；不要在 finally 中无限阻塞 |
| 等待外部 fd 没反应 | 忘记 `remove_reader` 或 fd 未设为非阻塞/已关闭；Windows 非 socket | 确认登记成功、fd 有效；回调里消费数据/必要时 unwatch；关闭前摘除 |
| 插件/原生线程回调不执行 | 未 `aio_warm` 取得句柄/未 `aio_wake`；循环已退出（closed）；owner 被 GC 丢弃排队回调 | 插件侧按 ABI 契约在 owner 线程 `aio_warm`、跨线程 `aio_post`/`aio_wake`；确认事件循环正在运行 |

---

## 5. 参考与测试

- 源码：
  - `stdlib/asyncio.pyl`：`Handle`/`Future`/`Task`/`_EventLoop`、`run`/`create_task`、同步原语/Queue、`sleep`/`gather`/`wait_for`/`shield`/`TaskGroup`、异步 socket/流。
  - `src/core/aio.cpp`：每 VM `AioState`、平台后端（IOCP/epoll/kqueue/select）、非阻塞 socket 操作、就绪登记、`AioWake` 跨线程唤醒/投递、生命周期。
  - `src/runtime/rt_async_match.cpp`：`__net_*`/`__aio_*` 内建桥接、`__aio_watch/__aio_unwatch/__aio_drain_posts/__aio_set_running`。
  - `stdlib/threads.pyl`、`stdlib/greenthread.pyl`：`_threads_drain/_waiting`、`_fiber_future_drain/_waiting` 完成源。
- 文档：
  - [ABI-v6异步扩展计划.md](ABI-v6异步扩展计划.md)（aio 事件桥设计背景）
  - [使用说明.md](使用说明.md)、[多线程使用说明与示例.md](多线程使用说明与示例.md)、[executor使用说明与示例.md](executor使用说明与示例.md)、[插件开发.md](插件开发.md)
- 回归测试（`tests/suite/`）：
  - `230_asyncio.pyl`：核心协程/调度顺序/`sleep`/`gather`/异常/`run`。
  - `235_asyncnet.pyl`：异步 TCP 监听/连接/收发/EOF/并发/大块发送。
  - `241_threads_asyncio.pyl`：`threads.arecv/ajoin` 跨线程唤醒。
  - `252_asyncfix.pyl`：async 关键字实参、Task 内异步 socket。
  - `281_asyncsyntax.pyl`、`346_asyncfor_tryblock.pyl`、`771_audit_async_comp_gen.pyl`：`async with/for`、异步生成器/推导式、异常/try 块。
  - `372_aio_destroy.pyl`、`379_aio_stale.pyl`：aio 销毁/陈旧 watcher 回归。
  - `602_asyncio_fd_readers.pyl`：`add_reader/add_writer` 外部 fd 就绪/取消/定时器/失效 fd。
  - `610_asyncio_native_watch.pyl`、`611_asyncio_native_post.pyl`、`612_abi_v6_async.pyl`、`615_asyncio_watch_cb.pyl`：原生就绪表、`aio_post`、`aio_watch_cb`、owner GC 清理。
  - `780_audit_shared_aio.pyl`：大 token 保真等审计回归。
  - `855_executor_asyncio_await.pyl`：`await` executor Future/`gather`/超时/取消桥接。

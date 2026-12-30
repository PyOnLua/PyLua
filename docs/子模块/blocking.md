# blocking 模块（原生内核 `_blocking` + 脚本前端 `blocking`）设计与使用说明

> 原生内核：`_blocking`，源码 `src/runtime/blocking_mod.cpp`，惰性注册
> 脚本前端：`stdlib/blocking.pyl`
> 使用文档：[executor 使用说明与示例](executor使用说明与示例.md)、[asyncio 使用说明](asyncio使用说明与示例.md)

## 1. 定位与设计

`blocking` 把 **NATIVE_BLOCKING 原生函数**接入 Fiber/`greenthread.Future`/`asyncio`：

- **`_blocking` 原生内核**：
  - 维护每 VM 的阻塞 Worker 池（`FiberWorkerPool`，默认 4 线程 / 队列上限 1024，受 `vm.fiber_limits.max_native_queue` 约束）；
  - `run_delay(ms, value)` 是测试/演示用 `NATIVE_BLOCKING` 函数：worker 线程 `sleep(ms)`（上限 30000ms，负值失败）后回传 `value`（立即数）；
  - 通用 `NATIVE_BLOCKING` 函数由 `pyl_reg_blocking_native` 注册（`mode = NATIVE_BLOCKING`、`block_fn`），只允许最多 8 个位置参数、不支持关键字参数；worker 只允许返回立即数（`v_is_ptr(out)` 视为错误），不得把 GC 指针带回 VM；
  - 任务表 `task_id -> BlockingEntry{state,result,error,target_id,target_gen}`，完成队列 `ready`；`_take_ready()` 供 pump 消费；
  - 完成时 worker 只经 `set_pump` 登记的 `ExternalEventQueue` 投递 `FiberEvent(WAKE)`，并 `pyl_aio_wake` 唤醒源 VM 的 asyncio poll；不直接读 VM（跨线程安全）；
  - 内部接口：`_poll(task_id)`（兼容旧轮询）、`_take_ready()`、`_set_pump(fiber_id, generation)`。
- **`blocking` 脚本前端**：
  - `run_delay = _blocking.run_delay`（返回通用 `greenthread.Future`，可 `await`/`result(timeout)`/`wait_any_future`/`asyncio.gather`）；
  - 内部 pump fiber：`_ensure_pump()` 创建 WaitQueue 与 pump Fiber，`_pump_entry` 登记事件句柄、循环 drain 完成队列并等待 `FiberEvent(WAKE)`；
  - `_PENDING` 任务表 + `_EARLY` 提前完成暂存；`Task` 兼容包装类（`await`/`future()`/`id`）；
  - 注册 `greenthread` 完成源（key `'blocking'`），使 `Future` 可被 `greenthread`/`asyncio` 等待；worker 完成经 WAKE 唤醒 pump，不再 1ms 轮询。
- **GC/线程**：任务表只存 `uint64_t` 结果与错误码（立即数）；`Value` 参数在提交时按立即数校验/传入 worker 副本；Future/回调属于源 VM。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `blocking.run_delay(ms, value)` | 在阻塞 worker 线程延迟 `ms` 毫秒后返回 `value`；返回 `greenthread.Future`；`ms < 0` 任务失败，`ms > 30000` 夹到 30000 |
| `blocking.Task` | 兼容旧 Task 包装（`__await__`/`future()`/`id`） |
| `_blocking._poll(task_id)` | 内部：轮询任务状态 `(state, value/err)` |
| `_blocking._take_ready()` | 内部：pump 消费完成队列 `(task_id, state, value/err)` |
| `_blocking._set_pump(fiber_id, generation)` | 内部：登记/清除 pump 事件句柄 |

## 3. 使用示例

```python
import asyncio
import blocking

async def main():
    v = await blocking.run_delay(10, 42)
    print(v)
    rs = await asyncio.gather(
        blocking.run_delay(10, 1),
        blocking.run_delay(10, 2),
        blocking.run_delay(10, 3),
    )
    print(rs)
    try:
        await blocking.run_delay(-1, 0)
    except RuntimeError as e:
        print('failed:', 'blocking native failed' in str(e))

asyncio.run(main())
```

预期输出：

```
42
[1, 2, 3]
failed: True
```

Fiber/GreenThread 内使用：

```python
import greenthread as gt
import blocking

def main():
    f = blocking.run_delay(10, 42)
    print(f.result(1.0))

gt.run_until_complete(main)
```

## 4. 限制与注意事项

- **仅用于演示/阻塞桥接**：`_blocking.run_delay` 是测试/示例用阻塞函数；生产代码应使用 `executor` 提交真实阻塞任务，或为原生库注册自己的 `NATIVE_BLOCKING` 函数（C++ 侧）。
- **返回值限制**：worker 只能回传立即数（`int`/`float`/`bool`/`None` 等）；返回 Python 对象/容器会以错误码失败；需要返回复杂结果请用 `executor` + `serialize` 或 `thread_shared`。
- **参数限制**：`NATIVE_BLOCKING` 最多 8 个位置参数，不支持关键字参数；参数在提交时复制/校验，worker 不得解引用 VM 指针。
- **阻塞语义**：`run_delay` 阻塞 worker 线程（不是 VM 线程）；等待 Future 时在 Fiber/asyncio 中让出，不要在主上下文直接 `time.sleep` 等待。插件 ABI `blocking_call` 在 GreenThread 内已协作化（挂起当前 Fiber，worker 完成经 `FiberEvent(WAKE)`/`ExternalEventQueue` 唤醒），非 GreenThread 仍同步等待；回归见 `tests/suite/973_fiber_wait_blocking_coop.pyl`。
- **worker 池**：默认 4 线程 / 队列上限 1024；可在 VM 级 `fiber_limits` 配置 `max_native_queue`；队列满提交失败（错误码/异常按实现）。
- **pump 生命周期**：`_ensure_pump` 惰性创建；`vm_destroy` 先 `pyl_blocking_destroy` 再销毁事件队列；不要在 VM 销毁后继续使用 Future/任务。
- **asyncio 集成**：`greenthread.Future.__await__` 桥接；`blocking` 完成会 `AioWake` 唤醒 poll；在 asyncio 中可 `await`/`gather`/`wait_for`，超时取消只影响等待方，不杀 worker 任务。
- **线程**：Future/pump 属于源 VM，不可跨 VM 传递；跨线程结果用立即数/共享区/序列化。

## 5. 相关文档

- [executor 使用说明与示例](executor使用说明与示例.md)
- [asyncio 使用说明与示例](asyncio使用说明与示例.md)
- [Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)
- [thread_shared 模块](thread_shared.md)
- [标准库说明](../标准库说明.md)

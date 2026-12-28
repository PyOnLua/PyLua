# executor 模块（原生内核 `_fiber_executor` + 脚本前端 `executor`）设计与使用说明

> 原生内核：`_fiber_executor`，源码 `src/runtime/executor_mod.cpp`，惰性注册
> 脚本前端：`stdlib/executor.pyl`
> 使用文档：[executor 使用说明与示例](../executor使用说明与示例.md)、[Fiber 任务执行框架设计](../Fiber任务执行框架设计_2026-12-20.md)、[asyncio 使用说明](../asyncio使用说明与示例.md)

## 1. 定位与设计

`executor` 提供两种任务执行模式，统一返回 `greenthread.Future`：

- **`workers=0`（本线程/本 VM）**：
  - 在 GreenThread/Fiber 中：任务作为本地 Fiber 协作运行，任务体内可 `gt.sleep`/`await Future` 等；
  - 不在 Fiber 中：内联同步执行，提交返回时已完成；
  - 任意 callable（函数、lambda、闭包、绑定方法）都可提交，不走 `serialize`。
- **`workers>0`（常驻 worker VM 线程池）**：
  - 创建 N 个常驻 OS 线程，每个线程独立 `VM`（`vm_create`），循环 `next_job` 取任务、`serialize.loads` 解参、调用模块级函数、`serialize.dumps` 回传结果；
  - 任务函数必须是**可导入的模块级函数**（有 `__module__`/`__qualname__`，不能是 lambda/闭包/`<locals>`/绑定方法），worker 侧通过 `__import__(modname)` + 限定名解析；
  - 参数/结果经 `serialize` v4 传输；`slot_size` 限制单任务载荷（默认 65536 字节），超限抛 `ValueError`，大数据请传 `thread_shared` region id；
  - 任务队列复用 `thread_shared.Queue` 槽环（有界 `max_pending`），满时 `ExecutorBusy`；
  - 完成表存源 VM 侧；worker 完成落表后经 `FiberEvent(WAKE)` 唤醒源 VM 的 pump fiber，同时 `AioWake` 唤醒 asyncio 空闲 poll；
  - `submit` 返回 `greenthread.Future`：支持 `result(timeout)`、`done()`、`add_done_callback`、取消（取消只影响等待方，不杀 worker 任务）、`await`；远端异常封装为 `RemoteTaskError`（含 `remote_type/remote_message/traceback/task_id`）。
- **生命周期**：
  - `Executor` 支持 `with`，退出调用 `shutdown(wait=True)`；`shutdown` 等待 pump 完成/释放执行器 id；`__del__` 兜底但建议显式关闭；
  - worker 线程/VM 在 shutdown 时 join；源 VM 销毁前必须先 shutdown（`vm_destroy` 先销毁 executor 再销毁事件队列）；
  - `workers=0` 的 `shutdown` 只置停止标志。
- **原生内核 `_fiber_executor`**（不直接面向脚本）：`create/submit/next_job/complete/set_pump/take_one/wait_result/shutdown/release/call/mod_classes`；`mod_classes` 扫描任务模块中的类供 `serialize` 解码。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `Executor(workers=0, max_pending=256, slot_size=65536)` | 创建执行器；`workers>=0`；`max_pending` 范围 `[1, 2^20]`；`slot_size` 范围 `[16, 2^24]` |
| `submit(fn, *args, **kwargs) -> greenthread.Future` | 提交任务 |
| `shutdown(wait=True)` | 关闭执行器；`wait=True` 等待在途任务/收集结果 |
| `is_remote()` | 是否跨线程 worker 模式 |
| `__enter__/__exit__` | 上下文管理（退出 `shutdown(True)`） |
| `ExecutorBusy(RuntimeError)` | 任务队列满 |
| `RemoteTaskError(RuntimeError)` | 远端任务异常（`remote_type/remote_message/traceback/task_id`） |

## 3. 使用示例

```python
import executor
import greenthread as gt

def add(a, b):
    return a + b

# workers=0：本线程执行，任意 callable
ex = executor.Executor(workers=0)
f = ex.submit(add, 2, 3)
print(isinstance(f, gt.Future), f.done(), f.result(1.0))

with executor.Executor(workers=0) as ex2:
    f2 = ex2.submit(lambda x: x * 2, 21)
    print(f2.result(1.0))

# workers>0：任务必须是可导入的模块级函数（示例假设存在 jobs 模块）
# import jobs
# ex = executor.Executor(workers=2, max_pending=8)
# f = ex.submit(jobs.add, 2, 3)
# print(f.result(5.0))
# ex.shutdown(True)
```

预期输出：

```
True True 5
42
```

## 4. 限制与注意事项

- **`workers>0` 函数限制**：必须是模块级可导入函数；lambda/闭包/`<locals>`/绑定方法在 `submit` 时即抛 `ValueError`；worker 侧必须能 `import` 该模块（脚本目录/`sys.path` 一致）。
- **跨线程参数/结果**：只能通过 `serialize` 支持的类型；不可序列化对象/类实例需 `__getstate__/__setstate__` 且 worker 侧可导入类；大数据超过 `slot_size` 请用 `thread_shared` 共享区并只传 id。
- **队列容量**：`max_pending` 满时 `submit` 抛 `ExecutorBusy`；`slot_size` 超限抛 `ValueError`。
- **取消语义**：`Future` 取消只影响源 VM 等待方，不终止已提交的 worker 任务；worker 任务仍会执行并写入完成表（可能被丢弃）。
- **asyncio 集成**：`await executor Future` 由 `greenthread.Future.__await__` 桥接；asyncio 事件循环需有 pump 完成源（`_fiber_future_drain`）；不要在 asyncio 线程用 `workers=0` 阻塞等待本地 Fiber 任务（无 GreenThread 调度器），应使用 `workers>0` 或 `blocking`。
- **源 VM 主上下文**：非 Fiber 主上下文调用 `fut.result(timeout)` 会走 `_ex.wait_result` 阻塞当前 OS 线程直到完成/超时；在 Fiber 内等待由 pump + WAKE 事件唤醒。
- **生命周期**：必须 `shutdown` 后再销毁源 VM；上下文管理/显式关闭；worker 线程为常驻线程，频繁创建/销毁 Executor 有开销，建议复用。
- **错误信息**：`RemoteTaskError` 含远端异常类型/消息/traceback 字符串；traceback 是远端 VM 格式化文本，不是本地对象。
- **线程**：`Executor` 对象属于源 VM，不能跨 VM 传递；worker 之间不共享 VM/GC 堆。

## 5. 相关文档

- [executor 使用说明与示例](../executor使用说明与示例.md)
- [Fiber 任务执行框架设计](../Fiber任务执行框架设计_2026-12-20.md)
- [asyncio 使用说明与示例](../asyncio使用说明与示例.md)
- [thread_shared 模块](thread_shared.md)
- [serialize 模块](serialize.md)

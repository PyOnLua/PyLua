# fiber 模块设计与使用说明

> 模块名：`fiber`（原生模块，惰性注册）
> 源码：`src/runtime/fiber_mod.cpp`、`src/core/fiber_event.h`
> 上层前端：`stdlib/greenthread.pyl`、`stdlib/green.pyl`、`stdlib/fiber_local.pyl`
> 使用文档：[Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)、[executor 使用说明](../executor使用说明与示例.md)、[asyncio 使用说明](../asyncio使用说明与示例.md)

## 1. 定位与设计

`fiber` 是 PyOnLua 的**用户态栈式 Fiber 与调度内核**，提供手动 `resume/yield_` 和供 `greenthread`/`executor`/`asyncio` 复用的调度/等待/事件原语：

- **Fiber 对象**：`fiber.Fiber(fn, *args, **kwargs)` 创建栈式 `Coroutine`（目标必须是 Python 函数，不能是原生函数/绑定方法）；每个 Fiber 有独立 C 栈（由 Fiber 上下文管理）；`fiber.current()` 返回当前 Fiber（主协程返回 `None`）；`fiber.alive(f)` 判断是否未结束（`status != CO_DEAD`）。
- **切换语义**：
  - `ft.resume([value])` / `fiber.resume(ft[, value])`：启动或恢复 Fiber，返回本次 `yield_` 的值；Fiber 正常结束时返回最终返回值；Fiber 抛异常时在 `resume` 调用处重新抛出；
  - `fiber.yield_(value)`：把 `value` 交给调用方，返回下一次 `resume` 传入的参数；`suspend` 为别名；
  - `yield_` 只能在非 main 的栈式 Fiber 内使用；不能在原生→脚本回调边界（`sorted(key=...)`、`__repr__`、`__eq__` 等）切出（`RuntimeError: cannot yield across a native call boundary`）；`NoSwitchGuard` 范围内禁止切换；零时长 `sleep(0)` 不切换。
- **局部状态与清理**：
  - `fiber.local_set(key, value)` / `local_get(key, default)` / `local_delete(key)` / `local_clear()`：存放在当前 `Coroutine::fiber_locals` 字典，随 Fiber 存活并参与 GC；
  - `fiber.defer(callback)`：登记当前 Fiber 清理回调；Fiber 正常返回、异常结束、取消或被 GC 回收时**逆序**执行；回调异常静默丢弃；`try/finally` 先于 `defer` 执行；
  - `fiber.vm_state()`：返回 VM 生命周期状态字符串（`Running`/`Stopping`/`Cancelling`/`Draining`/`Destroying`/`Stopped`）。
- **调度与等待内核**（`_sched_*`/`_wq_*`/`_event_*`/`_io_wait` 等）：
  - `_sched_add/run/wait/sleep/state/wait_info/stats/metrics`：就绪队列、等待登记、睡眠定时器、统计/指标；
  - `_sched_timer_add/cancel`、`_sched_set_aging/priority/deadline/budget`、`_sched_cancel/config/trace/trace_clear`、`_sched_deadlock_info/wait_graph`、`_sched_fiber_info`：优先级/aging、预算、取消、trace、死锁诊断；
  - `_wq_new/wait/wait_event/set_active/wake/wake_all/waiting/count`：WaitQueue（多 Fiber 等待同一条件）；
  - `_event_handle/wait_token/post/dispatch/pending`、`_pending_flags`、`_mailbox_pop`：Fiber 事件与邮箱；
  - `_fiber_frames`：Fiber 栈帧诊断；`_set_limit`/`_limits_all`：Fiber 资源限制；
  - `_stackless(obj)` 判断是否为无栈协程/生成器（普通生成器/`async def` 走无栈路径，不分配独立 C 栈）；`_enable_preempt(f, ticks)` 开启协作抢占。
- **GC/根**：Fiber 是 GC 对象，`fiber_locals`/`cleanup`/等待登记/事件表均参与根/遍历；`resume` 期间遵守根与重入守卫；未恢复的栈式 Fiber 被 GC 回收时执行清理回调。

## 2. 接口概览

### 2.1 公开接口

| 接口 | 说明 |
|---|---|
| `Fiber(fn, *args, **kwargs)` / `create(...)` | 创建栈式 Fiber |
| `resume(f, [value])` / `f.resume([value])` | 启动/恢复 |
| `yield_(value)` / `suspend(value)` | 挂起并交还值 |
| `current()` | 当前 Fiber 或 `None` |
| `alive(f)` | Fiber 是否存活 |
| `local_set/get/delete/clear` | Fiber 局部字典 |
| `defer(callback)` | 登记清理回调（逆序执行） |
| `vm_state()` | VM 生命周期状态 |
| `_stackless(obj)` | 是否无栈协程 |
| `_enable_preempt(f[, ticks])` | 开启协作抢占 |

### 2.2 内部调度/等待接口

`_sched_*`、`_wq_*`、`_event_*`、`_io_wait`、`_fiber_frames`、`_set_limit`、`_limits_all` 等主要供 `greenthread`、`executor`、`asyncio` 前端使用；普通脚本优先使用 `greenthread`（`GreenThread`/`Future`/`FiberMutex`/`Channel`/`WaitSet` 等）或 `asyncio`。

## 3. 使用示例

```python
import fiber

def worker(x):
    a = fiber.yield_(x + 1)
    b = fiber.yield_(a + 2)
    return b + 3

ft = fiber.Fiber(worker, 10)
print(fiber.current())
print(ft.resume())
print(ft.resume(100))
print(ft.resume(200))
print(fiber.alive(ft))

out = []
def cleanup_demo():
    fiber.local_set('k', 7)
    fiber.defer(lambda: out.append('cleanup'))
    print('local', fiber.local_get('k'))
    fiber.yield_('pause')
    return 'done'

f2 = fiber.Fiber(cleanup_demo)
print(f2.resume())
print(f2.resume())
print(out, fiber.alive(f2))
```

预期输出：

```
None
11
102
203
False
local 7
pause
done
['cleanup'] False
```

> `ft.resume()` 是 Fiber 对象方法（`fiber.resume(ft)` 等价）；示例中第一次 `resume()` 启动并返回 `x+1=11`。

## 4. 限制与注意事项

- **目标函数**：`fiber.Fiber` 只接受 Python 函数；原生函数、绑定方法、类构造器等不可直接作为 Fiber 目标。
- **切出边界**：不能在原生→脚本回调边界内 `yield_`/`sleep(>0)`/`wait_fd`（如 `sorted(key=...)`、`__repr__`、`__eq__`、`__hash__`）；`NoSwitchGuard` 范围内也禁止切换。违反抛 `RuntimeError`。
- **`yield_` 位置**：主协程、普通生成器（stackless）不能直接调用 `yield_`；普通生成器用 `yield` 语法，`async def` 用 `await`。
- **栈开销**：栈式 Fiber 有独立 C 栈；大量 Fiber 应使用 `greenthread` 的调度/回收策略或控制并发数；普通生成器/`async def` 走无栈路径，无 C 栈分配。
- **清理语义**：`defer` 逆序执行，异常静默丢弃；`try/finally` 更通用且先执行；不要用 `defer` 做跨进程/跨线程副作用。
- **`local_*`**：只在当前 Fiber 有效；主协程也可用（存在主协程 locals），但不应作为跨线程共享存储。
- **内部接口**：`_sched_*`/`_wq_*`/`_event_*` 是 `greenthread`/`executor`/`asyncio` 的协议面，直接调用需要严格配对（登记/唤醒/取消/代际），普通业务请用上层 API。
- **线程**：Fiber 属于创建 VM，不可跨 VM 线程恢复；跨线程任务用 `executor`/`threads`。
- **OS 线程状态**：C/C++ `thread_local`、`errno`、Windows `GetLastError()` 等是 OS 线程级状态，不随 Fiber 隔离/虚拟化；依赖这些状态的第三方库不得在调用中途切出，需要隔离时走 `blocking`/`executor` worker 线程。
- **异常**：Fiber 内未捕获异常在 `resume` 处重抛；`fiber.alive` 在异常结束后为 `False`，清理回调仍会执行。

## 5. 相关文档

- [Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)
- [executor 使用说明与示例](../executor使用说明与示例.md)
- [asyncio 使用说明与示例](../asyncio使用说明与示例.md)
- [executor 使用说明与示例](../executor使用说明与示例.md)
- [VM 整体架构与程序流程](../VM整体架构与程序流程.md)

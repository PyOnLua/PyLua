有。我再从**底层运行时、操作系统兼容性、性能、调试和长期维护**几个角度补充一些。这次重点不是增加更多高级调度 API，而是解决 Stackful Fiber 真正落地后容易遇到的隐蔽问题。

我认为还有 8 项值得考虑。

# **一、底层执行机制方面**

## **1. OS Thread State 虚拟化**

强烈建议纳入内核设计

这是 Stackful Fiber 很容易遗漏的问题。

虽然多个 Fiber 共用一个 OS Thread，但有些执行状态实际上属于 OS Thread，而不是 Fiber。

例如：

| 状态                     | 所属范围            | 建议                      |
| ------------------------ | ------------------- | ------------------------- |
| `errno`                  | OS Thread           | 考虑切换时保存恢复        |
| Windows `GetLastError()` | OS Thread           | 考虑保存恢复              |
| 浮点控制状态             | CPU / Thread 上下文 | 检查 Context 后端是否保存 |
| C++ `thread_local`       | OS Thread           | 不自动虚拟化              |
| Fiber Local              | Fiber               | VM 自己管理               |
| GC Root                  | Fiber               | 独立管理                  |

例如：

```
void native_function()
{
    call_python_callback();

    int error = errno;
}
```

如果 Python Callback 中发生 Fiber 切换，另一个 Fiber 可能修改 `errno`。

恢复之后，原来的 Native 函数可能读取到错误的错误码。

建议给 Fiber 增加：

```
struct FiberThreadState
{
    int saved_errno;

#ifdef _WIN32
    DWORD saved_last_error;
#endif

    // 根据平台决定是否需要保存
};
```

切换时：

```
void save_thread_state(Fiber* fiber)
{
    fiber->thread_state.saved_errno = errno;

#ifdef _WIN32
    fiber->thread_state.saved_last_error =
        GetLastError();
#endif
}

void restore_thread_state(Fiber* fiber)
{
    errno = fiber->thread_state.saved_errno;

#ifdef _WIN32
    SetLastError(
        fiber->thread_state.saved_last_error);
#endif
}
```

这只是基础示例，实际还要处理 Context 切换代码本身是否修改这些状态。

特别值得注意的是 Windows Fiber API：`ConvertThreadToFiberEx()` 在 x86 上默认不切换浮点状态，必须使用 `FIBER_FLAG_FLOAT_SWITCH` 才能保存相应状态。

[image](https://www.google.com/s2/favicons?domain=https://learn.microsoft.com\&sz=32)

Microsoft Learn+1



## **2. Fiber Local Storage 与 Thread Local 隔离**

建议增加：

```
fiber_local.set("request_id", "10001")fiber_local.get("request_id")
```

但还要考虑 C++ 第三方库。

例如：

```
thread_local DatabaseSession* current_session;
```

两个 Fiber 如果共用同一个 OS Thread，那么它们访问的仍然是同一个 `current_session`。

如果 A 暂停在数据库调用中，B 修改了该变量，A 恢复后可能出现逻辑错误。

建议给 Native 注册增加：

```
enum NativeAffinity : uint32_t
{
    NA_THREAD_LOCAL       = 1 << 0,
    NA_THREAD_AFFINE      = 1 << 1,
    NA_FIBER_SAFE         = 1 << 2,
    NA_MAY_SWITCH         = 1 << 3,
    NA_USES_THREAD_STATE  = 1 << 4
};
```

特别是使用数据库、加密、网络等第三方 Native 库时，需要标记是否允许在 Fiber 挂起期间切换。

Windows 有专门的 FLS（Fiber Local Storage），可以随着 Fiber 切换保存独立的数据；而自定义 POSIX Context 后端则应由 VM 自己管理 Fiber Local。

[image](https://www.google.com/s2/favicons?domain=https://learn.microsoft.com\&sz=32)

Microsoft Learn+1



## **3. C Stack Unwind 与 Debugger 支持**

强烈建议提前设计

你的方案有一个明显特点：

```
Fiber A
   C Stack
     |
     +-- VM Interpreter
           |
           +-- Native Function A
                 |
                 +-- Native Function B
                       |
                       +-- Python Callback
                             |
                             +-- yield
```

暂停时，C++ 原生栈也被保存了。

但这不意味着所有调试工具天然知道当前有多个独立执行栈。

建议增加：

- Fiber C Stack 上下界注册。
- Native 调用栈深度跟踪。
- 调试器 Fiber 栈列表。
- 崩溃时所有 Fiber 的栈信息输出。
- Native 与 Python Frame 的混合回溯。
- 栈切换时的 Sanitizer 通知。

特别是 ASan 和 Valgrind，需要专门处理用户态栈切换，否则容易出现误报或检测遗漏。Boost.Context 自身也提供了专门的 Sanitizer 和 Valgrind 支持机制。

[image](https://www.google.com/s2/favicons?domain=https://www.boost.org\&sz=32)

Boost+1



另外，如果 Linux x86-64 开启 CET Shadow Stack，必须针对自定义上下文切换后端验证兼容性，不能只测试普通栈指针切换。

[image](https://www.google.com/s2/favicons?domain=https://www.kernel.org\&sz=32)

The Linux Kernel documentation



# **二、调度器方面**

## **4. Scheduler Latency：调度延迟监控**

你目前使用的是按安全点 tick 递减时间片。

这很好，但建议加入一个重要指标：

**最大调度延迟。**

例如：

```
Fiber A:
    执行 5000 条指令
    实际耗时 2ms

Fiber B:
    执行 5000 条指令
    实际耗时 50ms
```

虽然两者的指令预算相同，但执行时间相差很大。

因此建议记录：

```
struct FiberScheduleStats
{
    uint64_t last_run_ns;

    uint64_t total_run_ns;

    uint64_t max_run_ns;

    uint64_t max_ready_wait_ns;

    uint64_t max_switch_interval_ns;

    uint64_t safepoint_count;

    uint64_t preempt_count;
};
```

重点监控：

| 指标                     | 作用                   |
| ------------------------ | ---------------------- |
| Max Run Duration         | 单次执行最长时间       |
| Max Ready Wait           | 最长调度等待           |
| Max Switch Interval      | 两次切换之间的最长时间 |
| Safepoint Density        | 安全点密度             |
| Preemption Delay         | 到期后实际延迟         |
| Native Blocking Duration | Native 阻塞时间        |

这样能够发现某些 Native 函数虽然接入了 `pyl_gc_poll()`，但是轮询频率太低的问题。

建议提供：

```
greenthread.stats()greenthread.stats(fiber_id)greenthread.set_switch_interval(1000)
```

## **5. Priority Inversion：优先级反转保护**

你已经考虑优先级调度，但还应考虑：

```
Fiber A：高优先级，等待锁
Fiber B：低优先级，持有锁
Fiber C：中优先级，不断运行
```

结果就是 B 长期得不到执行机会，A 也无法继续。

建议 FiberMutex 将以下信息关联起来：

```
struct FiberMutex
{
    FiberHandle owner;

    WaitQueue waiters;

    uint8_t owner_priority;

    uint8_t highest_waiter_priority;
};
```

后续可以实现 Priority Inheritance：

当高优先级 Fiber 等待低优先级 Fiber 持有的锁时，临时提高锁持有者的有效优先级。

第一版如果只采用 FIFO，可以暂时不实现优先级继承，但建议为锁和等待队列预留接口。

## **6. Safepoint Density 与 Native Polling 机制**

你现在把抢占放在：

- 字节码回边。
- `OP_SAFEPOINT`。
- CALL / RETURN。
- `pyl_gc_poll()`。

我建议增加统一的 Safepoint 原因：

```
enum SafepointReason : uint32_t
{
    SP_GC             = 1 << 0,
    SP_PREEMPT        = 1 << 1,
    SP_CANCEL         = 1 << 2,
    SP_EVENT          = 1 << 3,
    SP_CONFIG         = 1 << 4,
    SP_DEBUG          = 1 << 5,
    SP_STACK_CHECK    = 1 << 6
};
```

统一入口：

```
void pyl_safepoint(
    VM* vm,
    Fiber* fiber,
    uint32_t reasons);
```

这样 GC、抢占、取消、配置变更、调试器中断都使用同一套安全点基础设施。

但必须区分：

- 哪些操作必须立即处理。
- 哪些操作允许延迟。
- 哪些操作禁止在某些临界区域处理。

不要让每个子系统分别创建一套 Poll 机制。

# **三、生命周期和故障恢复方面**

## **7. Fiber Failure Isolation：任务故障隔离**

建议增加

现在 Fiber 有：

```
FB_FAILED
```

但建议进一步定义异常处理策略。

例如：

```
def worker_a():    raise ValueError()def worker_b():    while True:        process()spawn(worker_a)spawn(worker_b)
```

worker_a 失败，worker_b 是否继续？

建议提供几种策略：

| 策略         | 行为                            |
| ------------ | ------------------------------- |
| Isolated     | 一个 Fiber 失败不影响其他 Fiber |
| Group Cancel | 同组任务全部取消                |
| Supervisor   | 交给父任务决定                  |
| Propagate    | 异常传播给调用者                |
| Restart      | 满足策略时重新创建任务          |

特别注意：Restart 不能恢复已经损坏的原执行现场，而应该重新创建一个 Fiber，并明确重新初始化参数和资源。

同时建议定义：

```
fiber.exception()fiber.result()fiber.join()
```

任务失败后，异常与 traceback 应当在一定生命周期内保持可查询。

## **8. VM Crash Recovery / Fiber Leak Detection**

这里不是要求 VM 崩溃后自动恢复运行，而是让运行时能够发现不正常的执行体。

例如：

```
Fiber #101
    WAITING 120s
    source: Channel.receive

Fiber #102
    SUSPENDED 300s
    source: manual yield

Fiber #103
    READY 20s
    ready_queue_position: 10000
```

建议实现：

```
greenthread.dump_stacks()greenthread.dump_wait_graph()greenthread.find_stalled()greenthread.find_unreachable()
```

能够发现：

- 长期等待。
- 不再被引用但未完成清理的 Fiber。
- 已完成但仍占用大量内存的 Fiber。
- 长期处于 Ready 状态但得不到调度的 Fiber。
- 无人接收的消息。
- 无法解除的等待关系。

这对长期运行的嵌入式 VM 特别有帮助。

# **四、还有一个很重要的设计：Fiber ABI / Native 扩展兼容边界**

我认为这项应该进入你的正式规格。

因为你不是仅仅开发一个解释器，还要让 C++ Native 扩展长期使用。

建议规定：

**Native API 不能假设调用它的脚本一直运行在同一个逻辑 Fiber，除非 API 明确声明禁止切换。**

同时明确：

1. Fiber 可以在哪些 Native API 中 yield。
2. 哪些 Native 调用可能发生脚本重入。
3. 哪些 Native 调用允许 GC。
4. 哪些 Native 函数持有线程局部资源。
5. 哪些 Native 资源不能跨 yield。
6. Native 回调发生异常后如何恢复。
7. VM 关闭时如何清理尚未结束的 Native Continuation。

建议给 Native 注册元数据增加版本化能力描述，而不是只在函数指针旁增加简单标志。

这能避免未来迁移 Native 扩展时反复修改调用约定。

# **五、综合起来，我认为还应该增加这张检查表**

| 类别     | 新增建议                        | 优先级 |
| -------- | ------------------------------- | ------ |
| 平台兼容 | OS Thread State 保存恢复        | P0     |
| 平台兼容 | Fiber Local / Thread Local 区分 | P0     |
| 平台兼容 | C Stack Unwind / Sanitizer      | P0     |
| 执行安全 | Native Fiber Affinity           | P0     |
| 调度     | Scheduler Latency 监控          | P1     |
| 调度     | Priority Inheritance            | P1     |
| 调度     | 统一 Safepoint Reason           | P0     |
| 故障隔离 | Fiber Failure Policy            | P1     |
| 资源管理 | Fiber Leak Detection            | P1     |
| 扩展体系 | Native Fiber ABI 规则           | P0     |

**我最建议现在就纳入的 5 项**

1. OS Thread State 与 Fiber Local 隔离。
2. Native Fiber Affinity 和禁止切换规则。
3. 完整 C Stack 回溯和 Sanitizer 支持。
4. 统一 Safepoint Reason。
5. Native Fiber ABI 规则。

## **六、最终建议：不要再无限扩张核心内核**

你现在的 Fiber 设计已经覆盖了：

- 执行现场。
- 生成器和 async。
- Green Threads。
- Safepoint 抢占。
- 事件。
- 任务组。
- 取消。
- Channel。
- 定时器。
- 同步原语。
- Native Continuation。
- GC。
- 监控与调试。

继续增加功能，很容易变成一个完整的操作系统级运行时工程。

我建议现在开始划分三个层次：

**第一层：Fiber Kernel**

只负责执行、栈、切换、状态、GC Root、异常与生命周期。

**第二层：Scheduling Runtime**

负责就绪队列、时间片、抢占、定时器、WaitSet 和优先级。

**第三层：Concurrency Library**

负责 Channel、Mutex、Semaphore、TaskGroup、CancellationToken、Context Variables、asyncio 等。

这三层的边界比继续增加更多 API 更重要。

尤其对你的 VM，建议把 **Fiber Kernel 做得尽可能小而稳定，复杂能力放到上层运行时**。这样将来即使替换调度算法、事件系统，甚至升级成 M:N 多线程运行模型，也不用反复改动底层 Fiber 和 GC。
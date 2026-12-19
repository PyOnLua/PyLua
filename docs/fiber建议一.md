我建议将 Fiber 设计成三个相互独立的部分：

1. **FiberStatus：表示执行生命周期。**
2. **FiberEvent / Mailbox：接收外部事件和消息。**
3. **FiberExecState：保存等待条件、配置版本、中断标志等执行状态。**

这样 Fiber 不仅能执行脚本、暂停和恢复，还能接收任务完成通知、配置变更、取消请求、异常注入以及其他消息。

对于你的 VM，我认为这属于非常值得在当前 Fiber 内核中一次性规划的能力。



# **二、增加 FiberEvent 事件系统**

我建议定义统一事件类型：

```
enum class FiberEventType : uint8_t
{
    // 执行控制
    WAKE,
    CANCEL,
    THROW,

    // 异步任务
    TASK_COMPLETED,
    TASK_FAILED,

    // 配置
    CONFIG_CHANGED,

    // 消息通信
    USER_MESSAGE,

    // 定时器
    TIMEOUT,

    // 外部中断
    INTERRUPT
};
```

事件内容：

```
struct FiberEvent
{
    FiberEventType type;

    // 目标 Fiber
    FiberHandle target;

    // 事件序号
    uint64_t sequence;

    // 等待操作的唯一标识
    uint64_t wait_token;

    // 事件负载
    EventPayload payload;
};
```

其中 `FiberHandle` 建议包含稳定 ID 和 generation，避免 Fiber 销毁后，新 Fiber 复用了原来的 ID，导致旧事件误投递。

事件负载可以使用联合体：

```
struct EventPayload
{
    union
    {
        struct
        {
            uint64_t task_id;
            void* data;
        } task;

        struct
        {
            uint64_t config_version;
        } config;

        struct
        {
            int error_code;
            void* data;
        } error;

        struct
        {
            uint64_t message_id;
            void* data;
        } message;
    };
};
```

实际工程中需要根据 Payload 类型定义明确的所有权、析构和复制规则，尤其不能直接将不受 GC 保护的 `Value` 裸引用从 Worker Thread 传入 VM。

# **三、增加 Fiber Mailbox**

每个 Fiber 可以拥有一个事件接收队列：

```
struct FiberMailbox
{
    FiberEvent* events;

    uint32_t head;
    uint32_t tail;
    uint32_t capacity;
};
```

但这里有一个重要设计：

**不建议让其他 OS Thread 直接修改 Fiber 的 Mailbox。**

你的 VM 是单线程执行架构，建议：

```
Worker Thread 0 ─┐
Worker Thread 1 ─┤
Host Application ┤
Timer Service ────┤
                  v
          External Event Queue
                  |
                  v
            VM Main Thread
                  |
                  v
           Fiber Mailbox
                  |
                  v
          Fiber Scheduler
```

外部线程只负责提交事件，VM 主线程负责：

- 查找 Fiber。
- 验证事件是否有效。
- 更新 Fiber 状态。
- 修改 ValueStack。
- 创建 VM Value。
- 唤醒 Fiber。

这样不需要为每个 Fiber 的执行状态、ValueStack、FrameStack 都增加线程锁。

## **Fiber 数据结构建议**

可以在你原来的结构上增加：

```
struct Fiber
{
    GCObject h;

    // 原有执行栈
    ValueStack vs;
    FrameStack fs;

    // 原有状态
    FiberStatus status;
    FiberKind kind;

    // 执行上下文
    FiberExecState ex;

    // 事件接收
    FiberMailbox mailbox;

    // 等待条件
    FiberWaitState wait;

    // 时间片
    uint32_t quantum_left;

    // 事件处理状态
    uint64_t last_event_sequence;
    uint64_t config_version;

    // 事件标志
    uint32_t pending_flags;

    // ...
};
```

如果事件全部通过 VM 主线程队列投递，`pending_flags` 通常可以由 VM 主线程维护；跨线程唤醒时只需要对全局队列和通知标志进行线程安全处理。

# **四、各种事件如何处理？**

这是设计中最重要的部分。

我建议采用不同的事件处理策略。

| 事件           | Fiber 处于 RUNNING | Fiber 处于 WAITING | Fiber 处于 SUSPENDED         |
| -------------- | ------------------ | ------------------ | ---------------------------- |
| TASK_COMPLETED | 安全点处理         | 唤醒               | 放入 Mailbox                 |
| CONFIG_CHANGED | 安全点处理         | 记录新配置         | 记录新配置                   |
| CANCEL         | 安全点处理         | 唤醒并取消         | 等待 Resume 或按取消策略唤醒 |
| THROW          | 安全点注入         | 唤醒并注入         | 等待 Resume 或按异常策略唤醒 |
| USER_MESSAGE   | 记录消息           | 根据订阅决定唤醒   | 放入 Mailbox                 |
| TIMEOUT        | 安全点处理         | 唤醒               | 按注册策略处理               |

这里特别注意：

`TASK_COMPLETED` 不一定意味着 Fiber 已经完成。

它通常只是说明：Fiber 等待的某个外部任务已经完成。

例如：

```
def worker():    result = await task_a()    print(result)    config = await task_b()    print(config)
```

Fiber 自己没有完成，只是等待对象先后完成。

## **五、特别值得增加的能力：等待指定事件**

你现在已有：

```
await future
```

我建议进一步设计统一的等待机制：

```
await wait_event(EVENT_CONFIG_CHANGED)await wait_event(EVENT_TASK_COMPLETED)await wait_event(EVENT_USER_MESSAGE)await wait_event(EVENT_TIMEOUT)
```

底层可以设计：

```
enum class FiberWaitType : uint8_t
{
    WAIT_NONE,
    WAIT_FUTURE,
    WAIT_MESSAGE,
    WAIT_TIMER,
    WAIT_EVENT,
    WAIT_JOIN
};

struct FiberWaitState
{
    FiberWaitType type;

    // 等待对象的 ID
    uint64_t source_id;

    // 本次等待的唯一 Token
    uint64_t token;

    // 是否已经收到结果
    bool completed;

    // 结果存放位置
    uint32_t result_slot;
};
```

为什么需要 `wait_token`？

例如：

```
Fiber A 等待 Task 100
     |
     v
Task 100 超时
     |
     v
Fiber A 重新等待 Task 200
     |
     v
Task 100 的迟到完成通知到达
```

如果只根据 Fiber ID 唤醒，就可能错误地把 Task 100 的结果交给正在等待 Task 200 的 Fiber。

因此：

```
if (event.wait_token != fiber->wait.token)
{
    // 过期事件，忽略
    return;
}
```

这个设计非常重要。

# **六、配置变化事件应该如何处理？**

你特别提到重新配置，我认为应该支持。

例如：

```
def worker():    while True:        config = get_config()        process(config)        await wait_event(EVENT_CONFIG_CHANGED)
```

假设运行期间宿主程序修改了：

- 超时时间。
- 日志级别。
- 执行策略。
- 任务优先级。
- 某些运行时参数。

就可以通知所有相关 Fiber。

但是配置事件有一个特点：

**它通常不需要逐条保留，只需要保证 Fiber 能获得最新配置。**

例如：

```
配置版本 10
配置版本 11
配置版本 12
配置版本 13
```

Fiber 如果一直在等待，不一定要收到四次事件，只需要知道最新版本是 13。

建议：

```
struct FiberExecState
{
    uint64_t config_version_seen;

    // ...
};
```

配置管理器：

```
struct VMConfig
{
    uint64_t version;

    // 各类配置
};
```

Fiber 在安全点检查：

```
if (fiber->config_version_seen != vm->config.version)
{
    fiber->config_version_seen = vm->config.version;

    apply_fiber_config(fiber, vm->config);
}
```

如果配置包含较多字段，建议采用不可变配置快照，而不是让 Fiber 持有大量指向可变全局配置的裸指针。

这比向每个 Fiber 分别发送完整配置数据更简单，也更适合后续多 Worker 扩展。

# **七、任务完成事件应该如何实现？**

这正好与你之前提出的 Worker Thread 需求对应。

假设：

```
def main():    result = await run_in_thread(do_work, 100)    print(result)    next_step()
```

完整过程：

**1. VM 主线程**

Fiber A 执行到 await

WAITING

**2. Worker Thread**

执行 C++ 任务

产生普通 C++ 结果

**3. External Event Queue**

TASK_COMPLETED

Fiber ID + Wait Token + Result

**4. VM 主线程**

接收事件

验证 Wait Token

将结果写入 ValueStack

READY

**5. Scheduler**

恢复 Fiber A

执行 await 后面的脚本

这里我建议 Worker 只生成纯 C++ 数据，不直接生成或修改 VM 对象。

当 VM 主线程接收事件后，再将数据转换为脚本 Value。

对于大量任务，建议使用一个全局 MPSC CompletionQueue，而不是每个 Fiber 都建立一把锁。

# **八、还需要一个非常重要的设计：事件优先级**

所有事件都应该进入统一机制，但处理顺序不能完全一样。

我建议按以下优先级处理：

| 优先级 | 事件                    | 处理原则                           |
| ------ | ----------------------- | ---------------------------------- |
| P0     | CANCEL、THROW           | 尽快处理，但必须遵守清理和安全边界 |
| P1     | TASK_COMPLETED、TIMEOUT | 唤醒等待中的 Fiber                 |
| P2     | CONFIG_CHANGED          | 在安全点应用最新配置               |
| P3     | USER_MESSAGE            | 根据 Mailbox 顺序消费              |
| P4     | 普通调度请求            | 由时间片和 ReadyQueue 决定         |

注意：

- 取消请求不能直接释放 C 栈。
- THROW 不能直接在外部线程修改 FrameStack。
- 配置变化不能在 C++ 临界区强制切换。
- 用户消息需要明确 FIFO、容量上限和背压策略。

另外，消息事件一般不应该使用简单的 bit flag，因为连续的多个消息不能丢失；而配置事件可以使用版本号合并。

# **九、我建议最终增加三个模块**

在你当前的全量 Fiber 迁移规格中，我会增加以下模块。

**1. FiberMailbox**

建议必备

每个 Fiber 接收事件、消息和任务完成通知。

负责事件排序、消息队列、消息消费。

**2. FiberWaitState**

建议必备

记录 Fiber 当前等待的对象、类型、Token、结果位置。

统一 Future、Timer、Task、Event、Join 等等待语义。

**3. VMEventDispatcher**

建议必备

处理跨线程事件投递、全局事件分发、配置变化和 Worker 完成通知。

在 VM 主线程中执行 Fiber 唤醒、状态修改和结果交付。

整体可以组织成：

```
VM Runtime
  |
  +-- FiberManager
  |     +-- Fiber A
  |     |     +-- ValueStack
  |     |     +-- FrameStack
  |     |     +-- Mailbox
  |     |     +-- WaitState
  |     |
  |     +-- Fiber B
  |     +-- Fiber C
  |
  +-- VMEventDispatcher
  |     +-- ExternalEventQueue
  |     +-- Event Routing
  |     +-- Config Updates
  |
  +-- Scheduler
        +-- ReadyQueue
        +-- Time Slice
        +-- Safepoint
```

## **十、最终建议：为 Fiber 增加事件能力，但保持三个模型独立**

我建议在你的 Context 规格中增加下面的硬性要求：

| 设计项             | 决策                                     |
| ------------------ | ---------------------------------------- |
| FiberStatus        | 只表示执行生命周期                       |
| FiberEvent         | 表示外部事件                             |
| FiberMailbox       | 保存等待消费的事件                       |
| FiberWaitState     | 表示当前等待条件                         |
| ExternalEventQueue | 跨线程事件入口                           |
| VMEventDispatcher  | 由 VM 主线程分发事件                     |
| Config Version     | 配置更新版本化，允许合并                 |
| Wait Token         | 防止迟到事件错误唤醒 Fiber               |
| Safepoint          | 处理可延迟事件和调度请求                 |
| GC                 | Mailbox 中的 VM Value 必须纳入 Root 扫描 |

**还有一个值得提前设计的功能：Fiber 之间的消息通信。**

例如：

```
def worker():    while True:        msg = await channel.receive()        result = process(msg)        channel.send(result)def main():    channel.send(100)    result = await channel.receive()
```

如果现在把 FiberEvent、Mailbox、WaitState 设计好，未来增加 Channel、Actor 风格消息通信、任务完成通知、定时器和配置热更新，就不需要再修改 Fiber 的核心执行栈。

我的建议是：**Fiber 负责执行，Scheduler 负责调度，Mailbox 负责收消息，WaitState 负责等待，EventDispatcher 负责事件路由。** 这会比将所有功能都塞进 FiberStatus 或 FiberExecState 更容易长期维护。
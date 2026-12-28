# sched / scheduler 定时任务模块使用说明及示例

> 模块导入名：`sched`（纯脚本标准库模块 `stdlib/sched.pyl`；核心调度类为 `scheduler`，扩展提供 `FiberScheduler`/`CronScheduler`）
> 接口基线：CPython 3.15.2 `sched` 常用接口 + crontab 表达式 / Fiber 并行定时任务扩展；偏差见 §5
> 回归用例：`tests/suite/536_graphlib_sched_zipapp.pyl`、`962_sched_fiber_cron.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[使用说明](../使用说明.md)、[fiber](fiber.md)、[子模块文档索引](README.md)

---

## 1. 定位与设计

### 1.1 分层与组成

```text
sched（stdlib/sched.pyl，纯脚本）
  ├─ 经典事件调度：scheduler（timefunc / delayfunc / heapq 队列）
  │    ├─ Event = (time, priority, sequence, action, argument, kwargs)
  │    └─ CronEvent = Event + cron=[CronExpression, cancelled]
  ├─ crontab 扩展：
  │    ├─ CronExpression（从秒开始的 6 字段，兼容 5 字段）
  │    ├─ parse_cron / cron_parse / cron_expression / Cron
  │    └─ cron_matches / cron_next
  ├─ Fiber 并行扩展：
  │    ├─ FiberScheduler（CronScheduler、fiber_scheduler 为同一类别名）
  │    ├─ run_fibers / run_fiber / run_parallel / run_forever
  │    └─ start / join / stop / shutdown / active_tasks / errors / on_error
  └─ 依赖：time、heapq、collections.namedtuple、datetime；
          Fiber 路径懒导入 greenthread / fiber
```

- **纯脚本模块**：无原生模块或外置 `.pil`；经典路径只依赖 `time`、`heapq`、`datetime`、`collections.namedtuple`；Fiber 路径在需要时懒导入 `greenthread`/`fiber`。
- **经典 `scheduler`**：用最小堆维护 `Event`（按 `time`、`priority`、`sequence` 排序）；`enter`/`enterabs` 入队，`run` 顺序执行；`timefunc` 默认 `time.monotonic`，`delayfunc` 默认 `time.sleep`。这是 CPython `sched.scheduler` 的接口级移植，并增加 cron 续排。
- **crontab 扩展**：`CronExpression` 解析“秒 分 时 日 月 星期”6 字段（5 字段自动补秒 `0`），支持 `*`、`?`、列表、范围、步长、月份/星期英文缩写、跨边界范围和日/星期 OR 语义；`next_time`/`next_times`/`iter_times` 计算下一次匹配时间；`scheduler.enter_cron` 把 cron 表达式转成可自动续排的 `CronEvent`。
- **Fiber 并行扩展**：`FiberScheduler` 使用 `greenthread` 协作式 Fiber 在单线程内并行运行多个定时任务；`run` 驱动 `FiberEvent` 等待/唤醒，到点任务通过 `greenthread.spawn` 并发执行，任务异常记录到 `errors` 并可回调 `on_error`，不阻塞其他任务。`CronScheduler` 与 `fiber_scheduler` 都是 `FiberScheduler` 的别名（`CronScheduler is FiberScheduler`）。
- **状态与线程**：模块无可变全局状态；`scheduler` 实例保存 `_queue`、`_seq`、`errors`、`_active_threads`、`_running`、`_stopped` 等；**无 RLock**（已知问题），`_seq` 为普通整数，整体按单线程语义设计，不支持多线程并发操作同一调度器。Fiber 是协作式单线程执行，不是 OS 线程/进程。
- **部署形态**：纯脚本，位于 `build/Lib/sched.py`（或 `.plc`）；经典路径不需要 `.pil`；Fiber 路径需要 `greenthread`/`fiber` 脚本/原生内核。embed 裁剪时保留 `sched` 及上述依赖；不使用 Fiber 时可在导入后仅用经典接口。

### 1.2 能力边界

- **已支持**：
  - 经典：`scheduler`、`enter`、`enterabs`、`cancel`、`empty`、`queue`、`run(blocking, forever)`、`notify`/`wake`、`enter_cron`（及别名 `add_cron`/`schedule_cron`/`cron`）、`Event`/`CronEvent`；
  - cron：`CronExpression`、`parse_cron`/`cron_parse`/`cron_expression`/`Cron`、`cron_matches`/`cron_next`、6/5 字段、英文月份/星期、跨边界范围、步长、日/星期 OR、`next_time`/`next_times`/`iter_times`；
  - Fiber：`FiberScheduler`（`CronScheduler`/`fiber_scheduler` 别名）、`run`/`run_fibers`/`run_fiber`/`run_parallel`/`run_forever`、`start`/`join`/`stop`/`shutdown`、`running`、`active_tasks`、`errors`、`on_error`、`event`/`fiber_event`、`notify`、`wall_timefunc`、`use_fiber`。
- **未实现/限制**：
  - 无 RLock、无线程安全保护；`_seq` 是普通整数；不要从多个线程并发修改同一调度器队列；
  - 经典 `scheduler.run` 忽略 `forever`，动作异常直接传播（不进入 `errors`、不调用 `on_error`），`stop()` 不终止经典 `run`；
  - 无 cron 时区/夏令时/闰秒处理；`CronExpression` 基于 `datetime` 的 naive 本地时间，`timestamp()` 受本地时区影响；
  - `next_time` 搜索上限为 10 年（`366*10` 天），超出抛 `CronError`；
  - `CronEvent.cron` 是可变的共享状态列表 `[CronExpression, cancelled]`；取消后该状态及由其续排的事件均失效；
  - Fiber 路径是协作式单线程并发，不是抢占式线程；`FiberScheduler.delayfunc` 仅保存，Fiber 驱动使用 `FiberEvent.wait(timeout)` 等待；`start()` 依赖当前 `greenthread` 调度器，必须由 `greenthread.run()` 驱动；
  - `CronScheduler` 不是独立实现，只是 `FiberScheduler` 的别名；`scheduler(fiber=True)` 仍是基类实例，使用基类默认 `time.monotonic`（除非显式传 `timefunc`）。

---

## 2. 接口与语义

### 2.1 类型、异常与导出

| 名称 | 说明 |
|---|---|
| `Event` | `namedtuple('Event', 'time, priority, sequence, action, argument, kwargs')`；**不在 `__all__` 中**，但可作为 `sched.Event` 访问 |
| `CronEvent` | `namedtuple('CronEvent', 'time, priority, sequence, action, argument, kwargs, cron')`；`cron` 为 `[CronExpression, cancelled_bool]` 可变状态列表 |
| `CronError(ValueError)` | cron 表达式/匹配错误；可通过 `except ValueError` 捕获 |
| `Cron` | `CronExpression` 的别名（`Cron is CronExpression`） |
| `CronScheduler` / `fiber_scheduler` | `FiberScheduler` 的别名（`CronScheduler is FiberScheduler`、`fiber_scheduler is FiberScheduler`） |
| `__all__` | `scheduler`, `FiberScheduler`, `CronScheduler`, `fiber_scheduler`, `CronExpression`, `Cron`, `CronEvent`, `CronError`, `parse_cron`, `cron_parse`, `cron_expression`, `cron_matches`, `cron_next`（不含 `Event`） |

### 2.2 `CronExpression`

```python
CronExpression(expression)
```

- 字段顺序：**秒 分 时 日 月 星期**（从秒开始，6 字段）；若只给 5 字段，自动在最前补秒字段 `'0'`（兼容标准 crontab），`expression` 属性仍保存原始去首尾空白的文本。
- 字段范围：秒/分 `0..59`；时 `0..23`；日 `1..31`；月 `1..12`；星期 `0..7`（`0` 和 `7` 都表示周日，内部归一为 `0`）。越界/非法抛 `CronError`；非字符串抛 `TypeError('cron expression must be a str')`。
- 语法：
  - `*`：全部值；`?`：按 `*` 处理（并标记 star）；
  - 逗号 `,`：列表（如 `1,15,30`）；
  - 连字符 `-`：范围（如 `9-17`、`mon-fri`、`jan-mar`）；`start > end` 时按边界回绕（如 `22-2` 时表示 22,23,0,1,2；`fri-mon` 表示周五到周一）；
  - `/step`：步长（如 `*/15`、`5/10`、`1-10/2`）；`step` 必须为正整数；步长按生成序列的下标步进（对回绕范围同样按拼接后的序列步进）；
  - 月份/星期英文缩写不区分大小写：`jan`..`dec`、`sun`..`sat`；仅整值位置识别（不能用于秒/分/时/日字段）。
- 日与星期语义：
  - 两者都 `*`（或 `?`）→ 任意日期匹配；
  - 仅日受限、星期为 `*` → 只检查日；
  - 仅星期受限、日为 `*` → 只检查星期；
  - 两者都受限 → **OR**（任一匹配即可），与经典 cron 一致。
- 属性：`expression`、`seconds`、`minutes`、`hours`、`dom`、`months`、`dow`（值为 `set`），以及 `_sec_star`/`_min_star`/`_hour_star`/`dom_star`/`_month_star`/`dow_star` 等内部星号标记。
- 方法：

| 方法/运算 | 说明 |
|---|---|
| `matches(when=None)` / `match` | 判断给定时间是否匹配秒/分/时/月/日（星期 OR）全部条件；`when` 可为 `None`（当前 `datetime.now()`）、`datetime`、`time.struct_time`、`int`/`float` 时间戳；其他类型 `TypeError`；忽略微秒，按整秒匹配 |
| `when in expr` | `__contains__` 调用 `matches(when)` |
| `next_time(after=None, inclusive=False)` / `next` | 返回 `after` 之后下一个匹配的整秒 `datetime`；`inclusive=True` 且 `after.microsecond == 0` 时允许等于当前整秒；否则从下一整秒开始搜索；搜索超过 10 年抛 `CronError('no matching time within 10 years: ...')` |
| `next_times(count, after=None, inclusive=False)` | 返回前 `int(count)` 个匹配时间列表；首个使用 `inclusive`，后续严格递增；`count<=0` 返回 `[]` |
| `iter_times(after=None, inclusive=False)` | 无限生成器，逐个产出匹配时间；首项使用 `inclusive`，后续严格递增 |
| `__repr__` / `__str__` | `CronExpression('<expression>')` / 原始表达式文本 |

- 辅助函数：
  - `parse_cron(expression)`：若已是 `CronExpression` 原样返回，否则构造新对象；`cron_expression`、`cron_parse` 为别名；
  - `cron_matches(expression, when=None)`：解析（或复用）并调用 `matches`；
  - `cron_next(expression, after=None, inclusive=False)`：解析（或复用）并调用 `next_time`。
- 常见错误（实测）：

| 输入/场景 | 异常/消息 |
|---|---|
| `parse_cron(123)` | `TypeError: cron expression must be a str` |
| `parse_cron('* * * * * * *')` | `CronError: cron expression must have 6 fields (sec min hour day month weekday): * * * * * * *` |
| `parse_cron('')` | `CronError: cron expression must have 6 fields (sec min hour day month weekday): ` |
| `parse_cron('60 * * * * *')` | `CronError: cron field value out of range: 60` |
| `parse_cron('* * * * 13 *')` | `CronError: cron field value out of range: 13` |
| `parse_cron('* * * * * 8')` | `CronError: cron field value out of range: 8` |
| `parse_cron('*/0 * * * * *')` | `CronError: cron step must be > 0: */0` |
| `parse_cron('x * * * * *')` / `parse_cron('* * * * foo *')` | `CronError: invalid cron field value: ...` |
| `parse_cron('1,,2 * * * * *')` | `CronError: empty cron list item: 1,,2` |
| `parse_cron('*/x * * * * *')` | `CronError: invalid cron step: */x` |

### 2.3 经典 `scheduler`

```python
scheduler(timefunc=time.monotonic, delayfunc=time.sleep, fiber=False,
          event=None, fiber_event=None, on_error=None, wall_timefunc=None,
          use_fiber=None)
```

| 参数/属性 | 说明 |
|---|---|
| `timefunc` | 返回当前调度时间；默认 `time.monotonic`；`enter`/`enter_cron` 用它与 `delay` 计算事件时间 |
| `delayfunc` | `run` 等待/推进用；默认 `time.sleep`；经典路径在动作后调用 `delayfunc(0)` |
| `fiber` / `use_fiber` | `fiber=True` 或 `use_fiber=True` 时 `run` 走 Fiber 路径；`use_fiber` 非 `None` 时覆盖 `fiber` |
| `event` / `fiber_event` | Fiber 唤醒事件；`fiber_event` 为 `event` 的兼容别名；Fiber 模式下若未提供则创建 `greenthread.FiberEvent` |
| `on_error` | Fiber 任务异常回调（接收异常对象）；异常被吞掉，不传播；经典路径不调用 |
| `wall_timefunc` | cron 下一次时间计算用的“墙钟”函数；返回 `datetime`/时间戳/`struct_time`；未提供时用 `datetime.now()` |
| `errors` | Fiber 路径捕获的动作异常/派发异常列表；经典路径不写入 |
| `queue` | 属性：返回按堆顺序排序的当前队列副本（`sorted(self._queue)`）；`empty()` 判断队列空 |
| `running` | 属性：Fiber 驱动当前是否在运行 |
| `active_tasks()` | 返回当前活跃 Fiber 任务列表副本 |

#### 入队/取消

| 接口 | 说明 |
|---|---|
| `enterabs(time, priority, action, argument=(), kwargs=_sentinel)` | 在绝对时间 `time` 入队；`priority` 越小越先执行；相同时间/优先级按入队序列号排序；`kwargs` 省略时 `{}`；返回 `Event` |
| `enter(delay, priority, action, argument=(), kwargs=_sentinel)` | 等价 `enterabs(timefunc() + delay, ...)`；返回 `Event` |
| `enter_cron(expression, action, argument=(), kwargs=_sentinel, priority=0)` | 解析 `CronExpression`，按 `wall_timefunc`（或 `datetime.now()`）计算下一个匹配时间得到 `delay`，以 `timefunc() + delay` 入队；返回 `CronEvent`；同时兼容旧签名 `enter_cron(expression, priority, action, argument=..., kwargs=...)`（第二参为数值且第三参可调用时识别）；别名 `add_cron`/`schedule_cron`/`cron` |
| `cancel(event)` | 普通 `Event`：从队列移除该事件并重新堆化（不存在会抛 `ValueError`）；`CronEvent`：把共享状态 `event.cron[1] = True`，并移除队列中所有共享同一 `cron` 状态对象的 `CronEvent`；已开始执行的动作不会被中断；返回 `None` |
| `empty()` | 队列是否为空 |

#### `run`

```python
run(blocking=True, forever=False)
```

- 若 `fiber=True`：委托 `run_fibers(blocking, forever)`（见 §2.4）。
- 经典路径（`fiber=False`）：
  - 队列为空时返回 `None`；
  - 查看堆顶事件：若 `event.time > timefunc()`，为未来事件：`blocking=False` 直接返回 `event.time - now`（float），不执行；`blocking=True` 调用 `delayfunc(event.time - now)` 后继续循环；
  - 若已到期：弹出并执行 `action(*argument, **kwargs)`；若为未取消的 `CronEvent`，动作返回后重新计算下一次时间并入队（`_reschedule_cron_event`）；随后调用 `delayfunc(0)`；继续；
  - 动作抛异常直接向上传播（不捕获、不记入 `errors`、不调用 `on_error`）；`CronEvent` 动作抛异常时不会续排；
  - `forever` 在经典路径被忽略；`stop()` 不会中断经典 `run`；
  - 全部事件执行完返回 `None`。
- `notify()`/`wake()`：若 `event is None` 会先创建 `FiberEvent`（懒导入 greenthread），设置事件并返回 `True`；`enter*` 在 `running` 为真时会自动 `event.set()` 唤醒 Fiber 驱动。经典路径 `running` 始终为假，入队不会触发事件唤醒。

### 2.4 `FiberScheduler`（及别名）

```python
FiberScheduler(timefunc=time.time, delayfunc=time.sleep, event=None,
               fiber_event=None, on_error=None, wall_timefunc=None)
```

- `FiberScheduler` 继承 `scheduler`，构造时固定 `fiber=True` 并确保存在 `FiberEvent`；默认 `timefunc=time.time`（与基类默认 `time.monotonic` 不同），`delayfunc=time.sleep` 仅保存，Fiber 驱动不使用它等待，而是用 `event.wait(timeout)`。
- `CronScheduler`、`fiber_scheduler` 均为 `FiberScheduler` 别名；`scheduler(fiber=True)` 是基类实例，仍使用基类默认 `time.monotonic`（除非显式传 `timefunc`）。

| 接口 | 说明 |
|---|---|
| `run(blocking=True, forever=False)` / `run_fibers(...)` | Fiber 驱动入口；`run_fiber`、`run_parallel` 为 `run_fibers` 别名。若当前不在 Fiber 中，调用 `greenthread.run_until_complete(_sched_driver_loop, ...)`；若已在 Fiber 中，spawn 驱动 Fiber 并 `join` 等待。已在运行时抛 `RuntimeError('scheduler already running')`；进入时重置 `_stopped=False` |
| `run_forever()` | `run_fibers(True, True)`：阻塞并保持运行，即使队列为空也等待直到 `stop()` |
| `blocking=True` 驱动行为 | 循环弹出所有 `time <= timefunc()` 的事件；`CronEvent` 先检查取消状态，未取消则**先续排下一次**再派发；到点事件通过 `greenthread.spawn(_sched_run_action, ..., priority=int(priority))` 并行启动；每次派发后 `greenthread.yield_(None)` 让新任务获得执行机会；随后等待下一个事件时间或任务完成事件；队列为空且无活跃任务且非 `forever` 时退出；`_running` 置真到退出 `finally` 置假并 `event.set()` |
| `blocking=False` 驱动行为 | 派发所有已到期事件并 `yield_` 后，若队列仍有未来事件返回距下一个事件的延迟（>0 的 float，<=0 时返回 `0.0`），队列空返回 `None`；不等待未来事件、不等待活跃任务完成；`forever` 在该分支不生效 |
| 任务执行与错误隔离 | `_sched_run_action` 执行 `action(*argument, **kwargs)`；捕获 `BaseException` 追加到 `errors`，若有 `on_error` 则调用（其自身异常被吞掉）；`finally` 从 `_active_threads` 移除当前 Fiber 并 `event.set()`；一个任务失败不影响其他任务 |
| 派发失败 | `greenthread.spawn` 失败（含 `BaseException`）同样追加 `errors`、调用 `on_error`（吞异常）、`notify()`，不加入活跃列表，返回 `None` |
| `start()` | 在当前线程的 `greenthread` 调度器中启动后台驱动（`blocking=True, forever=True`），返回驱动 Fiber；若 `_running` 为真抛 `RuntimeError('scheduler already running')`；若已有存活驱动 Fiber 抛 `RuntimeError('scheduler already started')`；启动后需由 `greenthread.run()` 驱动 |
| `join(timeout=None)` | 未启动返回 `None`；已启动时 `timeout is None` 返回驱动 Fiber 的 `result`，否则 `future().result(timeout)` |
| `stop(cancel=False)` / `shutdown` | 置 `_stopped=True`；`cancel=True` 时对每个活跃任务调用 `cancel('scheduler stopped')`（取消异常被吞掉）；设置事件；返回 `self`；不自动清空队列；`shutdown` 为别名 |
| `active_tasks()` | 返回 `_active_threads` 列表副本 |
| `running` | 驱动循环是否运行中 |
| `notify()` / `wake()` | 设置事件唤醒驱动；无事件时懒创建 `FiberEvent`；返回 `True` |
| `enter*` 唤醒 | 驱动运行中（`_running` 为真）入队会自动 `event.set()`，支持从其他 Fiber 动态追加任务 |

- `wall_timefunc` 仅影响 cron 下一次时间计算；`FiberScheduler` 默认 `timefunc=time.time`，事件时间与 `wall_timefunc` 通常应使用同一时间域（真实场景均为墙钟；测试可用假时钟同时驱动两者）。
- `CronEvent` 在 Fiber 驱动中先续排再执行：若动作内调用 `cancel(event)`，共享状态被标记取消且队列中已续排的下一次事件被移除/跳过；若动作内 `stop()`，驱动退出但队列不清空。
- `FiberScheduler` 的动作是协作式 Fiber，若动作内长时间不让出（CPU 忙循环/阻塞调用），会阻塞同一线程内其他定时任务；需要并发等待请使用 `greenthread` 的 `sleep`/`FiberEvent`/通道等。

---

## 3. 使用示例

### 3.1 经典 `scheduler`：优先级、队列与 `run`

```python
import sched

t = [0, 0]


def timefunc():
    t[1] = t[1] + 1
    return t[1]


def delayfunc(d):
    pass


s = sched.scheduler(timefunc, delayfunc)
s.enterabs(1, 1, lambda: print('b'))
s.enterabs(1, 0, lambda: print('c'))
s.enterabs(2, 0, lambda: print('a'))
print(s.empty(), len(s.queue))
s.run()
print(s.empty())
```

实测输出：

```text
False 3
c
b
a
True
```

- 时间相同（1）时优先级 0 的 `c` 先于优先级 1 的 `b`；随后时间 2 的 `a`；`run()` 执行完后队列为空。
- `s.queue` 返回按 `(time, priority, sequence, ...)` 排序的队列副本；`timefunc`/`delayfunc` 可注入假时钟，避免真实等待。

### 3.2 cron 表达式：匹配、下一次时间与辅助函数

```python
from datetime import datetime
import sched

e = sched.parse_cron('*/15 0 12 * * mon-fri')
print(e.matches(datetime(2026, 1, 5, 12, 0, 0)),
      e.matches(datetime(2026, 1, 5, 12, 0, 15)),
      e.matches(datetime(2026, 1, 5, 12, 0, 7)),
      e.matches(datetime(2026, 1, 4, 12, 0, 0)))
n = e.next_time(datetime(2026, 1, 5, 12, 0, 15))
print(n.year, n.month, n.day, n.hour, n.minute, n.second)

e5 = sched.parse_cron('30 8 * jan-mar mon-fri')
print(e5.matches(datetime(2026, 2, 2, 8, 30, 0)),
      e5.matches(datetime(2026, 2, 2, 8, 30, 1)),
      e5.matches(datetime(2026, 4, 1, 8, 30, 0)))

esun = sched.parse_cron('0 0 0 * * 7')
print(esun.matches(datetime(2026, 1, 4, 0, 0, 0)),
      esun.matches(datetime(2026, 1, 5, 0, 0, 0)))

er = sched.parse_cron('0 0 22-2 * * *')
print(er.matches(datetime(2026, 1, 1, 23, 0, 0)),
      er.matches(datetime(2026, 1, 1, 1, 0, 0)),
      er.matches(datetime(2026, 1, 1, 3, 0, 0)))

eor = sched.parse_cron('0 0 0 1 * mon')
print(eor.matches(datetime(2026, 1, 1, 0, 0, 0)),
      eor.matches(datetime(2026, 1, 5, 0, 0, 0)),
      eor.matches(datetime(2026, 1, 6, 0, 0, 0)))

eleap = sched.parse_cron('0 0 0 29 2 *')
nl = eleap.next_time(datetime(2026, 1, 1, 0, 0, 0))
print(nl.year, nl.month, nl.day)
print(sched.cron_matches('* * * * * *', datetime(2026, 1, 1, 0, 0, 0)),
      sched.cron_next('* * * * * *', datetime(2026, 1, 1, 0, 0, 0)).second)
```

实测输出：

```text
True True False False
2026 1 5 12 0 30
True False False
True False
True True False
True True False
2028 2 29
True 1
```

- `*/15 0 12 * * mon-fri` 匹配 12:00:00/12:00:15，不匹配秒 7，也不匹配周日；下一次从 12:00:15 严格之后为 12:00:30。
- `0 0 0 * * 7` 的星期 `7` 归一为周日；`0 0 22-2 * * *` 的 22-2 回绕覆盖 22、23、0、1、2；`0 0 0 1 * mon` 在日与星期都受限时按 OR 匹配；`0 0 0 29 2 *` 从 2026 找到 2028-02-29。

### 3.3 `enter_cron` 自动续排与取消

```python
from datetime import datetime, timedelta
import sched

state = {'now': datetime(2026, 1, 1, 0, 0, 0)}
s = sched.scheduler(
    lambda: state['now'].timestamp(),
    lambda d: state.__setitem__('now', state['now'] + timedelta(seconds=d)),
    wall_timefunc=lambda: state['now'],
)
seen = []
holder = []


def tick():
    seen.append(state['now'].strftime('%H:%M:%S'))
    if len(seen) >= 3:
        s.cancel(holder[0])


holder.append(s.enter_cron('* * * * * *', tick))
s.run()
print(seen, s.empty())
```

实测输出：

```text
['00:00:01', '00:00:02', '00:00:03'] True
```

- `enter_cron` 用 `wall_timefunc`（此处为假墙钟）计算下一次匹配时间，用 `timefunc`/`delayfunc` 推进调度时钟；每次执行后自动续排下一秒；动作内 `cancel(holder[0])` 将共享状态标记取消并移除队列中续排事件，`run()` 正常结束。

### 3.4 `FiberScheduler`：协作并行与异常隔离

```python
import greenthread as gt
import sched

fs = sched.FiberScheduler()
ev = gt.FiberEvent()
started = []
done = []


def worker(name):
    started.append(name)
    ok = ev.wait(2.0)
    done.append(name + (':ok' if ok else ':timeout'))


def releaser():
    for _ in range(200):
        if len(started) == 2:
            break
        gt.sleep(0.005)
    ev.set()


fs.enter(0.01, 0, worker, ('a',))
fs.enter(0.01, 0, worker, ('b',))
fs.enter(0.02, 0, releaser)
fs.run()
print(sorted(started), sorted(done), len(fs.errors))

errs = []
res = []
fs2 = sched.FiberScheduler(on_error=lambda e: errs.append(type(e).__name__))
fs2.enter(0, 0, lambda: 1 / 0)
fs2.enter(0, 0, lambda: res.append('ok'))
fs2.run()
print(len(fs2.errors), errs, res, len(fs2.active_tasks()))
```

实测输出：

```text
['a', 'b'] ['a:ok', 'b:ok'] 0
1 ['ZeroDivisionError'] ['ok'] 0
```

- 两个 `worker` 同时启动并等待同一个 `FiberEvent`，`releaser` 在第 0.02 秒释放，二者都完成；`fs.errors` 为空。
- `fs2` 中第一个任务抛 `ZeroDivisionError` 被捕获到 `errors` 并回调 `on_error`，第二个任务仍正常执行；结束后 `active_tasks()` 为空。

### 3.5 动态入队与 `start()` / `stop()`

```python
import greenthread as gt
import sched

fe = gt.FiberEvent()
fs = sched.FiberScheduler(event=fe)
out = []


def add_late():
    gt.sleep(0.02)
    fs.enter(0.0, 0, lambda: out.append('late'))


def stopper():
    gt.sleep(0.08)
    fs.stop()


fs.start()
gt.spawn(add_late)
gt.spawn(stopper)
gt.run()
print(out, fs.event is fe, len(fs.errors))
```

实测输出：

```text
['late'] True 0
```

- `start()` 在当前 `greenthread` 调度器中启动后台驱动；`gt.run()` 驱动后，`add_late` 在运行中调用 `enter(0, ...)` 唤醒驱动并执行；`stopper` 调用 `stop()` 结束驱动；传入的 `event=fe` 被复用。

---

## 4. 构建、部署与测试

- **无需编译**：`sched` 为纯脚本，无 `.pil` 依赖；经典路径只依赖 `time`/`heapq`/`datetime`/`collections`；Fiber 路径懒加载 `greenthread`/`fiber`。
- **embed 裁剪**：保留 `sched` 及上述依赖；若使用 Fiber 扩展需保留 `greenthread`/`fiber` 内核；仅用经典 `scheduler` + `CronExpression` 时不依赖 Fiber。
- **回归测试**：

```bat
build\pylua.exe tests\suite\536_graphlib_sched_zipapp.pyl
build\pylua.exe tests\suite\962_sched_fiber_cron.pyl
```

  `536` 覆盖经典 `scheduler` 的 `enterabs`/优先级/`queue`/`empty`/`run`；`962` 覆盖 cron 表达式解析/匹配/下一次时间/5 字段/星期 7/回绕/OR/闰日/错误、经典 cron 续排与取消、FiberScheduler 并行/`FiberEvent` 唤醒/`start`+`stop`/异常隔离/别名。

---

## 5. 已知偏差与使用限制

1. **无锁/单线程语义**：没有 RLock（CPython `sched` 使用锁保护队列）；`_seq` 为普通整数；不要从多个线程并发调用同一 `scheduler` 的 `enter*`/`cancel`/`run`，也不要依赖队列操作的原子性。Fiber 路径是单线程协作式并发，不是多线程。
2. **经典 `run` 的限制**：`forever` 被忽略；动作异常直接向上传播，不进入 `errors`、不调用 `on_error`；`CronEvent` 动作抛异常时不会续排；`stop()` 只影响 Fiber 驱动，不会让经典 `run` 停止；`cancel` 已执行完的普通 `Event` 会因 `list.remove` 抛 `ValueError`；`delayfunc` 必须实际推进/等待时间，否则未来事件可能反复调用 `delayfunc` 导致忙循环（测试用假 `timefunc` 递增避免）。
3. **cron 时间域**：`CronExpression` 使用 `datetime` 的 naive 本地时间；`datetime.now()`/`fromtimestamp()` 受本地时区影响，不处理时区/DST/闰秒；`wall_timefunc` 若提供只影响 cron 下一次时间计算，`timefunc`/`delayfunc` 控制事件时钟；两者应处于同一时间基准（真实场景均为墙钟；测试可注入假时钟）。
4. **cron 语义细节**：6 字段从秒开始，5 字段自动补秒 `0`（`expression` 属性仍保留原始 5 字段文本）；`?` 等同 `*` 且标记 star；范围 `start > end` 按边界回绕；步长按生成序列下标步进；月份/星期英文缩写不区分大小写但仅支持整值，不能用于其他字段；日与星期同时受限时取 OR；`next_time` 搜索上限 10 年，超出抛 `CronError`；`inclusive=True` 仅在 `after.microsecond == 0` 时允许等于整秒；`matches` 忽略微秒；`next_times` 对 `count` 做 `int(count)` 转换。
5. **`CronEvent` 状态共享**：`CronEvent.cron` 为可变列表 `[CronExpression, cancelled]`，续排产生的新事件与原事件共享该列表；`cancel` 标记取消并移除队列中所有共享该状态的事件；动作执行中取消不会中断当前动作，但会阻止后续续排/使已续排事件被跳过。Fiber 驱动在派发前续排，经典驱动在动作返回后续排。
6. **`enter_cron` 重载与调度**：正常签名 `(expression, action, argument=(), kwargs={}, priority=0)`；当第二参为数值且第三参可调用时按旧签名 `(expression, priority, action, ...)` 解析；`kwargs` 非 dict 且走旧签名时可能被当作 `argument`；`wall_timefunc` 固定不前进且动作不取消时，续排可能反复得到相同延迟，测试中应使用会推进的假墙钟或及时取消。
7. **Fiber 驱动限制**：`FiberScheduler` 默认 `timefunc=time.time`（基类 `scheduler` 默认 `time.monotonic`），`delayfunc` 仅保存，Fiber 驱动通过 `FiberEvent.wait(timeout)` 等待；`run` 在已有驱动运行时抛 `RuntimeError('scheduler already running')`；`start` 要求当前处于 `greenthread` 调度器并需由 `greenthread.run()` 驱动，否则驱动不会推进；`join(timeout)` 依赖驱动 Fiber 结果/超时；`stop(cancel=True)` 取消活跃 Fiber 时吞掉取消异常；`stop()` 不清空队列；`_stopped` 在下次 `run_fibers`/`start` 时重置；`start` 后 `join` 可等待驱动结束。
8. **Fiber 非阻塞/永久模式**：`run_fibers(blocking=False)` 只派发当前到期事件并返回下一事件延迟或 `None`，不等待未来事件或活跃任务完成，`forever` 不生效；`blocking=True` 在队列空、无活跃任务且非 `forever` 时退出；`run_forever()`/`forever=True` 在队列空时也等待直到 `stop()`；`start()` 驱动固定 `blocking=True, forever=True`。
9. **错误处理**：Fiber 路径捕获 `BaseException`（含 `SystemExit`/`KeyboardInterrupt` 等）写入 `errors`，`on_error` 自身异常被吞掉；派发 `greenthread.spawn` 失败也记录 `errors` 并调用 `on_error`；经典路径无此隔离；`errors` 只追加不清空（`reset` 未提供）。
10. **别名与导出**：`CronScheduler is FiberScheduler`、`fiber_scheduler is FiberScheduler`、`Cron is CronExpression`；`parse_cron`/`cron_parse`/`cron_expression` 等价；`next`/`match` 是 `CronExpression` 方法别名；`add_cron`/`schedule_cron`/`cron` 是 `enter_cron` 别名；`run_fiber`/`run_parallel` 是 `run_fibers` 别名；`shutdown` 是 `stop` 别名；`wake` 是 `notify` 别名；`Event` 不在 `__all__` 但可访问；`CronError` 是 `ValueError` 子类。
11. **`notify`/`wake`**：无事件时懒导入 `greenthread` 并创建 `FiberEvent`；经典路径调用也会触发 greenthread 导入；`enter*` 仅在 `_running` 为真时自动唤醒事件，经典 `run` 期间 `_running` 为假。
12. **时间精度与性能**：`CronExpression.next_time` 按秒推进/跳转（月/日/时/分/秒逐级跳过不匹配项），最坏搜索 10 年；`matches` 为逐字段集合判断；`FiberScheduler` 每个到点事件 spawn 一个 Fiber，大量任务时受 greenthread 调度/内存限制；`FiberScheduler` 的 `priority` 会 `int(priority)` 传给 `greenthread.spawn`。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [使用说明](../使用说明.md)
- [fiber 模块](fiber.md)
- [子模块文档索引](README.md)

# datetime 模块使用说明及示例

> 模块名：`datetime`（脚本前端 `stdlib/datetime.pyl`）+ `_datetime`（内置原生内核 `src/runtime/datetime_core.cpp`，惰性注册）
> 类型分层：`date`、`time`、`tzinfo`、`timezone`、`IsoCalendarDate` 为脚本类；`datetime`（`PK_DATETIME`）与 `timedelta`（`PK_TIMEDELTA`）为原生类型，脚本方法经 `_adopt_type` 注入
> 回归用例：`tests/suite/243_datetime.pyl`、`295_datetime_tz.pyl`、`518_datetime_full.pyl`、`776_audit_datetime_cmath_complex.pyl`、`893_datetime_fastpath.pyl`、`913_datetime_fastpath.pyl`、`927_datetime_fastpath.pyl`
> 相关：[time](time.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[语言规范](../语言规范.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import datetime
  ▼
stdlib/datetime.pyl                   脚本前端（完整 API 与校验）
  │  date / time / tzinfo / timezone / IsoCalendarDate（脚本类）
  │  datetime / timedelta 的脚本方法与校验（注入原生类型）
  │  isoformat / fromisoformat / strftime / strptime / combine / replace
  │  astimezone / timestamp / 时区协议 / 日期时间算术
  │  复用 time._strptime_fields（%f/%z）与 _time（本地时间/时间戳）
  ▼
_datetime 内置原生内核              src/runtime/datetime_core.cpp（惰性注册）
  │  PK_DATETIME / PK_TIMEDELTA 原生类型
  │  热路径：add_wall / total_us / diff_us / parse_iso19 / fmt_iso
  │  _new_timedelta_us / _mk_datetime / _dt_add / _dt_sub
  │  _adopt_type / _bind_datetime / _set_attr
  │  原生方法：datetime.isoformat / datetime.fromisoformat / timedelta.total_seconds
  ▼
纯 int64/__int128 日期算法（proleptic Gregorian，Howard Hinnant civil/days 算法）
  └─ 超出安全范围回退脚本 big-int 路径，最终仍按年份 1..9999 校验
```

- **脚本前端 `datetime`**：提供与 CPython 接近的完整类型与 API 形状、字段范围校验、时区协议、`strftime`/`strptime` 组合逻辑、`astimezone`/`timestamp` 等。它依赖 `time` 模块的 `_time` 与 `_strptime_fields`。
- **原生内核 `_datetime`**：提供 `datetime`/`timedelta` 原生值类型与日期算术/ISO 解析/格式化热路径，避免高频字段访问和算术全部走脚本；超出 int64/`__int128` 安全范围时返回 `None` 回退脚本路径。
- **类型绑定**：脚本执行 `_ndt._adopt_type(_ndt.timedelta, timedelta)`、`timedelta = _ndt.timedelta`，以及 `_ndt._adopt_type(_ndt.datetime, datetime)`、`datetime = _ndt.datetime`，把脚本类方法注入原生类型；`_ndt._bind_datetime(date, tzinfo, timezone)` 把 `datetime` 的 MRO 设为 `[datetime, date, object]`，因此 `isinstance(dt, date)` 为 `True`。`date`、`time`、`tzinfo`、`timezone`、`IsoCalendarDate` 仍是脚本类。
- **不可变性**：`date`/`time`/`datetime` 的字段属性（`year`/`month`/`day`/`hour`/.../`fold`/`tzinfo`）只读，赋值抛 `AttributeError`；修改请用 `replace(...)` 生成新对象。
- **状态归属**：类型对象和值都属于创建它们的 VM（GC 堆）；不同 VM 线程不要直接共享日期对象，跨线程请用 ISO 字符串或时间戳。
- **时区模型**：只提供 `timezone` 固定偏移（`|offset| < 24h`）与自定义 `tzinfo` 子类；没有 IANA `zoneinfo` 数据库和夏令时规则引擎；`fold` 仅存储，不参与 DST 消歧。

### 1.2 类型关系与公共常量

| 名称 | 说明 |
|---|---|
| `date(year, month, day)` | 公历日期；年份 `1..9999`；`date.min` / `date.max` / `date.resolution` |
| `time(hour=0, minute=0, second=0, microsecond=0, tzinfo=None, *, fold=0)` | 时刻；`time.min` / `time.max` / `time.resolution` |
| `datetime(year, month, day, hour=0, minute=0, second=0, microsecond=0, tzinfo=None, *, fold=0)` | 日期+时刻；`datetime.min` / `datetime.max` / `datetime.resolution` |
| `timedelta(days=0, seconds=0, microseconds=0, milliseconds=0, minutes=0, hours=0, weeks=0)` | 时间差；`timedelta.min` / `timedelta.max` / `timedelta.resolution` |
| `tzinfo` | 时区基类；子类覆写 `utcoffset/dst/tzname` |
| `timezone(offset, name=None)` | 固定偏移时区；`timezone.utc` 为零偏移单例 |
| `UTC` | 等价 `timezone.utc`（`datetime.UTC is datetime.timezone.utc` 为 `True`） |
| `IsoCalendarDate(year, week, weekday)` | `isocalendar()` 返回值；3 字段序列，可与 tuple 比较 |

- `datetime` 是 `date` 的子类：`isinstance(dt, date)` 为 `True`；但 `date == datetime` 为 `False`，`date` 与 `datetime` 不能互相排序（`TypeError`）。
- 本仓当前**没有**模块级 `MINYEAR`/`MAXYEAR` 常量；范围固定为 `1..9999`，可用 `date.min`/`date.max`/`datetime.min`/`datetime.max` 获取边界。
- 模块额外提供 `datetime.now(tz=None)` 与 `datetime.fromtimestamp(ts, tz=None)` 两个模块级便捷函数，分别转发到 `datetime.datetime.now` / `datetime.datetime.fromtimestamp`。
- 模块没有 `fromisocalendar`，类型没有 `__format__`（见 §5）。

### 1.3 日期/时间语义

- **日期范围**：`MINYEAR = 1`、`MAXYEAR = 9999`（内部常量；不导出模块级名字）；采用 proleptic Gregorian（公历外推），闰年规则 `(y%4==0 && y%100!=0) || y%400==0`。
- **序数与星期**：`date(1,1,1).toordinal() == 1`；`weekday()` 周一=0、周日=6；`isoweekday()` 周一=1、周日=7；`isocalendar()` 返回 ISO 年/周/星期（`IsoCalendarDate`）。
- **时间精度**：微秒（`0..999999`）；`timedelta` 内部以总微秒整数保存，范围为 `±999999999` 天。
- **浮点归一**：`timedelta` 构造与乘除遇到 float 时，总微秒按 **round-half-even** 取整到整数微秒；NaN/Inf 抛 `OverflowError`。
- **naive / aware**：
  - `tzinfo is None` 为 naive，按本地墙钟解释（`timestamp()`/`astimezone()` 使用宿主本地时区）；
  - `tzinfo` 非空为 aware，时间戳按 UTC 绝对时刻换算（`_total_us` 减去 `utcoffset`）；
  - naive 与 aware 的 `datetime` 不能排序/相减（`TypeError`），`==` 返回 `False`；`time` 同理。
- **固定偏移时区**：`timezone(offset)` 的 `offset` 必须是 `timedelta` 且严格在 `(-24h, +24h)` 内；`dst()` 恒 `None`；`tzname()` 返回给定名称或 `UTC±HH:MM` 字符串。
- **`fold`**：构造器和 `replace` 接受 `fold=0/1`（`time`/`datetime` 的 `fold` 为 keyword-only），仅存储；无 DST 规则引擎，固定偏移下不影响换算。
- **ISO 解析**：`date`/`time`/`datetime.fromisoformat` 支持常见扩展/基本 ISO 形态（见 §2.7）；不支持周日期、异常分隔符组合或超过 6 位小数秒。
- **格式化**：`strftime` 对 `%f`/`%z`/`%Z` 在脚本层处理（`%f` 恒 6 位微秒；`%z` 无冒号偏移，naive 输出空串；`%Z` 取 `tzname`，naive 输出空串）；其余指令交 `_time.strftime`/libc，`%a/%A/%b/%B/%p` 受平台 locale 影响。

---

## 2. 接口

### 2.1 `date`

构造：`date(year, month, day)`；字段越界抛 `ValueError`（年份 `1..9999`，月 `1..12`，日按月/闰年校验）。

| 方法/属性 | 说明 |
|---|---|
| `year` / `month` / `day` | 只读字段 |
| `today()` | 当前本地日期（`datetime.fromtimestamp(_time.time()).date()`） |
| `fromtimestamp(ts)` | 本地时区时间戳 → 日期 |
| `fromordinal(n)` | 序数 → 日期；`n` 范围 `1..3652059`（`date.max.toordinal()`），否则 `ValueError` |
| `fromisoformat(s)` | 解析 `YYYY-MM-DD` 或基本形态 `YYYYMMDD`；非 `str` 抛 `TypeError`；其他格式抛 `ValueError` |
| `strptime(s, fmt)` | 用 `time._strptime_fields` 解析后取日期部分 |
| `replace(year=None, month=None, day=None)` | 返回替换字段后的新 `date` |
| `toordinal()` | 公历序数（`0001-01-01` 为 1） |
| `weekday()` / `isoweekday()` | 周一=0 / 周一=1 |
| `isocalendar()` | 返回 `IsoCalendarDate(year, week, weekday)` |
| `timetuple()` | 返回 `time.struct_time`（时间部分为 0，`tm_isdst=-1`） |
| `isoformat()` / `ctime()` / `strftime(fmt)` | ISO 日期串 / 英文 ctime / 格式化 |
| `+ timedelta` / `- timedelta` | 按 `timedelta.days` 整天加减，返回 `date`；超出 `1..9999` 抛 `OverflowError` |
| `date - date` | 返回 `timedelta(days=...)` |
| `==` / `<` / ... | 仅与 `date`（不含 `datetime`）比较；与 `datetime` 排序抛 `TypeError`，相等为 `False` |
| `hash(d)` / `str(d)` / `repr(d)` | 序数哈希 / `YYYY-MM-DD` / `datetime.date(...)` |

### 2.2 `time`

构造：`time(hour=0, minute=0, second=0, microsecond=0, tzinfo=None, *, fold=0)`；范围校验失败抛 `ValueError`，`tzinfo` 非 `None`/`tzinfo` 实例抛 `TypeError`。

| 方法/属性 | 说明 |
|---|---|
| `hour` / `minute` / `second` / `microsecond` / `tzinfo` / `fold` | 只读字段 |
| `fromisoformat(s)` | 解析 `HH[:MM[:SS[.ffffff]]]`、基本形态 `HH[MM[SS]]`、可选 `Z`/`±HH[:MM[:SS]]`/`±HHMM[SS]` 偏移；非 `str` `TypeError`，非法 `ValueError` |
| `strptime(s, fmt)` | 解析时间字段；存在 `%z` 时构造固定偏移 `timezone` |
| `isoformat(timespec='auto')` | `auto`（有微秒则带 `.ffffff`，否则不带）、`hours`、`minutes`、`seconds`、`milliseconds`、`microseconds`；非法 `timespec` 抛 `ValueError` |
| `strftime(fmt)` | 以 1900-01-01 为日期基准格式化时间；`%f`/`%z`/`%Z` 脚本层处理 |
| `utcoffset()` / `dst()` / `tzname()` | naive 返回 `None`；aware 调用 `tzinfo.utcoffset(None)` / `dst(None)` / `tzname(None)` |
| `replace(hour=None, minute=None, second=None, microsecond=None, tzinfo=_MISSING, *, fold=None)` | 返回新 `time`；`tzinfo` 省略时保留，显式传 `None` 可清除时区；`fold` keyword-only |
| `==` / `<` / ... | naive 与 aware 比较：`==` 为 `False`，排序抛 `TypeError`；aware 按 `utcoffset` 调整后的时间比较 |
| `hash(t)` / `str(t)` / `repr(t)` | `_key()` 哈希 / `isoformat()` / `datetime.time(...)` |

- `time` 的 `_key()`：naive 为 `(0, 当日微秒)`；aware 为 `(1, 当日微秒 - utcoffset(None) 微秒)`。
- `time.min = 00:00:00`、`time.max = 23:59:59.999999`、`time.resolution = timedelta(microseconds=1)`。

### 2.3 `datetime`

构造：`datetime(year, month, day, hour=0, minute=0, second=0, microsecond=0, tzinfo=None, *, fold=0)`；同时校验日期/时间/tzinfo/fold。

| 方法/属性 | 说明 |
|---|---|
| `year` / `month` / `day` / `hour` / `minute` / `second` / `microsecond` / `tzinfo` / `fold` | 只读字段（继承 `date` 的日期字段，自身增加时间字段） |
| `now(tz=None)` | 当前时刻；`tz` 为 `None` 返回本地 naive，否则调用 `fromtimestamp(_time.time(), tz)` 返回 aware |
| `today()` | 当前本地 naive `datetime` |
| `utcnow()` | 当前 UTC 的 **naive** `datetime`（等价先取 UTC aware 再剥离 tzinfo） |
| `fromtimestamp(ts, tz=None)` | 时间戳 → `datetime`；`ts` 小数部分四舍五入到微秒；`tz=None` 用本地时间，`tz` 非空按 `tz.fromutc` 换算 |
| `combine(d, t, tzinfo=None)` | 合并 `date` 与 `time`；`tzinfo` 非 `None` 时覆盖 `t.tzinfo`，为 `None` 时沿用 `t.tzinfo` |
| `fromisoformat(s)` | 解析 ISO 日期/日期时间（见 §2.7）；`datetime` 允许仅日期（结果为当天 00:00:00） |
| `strptime(s, fmt)` | 解析日期时间；`%z` 生成固定偏移 `timezone`；`%f` 微秒 |
| `date()` / `time()` / `timetz()` | 取日期部分 / 无时区时间部分 / 带时区时间部分 |
| `replace(..., tzinfo=_MISSING, *, fold=None)` | 替换字段并返回新对象；`tzinfo` 省略保留、显式 `None` 清除；`fold` keyword-only |
| `isoformat(sep='T', timespec='auto')` | ISO 字符串；`sep` 可换为 `' '`；`timespec` 同 `time.isoformat` |
| `strftime(fmt)` | 格式化日期时间；`%f`/`%z`/`%Z` 脚本层处理 |
| `utcoffset()` / `dst()` / `tzname()` | naive 返回 `None`；aware 调用 `tzinfo.utcoffset(self)` / `dst(self)` / `tzname(self)`；`utcoffset` 非 `timedelta`/超 ±24h 抛异常 |
| `timetuple()` | 返回 `time.struct_time`（`tm_isdst=-1`） |
| `ctime()` | `time.asctime(self.timetuple())` |
| `timestamp()` | naive：按本地时区经 `_time.mktime` + 微秒；aware：按 UTC 绝对微秒 / 1e6 |
| `astimezone(tz=None)` | 转 aware 时区；`tz=None` 时用宿主本地时区构造固定偏移 `timezone`；naive 先按本地时间求时间戳 |
| `+ timedelta` / `- timedelta` | 返回新 `datetime`（保留 `tzinfo`/`fold`）；超范围抛 `OverflowError` |
| `datetime - datetime` | 返回 `timedelta`；naive 与 aware 混用抛 `TypeError` |
| `==` / `<` / ... | 仅与 `datetime` 比较；naive 与 aware：`==` 为 `False`、排序抛 `TypeError`；aware 按 UTC 绝对微秒比较 |
| `hash(dt)` / `str(dt)` / `repr(dt)` | `_total_us()` 哈希 / `isoformat(' ')` / `datetime.datetime(...)` |

- `datetime` 是 `date` 子类，但 `date` 的算术方法对 `datetime` 返回 `NotImplemented`，由 `datetime` 自己的 `__add__`/`__sub__` 接管。
- `datetime.min = 0001-01-01 00:00:00`、`datetime.max = 9999-12-31 23:59:59.999999`、`datetime.resolution = timedelta(microseconds=1)`。

### 2.4 `timedelta`

构造：`timedelta(days=0, seconds=0, microseconds=0, milliseconds=0, minutes=0, hours=0, weeks=0)`；所有参数可同时给，内部归一到总微秒 `_us`。

| 成员 | 说明 |
|---|---|
| `days` / `seconds` / `microseconds` | 归一化字段：`days` 可为负；`seconds` 在 `0..86399`；`microseconds` 在 `0..999999` |
| `total_seconds()` | 总秒数（`float`） |
| `bool(td)` | 总微秒非零为 `True` |
| `td + td` / `td - td` / `-td` / `abs(td)` | 时间差加减/取负/绝对值；超范围抛 `OverflowError` |
| `td * n` / `n * td` | `n` 为 `int` 或 `float`；float 结果按 round-half-even 取整微秒 |
| `td // td` / `td // n` | 时间差相除返回 `int`；除以数字返回 `timedelta` |
| `td / td` / `td / n` | 时间差相除返回 `float` 比值；除以数字返回 `timedelta`（float 取整） |
| `td % td` / `divmod(td, td)` | 余数 `timedelta` / `(int, timedelta)`；非 `timedelta` 右操作数不支持 |
| `==` / `<` / ... | 仅与 `timedelta` 比较；与其它类型比较抛 `TypeError`（`==` 为 `False`） |
| `hash(td)` / `str(td)` / `repr(td)` | 总微秒哈希 / `D day(s), HH:MM:SS[.ffffff]` / `datetime.timedelta(...)` |
| 类属性 | `min`（`-999999999` 天）、`max`（`999999999` 天 23:59:59.999999）、`resolution`（1 微秒） |

- 负时间差的字符串按 CPython 归一化显示，例如 `timedelta(hours=-1)` 显示为 `-1 day, 23:00:00`。
- 构造/算术超出 `±999999999` 天抛 `OverflowError`。

### 2.5 `tzinfo` 与 `timezone`

**`tzinfo` 基类**：

| 方法 | 说明 |
|---|---|
| `utcoffset(dt)` | 子类必须覆写；基类抛 `NotImplementedError` |
| `dst(dt)` | 子类可覆写；基类抛 `NotImplementedError` |
| `tzname(dt)` | 子类可覆写；基类抛 `NotImplementedError` |
| `fromutc(dt)` | 默认实现：要求 `dt.tzinfo is self`，返回 `dt + self.utcoffset(dt)` |

**`timezone(offset, name=None)`**：

- `offset` 必须是 `timedelta`，且严格在 `(-24h, +24h)` 内（`<= -24h` 或 `>= 24h` 抛 `ValueError`）；`name` 为 `str` 或 `None`，否则 `TypeError`。
- `utcoffset(dt=None)` 返回 `timedelta`；`dst(dt=None)` 恒 `None`；`tzname(dt=None)` 返回 `name`（未提供时返回 `str(self)`）。
- 相等/哈希只按偏移比较（名称不参与相等）；`str` 输出 `UTC`、`UTC+08:00`、`UTC+05:30`、`UTC-07:00` 等；`repr` 为 `datetime.timezone(datetime.timedelta(seconds=...)[, name])`。
- `timezone.utc` 是零偏移单例；模块级 `UTC` 与 `timezone.utc` 是同一对象。

**`IsoCalendarDate`**：属性 `year`、`week`、`weekday`；`len` 为 3、可迭代/下标/切片；与 `IsoCalendarDate` 或 `tuple` 比较值；`hash` 为三元组哈希；`repr` 为 `datetime.IsoCalendarDate(year=..., week=..., weekday=...)`。

### 2.6 模块级函数与额外接口

- `datetime.now(tz=None)` → `datetime.datetime.now(tz)`
- `datetime.fromtimestamp(ts, tz=None)` → `datetime.datetime.fromtimestamp(ts, tz)`
- `datetime.UTC` → `timezone.utc`

> 这两个模块级 `now`/`fromtimestamp` 是本仓额外提供的便捷函数；CPython 通常直接调用 `datetime.datetime.now` / `datetime.datetime.fromtimestamp`。

### 2.7 ISO 解析、`strftime` 与 `strptime`

**`fromisoformat` 支持范围：**

- 日期：`YYYY-MM-DD`、基本形态 `YYYYMMDD`；
- 时间：`HH[:MM[:SS[.ffffff]]]`（小数秒 1–6 位，也接受 `,` 分隔）或基本形态 `HH[MM[SS[.ffffff]]]`；
- 时区偏移：`Z`/`z`（`timezone.utc`）、`±HH[:MM[:SS]]`、`±HHMM[SS]`；
- `datetime.fromisoformat` 接受日期 + 可选时间（`T`/`t`/空格分隔），也接受仅日期（当天 00:00:00）；`date.fromisoformat` 只接受日期；`time.fromisoformat` 只接受时间；
- 不接受周日期、异常分隔符组合、超过 6 位的小数秒；非法输入抛 `ValueError`，非 `str` 抛 `TypeError`。

**`strftime` 指令要点：**

- `%f`：6 位微秒（脚本层替换）；
- `%z`：aware 输出无冒号偏移（如 `+0800`）；naive 输出空串；
- `%Z`：aware 取 `tzname()`；naive 输出空串；
- 其余指令（`%Y` `%m` `%d` `%H` `%M` `%S` `%j` `%w` `%a` `%A` `%b` `%B` `%p` `%%` 等）由 `_time.strftime`/libc 处理；`%a/%A/%b/%B/%p` 依赖平台 locale。

**`strptime` 指令要点：**

- 复用 `time._strptime_fields`：支持 `%Y`（恰 4 位）、`%y`（恰 2 位）、`%m`/`%d`、`%H`/`%I`/`%M`/`%S`、`%f`（1–6 位）、`%j`、`%w`、`%a`/`%A`/`%b`/`%B`（英文名）、`%p`、`%z`、`%Z`、`%%`；
- `%z` 解析为固定偏移 `timezone` 并赋给结果的 `tzinfo`；`%f` 作为微秒；`%Y/%y/%m/%d` 等位数/范围校验失败抛 `ValueError`；
- 不支持 `%s/%c/%x/%X/%U/%W/%V/%G/%u` 等组合/本地化指令。

---

## 3. 使用示例

> 以下示例在 `build/pylua.exe` 上运行验证；涉及当前时间/本地时区的示例只断言类型或使用固定 UTC/固定偏移，避免依赖机器时区。

### 3.1 `date`：构造、序数、ISO 与算术

```python
import datetime as dt

d = dt.date(2023, 11, 15)
print(repr(d), str(d), d.isoformat())
# => datetime.date(2023, 11, 15) 2023-11-15 2023-11-15
print(d.year, d.month, d.day, d.toordinal(), dt.date.fromordinal(d.toordinal()))
# => 2023 11 15 738839 2023-11-15
print(d.weekday(), d.isoweekday(), d.isocalendar(), tuple(d.isocalendar()))
# => 2 3 datetime.IsoCalendarDate(year=2023, week=46, weekday=3) (2023, 46, 3)
print(tuple(d.timetuple()), d.ctime())
# => (2023, 11, 15, 0, 0, 0, 2, 319, -1) Wed Nov 15 00:00:00 2023
print(dt.date.fromisoformat('2023-11-15'), dt.date.fromisoformat('20231115'),
      dt.date.strptime('2023-11-15', '%Y-%m-%d'))
# => 2023-11-15 2023-11-15 2023-11-15
print(d.replace(year=2024), d + dt.timedelta(days=1), d - dt.timedelta(days=1),
      d - dt.date(2023, 11, 1))
# => 2024-11-15 2023-11-16 2023-11-14 14 days, 0:00:00
print(dt.date.min, dt.date.max, dt.date.resolution)
# => 0001-01-01 9999-12-31 1 day, 0:00:00
```

- `date` 的 `+`/`-` 只使用 `timedelta.days`（整天）；`date - date` 返回 `timedelta`。
- `date` 与 `datetime` 不能比较排序：`date(2023,11,15) < datetime(...)` 抛 `TypeError`，`==` 为 `False`。

### 3.2 `time`：时刻、`timespec` 与 ISO

```python
import datetime as dt

t = dt.time(6, 13, 20, 123456)
print(repr(t), str(t), t.isoformat())
# => datetime.time(6, 13, 20, 123456) 06:13:20.123456 06:13:20.123456
for spec in ('auto', 'hours', 'minutes', 'seconds', 'milliseconds', 'microseconds'):
    print(spec, t.isoformat(spec))
# => auto 06:13:20.123456
# => hours 06
# => minutes 06:13
# => seconds 06:13:20
# => milliseconds 06:13:20.123
# => microseconds 06:13:20.123456
print(t.strftime('%H:%M:%S.%f %z %Z %% %p'))
# => 06:13:20.123456   % AM
print(repr(t.replace(hour=1, microsecond=0)))
# => datetime.time(1, 13, 20)

print(dt.time.fromisoformat('06:13:20.123456'),
      dt.time.fromisoformat('06:13:20+08:00'),
      dt.time.fromisoformat('06:13:20Z'))
# => 06:13:20.123456 06:13:20+08:00 06:13:20+00:00
print(dt.time.min, dt.time.max, dt.time.resolution)
# => 00:00:00 23:59:59.999999 0:00:00.000001
print(dt.time.strptime('06:13:20.250', '%H:%M:%S.%f'))
# => 06:13:20.250000
```

- `time.replace(tzinfo=None)` 可显式清除时区；省略 `tzinfo` 则保留原时区。
- 带时区的 `time` 在 `isoformat()` 中通过 `tzinfo.utcoffset(None)` 生成偏移后缀。

### 3.3 `timezone`、`UTC` 与 aware 时间

```python
import datetime as dt

tz = dt.timezone(dt.timedelta(hours=5, minutes=30))
tzs = dt.timezone(dt.timedelta(seconds=90))
print(tz, tzs, repr(tz), tz.dst(None), tz.tzname(None))
# => UTC+05:30 UTC+00:01:30 datetime.timezone(datetime.timedelta(seconds=19800)) None UTC+05:30
print(tz == dt.timezone(dt.timedelta(hours=5, minutes=30)))
# => True
print(dt.timezone(dt.timedelta(hours=5), 'X').tzname(None),
      repr(dt.timezone(dt.timedelta(hours=5), 'X')))
# => X datetime.timezone(datetime.timedelta(seconds=18000), 'X')

ta = dt.time(6, 13, 20, 123456, tzinfo=tz)
print(repr(ta), str(ta), ta.isoformat(), ta.utcoffset(), ta.dst(), ta.tzname())
# => datetime.time(6, 13, 20, 123456, tzinfo=datetime.timezone(datetime.timedelta(seconds=19800))) 06:13:20.123456+05:30 06:13:20.123456+05:30 5:30:00 None UTC+05:30

print(dt.UTC is dt.timezone.utc, dt.timezone.utc.utcoffset(None))
# => True 0:00:00
```

- `timezone` 偏移必须严格在 `(-24h, +24h)`：`timezone(timedelta(hours=24))` 抛 `ValueError`；非 `timedelta` 参数抛 `TypeError`。
- `timezone` 相等/哈希只按偏移比较；`name` 不参与相等。

### 3.4 `datetime`：构造、ISO、组合与替换

```python
import datetime as dt

x = dt.datetime(2023, 11, 15, 6, 13, 20, 123456)
print(x.isoformat(), x.isoformat(' '), x.isoformat(timespec='minutes'),
      x.isoformat(timespec='milliseconds'))
# => 2023-11-15T06:13:20.123456 2023-11-15 06:13:20.123456 2023-11-15T06:13 2023-11-15T06:13:20.123
print(repr(x.date()), repr(x.time()), repr(x.timetz()))
# => datetime.date(2023, 11, 15) datetime.time(6, 13, 20, 123456) datetime.time(6, 13, 20, 123456)

d = dt.date(2023, 11, 15)
t = dt.time(6, 13, 20, 123456)
print(dt.datetime.combine(d, t))
# => 2023-11-15 06:13:20.123456
print(repr(x.replace(year=2024, tzinfo=dt.timezone.utc)))
# => datetime.datetime(2024, 11, 15, 6, 13, 20, 123456, tzinfo=datetime.timezone.utc)

print(repr(dt.datetime.strptime('2023-11-15 06:13:20.250', '%Y-%m-%d %H:%M:%S.%f')))
# => datetime.datetime(2023, 11, 15, 6, 13, 20, 250000)
print(repr(dt.datetime.strptime('2023-11-15T06:13:20+0530', '%Y-%m-%dT%H:%M:%S%z')))
# => datetime.datetime(2023, 11, 15, 6, 13, 20, tzinfo=datetime.timezone(datetime.timedelta(seconds=19800)))

print(repr(dt.datetime.fromisoformat('2023-11-15T06:13:20.123456')),
      repr(dt.datetime.fromisoformat('2023-11-15 06:13:20+05:30')))
# => datetime.datetime(2023, 11, 15, 6, 13, 20, 123456) datetime.datetime(2023, 11, 15, 6, 13, 20, tzinfo=datetime.timezone(datetime.timedelta(seconds=19800)))
print(repr(dt.datetime.fromisoformat('2023-11-15T06:13:20Z')))
# => datetime.datetime(2023, 11, 15, 6, 13, 20, tzinfo=datetime.timezone.utc)

print(x.ctime(), tuple(x.timetuple()))
# => Wed Nov 15 06:13:20 2023 (2023, 11, 15, 6, 13, 20, 2, 319, -1)
print(x.isocalendar(), x.isoweekday(), x.toordinal())
# => datetime.IsoCalendarDate(year=2023, week=46, weekday=3) 3 738839
print(dt.datetime.min, dt.datetime.max, dt.datetime.resolution)
# => 0001-01-01 00:00:00 9999-12-31 23:59:59.999999 0:00:00.000001
```

- `combine(d, t, tzinfo=...)`：`tzinfo` 非 `None` 时覆盖 `t.tzinfo`；`tzinfo=None` 时沿用 `t.tzinfo`（不能通过传 `None` 清除 `t` 的时区）。
- `datetime.replace(tzinfo=None)` 可清除时区；省略 `tzinfo` 则保留。

### 3.5 `datetime` 算术、比较与时区换算

```python
import datetime as dt

x = dt.datetime(2023, 11, 15, 6, 13, 20, 123456)
print((x + dt.timedelta(days=1)).isoformat(),
      (x + dt.timedelta(days=1) - x).days)
# => 2023-11-16T06:13:20.123456 1

u = dt.datetime.fromtimestamp(1700000000, dt.timezone.utc)
k = dt.datetime.fromtimestamp(1700000000, dt.timezone(dt.timedelta(hours=8)))
print(u, k)
# => 2023-11-14 22:13:20+00:00 2023-11-15 06:13:20+08:00
print(int(u.timestamp()) == 1700000000, int(k.timestamp()) == 1700000000)
# => True True

print(repr(x.replace(tzinfo=dt.timezone.utc).astimezone(dt.timezone(dt.timedelta(hours=5, minutes=30)))))
# => datetime.datetime(2023, 11, 15, 11, 43, 20, 123456, tzinfo=datetime.timezone(datetime.timedelta(seconds=19800)))

print(isinstance(x, dt.date), dt.date(2023, 11, 15) == x, x == dt.date(2023, 11, 15))
# => True False False
print(repr(dt.datetime(2023, 1, 2, fold=1)), dt.datetime(2023, 1, 2, fold=1).fold)
# => datetime.datetime(2023, 1, 2, 0, 0, fold=1) 1
```

naive/aware 混用与 `date`/`datetime` 混用：

```python
import datetime as dt

x = dt.datetime(2023, 11, 15, 6, 13, 20)
u = dt.datetime(2023, 11, 15, 6, 13, 20, tzinfo=dt.timezone.utc)
for label, fn in (
    ('naive<aware', lambda: x < u),
    ('naive-aware', lambda: x - u),
    ('date<datetime', lambda: dt.date(2023, 11, 15) < x),
):
    try:
        fn()
        print(label, 'ok')
    except Exception as e:
        print(label, type(e).__name__)
# => naive<aware TypeError
# => naive-aware TypeError
# => date<datetime TypeError
```

- aware `datetime` 的比较/相减按 UTC 绝对微秒换算；naive 与 aware 不混算。
- `datetime.now(tz=None)`/`today()` 使用本地时区；需要稳定跨机结果请显式使用 `timezone.utc` 或固定偏移 `timezone`。

### 3.6 `timedelta`：归一化、算术与字符串

```python
import datetime as dt

td = dt.timedelta(days=1, hours=2, minutes=3)
print(td, dt.timedelta(0), dt.timedelta(hours=-5), dt.timedelta(weeks=2, days=1))
# => 1 day, 2:03:00 0:00:00 -1 day, 19:00:00 15 days, 0:00:00
print(dt.timedelta(milliseconds=1500), dt.timedelta(microseconds=1500000))
# => 0:00:01.500000 0:00:01.500000
print(dt.timedelta(days=1, seconds=2).total_seconds(), dt.timedelta(hours=-1).total_seconds())
# => 86402.0 -3600.0
print(td.days, td.seconds, repr(dt.timedelta(days=1, seconds=2)))
# => 1 7380 datetime.timedelta(days=1, seconds=2)

print(dt.timedelta(hours=1) + dt.timedelta(minutes=30),
      dt.timedelta(hours=1) - dt.timedelta(minutes=30))
# => 1:30:00 0:30:00
print(-dt.timedelta(hours=1), abs(dt.timedelta(hours=-1)))
# => -1 day, 23:00:00 1:00:00
print(dt.timedelta(minutes=90) * 2, 2 * dt.timedelta(minutes=90),
      dt.timedelta(hours=1) * 0.5)
# => 3:00:00 3:00:00 0:30:00
print(dt.timedelta(hours=1) // 4, dt.timedelta(hours=2) // dt.timedelta(minutes=30))
# => 0:15:00 4
print(dt.timedelta(microseconds=3) * 0.5 == dt.timedelta(microseconds=2),
      dt.timedelta(microseconds=5) * 0.5 == dt.timedelta(microseconds=2),
      dt.timedelta(microseconds=2) * 1.5 == dt.timedelta(microseconds=3))
# => True True True
```

- `timedelta * float` / `/ float` 按 round-half-even 取整微秒：`3 * 0.5 -> 2`、`5 * 0.5 -> 2`、`2 * 1.5 -> 3`。
- `timedelta // timedelta` 返回 `int`；`timedelta // int` 返回 `timedelta`；`timedelta / timedelta` 返回 `float` 比值。
- 负值按 CPython 归一化：`timedelta(hours=-1)` 的 `.days == -1`、`.seconds == 82800`。

### 3.7 错误与边界

```python
import datetime as dt

for label, fn in (
    ('bad-date', lambda: dt.date(2023, 2, 29)),
    ('bad-ordinal', lambda: dt.date.fromordinal(0)),
    ('bad-iso', lambda: dt.date.fromisoformat('2023-11-15T00:00')),
    ('bad-hour', lambda: dt.time(24)),
    ('bad-us', lambda: dt.time(0, 0, 0, 1000000)),
    ('bad-tz', lambda: dt.datetime(2023, 1, 1, tzinfo=1)),
    ('bad-timespec', lambda: dt.datetime(2023, 1, 1).isoformat(timespec='bad')),
    ('bad-strptime', lambda: dt.datetime.strptime('2023-13-01', '%Y-%m-%d')),
):
    try:
        fn()
        print(label, 'ok')
    except (ValueError, TypeError) as e:
        print(label, type(e).__name__)
# => bad-date ValueError
# => bad-ordinal ValueError
# => bad-iso ValueError
# => bad-hour ValueError
# => bad-us ValueError
# => bad-tz TypeError
# => bad-timespec ValueError
# => bad-strptime ValueError
```

- 年份/月/日/时/分/秒/微秒越界、`fold` 非 0/1、非法 `timespec`/ISO 串/格式串均抛 `ValueError`。
- `tzinfo` 非 `None` 且非 `tzinfo` 子类、非 `str` 的 ISO 输入等抛 `TypeError`。
- `combine(d, t, tzinfo=...)` 在 `t` 已带时区且同时传入非 `None` 的 `tzinfo` 时，直接以参数覆盖（不抛错）；`tzinfo=None` 时沿用 `t.tzinfo`。

---

## 4. 构建与验证

### 4.1 构建

`datetime` 的原生内核编入宿主，不需要 `.pil`：

- 源文件：`src/runtime/datetime_core.cpp`（`_datetime`）、`stdlib/datetime.pyl`（`datetime` 前端）；
- `_datetime` 通过 `rt_lazy_register_native_module` 在首次 `import datetime` / `import _datetime` 时注册；
- 依赖 `_time`（`stdlib/time.pyl` 导入 `_time`）；正常构建 `pylua` 即包含；
- 与 `MIMALLOC` 等构建选项无关。

### 4.2 回归测试

```bash
build\pylua.exe tests\suite\243_datetime.pyl
build\pylua.exe tests\suite\295_datetime_tz.pyl
build\pylua.exe tests\suite\518_datetime_full.pyl
build\pylua.exe tests\suite\776_audit_datetime_cmath_complex.pyl
build\pylua.exe tests\suite\893_datetime_fastpath.pyl
build\pylua.exe tests\suite\913_datetime_fastpath.pyl
build\pylua.exe tests\suite\927_datetime_fastpath.pyl
```

当前 Windows 构建实跑均通过，输出与各自 `.out` 基线一致：

| 用例 | 覆盖点 |
|---|---|
| `243_datetime.pyl` | `timedelta` 构造/字符串/算术、`timezone`、`datetime` 构造/属性/比较、`fromtimestamp`/`timestamp`、算术、aware、`fromisoformat` |
| `295_datetime_tz.pyl` | aware 墙钟/时间戳一致性、`timezone`/`datetime` str 秒/微秒、字段校验、`timedelta × float` round-half-even |
| `518_datetime_full.pyl` | `date`/`time`/`datetime`/`timezone` 完整 API、`isoformat`/`fromisoformat`、`strftime`/`strptime`、`combine`/`replace`、`isocalendar`、`astimezone`、`fold`、错误路径 |
| `776_audit_datetime_cmath_complex.pyl` | 只读属性、负时间戳本地时间、`hash` 稳定性（另含 complex/cmath 断言） |
| `893/913/927_datetime_fastpath.pyl` | 原生字段 GETFIELD、±1 天加减、月末/年末/闰年边界、`fold`/`tzinfo` 保留、越界 `OverflowError`、热路径循环 |

快速自检：

```python
import datetime as dt

print(dt.date(2024, 2, 29).isoformat(), dt.date(2024, 2, 29).isocalendar())
print(dt.datetime(2023, 11, 15, 6, 13, 20).isoformat())
print(dt.timedelta(hours=1, minutes=30).total_seconds())
print(dt.timezone(dt.timedelta(hours=8)).utcoffset(None))
```

当前构建输出：

```text
2024-02-29 datetime.IsoCalendarDate(year=2024, week=9, weekday=4)
2023-11-15T06:13:20
5400.0
8:00:00
```

---

## 5. 限制与注意事项

### 5.1 与 CPython 的偏差

- **时区范围**：只有固定偏移 `timezone` 与自定义 `tzinfo` 子类；无 `zoneinfo`/IANA 数据库、无 DST 规则引擎；`fold` 仅存储，不参与夏令时折叠消歧。
- **`strftime`**：`%a/%A/%b/%B/%p` 依赖平台 locale；naive 的 `%z/%Z` 输出空串；`%f`/`%z`/`%Z` 由脚本层处理（`%z` 无冒号，如 `+0800`）。
- **`fromisoformat`**：覆盖常用扩展/基本形态（日期/时间/偏移/`Z`/1–6 位小数秒），未覆盖周日期、异常分隔符组合、超过 6 位小数秒；`datetime.fromisoformat` 接受仅日期（当天 00:00:00）。
- **缺失接口**：无 `datetime.__format__`、无 `fromisocalendar`、无模块级 `MINYEAR`/`MAXYEAR`；无 `tzinfo.fromutc` 之外的高级时区协议扩展。
- **类型实现**：`datetime`/`timedelta` 是原生类型（脚本方法经 `_adopt_type` 注入），`date`/`time`/`tzinfo`/`timezone`/`IsoCalendarDate` 是脚本类；`datetime` 是 `date` 子类，`date == datetime` 为 `False`、排序为 `TypeError`。
- **自定义 `tzinfo`**：`datetime.utcoffset()` 调用 `tzinfo.utcoffset(self)`；`fromtimestamp(ts, tz)` 通过 `tz.fromutc(base)` 换算；`time` 的 `utcoffset()` 调用 `tzinfo.utcoffset(None)`。
- **`combine` 的 `tzinfo` 语义**：`combine(d, t, tzinfo=x)` 在 `x` 非 `None` 时覆盖 `t.tzinfo`；`x is None` 时沿用 `t.tzinfo`（不能用 `tzinfo=None` 显式清除 `t` 的时区）。
- **`timedelta` 精度**：微秒级；float 乘除按 round-half-even 取整；超出 `±999999999` 天抛 `OverflowError`；`%`/`divmod` 只支持 `timedelta` 右操作数。

### 5.2 语义注意事项

- **naive 与 aware**：`datetime.now()`/`today()`/`utcnow()` 均为 naive（`utcnow()` 是 UTC 墙钟）；`now(tz)`/`fromtimestamp(ts, tz)` 为 aware；naive 与 aware 不能排序/相减（`TypeError`），`==` 为 `False`。
- **`timestamp()`**：naive 按宿主本地时区解释（`_time.mktime`），aware 按 UTC 绝对微秒换算；极端年份/平台 `time_t` 范围可能失败。
- **`fromtimestamp()` 微秒**：小数秒按 ±0.5 四舍五入到微秒；负时间戳也支持（Windows 走 `FILETIME` 路径）。
- **`date` 算术**：`date ± timedelta` 只使用 `timedelta.days`（整天），不足一天的部分被忽略；需要精确时刻请用 `datetime`。
- **`time` 比较**：naive 与 aware 相等为 `False`、排序 `TypeError`；aware `time` 的偏移通过 `tzinfo.utcoffset(None)` 获取，不支持随日期变化的 DST 偏移。
- **`timezone` 名称**：`name` 只影响 `tzname()`/`repr`，不参与 `==`/`hash`；`timezone.utc` 与 `UTC` 是同一对象。
- **`isoformat(timespec=...)`**：支持 `auto`/`hours`/`minutes`/`seconds`/`milliseconds`/`microseconds`；`date` 无 `timespec` 参数。
- **`strftime`/`strptime`**：`strptime` 的 `%Y` 必须恰 4 位、`%y` 必须恰 2 位；英文星期/月份名固定；`%z` 解析成固定偏移 `timezone`；`%Z` 只消耗字母名并忽略；不支持 `%c/%x/%X/%U/%W/%V/%G/%u/%s`。
- **线程/跨 VM**：日期时间值是 VM 内 GC 对象，不要跨 VM 直接共享；跨线程请使用 ISO 字符串或 Unix 时间戳。

### 5.3 性能与实现提示

- `datetime` 字段读取、±1 天加减、ISO 19 字符解析/格式化走原生热路径；普通算术/时区换算仍会经过脚本方法，极端年份/超范围回退脚本 big-int 路径。
- 高频循环中避免重复构造 `timezone` 对象；固定偏移可复用同一 `timezone` 实例。
- 需要与 CPython 对拍时，优先使用固定时间戳、UTC/固定偏移时区，避免依赖宿主本地时区和 locale。

---

## 6. 相关文档

- [time 模块](time.md)：`_time`、`struct_time`、`strptime` 指令与阻塞睡眠
- [标准库说明](../标准库说明.md)：`_datetime` 与 `datetime` 的分层与模块清单
- [已知问题](../已知问题.md)：`datetime`/`time` 偏差清单
- [语言规范](../语言规范.md)：数值与对象模型
- 源码：`stdlib/datetime.pyl`、`src/runtime/datetime_core.cpp`、`stdlib/time.pyl`、`src/runtime/stdlib_time.cpp`

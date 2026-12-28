# datetime 模块（原生内核 `_datetime` + 脚本前端 `datetime`）设计与使用说明

> 原生内核：`_datetime`，源码 `src/runtime/datetime_core.cpp`，惰性注册
> 脚本前端：`stdlib/datetime.pyl`
> 相关：[time](time.md)、`calendar`（标准库）、[已知问题](../已知问题.md)

## 1. 定位与设计

`datetime` 采用“**原生数值热路径 + 脚本完整 API/校验**”：

- **`_datetime` 原生内核**：
  - 原生类型：`PK_DATETIME`（`datetime`）与 `PK_TIMEDELTA`（`timedelta`）；方法 `isoformat()`、`total_seconds()`；类方法 `datetime.fromisoformat()`；
  - 热路径函数（纯 int64 微秒运算，超范围返回 `None` 回退脚本 big-int 路径）：
    - `add_wall(y,mo,d,h,mi,s,us,delta_us)` → 7 元组或 `None`；
    - `total_us(y,mo,d,h,mi,s,us)`、`diff_us(...)`；
    - `parse_iso19` / `fmt_iso`：ISO-8601 19 字符形态解析/格式化；
    - `_new_timedelta_us`、`_mk_datetime`、`_dt_add`、`_dt_sub`、`_adopt_type`、`_bind_datetime`、`_set_attr` 等内部构造/绑定辅助；
  - 日期算法采用 proleptic Gregorian（Howard Hinnant 的 `days_from_civil`/`civil_from_days`），年份范围 `1..9999`；超范围抛 `OverflowError` 或回退脚本路径；
  - 脚本层 `datetime` 类绑定原生 `datetime`/`timedelta` 底座（`_bind_datetime`），因此 `isinstance`/类型名/方法分发统一。
- **`datetime` 脚本前端**：
  - 完整类型：`date`、`time`、`datetime`、`timedelta`、`tzinfo`、`timezone`、`IsoCalendarDate`、`UTC`；
  - 方法：`isoformat`/`fromisoformat`/`strftime`/`strptime`/`combine`/`replace`/`isocalendar`/`astimezone`/`timetuple`/`toordinal`/`fromordinal`/`timestamp`/`utcoffset`/`dst`/`tzname`/`weekday`/`isoweekday` 等；
  - 校验：日期/时间字段范围、时区对象协议；非法值抛 `ValueError`；
  - `%f/%z` 解析/格式化通过 `time._strptime_fields` 补足；`strftime` 的 `%f` 等脚本处理；
  - `timezone` 只支持固定偏移（`timedelta`）与可选名称；无 `zoneinfo`/IANA 时区数据库；
  - 时间算术：`date/datetime ± timedelta`、`datetime - datetime`、`timedelta` 乘除/取模/比较等；
  - `datetime.now(tz=None)`/`today()`/`utcnow()`/`fromtimestamp`/`combine` 等。

## 2. 接口概览

| 类型 | 说明 |
|---|---|
| `date(year, month, day)` | 公历日期；`today/fromtimestamp/fromordinal/fromisoformat/strptime/replace/isoformat/weekday/isoweekday/isocalendar/toordinal/timetuple/strftime` |
| `time(hour=0, minute=0, second=0, microsecond=0, tzinfo=None, fold=0)` | 时间；`isoformat/strftime/fromisoformat/strptime/replace/utcoffset/dst/tzname` |
| `datetime(year, month, day, hour=0, ..., tzinfo=None, fold=0)` | 日期时间；`now/today/utcnow/fromtimestamp/combine/fromisoformat/strptime/date/time/timetz/replace/isoformat/strftime/astimezone/timestamp/timetuple/ctime/utcoffset/dst/tzname` |
| `timedelta(days=0, seconds=0, microseconds=0, milliseconds=0, minutes=0, hours=0, weeks=0)` | 时间差；`total_seconds()`、算术/比较/取模 |
| `tzinfo` / `timezone(offset, name=None)` | 时区基类/固定偏移时区 |
| `IsoCalendarDate` | `isocalendar()` 返回的年/周/日三元组 |
| `MINYEAR/MAXYEAR`、`UTC` | 常量 |

## 3. 使用示例

```python
import datetime

d = datetime.date(2024, 2, 29)
print(d.isoformat(), d.year, d.weekday())

dt = datetime.datetime(2024, 1, 2, 3, 4, 5, 123456)
print(dt.isoformat())
print(dt.strftime('%Y-%m-%d %H:%M:%S.%f'))
print(datetime.datetime.fromisoformat('2024-02-29T12:30:45').hour)

delta = datetime.timedelta(days=1, seconds=30)
print(delta.total_seconds(), (dt + delta).day)

print((datetime.date(2024, 3, 1) - datetime.date(2024, 2, 28)).days)

tz = datetime.timezone(datetime.timedelta(hours=8))
aware = datetime.datetime(2024, 1, 1, 0, 0, tzinfo=tz)
print(aware.isoformat(), aware.utcoffset().total_seconds())

print(datetime.date(2024, 1, 1).isocalendar()[0])
```

预期输出：

```
2024-02-29 2024 3
2024-01-02T03:04:05.123456
2024-01-02 03:04:05.123456
12
86430.0 3
2
2024-01-01T00:00:00+08:00 28800.0
2024
```

## 4. 限制与注意事项

- **时区范围**：只提供 `timezone` 固定偏移与自定义 `tzinfo` 子类；无 IANA `zoneinfo` 数据库、无夏令时规则引擎；跨时区转换需显式构造偏移或自定义 `tzinfo`。
- **范围**：年份 `1..9999`；超范围日期构造/算术抛 `ValueError`/`OverflowError`；原生热路径超 int64 会回退脚本 big-int 路径（结果仍按范围校验）。
- **`%f`/`%z`**：`datetime.strftime/strptime` 在脚本层处理 `%f`/`%z`，不依赖平台 `strftime`；`time.strftime` 的 `%f` 不保证支持（见 [time](time.md)）。
- **`fold`**：构造/属性提供，但无完整 DST 折叠语义（无 IANA 时区）；固定偏移下无影响。
- **`timestamp()`**：按系统本地时区/UTC 转换，边界时间戳依赖平台 `time_t`；跨平台极端年份可能失败。
- **`fromisoformat`**：支持常见 ISO-8601 日期/时间/偏移格式（含 `T`/空格、`Z`、`±HH:MM` 等）；非标准/超长分数秒/周日期等按实现可能拒绝。
- **`timedelta` 精度**：微秒级；大数乘除可能溢出（抛 `OverflowError`）。
- **与 CPython 偏差**：`date/time/datetime` 为脚本类 + 原生底座，部分内部属性/方法名可能不同；`datetime.now()` 等使用本仓 `_time` 底座。
- **线程**：类型对象属于创建 VM；不可跨 VM 线程传值对象；跨线程请序列化为字符串/时间戳。

## 5. 相关文档

- [time 模块](time.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)（datetime 偏差清单）
- [语言规范：数值与对象](../语言规范.md)

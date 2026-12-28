# time 模块使用说明及示例

> 模块名：`time`（脚本前端 `stdlib/time.pyl`）+ `_time`（内置原生内核 `src/runtime/stdlib_time.cpp`）
> 分层：原生系统调用底座 + 脚本 `struct_time` / `strptime` / `asctime` / `ctime`
> 回归用例：`tests/suite/509_time_struct.pyl`、`794_audit_stdlib_time_roll.pyl`、`776_audit_datetime_cmath_complex.pyl`（时间部分）
> 相关：[datetime](datetime.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[asyncio 使用说明](../asyncio使用说明与示例.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import time
  ▼
stdlib/time.pyl                    脚本前端
  │  struct_time 类型（9 字段序列 + 属性 + 短键兼容）
  │  localtime/gmtime/mktime/strftime 包装
  │  strptime（纯脚本解析器，支持 %f/%z 等）
  │  asctime / ctime（纯脚本格式化）
  │  _strptime_fields（供 datetime 复用）
  ▼
_time 内置原生模块               src/runtime/stdlib_time.cpp（惰性注册）
  │  time / time_ns / clock / monotonic / sleep
  │  localtime / gmtime / mktime / strftime
  │  日期交换格式：9 元组
  │  (year, mon, mday, hour, min, sec, wday, yday, isdst)
  ▼
操作系统 / libc（系统时钟、本地时区、线程安全时间拆分）
```

- **`_time` 原生内核**：只做与操作系统/`libc` 强相关的薄操作。`time`/`time_ns`/`monotonic`/`clock` 读时钟，`sleep` 阻塞睡眠，`localtime`/`gmtime` 把 Unix 时间戳拆成 9 元组，`mktime` 把本地时间 9 元组还原为时间戳，`strftime` 调 libc 格式化。
- **脚本前端 `time`**：定义 `struct_time` 真类型（不是 tuple 子类），提供 `strptime` 纯脚本解析器、`asctime`/`ctime`、`strftime` 包装与内部 `_strptime_fields`。`datetime` 模块复用 `time._strptime_fields` 解析 `%f`/`%z` 等字段。
- **9 元组约定**：`wday` 为 **周一 = 0**（与 CPython `struct_time.tm_wday` 一致；传给 `strftime` 时原生层内部转换为 libc 的周日 = 0 约定），`yday` 为 1-based，`isdst` 为 `0/1/-1`（-1 表示未知）。
- **线程安全**：`localtime`/`gmtime` 在 Windows 使用 `localtime_s`/`gmtime_s`，POSIX 使用 `localtime_r`/`gmtime_r`，写入调用方缓冲，不返回进程级静态缓冲；多 VM 线程并发调用互不干扰。Windows 对负时间戳（1970 前）走 `FILETIME → SYSTEMTIME` 路径，支持历史日期（1601 年起）。
- **阻塞语义**：`time.sleep(sec)` 阻塞当前 **OS 线程**；Fiber/协程任务中应使用 `greenthread.sleep` 或 `asyncio.sleep`，不要在协作任务中调用 `time.sleep`。
- **状态归属**：`_time` 函数无每 VM 可变状态；`struct_time` 对象属于调用 VM 的 GC 堆，跨 VM 请传时间戳/字符串。

### 1.2 错误与边界

- `sleep(sec)`：非正数或 `NaN` 归零；大于 3600 秒钳制到 3600 秒（防滥用），返回 `None`。
- `localtime`/`gmtime`：`secs` 参数必须是整数（float 抛 `TypeError`）；超出平台 `time_t` 可表示范围抛 `ValueError('timestamp out of range')`。
- `strftime`：格式串必须为 `str`；内嵌 NUL 抛 `ValueError('embedded null character')`；非法 `%` 指令在 libc 返回 `EINVAL` 时抛 `ValueError('Invalid format string')`；输出缓冲动态扩容，增长上限约 16 MiB。Windows 下要求年份在 `[1, 9999]`。
- `mktime`：接受至少 6 个字段的 9 序列（`struct_time`/`tuple`/`list`），返回 `float`；字段过界或 libc 失败由 libc/包装层报错。
- `strptime`：格式不匹配、非法字段、未消费完的尾随字符抛 `ValueError`；参数非 `str` 抛 `TypeError`。

---

## 2. 接口

### 2.1 `time` 模块导出

| 接口 | 返回/行为 |
|---|---|
| `time()` | 当前 Unix 时间戳（秒，`float`；系统时钟，可能回跳） |
| `time_ns()` | 当前 Unix 时间戳（纳秒，`int`；系统时钟） |
| `monotonic()` | 单调递增时钟（秒，`float`；`steady_clock`，不受系统时间调整影响） |
| `clock()` | 调用 C `clock()/CLOCKS_PER_SEC` 的处理器时间近似（语义随平台 CRT） |
| `sleep(sec)` | 阻塞当前 OS 线程 `sec` 秒；负值/NaN 归零，上限 3600 秒；返回 `None` |
| `localtime([secs])` | 本地时间 `struct_time`；无参用当前时间；`secs` 为整数 |
| `gmtime([secs])` | UTC 时间 `struct_time`；无参用当前时间；`secs` 为整数 |
| `mktime(t)` | 本地时间 9 序列 → Unix 时间戳（`float`） |
| `strftime(format[, t])` | 按 `format` 格式化；`t` 缺省用当前本地时间；返回 `str` |
| `strptime(string, format)` | 按 `format` 解析 `string`，返回 `struct_time` |
| `asctime([t])` | 9 序列 → `'Tue Nov 14 22:13:20 2023'` 形式；缺省用当前本地时间 |
| `ctime([secs])` | 等价 `asctime(localtime(secs))`；缺省用当前时间 |
| `struct_time` | 时间元组类型（见 §2.2） |

**未提供**：`perf_counter`、`process_time`、`monotonic_ns`、`perf_counter_ns`、`process_time_ns`、`tzset`、`tzname`、`timezone`、`altzone`、`daylight`、`CLOCK_*` 等 CPython 扩展接口（需要时用 `monotonic`/`time`/`time_ns` 或直接调用 `_time`）。

### 2.2 `struct_time`

`struct_time(seq)` 接受长度至少 9 的序列（`tuple`/`list`/`struct_time` 等），取前 9 项作为字段；不足 9 项抛 `TypeError`。

| 成员 | 说明 |
|---|---|
| `tm_year`、`tm_mon`、`tm_mday`、`tm_hour`、`tm_min`、`tm_sec`、`tm_wday`、`tm_yday`、`tm_isdst` | 9 个时间字段；`tm_wday` 周一 = 0，`tm_yday` 1-based，`tm_isdst` `0/1/-1` |
| `tm_zone` / `tm_gmtoff` | 本仓恒为 `None` / `0`（不提供时区名与 UTC 偏移字段） |
| `n_fields` / `n_sequence_fields` / `n_unnamed_fields` | 类属性：`11` / `9` / `0` |
| `len(t)` | `9` |
| `t[i]`、`t[a:b]` | 整数/切片下标，返回字段或元组 |
| `t['year']` 等 | **本仓扩展**：支持短键字符串下标（`year/month/day/hour/minute/second/wday/yday/isdst`）以及 `tm_*` 长键；未知键 `KeyError` |
| `iter(t)` / `tuple(t)` | 按 9 字段顺序迭代 |
| `t == other` | 与 `struct_time` 或 `tuple` 比较 9 字段值；与 `list` 比较恒 `False` |
| `hash(t)` | 9 字段元组的哈希 |
| `repr(t)` | `time.struct_time(tm_year=..., ...)` |

### 2.3 `localtime` / `gmtime` / `mktime`

- `localtime(secs)` / `gmtime(secs)`：`secs` 必须是整数；`localtime` 按宿主本地时区拆分，`gmtime` 按 UTC 拆分。返回 `struct_time`，其中 `tm_isdst` 由平台给出（`gmtime` 为 0；`localtime` 按本地规则）。
- `mktime(t)`：接受 `struct_time`、`tuple`、`list`；至少 6 个字段（年/月/日/时/分/秒），后续字段可省略；返回 `float`。本地时区按宿主规则解释，libc 会对越界字段做归一化（如 1 月 32 日 → 2 月 1 日）。
- 时区边界：`localtime`/`mktime` 使用宿主本地时区；没有 `zoneinfo`/`tzset` 动态切换；`struct_time.tm_zone` 与 `tm_gmtoff` 恒为 `None`/`0`。

### 2.4 `strftime`

```python
time.strftime(format, t=None)
```

- `format` 为 `str`；`t` 为 `struct_time`/9 序列，缺省用 `time.localtime()`。
- 原生层把 9 元组转成 `struct tm` 后调用 libc `strftime`；支持平台 libc 的常用指令（`%Y` `%m` `%d` `%H` `%M` `%S` `%j` `%w` `%a` `%A` `%b` `%B` `%p` `%%` 等），`%a/%A/%b/%B/%p` 受平台 locale 影响。
- **`%f` / `%z` / `%Z`**：原生 `_time.strftime` 走平台 `strftime`，不保证支持；需要 `%f`（微秒）或 `%z`（UTC 偏移）请使用 [datetime](datetime.md) 的 `strftime`（脚本层补足）。
- 非法 `%` 指令抛 `ValueError`；格式串内嵌 NUL 抛 `ValueError`；Windows 下年份必须在 `1..9999`。

### 2.5 `strptime`

```python
time.strptime(string, format) -> struct_time
```

纯脚本解析器，支持以下指令：

| 指令 | 说明 |
|---|---|
| `%Y` | 4 位年份（必须恰好 4 位数字） |
| `%y` | 2 位年份（必须恰好 2 位；`00..68` → `2000..2068`，`69..99` → `1969..1999`） |
| `%m` / `%d` | 月/日（1–2 位数字，带范围校验） |
| `%H` / `%I` | 24 小时制/12 小时制小时（1–2 位；`%I` 配合 `%p`） |
| `%M` / `%S` | 分/秒（1–2 位） |
| `%f` | 1–6 位微秒，右侧补零到 6 位 |
| `%j` | 1–3 位年内日序；若格式中无 `%m`/`%d`，按年份反推月/日 |
| `%w` | 星期（周日=0，周六=6；转换为 `tm_wday` 周一=0） |
| `%a` / `%A` | 英文星期缩写/全名（大小写不敏感） |
| `%b` / `%B` | 英文月份缩写/全名（大小写不敏感） |
| `%p` | `AM`/`PM`（大小写不敏感；与 `%I` 配合换算 24 小时） |
| `%z` | `Z`/`z` 或 `±HH[:MM[:SS]]` / `±HHMM[SS]`；校验范围并忽略（`struct_time` 无偏移字段） |
| `%Z` | 消耗字母时区名（忽略） |
| `%%` | 字面 `%` |

- 默认值：未指定日期时从 `1900-01-01` 起，未指定时间时为 `00:00:00`；未指定星期时按日期计算 `tm_wday`；返回的 `tm_isdst` 恒为 `-1`，`tm_zone=None`、`tm_gmtoff=0`。
- 格式中的空白匹配输入中的任意连续空白；输入剩余未消费字符抛 `ValueError('unconverted data remains: ...')`。
- 不支持 `%s`、`%c`、`%x`、`%X`、`%U`、`%W`、`%u`、`%V`、`%G` 等组合/本地化指令；遇到未知指令抛 `ValueError("'%%%s' is a bad directive in format")`。
- 非 `str` 参数抛 `TypeError`。

### 2.6 `asctime` / `ctime`

- `asctime(t=None)`：输出 `Mon Jan  1 00:00:00 1970` 形态（英文星期/月份缩写，日字段宽 2、空格填充，时间 `HH:MM:SS`，年份 4 位）；`t` 非 `struct_time` 时按 `struct_time(t)` 转换；`t` 缺省用 `localtime()`。
- `ctime(secs=None)`：`asctime(localtime(secs))`；`secs` 缺省用当前时间。

### 2.7 内部辅助（供 `datetime` 复用）

- `time._strptime_fields(string, format)`：返回 `(y, mo, d, hh, mm, ss, us, off_seconds, has_tz, wd)`，其中 `wd` 为显式星期（无则 `-1`）；`datetime.strptime`/`time.strptime` 用它获得 `%f` 微秒与 `%z` 偏移。
- `time._strptime(string, format)`：内部返回 `struct_time` 的解析函数。
- 业务代码不要依赖下划线接口；跨模块解析请使用公开的 `time.strptime` / `datetime.strptime`。

---

## 3. 使用示例

> 以下示例在 `build/pylua.exe` 上运行验证；`gmtime` 结果不受本地时区影响，`localtime`/`mktime` 数值随宿主时区变化。

### 3.1 `struct_time` 与 `gmtime`/`localtime`

```python
import time

g = time.gmtime(1700000000)
print(g)
# => time.struct_time(tm_year=2023, tm_mon=11, tm_mday=14, tm_hour=22, tm_min=13, tm_sec=20, tm_wday=1, tm_yday=318, tm_isdst=0)

print(type(g).__name__, len(g), g.n_fields, g.n_sequence_fields, g.n_unnamed_fields)
# => struct_time 9 11 9 0
print(g.tm_year, g.tm_mon, g.tm_mday, g.tm_hour, g.tm_min, g.tm_sec,
      g.tm_wday, g.tm_yday, g.tm_isdst)
# => 2023 11 14 22 13 20 1 318 0
print(g[0], g[8], g[-1], g[:3], tuple(g)[7], g['year'], g['month'])
# => 2023 0 0 (2023, 11, 14) 318 2023 11
print(g == tuple(g), g == list(tuple(g)), g == (1, 2), g.tm_zone, g.tm_gmtoff)
# => True False False None 0

loc = time.localtime(0)
print(loc.tm_year, loc.tm_mon, loc.tm_mday, loc.tm_wday)
# 随宿主本地时区变化（例如 UTC 环境为 1970 1 1 3）
print(time.gmtime(-1).tm_year, time.gmtime(-1).tm_mon, time.gmtime(-1).tm_mday)
# => 1969 12 31
```

- `struct_time` 不是 `tuple` 子类，但可与 `tuple` 比较/迭代；与 `list` 比较恒 `False`。
- `g['year']` 是本仓扩展（CPython 只支持整数/切片下标）。

### 3.2 `strftime` / `asctime` / `ctime` / `mktime`

```python
import time

g = time.gmtime(1700000000)
print(time.strftime('%Y-%m-%d %H:%M:%S', g))
# => 2023-11-14 22:13:20
print(time.strftime('%%Y %j', g))
# => %Y 318
print(time.asctime(g))
# => Tue Nov 14 22:13:20 2023
print(time.ctime(0) == time.asctime(time.localtime(0)))
# => True

x = 1700000000
print(int(time.mktime(time.localtime(x))) == x)
# => True
```

- `time.strftime` 的 `%a/%A/%b/%B/%p` 依赖平台 locale；`%f`/`%z` 请用 `datetime.strftime`。
- `time.mktime` 使用本地时区，返回 `float`；跨时区机器上同一本地墙钟对应的 Unix 时间戳可能不同。

### 3.3 `strptime`

```python
import time

s1 = time.strptime('2023-11-14 22:13:20', '%Y-%m-%d %H:%M:%S')
print(s1)
# => time.struct_time(tm_year=2023, tm_mon=11, tm_mday=14, tm_hour=22, tm_min=13, tm_sec=20, tm_wday=1, tm_yday=318, tm_isdst=-1)

s2 = time.strptime('Tue Nov 14 22:13:20 2023', '%a %b %d %H:%M:%S %Y')
print(s2 == s1, s2.tm_wday)
# => True 1

s3 = time.strptime('11:05 PM', '%I:%M %p')
print(s3.tm_hour, s3.tm_min)
# => 23 5

s4 = time.strptime('2023 318', '%Y %j')
print(s4)
# => time.struct_time(tm_year=2023, tm_mon=11, tm_mday=14, tm_hour=0, tm_min=0, tm_sec=0, tm_wday=1, tm_yday=318, tm_isdst=-1)

s5 = time.strptime('23-11-14 +0800', '%y-%m-%d %z')
print(s5.tm_year, s5.tm_mon, s5.tm_mday)
# => 2023 11 14
print(repr(time.strptime('', '')))
# => time.struct_time(tm_year=1900, tm_mon=1, tm_mday=1, tm_hour=0, tm_min=0, tm_sec=0, tm_wday=0, tm_yday=1, tm_isdst=-1)

print(time.strptime('Mon 2020-01-01', '%a %Y-%m-%d').tm_wday,
      time.strptime('5 2020-01-01', '%w %Y-%m-%d').tm_wday)
# => 0 4
```

错误处理：

```python
import time

for label, fn in (
    ('bad-month', lambda: time.strptime('2023-13-01', '%Y-%m-%d')),
    ('trailing', lambda: time.strptime('2023-11-14x', '%Y-%m-%d')),
    ('bad-directive', lambda: time.strptime('2023', '%c')),
    ('bad-year-width', lambda: time.strptime('5', '%Y')),
    ('type', lambda: time.strptime(1, 2)),
    ('strftime-nul', lambda: time.strftime('a\0b', time.gmtime(0))),
    ('strftime-bad', lambda: time.strftime('%Q', time.gmtime(0))),
):
    try:
        fn()
        print(label, 'ok')
    except Exception as e:
        print(label, type(e).__name__)
# => bad-month ValueError
# => trailing ValueError
# => bad-directive ValueError
# => bad-year-width ValueError
# => type TypeError
# => strftime-nul ValueError
# => strftime-bad ValueError
```

### 3.4 时钟与睡眠

```python
import time

print(type(time.time()).__name__, type(time.time_ns()).__name__)
# => float int
print(time.monotonic() >= 0.0)
# => True

t0 = time.monotonic()
time.sleep(0.01)
print(time.monotonic() >= t0)
# => True
print(time.sleep(-1))
# => None
```

- `time.sleep` 是阻塞式睡眠，会占住当前 OS 线程；Fiber/协程中请用 `greenthread.sleep` / `asyncio.sleep`。
- `time.sleep` 上限 3600 秒；超长等待请拆分或在协作调度器中实现。

---

## 4. 构建与验证

### 4.1 构建

`time` 的原生内核编入宿主，不需要 `.pil`：

- 源文件：`src/runtime/stdlib_time.cpp`（`_time`）、`stdlib/time.pyl`（`time` 前端）；
- `_time` 通过 `rt_lazy_register_native_module` 在首次 `import time` / `import _time` 时注册；
- 与 `MIMALLOC` 等构建选项无关；正常构建 `pylua` 即包含。

### 4.2 回归测试

```bash
build\pylua.exe tests\suite\509_time_struct.pyl
build\pylua.exe tests\suite\794_audit_stdlib_time_roll.pyl
build\pylua.exe tests\suite\776_audit_datetime_cmath_complex.pyl
```

当前 Windows 构建实跑均通过，输出与对应 `.out` 基线一致：

| 用例 | 覆盖点 |
|---|---|
| `509_time_struct.pyl` | `struct_time` 真类型/字段/索引/比较/repr、`strftime`、`asctime`、`ctime`、`mktime` 往返、`strptime` 常用指令与错误 |
| `794_audit_stdlib_time_roll.pyl` | `strptime` 的 `%Y`/`%y` 位数、显式 `%a`/`%w` 星期覆盖（另含 logging/zipapp 无关断言） |
| `776_audit_datetime_cmath_complex.pyl` | 负时间戳 `localtime(-1)`/`gmtime(-1)` 与 `datetime.fromtimestamp(-1)` 一致性（另含 datetime/cmath 断言） |

快速自检：

```python
import time

g = time.gmtime(1700000000)
print(g.tm_year, g.tm_mon, g.tm_mday, g.tm_wday, g.tm_yday)
print(time.strftime('%Y-%m-%d %H:%M:%S', g))
print(time.strptime('2023-11-14 22:13:20', '%Y-%m-%d %H:%M:%S').tm_wday)
```

当前构建输出：

```text
2023 11 14 1 318
2023-11-14 22:13:20
1
```

---

## 5. 限制与注意事项

- **时区**：`localtime`/`mktime` 使用宿主本地时区；不提供完整 `zoneinfo`/IANA 时区数据库，也没有 `tzset` 动态切换。`struct_time.tm_zone` 恒 `None`、`tm_gmtoff` 恒 `0`；需要时区转换请使用 [datetime](datetime.md) 的 `timezone` 固定偏移或自定义 `tzinfo`。
- **`strftime`**：走 libc，`%a/%A/%b/%B/%p` 受平台 locale 影响；`%f`/`%z` 不保证支持；非法 `%` 指令抛 `ValueError`；格式串内嵌 NUL 被拒绝；Windows 要求年份在 `[1, 9999]`。
- **`strptime`**：纯脚本解析器，仅支持 §2.5 列出的指令；不支持 `%c/%x/%X/%U/%W/%V/%G/%u/%s` 等；`%z` 只校验并忽略（`struct_time` 无偏移字段）；英文星期/月份名固定，不随 locale 变化。
- **`localtime`/`gmtime` 参数**：`secs` 只接受整数（float 抛 `TypeError`）；超出平台 `time_t` 范围抛 `ValueError`。Windows 负时间戳走 `FILETIME` 路径，支持 1601 年以来的日期。
- **`struct_time` 偏差**：是脚本类而非 `tuple` 子类；支持短键字符串下标（`g['year']`）是本仓扩展；与 `tuple` 可比较相等，与 `list` 比较为 `False`；`n_fields=11`、`n_sequence_fields=9`、`n_unnamed_fields=0`。
- **未提供的 CPython 接口**：`perf_counter`、`process_time`、`monotonic_ns`、`perf_counter_ns`、`process_time_ns`、`tzset`、`tzname`、`timezone`、`altzone`、`daylight`、`CLOCK_*` 常量等；需要高精度单调时间可用 `monotonic()`，纳秒系统时间可用 `time_ns()`。
- **`clock()`**：直接使用 C `clock()/CLOCKS_PER_SEC`，在不同 CRT/平台上含义可能不同（Windows CRT 的 `clock()` 近似墙钟）；跨平台计时建议用 `monotonic()`。
- **阻塞睡眠**：`time.sleep` 阻塞当前 OS 线程；Fiber/协程任务应使用 `greenthread.sleep`/`asyncio.sleep`，避免阻塞调度器。
- **线程与跨 VM**：`_time` 无每 VM 可变状态，多 VM 线程并发调用安全；`struct_time` 是 VM 内 GC 对象，不要跨 VM 直接传递，跨线程请传时间戳或字符串。

---

## 6. 相关文档

- [datetime 模块](datetime.md)：`date`/`time`/`datetime`/`timedelta`/`timezone`、ISO 解析、`%f`/`%z` 格式化与解析
- [标准库说明](../标准库说明.md)：`_time` 与 `time` 的分层与模块清单
- [已知问题](../已知问题.md)：`time`/`datetime` 偏差清单
- [asyncio 使用说明](../asyncio使用说明与示例.md)：`asyncio.sleep` 与阻塞睡眠的区别
- [Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)：`greenthread.sleep` 协作让出
- 源码：`stdlib/time.pyl`、`src/runtime/stdlib_time.cpp`

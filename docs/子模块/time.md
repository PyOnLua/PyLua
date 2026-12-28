# time 模块（原生内核 `_time` + 脚本前端 `time`）设计与使用说明

> 原生内核：`_time`，源码 `src/runtime/stdlib_time.cpp`，惰性注册
> 脚本前端：`stdlib/time.pyl`，导入 `time` 时加载
> 相关：`datetime`（见 [datetime.md](datetime.md)）

## 1. 定位与设计

`time` 采用“**原生系统调用底座 + 脚本类型/纯计算前端**”两层结构：

- **`_time` 原生内核**：只做与操作系统/`libc` 强相关的薄操作——`time/time_ns/clock/monotonic/sleep/localtime/gmtime/mktime/strftime`；日期交换格式为 **9 元组** `(year, mon, mday, hour, min, sec, wday, yday, isdst)`，其中 `wday` 为周一=0，`yday` 为 1-based。
- **`time` 脚本前端**：提供 `struct_time` 真类型、`strptime`、`asctime`/`ctime`、`strftime` 包装与短键下标兼容；`struct_time` 的 `tm_zone` 恒 `None`、`tm_gmtoff` 恒 `0`。
- 线程安全：`localtime`/`gmtime` 使用 `localtime_s`/`gmtime_s` 或 `localtime_r`/`gmtime_r` 写入调用方缓冲，不返回进程级静态缓冲；Windows 下负时间戳走 `FILETIME → SYSTEMTIME` 路径，支持 1970 前日期。
- `strftime` 对非法 `%` 指令抛 `ValueError`；格式串内嵌 NUL 拒绝；输出缓冲动态扩容（上限约 16 MiB）。
- `sleep(sec)` 对负值夹到 0，对超过 3600 秒的值夹到 3600 秒（防滥用）；它是**阻塞当前 OS 线程**的睡眠，Fiber 协作式睡眠应使用 `greenthread.sleep`/`fiber` 调度器。

## 2. 接口

### 2.1 `_time` 原生内核

| 函数 | 说明 |
|---|---|
| `time()` | Unix 时间戳（秒，float） |
| `time_ns()` | 纳秒时间戳（int） |
| `monotonic()` | 单调时钟（秒，float） |
| `clock()` | 进程 CPU 时间（秒，float） |
| `sleep(sec)` | 阻塞睡眠；负值归零，上限 3600 秒 |
| `localtime([secs])` | 本地时间 9 元组；无参用当前时间 |
| `gmtime([secs])` | UTC 时间 9 元组 |
| `mktime(seq)` | 本地时间 9 元组 → 时间戳（int） |
| `strftime(fmt[, seq])` | 按格式输出字符串；`seq` 为 9 元组/`struct_time` |

### 2.2 `time` 脚本前端

- 导出：`time` `time_ns` `clock` `monotonic` `sleep` `localtime` `gmtime` `mktime` `strftime`；
- 类型：`struct_time`（9 字段序列 + 属性访问 + 短键 `'year'/'month'/...` 兼容）；
- 补充：`strptime(str, fmt)`、`asctime([t])`、`ctime([secs])`、`gmtime/localtime` 返回 `struct_time`；
- 常量/工具：`_strptime_fields`（供 `datetime` 解析 `%f/%z` 等字段）、内部格式化辅助。

## 3. 使用示例

```python
import time

t = time.localtime(0)
print(t.tm_year, t.tm_mon, t.tm_mday, t.tm_wday)
print(t['year'], t[0])

print(time.strftime('%Y-%m-%d', (2024, 2, 29, 0, 0, 0, 3, 60, 0)))
print(time.mktime((2024, 1, 1, 0, 0, 0, 0, 1, -1)) > 0)
print(time.monotonic() >= 0.0)

p = time.strptime('2024-02-29 12:30:45', '%Y-%m-%d %H:%M:%S')
print(p.tm_year, p.tm_mon, p.tm_mday, p.tm_hour, p.tm_min, p.tm_sec)
```

预期输出（时间戳/时区相关数值随环境变化，结构一致）：

```
1970 1 1 3
1970 1970
2024-02-29
True
True
2024 2 29 12 30 45
```

## 4. 限制与注意事项

- **时区**：`localtime`/`mktime` 使用宿主本地时区；本仓不提供完整 `zoneinfo`/`tzset` 动态切换，`tm_zone`/`tm_gmtoff` 为固定占位。
- **范围**：Windows `strftime` 要求年份在 `[1, 9999]`；`localtime/gmtime` 对超出平台 `time_t` 范围的秒数抛 `ValueError`。
- **`%f`/`%z`**：原生 `_time.strftime` 走平台 `strftime`，不保证支持 `%f/%z`；`datetime` 的格式化和解析使用脚本层 `_strptime_fields` 补足。
- **Fiber 场景**：`time.sleep` 阻塞 OS 线程，不要在 Fiber 任务中用它做协作让出；应使用 `greenthread.sleep` 或 `asyncio.sleep`。
- **跨线程**：`_time` 函数无每 VM 可变状态；多 VM 线程并发调用安全。
- `struct_time` 与 CPython 的偏差：支持短键字符串下标；`n_fields`/`n_sequence_fields` 等常量按本仓实现提供。

## 5. 相关文档

- [datetime 模块](datetime.md)
- [标准库说明 §3.1](../标准库说明.md)
- [asyncio 使用说明](../asyncio使用说明与示例.md)（`asyncio.sleep` 与阻塞睡眠的区别）
- [Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)

# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-26 优化后）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 28 / ABI 12）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe` |
| 计时 | `time.monotonic`；**本轮仅重测 PyLua 侧**（每用例独立进程；进程内校准到约 40 ms 一轮、每轮计 3 次取最小；2 轮取最小）；CPython 侧沿用 2026-12-25 `compare_2026-12-25_round2.json` 的结果（同机 CPython 3.15.2，GIL 开启、JIT 关闭） |
| 用例数 | 850（与 CPython 可比的 807 个；线程用例 43 个只做 PyLua 纵向比较，见 §5） |

## 2. 口径

- **命名** `类别.操作.规模`：规模是元素数 / 字符数 / 字节数，或“每次调用的迭代次数”（如 `int.add.100k` = 10 万次加法）。表里的“每次”已除掉用例内部的重复数，即单个负载的时间。
- **校验和** 每个用例返回整数校验和，两侧必须一致；不一致或出错的用例列在 §6，不参与汇总。
- **序列化** PyOnLua 用内建 `serialize`（v4 二进制），CPython 用 `pickle`（默认协议）；JSON 两侧都是 `json.dumps/loads`，其中 dumps 显式传同一组分隔符 `(', ', ': ')`（CPython 的默认值；PyOnLua 的默认值是紧凑的 `(',', ':')`，不指定则两边输出字节数不同、负载不可比）。
- **线程** 模型不同（PyOnLua 每线程一个独立 VM、数据必须拷贝或走共享区；CPython 共享内存 + GIL），与 CPython 横向比较意义不大：线程用例**只在 PyLua 侧运行**，并与上一份基线 JSON 中的 PyLua 结果做纵向比较（见 §5）；CPython 侧不运行线程用例。用例包括：
  - `thread.spawn_join.*`（批量：先起 N 个再逐个 join）/ `spawn_join_seq.*`（顺序：起一个、join 一个）/`spawn_join_args.*`（带参数与返回值）：线程创建 + 回收的成本。
  - `thread.cpu_parallel.k`：起 k 个线程各算 10 万次迭代再全部 join（含起线程开销）；`thread.cpu_pool.k`：k 个预启动 worker 就绪后同时开跑，只计并行计算段。
  - `thread.channel_copy.*`：线程间**拷贝**传值（PyOnLua `threads.channel`，沿用序列化通道）。
  - `thread.result_copy.*`：spawn 传参 + join 取回大对象（PyOnLua `threads.join` 返回值拷贝；含起线程）。
  - `thread.sharedq_enq_*` / `sharedq_deq_*`：共享队列纯入队 / 纯出队（不跨线程等待），即数据拷贝成本；`sharedq_bytes_*`：有界（容量 64）生产者→消费者端到端；`sharedq_nowait_bytes_*`：容量充足、生产者不阻塞。
  - `thread.shared_array_*`：10 万个 int64 的共享数组，k 个线程各处理自己那段，只计计算段。
  - `thread.pingpong.100`：主线程 ↔ 子线程 100 次往返（每条消息的延迟）。

## 3. 总览

| 统计 | 值 |
|---|---|
| 可比较用例（与 CPython） | 807 |
| 线程用例（只做 PyLua 纵向比较） | 43 |
| 几何平均耗时比（PyOnLua / CPython） | **0.99×**（相对速度 101%） |
| 中位耗时比 | 1.15× |
| PyLua 更快（<1×） | 337 |
| 持平（1–1.5×） | 218 |
| 慢（1.5–10×） | 252 |
| 很慢（≥10×） | 0 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 118 |
| 0.5–1× | 219 |
| 1–2× | 348 |
| 2–5× | 112 |
| 5–10× | 10 |
| 10–50× | 0 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.57× | 0.77× | 14 | 9 | 0 | 0 |
| 字符串 | 76 | 1.15× | 1.19× | 26 | 50 | 0 | 0 |
| 正则 | 12 | 0.91× | 0.83× | 10 | 2 | 0 | 0 |
| bytes | 46 | 0.89× | 0.97× | 25 | 21 | 0 | 0 |
| list | 99 | 0.69× | 0.94× | 53 | 46 | 0 | 0 |
| tuple | 12 | 0.40× | 0.65× | 9 | 3 | 0 | 0 |
| dict | 71 | 1.26× | 1.18× | 21 | 50 | 0 | 0 |
| set | 36 | 1.13× | 1.18× | 12 | 24 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.02× | 1.44× | 14 | 47 | 0 | 0 |
| 函数调用 | 19 | 1.12× | 1.18× | 8 | 11 | 0 | 0 |
| 类与对象 | 37 | 1.43× | 1.49× | 4 | 33 | 0 | 0 |
| 变量访问 | 4 | 0.50× | 0.72× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.03× | 1.18× | 7 | 14 | 0 | 0 |
| collections | 12 | 1.32× | 1.39× | 1 | 11 | 0 | 0 |
| heapq/bisect | 14 | 0.99× | 0.81× | 10 | 4 | 0 | 0 |
| array/struct | 15 | 1.11× | 1.02× | 7 | 8 | 0 | 0 |
| datetime | 6 | 1.25× | 1.46× | 1 | 5 | 0 | 0 |
| decimal | 4 | 1.82× | 2.43× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 3.52× | 4.40× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.67× | 0.83× | 3 | 1 | 0 | 0 |
| zlib | 6 | 1.20× | 1.45× | 3 | 3 | 0 | 0 |
| random | 5 | 0.18× | 0.36× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.18× | 0.86× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.48× | 1.63× | 4 | 13 | 0 | 0 |
| JSON | 37 | 0.55× | 0.62× | 32 | 5 | 0 | 0 |
| 序列化 | 37 | 0.67× | 0.67× | 29 | 8 | 0 | 0 |
| 文件IO | 14 | 0.98× | 0.94× | 10 | 4 | 0 | 0 |
| functools | 5 | 2.72× | 2.02× | 0 | 5 | 0 | 0 |
| operator | 4 | 1.26× | 1.88× | 2 | 2 | 0 | 0 |
| string | 4 | 1.56× | 2.71× | 2 | 2 | 0 | 0 |
| textwrap | 4 | 1.56× | 1.60× | 0 | 4 | 0 | 0 |
| difflib | 2 | 1.90× | 1.90× | 0 | 2 | 0 | 0 |
| urllib.parse | 8 | 2.16× | 2.36× | 0 | 8 | 0 | 0 |
| ipaddress | 4 | 1.43× | 1.83× | 0 | 4 | 0 | 0 |
| fnmatch | 2 | 0.99× | 1.01× | 1 | 1 | 0 | 0 |
| shlex | 2 | 1.22× | 1.23× | 0 | 2 | 0 | 0 |
| configparser | 4 | 0.42× | 0.88× | 4 | 0 | 0 | 0 |
| tomllib | 2 | 1.58× | 1.59× | 0 | 2 | 0 | 0 |
| hmac | 2 | 3.07× | 5.06× | 0 | 2 | 0 | 0 |
| binascii | 6 | 1.14× | 1.29× | 2 | 4 | 0 | 0 |
| uuid | 4 | 2.28× | 2.56× | 0 | 4 | 0 | 0 |
| gzip | 4 | 1.32× | 1.38× | 1 | 3 | 0 | 0 |
| pathlib/posixpath | 4 | 1.51× | 2.27× | 2 | 2 | 0 | 0 |
| pprint | 2 | 1.75× | 1.80× | 0 | 2 | 0 | 0 |
| colorsys | 2 | 1.38× | 1.44× | 0 | 2 | 0 | 0 |
| quopri | 4 | 1.66× | 2.26× | 0 | 4 | 0 | 0 |
| email | 3 | 0.63× | 0.36× | 2 | 1 | 0 | 0 |
| html | 2 | 1.80× | 1.82× | 0 | 2 | 0 | 0 |
| math | 8 | 1.24× | 1.20× | 0 | 8 | 0 | 0 |
| sqlite3 | 2 | 2.15× | 2.69× | 0 | 2 | 0 | 0 |
| utf8字符串比较 | 25 | 1.33× | 1.14× | 8 | 17 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 657.28 µs | 210 ns | <0.01× |
| `range.sum.10k` | 60.58 µs | 209 ns | <0.01× |
| `statistics.mean.100k` | 223.61 ms | 6.05 ms | 0.03× |
| `statistics.mean.1k` | 2.16 ms | 61.70 µs | 0.03× |
| `random.shuffle.10k` | 102.38 ms | 3.13 ms | 0.03× |
| `random.shuffle.1k` | 10.22 ms | 318.62 µs | 0.03× |
| `list.count.10k` | 437.08 µs | 14.75 µs | 0.03× |
| `list.index_method.10k` | 453.38 µs | 15.39 µs | 0.03× |
| `bytes.sum.100k` | 259.05 µs | 11.21 µs | 0.04× |
| `range.for.100k` | 1.86 ms | 90.11 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `str.repeat.100k` | 3.38 µs | 29.38 µs | 8.70× |
| `bytes.repeat.100k` | 3.64 µs | 28.73 µs | 7.90× |
| `bytes.repeat.10k` | 361 ns | 2.18 µs | 6.05× |
| `str.repeat.10k` | 367 ns | 2.18 µs | 5.94× |
| `utf8.cjk_slice.10k` | 416 ns | 2.39 µs | 5.76× |
| `utf8.cjk_replace.10k` | 91.01 µs | 521.85 µs | 5.73× |
| `ser.loads_bytes.65k` | 1.77 µs | 10.06 µs | 5.69× |
| `ser.dumps_bytes.65k` | 1.77 µs | 10.00 µs | 5.65× |
| `hashlib.sha256.100k` | 51.04 µs | 264.29 µs | 5.18× |
| `hmac.sha256.100k` | 52.36 µs | 265.01 µs | 5.06× |
| `str.encode_ascii.100k` | 2.03 µs | 10.14 µs | 4.98× |
| `functools.cmp_to_key.100` | 31.05 µs | 154.70 µs | 4.98× |
| `class.dunder_iter.10k` | 1.01 ms | 4.97 ms | 4.91× |
| `hashlib.sha256.1k` | 984 ns | 4.77 µs | 4.85× |
| `functools.cmp_to_key.1k` | 476.74 µs | 2.25 ms | 4.71× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 4.32 ms | 427.29 µs | 0.10× | 1011% |
| `int.mul.100k` | 3.89 ms | 459.77 µs | 0.12× | 845% |
| `int.divmod.100k` | 4.25 ms | 602.26 µs | 0.14× | 706% |
| `int.bitops.100k` | 5.03 ms | 614.04 µs | 0.12× | 820% |
| `int.powmod.10k` | 3.72 ms | 2.88 ms | 0.77× | 129% |
| `bigint.mul.10k` | 915.07 µs | 1.49 ms | 1.63× | 61% |
| `bigint.mul1024.1k` | 833.95 µs | 1.11 ms | 1.33× | 75% |
| `bigint.div2048d1024.1k` | 3.11 ms | 3.46 ms | 1.11× | 90% |
| `bigint.to_str1024.1k` | 2.46 ms | 5.20 ms | 2.11× | 47% |
| `bigint.from_str1024.1k` | 1.25 ms | 2.15 ms | 1.72× | 58% |
| `float.add.100k` | 1.25 ms | 296.37 µs | 0.24× | 421% |
| `float.mul.100k` | 1.89 ms | 410.15 µs | 0.22× | 460% |
| `float.div.100k` | 1.92 ms | 591.58 µs | 0.31× | 325% |
| `float.mixed.100k` | 2.80 ms | 625.01 µs | 0.22× | 448% |
| `float.sqrt.100k` | 3.84 ms | 2.37 ms | 0.62× | 162% |
| `float.trig.10k` | 1.47 ms | 1.05 ms | 0.71× | 140% |
| `int.to_str.10k` | 541.68 µs | 760.21 µs | 1.40× | 71% |
| `int.from_str.10k` | 571.34 µs | 517.49 µs | 0.91× | 110% |
| `float.str.10k` | 2.42 ms | 1.20 ms | 0.50× | 201% |
| `float.fmt_f.10k` | 1.30 ms | 1.43 ms | 1.10× | 91% |
| `float.fmt_3f.10k` | 1.45 ms | 2.05 ms | 1.41× | 71% |
| `float.fmt_e.10k` | 2.37 ms | 2.54 ms | 1.07× | 93% |
| `float.from_str.10k` | 1.07 ms | 990.23 µs | 0.93× | 108% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 251 ns | 485 ns | 1.93× | 52% |
| `str.concat_plus.1k` | 52.72 µs | 100.73 µs | 1.91× | 52% |
| `str.join.1` | 22 ns | 37 ns | 1.66× | 60% |
| `str.join.100` | 598 ns | 666 ns | 1.11× | 90% |
| `str.join.10k` | 52.73 µs | 55.46 µs | 1.05× | 95% |
| `str.join_ints.1` | 70 ns | 129 ns | 1.86× | 54% |
| `str.join_ints.100` | 4.29 µs | 4.25 µs | 0.99× | 101% |
| `str.join_ints.10k` | 380.53 µs | 436.70 µs | 1.15× | 87% |
| `str.repeat.100` | 54 ns | 101 ns | 1.87× | 53% |
| `str.repeat.10k` | 367 ns | 2.18 µs | 5.94× | 17% |
| `str.repeat.100k` | 3.38 µs | 29.38 µs | 8.70× | 11% |
| `str.slice.1` | 23 ns | 54 ns | 2.32× | 43% |
| `str.slice.100` | 38 ns | 67 ns | 1.78× | 56% |
| `str.slice.10k` | 220 ns | 783 ns | 3.56× | 28% |
| `str.index.100k` | 2.91 ms | 2.89 ms | 0.99× | 101% |
| `str.iter.1` | 18 ns | 60 ns | 3.24× | 31% |
| `str.iter.100` | 1.15 µs | 2.88 µs | 2.50× | 40% |
| `str.iter.10k` | 121.85 µs | 277.49 µs | 2.28× | 44% |
| `str.iter.100k` | 1.25 ms | 2.80 ms | 2.23× | 45% |
| `str.iter_ord.100` | 1.15 µs | 780 ns | 0.68× | 148% |
| `str.iter_ord.10k` | 96.11 µs | 65.58 µs | 0.68× | 147% |
| `str.iter_ord.100k` | 991.14 µs | 654.44 µs | 0.66× | 151% |
| `str.find_last.100` | 40 ns | 50 ns | 1.25× | 80% |
| `str.find_last.10k` | 1.09 µs | 382 ns | 0.35× | 287% |
| `str.find_last.100k` | 9.70 µs | 3.17 µs | 0.33× | 306% |
| `str.find_miss.100` | 42 ns | 46 ns | 1.09× | 92% |
| `str.find_miss.10k` | 1.11 µs | 386 ns | 0.35× | 287% |
| `str.find_miss.100k` | 9.85 µs | 3.36 µs | 0.34× | 293% |
| `str.count.100` | 72 ns | 62 ns | 0.86× | 117% |
| `str.count.10k` | 4.88 µs | 1.54 µs | 0.32× | 316% |
| `str.count.100k` | 48.01 µs | 13.43 µs | 0.28× | 358% |
| `str.replace.100` | 84 ns | 136 ns | 1.62× | 62% |
| `str.replace.10k` | 4.02 µs | 3.39 µs | 0.84× | 119% |
| `str.replace.100k` | 38.01 µs | 31.05 µs | 0.82× | 122% |
| `str.split_space.100` | 352 ns | 518 ns | 1.47× | 68% |
| `str.split_space.10k` | 32.44 µs | 37.78 µs | 1.16× | 86% |
| `str.split_space.100k` | 320.59 µs | 384.90 µs | 1.20× | 83% |
| `str.split_sep.1` | 43 ns | 94 ns | 2.17× | 46% |
| `str.split_sep.100` | 2.02 µs | 2.06 µs | 1.02× | 98% |
| `str.split_sep.10k` | 169.38 µs | 178.16 µs | 1.05× | 95% |
| `str.splitlines.1` | 82 ns | 144 ns | 1.77× | 56% |
| `str.splitlines.100` | 6.15 µs | 7.27 µs | 1.18× | 84% |
| `str.splitlines.10k` | 798.63 µs | 1.03 ms | 1.29× | 78% |
| `str.upper.100` | 69 ns | 79 ns | 1.15× | 87% |
| `str.upper.10k` | 2.46 µs | 936 ns | 0.38× | 263% |
| `str.upper.100k` | 24.01 µs | 10.60 µs | 0.44× | 227% |
| `str.lower.100` | 64 ns | 81 ns | 1.27× | 79% |
| `str.lower.10k` | 2.27 µs | 936 ns | 0.41× | 243% |
| `str.lower.100k` | 20.53 µs | 10.42 µs | 0.51× | 197% |
| `str.translate.100` | 410 ns | 185 ns | 0.45× | 221% |
| `str.translate.10k` | 6.07 µs | 8.71 µs | 1.43× | 70% |
| `str.cmp.1` | 1.85 ms | 3.13 ms | 1.69× | 59% |
| `str.cmp.100` | 21.95 µs | 35.87 µs | 1.63× | 61% |
| `str.hash.1` | 5.52 ms | 4.13 ms | 0.75× | 134% |
| `str.hash.10` | 455.99 µs | 413.10 µs | 0.91× | 110% |
| `str.hash.100` | 43.59 µs | 40.84 µs | 0.94× | 107% |
| `str.encode_ascii.100` | 47 ns | 78 ns | 1.67× | 60% |
| `str.encode_ascii.10k` | 237 ns | 822 ns | 3.47× | 29% |
| `str.encode_ascii.100k` | 2.03 µs | 10.14 µs | 4.98× | 20% |
| `str.encode_cjk.100` | 191 ns | 99 ns | 0.52× | 193% |
| `str.encode_cjk.10k` | 14.17 µs | 2.57 µs | 0.18× | 552% |
| `str.decode_ascii.100` | 52 ns | 93 ns | 1.81× | 55% |
| `str.decode_ascii.10k` | 588 ns | 986 ns | 1.68× | 60% |
| `str.decode_ascii.100k` | 5.05 µs | 11.46 µs | 2.27× | 44% |
| `str.decode_cjk.100` | 221 ns | 174 ns | 0.79× | 127% |
| `str.decode_cjk.10k` | 15.22 µs | 5.92 µs | 0.39× | 257% |
| `str.fmt_pct.10k` | 2.09 ms | 2.48 ms | 1.19× | 84% |
| `str.fmt_method.10k` | 2.76 ms | 3.51 ms | 1.27× | 79% |
| `str.fstring.10k` | 2.31 ms | 3.26 ms | 1.41× | 71% |
| `str.fstring_align.10k` | 5.41 ms | 6.24 ms | 1.15× | 87% |
| `str.isalpha.100k` | 3.36 ms | 4.33 ms | 1.29× | 78% |
| `str.chr_ord.100k` | 3.58 ms | 3.73 ms | 1.04× | 96% |
| `str.in_list.10k` | 1.48 ms | 1.71 ms | 1.16× | 86% |
| `str.startswith.100k` | 2.36 ms | 4.11 ms | 1.74× | 57% |
| `str.strip.100k` | 3.79 ms | 7.26 ms | 1.91× | 52% |
| `str.zfill_center.10k` | 1.40 ms | 2.89 ms | 2.06× | 49% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.57 µs | 2.81 µs | 0.79× | 127% |
| `re.search_hit.10k` | 380.66 µs | 295.96 µs | 0.78× | 129% |
| `re.search_miss.100` | 2.86 µs | 2.09 µs | 0.73× | 137% |
| `re.search_miss.10k` | 355.56 µs | 294.95 µs | 0.83× | 121% |
| `re.findall.100` | 3.14 µs | 2.76 µs | 0.88× | 114% |
| `re.findall.10k` | 207.97 µs | 199.52 µs | 0.96× | 104% |
| `re.sub.100` | 2.61 µs | 2.53 µs | 0.97× | 103% |
| `re.sub.10k` | 191.82 µs | 156.69 µs | 0.82× | 122% |
| `re.split.100` | 3.22 µs | 2.52 µs | 0.78× | 127% |
| `re.split.10k` | 196.99 µs | 152.34 µs | 0.77× | 129% |
| `re.compile_cached.10k` | 1.43 ms | 2.49 ms | 1.75× | 57% |
| `re.match_log.10k` | 4.99 ms | 5.97 ms | 1.20× | 84% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 22 ns | 36 ns | 1.60× | 62% |
| `bytes.join.100` | 750 ns | 610 ns | 0.81× | 123% |
| `bytes.join.10k` | 281.40 µs | 120.56 µs | 0.43× | 233% |
| `bytes.repeat.100` | 60 ns | 95 ns | 1.58× | 63% |
| `bytes.repeat.10k` | 361 ns | 2.18 µs | 6.05× | 17% |
| `bytes.repeat.100k` | 3.64 µs | 28.73 µs | 7.90× | 13% |
| `bytes.slice.1` | 34 ns | 50 ns | 1.47× | 68% |
| `bytes.slice.100` | 42 ns | 63 ns | 1.49× | 67% |
| `bytes.slice.10k` | 242 ns | 790 ns | 3.26× | 31% |
| `bytes.index.100k` | 2.38 ms | 1.57 ms | 0.66× | 152% |
| `bytes.iter.100` | 1.37 µs | 2.03 µs | 1.48× | 67% |
| `bytes.iter.10k` | 147.75 µs | 197.71 µs | 1.34× | 75% |
| `bytes.iter.100k` | 1.60 ms | 2.04 ms | 1.28× | 78% |
| `bytes.sum.100` | 324 ns | 63 ns | 0.19× | 515% |
| `bytes.sum.10k` | 25.49 µs | 1.26 µs | 0.05× | 2019% |
| `bytes.sum.100k` | 259.05 µs | 11.21 µs | 0.04× | 2311% |
| `bytes.find_last.100` | 48 ns | 47 ns | 0.97× | 103% |
| `bytes.find_last.10k` | 1.11 µs | 384 ns | 0.35× | 288% |
| `bytes.find_last.100k` | 9.34 µs | 3.28 µs | 0.35× | 284% |
| `bytes.hex.100` | 90 ns | 115 ns | 1.28× | 78% |
| `bytes.hex.10k` | 5.43 µs | 4.51 µs | 0.83× | 121% |
| `bytes.hex.100k` | 50.66 µs | 46.51 µs | 0.92× | 109% |
| `bytes.fromhex.100` | 156 ns | 153 ns | 0.98× | 102% |
| `bytes.fromhex.10k` | 9.67 µs | 8.18 µs | 0.85× | 118% |
| `bytes.fromhex.100k` | 98.47 µs | 81.93 µs | 0.83× | 120% |
| `bytes.split.1` | 43 ns | 94 ns | 2.16× | 46% |
| `bytes.split.100` | 1.71 µs | 2.11 µs | 1.23× | 81% |
| `bytes.split.10k` | 219.50 µs | 424.58 µs | 1.93× | 52% |
| `bytes.replace.100` | 109 ns | 96 ns | 0.88× | 114% |
| `bytes.replace.10k` | 5.54 µs | 2.73 µs | 0.49× | 203% |
| `bytes.replace.100k` | 53.14 µs | 29.50 µs | 0.56× | 180% |
| `bytes.from_list.1` | 53 ns | 50 ns | 0.96× | 104% |
| `bytes.from_list.100` | 363 ns | 172 ns | 0.47× | 211% |
| `bytes.from_list.10k` | 27.77 µs | 11.60 µs | 0.42× | 239% |
| `int.to_bytes.100k` | 4.73 ms | 8.90 ms | 1.88× | 53% |
| `int.from_bytes.100k` | 7.39 ms | 3.66 ms | 0.49× | 202% |
| `bytearray.append.1` | 130 ns | 152 ns | 1.17× | 85% |
| `bytearray.append.100` | 2.20 µs | 2.04 µs | 0.93× | 108% |
| `bytearray.append.10k` | 201.66 µs | 180.12 µs | 0.89× | 112% |
| `bytearray.extend.100` | 113 ns | 154 ns | 1.36× | 73% |
| `bytearray.extend.10k` | 5.90 µs | 4.37 µs | 0.74× | 135% |
| `bytearray.index.100k` | 2.41 ms | 1.55 ms | 0.64× | 155% |
| `bytearray.iter.100` | 1.34 µs | 2.04 µs | 1.52× | 66% |
| `bytearray.iter.10k` | 156.37 µs | 197.46 µs | 1.26× | 79% |
| `memoryview.iter.10k` | 174.10 µs | 201.32 µs | 1.16× | 86% |
| `memoryview.iter.100k` | 1.88 ms | 1.99 ms | 1.06× | 95% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 14.45 ms | 9.25 ms | 0.64× | 156% |
| `list.from_range.1` | 81 ns | 114 ns | 1.40× | 71% |
| `list.from_range.100` | 288 ns | 275 ns | 0.95× | 105% |
| `list.from_range.10k` | 80.08 µs | 11.19 µs | 0.14× | 716% |
| `list.from_range.100k` | 903.16 µs | 119.12 µs | 0.13× | 758% |
| `list.append.1` | 91 ns | 135 ns | 1.49× | 67% |
| `list.append.100` | 1.49 µs | 2.32 µs | 1.55× | 64% |
| `list.append.10k` | 196.72 µs | 192.64 µs | 0.98× | 102% |
| `list.append.100k` | 2.41 ms | 2.13 ms | 0.89× | 113% |
| `list.compr.1` | 79 ns | 103 ns | 1.30× | 77% |
| `list.compr.100` | 1.57 µs | 1.74 µs | 1.11× | 90% |
| `list.compr.10k` | 255.94 µs | 146.04 µs | 0.57× | 175% |
| `list.compr.100k` | 3.12 ms | 1.69 ms | 0.54× | 184% |
| `list.compr_cond.100` | 2.82 µs | 2.64 µs | 0.94× | 107% |
| `list.compr_cond.10k` | 341.53 µs | 226.98 µs | 0.66× | 150% |
| `list.extend.100` | 151 ns | 275 ns | 1.83× | 55% |
| `list.extend.10k` | 14.28 µs | 15.45 µs | 1.08× | 92% |
| `list.extend.100k` | 305.56 µs | 158.85 µs | 0.52× | 192% |
| `list.iter.100` | 1.11 µs | 222 ns | 0.20× | 499% |
| `list.iter.10k` | 116.47 µs | 17.30 µs | 0.15× | 673% |
| `list.iter.100k` | 1.71 ms | 170.08 µs | 0.10× | 1006% |
| `list.sum.100` | 306 ns | 76 ns | 0.25× | 401% |
| `list.sum.10k` | 23.99 µs | 1.91 µs | 0.08× | 1256% |
| `list.sum.100k` | 259.64 µs | 17.09 µs | 0.07× | 1519% |
| `list.index.100` | 2.87 ms | 1.96 ms | 0.68× | 146% |
| `list.index.10k` | 3.32 ms | 2.03 ms | 0.61× | 163% |
| `list.slice_copy.100` | 145 ns | 205 ns | 1.42× | 71% |
| `list.slice_copy.10k` | 13.90 µs | 7.84 µs | 0.56× | 177% |
| `list.slice_copy.100k` | 303.56 µs | 82.38 µs | 0.27× | 368% |
| `list.slice_step.100` | 74 ns | 189 ns | 2.56× | 39% |
| `list.slice_step.10k` | 9.86 µs | 6.61 µs | 0.67× | 149% |
| `list.slice_step.100k` | 246.62 µs | 69.28 µs | 0.28× | 356% |
| `list.stack.100k` | 3.76 ms | 3.24 ms | 0.86× | 116% |
| `list.insert0.1` | 98 ns | 141 ns | 1.45× | 69% |
| `list.insert0.100` | 3.75 µs | 3.26 µs | 0.87× | 115% |
| `list.insert0.1k` | 119.58 µs | 63.21 µs | 0.53× | 189% |
| `list.pop0.1` | 48 ns | 106 ns | 2.20× | 45% |
| `list.pop0.100` | 2.80 µs | 3.76 µs | 1.34× | 74% |
| `list.pop0.1k` | 55.40 µs | 57.96 µs | 1.05× | 96% |
| `list.del0.1` | 83 ns | 181 ns | 2.18× | 46% |
| `list.del0.100` | 3.08 µs | 4.00 µs | 1.30× | 77% |
| `list.del0.1k` | 133.99 µs | 57.44 µs | 0.43× | 233% |
| `list.in_last.1` | 2.11 ms | 2.94 ms | 1.39× | 72% |
| `list.in_last.100` | 506.18 µs | 74.99 µs | 0.15× | 675% |
| `list.in_last.10k` | 527.15 µs | 44.98 µs | 0.09× | 1172% |
| `list.in_miss.1` | 2.29 ms | 2.93 ms | 1.28× | 78% |
| `list.in_miss.100` | 503.93 µs | 76.76 µs | 0.15× | 657% |
| `list.in_miss.10k` | 539.21 µs | 44.76 µs | 0.08× | 1205% |
| `list.index_method.100` | 484.72 µs | 47.43 µs | 0.10× | 1022% |
| `list.index_method.10k` | 453.38 µs | 15.39 µs | 0.03× | 2947% |
| `list.count.100` | 483.85 µs | 45.33 µs | 0.09× | 1067% |
| `list.count.10k` | 437.08 µs | 14.75 µs | 0.03× | 2963% |
| `list.reverse_slice.100` | 169 ns | 271 ns | 1.61× | 62% |
| `list.reverse_slice.10k` | 13.78 µs | 13.10 µs | 0.95× | 105% |
| `list.reverse_slice.100k` | 250.71 µs | 129.05 µs | 0.51× | 194% |
| `list.reverse.100` | 177 ns | 237 ns | 1.33× | 75% |
| `list.reverse.10k` | 16.21 µs | 11.34 µs | 0.70× | 143% |
| `list.reverse.100k` | 373.27 µs | 148.37 µs | 0.40× | 252% |
| `list.sort_int.1` | 92 ns | 171 ns | 1.85× | 54% |
| `list.sort_int.100` | 2.92 µs | 5.77 µs | 1.98× | 51% |
| `list.sort_int.10k` | 911.52 µs | 696.63 µs | 0.76× | 131% |
| `list.sort_float.100` | 2.64 µs | 5.31 µs | 2.01× | 50% |
| `list.sort_float.10k` | 818.23 µs | 688.87 µs | 0.84× | 119% |
| `list.sort_str.100` | 4.49 µs | 9.35 µs | 2.08× | 48% |
| `list.sort_str.1k` | 74.96 µs | 96.99 µs | 1.29× | 77% |
| `list.sort_presorted.100` | 435 ns | 1.23 µs | 2.83× | 35% |
| `list.sort_presorted.10k` | 33.72 µs | 85.57 µs | 2.54× | 39% |
| `list.sort_revsorted.100` | 515 ns | 1.24 µs | 2.41× | 41% |
| `list.sort_revsorted.10k` | 43.61 µs | 88.50 µs | 2.03× | 49% |
| `list.sort_key_lambda.100` | 5.79 µs | 7.73 µs | 1.33× | 75% |
| `list.sort_key_lambda.1k` | 84.81 µs | 65.60 µs | 0.77× | 129% |
| `list.sort_key_tuple.100` | 6.00 µs | 8.62 µs | 1.44× | 70% |
| `list.sort_key_tuple.1k` | 77.26 µs | 70.12 µs | 0.91× | 110% |
| `list.sort_key_itemgetter.100` | 3.77 µs | 11.98 µs | 3.17× | 32% |
| `list.sort_key_itemgetter.1k` | 55.85 µs | 99.47 µs | 1.78× | 56% |
| `list.sort_inplace.100` | 2.74 µs | 5.08 µs | 1.86× | 54% |
| `list.sort_inplace.10k` | 853.14 µs | 646.97 µs | 0.76× | 132% |
| `list.min_max.100` | 1.04 ms | 270.49 µs | 0.26× | 384% |
| `list.min_max.10k` | 952.53 µs | 192.81 µs | 0.20× | 494% |
| `list.min_max.100k` | 995.04 µs | 189.12 µs | 0.19× | 526% |
| `list.map_lambda.100` | 3.46 µs | 4.86 µs | 1.40× | 71% |
| `list.map_lambda.10k` | 329.33 µs | 428.77 µs | 1.30× | 77% |
| `list.compr_call.100` | 2.93 µs | 3.74 µs | 1.28× | 78% |
| `list.compr_call.10k` | 311.04 µs | 335.17 µs | 1.08× | 93% |
| `list.filter.100` | 1.24 µs | 1.38 µs | 1.11× | 90% |
| `list.filter.10k` | 127.59 µs | 113.60 µs | 0.89× | 112% |
| `list.filter.100k` | 1.27 ms | 1.18 ms | 0.92× | 108% |
| `list.zip.100` | 1.80 µs | 2.45 µs | 1.36× | 74% |
| `list.zip.10k` | 369.53 µs | 523.62 µs | 1.42× | 71% |
| `list.enumerate.100` | 1.35 µs | 2.52 µs | 1.86× | 54% |
| `list.enumerate.10k` | 277.34 µs | 521.46 µs | 1.88× | 53% |
| `list.copy.100` | 150 ns | 150 ns | 1.00× | 100% |
| `list.copy.10k` | 14.27 µs | 4.47 µs | 0.31× | 319% |
| `list.copy.100k` | 330.13 µs | 60.13 µs | 0.18× | 549% |
| `list.mul.100` | 133 ns | 175 ns | 1.31× | 76% |
| `list.mul.10k` | 4.42 µs | 3.83 µs | 0.87× | 115% |
| `list.mul.100k` | 51.27 µs | 32.06 µs | 0.63× | 160% |
| `list.unpack10.100k` | 2.50 ms | 2.53 ms | 1.01× | 99% |
| `list.starargs10.100k` | 9.64 ms | 18.21 ms | 1.89× | 53% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.93 ms | 6.15 ms | 1.04× | 96% |
| `tuple.build.1` | 25 ns | 64 ns | 2.59× | 39% |
| `tuple.build.100` | 152 ns | 143 ns | 0.94× | 106% |
| `tuple.build.10k` | 13.83 µs | 32.64 µs | 2.36× | 42% |
| `tuple.unpack5.100k` | 2.05 ms | 1.91 ms | 0.93× | 107% |
| `tuple.index.100k` | 2.14 ms | 1.38 ms | 0.65× | 155% |
| `tuple.iter.100` | 1.20 µs | 222 ns | 0.19× | 538% |
| `tuple.iter.10k` | 112.96 µs | 16.99 µs | 0.15× | 665% |
| `tuple.iter.100k` | 1.67 ms | 167.17 µs | 0.10× | 998% |
| `tuple.sum.100` | 262 ns | 76 ns | 0.29× | 345% |
| `tuple.sum.10k` | 22.55 µs | 1.91 µs | 0.08× | 1183% |
| `tuple.sum.100k` | 266.76 µs | 18.53 µs | 0.07× | 1439% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.78 ms | 15.75 ms | 1.61× | 62% |
| `dict.build_int.1` | 88 ns | 164 ns | 1.87× | 53% |
| `dict.build_int.100` | 2.39 µs | 4.10 µs | 1.71× | 58% |
| `dict.build_int.10k` | 310.75 µs | 462.92 µs | 1.49× | 67% |
| `dict.build_int.100k` | 5.11 ms | 5.57 ms | 1.09× | 92% |
| `dict.build_str.1` | 46 ns | 160 ns | 3.47× | 29% |
| `dict.build_str.100` | 2.23 µs | 4.90 µs | 2.20× | 46% |
| `dict.build_str.10k` | 333.60 µs | 576.77 µs | 1.73× | 58% |
| `dict.build_str.100k` | 6.68 ms | 7.07 ms | 1.06× | 94% |
| `dict.get_int.1` | 3.24 ms | 2.74 ms | 0.85× | 118% |
| `dict.get_int.100` | 3.10 ms | 3.20 ms | 1.03× | 97% |
| `dict.get_int.10k` | 3.33 ms | 3.13 ms | 0.94× | 106% |
| `dict.get_str.1` | 2.97 ms | 2.45 ms | 0.83× | 121% |
| `dict.get_str.100` | 3.52 ms | 3.48 ms | 0.99× | 101% |
| `dict.get_str.10k` | 4.05 ms | 3.54 ms | 0.87× | 114% |
| `dict.in_miss.1` | 2.84 ms | 4.24 ms | 1.49× | 67% |
| `dict.in_miss.100` | 3.66 ms | 4.33 ms | 1.18× | 84% |
| `dict.in_miss.10k` | 5.35 ms | 4.59 ms | 0.86× | 116% |
| `dict.get_default.1` | 3.72 ms | 4.82 ms | 1.30× | 77% |
| `dict.get_default.100` | 4.51 ms | 5.09 ms | 1.13× | 88% |
| `dict.get_default.10k` | 5.62 ms | 5.64 ms | 1.00× | 100% |
| `dict.set_overwrite.1` | 2.92 ms | 2.27 ms | 0.78× | 128% |
| `dict.set_overwrite.100` | 27.79 µs | 31.18 µs | 1.12× | 89% |
| `dict.set_overwrite.10k` | 416 ns | 486 ns | 1.17× | 86% |
| `dict.del_add.1` | 164 ns | 425 ns | 2.60× | 39% |
| `dict.del_add.100` | 4.81 µs | 11.05 µs | 2.30× | 44% |
| `dict.del_add.10k` | 675.04 µs | 1.20 ms | 1.78× | 56% |
| `dict.iter_keys.1` | 42 ns | 48 ns | 1.14× | 88% |
| `dict.iter_keys.100` | 1.24 µs | 1.12 µs | 0.91× | 110% |
| `dict.iter_keys.10k` | 130.04 µs | 108.10 µs | 0.83× | 120% |
| `dict.iter_keys.100k` | 1.32 ms | 1.08 ms | 0.82× | 122% |
| `dict.iter_values.100` | 1.29 µs | 1.23 µs | 0.96× | 105% |
| `dict.iter_values.10k` | 127.45 µs | 115.47 µs | 0.91× | 110% |
| `dict.iter_values.100k` | 1.91 ms | 1.17 ms | 0.61× | 163% |
| `dict.iter_items.100` | 1.69 µs | 4.20 µs | 2.49× | 40% |
| `dict.iter_items.10k` | 171.65 µs | 415.74 µs | 2.42× | 41% |
| `dict.iter_items.100k` | 2.20 ms | 4.47 ms | 2.03× | 49% |
| `dict.items_list.1` | 8.45 ms | 14.67 ms | 1.74× | 58% |
| `dict.items_list.100` | 1.11 ms | 2.51 ms | 2.26× | 44% |
| `dict.items_list.10k` | 1.84 ms | 3.62 ms | 1.97× | 51% |
| `dict.keys_list.1` | 7.12 ms | 11.60 ms | 1.63× | 61% |
| `dict.keys_list.100` | 285.30 µs | 430.81 µs | 1.51× | 66% |
| `dict.keys_list.10k` | 212.82 µs | 306.60 µs | 1.44× | 69% |
| `dict.compr.1` | 81 ns | 144 ns | 1.77× | 56% |
| `dict.compr.100` | 2.68 µs | 3.17 µs | 1.18× | 84% |
| `dict.compr.10k` | 345.87 µs | 401.84 µs | 1.16× | 86% |
| `dict.zip.1` | 16.71 ms | 22.24 ms | 1.33× | 75% |
| `dict.zip.100` | 2.37 ms | 1.76 ms | 0.74× | 134% |
| `dict.zip.10k` | 3.30 ms | 2.06 ms | 0.62× | 161% |
| `dict.fromkeys.1` | 11.21 ms | 12.31 ms | 1.10× | 91% |
| `dict.fromkeys.100` | 1.99 ms | 968.25 µs | 0.49× | 206% |
| `dict.fromkeys.10k` | 3.25 ms | 1.43 ms | 0.44× | 227% |
| `dict.copy.1` | 53 ns | 92 ns | 1.72× | 58% |
| `dict.copy.100` | 267 ns | 267 ns | 1.00× | 100% |
| `dict.copy.10k` | 22.33 µs | 50.11 µs | 2.24× | 45% |
| `dict.copy.100k` | 1.23 ms | 466.98 µs | 0.38× | 263% |
| `dict.update.1` | 6.75 ms | 10.60 ms | 1.57× | 64% |
| `dict.update.100` | 259.03 µs | 262.12 µs | 1.01× | 99% |
| `dict.update.10k` | 391.97 µs | 533.42 µs | 1.36× | 73% |
| `dict.merge_bar.1` | 6.13 ms | 12.48 ms | 2.04× | 49% |
| `dict.merge_bar.100` | 1.77 ms | 1.92 ms | 1.08× | 92% |
| `dict.merge_bar.10k` | 3.83 ms | 2.21 ms | 0.58× | 173% |
| `dict.setdefault.100` | 4.36 µs | 9.74 µs | 2.24× | 45% |
| `dict.setdefault.1k` | 40.99 µs | 89.95 µs | 2.19× | 46% |
| `dict.pop.1` | 8.24 ms | 14.66 ms | 1.78× | 56% |
| `dict.pop.100` | 3.16 ms | 4.10 ms | 1.30× | 77% |
| `dict.pop.10k` | 3.72 ms | 4.36 ms | 1.17× | 85% |
| `dict.nested_access.100k` | 3.76 ms | 2.60 ms | 0.69× | 145% |
| `dict.wordcount.100` | 3.86 µs | 8.05 µs | 2.09× | 48% |
| `dict.wordcount.10k` | 326.69 µs | 618.55 µs | 1.89× | 53% |
| `dict.len.100k` | 1.82 ms | 1.94 ms | 1.07× | 94% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 9.03 ms | 18.09 ms | 2.00× | 50% |
| `set.build.1` | 105 ns | 232 ns | 2.21× | 45% |
| `set.build.100` | 2.16 µs | 4.29 µs | 1.98× | 50% |
| `set.build.10k` | 368.74 µs | 474.40 µs | 1.29× | 78% |
| `set.build.100k` | 4.20 ms | 5.52 ms | 1.31× | 76% |
| `set.from_list.100` | 943 ns | 1.27 µs | 1.34× | 74% |
| `set.from_list.10k` | 378.12 µs | 177.55 µs | 0.47× | 213% |
| `set.from_list.100k` | 3.08 ms | 2.08 ms | 0.68× | 148% |
| `set.in_int.1` | 3.37 ms | 3.61 ms | 1.07× | 93% |
| `set.in_int.100` | 3.25 ms | 3.85 ms | 1.18× | 85% |
| `set.in_int.10k` | 3.88 ms | 4.25 ms | 1.10× | 91% |
| `set.in_miss.1` | 2.99 ms | 3.74 ms | 1.25× | 80% |
| `set.in_miss.100` | 3.14 ms | 3.65 ms | 1.16× | 86% |
| `set.in_miss.10k` | 3.04 ms | 3.79 ms | 1.25× | 80% |
| `set.in_str.100` | 3.82 ms | 4.07 ms | 1.07× | 94% |
| `set.in_str.10k` | 4.08 ms | 4.23 ms | 1.04× | 96% |
| `set.discard_half.100` | 1.85 ms | 3.11 ms | 1.68× | 60% |
| `set.discard_half.10k` | 3.24 ms | 3.47 ms | 1.07× | 93% |
| `set.iter.100` | 1.29 µs | 882 ns | 0.68× | 146% |
| `set.iter.10k` | 137.15 µs | 84.45 µs | 0.62× | 162% |
| `set.iter.100k` | 1.81 ms | 841.00 µs | 0.47× | 215% |
| `set.union.1` | 6.04 ms | 15.19 ms | 2.51× | 40% |
| `set.union.100` | 1.33 ms | 2.52 ms | 1.90× | 53% |
| `set.union.10k` | 5.32 ms | 2.42 ms | 0.45× | 220% |
| `set.intersection.1` | 5.90 ms | 15.63 ms | 2.65× | 38% |
| `set.intersection.100` | 880.87 µs | 1.75 ms | 1.99× | 50% |
| `set.intersection.10k` | 2.27 ms | 1.66 ms | 0.73× | 137% |
| `set.difference.1` | 5.26 ms | 14.30 ms | 2.72× | 37% |
| `set.difference.100` | 727.74 µs | 1.80 ms | 2.47× | 41% |
| `set.difference.10k` | 2.27 ms | 1.64 ms | 0.72× | 139% |
| `set.compr.100` | 1.76 µs | 3.14 µs | 1.78× | 56% |
| `set.compr.10k` | 403.63 µs | 353.18 µs | 0.88× | 114% |
| `set.dedupe.100` | 895.34 µs | 1.27 ms | 1.42× | 71% |
| `set.dedupe.10k` | 1.87 ms | 1.58 ms | 0.84× | 118% |
| `set.list.100` | 370.39 µs | 172.77 µs | 0.47× | 214% |
| `set.list.10k` | 224.49 µs | 73.11 µs | 0.33× | 307% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.12 µs | 160 ns | 0.14× | 700% |
| `range.for.10k` | 130.23 µs | 8.98 µs | 0.07× | 1450% |
| `range.for.100k` | 1.86 ms | 90.11 µs | 0.05× | 2059% |
| `range.sum.100` | 383 ns | 99 ns | 0.26× | 385% |
| `range.sum.10k` | 60.58 µs | 209 ns | <0.01× | 28945% |
| `range.sum.100k` | 657.28 µs | 210 ns | <0.01× | 312989% |
| `range.index.100k` | 3.84 ms | 2.62 ms | 0.68× | 146% |
| `gen.func.100` | 1.49 µs | 3.39 µs | 2.28× | 44% |
| `gen.func.10k` | 179.44 µs | 272.38 µs | 1.52× | 66% |
| `gen.func.100k` | 1.84 ms | 2.72 ms | 1.48× | 68% |
| `gen.exp.100` | 2.12 µs | 3.45 µs | 1.62× | 62% |
| `gen.exp.10k` | 226.06 µs | 275.42 µs | 1.22× | 82% |
| `gen.exp.100k` | 3.77 ms | 3.26 ms | 0.86× | 116% |
| `gen.yield_from.100` | 1.60 µs | 4.96 µs | 3.10× | 32% |
| `gen.yield_from.10k` | 179.06 µs | 391.92 µs | 2.19× | 46% |
| `gen.yield_from.100k` | 1.86 ms | 3.93 ms | 2.11× | 47% |
| `gen.pipeline.100` | 2.64 µs | 4.07 µs | 1.54× | 65% |
| `gen.pipeline.10k` | 281.25 µs | 280.09 µs | 1.00× | 100% |
| `gen.pipeline.100k` | 2.84 ms | 2.73 ms | 0.96× | 104% |
| `gen.map_lambda.100` | 2.76 µs | 4.28 µs | 1.55× | 64% |
| `gen.map_lambda.10k` | 284.92 µs | 394.68 µs | 1.39× | 72% |
| `gen.map_lambda.100k` | 3.07 ms | 3.94 ms | 1.28× | 78% |
| `gen.filter_lambda.100` | 2.87 µs | 3.83 µs | 1.34× | 75% |
| `gen.filter_lambda.10k` | 266.66 µs | 358.10 µs | 1.34× | 74% |
| `gen.filter_lambda.100k` | 2.75 ms | 3.62 ms | 1.32× | 76% |
| `iter.next.100` | 1.99 µs | 2.55 µs | 1.28× | 78% |
| `iter.next.10k` | 241.18 µs | 247.52 µs | 1.03× | 97% |
| `iter.next.100k` | 2.83 ms | 2.56 ms | 0.91× | 110% |
| `iter.enumerate.100` | 2.07 µs | 4.86 µs | 2.35× | 42% |
| `iter.enumerate.10k` | 261.09 µs | 476.43 µs | 1.82× | 55% |
| `iter.enumerate.100k` | 3.26 ms | 4.61 ms | 1.41× | 71% |
| `iter.zip.100` | 2.03 µs | 5.55 µs | 2.74× | 36% |
| `iter.zip.10k` | 228.77 µs | 525.76 µs | 2.30× | 44% |
| `iter.zip.100k` | 3.24 ms | 5.12 ms | 1.58× | 63% |
| `iter.pairwise.100` | 2.75 µs | 7.67 µs | 2.79× | 36% |
| `iter.pairwise.10k` | 281.41 µs | 701.22 µs | 2.49× | 40% |
| `iter.pairwise.100k` | 3.95 ms | 7.66 ms | 1.94× | 52% |
| `itertools.chain.100` | 866 ns | 1.68 µs | 1.94× | 52% |
| `itertools.chain.10k` | 78.26 µs | 103.88 µs | 1.33× | 75% |
| `itertools.chain.100k` | 810.00 µs | 1.02 ms | 1.26× | 79% |
| `itertools.accumulate.100` | 1.04 µs | 1.10 µs | 1.06× | 94% |
| `itertools.accumulate.10k` | 111.22 µs | 90.76 µs | 0.82× | 123% |
| `itertools.islice_count.100` | 566 ns | 924 ns | 1.63× | 61% |
| `itertools.islice_count.10k` | 76.75 µs | 66.35 µs | 0.86× | 116% |
| `itertools.islice_count.100k` | 825.25 µs | 662.28 µs | 0.80× | 125% |
| `itertools.repeat.100` | 371 ns | 591 ns | 1.60× | 63% |
| `itertools.repeat.10k` | 24.24 µs | 42.21 µs | 1.74× | 57% |
| `itertools.repeat.100k` | 222.77 µs | 416.40 µs | 1.87× | 53% |
| `itertools.permutations.6` | 21.79 µs | 51.31 µs | 2.35× | 42% |
| `itertools.permutations.8` | 1.52 ms | 2.77 ms | 1.82× | 55% |
| `itertools.combinations.12` | 17.40 µs | 32.63 µs | 1.88× | 53% |
| `itertools.combinations.20` | 142.42 µs | 297.21 µs | 2.09× | 48% |
| `itertools.product.10` | 26.35 µs | 65.49 µs | 2.49× | 40% |
| `itertools.product.30` | 636.65 µs | 1.74 ms | 2.73× | 37% |
| `itertools.groupby.100` | 13.67 µs | 29.92 µs | 2.19× | 46% |
| `itertools.groupby.1k` | 144.47 µs | 278.82 µs | 1.93× | 52% |
| `iter.reversed.100` | 352 ns | 478 ns | 1.36× | 74% |
| `iter.reversed.10k` | 29.48 µs | 38.42 µs | 1.30× | 77% |
| `iter.reversed.100k` | 339.16 µs | 374.65 µs | 1.10× | 91% |
| `iter.starmap.100` | 3.16 µs | 4.57 µs | 1.44× | 69% |
| `iter.starmap.10k` | 334.88 µs | 431.22 µs | 1.29× | 78% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.13 ms | 3.28 ms | 1.54× | 65% |
| `call.args3.100k` | 4.42 ms | 4.34 ms | 0.98× | 102% |
| `call.kwargs.100k` | 5.46 ms | 6.03 ms | 1.10× | 91% |
| `call.default.100k` | 4.41 ms | 5.21 ms | 1.18× | 85% |
| `call.varargs.100k` | 5.02 ms | 7.26 ms | 1.45× | 69% |
| `call.varkw.100k` | 8.44 ms | 14.51 ms | 1.72× | 58% |
| `call.mixed.100k` | 9.30 ms | 17.93 ms | 1.93× | 52% |
| `call.lambda_inline.100k` | 6.89 ms | 6.06 ms | 0.88× | 114% |
| `call.lambda_precall.100k` | 3.43 ms | 2.93 ms | 0.85× | 117% |
| `call.closure.100k` | 3.63 ms | 3.11 ms | 0.86× | 116% |
| `call.closure2.100k` | 4.11 ms | 3.84 ms | 0.94× | 107% |
| `call.higher_order.100k` | 4.69 ms | 5.76 ms | 1.23× | 81% |
| `call.builtin_len.100k` | 1.74 ms | 2.23 ms | 1.29× | 78% |
| `call.builtin_isinstance.100k` | 2.38 ms | 3.64 ms | 1.53× | 66% |
| `call.from_list.100k` | 4.70 ms | 3.29 ms | 0.70× | 143% |
| `call.partial.100k` | 6.83 ms | 4.52 ms | 0.66× | 151% |
| `call.lru_cache_hit.100k` | 4.51 ms | 4.25 ms | 0.94× | 106% |
| `call.recursion_fib.20` | 443.72 µs | 560.37 µs | 1.26× | 79% |
| `call.recursion_fib.25` | 5.08 ms | 6.30 ms | 1.24× | 81% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.94 µs | 11.56 µs | 1.67× | 60% |
| `class.create.10k` | 953.34 µs | 1.45 ms | 1.52× | 66% |
| `class.attr_get.100k` | 2.02 ms | 2.73 ms | 1.35× | 74% |
| `class.attr_set.100k` | 1.06 ms | 1.74 ms | 1.64× | 61% |
| `class.getattr.100k` | 2.73 ms | 4.72 ms | 1.73× | 58% |
| `class.setattr.100k` | 3.06 ms | 4.18 ms | 1.37× | 73% |
| `class.method_noargs.100k` | 2.87 ms | 4.28 ms | 1.49× | 67% |
| `class.method_args.100k` | 3.61 ms | 3.82 ms | 1.06× | 94% |
| `class.method_other.100k` | 3.74 ms | 5.89 ms | 1.57× | 64% |
| `class.property_get.100k` | 2.36 ms | 4.04 ms | 1.71× | 58% |
| `class.property_set.100k` | 4.20 ms | 4.08 ms | 0.97× | 103% |
| `class.slots_create.100` | 6.36 µs | 9.88 µs | 1.55× | 64% |
| `class.slots_create.10k` | 639.82 µs | 977.07 µs | 1.53× | 65% |
| `class.slots_get.100k` | 1.61 ms | 1.86 ms | 1.15× | 87% |
| `class.inherit_create_call.100` | 11.94 µs | 20.51 µs | 1.72× | 58% |
| `class.inherit_create_call.10k` | 1.20 ms | 2.01 ms | 1.68× | 60% |
| `class.inherit_super_call.100k` | 6.32 ms | 11.37 ms | 1.80× | 56% |
| `class.dunder_add.100k` | 12.57 ms | 22.27 ms | 1.77× | 56% |
| `class.dunder_getitem.100k` | 3.46 ms | 4.28 ms | 1.24× | 81% |
| `class.dunder_len.100k` | 4.11 ms | 5.50 ms | 1.34× | 75% |
| `class.dunder_iter.10k` | 1.01 ms | 4.97 ms | 4.91× | 20% |
| `class.dunder_repr.10k` | 1.45 ms | 2.50 ms | 1.73× | 58% |
| `class.dunder_str.10k` | 1.41 ms | 2.60 ms | 1.84× | 54% |
| `class.dunder_eq.100k` | 6.35 ms | 9.84 ms | 1.55× | 65% |
| `class.dunder_call.100k` | 5.15 ms | 5.82 ms | 1.13× | 89% |
| `class.dunder_contains.100k` | 5.08 ms | 6.86 ms | 1.35× | 74% |
| `class.classmethod.100k` | 5.83 ms | 3.67 ms | 0.63× | 159% |
| `class.staticmethod.100k` | 4.42 ms | 3.79 ms | 0.86× | 117% |
| `class.isinstance.100k` | 2.69 ms | 3.65 ms | 1.36× | 74% |
| `class.dataclass_create.100` | 17.80 µs | 24.54 µs | 1.38× | 73% |
| `class.dataclass_create.10k` | 1.94 ms | 2.36 ms | 1.22× | 82% |
| `class.dataclass_get.100k` | 1.63 ms | 1.94 ms | 1.19× | 84% |
| `class.namedtuple_create.100` | 34.49 µs | 50.23 µs | 1.46× | 69% |
| `class.namedtuple_create.10k` | 2.82 ms | 4.95 ms | 1.75× | 57% |
| `class.namedtuple_get.100k` | 2.14 ms | 1.87 ms | 0.88× | 114% |
| `class.bind_and_call.100k` | 2.76 ms | 4.32 ms | 1.56× | 64% |
| `class.bound_method.100k` | 2.95 ms | 4.08 ms | 1.39× | 72% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.56 ms | 431.23 µs | 0.17× | 593% |
| `var.global_read.100k` | 1.38 ms | 458.26 µs | 0.33× | 302% |
| `var.global_write.100k` | 1.94 ms | 1.40 ms | 0.72× | 139% |
| `var.module_attr.100k` | 2.24 ms | 3.55 ms | 1.58× | 63% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.96 ms | 1.29 ms | 0.66× | 151% |
| `flow.for_pass.100k` | 592.34 µs | 94.04 µs | 0.16× | 630% |
| `flow.if_elif8.100k` | 3.77 ms | 1.23 ms | 0.33× | 306% |
| `flow.ternary.100k` | 2.03 ms | 559.37 µs | 0.28× | 362% |
| `flow.short_circuit.100k` | 2.14 ms | 462.89 µs | 0.22× | 462% |
| `flow.chained_cmp.100k` | 2.42 ms | 3.08 ms | 1.27× | 79% |
| `flow.break_continue.100k` | 2.03 ms | 1.77 ms | 0.87× | 115% |
| `flow.nested_loop.100x1k` | 1.11 ms | 93.92 µs | 0.08× | 1180% |
| `exc.try_no_exc.100k` | 1.40 ms | 1.47 ms | 1.05× | 95% |
| `exc.try_finally.100k` | 1.41 ms | 1.46 ms | 1.03× | 97% |
| `exc.try_else.100k` | 1.52 ms | 1.73 ms | 1.14× | 88% |
| `exc.raise_valueerror.10k` | 980.78 µs | 4.22 ms | 4.31× | 23% |
| `exc.zero_division.10k` | 1.15 ms | 2.23 ms | 1.94× | 51% |
| `exc.keyerror.10k` | 995.95 µs | 3.51 ms | 3.52× | 28% |
| `exc.indexerror.10k` | 1.03 ms | 2.31 ms | 2.25× | 44% |
| `exc.typeerror.10k` | 2.17 ms | 4.19 ms | 1.93× | 52% |
| `exc.raise_custom.10k` | 1.23 ms | 4.15 ms | 3.38× | 30% |
| `exc.exc_args.10k` | 1.02 ms | 4.79 ms | 4.68× | 21% |
| `exc.with_class.100k` | 4.88 ms | 9.29 ms | 1.90× | 53% |
| `exc.with_contextmanager.10k` | 5.46 ms | 10.41 ms | 1.91× | 52% |
| `exc.assert.100k` | 1.07 ms | 1.26 ms | 1.18× | 85% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.73 µs | 3.79 µs | 1.39× | 72% |
| `deque.push_popleft.10k` | 282.02 µs | 362.30 µs | 1.28× | 78% |
| `deque.push_popleft.100k` | 3.52 ms | 3.63 ms | 1.03× | 97% |
| `deque.append.100` | 1.48 µs | 3.23 µs | 2.18× | 46% |
| `deque.append.10k` | 180.81 µs | 282.55 µs | 1.56× | 64% |
| `deque.append.100k` | 2.16 ms | 2.61 ms | 1.21× | 83% |
| `defaultdict.group.100` | 4.90 µs | 10.25 µs | 2.09× | 48% |
| `defaultdict.group.10k` | 368.18 µs | 515.50 µs | 1.40× | 71% |
| `counter.count.100` | 3.13 µs | 4.45 µs | 1.42× | 70% |
| `counter.count.10k` | 216.09 µs | 238.27 µs | 1.10× | 91% |
| `counter.most_common.100` | 6.76 µs | 5.08 µs | 0.75× | 133% |
| `counter.most_common.10k` | 223.63 µs | 240.68 µs | 1.08× | 93% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 12.34 µs | 8.53 µs | 0.69× | 145% |
| `heapq.push_pop.1k` | 160.31 µs | 128.58 µs | 0.80× | 125% |
| `heapq.push_pop.10k` | 1.99 ms | 1.71 ms | 0.86× | 116% |
| `heapq.heapify.100` | 1.10 µs | 896 ns | 0.81× | 123% |
| `heapq.heapify.1k` | 11.89 µs | 7.55 µs | 0.64× | 157% |
| `heapq.heapify.10k` | 203.70 µs | 130.92 µs | 0.64× | 156% |
| `heapq.nlargest10.100` | 4.07 µs | 13.70 µs | 3.36× | 30% |
| `heapq.nlargest10.1k` | 14.35 µs | 33.21 µs | 2.31× | 43% |
| `heapq.nlargest10.10k` | 103.17 µs | 169.56 µs | 1.64× | 61% |
| `bisect.insort.100` | 5.21 µs | 7.16 µs | 1.37× | 73% |
| `bisect.insort.1k` | 150.53 µs | 139.62 µs | 0.93× | 108% |
| `bisect.insort.10k` | 6.38 ms | 4.88 ms | 0.77× | 131% |
| `bisect.bisect_left.1k` | 1.26 ms | 823.88 µs | 0.66× | 153% |
| `bisect.bisect_left.10k` | 1.63 ms | 1.07 ms | 0.66× | 152% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.41 µs | 1.26 µs | 0.90× | 111% |
| `array.build_int.10k` | 123.71 µs | 96.62 µs | 0.78× | 128% |
| `array.build_int.100k` | 1.28 ms | 924.95 µs | 0.72× | 138% |
| `array.build_float.100` | 1.35 µs | 1.15 µs | 0.85× | 117% |
| `array.build_float.10k` | 116.47 µs | 86.45 µs | 0.74× | 135% |
| `array.build_float.100k` | 1.23 ms | 829.28 µs | 0.68× | 148% |
| `array.iter.100` | 2.56 µs | 3.58 µs | 1.40× | 72% |
| `array.iter.10k` | 246.91 µs | 320.92 µs | 1.30× | 77% |
| `array.iter.100k` | 3.07 ms | 3.12 ms | 1.02× | 98% |
| `array.index.100k` | 2.64 ms | 2.71 ms | 1.03× | 97% |
| `array.store.100` | 2.58 µs | 2.92 µs | 1.13× | 88% |
| `array.store.10k` | 250.04 µs | 269.93 µs | 1.08× | 93% |
| `array.store.100k` | 2.89 ms | 2.62 ms | 0.90× | 111% |
| `struct.pack.100k` | 7.28 ms | 24.87 ms | 3.42× | 29% |
| `struct.unpack.100k` | 4.89 ms | 15.11 ms | 3.09× | 32% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 12.72 ms | 14.94 ms | 1.17× | 85% |
| `datetime.strptime.1k` | 3.29 ms | 5.17 ms | 1.57× | 64% |
| `datetime.add_timedelta.100k` | 5.30 ms | 8.08 ms | 1.53× | 66% |
| `datetime.diff.100k` | 4.95 ms | 7.21 ms | 1.46× | 69% |
| `datetime.fromisoformat.10k` | 788.76 µs | 863.10 µs | 1.09× | 91% |
| `datetime.isoformat.100k` | 33.49 ms | 28.37 ms | 0.85× | 118% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 1.05 ms | 1.24 ms | 1.18× | 85% |
| `decimal.mul.10k` | 1.11 ms | 1.19 ms | 1.07× | 93% |
| `decimal.div.10k` | 1.33 ms | 4.72 ms | 3.54× | 28% |
| `fraction.add.1k` | 314.02 µs | 763.59 µs | 2.43× | 41% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 984 ns | 4.77 µs | 4.85× | 21% |
| `hashlib.sha256.100k` | 51.04 µs | 264.29 µs | 5.18× | 19% |
| `hashlib.md5.1k` | 1.47 µs | 3.78 µs | 2.57× | 39% |
| `hashlib.md5.100k` | 122.99 µs | 197.39 µs | 1.60× | 62% |
| `hashlib.sha1.1k` | 924 ns | 3.85 µs | 4.17× | 24% |
| `hashlib.sha1.100k` | 44.09 µs | 193.99 µs | 4.40× | 23% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 580 ns | 633 ns | 1.09× | 92% |
| `base64.encode.100k` | 35.01 µs | 18.27 µs | 0.52× | 192% |
| `base64.decode.1k` | 798 ns | 664 ns | 0.83× | 120% |
| `base64.decode.100k` | 41.41 µs | 17.17 µs | 0.41× | 241% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 6.73 µs | 5.00 µs | 0.74× | 135% |
| `zlib.compress.100k` | 92.83 µs | 134.99 µs | 1.45× | 69% |
| `zlib.decompress.1k` | 805 ns | 2.43 µs | 3.02× | 33% |
| `zlib.decompress.100k` | 22.26 µs | 55.02 µs | 2.47× | 40% |
| `zlib.crc32.1k` | 170 ns | 142 ns | 0.84× | 120% |
| `zlib.crc32.100k` | 6.55 µs | 2.95 µs | 0.45× | 222% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 4.38 ms | 5.34 ms | 1.22× | 82% |
| `random.randint.100k` | 12.70 ms | 6.01 ms | 0.47× | 211% |
| `random.shuffle.1k` | 10.22 ms | 318.62 µs | 0.03× | 3208% |
| `random.shuffle.10k` | 102.38 ms | 3.13 ms | 0.03× | 3270% |
| `random.choice.10k` | 1.44 ms | 523.99 µs | 0.36× | 276% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.16 ms | 61.70 µs | 0.03× | 3508% |
| `statistics.mean.100k` | 223.61 ms | 6.05 ms | 0.03× | 3698% |
| `statistics.median.1k` | 373.36 µs | 555.17 µs | 1.49× | 67% |
| `statistics.median.100k` | 117.40 ms | 100.80 ms | 0.86× | 116% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 25.17 µs | 58.53 µs | 2.33× | 43% |
| `csv.writerows.10k` | 2.65 ms | 6.61 ms | 2.50× | 40% |
| `csv.reader.100` | 16.77 µs | 39.24 µs | 2.34× | 43% |
| `csv.reader.10k` | 1.77 ms | 4.21 ms | 2.37× | 42% |
| `copy.copy_list.100` | 215 ns | 556 ns | 2.58× | 39% |
| `copy.copy_list.10k` | 15.91 µs | 9.77 µs | 0.61× | 163% |
| `copy.copy_list.100k` | 297.16 µs | 113.37 µs | 0.38× | 262% |
| `copy.deepcopy_list.100` | 145.03 µs | 225.05 µs | 1.55× | 64% |
| `copy.deepcopy_list.10k` | 16.57 ms | 24.57 ms | 1.48× | 67% |
| `copy.deepcopy_records.100` | 135.25 µs | 221.89 µs | 1.64× | 61% |
| `copy.deepcopy_records.10k` | 14.71 ms | 26.01 ms | 1.77× | 57% |
| `io.stringio_write.100` | 3.76 µs | 8.38 µs | 2.23× | 45% |
| `io.stringio_write.10k` | 635.51 µs | 923.77 µs | 1.45× | 69% |
| `io.bytesio_write.100` | 4.17 µs | 4.83 µs | 1.16× | 86% |
| `io.bytesio_write.10k` | 276.23 µs | 450.81 µs | 1.63× | 61% |
| `io.stringio_iter.100` | 12.13 µs | 11.89 µs | 0.98× | 102% |
| `io.stringio_iter.1k` | 123.19 µs | 118.40 µs | 0.96× | 104% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 4.17 µs | 2.91 µs | 0.70× | 143% |
| `json.dumps_ints.10k` | 216.54 µs | 163.05 µs | 0.75× | 133% |
| `json.dumps_ints.100k` | 2.66 ms | 1.66 ms | 0.62× | 160% |
| `json.loads_ints.100` | 4.46 µs | 2.31 µs | 0.52× | 193% |
| `json.loads_ints.10k` | 422.87 µs | 173.47 µs | 0.41× | 244% |
| `json.loads_ints.100k` | 4.67 ms | 1.73 ms | 0.37× | 269% |
| `json.dumps_floats.10k` | 3.03 ms | 488.38 µs | 0.16× | 620% |
| `json.dumps_floats.100k` | 33.94 ms | 4.76 ms | 0.14× | 712% |
| `json.loads_floats.10k` | 1.95 ms | 263.35 µs | 0.13× | 741% |
| `json.loads_floats.100k` | 18.91 ms | 2.81 ms | 0.15× | 672% |
| `json.dumps_strs.100` | 3.89 µs | 3.25 µs | 0.84× | 120% |
| `json.dumps_strs.10k` | 214.79 µs | 196.21 µs | 0.91× | 109% |
| `json.loads_strs.100` | 3.64 µs | 3.86 µs | 1.06× | 94% |
| `json.loads_strs.10k` | 249.89 µs | 411.98 µs | 1.65× | 61% |
| `json.dumps_records.100` | 52.20 µs | 28.97 µs | 0.55× | 180% |
| `json.dumps_records.10k` | 5.63 ms | 3.08 ms | 0.55× | 183% |
| `json.loads_records.100` | 56.56 µs | 42.10 µs | 0.74× | 134% |
| `json.loads_records.10k` | 6.62 ms | 5.18 ms | 0.78× | 128% |
| `json.dumps_dict.100` | 6.62 µs | 4.21 µs | 0.64× | 157% |
| `json.dumps_dict.10k` | 468.38 µs | 289.25 µs | 0.62× | 162% |
| `json.dumps_dict.100k` | 5.99 ms | 3.05 ms | 0.51× | 196% |
| `json.loads_dict.100` | 10.92 µs | 7.41 µs | 0.68× | 147% |
| `json.loads_dict.10k` | 1.36 ms | 745.07 µs | 0.55× | 183% |
| `json.loads_dict.100k` | 20.72 ms | 9.04 ms | 0.44× | 229% |
| `json.dumps_cjk_text.1k` | 4.26 µs | 4.91 µs | 1.15× | 87% |
| `json.dumps_cjk_text.10k` | 34.10 µs | 38.52 µs | 1.13× | 89% |
| `json.loads_cjk_text.1k` | 9.68 µs | 3.13 µs | 0.32× | 309% |
| `json.loads_cjk_text.10k` | 199.89 µs | 25.67 µs | 0.13× | 779% |
| `json.dumps_ascii_text.1k` | 2.07 µs | 1.87 µs | 0.91× | 110% |
| `json.dumps_ascii_text.100k` | 134.15 µs | 72.88 µs | 0.54× | 184% |
| `json.loads_ascii_text.1k` | 1.33 µs | 785 ns | 0.59× | 169% |
| `json.loads_ascii_text.100k` | 62.99 µs | 37.03 µs | 0.59× | 170% |
| `json.dumps_indent_records.100` | 54.70 µs | 43.22 µs | 0.79× | 127% |
| `json.dumps_indent_records.10k` | 6.11 ms | 4.95 ms | 0.81× | 123% |
| `json.dumps_sortkeys_dict.10k` | 1.19 ms | 1.59 ms | 1.34× | 75% |
| `json.roundtrip_records.100` | 103.93 µs | 72.02 µs | 0.69× | 144% |
| `json.roundtrip_records.10k` | 13.56 ms | 8.22 ms | 0.61× | 165% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 102.18 µs | 80.04 µs | 0.78× | 128% |
| `ser.dumps_ints.100k` | 1.18 ms | 806.01 µs | 0.68× | 147% |
| `ser.loads_ints.10k` | 117.36 µs | 69.69 µs | 0.59× | 168% |
| `ser.loads_ints.100k` | 1.83 ms | 740.82 µs | 0.41× | 247% |
| `ser.dumps_floats.100k` | 1.77 ms | 580.35 µs | 0.33× | 305% |
| `ser.loads_floats.100k` | 3.21 ms | 570.04 µs | 0.18× | 564% |
| `ser.dumps_strs.10k` | 463.44 µs | 112.56 µs | 0.24× | 412% |
| `ser.loads_strs.10k` | 258.20 µs | 279.50 µs | 1.08× | 92% |
| `ser.dumps_dict.10k` | 640.60 µs | 204.52 µs | 0.32× | 313% |
| `ser.dumps_dict.100k` | 9.62 ms | 2.19 ms | 0.23× | 439% |
| `ser.loads_dict.10k` | 773.04 µs | 586.92 µs | 0.76× | 132% |
| `ser.loads_dict.100k` | 12.33 ms | 7.00 ms | 0.57× | 176% |
| `ser.dumps_bytes.65k` | 1.77 µs | 10.00 µs | 5.65× | 18% |
| `ser.dumps_bytes.1M` | 243.91 µs | 71.49 µs | 0.29× | 341% |
| `ser.loads_bytes.65k` | 1.77 µs | 10.06 µs | 5.69× | 18% |
| `ser.loads_bytes.1M` | 39.36 µs | 70.46 µs | 1.79× | 56% |
| `ser.dumps_records.1k` | 294.57 µs | 164.98 µs | 0.56× | 179% |
| `ser.dumps_records.10k` | 3.65 ms | 1.88 ms | 0.52× | 194% |
| `ser.loads_records.1k` | 278.67 µs | 399.95 µs | 1.44× | 70% |
| `ser.loads_records.10k` | 4.28 ms | 4.09 ms | 0.96× | 105% |
| `ser.dumps_tuple.100k` | 997.40 µs | 795.54 µs | 0.80× | 125% |
| `ser.loads_tuple.100k` | 1.99 ms | 822.96 µs | 0.41× | 242% |
| `ser.dumps_bigints.1k` | 37.17 µs | 31.00 µs | 0.83× | 120% |
| `ser.loads_bigints.1k` | 30.06 µs | 39.58 µs | 1.32× | 76% |
| `ser.dumps_smalllists.10k` | 833.52 µs | 490.41 µs | 0.59× | 170% |
| `ser.loads_smalllists.10k` | 1.22 ms | 820.96 µs | 0.67× | 149% |
| `ser.dumps_instances.1k` | 508.97 µs | 174.09 µs | 0.34× | 292% |
| `ser.dumps_instances.10k` | 6.75 ms | 1.80 ms | 0.27× | 374% |
| `ser.loads_instances.1k` | 160.57 µs | 302.33 µs | 1.88× | 53% |
| `ser.loads_instances.10k` | 3.02 ms | 3.14 ms | 1.04× | 96% |
| `ser.dumps_small` | 724 ns | 460 ns | 0.64× | 157% |
| `ser.loads_small` | 633 ns | 628 ns | 0.99× | 101% |
| `ser.dumps_deep200` | 6.79 µs | 3.74 µs | 0.55× | 182% |
| `ser.loads_deep200` | 11.45 µs | 7.85 µs | 0.69× | 146% |
| `ser.roundtrip_records.1k` | 647.25 µs | 562.33 µs | 0.87× | 115% |
| `ser.roundtrip_records.10k` | 8.62 ms | 5.80 ms | 0.67× | 149% |
| `ser.roundtrip_bytes.1M` | 549.44 µs | 158.84 µs | 0.29× | 346% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 307.55 µs | 353.74 µs | 1.15× | 87% |
| `file.write_text.10k` | 1.39 ms | 1.72 ms | 1.24× | 81% |
| `file.read_text.1k` | 55.23 µs | 91.56 µs | 1.66× | 60% |
| `file.read_text.10k` | 727.50 µs | 542.83 µs | 0.75× | 134% |
| `file.readlines.1k` | 166.94 µs | 165.28 µs | 0.99× | 101% |
| `file.readlines.10k` | 1.61 ms | 1.23 ms | 0.76× | 131% |
| `file.write_bin.1k` | 227.32 µs | 195.94 µs | 0.86× | 116% |
| `file.write_bin.10k` | 518.38 µs | 464.23 µs | 0.90× | 112% |
| `file.read_bin.1k` | 49.84 µs | 48.71 µs | 0.98× | 102% |
| `file.read_bin.10k` | 94.92 µs | 152.83 µs | 1.61× | 62% |
| `file.iter_lines.1k` | 178.66 µs | 154.13 µs | 0.86× | 116% |
| `file.iter_lines.10k` | 1.73 ms | 1.21 ms | 0.70× | 143% |
| `file.print_to_file.1k` | 776.20 µs | 726.31 µs | 0.94× | 107% |
| `file.print_to_file.10k` | 6.65 ms | 5.56 ms | 0.84× | 120% |

### 4.28 functools（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `functools.reduce.100` | 1.38 µs | 2.78 µs | 2.02× | 50% |
| `functools.reduce.10k` | 142.56 µs | 272.57 µs | 1.91× | 52% |
| `functools.reduce.100k` | 1.67 ms | 2.74 ms | 1.64× | 61% |
| `functools.cmp_to_key.100` | 31.05 µs | 154.70 µs | 4.98× | 20% |
| `functools.cmp_to_key.1k` | 476.74 µs | 2.25 ms | 4.71× | 21% |

### 4.29 operator（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `operator.add.10k` | 324.59 µs | 286.65 µs | 0.88× | 113% |
| `operator.add.100k` | 3.84 ms | 2.88 ms | 0.75× | 134% |
| `operator.itemgetter.10k` | 622.22 µs | 1.17 ms | 1.88× | 53% |
| `operator.itemgetter.100k` | 5.91 ms | 12.01 ms | 2.03× | 49% |

### 4.30 string（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `string.template.1k` | 886.32 µs | 784.13 µs | 0.88× | 113% |
| `string.template.10k` | 9.04 ms | 7.91 ms | 0.88× | 114% |
| `string.capwords.10k` | 3.80 ms | 10.75 ms | 2.83× | 35% |
| `string.capwords.100k` | 39.77 ms | 107.95 ms | 2.71× | 37% |

### 4.31 textwrap（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 111.83 µs | 181.29 µs | 1.62× | 62% |
| `textwrap.wrap.10k` | 1.12 ms | 1.80 ms | 1.60× | 62% |
| `textwrap.fill.1k` | 122.06 µs | 181.21 µs | 1.48× | 67% |
| `textwrap.fill.10k` | 1.16 ms | 1.79 ms | 1.54× | 65% |

### 4.32 difflib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `difflib.ratio.200` | 40.36 µs | 76.46 µs | 1.89× | 53% |
| `difflib.ratio.2k` | 328.19 µs | 623.89 µs | 1.90× | 53% |

### 4.33 urllib.parse（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 16.96 ms | 45.16 ms | 2.66× | 38% |
| `urllib.parse.urlparse.100k` | 175.92 ms | 455.71 ms | 2.59× | 39% |
| `urllib.parse.urlencode.10k` | 36.34 ms | 85.86 ms | 2.36× | 42% |
| `urllib.parse.urlencode.100k` | 354.72 ms | 874.95 ms | 2.47× | 41% |
| `urllib.parse.quote.10k` | 31.16 ms | 51.24 ms | 1.64× | 61% |
| `urllib.parse.quote.100k` | 321.63 ms | 533.41 ms | 1.66× | 60% |
| `urllib.parse.parse_qs.10k` | 34.16 ms | 70.53 ms | 2.06× | 48% |
| `urllib.parse.parse_qs.100k` | 356.71 ms | 737.18 ms | 2.07× | 48% |

### 4.34 ipaddress（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 18.59 ms | 34.27 ms | 1.84× | 54% |
| `ipaddress.parse.100k` | 192.77 ms | 353.20 ms | 1.83× | 55% |
| `ipaddress.contains.10k` | 1.08 ms | 1.18 ms | 1.09× | 92% |
| `ipaddress.contains.100k` | 10.47 ms | 11.89 ms | 1.14× | 88% |

### 4.35 fnmatch（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 2.50 ms | 2.51 ms | 1.01× | 99% |
| `fnmatch.fnmatchcase.100k` | 26.08 ms | 25.49 ms | 0.98× | 102% |

### 4.36 shlex（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `shlex.split.10k` | 90.30 ms | 110.98 ms | 1.23× | 81% |
| `shlex.split.100k` | 951.22 ms | 1147.37 ms | 1.21× | 83% |

### 4.37 configparser（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `configparser.read_string.100` | 6.48 ms | 1.26 ms | 0.20× | 512% |
| `configparser.read_string.1k` | 64.75 ms | 12.53 ms | 0.19× | 517% |
| `configparser.get.10k` | 52.64 ms | 49.70 ms | 0.94× | 106% |
| `configparser.get.100k` | 581.77 ms | 512.98 ms | 0.88× | 113% |

### 4.38 tomllib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tomllib.loads.100` | 4.33 ms | 6.90 ms | 1.59× | 63% |
| `tomllib.loads.1k` | 44.53 ms | 69.97 ms | 1.57× | 64% |

### 4.39 hmac（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hmac.sha256.1k` | 2.66 µs | 4.96 µs | 1.86× | 54% |
| `hmac.sha256.100k` | 52.36 µs | 265.01 µs | 5.06× | 20% |

### 4.40 binascii（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 643 ns | 1.03 µs | 1.60× | 62% |
| `binascii.hexlify.100k` | 50.95 µs | 65.97 µs | 1.29× | 77% |
| `binascii.unhexlify.1k` | 1.13 µs | 1.34 µs | 1.18× | 85% |
| `binascii.unhexlify.100k` | 99.82 µs | 86.08 µs | 0.86× | 116% |
| `binascii.a2b_base64.1k` | 591 ns | 838 ns | 1.42× | 71% |
| `binascii.a2b_base64.100k` | 38.48 µs | 27.50 µs | 0.71× | 140% |

### 4.41 uuid（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 1.65 ms | 4.55 ms | 2.76× | 36% |
| `uuid.uuid5.10k` | 17.37 ms | 44.42 ms | 2.56× | 39% |
| `uuid.parse.10k` | 8.76 ms | 16.71 ms | 1.91× | 52% |
| `uuid.parse.100k` | 85.23 ms | 171.16 ms | 2.01× | 50% |

### 4.42 gzip（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `gzip.compress.1k` | 6.65 µs | 5.97 µs | 0.90× | 111% |
| `gzip.compress.100k` | 98.68 µs | 115.34 µs | 1.17× | 86% |
| `gzip.decompress.1k` | 1.83 µs | 2.53 µs | 1.38× | 72% |
| `gzip.decompress.100k` | 28.55 µs | 60.60 µs | 2.12× | 47% |

### 4.43 pathlib/posixpath（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 25.07 ms | 24.81 ms | 0.99× | 101% |
| `pathlib.pure_ops.100k` | 262.36 ms | 256.65 ms | 0.98× | 102% |
| `posixpath.normpath.10k` | 5.81 ms | 13.88 ms | 2.39× | 42% |
| `posixpath.normpath.100k` | 59.01 ms | 134.09 ms | 2.27× | 44% |

### 4.44 pprint（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pprint.pformat.100` | 792.93 µs | 1.42 ms | 1.80× | 56% |
| `pprint.pformat.1k` | 8.19 ms | 14.00 ms | 1.71× | 58% |

### 4.45 colorsys（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 5.06 ms | 6.73 ms | 1.33× | 75% |
| `colorsys.hsv_rgb.100k` | 47.36 ms | 68.00 ms | 1.44× | 70% |

### 4.46 quopri（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `quopri.encode.1k` | 5.36 µs | 5.96 µs | 1.11× | 90% |
| `quopri.encode.100k` | 431.96 µs | 514.53 µs | 1.19× | 84% |
| `quopri.decode.1k` | 755 ns | 1.94 µs | 2.57× | 39% |
| `quopri.decode.100k` | 51.94 µs | 117.25 µs | 2.26× | 44% |

### 4.47 email（3 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `email.parseaddr.10k` | 67.75 ms | 24.58 ms | 0.36× | 276% |
| `email.parseaddr.100k` | 752.49 ms | 250.84 ms | 0.33× | 300% |
| `email.parser.1k` | 10.28 ms | 21.12 ms | 2.05× | 49% |

### 4.48 html（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `html.escape.10k` | 24.77 ms | 44.31 ms | 1.79× | 56% |
| `html.escape.100k` | 253.62 ms | 460.50 ms | 1.82× | 55% |

### 4.49 math（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `math.gcd.10k` | 713.04 µs | 840.08 µs | 1.18× | 85% |
| `math.gcd.100k` | 7.21 ms | 8.38 ms | 1.16× | 86% |
| `math.isqrt.10k` | 403.82 µs | 539.58 µs | 1.34× | 75% |
| `math.isqrt.100k` | 4.59 ms | 5.36 ms | 1.17× | 86% |
| `math.factorial.10k` | 2.91 ms | 3.77 ms | 1.29× | 77% |
| `math.factorial.100k` | 31.54 ms | 37.58 ms | 1.19× | 84% |
| `math.comb.10k` | 674.39 µs | 959.68 µs | 1.42× | 70% |
| `math.comb.100k` | 8.01 ms | 9.62 ms | 1.20× | 83% |

### 4.50 sqlite3（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 112.48 µs | 302.82 µs | 2.69× | 37% |
| `sqlite3.memory_crud.1k` | 1.40 ms | 2.40 ms | 1.72× | 58% |

### 4.51 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.64 ms | 3.02 ms | 1.14× | 87% |
| `utf8.cjk_len.100k` | 2.95 ms | 2.46 ms | 0.83× | 120% |
| `utf8.cjk_index10k.10k` | 5.33 ms | 6.06 ms | 1.14× | 88% |
| `utf8.cjk_index_neg.10k` | 5.68 ms | 6.27 ms | 1.10× | 91% |
| `utf8.cjk_step.10k` | 80.96 µs | 234.12 µs | 2.89× | 35% |
| `utf8.cjk_reverse.10k` | 492.88 µs | 1.11 ms | 2.26× | 44% |
| `utf8.cjk_rfind.100k` | 1.46 ms | 882.24 µs | 0.60× | 165% |
| `utf8.cjk_in.10k` | 3.08 ms | 4.30 ms | 1.40× | 72% |
| `utf8.cjk_count.100k` | 2.37 ms | 3.43 ms | 1.44× | 69% |
| `utf8.cjk_replace.10k` | 91.01 µs | 521.85 µs | 5.73× | 17% |
| `utf8.cjk_split.100k` | 54.51 ms | 61.86 ms | 1.13× | 88% |
| `utf8.cjk_join.10k` | 11.17 ms | 5.74 ms | 0.51× | 195% |
| `utf8.cjk_upper.10k` | 28.92 ms | 27.92 ms | 0.97× | 104% |
| `utf8.cjk_lower.10k` | 25.54 ms | 12.25 ms | 0.48× | 208% |
| `utf8.cjk_startswith.100k` | 2.48 ms | 4.04 ms | 1.63× | 62% |
| `utf8.cjk_iter_ord.10k` | 26.25 ms | 8.99 ms | 0.34× | 292% |
| `utf8.cjk_cmp.10k` | 4.54 ms | 6.45 ms | 1.42× | 70% |
| `utf8.cjk_hash.100k` | 3.74 ms | 4.03 ms | 1.08× | 93% |
| `utf8.cjk_index.100k` | 4.13 ms | 5.62 ms | 1.36× | 74% |
| `utf8.cjk_slice.1k` | 114 ns | 451 ns | 3.94× | 25% |
| `utf8.cjk_slice.10k` | 416 ns | 2.39 µs | 5.76× | 17% |
| `utf8.cjk_iter.10k` | 206.67 µs | 525.04 µs | 2.54× | 39% |
| `utf8.cjk_iter.100k` | 1.99 ms | 5.23 ms | 2.63× | 38% |
| `utf8.cjk_find.10k` | 380 ns | 260 ns | 0.68× | 146% |
| `utf8.cjk_find.100k` | 363 ns | 264 ns | 0.73× | 138% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`build/tmp/compare_2026-12-26_pylua_only.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.09 ms | 2.15 ms | 1.03× |
| `thread.spawn_join.10` | 4.96 ms | 4.97 ms | 1.00× |
| `thread.spawn_join.100` | 62.51 ms | 62.27 ms | 1.00× |
| `thread.spawn_join_seq.1` | 2.03 ms | 2.09 ms | 1.03× |
| `thread.spawn_join_seq.10` | 20.71 ms | 21.06 ms | 1.02× |
| `thread.spawn_join_seq.100` | 207.21 ms | 212.80 ms | 1.03× |
| `thread.spawn_join_args.1` | 2.06 ms | 2.13 ms | 1.03× |
| `thread.spawn_join_args.10` | 5.13 ms | 5.11 ms | 1.00× |
| `thread.spawn_join_args.100` | 61.46 ms | 62.71 ms | 1.02× |
| `thread.cpu_parallel.1` | 2.51 ms | 2.59 ms | 1.03× |
| `thread.cpu_parallel.2` | 3.21 ms | 3.15 ms | 0.98× |
| `thread.cpu_parallel.4` | 4.30 ms | 4.41 ms | 1.03× |
| `thread.cpu_parallel.8` | 5.62 ms | 5.84 ms | 1.04× |
| `thread.cpu_pool.1` | 616.18 µs | 615.82 µs | 1.00× |
| `thread.cpu_pool.2` | 867.08 µs | 847.91 µs | 0.98× |
| `thread.cpu_pool.4` | 1.16 ms | 1.23 ms | 1.06× |
| `thread.cpu_pool.8` | 1.36 ms | 1.42 ms | 1.04× |
| `thread.channel_copy.int.1000msgs` | 826.95 µs | 826.86 µs | 1.00× |
| `thread.channel_copy.str1k.100msgs` | 159.62 µs | 162.99 µs | 1.02× |
| `thread.channel_copy.bytes64k.20msgs` | 270.79 µs | 303.34 µs | 1.12× |
| `thread.channel_copy.list10k.20msgs` | 2.65 ms | 2.66 ms | 1.01× |
| `thread.channel_copy.dict10k.20msgs` | 15.38 ms | 14.32 ms | 0.93× |
| `thread.channel_copy.recs1k.10msgs` | 5.52 ms | 5.43 ms | 0.98× |
| `thread.sharedq_enq.1k.1000msgs` | 78.83 µs | 81.78 µs | 1.04× |
| `thread.sharedq_deq.1k.1000msgs` | 105.83 µs | 104.80 µs | 0.99× |
| `thread.sharedq_bytes.1k.1000msgs` | 518.33 µs | 538.71 µs | 1.04× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 516.86 µs | 512.88 µs | 0.99× |
| `thread.sharedq_enq.65k.20msgs` | 59.34 µs | 60.41 µs | 1.02× |
| `thread.sharedq_deq.65k.20msgs` | 73.14 µs | 71.79 µs | 0.98× |
| `thread.sharedq_bytes.65k.20msgs` | 370.04 µs | 362.84 µs | 0.98× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 347.16 µs | 355.74 µs | 1.02× |
| `thread.sharedq_enq.1M.5msgs` | 427.12 µs | 441.78 µs | 1.03× |
| `thread.sharedq_deq.1M.5msgs` | 208.38 µs | 222.18 µs | 1.07× |
| `thread.sharedq_bytes.1M.5msgs` | 1.24 ms | 1.30 ms | 1.05× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.02 ms | 1.05 ms | 1.03× |
| `thread.result_copy.bytes64k` | 2.13 ms | 2.21 ms | 1.04× |
| `thread.result_copy.list10k` | 2.42 ms | 2.44 ms | 1.01× |
| `thread.result_copy.recs1k` | 3.34 ms | 3.33 ms | 1.00× |
| `thread.shared_array_write.1` | 3.47 ms | 3.57 ms | 1.03× |
| `thread.shared_array_write.4` | 1.82 ms | 1.87 ms | 1.03× |
| `thread.shared_array_read.1` | 2.94 ms | 3.05 ms | 1.04× |
| `thread.shared_array_read.4` | 1.52 ms | 1.56 ms | 1.03× |
| `thread.pingpong.100` | 2.25 ms | 2.28 ms | 1.01× |

## 6. 校验和不一致 / 未通过 / 不支持的用例（0）

| 用例 | 状态 | 说明 |
|---|---|---|

## 7. 复现

```bat
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --rounds 2 --reps 3 --target 0.04   :: 全量测量（850 个用例，约 20 分钟），出报告
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --smoke                                :: 冒烟：快速跑一遍，只报失败
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --filter str --rounds 1 --no-report     :: 只跑一部分
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --baseline none                        :: 线程用例不与基线比较（--baseline <json> 指定基线，缺省取 build/tmp 最新）
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --from-json build\tmp\compare_2026-12-21.json   :: 不重测，用已落盘的结果 JSON 重建 §1–§7（JSON 默认落在 build/tmp，未入库）
build\pylua.exe benchmarks\vs_cpython\bench_suite.py list.append.10k                                          :: 单独跑一个用例
```

套件在 `benchmarks/vs_cpython/`：`bench_cases_core.py`（内置类型与语言特性）、`bench_cases_lib.py`（标准库 / 序列化 / 文件 IO / 线程）、`bench_cases_modules.py`（functools/operator/string/textwrap/difflib/urllib.parse/ipaddress/fnmatch/shlex/configparser/tomllib/hmac/binascii/uuid/gzip/pathlib/pprint/colorsys/quopri/email/html/math）、`bench_cases_utf8.py`（UTF-8 字符串，CJK 用例先开侧表）定义用例，`bench_kit.py`（注册、数据、运行时适配）、`bench_workers.py`（线程 worker）、`bench_suite.py`（两侧通用的计时 harness）、`run_compare.py`（编排与报告）。同一份源码在两个运行时上运行，差异只在适配层。


## 8. 本次结论（优化后与上次对照）

> 完整逐项对照见 `docs/性能对比_CPython3.15.2_2026-12-26_优化后_上次对照.md`；本次仅重测 PyLua 侧（`compare_2026-12-26_pylua_only_after.json`），CPython 沿用上次 `compare_2026-12-25_round2.json`。

- **全量口径**：850 用例（与 CPython 可比 807，线程用例 43）。全量可比用例几何平均耗时比 **1.00× → 0.99×**（-1.0%）；同口径可比用例（807 个）几何平均耗时比 **1.00× → 0.99×**（-1.0%）。
- **PyLua 自身纵向变化**：850 个可纵向对照用例（含线程）raw 几何平均 **0.99x**（中位 1.00x）。变快 <0.95× **110** 项、<0.90× **33** 项；变慢 >1.05× **53** 项、>1.10× **10** 项；持平 ±5% **687** 项。
- **用例状态**：850 个用例两侧/两轮均正常产出结果，无校验和不一致、无失败用例。
- **本轮主要改善（raw 本次/上次，Top 12）**：

| 用例 | 上次 PyLua | 本次 PyLua | 本次/上次 | 上次 PyLua/CPython | 本次 PyLua/CPython |
|---|---:|---:|---:|---:|---:|
| `list.mul.100k` | 52.59 µs | 32.06 µs | **0.61x** | 1.03× | 0.63× |
| `shlex.split.10k` | 160.87 ms | 110.98 ms | **0.69x** | 1.78× | 1.23× |
| `shlex.split.100k` | 1626.79 ms | 1147.37 ms | **0.71x** | 1.71× | 1.21× |
| `json.loads_records.100` | 57.47 µs | 42.10 µs | **0.73x** | 1.02× | 0.74× |
| `copy.deepcopy_records.10k` | 35.39 ms | 26.01 ms | **0.73x** | 2.41× | 1.77× |
| `email.parser.1k` | 27.47 ms | 21.12 ms | **0.77x** | 2.67× | 2.05× |
| `set.union.10k` | 3.09 ms | 2.42 ms | **0.78x** | 0.58× | 0.45× |
| `list.slice_copy.100k` | 104.92 µs | 82.38 µs | **0.79x** | 0.35× | 0.27× |
| `gen.pipeline.100k` | 3.43 ms | 2.73 ms | **0.80x** | 1.21× | 0.96× |
| `re.sub.100` | 3.14 µs | 2.53 µs | **0.81x** | 1.20× | 0.97× |
| `gen.pipeline.10k` | 346.30 µs | 280.09 µs | **0.81x** | 1.23× | 1.00× |
| `dict.merge_bar.10k` | 2.71 ms | 2.21 ms | **0.82x** | 0.71× | 0.58× |

- **明显回退项（raw >1.05×，需结合方差复测确认）**：

| 用例 | 上次 PyLua | 本次 PyLua | 本次/上次 | 上次 PyLua/CPython | 本次 PyLua/CPython |
|---|---:|---:|---:|---:|---:|
| `bytes.iter.100k` | 1.75 ms | 2.04 ms | **1.16x** | 1.10× | 1.28× |
| `int.from_bytes.100k` | 3.19 ms | 3.66 ms | **1.14x** | 0.43× | 0.49× |
| `utf8.cjk_count.100k` | 3.01 ms | 3.43 ms | **1.14x** | 1.27× | 1.44× |
| `bytes.iter.10k` | 174.41 µs | 197.71 µs | **1.13x** | 1.18× | 1.34× |
| `bytearray.iter.100` | 1.81 µs | 2.04 µs | **1.13x** | 1.35× | 1.52× |
| `quopri.decode.1k` | 1.73 µs | 1.94 µs | **1.12x** | 2.29× | 2.57× |
| `thread.channel_copy.bytes64k.20msgs` | 270.79 µs | 303.34 µs | **1.12x** | — | — |
| `utf8.cjk_hash.100k` | 3.62 ms | 4.03 ms | **1.11x** | 0.97× | 1.08× |
| `str.count.100` | 56 ns | 62 ns | **1.11x** | 0.77× | 0.86× |
| `str.split_space.10k` | 34.25 µs | 37.78 µs | **1.10x** | 1.06× | 1.16× |
| `memoryview.iter.10k` | 183.33 µs | 201.32 µs | **1.10x** | 1.05× | 1.16× |
| `dict.get_int.100` | 2.92 ms | 3.20 ms | **1.10x** | 0.94× | 1.03× |

- **按分组看本轮优化效果（PyLua 自身 raw 几何平均，<1 为变快）**：

| 分组 | 用例数 | 上次 PyLua/CPython | 本次 PyLua/CPython | 本次/上次几何平均 | 中位变化 | 改善(<0.95) | 回退(>1.05) |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.57× | 0.57× | 0.99x | 1.00x | 3 | 1 |
| 字符串 | 76 | 1.15× | 1.15× | 1.01x | 1.00x | 9 | 13 |
| 正则 | 12 | 0.95× | 0.91× | 0.96x | 0.97x | 2 | 0 |
| bytes | 46 | 0.89× | 0.89× | 1.01x | 1.00x | 8 | 8 |
| list | 99 | 0.72× | 0.69× | 0.96x | 0.98x | 27 | 2 |
| tuple | 12 | 0.40× | 0.40× | 0.99x | 1.00x | 1 | 1 |
| dict | 71 | 1.27× | 1.26× | 0.99x | 0.99x | 10 | 3 |
| set | 36 | 1.17× | 1.13× | 0.96x | 0.99x | 13 | 1 |
| 迭代器与生成器 | 61 | 1.02× | 1.02× | 1.00x | 1.01x | 5 | 2 |
| 函数调用 | 19 | 1.13× | 1.12× | 1.00x | 1.01x | 2 | 0 |
| 类与对象 | 37 | 1.47× | 1.43× | 0.97x | 1.00x | 11 | 3 |
| 变量访问 | 4 | 0.50× | 0.50× | 1.01x | 1.01x | 0 | 0 |
| 控制流与异常 | 21 | 1.04× | 1.03× | 1.00x | 1.00x | 0 | 0 |
| collections | 12 | 1.31× | 1.32× | 1.01x | 1.01x | 0 | 1 |
| heapq/bisect | 14 | 0.98× | 0.99× | 1.01x | 1.02x | 0 | 1 |
| array/struct | 15 | 1.10× | 1.11× | 1.01x | 1.00x | 1 | 2 |
| datetime | 6 | 1.26× | 1.25× | 1.00x | 1.00x | 0 | 0 |
| decimal | 4 | 1.80× | 1.82× | 1.01x | 1.01x | 0 | 1 |
| hashlib | 6 | 3.47× | 3.52× | 1.01x | 1.01x | 0 | 0 |
| base64 | 4 | 0.67× | 0.67× | 0.99x | 0.99x | 0 | 0 |
| zlib | 6 | 1.20× | 1.20× | 1.00x | 1.00x | 0 | 0 |
| random | 5 | 0.18× | 0.18× | 1.01x | 1.01x | 0 | 0 |
| statistics | 4 | 0.18× | 0.18× | 1.01x | 1.01x | 0 | 0 |
| csv/copy/io | 17 | 1.50× | 1.48× | 0.98x | 1.00x | 2 | 1 |
| JSON | 37 | 0.55× | 0.55× | 1.00x | 1.00x | 2 | 1 |
| 序列化 | 37 | 0.68× | 0.67× | 0.99x | 0.99x | 5 | 1 |
| 文件IO | 14 | 1.00× | 0.98× | 0.98x | 0.99x | 2 | 0 |
| functools | 5 | 2.68× | 2.72× | 1.01x | 1.01x | 0 | 0 |
| operator | 4 | 1.25× | 1.26× | 1.01x | 1.02x | 0 | 0 |
| string | 4 | 1.58× | 1.56× | 0.99x | 0.99x | 0 | 0 |
| textwrap | 4 | 1.58× | 1.56× | 0.99x | 1.00x | 0 | 0 |
| difflib | 2 | 1.88× | 1.90× | 1.01x | 1.01x | 0 | 0 |
| urllib.parse | 8 | 2.12× | 2.16× | 1.02x | 1.01x | 0 | 0 |
| ipaddress | 4 | 1.44× | 1.43× | 0.99x | 1.00x | 0 | 0 |
| fnmatch | 2 | 0.97× | 0.99× | 1.02x | 1.03x | 0 | 0 |
| shlex | 2 | 1.75× | 1.22× | 0.70x | 0.71x | 2 | 0 |
| configparser | 4 | 0.42× | 0.42× | 1.00x | 1.01x | 0 | 0 |
| tomllib | 2 | 1.59× | 1.58× | 1.00x | 1.01x | 0 | 0 |
| hmac | 2 | 3.05× | 3.07× | 1.01x | 1.01x | 0 | 0 |
| binascii | 6 | 1.16× | 1.14× | 0.98x | 0.98x | 0 | 0 |
| uuid | 4 | 2.22× | 2.28× | 1.03x | 1.03x | 0 | 0 |
| gzip | 4 | 1.33× | 1.32× | 1.00x | 0.99x | 0 | 0 |
| pathlib/posixpath | 4 | 1.50× | 1.51× | 1.01x | 1.01x | 0 | 0 |
| pprint | 2 | 1.82× | 1.75× | 0.97x | 0.97x | 0 | 0 |
| colorsys | 2 | 1.35× | 1.38× | 1.03x | 1.03x | 0 | 0 |
| quopri | 4 | 1.64× | 1.66× | 1.02x | 1.00x | 0 | 1 |
| email | 3 | 0.69× | 0.63× | 0.91x | 0.98x | 1 | 0 |
| html | 2 | 1.78× | 1.80× | 1.01x | 1.04x | 0 | 0 |
| math | 8 | 1.23× | 1.24× | 1.01x | 1.01x | 0 | 0 |
| sqlite3 | 2 | 2.13× | 2.15× | 1.01x | 1.02x | 0 | 0 |
| utf8字符串比较 | 25 | 1.31× | 1.33× | 1.02x | 1.02x | 3 | 6 |
| 多线程 | 43 | — | — | 1.02x | 1.02x | 1 | 4 |

- **针对性观察（对应 P0/P1/P2 优化点）**：- 生成器 `for` 内联恢复路径在 `gen.pipeline.*` 上有可见收益（0.80–0.87x）；- `class.dunder_contains` / `class.dunder_eq` 0.87–0.88x、`class.create.*` 0.82–0.86x、`call.builtin_len` 0.89x、`call.builtin_isinstance` 0.93x；- 但 `exc.*` 异常用例基本持平（0.96–1.02x），说明当前基准的 raise/捕获形态未充分命中新增的帧内异常快路径，或异常开销主体不在被优化段；- `gen.func/exp/yield_from` 与 `iter.next` 持平，`str.iter.*` 反而 1.07–1.09x、`bytes.iter.*` 1.09–1.16x，后者包含非 ASCII/FORITER 路径覆盖与测量波动，建议结合方差复测确认，不能归为定论回退。
- **说明**：上次 PyLua 基线 JSON 生成于 09:33，当前构建还包含其后的 `b0fb93d4`（代码审查 P0–P3 修复、builtins 模块与只读 locals），以及 `ff36d348`（P0 帧内异常快路径/类型 dunder 缓存/T_TYPE 调用/FORITER __next__ 续杯）、`3f68dbad`（P1 内联内建调用快路径/bind_args 关键字路径/无栈生成器内联 resume·yield）、`4e4b6934`（P2 str.iter ASCII 快路径与冷路径外提）。两次测量间隔约数小时，同一机器仍可能存在频率/负载漂移；未受本轮提交影响的分组若同步小幅变化，应视为噪声。综合看本轮优化对全量几何平均的净影响约 -1.0%，收益集中在少数特定热路径用例，尚无跨全组的显著提升。

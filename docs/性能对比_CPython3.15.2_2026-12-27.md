# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-27）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 28 / ABI 12）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe` |
| 计时 | `time.monotonic`；每用例两侧各起独立进程；进程内校准到约 40 ms 一轮、每轮计 3 次取最小；两侧交错共 2 轮，再取最小 |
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
| 几何平均耗时比（PyOnLua / CPython） | **1.04×**（相对速度 96%） |
| 中位耗时比 | 1.20× |
| PyLua 更快（<1×） | 306 |
| 持平（1–1.5×） | 222 |
| 慢（1.5–10×） | 279 |
| 很慢（≥10×） | 0 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 110 |
| 0.5–1× | 196 |
| 1–2× | 356 |
| 2–5× | 131 |
| 5–10× | 14 |
| 10–50× | 0 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.59× | 0.79× | 14 | 9 | 0 | 0 |
| 字符串 | 76 | 1.18× | 1.26× | 24 | 52 | 0 | 0 |
| 正则 | 12 | 0.97× | 0.88× | 9 | 3 | 0 | 0 |
| bytes | 46 | 0.94× | 1.09× | 22 | 24 | 0 | 0 |
| list | 99 | 0.72× | 1.00× | 47 | 52 | 0 | 0 |
| tuple | 12 | 0.40× | 0.72× | 9 | 3 | 0 | 0 |
| dict | 71 | 1.24× | 1.17× | 23 | 48 | 0 | 0 |
| set | 36 | 1.18× | 1.21× | 12 | 24 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.08× | 1.58× | 12 | 49 | 0 | 0 |
| 函数调用 | 19 | 1.26× | 1.30× | 5 | 14 | 0 | 0 |
| 类与对象 | 37 | 1.56× | 1.68× | 3 | 34 | 0 | 0 |
| 变量访问 | 4 | 0.55× | 0.89× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.13× | 1.27× | 7 | 14 | 0 | 0 |
| collections | 12 | 1.40× | 1.43× | 1 | 11 | 0 | 0 |
| heapq/bisect | 14 | 1.08× | 0.93× | 10 | 4 | 0 | 0 |
| array/struct | 15 | 1.22× | 1.09× | 5 | 10 | 0 | 0 |
| datetime | 6 | 1.37× | 1.62× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.26× | 2.85× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 3.91× | 4.78× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.70× | 0.88× | 3 | 1 | 0 | 0 |
| zlib | 6 | 1.33× | 1.51× | 3 | 3 | 0 | 0 |
| random | 5 | 0.20× | 0.40× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.20× | 0.97× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.44× | 1.53× | 5 | 12 | 0 | 0 |
| JSON | 37 | 0.59× | 0.71× | 30 | 7 | 0 | 0 |
| 序列化 | 37 | 0.74× | 0.73× | 27 | 10 | 0 | 0 |
| 文件IO | 14 | 1.14× | 1.09× | 4 | 10 | 0 | 0 |
| functools | 5 | 2.91× | 2.16× | 0 | 5 | 0 | 0 |
| operator | 4 | 1.31× | 1.98× | 2 | 2 | 0 | 0 |
| string | 4 | 1.50× | 2.45× | 2 | 2 | 0 | 0 |
| textwrap | 4 | 1.54× | 1.56× | 0 | 4 | 0 | 0 |
| difflib | 2 | 2.15× | 2.21× | 0 | 2 | 0 | 0 |
| urllib.parse | 8 | 2.26× | 2.62× | 0 | 8 | 0 | 0 |
| ipaddress | 4 | 1.60× | 1.95× | 0 | 4 | 0 | 0 |
| fnmatch | 2 | 1.09× | 1.09× | 0 | 2 | 0 | 0 |
| shlex | 2 | 1.38× | 1.42× | 0 | 2 | 0 | 0 |
| configparser | 4 | 0.45× | 0.93× | 4 | 0 | 0 | 0 |
| tomllib | 2 | 1.74× | 1.76× | 0 | 2 | 0 | 0 |
| hmac | 2 | 3.21× | 5.58× | 0 | 2 | 0 | 0 |
| binascii | 6 | 1.19× | 1.33× | 2 | 4 | 0 | 0 |
| uuid | 4 | 2.31× | 2.50× | 0 | 4 | 0 | 0 |
| gzip | 4 | 1.42× | 1.51× | 1 | 3 | 0 | 0 |
| pathlib/posixpath | 4 | 1.58× | 2.33× | 0 | 4 | 0 | 0 |
| pprint | 2 | 1.95× | 1.96× | 0 | 2 | 0 | 0 |
| colorsys | 2 | 1.49× | 1.51× | 0 | 2 | 0 | 0 |
| quopri | 4 | 1.79× | 2.39× | 0 | 4 | 0 | 0 |
| email | 3 | 0.69× | 0.39× | 2 | 1 | 0 | 0 |
| html | 2 | 1.86× | 1.87× | 0 | 2 | 0 | 0 |
| math | 8 | 1.38× | 1.38× | 0 | 8 | 0 | 0 |
| sqlite3 | 2 | 3.28× | 3.55× | 0 | 2 | 0 | 0 |
| utf8字符串比较 | 25 | 1.45× | 1.22× | 7 | 18 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 606.51 µs | 186 ns | <0.01× |
| `range.sum.10k` | 57.92 µs | 186 ns | <0.01× |
| `statistics.mean.100k` | 196.97 ms | 5.97 ms | 0.03× |
| `statistics.mean.1k` | 2.04 ms | 63.53 µs | 0.03× |
| `random.shuffle.1k` | 9.51 ms | 308.19 µs | 0.03× |
| `random.shuffle.10k` | 94.93 ms | 3.09 ms | 0.03× |
| `list.index_method.10k` | 441.95 µs | 14.72 µs | 0.03× |
| `list.count.10k` | 419.12 µs | 15.90 µs | 0.04× |
| `bytes.sum.100k` | 230.56 µs | 11.12 µs | 0.05× |
| `bytes.sum.10k` | 23.60 µs | 1.26 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `str.repeat.100k` | 3.29 µs | 28.90 µs | 8.79× |
| `bytes.repeat.100k` | 3.25 µs | 28.39 µs | 8.74× |
| `bytes.repeat.10k` | 338 ns | 2.17 µs | 6.43× |
| `ser.loads_bytes.65k` | 1.53 µs | 9.71 µs | 6.33× |
| `str.repeat.10k` | 349 ns | 2.19 µs | 6.26× |
| `utf8.cjk_replace.10k` | 84.03 µs | 505.58 µs | 6.02× |
| `ser.dumps_bytes.65k` | 1.59 µs | 9.49 µs | 5.95× |
| `utf8.cjk_slice.10k` | 408 ns | 2.37 µs | 5.83× |
| `hashlib.sha256.100k` | 45.33 µs | 263.45 µs | 5.81× |
| `hmac.sha256.100k` | 47.26 µs | 263.80 µs | 5.58× |
| `functools.cmp_to_key.100` | 27.25 µs | 146.83 µs | 5.39× |
| `str.encode_ascii.100k` | 1.83 µs | 9.84 µs | 5.37× |
| `hashlib.sha256.1k` | 846 ns | 4.49 µs | 5.30× |
| `functools.cmp_to_key.1k` | 418.92 µs | 2.11 ms | 5.05× |
| `class.dunder_iter.10k` | 893.71 µs | 4.46 ms | 4.99× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.63 ms | 428.58 µs | 0.12× | 847% |
| `int.mul.100k` | 3.44 ms | 458.09 µs | 0.13× | 750% |
| `int.divmod.100k` | 4.09 ms | 601.08 µs | 0.15× | 680% |
| `int.bitops.100k` | 4.91 ms | 629.34 µs | 0.13× | 780% |
| `int.powmod.10k` | 3.65 ms | 2.89 ms | 0.79× | 126% |
| `bigint.mul.10k` | 900.89 µs | 1.50 ms | 1.67× | 60% |
| `bigint.mul1024.1k` | 802.73 µs | 1.12 ms | 1.40× | 72% |
| `bigint.div2048d1024.1k` | 2.91 ms | 3.44 ms | 1.18× | 85% |
| `bigint.to_str1024.1k` | 2.37 ms | 5.21 ms | 2.20× | 45% |
| `bigint.from_str1024.1k` | 1.20 ms | 2.08 ms | 1.73× | 58% |
| `float.add.100k` | 1.20 ms | 297.29 µs | 0.25× | 405% |
| `float.mul.100k` | 1.82 ms | 410.30 µs | 0.23× | 442% |
| `float.div.100k` | 1.83 ms | 590.36 µs | 0.32× | 311% |
| `float.mixed.100k` | 2.79 ms | 619.66 µs | 0.22× | 450% |
| `float.sqrt.100k` | 3.55 ms | 2.33 ms | 0.66× | 152% |
| `float.trig.10k` | 1.38 ms | 1.04 ms | 0.75× | 133% |
| `int.to_str.10k` | 516.05 µs | 730.32 µs | 1.42× | 71% |
| `int.from_str.10k` | 538.59 µs | 505.62 µs | 0.94× | 107% |
| `float.str.10k` | 2.38 ms | 1.16 ms | 0.49× | 205% |
| `float.fmt_f.10k` | 1.11 ms | 1.34 ms | 1.21× | 83% |
| `float.fmt_3f.10k` | 1.34 ms | 1.93 ms | 1.44× | 69% |
| `float.fmt_e.10k` | 2.32 ms | 2.45 ms | 1.05× | 95% |
| `float.from_str.10k` | 977.98 µs | 957.95 µs | 0.98× | 102% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 230 ns | 472 ns | 2.05× | 49% |
| `str.concat_plus.1k` | 45.17 µs | 94.86 µs | 2.10× | 48% |
| `str.join.1` | 21 ns | 37 ns | 1.79× | 56% |
| `str.join.100` | 596 ns | 665 ns | 1.12× | 90% |
| `str.join.10k` | 51.32 µs | 55.97 µs | 1.09× | 92% |
| `str.join_ints.1` | 64 ns | 139 ns | 2.18× | 46% |
| `str.join_ints.100` | 4.08 µs | 4.29 µs | 1.05× | 95% |
| `str.join_ints.10k` | 380.63 µs | 445.14 µs | 1.17× | 86% |
| `str.repeat.100` | 55 ns | 94 ns | 1.71× | 59% |
| `str.repeat.10k` | 349 ns | 2.19 µs | 6.26× | 16% |
| `str.repeat.100k` | 3.29 µs | 28.90 µs | 8.79× | 11% |
| `str.slice.1` | 23 ns | 33 ns | 1.41× | 71% |
| `str.slice.100` | 35 ns | 58 ns | 1.64× | 61% |
| `str.slice.10k` | 214 ns | 830 ns | 3.88× | 26% |
| `str.index.100k` | 2.71 ms | 2.88 ms | 1.06× | 94% |
| `str.iter.1` | 18 ns | 62 ns | 3.38× | 30% |
| `str.iter.100` | 1.10 µs | 2.82 µs | 2.55× | 39% |
| `str.iter.10k` | 112.71 µs | 278.21 µs | 2.47× | 41% |
| `str.iter.100k` | 1.17 ms | 2.78 ms | 2.38× | 42% |
| `str.iter_ord.100` | 1.02 µs | 800 ns | 0.79× | 127% |
| `str.iter_ord.10k` | 89.52 µs | 68.60 µs | 0.77× | 131% |
| `str.iter_ord.100k` | 920.93 µs | 677.97 µs | 0.74× | 136% |
| `str.find_last.100` | 38 ns | 50 ns | 1.32× | 76% |
| `str.find_last.10k` | 989 ns | 414 ns | 0.42× | 239% |
| `str.find_last.100k` | 9.10 µs | 3.54 µs | 0.39× | 257% |
| `str.find_miss.100` | 36 ns | 46 ns | 1.29× | 77% |
| `str.find_miss.10k` | 988 ns | 388 ns | 0.39× | 255% |
| `str.find_miss.100k` | 8.97 µs | 3.03 µs | 0.34× | 296% |
| `str.count.100` | 67 ns | 58 ns | 0.87× | 115% |
| `str.count.10k` | 4.76 µs | 1.40 µs | 0.29× | 341% |
| `str.count.100k` | 47.00 µs | 12.21 µs | 0.26× | 385% |
| `str.replace.100` | 77 ns | 128 ns | 1.66× | 60% |
| `str.replace.10k` | 3.86 µs | 3.28 µs | 0.85× | 118% |
| `str.replace.100k` | 37.81 µs | 29.93 µs | 0.79× | 126% |
| `str.split_space.100` | 325 ns | 495 ns | 1.52× | 66% |
| `str.split_space.10k` | 30.90 µs | 34.48 µs | 1.12× | 90% |
| `str.split_space.100k` | 286.64 µs | 358.74 µs | 1.25× | 80% |
| `str.split_sep.1` | 40 ns | 88 ns | 2.23× | 45% |
| `str.split_sep.100` | 1.84 µs | 1.87 µs | 1.02× | 98% |
| `str.split_sep.10k` | 155.26 µs | 166.12 µs | 1.07× | 93% |
| `str.splitlines.1` | 73 ns | 131 ns | 1.81× | 55% |
| `str.splitlines.100` | 6.09 µs | 6.32 µs | 1.04× | 96% |
| `str.splitlines.10k` | 722.83 µs | 910.74 µs | 1.26× | 79% |
| `str.upper.100` | 64 ns | 76 ns | 1.19× | 84% |
| `str.upper.10k` | 2.34 µs | 956 ns | 0.41× | 245% |
| `str.upper.100k` | 25.42 µs | 10.05 µs | 0.40× | 253% |
| `str.lower.100` | 61 ns | 78 ns | 1.27× | 79% |
| `str.lower.10k` | 2.11 µs | 949 ns | 0.45× | 222% |
| `str.lower.100k` | 19.80 µs | 10.68 µs | 0.54× | 185% |
| `str.translate.100` | 368 ns | 181 ns | 0.49× | 204% |
| `str.translate.10k` | 5.53 µs | 9.19 µs | 1.66× | 60% |
| `str.cmp.1` | 1.81 ms | 2.34 ms | 1.29× | 78% |
| `str.cmp.100` | 18.69 µs | 29.06 µs | 1.56× | 64% |
| `str.hash.1` | 4.50 ms | 4.09 ms | 0.91× | 110% |
| `str.hash.10` | 472.81 µs | 406.53 µs | 0.86× | 116% |
| `str.hash.100` | 42.86 µs | 40.92 µs | 0.95× | 105% |
| `str.encode_ascii.100` | 41 ns | 73 ns | 1.77× | 57% |
| `str.encode_ascii.10k` | 231 ns | 840 ns | 3.63× | 28% |
| `str.encode_ascii.100k` | 1.83 µs | 9.84 µs | 5.37× | 19% |
| `str.encode_cjk.100` | 178 ns | 94 ns | 0.53× | 189% |
| `str.encode_cjk.10k` | 12.43 µs | 2.50 µs | 0.20× | 497% |
| `str.decode_ascii.100` | 46 ns | 82 ns | 1.75× | 57% |
| `str.decode_ascii.10k` | 522 ns | 970 ns | 1.86× | 54% |
| `str.decode_ascii.100k` | 4.57 µs | 10.88 µs | 2.38× | 42% |
| `str.decode_cjk.100` | 199 ns | 191 ns | 0.96× | 104% |
| `str.decode_cjk.10k` | 14.19 µs | 5.81 µs | 0.41× | 244% |
| `str.fmt_pct.10k` | 2.06 ms | 2.51 ms | 1.22× | 82% |
| `str.fmt_method.10k` | 2.65 ms | 3.39 ms | 1.28× | 78% |
| `str.fstring.10k` | 2.17 ms | 3.06 ms | 1.41× | 71% |
| `str.fstring_align.10k` | 5.25 ms | 5.88 ms | 1.12× | 89% |
| `str.isalpha.100k` | 3.12 ms | 4.34 ms | 1.39× | 72% |
| `str.chr_ord.100k` | 3.42 ms | 3.75 ms | 1.10× | 91% |
| `str.in_list.10k` | 1.30 ms | 1.64 ms | 1.26× | 79% |
| `str.startswith.100k` | 2.22 ms | 3.70 ms | 1.67× | 60% |
| `str.strip.100k` | 3.53 ms | 6.37 ms | 1.80× | 55% |
| `str.zfill_center.10k` | 1.30 ms | 1.79 ms | 1.37× | 73% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.27 µs | 2.82 µs | 0.86× | 116% |
| `re.search_hit.10k` | 340.88 µs | 293.75 µs | 0.86× | 116% |
| `re.search_miss.100` | 2.67 µs | 2.12 µs | 0.79× | 126% |
| `re.search_miss.10k` | 340.80 µs | 295.14 µs | 0.87× | 115% |
| `re.findall.100` | 2.89 µs | 2.60 µs | 0.90× | 111% |
| `re.findall.10k` | 182.45 µs | 173.66 µs | 0.95× | 105% |
| `re.sub.100` | 2.37 µs | 2.52 µs | 1.06× | 94% |
| `re.sub.10k` | 193.61 µs | 155.31 µs | 0.80× | 125% |
| `re.split.100` | 2.75 µs | 2.41 µs | 0.88× | 114% |
| `re.split.10k` | 188.45 µs | 137.96 µs | 0.73× | 137% |
| `re.compile_cached.10k` | 1.25 ms | 2.41 ms | 1.93× | 52% |
| `re.match_log.10k` | 4.16 ms | 6.07 ms | 1.46× | 68% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 21 ns | 36 ns | 1.72× | 58% |
| `bytes.join.100` | 719 ns | 583 ns | 0.81× | 123% |
| `bytes.join.10k` | 298.02 µs | 120.63 µs | 0.40× | 247% |
| `bytes.repeat.100` | 48 ns | 88 ns | 1.86× | 54% |
| `bytes.repeat.10k` | 338 ns | 2.17 µs | 6.43× | 16% |
| `bytes.repeat.100k` | 3.25 µs | 28.39 µs | 8.74× | 11% |
| `bytes.slice.1` | 29 ns | 43 ns | 1.50× | 67% |
| `bytes.slice.100` | 41 ns | 53 ns | 1.29× | 78% |
| `bytes.slice.10k` | 223 ns | 784 ns | 3.52× | 28% |
| `bytes.index.100k` | 2.20 ms | 1.53 ms | 0.69× | 144% |
| `bytes.iter.100` | 1.26 µs | 2.04 µs | 1.62× | 62% |
| `bytes.iter.10k` | 137.66 µs | 197.99 µs | 1.44× | 70% |
| `bytes.iter.100k` | 1.43 ms | 1.97 ms | 1.38× | 73% |
| `bytes.sum.100` | 293 ns | 65 ns | 0.22× | 453% |
| `bytes.sum.10k` | 23.60 µs | 1.26 µs | 0.05× | 1867% |
| `bytes.sum.100k` | 230.56 µs | 11.12 µs | 0.05× | 2073% |
| `bytes.find_last.100` | 42 ns | 46 ns | 1.09× | 92% |
| `bytes.find_last.10k` | 989 ns | 386 ns | 0.39× | 256% |
| `bytes.find_last.100k` | 8.91 µs | 3.05 µs | 0.34× | 292% |
| `bytes.hex.100` | 88 ns | 114 ns | 1.29× | 77% |
| `bytes.hex.10k` | 5.07 µs | 4.55 µs | 0.90× | 111% |
| `bytes.hex.100k` | 48.78 µs | 45.47 µs | 0.93× | 107% |
| `bytes.fromhex.100` | 138 ns | 152 ns | 1.10× | 91% |
| `bytes.fromhex.10k` | 8.87 µs | 8.41 µs | 0.95× | 106% |
| `bytes.fromhex.100k` | 87.28 µs | 81.52 µs | 0.93× | 107% |
| `bytes.split.1` | 39 ns | 89 ns | 2.25× | 44% |
| `bytes.split.100` | 1.56 µs | 1.82 µs | 1.17× | 86% |
| `bytes.split.10k` | 194.03 µs | 401.49 µs | 2.07× | 48% |
| `bytes.replace.100` | 104 ns | 99 ns | 0.96× | 105% |
| `bytes.replace.10k` | 5.02 µs | 2.62 µs | 0.52× | 192% |
| `bytes.replace.100k` | 51.26 µs | 27.75 µs | 0.54× | 185% |
| `bytes.from_list.1` | 47 ns | 51 ns | 1.09× | 92% |
| `bytes.from_list.100` | 328 ns | 171 ns | 0.52× | 192% |
| `bytes.from_list.10k` | 26.53 µs | 11.61 µs | 0.44× | 228% |
| `int.to_bytes.100k` | 4.45 ms | 8.16 ms | 1.83× | 55% |
| `int.from_bytes.100k` | 6.55 ms | 3.31 ms | 0.51× | 198% |
| `bytearray.append.1` | 123 ns | 153 ns | 1.25× | 80% |
| `bytearray.append.100` | 2.10 µs | 2.02 µs | 0.96× | 104% |
| `bytearray.append.10k` | 189.56 µs | 176.88 µs | 0.93× | 107% |
| `bytearray.extend.100` | 110 ns | 154 ns | 1.40× | 71% |
| `bytearray.extend.10k` | 5.40 µs | 4.32 µs | 0.80× | 125% |
| `bytearray.index.100k` | 2.27 ms | 1.50 ms | 0.66× | 151% |
| `bytearray.iter.100` | 1.29 µs | 2.01 µs | 1.56× | 64% |
| `bytearray.iter.10k` | 144.09 µs | 196.85 µs | 1.37× | 73% |
| `memoryview.iter.10k` | 159.23 µs | 198.61 µs | 1.25× | 80% |
| `memoryview.iter.100k` | 1.64 ms | 1.98 ms | 1.21× | 83% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 11.56 ms | 9.41 ms | 0.81× | 123% |
| `list.from_range.1` | 71 ns | 113 ns | 1.59× | 63% |
| `list.from_range.100` | 266 ns | 267 ns | 1.00× | 100% |
| `list.from_range.10k` | 74.00 µs | 10.54 µs | 0.14× | 702% |
| `list.from_range.100k` | 984.01 µs | 109.57 µs | 0.11× | 898% |
| `list.append.1` | 83 ns | 131 ns | 1.58× | 63% |
| `list.append.100` | 1.46 µs | 2.27 µs | 1.55× | 64% |
| `list.append.10k` | 168.61 µs | 186.75 µs | 1.11× | 90% |
| `list.append.100k` | 2.26 ms | 2.02 ms | 0.90× | 112% |
| `list.compr.1` | 72 ns | 103 ns | 1.43× | 70% |
| `list.compr.100` | 1.44 µs | 1.71 µs | 1.19× | 84% |
| `list.compr.10k` | 233.08 µs | 142.15 µs | 0.61× | 164% |
| `list.compr.100k` | 2.86 ms | 1.59 ms | 0.56× | 180% |
| `list.compr_cond.100` | 2.60 µs | 2.61 µs | 1.00× | 100% |
| `list.compr_cond.10k` | 330.50 µs | 228.58 µs | 0.69× | 145% |
| `list.extend.100` | 139 ns | 274 ns | 1.96× | 51% |
| `list.extend.10k` | 12.57 µs | 13.99 µs | 1.11× | 90% |
| `list.extend.100k` | 302.37 µs | 146.28 µs | 0.48× | 207% |
| `list.iter.100` | 1.04 µs | 222 ns | 0.21× | 469% |
| `list.iter.10k` | 107.35 µs | 17.24 µs | 0.16× | 623% |
| `list.iter.100k` | 1.55 ms | 168.50 µs | 0.11× | 919% |
| `list.sum.100` | 287 ns | 56 ns | 0.19× | 514% |
| `list.sum.10k` | 22.43 µs | 1.88 µs | 0.08× | 1192% |
| `list.sum.100k` | 268.96 µs | 17.01 µs | 0.06× | 1581% |
| `list.index.100` | 2.75 ms | 1.98 ms | 0.72× | 139% |
| `list.index.10k` | 3.25 ms | 2.10 ms | 0.65× | 155% |
| `list.slice_copy.100` | 132 ns | 204 ns | 1.55× | 65% |
| `list.slice_copy.10k` | 12.64 µs | 7.67 µs | 0.61× | 165% |
| `list.slice_copy.100k` | 311.36 µs | 81.71 µs | 0.26× | 381% |
| `list.slice_step.100` | 68 ns | 196 ns | 2.90× | 34% |
| `list.slice_step.10k` | 8.90 µs | 6.63 µs | 0.74× | 134% |
| `list.slice_step.100k` | 380.19 µs | 69.24 µs | 0.18× | 549% |
| `list.stack.100k` | 3.63 ms | 3.26 ms | 0.90× | 112% |
| `list.insert0.1` | 88 ns | 139 ns | 1.58× | 63% |
| `list.insert0.100` | 3.18 µs | 3.23 µs | 1.02× | 98% |
| `list.insert0.1k` | 104.82 µs | 60.04 µs | 0.57× | 175% |
| `list.pop0.1` | 43 ns | 111 ns | 2.61× | 38% |
| `list.pop0.100` | 2.60 µs | 3.89 µs | 1.49× | 67% |
| `list.pop0.1k` | 47.46 µs | 58.08 µs | 1.22× | 82% |
| `list.del0.1` | 74 ns | 173 ns | 2.33× | 43% |
| `list.del0.100` | 2.70 µs | 3.59 µs | 1.33× | 75% |
| `list.del0.1k` | 119.86 µs | 54.28 µs | 0.45× | 221% |
| `list.in_last.1` | 1.97 ms | 2.92 ms | 1.48× | 68% |
| `list.in_last.100` | 481.15 µs | 85.48 µs | 0.18× | 563% |
| `list.in_last.10k` | 480.70 µs | 44.75 µs | 0.09× | 1074% |
| `list.in_miss.1` | 2.10 ms | 2.92 ms | 1.39× | 72% |
| `list.in_miss.100` | 483.54 µs | 82.16 µs | 0.17× | 589% |
| `list.in_miss.10k` | 484.12 µs | 44.52 µs | 0.09× | 1087% |
| `list.index_method.100` | 465.61 µs | 46.82 µs | 0.10× | 994% |
| `list.index_method.10k` | 441.95 µs | 14.72 µs | 0.03× | 3002% |
| `list.count.100` | 441.35 µs | 45.64 µs | 0.10× | 967% |
| `list.count.10k` | 419.12 µs | 15.90 µs | 0.04× | 2636% |
| `list.reverse_slice.100` | 153 ns | 278 ns | 1.81× | 55% |
| `list.reverse_slice.10k` | 12.73 µs | 12.92 µs | 1.02× | 99% |
| `list.reverse_slice.100k` | 436.64 µs | 127.24 µs | 0.29× | 343% |
| `list.reverse.100` | 160 ns | 245 ns | 1.53× | 65% |
| `list.reverse.10k` | 15.39 µs | 10.88 µs | 0.71× | 141% |
| `list.reverse.100k` | 319.66 µs | 127.06 µs | 0.40× | 252% |
| `list.sort_int.1` | 75 ns | 170 ns | 2.27× | 44% |
| `list.sort_int.100` | 2.63 µs | 5.84 µs | 2.22× | 45% |
| `list.sort_int.10k` | 774.59 µs | 695.27 µs | 0.90× | 111% |
| `list.sort_float.100` | 2.30 µs | 5.31 µs | 2.31× | 43% |
| `list.sort_float.10k` | 723.47 µs | 695.37 µs | 0.96× | 104% |
| `list.sort_str.100` | 3.89 µs | 9.35 µs | 2.40× | 42% |
| `list.sort_str.1k` | 71.79 µs | 96.22 µs | 1.34× | 75% |
| `list.sort_presorted.100` | 414 ns | 1.28 µs | 3.09× | 32% |
| `list.sort_presorted.10k` | 32.56 µs | 86.91 µs | 2.67× | 37% |
| `list.sort_revsorted.100` | 491 ns | 1.31 µs | 2.68× | 37% |
| `list.sort_revsorted.10k` | 41.61 µs | 89.24 µs | 2.14× | 47% |
| `list.sort_key_lambda.100` | 5.42 µs | 7.75 µs | 1.43× | 70% |
| `list.sort_key_lambda.1k` | 75.55 µs | 65.87 µs | 0.87× | 115% |
| `list.sort_key_tuple.100` | 5.02 µs | 8.80 µs | 1.75× | 57% |
| `list.sort_key_tuple.1k` | 69.14 µs | 68.63 µs | 0.99× | 101% |
| `list.sort_key_itemgetter.100` | 3.41 µs | 12.06 µs | 3.54× | 28% |
| `list.sort_key_itemgetter.1k` | 53.60 µs | 100.39 µs | 1.87× | 53% |
| `list.sort_inplace.100` | 2.64 µs | 5.05 µs | 1.91× | 52% |
| `list.sort_inplace.10k` | 776.71 µs | 638.06 µs | 0.82× | 122% |
| `list.min_max.100` | 930.92 µs | 254.97 µs | 0.27× | 365% |
| `list.min_max.10k` | 827.65 µs | 188.25 µs | 0.23× | 440% |
| `list.min_max.100k` | 873.22 µs | 187.73 µs | 0.21× | 465% |
| `list.map_lambda.100` | 3.02 µs | 4.81 µs | 1.59× | 63% |
| `list.map_lambda.10k` | 320.66 µs | 431.61 µs | 1.35× | 74% |
| `list.compr_call.100` | 2.53 µs | 3.69 µs | 1.46× | 69% |
| `list.compr_call.10k` | 301.15 µs | 333.72 µs | 1.11× | 90% |
| `list.filter.100` | 1.18 µs | 1.37 µs | 1.16× | 86% |
| `list.filter.10k` | 115.51 µs | 117.47 µs | 1.02× | 98% |
| `list.filter.100k` | 1.21 ms | 1.18 ms | 0.98× | 102% |
| `list.zip.100` | 1.75 µs | 2.08 µs | 1.18× | 85% |
| `list.zip.10k` | 332.25 µs | 479.86 µs | 1.44× | 69% |
| `list.enumerate.100` | 1.24 µs | 2.03 µs | 1.63× | 61% |
| `list.enumerate.10k` | 263.96 µs | 480.04 µs | 1.82× | 55% |
| `list.copy.100` | 146 ns | 146 ns | 1.00× | 100% |
| `list.copy.10k` | 12.74 µs | 4.28 µs | 0.34× | 298% |
| `list.copy.100k` | 425.56 µs | 60.80 µs | 0.14× | 700% |
| `list.mul.100` | 133 ns | 177 ns | 1.33× | 75% |
| `list.mul.10k` | 4.24 µs | 3.78 µs | 0.89× | 112% |
| `list.mul.100k` | 225.99 µs | 31.23 µs | 0.14× | 724% |
| `list.unpack10.100k` | 2.49 ms | 2.51 ms | 1.01× | 99% |
| `list.starargs10.100k` | 8.66 ms | 18.49 ms | 2.14× | 47% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.51 ms | 6.15 ms | 1.11× | 90% |
| `tuple.build.1` | 22 ns | 63 ns | 2.80× | 36% |
| `tuple.build.100` | 152 ns | 135 ns | 0.88× | 113% |
| `tuple.build.10k` | 13.06 µs | 15.61 µs | 1.19× | 84% |
| `tuple.unpack5.100k` | 1.94 ms | 1.93 ms | 0.99× | 101% |
| `tuple.index.100k` | 1.87 ms | 1.35 ms | 0.72× | 138% |
| `tuple.iter.100` | 1.00 µs | 224 ns | 0.22× | 447% |
| `tuple.iter.10k` | 102.50 µs | 17.17 µs | 0.17× | 597% |
| `tuple.iter.100k` | 1.51 ms | 168.53 µs | 0.11× | 895% |
| `tuple.sum.100` | 232 ns | 55 ns | 0.24× | 419% |
| `tuple.sum.10k` | 19.69 µs | 1.86 µs | 0.09× | 1058% |
| `tuple.sum.100k` | 235.70 µs | 17.05 µs | 0.07× | 1383% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 8.56 ms | 14.77 ms | 1.73× | 58% |
| `dict.build_int.1` | 72 ns | 159 ns | 2.21× | 45% |
| `dict.build_int.100` | 1.99 µs | 3.99 µs | 2.01× | 50% |
| `dict.build_int.10k` | 291.34 µs | 463.11 µs | 1.59× | 63% |
| `dict.build_int.100k` | 4.75 ms | 5.56 ms | 1.17× | 85% |
| `dict.build_str.1` | 41 ns | 157 ns | 3.82× | 26% |
| `dict.build_str.100` | 2.15 µs | 4.57 µs | 2.12× | 47% |
| `dict.build_str.10k` | 289.96 µs | 572.22 µs | 1.97× | 51% |
| `dict.build_str.100k` | 6.02 ms | 6.79 ms | 1.13× | 89% |
| `dict.get_int.1` | 2.92 ms | 2.70 ms | 0.93× | 108% |
| `dict.get_int.100` | 2.92 ms | 3.03 ms | 1.04× | 96% |
| `dict.get_int.10k` | 3.12 ms | 3.14 ms | 1.01× | 99% |
| `dict.get_str.1` | 2.91 ms | 2.51 ms | 0.86× | 116% |
| `dict.get_str.100` | 3.21 ms | 3.46 ms | 1.08× | 93% |
| `dict.get_str.10k` | 3.91 ms | 3.72 ms | 0.95× | 105% |
| `dict.in_miss.1` | 2.77 ms | 2.91 ms | 1.05× | 95% |
| `dict.in_miss.100` | 3.26 ms | 3.02 ms | 0.93× | 108% |
| `dict.in_miss.10k` | 4.82 ms | 3.06 ms | 0.64× | 157% |
| `dict.get_default.1` | 3.67 ms | 5.42 ms | 1.48× | 68% |
| `dict.get_default.100` | 4.15 ms | 5.58 ms | 1.34× | 74% |
| `dict.get_default.10k` | 5.38 ms | 5.92 ms | 1.10× | 91% |
| `dict.set_overwrite.1` | 2.69 ms | 2.36 ms | 0.88× | 114% |
| `dict.set_overwrite.100` | 27.28 µs | 31.19 µs | 1.14× | 87% |
| `dict.set_overwrite.10k` | 388 ns | 500 ns | 1.29× | 78% |
| `dict.del_add.1` | 158 ns | 373 ns | 2.36× | 42% |
| `dict.del_add.100` | 4.36 µs | 11.93 µs | 2.74× | 37% |
| `dict.del_add.10k` | 640.38 µs | 1.48 ms | 2.32× | 43% |
| `dict.iter_keys.1` | 39 ns | 49 ns | 1.24× | 81% |
| `dict.iter_keys.100` | 1.13 µs | 1.14 µs | 1.00× | 100% |
| `dict.iter_keys.10k` | 115.29 µs | 109.02 µs | 0.95× | 106% |
| `dict.iter_keys.100k` | 1.25 ms | 1.09 ms | 0.87× | 115% |
| `dict.iter_values.100` | 1.26 µs | 1.22 µs | 0.97× | 104% |
| `dict.iter_values.10k` | 123.06 µs | 114.46 µs | 0.93× | 108% |
| `dict.iter_values.100k` | 1.73 ms | 1.13 ms | 0.65× | 153% |
| `dict.iter_items.100` | 1.64 µs | 1.61 µs | 0.98× | 102% |
| `dict.iter_items.10k` | 162.91 µs | 152.23 µs | 0.93× | 107% |
| `dict.iter_items.100k` | 2.15 ms | 1.52 ms | 0.71× | 142% |
| `dict.items_list.1` | 7.31 ms | 13.03 ms | 1.78× | 56% |
| `dict.items_list.100` | 988.19 µs | 2.14 ms | 2.16× | 46% |
| `dict.items_list.10k` | 1.74 ms | 3.15 ms | 1.81× | 55% |
| `dict.keys_list.1` | 6.72 ms | 11.20 ms | 1.67× | 60% |
| `dict.keys_list.100` | 286.03 µs | 214.24 µs | 0.75× | 134% |
| `dict.keys_list.10k` | 202.73 µs | 113.06 µs | 0.56× | 179% |
| `dict.compr.1` | 77 ns | 144 ns | 1.87× | 53% |
| `dict.compr.100` | 2.43 µs | 3.03 µs | 1.25× | 80% |
| `dict.compr.10k` | 314.87 µs | 381.10 µs | 1.21× | 83% |
| `dict.zip.1` | 15.25 ms | 23.47 ms | 1.54× | 65% |
| `dict.zip.100` | 2.13 ms | 1.73 ms | 0.82× | 123% |
| `dict.zip.10k` | 3.26 ms | 2.05 ms | 0.63× | 159% |
| `dict.fromkeys.1` | 10.34 ms | 12.06 ms | 1.17× | 86% |
| `dict.fromkeys.100` | 1.81 ms | 1.02 ms | 0.56× | 177% |
| `dict.fromkeys.10k` | 2.50 ms | 1.42 ms | 0.57× | 175% |
| `dict.copy.1` | 49 ns | 90 ns | 1.83× | 55% |
| `dict.copy.100` | 239 ns | 252 ns | 1.06× | 95% |
| `dict.copy.10k` | 19.99 µs | 48.42 µs | 2.42× | 41% |
| `dict.copy.100k` | 1.07 ms | 454.09 µs | 0.42× | 236% |
| `dict.update.1` | 6.38 ms | 10.22 ms | 1.60× | 62% |
| `dict.update.100` | 242.36 µs | 262.31 µs | 1.08× | 92% |
| `dict.update.10k` | 365.69 µs | 530.37 µs | 1.45× | 69% |
| `dict.merge_bar.1` | 5.64 ms | 12.16 ms | 2.16× | 46% |
| `dict.merge_bar.100` | 1.62 ms | 1.79 ms | 1.11× | 90% |
| `dict.merge_bar.10k` | 4.04 ms | 2.15 ms | 0.53× | 188% |
| `dict.setdefault.100` | 4.13 µs | 9.98 µs | 2.42× | 41% |
| `dict.setdefault.1k` | 37.70 µs | 91.86 µs | 2.44× | 41% |
| `dict.pop.1` | 7.62 ms | 15.87 ms | 2.08× | 48% |
| `dict.pop.100` | 3.05 ms | 4.25 ms | 1.39× | 72% |
| `dict.pop.10k` | 3.53 ms | 5.05 ms | 1.43× | 70% |
| `dict.nested_access.100k` | 3.32 ms | 2.59 ms | 0.78× | 128% |
| `dict.wordcount.100` | 3.70 µs | 8.60 µs | 2.32× | 43% |
| `dict.wordcount.10k` | 329.90 µs | 512.12 µs | 1.55× | 64% |
| `dict.len.100k` | 1.68 ms | 1.93 ms | 1.15× | 87% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 8.77 ms | 17.76 ms | 2.02× | 49% |
| `set.build.1` | 99 ns | 228 ns | 2.31× | 43% |
| `set.build.100` | 1.85 µs | 4.22 µs | 2.28× | 44% |
| `set.build.10k` | 343.06 µs | 469.73 µs | 1.37× | 73% |
| `set.build.100k` | 3.66 ms | 5.82 ms | 1.59× | 63% |
| `set.from_list.100` | 926 ns | 1.28 µs | 1.38× | 72% |
| `set.from_list.10k` | 325.80 µs | 178.27 µs | 0.55× | 183% |
| `set.from_list.100k` | 2.92 ms | 2.06 ms | 0.71× | 141% |
| `set.in_int.1` | 3.11 ms | 3.45 ms | 1.11× | 90% |
| `set.in_int.100` | 3.13 ms | 3.75 ms | 1.20× | 83% |
| `set.in_int.10k` | 3.38 ms | 4.09 ms | 1.21× | 83% |
| `set.in_miss.1` | 2.78 ms | 3.27 ms | 1.18× | 85% |
| `set.in_miss.100` | 2.81 ms | 3.46 ms | 1.23× | 81% |
| `set.in_miss.10k` | 3.02 ms | 3.59 ms | 1.19× | 84% |
| `set.in_str.100` | 3.19 ms | 3.92 ms | 1.23× | 81% |
| `set.in_str.10k` | 3.64 ms | 4.19 ms | 1.15× | 87% |
| `set.discard_half.100` | 1.83 ms | 2.98 ms | 1.63× | 61% |
| `set.discard_half.10k` | 2.88 ms | 3.31 ms | 1.15× | 87% |
| `set.iter.100` | 1.25 µs | 852 ns | 0.68× | 147% |
| `set.iter.10k` | 126.62 µs | 81.83 µs | 0.65× | 155% |
| `set.iter.100k` | 1.71 ms | 816.07 µs | 0.48× | 210% |
| `set.union.1` | 5.54 ms | 14.95 ms | 2.70× | 37% |
| `set.union.100` | 1.19 ms | 2.04 ms | 1.72× | 58% |
| `set.union.10k` | 3.66 ms | 1.97 ms | 0.54× | 186% |
| `set.intersection.1` | 5.68 ms | 16.66 ms | 2.93× | 34% |
| `set.intersection.100` | 819.03 µs | 1.56 ms | 1.90× | 53% |
| `set.intersection.10k` | 2.25 ms | 1.54 ms | 0.69× | 146% |
| `set.difference.1` | 4.91 ms | 14.83 ms | 3.02× | 33% |
| `set.difference.100` | 665.41 µs | 1.64 ms | 2.47× | 41% |
| `set.difference.10k` | 2.19 ms | 1.52 ms | 0.70× | 143% |
| `set.compr.100` | 1.66 µs | 3.17 µs | 1.91× | 52% |
| `set.compr.10k` | 365.85 µs | 348.27 µs | 0.95× | 105% |
| `set.dedupe.100` | 828.67 µs | 1.23 ms | 1.49× | 67% |
| `set.dedupe.10k` | 1.62 ms | 1.60 ms | 0.99× | 101% |
| `set.list.100` | 330.76 µs | 167.10 µs | 0.51× | 198% |
| `set.list.10k` | 213.03 µs | 69.95 µs | 0.33× | 305% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.01 µs | 158 ns | 0.16× | 640% |
| `range.for.10k` | 115.72 µs | 9.07 µs | 0.08× | 1276% |
| `range.for.100k` | 1.63 ms | 89.68 µs | 0.05× | 1820% |
| `range.sum.100` | 352 ns | 82 ns | 0.23× | 431% |
| `range.sum.10k` | 57.92 µs | 186 ns | <0.01× | 31172% |
| `range.sum.100k` | 606.51 µs | 186 ns | <0.01× | 325380% |
| `range.index.100k` | 3.64 ms | 2.59 ms | 0.71× | 140% |
| `gen.func.100` | 1.48 µs | 3.39 µs | 2.29× | 44% |
| `gen.func.10k` | 157.34 µs | 269.99 µs | 1.72× | 58% |
| `gen.func.100k` | 1.59 ms | 2.68 ms | 1.68× | 60% |
| `gen.exp.100` | 2.04 µs | 3.44 µs | 1.68× | 59% |
| `gen.exp.10k` | 219.49 µs | 279.03 µs | 1.27× | 79% |
| `gen.exp.100k` | 3.43 ms | 3.23 ms | 0.94× | 106% |
| `gen.yield_from.100` | 1.52 µs | 4.93 µs | 3.25× | 31% |
| `gen.yield_from.10k` | 163.67 µs | 387.75 µs | 2.37× | 42% |
| `gen.yield_from.100k` | 1.67 ms | 3.88 ms | 2.32× | 43% |
| `gen.pipeline.100` | 2.37 µs | 4.09 µs | 1.73× | 58% |
| `gen.pipeline.10k` | 267.41 µs | 288.17 µs | 1.08× | 93% |
| `gen.pipeline.100k` | 2.73 ms | 2.87 ms | 1.05× | 95% |
| `gen.map_lambda.100` | 2.62 µs | 4.27 µs | 1.63× | 61% |
| `gen.map_lambda.10k` | 273.55 µs | 396.79 µs | 1.45× | 69% |
| `gen.map_lambda.100k` | 2.81 ms | 3.96 ms | 1.41× | 71% |
| `gen.filter_lambda.100` | 2.68 µs | 3.84 µs | 1.43× | 70% |
| `gen.filter_lambda.10k` | 249.79 µs | 357.62 µs | 1.43× | 70% |
| `gen.filter_lambda.100k` | 2.58 ms | 3.58 ms | 1.38× | 72% |
| `iter.next.100` | 1.82 µs | 2.57 µs | 1.42× | 71% |
| `iter.next.10k` | 209.47 µs | 245.96 µs | 1.17× | 85% |
| `iter.next.100k` | 2.59 ms | 2.46 ms | 0.95× | 105% |
| `iter.enumerate.100` | 1.77 µs | 4.58 µs | 2.58× | 39% |
| `iter.enumerate.10k` | 225.72 µs | 452.62 µs | 2.01× | 50% |
| `iter.enumerate.100k` | 2.92 ms | 4.26 ms | 1.46× | 68% |
| `iter.zip.100` | 1.92 µs | 5.14 µs | 2.68× | 37% |
| `iter.zip.10k` | 217.27 µs | 512.91 µs | 2.36× | 42% |
| `iter.zip.100k` | 2.78 ms | 4.77 ms | 1.72× | 58% |
| `iter.pairwise.100` | 2.52 µs | 7.20 µs | 2.86× | 35% |
| `iter.pairwise.10k` | 248.31 µs | 657.05 µs | 2.65× | 38% |
| `iter.pairwise.100k` | 3.73 ms | 7.23 ms | 1.94× | 52% |
| `itertools.chain.100` | 853 ns | 1.65 µs | 1.93× | 52% |
| `itertools.chain.10k` | 71.90 µs | 102.45 µs | 1.42× | 70% |
| `itertools.chain.100k` | 837.91 µs | 1.02 ms | 1.21× | 82% |
| `itertools.accumulate.100` | 1.00 µs | 1.08 µs | 1.08× | 93% |
| `itertools.accumulate.10k` | 105.78 µs | 90.39 µs | 0.85× | 117% |
| `itertools.islice_count.100` | 526 ns | 914 ns | 1.74× | 58% |
| `itertools.islice_count.10k` | 70.86 µs | 65.39 µs | 0.92× | 108% |
| `itertools.islice_count.100k` | 733.96 µs | 654.31 µs | 0.89× | 112% |
| `itertools.repeat.100` | 346 ns | 617 ns | 1.78× | 56% |
| `itertools.repeat.10k` | 23.87 µs | 44.06 µs | 1.85× | 54% |
| `itertools.repeat.100k` | 226.85 µs | 437.48 µs | 1.93× | 52% |
| `itertools.permutations.6` | 21.14 µs | 47.80 µs | 2.26× | 44% |
| `itertools.permutations.8` | 1.27 ms | 2.60 ms | 2.06× | 49% |
| `itertools.combinations.12` | 14.09 µs | 30.68 µs | 2.18× | 46% |
| `itertools.combinations.20` | 127.05 µs | 282.58 µs | 2.22× | 45% |
| `itertools.product.10` | 23.10 µs | 60.14 µs | 2.60× | 38% |
| `itertools.product.30` | 592.57 µs | 1.56 ms | 2.63× | 38% |
| `itertools.groupby.100` | 11.78 µs | 28.92 µs | 2.46× | 41% |
| `itertools.groupby.1k` | 120.08 µs | 275.63 µs | 2.30× | 44% |
| `iter.reversed.100` | 333 ns | 484 ns | 1.45× | 69% |
| `iter.reversed.10k` | 27.68 µs | 37.55 µs | 1.36× | 74% |
| `iter.reversed.100k` | 318.54 µs | 373.07 µs | 1.17× | 85% |
| `iter.starmap.100` | 2.88 µs | 4.54 µs | 1.58× | 63% |
| `iter.starmap.10k` | 311.21 µs | 431.83 µs | 1.39× | 72% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.00 ms | 3.29 ms | 1.64× | 61% |
| `call.args3.100k` | 3.86 ms | 4.35 ms | 1.13× | 89% |
| `call.kwargs.100k` | 4.59 ms | 6.04 ms | 1.32× | 76% |
| `call.default.100k` | 4.16 ms | 5.17 ms | 1.24× | 80% |
| `call.varargs.100k` | 4.38 ms | 7.16 ms | 1.64× | 61% |
| `call.varkw.100k` | 7.43 ms | 14.75 ms | 1.99× | 50% |
| `call.mixed.100k` | 8.35 ms | 18.42 ms | 2.21× | 45% |
| `call.lambda_inline.100k` | 6.35 ms | 6.18 ms | 0.97× | 103% |
| `call.lambda_precall.100k` | 3.18 ms | 2.98 ms | 0.94× | 107% |
| `call.closure.100k` | 3.35 ms | 3.17 ms | 0.95× | 106% |
| `call.closure2.100k` | 3.99 ms | 4.02 ms | 1.01× | 99% |
| `call.higher_order.100k` | 4.41 ms | 5.76 ms | 1.31× | 77% |
| `call.builtin_len.100k` | 1.70 ms | 2.22 ms | 1.30× | 77% |
| `call.builtin_isinstance.100k` | 2.09 ms | 3.58 ms | 1.72× | 58% |
| `call.from_list.100k` | 3.94 ms | 3.26 ms | 0.83× | 121% |
| `call.partial.100k` | 5.79 ms | 4.89 ms | 0.84× | 118% |
| `call.lru_cache_hit.100k` | 3.87 ms | 4.22 ms | 1.09× | 92% |
| `call.recursion_fib.20` | 401.54 µs | 552.14 µs | 1.38× | 73% |
| `call.recursion_fib.25` | 4.49 ms | 6.21 ms | 1.38× | 72% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.21 µs | 11.80 µs | 1.90× | 53% |
| `class.create.10k` | 822.27 µs | 1.55 ms | 1.89× | 53% |
| `class.attr_get.100k` | 1.91 ms | 2.71 ms | 1.42× | 71% |
| `class.attr_set.100k` | 968.77 µs | 1.78 ms | 1.83× | 55% |
| `class.getattr.100k` | 2.66 ms | 4.69 ms | 1.76× | 57% |
| `class.setattr.100k` | 2.69 ms | 4.05 ms | 1.51× | 66% |
| `class.method_noargs.100k` | 2.73 ms | 4.28 ms | 1.57× | 64% |
| `class.method_args.100k` | 3.42 ms | 3.87 ms | 1.13× | 88% |
| `class.method_other.100k` | 3.52 ms | 5.90 ms | 1.68× | 60% |
| `class.property_get.100k` | 2.35 ms | 4.03 ms | 1.71× | 58% |
| `class.property_set.100k` | 3.92 ms | 4.08 ms | 1.04× | 96% |
| `class.slots_create.100` | 5.35 µs | 9.87 µs | 1.84× | 54% |
| `class.slots_create.10k` | 556.20 µs | 966.77 µs | 1.74× | 58% |
| `class.slots_get.100k` | 1.39 ms | 1.86 ms | 1.34× | 75% |
| `class.inherit_create_call.100` | 10.77 µs | 20.38 µs | 1.89× | 53% |
| `class.inherit_create_call.10k` | 1.14 ms | 1.99 ms | 1.75× | 57% |
| `class.inherit_super_call.100k` | 5.70 ms | 11.09 ms | 1.95× | 51% |
| `class.dunder_add.100k` | 10.11 ms | 20.95 ms | 2.07× | 48% |
| `class.dunder_getitem.100k` | 3.06 ms | 4.26 ms | 1.40× | 72% |
| `class.dunder_len.100k` | 3.90 ms | 5.36 ms | 1.37× | 73% |
| `class.dunder_iter.10k` | 893.71 µs | 4.46 ms | 4.99× | 20% |
| `class.dunder_repr.10k` | 1.36 ms | 2.49 ms | 1.83× | 55% |
| `class.dunder_str.10k` | 1.35 ms | 2.60 ms | 1.92× | 52% |
| `class.dunder_eq.100k` | 5.61 ms | 9.99 ms | 1.78× | 56% |
| `class.dunder_call.100k` | 4.91 ms | 5.44 ms | 1.11× | 90% |
| `class.dunder_contains.100k` | 4.77 ms | 6.74 ms | 1.41× | 71% |
| `class.classmethod.100k` | 5.19 ms | 3.67 ms | 0.71× | 142% |
| `class.staticmethod.100k` | 4.18 ms | 3.77 ms | 0.90× | 111% |
| `class.isinstance.100k` | 2.15 ms | 3.68 ms | 1.71× | 58% |
| `class.dataclass_create.100` | 16.63 µs | 24.01 µs | 1.44× | 69% |
| `class.dataclass_create.10k` | 1.57 ms | 2.34 ms | 1.49× | 67% |
| `class.dataclass_get.100k` | 1.41 ms | 1.86 ms | 1.32× | 76% |
| `class.namedtuple_create.100` | 26.20 µs | 47.28 µs | 1.80× | 55% |
| `class.namedtuple_create.10k` | 2.62 ms | 4.66 ms | 1.78× | 56% |
| `class.namedtuple_get.100k` | 1.97 ms | 1.87 ms | 0.95× | 105% |
| `class.bind_and_call.100k` | 2.75 ms | 4.29 ms | 1.56× | 64% |
| `class.bound_method.100k` | 2.70 ms | 4.00 ms | 1.48× | 67% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.47 ms | 426.15 µs | 0.17× | 581% |
| `var.global_read.100k` | 1.26 ms | 455.88 µs | 0.36× | 275% |
| `var.global_write.100k` | 1.61 ms | 1.43 ms | 0.89× | 112% |
| `var.module_attr.100k` | 2.11 ms | 3.46 ms | 1.64× | 61% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.88 ms | 1.30 ms | 0.69× | 145% |
| `flow.for_pass.100k` | 541.49 µs | 93.45 µs | 0.17× | 579% |
| `flow.if_elif8.100k` | 3.61 ms | 1.17 ms | 0.32× | 308% |
| `flow.ternary.100k` | 1.91 ms | 545.76 µs | 0.29× | 350% |
| `flow.short_circuit.100k` | 1.90 ms | 461.38 µs | 0.24× | 411% |
| `flow.chained_cmp.100k` | 2.33 ms | 2.88 ms | 1.24× | 81% |
| `flow.break_continue.100k` | 1.79 ms | 1.77 ms | 0.99× | 101% |
| `flow.nested_loop.100x1k` | 958.97 µs | 95.17 µs | 0.10× | 1008% |
| `exc.try_no_exc.100k` | 1.22 ms | 1.49 ms | 1.22× | 82% |
| `exc.try_finally.100k` | 1.22 ms | 1.46 ms | 1.19× | 84% |
| `exc.try_else.100k` | 1.36 ms | 1.73 ms | 1.27× | 79% |
| `exc.raise_valueerror.10k` | 891.84 µs | 4.25 ms | 4.77× | 21% |
| `exc.zero_division.10k` | 1.04 ms | 2.13 ms | 2.05× | 49% |
| `exc.keyerror.10k` | 872.93 µs | 3.41 ms | 3.91× | 26% |
| `exc.indexerror.10k` | 901.16 µs | 2.15 ms | 2.38× | 42% |
| `exc.typeerror.10k` | 1.93 ms | 4.11 ms | 2.13× | 47% |
| `exc.raise_custom.10k` | 1.09 ms | 4.23 ms | 3.88× | 26% |
| `exc.exc_args.10k` | 989.09 µs | 4.82 ms | 4.88× | 21% |
| `exc.with_class.100k` | 4.34 ms | 9.10 ms | 2.10× | 48% |
| `exc.with_contextmanager.10k` | 5.21 ms | 10.38 ms | 1.99× | 50% |
| `exc.assert.100k` | 981.86 µs | 1.29 ms | 1.31× | 76% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.60 µs | 3.72 µs | 1.43× | 70% |
| `deque.push_popleft.10k` | 275.95 µs | 358.81 µs | 1.30× | 77% |
| `deque.push_popleft.100k` | 3.26 ms | 3.60 ms | 1.11× | 90% |
| `deque.append.100` | 1.37 µs | 3.20 µs | 2.34× | 43% |
| `deque.append.10k` | 175.07 µs | 283.42 µs | 1.62× | 62% |
| `deque.append.100k` | 2.11 ms | 2.60 ms | 1.23× | 81% |
| `defaultdict.group.100` | 4.15 µs | 9.68 µs | 2.33× | 43% |
| `defaultdict.group.10k` | 320.70 µs | 479.64 µs | 1.50× | 67% |
| `counter.count.100` | 2.60 µs | 4.20 µs | 1.62× | 62% |
| `counter.count.10k` | 194.69 µs | 237.02 µs | 1.22× | 82% |
| `counter.most_common.100` | 6.13 µs | 4.70 µs | 0.77× | 130% |
| `counter.most_common.10k` | 208.43 µs | 239.22 µs | 1.15× | 87% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 9.01 µs | 8.53 µs | 0.95× | 106% |
| `heapq.push_pop.1k` | 138.79 µs | 129.25 µs | 0.93× | 107% |
| `heapq.push_pop.10k` | 1.94 ms | 1.71 ms | 0.88× | 114% |
| `heapq.heapify.100` | 1.08 µs | 873 ns | 0.81× | 123% |
| `heapq.heapify.1k` | 11.07 µs | 7.10 µs | 0.64× | 156% |
| `heapq.heapify.10k` | 177.53 µs | 137.36 µs | 0.77× | 129% |
| `heapq.nlargest10.100` | 3.58 µs | 13.55 µs | 3.78× | 26% |
| `heapq.nlargest10.1k` | 13.41 µs | 32.51 µs | 2.42× | 41% |
| `heapq.nlargest10.10k` | 97.56 µs | 167.77 µs | 1.72× | 58% |
| `bisect.insort.100` | 4.87 µs | 6.91 µs | 1.42× | 71% |
| `bisect.insort.1k` | 137.62 µs | 134.65 µs | 0.98× | 102% |
| `bisect.insort.10k` | 5.54 ms | 4.80 ms | 0.87× | 115% |
| `bisect.bisect_left.1k` | 1.09 ms | 829.07 µs | 0.76× | 132% |
| `bisect.bisect_left.10k` | 1.54 ms | 1.06 ms | 0.69× | 145% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.26 µs | 1.38 µs | 1.09× | 92% |
| `array.build_int.10k` | 109.73 µs | 110.38 µs | 1.01× | 99% |
| `array.build_int.100k` | 1.14 ms | 1.06 ms | 0.93× | 108% |
| `array.build_float.100` | 1.26 µs | 1.20 µs | 0.95× | 105% |
| `array.build_float.10k` | 105.06 µs | 91.49 µs | 0.87× | 115% |
| `array.build_float.100k` | 1.23 ms | 848.35 µs | 0.69× | 145% |
| `array.iter.100` | 2.35 µs | 3.67 µs | 1.56× | 64% |
| `array.iter.10k` | 240.12 µs | 334.35 µs | 1.39× | 72% |
| `array.iter.100k` | 2.94 ms | 3.24 ms | 1.10× | 91% |
| `array.index.100k` | 2.40 ms | 2.48 ms | 1.03× | 97% |
| `array.store.100` | 2.34 µs | 2.84 µs | 1.21× | 82% |
| `array.store.10k` | 226.36 µs | 265.13 µs | 1.17× | 85% |
| `array.store.100k` | 2.61 ms | 2.55 ms | 0.98× | 102% |
| `struct.pack.100k` | 7.16 ms | 24.40 ms | 3.41× | 29% |
| `struct.unpack.100k` | 4.64 ms | 14.18 ms | 3.06× | 33% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 11.69 ms | 14.59 ms | 1.25× | 80% |
| `datetime.strptime.1k` | 3.06 ms | 4.94 ms | 1.62× | 62% |
| `datetime.add_timedelta.100k` | 4.50 ms | 8.07 ms | 1.79× | 56% |
| `datetime.diff.100k` | 4.36 ms | 7.20 ms | 1.65× | 60% |
| `datetime.fromisoformat.10k` | 683.78 µs | 861.41 µs | 1.26× | 79% |
| `datetime.isoformat.100k` | 30.64 ms | 27.37 ms | 0.89× | 112% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 873.07 µs | 1.31 ms | 1.50× | 66% |
| `decimal.mul.10k` | 860.56 µs | 1.28 ms | 1.48× | 67% |
| `decimal.div.10k` | 1.09 ms | 4.53 ms | 4.14× | 24% |
| `fraction.add.1k` | 271.14 µs | 772.11 µs | 2.85× | 35% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 846 ns | 4.49 µs | 5.30× | 19% |
| `hashlib.sha256.100k` | 45.33 µs | 263.45 µs | 5.81× | 17% |
| `hashlib.md5.1k` | 1.40 µs | 3.75 µs | 2.68× | 37% |
| `hashlib.md5.100k` | 99.54 µs | 195.77 µs | 1.97× | 51% |
| `hashlib.sha1.1k` | 816 ns | 3.76 µs | 4.61× | 22% |
| `hashlib.sha1.100k` | 40.55 µs | 193.85 µs | 4.78× | 21% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 552 ns | 624 ns | 1.13× | 88% |
| `base64.encode.100k` | 33.83 µs | 18.28 µs | 0.54× | 185% |
| `base64.decode.1k` | 735 ns | 646 ns | 0.88× | 114% |
| `base64.decode.100k` | 37.43 µs | 16.71 µs | 0.45× | 224% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.73 µs | 5.09 µs | 0.89× | 113% |
| `zlib.compress.100k` | 85.85 µs | 129.62 µs | 1.51× | 66% |
| `zlib.decompress.1k` | 736 ns | 2.39 µs | 3.25× | 31% |
| `zlib.decompress.100k` | 20.65 µs | 55.82 µs | 2.70× | 37% |
| `zlib.crc32.1k` | 151 ns | 141 ns | 0.93× | 107% |
| `zlib.crc32.100k` | 5.81 µs | 2.95 µs | 0.51× | 197% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 3.94 ms | 5.33 ms | 1.35× | 74% |
| `random.randint.100k` | 11.78 ms | 5.90 ms | 0.50× | 200% |
| `random.shuffle.1k` | 9.51 ms | 308.19 µs | 0.03× | 3086% |
| `random.shuffle.10k` | 94.93 ms | 3.09 ms | 0.03× | 3075% |
| `random.choice.10k` | 1.29 ms | 513.85 µs | 0.40× | 250% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.04 ms | 63.53 µs | 0.03× | 3219% |
| `statistics.mean.100k` | 196.97 ms | 5.97 ms | 0.03× | 3298% |
| `statistics.median.1k` | 332.44 µs | 560.61 µs | 1.69× | 59% |
| `statistics.median.100k` | 103.54 ms | 100.72 ms | 0.97× | 103% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 21.84 µs | 59.60 µs | 2.73× | 37% |
| `csv.writerows.10k` | 2.62 ms | 6.93 ms | 2.65× | 38% |
| `csv.reader.100` | 15.24 µs | 38.41 µs | 2.52× | 40% |
| `csv.reader.10k` | 1.62 ms | 4.26 ms | 2.63× | 38% |
| `copy.copy_list.100` | 184 ns | 537 ns | 2.92× | 34% |
| `copy.copy_list.10k` | 13.10 µs | 9.08 µs | 0.69× | 144% |
| `copy.copy_list.100k` | 300.56 µs | 106.31 µs | 0.35× | 283% |
| `copy.deepcopy_list.100` | 138.23 µs | 211.37 µs | 1.53× | 65% |
| `copy.deepcopy_list.10k` | 15.20 ms | 22.34 ms | 1.47× | 68% |
| `copy.deepcopy_records.100` | 118.89 µs | 195.94 µs | 1.65× | 61% |
| `copy.deepcopy_records.10k` | 12.86 ms | 23.83 ms | 1.85× | 54% |
| `io.stringio_write.100` | 3.36 µs | 8.24 µs | 2.45× | 41% |
| `io.stringio_write.10k` | 813.10 µs | 884.72 µs | 1.09× | 92% |
| `io.bytesio_write.100` | 4.10 µs | 4.69 µs | 1.14× | 87% |
| `io.bytesio_write.10k` | 505.70 µs | 447.87 µs | 0.89× | 113% |
| `io.stringio_iter.100` | 11.93 µs | 11.86 µs | 0.99× | 101% |
| `io.stringio_iter.1k` | 147.91 µs | 117.42 µs | 0.79× | 126% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.61 µs | 2.85 µs | 0.79× | 127% |
| `json.dumps_ints.10k` | 212.95 µs | 151.69 µs | 0.71× | 140% |
| `json.dumps_ints.100k` | 2.53 ms | 1.68 ms | 0.66× | 151% |
| `json.loads_ints.100` | 4.03 µs | 2.18 µs | 0.54× | 185% |
| `json.loads_ints.10k` | 359.82 µs | 165.79 µs | 0.46× | 217% |
| `json.loads_ints.100k` | 4.66 ms | 1.68 ms | 0.36× | 278% |
| `json.dumps_floats.10k` | 2.91 ms | 492.44 µs | 0.17× | 591% |
| `json.dumps_floats.100k` | 30.37 ms | 4.79 ms | 0.16× | 633% |
| `json.loads_floats.10k` | 1.78 ms | 260.83 µs | 0.15× | 681% |
| `json.loads_floats.100k` | 18.26 ms | 2.74 ms | 0.15× | 665% |
| `json.dumps_strs.100` | 3.44 µs | 3.29 µs | 0.95× | 105% |
| `json.dumps_strs.10k` | 180.13 µs | 205.08 µs | 1.14× | 88% |
| `json.loads_strs.100` | 3.29 µs | 3.67 µs | 1.12× | 90% |
| `json.loads_strs.10k` | 232.53 µs | 402.94 µs | 1.73× | 58% |
| `json.dumps_records.100` | 50.15 µs | 29.40 µs | 0.59× | 171% |
| `json.dumps_records.10k` | 5.20 ms | 3.17 ms | 0.61× | 164% |
| `json.loads_records.100` | 47.51 µs | 43.83 µs | 0.92× | 108% |
| `json.loads_records.10k` | 5.93 ms | 4.96 ms | 0.84× | 120% |
| `json.dumps_dict.100` | 5.81 µs | 4.21 µs | 0.73× | 138% |
| `json.dumps_dict.10k` | 412.89 µs | 296.95 µs | 0.72× | 139% |
| `json.dumps_dict.100k` | 5.29 ms | 3.26 ms | 0.62× | 162% |
| `json.loads_dict.100` | 9.95 µs | 6.55 µs | 0.66× | 152% |
| `json.loads_dict.10k` | 1.16 ms | 625.25 µs | 0.54× | 186% |
| `json.loads_dict.100k` | 20.34 ms | 7.74 ms | 0.38× | 263% |
| `json.dumps_cjk_text.1k` | 4.07 µs | 4.53 µs | 1.11× | 90% |
| `json.dumps_cjk_text.10k` | 34.10 µs | 36.44 µs | 1.07× | 94% |
| `json.loads_cjk_text.1k` | 9.36 µs | 2.97 µs | 0.32× | 315% |
| `json.loads_cjk_text.10k` | 184.21 µs | 24.66 µs | 0.13× | 747% |
| `json.dumps_ascii_text.1k` | 1.88 µs | 1.91 µs | 1.02× | 98% |
| `json.dumps_ascii_text.100k` | 121.24 µs | 86.63 µs | 0.71× | 140% |
| `json.loads_ascii_text.1k` | 1.27 µs | 766 ns | 0.60× | 166% |
| `json.loads_ascii_text.100k` | 58.46 µs | 36.81 µs | 0.63× | 159% |
| `json.dumps_indent_records.100` | 54.24 µs | 41.83 µs | 0.77× | 130% |
| `json.dumps_indent_records.10k` | 5.90 ms | 4.62 ms | 0.78× | 128% |
| `json.dumps_sortkeys_dict.10k` | 1.03 ms | 1.61 ms | 1.56× | 64% |
| `json.roundtrip_records.100` | 98.53 µs | 72.76 µs | 0.74× | 135% |
| `json.roundtrip_records.10k` | 10.94 ms | 8.42 ms | 0.77× | 130% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 93.12 µs | 78.35 µs | 0.84× | 119% |
| `ser.dumps_ints.100k` | 1.00 ms | 793.71 µs | 0.79× | 126% |
| `ser.loads_ints.10k` | 109.41 µs | 68.49 µs | 0.63× | 160% |
| `ser.loads_ints.100k` | 1.86 ms | 713.80 µs | 0.38× | 261% |
| `ser.dumps_floats.100k` | 1.40 ms | 562.20 µs | 0.40× | 249% |
| `ser.loads_floats.100k` | 2.31 ms | 559.91 µs | 0.24× | 412% |
| `ser.dumps_strs.10k` | 423.34 µs | 124.99 µs | 0.30× | 339% |
| `ser.loads_strs.10k` | 233.87 µs | 278.98 µs | 1.19× | 84% |
| `ser.dumps_dict.10k` | 577.51 µs | 211.42 µs | 0.37× | 273% |
| `ser.dumps_dict.100k` | 8.58 ms | 2.18 ms | 0.25× | 394% |
| `ser.loads_dict.10k` | 701.38 µs | 584.82 µs | 0.83× | 120% |
| `ser.loads_dict.100k` | 11.31 ms | 6.99 ms | 0.62× | 162% |
| `ser.dumps_bytes.65k` | 1.59 µs | 9.49 µs | 5.95× | 17% |
| `ser.dumps_bytes.1M` | 215.00 µs | 67.34 µs | 0.31× | 319% |
| `ser.loads_bytes.65k` | 1.53 µs | 9.71 µs | 6.33× | 16% |
| `ser.loads_bytes.1M` | 34.47 µs | 69.10 µs | 2.00× | 50% |
| `ser.dumps_records.1k` | 268.11 µs | 169.23 µs | 0.63× | 158% |
| `ser.dumps_records.10k` | 3.54 ms | 1.88 ms | 0.53× | 188% |
| `ser.loads_records.1k` | 257.82 µs | 394.46 µs | 1.53× | 65% |
| `ser.loads_records.10k` | 3.79 ms | 3.72 ms | 0.98× | 102% |
| `ser.dumps_tuple.100k` | 928.96 µs | 788.60 µs | 0.85× | 118% |
| `ser.loads_tuple.100k` | 2.01 ms | 645.59 µs | 0.32× | 312% |
| `ser.dumps_bigints.1k` | 32.50 µs | 30.81 µs | 0.95× | 105% |
| `ser.loads_bigints.1k` | 27.75 µs | 35.25 µs | 1.27× | 79% |
| `ser.dumps_smalllists.10k` | 812.35 µs | 492.94 µs | 0.61× | 165% |
| `ser.loads_smalllists.10k` | 1.09 ms | 813.95 µs | 0.75× | 134% |
| `ser.dumps_instances.1k` | 448.40 µs | 177.19 µs | 0.40× | 253% |
| `ser.dumps_instances.10k` | 6.06 ms | 1.82 ms | 0.30× | 333% |
| `ser.loads_instances.1k` | 158.10 µs | 298.00 µs | 1.88× | 53% |
| `ser.loads_instances.10k` | 2.48 ms | 3.22 ms | 1.30× | 77% |
| `ser.dumps_small` | 653 ns | 448 ns | 0.69× | 146% |
| `ser.loads_small` | 570 ns | 624 ns | 1.10× | 91% |
| `ser.dumps_deep200` | 5.92 µs | 3.75 µs | 0.63× | 158% |
| `ser.loads_deep200` | 10.31 µs | 7.56 µs | 0.73× | 136% |
| `ser.roundtrip_records.1k` | 545.11 µs | 555.72 µs | 1.02× | 98% |
| `ser.roundtrip_records.10k` | 7.54 ms | 5.80 ms | 0.77× | 130% |
| `ser.roundtrip_bytes.1M` | 483.37 µs | 148.99 µs | 0.31× | 324% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 227.27 µs | 335.77 µs | 1.48× | 68% |
| `file.write_text.10k` | 1.09 ms | 1.74 ms | 1.60× | 63% |
| `file.read_text.1k` | 52.35 µs | 88.80 µs | 1.70× | 59% |
| `file.read_text.10k` | 627.94 µs | 527.13 µs | 0.84× | 119% |
| `file.readlines.1k` | 135.62 µs | 161.06 µs | 1.19× | 84% |
| `file.readlines.10k` | 1.55 ms | 1.20 ms | 0.78× | 129% |
| `file.write_bin.1k` | 177.33 µs | 169.34 µs | 0.95× | 105% |
| `file.write_bin.10k` | 429.89 µs | 436.81 µs | 1.02× | 98% |
| `file.read_bin.1k` | 39.26 µs | 46.54 µs | 1.19× | 84% |
| `file.read_bin.10k` | 79.43 µs | 145.77 µs | 1.84× | 54% |
| `file.iter_lines.1k` | 138.37 µs | 151.27 µs | 1.09× | 91% |
| `file.iter_lines.10k` | 1.52 ms | 1.15 ms | 0.76× | 132% |
| `file.print_to_file.1k` | 662.34 µs | 701.21 µs | 1.06× | 94% |
| `file.print_to_file.10k` | 5.13 ms | 5.36 ms | 1.04× | 96% |

### 4.28 functools（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `functools.reduce.100` | 1.30 µs | 2.80 µs | 2.16× | 46% |
| `functools.reduce.10k` | 130.05 µs | 270.42 µs | 2.08× | 48% |
| `functools.reduce.100k` | 1.58 ms | 2.73 ms | 1.73× | 58% |
| `functools.cmp_to_key.100` | 27.25 µs | 146.83 µs | 5.39× | 19% |
| `functools.cmp_to_key.1k` | 418.92 µs | 2.11 ms | 5.05× | 20% |

### 4.29 operator（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `operator.add.10k` | 300.58 µs | 283.94 µs | 0.94× | 106% |
| `operator.add.100k` | 3.62 ms | 2.85 ms | 0.79× | 127% |
| `operator.itemgetter.10k` | 562.62 µs | 1.13 ms | 2.00× | 50% |
| `operator.itemgetter.100k` | 5.64 ms | 11.19 ms | 1.98× | 50% |

### 4.30 string（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `string.template.1k` | 842.37 µs | 768.39 µs | 0.91× | 110% |
| `string.template.10k` | 8.43 ms | 7.75 ms | 0.92× | 109% |
| `string.capwords.10k` | 3.67 ms | 8.99 ms | 2.45× | 41% |
| `string.capwords.100k` | 36.61 ms | 90.05 ms | 2.46× | 41% |

### 4.31 textwrap（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 108.67 µs | 166.37 µs | 1.53× | 65% |
| `textwrap.wrap.10k` | 1.04 ms | 1.62 ms | 1.56× | 64% |
| `textwrap.fill.1k` | 109.08 µs | 165.08 µs | 1.51× | 66% |
| `textwrap.fill.10k` | 1.04 ms | 1.63 ms | 1.57× | 64% |

### 4.32 difflib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `difflib.ratio.200` | 35.92 µs | 79.56 µs | 2.21× | 45% |
| `difflib.ratio.2k` | 311.86 µs | 653.79 µs | 2.10× | 48% |

### 4.33 urllib.parse（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 16.02 ms | 42.72 ms | 2.67× | 37% |
| `urllib.parse.urlparse.100k` | 160.09 ms | 433.21 ms | 2.71× | 37% |
| `urllib.parse.urlencode.10k` | 32.89 ms | 86.13 ms | 2.62× | 38% |
| `urllib.parse.urlencode.100k` | 330.23 ms | 873.38 ms | 2.64× | 38% |
| `urllib.parse.quote.10k` | 28.23 ms | 50.39 ms | 1.79× | 56% |
| `urllib.parse.quote.100k` | 283.06 ms | 509.54 ms | 1.80× | 56% |
| `urllib.parse.parse_qs.10k` | 32.77 ms | 68.62 ms | 2.09× | 48% |
| `urllib.parse.parse_qs.100k` | 348.21 ms | 701.44 ms | 2.01× | 50% |

### 4.34 ipaddress（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 17.29 ms | 33.74 ms | 1.95× | 51% |
| `ipaddress.parse.100k` | 173.48 ms | 348.57 ms | 2.01× | 50% |
| `ipaddress.contains.10k` | 909.58 µs | 1.18 ms | 1.30× | 77% |
| `ipaddress.contains.100k` | 9.31 ms | 11.90 ms | 1.28× | 78% |

### 4.35 fnmatch（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 2.28 ms | 2.49 ms | 1.09× | 92% |
| `fnmatch.fnmatchcase.100k` | 23.21 ms | 25.26 ms | 1.09× | 92% |

### 4.36 shlex（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `shlex.split.10k` | 77.74 ms | 110.48 ms | 1.42× | 70% |
| `shlex.split.100k` | 811.51 ms | 1094.03 ms | 1.35× | 74% |

### 4.37 configparser（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `configparser.read_string.100` | 5.41 ms | 1.16 ms | 0.21× | 468% |
| `configparser.read_string.1k` | 54.95 ms | 11.61 ms | 0.21× | 473% |
| `configparser.get.10k` | 51.52 ms | 47.84 ms | 0.93× | 108% |
| `configparser.get.100k` | 512.09 ms | 482.50 ms | 0.94× | 106% |

### 4.38 tomllib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tomllib.loads.100` | 3.88 ms | 6.69 ms | 1.73× | 58% |
| `tomllib.loads.1k` | 38.66 ms | 67.87 ms | 1.76× | 57% |

### 4.39 hmac（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hmac.sha256.1k` | 2.68 µs | 4.95 µs | 1.84× | 54% |
| `hmac.sha256.100k` | 47.26 µs | 263.80 µs | 5.58× | 18% |

### 4.40 binascii（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 605 ns | 1.03 µs | 1.70× | 59% |
| `binascii.hexlify.100k` | 48.47 µs | 64.47 µs | 1.33× | 75% |
| `binascii.unhexlify.1k` | 1.02 µs | 1.31 µs | 1.29× | 77% |
| `binascii.unhexlify.100k` | 85.74 µs | 83.21 µs | 0.97× | 103% |
| `binascii.a2b_base64.1k` | 595 ns | 819 ns | 1.38× | 73% |
| `binascii.a2b_base64.100k` | 36.35 µs | 26.55 µs | 0.73× | 137% |

### 4.41 uuid（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 1.79 ms | 4.46 ms | 2.50× | 40% |
| `uuid.uuid5.10k` | 17.89 ms | 44.93 ms | 2.51× | 40% |
| `uuid.parse.10k` | 7.52 ms | 15.94 ms | 2.12× | 47% |
| `uuid.parse.100k` | 75.51 ms | 160.33 ms | 2.12× | 47% |

### 4.42 gzip（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `gzip.compress.1k` | 6.27 µs | 5.97 µs | 0.95× | 105% |
| `gzip.compress.100k` | 87.77 µs | 112.97 µs | 1.29× | 78% |
| `gzip.decompress.1k` | 1.70 µs | 2.56 µs | 1.51× | 66% |
| `gzip.decompress.100k` | 27.88 µs | 61.14 µs | 2.19× | 46% |

### 4.43 pathlib/posixpath（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 22.67 ms | 24.65 ms | 1.09× | 92% |
| `pathlib.pure_ops.100k` | 230.83 ms | 245.69 ms | 1.06× | 94% |
| `posixpath.normpath.10k` | 5.53 ms | 12.90 ms | 2.33× | 43% |
| `posixpath.normpath.100k` | 55.09 ms | 128.10 ms | 2.33× | 43% |

### 4.44 pprint（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pprint.pformat.100` | 731.27 µs | 1.42 ms | 1.95× | 51% |
| `pprint.pformat.1k` | 7.15 ms | 14.00 ms | 1.96× | 51% |

### 4.45 colorsys（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 4.51 ms | 6.61 ms | 1.47× | 68% |
| `colorsys.hsv_rgb.100k` | 44.02 ms | 66.60 ms | 1.51× | 66% |

### 4.46 quopri（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `quopri.encode.1k` | 4.39 µs | 5.99 µs | 1.37× | 73% |
| `quopri.encode.100k` | 414.66 µs | 526.06 µs | 1.27× | 79% |
| `quopri.decode.1k` | 700 ns | 1.71 µs | 2.45× | 41% |
| `quopri.decode.100k` | 47.95 µs | 114.74 µs | 2.39× | 42% |

### 4.47 email（3 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `email.parseaddr.10k` | 62.58 ms | 24.63 ms | 0.39× | 254% |
| `email.parseaddr.100k` | 631.18 ms | 248.06 ms | 0.39× | 254% |
| `email.parser.1k` | 10.24 ms | 21.52 ms | 2.10× | 48% |

### 4.48 html（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `html.escape.10k` | 22.98 ms | 42.53 ms | 1.85× | 54% |
| `html.escape.100k` | 230.82 ms | 431.15 ms | 1.87× | 54% |

### 4.49 math（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `math.gcd.10k` | 663.20 µs | 837.50 µs | 1.26× | 79% |
| `math.gcd.100k` | 6.66 ms | 8.32 ms | 1.25× | 80% |
| `math.isqrt.10k` | 385.43 µs | 533.63 µs | 1.38× | 72% |
| `math.isqrt.100k` | 4.32 ms | 5.33 ms | 1.24× | 81% |
| `math.factorial.10k` | 2.77 ms | 3.81 ms | 1.38× | 73% |
| `math.factorial.100k` | 27.57 ms | 38.36 ms | 1.39× | 72% |
| `math.comb.10k` | 595.43 µs | 955.68 µs | 1.61× | 62% |
| `math.comb.100k` | 6.09 ms | 9.58 ms | 1.57× | 64% |

### 4.50 sqlite3（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 104.80 µs | 316.74 µs | 3.02× | 33% |
| `sqlite3.memory_crud.1k` | 714.68 µs | 2.54 ms | 3.55× | 28% |

### 4.51 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.42 ms | 2.88 ms | 1.19× | 84% |
| `utf8.cjk_len.100k` | 2.65 ms | 2.49 ms | 0.94× | 107% |
| `utf8.cjk_index10k.10k` | 4.64 ms | 5.68 ms | 1.22× | 82% |
| `utf8.cjk_index_neg.10k` | 4.89 ms | 5.98 ms | 1.22× | 82% |
| `utf8.cjk_step.10k` | 69.47 µs | 238.30 µs | 3.43× | 29% |
| `utf8.cjk_reverse.10k` | 457.26 µs | 1.11 ms | 2.43× | 41% |
| `utf8.cjk_rfind.100k` | 1.12 ms | 880.11 µs | 0.79× | 127% |
| `utf8.cjk_in.10k` | 2.60 ms | 4.06 ms | 1.56× | 64% |
| `utf8.cjk_count.100k` | 2.23 ms | 2.98 ms | 1.34× | 75% |
| `utf8.cjk_replace.10k` | 84.03 µs | 505.58 µs | 6.02× | 17% |
| `utf8.cjk_split.100k` | 46.41 ms | 54.44 ms | 1.17× | 85% |
| `utf8.cjk_join.10k` | 10.27 ms | 5.67 ms | 0.55× | 181% |
| `utf8.cjk_upper.10k` | 26.96 ms | 30.03 ms | 1.11× | 90% |
| `utf8.cjk_lower.10k` | 23.47 ms | 11.99 ms | 0.51× | 196% |
| `utf8.cjk_startswith.100k` | 2.31 ms | 3.69 ms | 1.60× | 63% |
| `utf8.cjk_iter_ord.10k` | 24.08 ms | 9.02 ms | 0.37× | 267% |
| `utf8.cjk_cmp.10k` | 4.14 ms | 8.40 ms | 2.03× | 49% |
| `utf8.cjk_hash.100k` | 3.46 ms | 3.96 ms | 1.15× | 87% |
| `utf8.cjk_index.100k` | 3.95 ms | 5.35 ms | 1.35× | 74% |
| `utf8.cjk_slice.1k` | 118 ns | 446 ns | 3.78× | 26% |
| `utf8.cjk_slice.10k` | 408 ns | 2.37 µs | 5.83× | 17% |
| `utf8.cjk_iter.10k` | 192.05 µs | 519.25 µs | 2.70× | 37% |
| `utf8.cjk_iter.100k` | 1.90 ms | 5.28 ms | 2.78× | 36% |
| `utf8.cjk_find.10k` | 336 ns | 288 ns | 0.86× | 117% |
| `utf8.cjk_find.100k` | 338 ns | 292 ns | 0.86× | 116% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`D:\RSocket\PyOnLua\build/tmp/compare_2026-12-26_pylua_only_after.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.15 ms | 2.03 ms | 0.94× |
| `thread.spawn_join.10` | 4.97 ms | 4.68 ms | 0.94× |
| `thread.spawn_join.100` | 62.27 ms | 61.37 ms | 0.99× |
| `thread.spawn_join_seq.1` | 2.09 ms | 1.97 ms | 0.94× |
| `thread.spawn_join_seq.10` | 21.06 ms | 20.55 ms | 0.98× |
| `thread.spawn_join_seq.100` | 212.80 ms | 202.64 ms | 0.95× |
| `thread.spawn_join_args.1` | 2.13 ms | 2.04 ms | 0.96× |
| `thread.spawn_join_args.10` | 5.11 ms | 4.91 ms | 0.96× |
| `thread.spawn_join_args.100` | 62.71 ms | 61.58 ms | 0.98× |
| `thread.cpu_parallel.1` | 2.59 ms | 2.62 ms | 1.01× |
| `thread.cpu_parallel.2` | 3.15 ms | 3.36 ms | 1.07× |
| `thread.cpu_parallel.4` | 4.41 ms | 4.52 ms | 1.02× |
| `thread.cpu_parallel.8` | 5.84 ms | 5.79 ms | 0.99× |
| `thread.cpu_pool.1` | 615.82 µs | 784.23 µs | 1.27× |
| `thread.cpu_pool.2` | 847.91 µs | 962.82 µs | 1.14× |
| `thread.cpu_pool.4` | 1.23 ms | 1.29 ms | 1.05× |
| `thread.cpu_pool.8` | 1.42 ms | 1.53 ms | 1.08× |
| `thread.channel_copy.int.1000msgs` | 826.86 µs | 802.80 µs | 0.97× |
| `thread.channel_copy.str1k.100msgs` | 162.99 µs | 155.96 µs | 0.96× |
| `thread.channel_copy.bytes64k.20msgs` | 303.34 µs | 309.72 µs | 1.02× |
| `thread.channel_copy.list10k.20msgs` | 2.66 ms | 2.72 ms | 1.02× |
| `thread.channel_copy.dict10k.20msgs` | 14.32 ms | 14.04 ms | 0.98× |
| `thread.channel_copy.recs1k.10msgs` | 5.43 ms | 5.50 ms | 1.01× |
| `thread.sharedq_enq.1k.1000msgs` | 81.78 µs | 77.52 µs | 0.95× |
| `thread.sharedq_deq.1k.1000msgs` | 104.80 µs | 102.87 µs | 0.98× |
| `thread.sharedq_bytes.1k.1000msgs` | 538.71 µs | 504.89 µs | 0.94× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 512.88 µs | 505.05 µs | 0.98× |
| `thread.sharedq_enq.65k.20msgs` | 60.41 µs | 59.60 µs | 0.99× |
| `thread.sharedq_deq.65k.20msgs` | 71.79 µs | 70.04 µs | 0.98× |
| `thread.sharedq_bytes.65k.20msgs` | 362.84 µs | 372.84 µs | 1.03× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 355.74 µs | 333.15 µs | 0.94× |
| `thread.sharedq_enq.1M.5msgs` | 441.78 µs | 429.04 µs | 0.97× |
| `thread.sharedq_deq.1M.5msgs` | 222.18 µs | 216.55 µs | 0.97× |
| `thread.sharedq_bytes.1M.5msgs` | 1.30 ms | 1.26 ms | 0.96× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.05 ms | 1.05 ms | 0.99× |
| `thread.result_copy.bytes64k` | 2.21 ms | 2.10 ms | 0.95× |
| `thread.result_copy.list10k` | 2.44 ms | 2.37 ms | 0.97× |
| `thread.result_copy.recs1k` | 3.33 ms | 3.20 ms | 0.96× |
| `thread.shared_array_write.1` | 3.57 ms | 3.64 ms | 1.02× |
| `thread.shared_array_write.4` | 1.87 ms | 1.88 ms | 1.01× |
| `thread.shared_array_read.1` | 3.05 ms | 3.06 ms | 1.00× |
| `thread.shared_array_read.4` | 1.56 ms | 1.58 ms | 1.01× |
| `thread.pingpong.100` | 2.28 ms | 2.19 ms | 0.96× |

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

## 8. 本次结论（与上次对照）

> 完整逐项对照见 `docs/性能对比_CPython3.15.2_2026-12-27_上次对照.md`；本次 PyLua 与 CPython 两侧均重新实测（2 轮取最小），上次取 2026-12-26 优化后报告。

- **本次全量口径**：850 用例，807 个与 CPython 可比，全量可比用例几何平均耗时比 **1.04×**（上次 0.99×）；同口径 807 个可比用例几何平均耗时比 **0.99× → 1.04×（+5.6%）**。
- **PyLua 自身纵向变化**：全部 850 个可纵向对照用例 raw 几何平均 **0.97x**（中位 0.99x）；CPython 自身 raw 几何平均 **0.92x**（中位 0.92x），两者对比可区分环境漂移。
  - 变快 <0.95× 174 项、<0.90× 55 项，变慢 >1.05× 46 项、>1.10× 14 项，持平 ±5% 630 项。
- **主要改善（raw 本次/上次）**：`dict.iter_items.100k` 0.34x（2.03×→0.71×）、`dict.iter_items.10k` 0.37x（2.42×→0.93×）、`dict.keys_list.10k` 0.37x（1.44×→0.56×）、`dict.iter_items.100` 0.38x（2.49×→0.98×）、`tuple.build.10k` 0.48x（2.36×→1.19×）、`dict.keys_list.100` 0.50x（1.51×→0.75×）、`str.slice.1` 0.61x（2.32×→1.41×）、`str.zfill_center.10k` 0.62x（2.06×→1.37×）、`dict.in_miss.10k` 0.67x（0.86×→0.64×）、`dict.in_miss.1` 0.69x（1.49×→1.05×）、`dict.in_miss.100` 0.70x（1.18×→0.93×）、`tuple.sum.100` 0.73x（0.29×→0.24×）、`list.sum.100` 0.73x（0.25×→0.19×）、`str.cmp.1` 0.75x（1.69×→1.29×）、`ser.loads_tuple.100k` 0.78x（0.41×→0.32×）。
- **明显回退项（raw >1.05×，需结合方差复测确认）**：`utf8.cjk_cmp.10k` 1.30x、`thread.cpu_pool.1` 1.27x、`dict.del_add.10k` 1.23x、`json.dumps_ascii_text.100k` 1.19x、`dict.pop.10k` 1.16x、`array.build_int.10k` 1.14x、`array.build_int.100k` 1.14x、`list.in_last.100` 1.14x、`thread.cpu_pool.2` 1.14x、`dict.get_default.1` 1.12x、`str.find_last.100k` 1.12x、`ser.dumps_strs.10k` 1.11x。

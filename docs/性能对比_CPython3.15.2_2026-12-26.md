# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-26）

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
| 几何平均耗时比（PyOnLua / CPython） | **1.00×**（相对速度 100%） |
| 中位耗时比 | 1.14× |
| PyLua 更快（<1×） | 333 |
| 持平（1–1.5×） | 213 |
| 慢（1.5–10×） | 261 |
| 很慢（≥10×） | 0 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 113 |
| 0.5–1× | 220 |
| 1–2× | 348 |
| 2–5× | 115 |
| 5–10× | 11 |
| 10–50× | 0 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.57× | 0.77× | 14 | 9 | 0 | 0 |
| 字符串 | 76 | 1.15× | 1.21× | 27 | 49 | 0 | 0 |
| 正则 | 12 | 0.95× | 0.88× | 9 | 3 | 0 | 0 |
| bytes | 46 | 0.89× | 0.97× | 26 | 20 | 0 | 0 |
| list | 99 | 0.72× | 0.98× | 50 | 49 | 0 | 0 |
| tuple | 12 | 0.40× | 0.65× | 9 | 3 | 0 | 0 |
| dict | 71 | 1.27× | 1.23× | 23 | 48 | 0 | 0 |
| set | 36 | 1.17× | 1.17× | 12 | 24 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.02× | 1.42× | 13 | 48 | 0 | 0 |
| 函数调用 | 19 | 1.13× | 1.16× | 8 | 11 | 0 | 0 |
| 类与对象 | 37 | 1.47× | 1.54× | 4 | 33 | 0 | 0 |
| 变量访问 | 4 | 0.50× | 0.72× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.04× | 1.21× | 7 | 14 | 0 | 0 |
| collections | 12 | 1.31× | 1.32× | 1 | 11 | 0 | 0 |
| heapq/bisect | 14 | 0.98× | 0.84× | 10 | 4 | 0 | 0 |
| array/struct | 15 | 1.10× | 0.94× | 8 | 7 | 0 | 0 |
| datetime | 6 | 1.26× | 1.48× | 1 | 5 | 0 | 0 |
| decimal | 4 | 1.80× | 2.45× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 3.47× | 4.43× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.67× | 0.84× | 3 | 1 | 0 | 0 |
| zlib | 6 | 1.20× | 1.44× | 3 | 3 | 0 | 0 |
| random | 5 | 0.18× | 0.36× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.18× | 0.87× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.50× | 1.64× | 4 | 13 | 0 | 0 |
| JSON | 37 | 0.55× | 0.62× | 31 | 6 | 0 | 0 |
| 序列化 | 37 | 0.68× | 0.67× | 28 | 9 | 0 | 0 |
| 文件IO | 14 | 1.00× | 0.92× | 8 | 6 | 0 | 0 |
| functools | 5 | 2.68× | 1.97× | 0 | 5 | 0 | 0 |
| operator | 4 | 1.25× | 1.89× | 2 | 2 | 0 | 0 |
| string | 4 | 1.58× | 2.70× | 2 | 2 | 0 | 0 |
| textwrap | 4 | 1.58× | 1.62× | 0 | 4 | 0 | 0 |
| difflib | 2 | 1.88× | 1.88× | 0 | 2 | 0 | 0 |
| urllib.parse | 8 | 2.12× | 2.31× | 0 | 8 | 0 | 0 |
| ipaddress | 4 | 1.44× | 1.84× | 0 | 4 | 0 | 0 |
| fnmatch | 2 | 0.97× | 0.98× | 2 | 0 | 0 | 0 |
| shlex | 2 | 1.75× | 1.78× | 0 | 2 | 0 | 0 |
| configparser | 4 | 0.42× | 0.87× | 4 | 0 | 0 | 0 |
| tomllib | 2 | 1.59× | 1.62× | 0 | 2 | 0 | 0 |
| hmac | 2 | 3.05× | 5.04× | 0 | 2 | 0 | 0 |
| binascii | 6 | 1.16× | 1.26× | 2 | 4 | 0 | 0 |
| uuid | 4 | 2.22× | 2.51× | 0 | 4 | 0 | 0 |
| gzip | 4 | 1.33× | 1.40× | 1 | 3 | 0 | 0 |
| pathlib/posixpath | 4 | 1.50× | 2.26× | 1 | 3 | 0 | 0 |
| pprint | 2 | 1.82× | 1.86× | 0 | 2 | 0 | 0 |
| colorsys | 2 | 1.35× | 1.39× | 0 | 2 | 0 | 0 |
| quopri | 4 | 1.64× | 2.25× | 0 | 4 | 0 | 0 |
| email | 3 | 0.69× | 0.37× | 2 | 1 | 0 | 0 |
| html | 2 | 1.78× | 1.81× | 0 | 2 | 0 | 0 |
| math | 8 | 1.23× | 1.19× | 0 | 8 | 0 | 0 |
| sqlite3 | 2 | 2.13× | 2.65× | 0 | 2 | 0 | 0 |
| utf8字符串比较 | 25 | 1.31× | 1.21× | 8 | 17 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 657.28 µs | 208 ns | 0.00× |
| `range.sum.10k` | 60.58 µs | 204 ns | 0.00× |
| `statistics.mean.100k` | 223.61 ms | 5.92 ms | 0.03× |
| `statistics.mean.1k` | 2.16 ms | 61.25 µs | 0.03× |
| `random.shuffle.10k` | 102.38 ms | 3.13 ms | 0.03× |
| `random.shuffle.1k` | 10.22 ms | 316.30 µs | 0.03× |
| `list.index_method.10k` | 453.38 µs | 15.27 µs | 0.03× |
| `list.count.10k` | 437.08 µs | 15.21 µs | 0.03× |
| `bytes.sum.100k` | 259.05 µs | 11.21 µs | 0.04× |
| `range.for.100k` | 1.86 ms | 90.17 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `str.repeat.100k` | 3.38 µs | 27.33 µs | 8.10× |
| `bytes.repeat.100k` | 3.64 µs | 27.68 µs | 7.61× |
| `bytes.repeat.10k` | 361 ns | 2.24 µs | 6.22× |
| `str.repeat.10k` | 367 ns | 2.27 µs | 6.18× |
| `utf8.cjk_replace.10k` | 91.01 µs | 539.09 µs | 5.92× |
| `utf8.cjk_slice.10k` | 416 ns | 2.38 µs | 5.72× |
| `ser.loads_bytes.65k` | 1.77 µs | 9.92 µs | 5.61× |
| `ser.dumps_bytes.65k` | 1.77 µs | 9.82 µs | 5.55× |
| `class.dunder_iter.10k` | 1.01 ms | 5.31 ms | 5.23× |
| `hashlib.sha256.100k` | 51.04 µs | 262.43 µs | 5.14× |
| `hmac.sha256.100k` | 52.36 µs | 263.78 µs | 5.04× |
| `functools.cmp_to_key.100` | 31.05 µs | 153.61 µs | 4.95× |
| `str.encode_ascii.100k` | 2.03 µs | 9.92 µs | 4.88× |
| `exc.exc_args.10k` | 1.02 ms | 4.85 ms | 4.74× |
| `functools.cmp_to_key.1k` | 476.74 µs | 2.24 ms | 4.70× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 4.32 ms | 426.20 µs | 0.10× | 1014% |
| `int.mul.100k` | 3.89 ms | 459.21 µs | 0.12× | 846% |
| `int.divmod.100k` | 4.25 ms | 603.93 µs | 0.14× | 704% |
| `int.bitops.100k` | 5.03 ms | 612.41 µs | 0.12× | 822% |
| `int.powmod.10k` | 3.72 ms | 2.86 ms | 0.77× | 130% |
| `bigint.mul.10k` | 915.07 µs | 1.55 ms | 1.70× | 59% |
| `bigint.mul1024.1k` | 833.95 µs | 1.08 ms | 1.30× | 77% |
| `bigint.div2048d1024.1k` | 3.11 ms | 3.43 ms | 1.10× | 91% |
| `bigint.to_str1024.1k` | 2.46 ms | 5.26 ms | 2.14× | 47% |
| `bigint.from_str1024.1k` | 1.25 ms | 2.05 ms | 1.64× | 61% |
| `float.add.100k` | 1.25 ms | 296.38 µs | 0.24× | 421% |
| `float.mul.100k` | 1.89 ms | 414.47 µs | 0.22× | 455% |
| `float.div.100k` | 1.92 ms | 602.90 µs | 0.31× | 319% |
| `float.mixed.100k` | 2.80 ms | 625.52 µs | 0.22× | 448% |
| `float.sqrt.100k` | 3.84 ms | 2.22 ms | 0.58× | 173% |
| `float.trig.10k` | 1.47 ms | 1.04 ms | 0.71× | 141% |
| `int.to_str.10k` | 541.68 µs | 819.11 µs | 1.51× | 66% |
| `int.from_str.10k` | 571.34 µs | 503.12 µs | 0.88× | 114% |
| `float.str.10k` | 2.42 ms | 1.32 ms | 0.54× | 184% |
| `float.fmt_f.10k` | 1.30 ms | 1.44 ms | 1.11× | 90% |
| `float.fmt_3f.10k` | 1.45 ms | 2.16 ms | 1.49× | 67% |
| `float.fmt_e.10k` | 2.37 ms | 2.66 ms | 1.12× | 89% |
| `float.from_str.10k` | 1.07 ms | 961.11 µs | 0.90× | 111% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 251 ns | 518 ns | 2.06× | 48% |
| `str.concat_plus.1k` | 52.72 µs | 100.36 µs | 1.90× | 53% |
| `str.join.1` | 22 ns | 39 ns | 1.76× | 57% |
| `str.join.100` | 598 ns | 673 ns | 1.12× | 89% |
| `str.join.10k` | 52.73 µs | 54.76 µs | 1.04× | 96% |
| `str.join_ints.1` | 70 ns | 135 ns | 1.94× | 52% |
| `str.join_ints.100` | 4.29 µs | 4.17 µs | 0.97× | 103% |
| `str.join_ints.10k` | 380.53 µs | 441.04 µs | 1.16× | 86% |
| `str.repeat.100` | 54 ns | 102 ns | 1.89× | 53% |
| `str.repeat.10k` | 367 ns | 2.27 µs | 6.18× | 16% |
| `str.repeat.100k` | 3.38 µs | 27.33 µs | 8.10× | 12% |
| `str.slice.1` | 23 ns | 58 ns | 2.51× | 40% |
| `str.slice.100` | 38 ns | 69 ns | 1.83× | 55% |
| `str.slice.10k` | 220 ns | 793 ns | 3.61× | 28% |
| `str.index.100k` | 2.91 ms | 3.06 ms | 1.05× | 95% |
| `str.iter.1` | 18 ns | 58 ns | 3.12× | 32% |
| `str.iter.100` | 1.15 µs | 2.64 µs | 2.30× | 44% |
| `str.iter.10k` | 121.85 µs | 259.01 µs | 2.13× | 47% |
| `str.iter.100k` | 1.25 ms | 2.60 ms | 2.07× | 48% |
| `str.iter_ord.100` | 1.15 µs | 765 ns | 0.66× | 151% |
| `str.iter_ord.10k` | 96.11 µs | 64.52 µs | 0.67× | 149% |
| `str.iter_ord.100k` | 991.14 µs | 643.33 µs | 0.65× | 154% |
| `str.find_last.100` | 40 ns | 46 ns | 1.16× | 86% |
| `str.find_last.10k` | 1.09 µs | 382 ns | 0.35× | 287% |
| `str.find_last.100k` | 9.70 µs | 3.31 µs | 0.34× | 293% |
| `str.find_miss.100` | 42 ns | 44 ns | 1.05× | 95% |
| `str.find_miss.10k` | 1.11 µs | 385 ns | 0.35× | 288% |
| `str.find_miss.100k` | 9.85 µs | 3.30 µs | 0.33× | 299% |
| `str.count.100` | 72 ns | 56 ns | 0.77× | 129% |
| `str.count.10k` | 4.88 µs | 1.43 µs | 0.29× | 341% |
| `str.count.100k` | 48.01 µs | 12.59 µs | 0.26× | 381% |
| `str.replace.100` | 84 ns | 137 ns | 1.63× | 61% |
| `str.replace.10k` | 4.02 µs | 3.22 µs | 0.80× | 125% |
| `str.replace.100k` | 38.01 µs | 31.85 µs | 0.84× | 119% |
| `str.split_space.100` | 352 ns | 502 ns | 1.43× | 70% |
| `str.split_space.10k` | 32.44 µs | 34.25 µs | 1.06× | 95% |
| `str.split_space.100k` | 320.59 µs | 367.69 µs | 1.15× | 87% |
| `str.split_sep.1` | 43 ns | 94 ns | 2.16× | 46% |
| `str.split_sep.100` | 2.02 µs | 1.91 µs | 0.95× | 105% |
| `str.split_sep.10k` | 169.38 µs | 165.49 µs | 0.98× | 102% |
| `str.splitlines.1` | 82 ns | 154 ns | 1.89× | 53% |
| `str.splitlines.100` | 6.15 µs | 7.94 µs | 1.29× | 77% |
| `str.splitlines.10k` | 798.63 µs | 1.08 ms | 1.36× | 74% |
| `str.upper.100` | 69 ns | 84 ns | 1.21× | 83% |
| `str.upper.10k` | 2.46 µs | 936 ns | 0.38× | 263% |
| `str.upper.100k` | 24.01 µs | 10.41 µs | 0.43× | 231% |
| `str.lower.100` | 64 ns | 87 ns | 1.35× | 74% |
| `str.lower.10k` | 2.27 µs | 940 ns | 0.41× | 241% |
| `str.lower.100k` | 20.53 µs | 10.44 µs | 0.51× | 197% |
| `str.translate.100` | 410 ns | 181 ns | 0.44× | 226% |
| `str.translate.10k` | 6.07 µs | 9.12 µs | 1.50× | 67% |
| `str.cmp.1` | 1.85 ms | 2.86 ms | 1.55× | 65% |
| `str.cmp.100` | 21.95 µs | 34.82 µs | 1.59× | 63% |
| `str.hash.1` | 5.52 ms | 4.02 ms | 0.73× | 137% |
| `str.hash.10` | 455.99 µs | 401.25 µs | 0.88× | 114% |
| `str.hash.100` | 43.59 µs | 39.89 µs | 0.92× | 109% |
| `str.encode_ascii.100` | 47 ns | 80 ns | 1.70× | 59% |
| `str.encode_ascii.10k` | 237 ns | 820 ns | 3.46× | 29% |
| `str.encode_ascii.100k` | 2.03 µs | 9.92 µs | 4.88× | 21% |
| `str.encode_cjk.100` | 191 ns | 103 ns | 0.54× | 186% |
| `str.encode_cjk.10k` | 14.17 µs | 2.60 µs | 0.18× | 546% |
| `str.decode_ascii.100` | 52 ns | 91 ns | 1.76× | 57% |
| `str.decode_ascii.10k` | 588 ns | 960 ns | 1.63× | 61% |
| `str.decode_ascii.100k` | 5.05 µs | 11.06 µs | 2.19× | 46% |
| `str.decode_cjk.100` | 221 ns | 169 ns | 0.76× | 131% |
| `str.decode_cjk.10k` | 15.22 µs | 6.14 µs | 0.40× | 248% |
| `str.fmt_pct.10k` | 2.09 ms | 2.62 ms | 1.26× | 80% |
| `str.fmt_method.10k` | 2.76 ms | 3.52 ms | 1.28× | 78% |
| `str.fstring.10k` | 2.31 ms | 3.28 ms | 1.42× | 71% |
| `str.fstring_align.10k` | 5.41 ms | 6.53 ms | 1.21× | 83% |
| `str.isalpha.100k` | 3.36 ms | 4.33 ms | 1.29× | 78% |
| `str.chr_ord.100k` | 3.58 ms | 3.81 ms | 1.06× | 94% |
| `str.in_list.10k` | 1.48 ms | 1.68 ms | 1.14× | 88% |
| `str.startswith.100k` | 2.36 ms | 4.28 ms | 1.81× | 55% |
| `str.strip.100k` | 3.79 ms | 7.46 ms | 1.97× | 51% |
| `str.zfill_center.10k` | 1.40 ms | 2.92 ms | 2.08× | 48% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.57 µs | 2.92 µs | 0.82× | 122% |
| `re.search_hit.10k` | 380.66 µs | 311.23 µs | 0.82× | 122% |
| `re.search_miss.100` | 2.86 µs | 2.16 µs | 0.76× | 132% |
| `re.search_miss.10k` | 355.56 µs | 312.46 µs | 0.88× | 114% |
| `re.findall.100` | 3.14 µs | 2.80 µs | 0.89× | 112% |
| `re.findall.10k` | 207.97 µs | 196.90 µs | 0.95× | 106% |
| `re.sub.100` | 2.61 µs | 3.14 µs | 1.20× | 83% |
| `re.sub.10k` | 191.82 µs | 159.18 µs | 0.83× | 121% |
| `re.split.100` | 3.22 µs | 2.54 µs | 0.79× | 127% |
| `re.split.10k` | 196.99 µs | 156.98 µs | 0.80× | 125% |
| `re.compile_cached.10k` | 1.43 ms | 2.52 ms | 1.77× | 57% |
| `re.match_log.10k` | 4.99 ms | 6.15 ms | 1.23× | 81% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 22 ns | 38 ns | 1.71× | 58% |
| `bytes.join.100` | 750 ns | 587 ns | 0.78× | 128% |
| `bytes.join.10k` | 281.40 µs | 118.75 µs | 0.42× | 237% |
| `bytes.repeat.100` | 60 ns | 99 ns | 1.65× | 61% |
| `bytes.repeat.10k` | 361 ns | 2.24 µs | 6.22× | 16% |
| `bytes.repeat.100k` | 3.64 µs | 27.68 µs | 7.61× | 13% |
| `bytes.slice.1` | 34 ns | 53 ns | 1.57× | 64% |
| `bytes.slice.100` | 42 ns | 65 ns | 1.55× | 64% |
| `bytes.slice.10k` | 242 ns | 778 ns | 3.22× | 31% |
| `bytes.index.100k` | 2.38 ms | 1.56 ms | 0.66× | 153% |
| `bytes.iter.100` | 1.37 µs | 1.86 µs | 1.36× | 74% |
| `bytes.iter.10k` | 147.75 µs | 174.41 µs | 1.18× | 85% |
| `bytes.iter.100k` | 1.60 ms | 1.75 ms | 1.10× | 91% |
| `bytes.sum.100` | 324 ns | 64 ns | 0.20× | 503% |
| `bytes.sum.10k` | 25.49 µs | 1.25 µs | 0.05× | 2038% |
| `bytes.sum.100k` | 259.05 µs | 11.21 µs | 0.04× | 2312% |
| `bytes.find_last.100` | 48 ns | 45 ns | 0.93× | 108% |
| `bytes.find_last.10k` | 1.11 µs | 377 ns | 0.34× | 293% |
| `bytes.find_last.100k` | 9.34 µs | 3.30 µs | 0.35× | 283% |
| `bytes.hex.100` | 90 ns | 123 ns | 1.37× | 73% |
| `bytes.hex.10k` | 5.43 µs | 4.87 µs | 0.90× | 112% |
| `bytes.hex.100k` | 50.66 µs | 49.02 µs | 0.97× | 103% |
| `bytes.fromhex.100` | 156 ns | 154 ns | 0.99× | 101% |
| `bytes.fromhex.10k` | 9.67 µs | 8.20 µs | 0.85× | 118% |
| `bytes.fromhex.100k` | 98.47 µs | 81.02 µs | 0.82× | 122% |
| `bytes.split.1` | 43 ns | 99 ns | 2.28× | 44% |
| `bytes.split.100` | 1.71 µs | 2.15 µs | 1.26× | 80% |
| `bytes.split.10k` | 219.50 µs | 459.28 µs | 2.09× | 48% |
| `bytes.replace.100` | 109 ns | 99 ns | 0.91× | 110% |
| `bytes.replace.10k` | 5.54 µs | 2.62 µs | 0.47× | 212% |
| `bytes.replace.100k` | 53.14 µs | 28.81 µs | 0.54× | 184% |
| `bytes.from_list.1` | 53 ns | 51 ns | 0.96× | 104% |
| `bytes.from_list.100` | 363 ns | 171 ns | 0.47× | 212% |
| `bytes.from_list.10k` | 27.77 µs | 11.14 µs | 0.40× | 249% |
| `int.to_bytes.100k` | 4.73 ms | 8.54 ms | 1.81× | 55% |
| `int.from_bytes.100k` | 7.39 ms | 3.19 ms | 0.43× | 232% |
| `bytearray.append.1` | 130 ns | 169 ns | 1.30× | 77% |
| `bytearray.append.100` | 2.20 µs | 2.09 µs | 0.95× | 105% |
| `bytearray.append.10k` | 201.66 µs | 180.69 µs | 0.90× | 112% |
| `bytearray.extend.100` | 113 ns | 159 ns | 1.40× | 71% |
| `bytearray.extend.10k` | 5.90 µs | 4.58 µs | 0.78× | 129% |
| `bytearray.index.100k` | 2.41 ms | 1.59 ms | 0.66× | 151% |
| `bytearray.iter.100` | 1.34 µs | 1.81 µs | 1.35× | 74% |
| `bytearray.iter.10k` | 156.37 µs | 181.94 µs | 1.16× | 86% |
| `memoryview.iter.10k` | 174.10 µs | 183.33 µs | 1.05× | 95% |
| `memoryview.iter.100k` | 1.88 ms | 1.86 ms | 0.99× | 101% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 14.45 ms | 10.23 ms | 0.71× | 141% |
| `list.from_range.1` | 81 ns | 119 ns | 1.47× | 68% |
| `list.from_range.100` | 288 ns | 280 ns | 0.97× | 103% |
| `list.from_range.10k` | 80.08 µs | 11.44 µs | 0.14× | 700% |
| `list.from_range.100k` | 903.16 µs | 143.86 µs | 0.16× | 628% |
| `list.append.1` | 91 ns | 153 ns | 1.68× | 59% |
| `list.append.100` | 1.49 µs | 2.40 µs | 1.61× | 62% |
| `list.append.10k` | 196.72 µs | 197.41 µs | 1.00× | 100% |
| `list.append.100k` | 2.41 ms | 2.44 ms | 1.01× | 99% |
| `list.compr.1` | 79 ns | 113 ns | 1.43× | 70% |
| `list.compr.100` | 1.57 µs | 1.88 µs | 1.20× | 83% |
| `list.compr.10k` | 255.94 µs | 150.41 µs | 0.59× | 170% |
| `list.compr.100k` | 3.12 ms | 1.84 ms | 0.59× | 170% |
| `list.compr_cond.100` | 2.82 µs | 2.67 µs | 0.95× | 106% |
| `list.compr_cond.10k` | 341.53 µs | 224.10 µs | 0.66× | 152% |
| `list.extend.100` | 151 ns | 292 ns | 1.94× | 52% |
| `list.extend.10k` | 14.28 µs | 15.05 µs | 1.05× | 95% |
| `list.extend.100k` | 305.56 µs | 169.25 µs | 0.55× | 181% |
| `list.iter.100` | 1.11 µs | 221 ns | 0.20× | 501% |
| `list.iter.10k` | 116.47 µs | 17.41 µs | 0.15× | 669% |
| `list.iter.100k` | 1.71 ms | 180.50 µs | 0.11× | 948% |
| `list.sum.100` | 306 ns | 79 ns | 0.26× | 388% |
| `list.sum.10k` | 23.99 µs | 1.95 µs | 0.08× | 1233% |
| `list.sum.100k` | 259.64 µs | 18.18 µs | 0.07× | 1428% |
| `list.index.100` | 2.87 ms | 2.37 ms | 0.83× | 121% |
| `list.index.10k` | 3.32 ms | 2.19 ms | 0.66× | 152% |
| `list.slice_copy.100` | 145 ns | 217 ns | 1.50× | 67% |
| `list.slice_copy.10k` | 13.90 µs | 8.42 µs | 0.61× | 165% |
| `list.slice_copy.100k` | 303.56 µs | 104.92 µs | 0.35× | 289% |
| `list.slice_step.100` | 74 ns | 210 ns | 2.85× | 35% |
| `list.slice_step.10k` | 9.86 µs | 7.18 µs | 0.73× | 137% |
| `list.slice_step.100k` | 246.62 µs | 83.66 µs | 0.34× | 295% |
| `list.stack.100k` | 3.76 ms | 3.52 ms | 0.94× | 107% |
| `list.insert0.1` | 98 ns | 159 ns | 1.62× | 62% |
| `list.insert0.100` | 3.75 µs | 3.36 µs | 0.90× | 112% |
| `list.insert0.1k` | 119.58 µs | 60.61 µs | 0.51× | 197% |
| `list.pop0.1` | 48 ns | 107 ns | 2.22× | 45% |
| `list.pop0.100` | 2.80 µs | 3.78 µs | 1.35× | 74% |
| `list.pop0.1k` | 55.40 µs | 55.60 µs | 1.00× | 100% |
| `list.del0.1` | 83 ns | 171 ns | 2.06× | 48% |
| `list.del0.100` | 3.08 µs | 3.82 µs | 1.24× | 81% |
| `list.del0.1k` | 133.99 µs | 59.57 µs | 0.44× | 225% |
| `list.in_last.1` | 2.11 ms | 3.02 ms | 1.43× | 70% |
| `list.in_last.100` | 506.18 µs | 74.40 µs | 0.15× | 680% |
| `list.in_last.10k` | 527.15 µs | 44.78 µs | 0.08× | 1177% |
| `list.in_miss.1` | 2.29 ms | 2.94 ms | 1.28× | 78% |
| `list.in_miss.100` | 503.93 µs | 75.08 µs | 0.15× | 671% |
| `list.in_miss.10k` | 539.21 µs | 44.67 µs | 0.08× | 1207% |
| `list.index_method.100` | 484.72 µs | 47.03 µs | 0.10× | 1031% |
| `list.index_method.10k` | 453.38 µs | 15.27 µs | 0.03× | 2970% |
| `list.count.100` | 483.85 µs | 46.06 µs | 0.10× | 1051% |
| `list.count.10k` | 437.08 µs | 15.21 µs | 0.03× | 2873% |
| `list.reverse_slice.100` | 169 ns | 288 ns | 1.70× | 59% |
| `list.reverse_slice.10k` | 13.78 µs | 13.55 µs | 0.98× | 102% |
| `list.reverse_slice.100k` | 250.71 µs | 143.39 µs | 0.57× | 175% |
| `list.reverse.100` | 177 ns | 231 ns | 1.30× | 77% |
| `list.reverse.10k` | 16.21 µs | 11.01 µs | 0.68× | 147% |
| `list.reverse.100k` | 373.27 µs | 143.10 µs | 0.38× | 261% |
| `list.sort_int.1` | 92 ns | 168 ns | 1.82× | 55% |
| `list.sort_int.100` | 2.92 µs | 5.85 µs | 2.01× | 50% |
| `list.sort_int.10k` | 911.52 µs | 705.89 µs | 0.77× | 129% |
| `list.sort_float.100` | 2.64 µs | 5.34 µs | 2.02× | 49% |
| `list.sort_float.10k` | 818.23 µs | 693.89 µs | 0.85× | 118% |
| `list.sort_str.100` | 4.49 µs | 9.45 µs | 2.10× | 48% |
| `list.sort_str.1k` | 74.96 µs | 96.84 µs | 1.29× | 77% |
| `list.sort_presorted.100` | 435 ns | 1.26 µs | 2.90× | 34% |
| `list.sort_presorted.10k` | 33.72 µs | 85.21 µs | 2.53× | 40% |
| `list.sort_revsorted.100` | 515 ns | 1.29 µs | 2.51× | 40% |
| `list.sort_revsorted.10k` | 43.61 µs | 87.68 µs | 2.01× | 50% |
| `list.sort_key_lambda.100` | 5.79 µs | 7.75 µs | 1.34× | 75% |
| `list.sort_key_lambda.1k` | 84.81 µs | 66.83 µs | 0.79× | 127% |
| `list.sort_key_tuple.100` | 6.00 µs | 8.88 µs | 1.48× | 68% |
| `list.sort_key_tuple.1k` | 77.26 µs | 69.99 µs | 0.91× | 110% |
| `list.sort_key_itemgetter.100` | 3.77 µs | 12.58 µs | 3.33× | 30% |
| `list.sort_key_itemgetter.1k` | 55.85 µs | 103.84 µs | 1.86× | 54% |
| `list.sort_inplace.100` | 2.74 µs | 5.20 µs | 1.90× | 53% |
| `list.sort_inplace.10k` | 853.14 µs | 647.48 µs | 0.76× | 132% |
| `list.min_max.100` | 1.04 ms | 248.06 µs | 0.24× | 419% |
| `list.min_max.10k` | 952.53 µs | 197.38 µs | 0.21× | 483% |
| `list.min_max.100k` | 995.04 µs | 189.34 µs | 0.19× | 526% |
| `list.map_lambda.100` | 3.46 µs | 4.80 µs | 1.38× | 72% |
| `list.map_lambda.10k` | 329.33 µs | 421.96 µs | 1.28× | 78% |
| `list.compr_call.100` | 2.93 µs | 3.73 µs | 1.27× | 79% |
| `list.compr_call.10k` | 311.04 µs | 336.49 µs | 1.08× | 92% |
| `list.filter.100` | 1.24 µs | 1.38 µs | 1.12× | 90% |
| `list.filter.10k` | 127.59 µs | 113.81 µs | 0.89× | 112% |
| `list.filter.100k` | 1.27 ms | 1.17 ms | 0.92× | 109% |
| `list.zip.100` | 1.80 µs | 2.44 µs | 1.36× | 74% |
| `list.zip.10k` | 369.53 µs | 550.51 µs | 1.49× | 67% |
| `list.enumerate.100` | 1.35 µs | 2.54 µs | 1.87× | 53% |
| `list.enumerate.10k` | 277.34 µs | 558.66 µs | 2.01× | 50% |
| `list.copy.100` | 150 ns | 154 ns | 1.03× | 97% |
| `list.copy.10k` | 14.27 µs | 4.70 µs | 0.33× | 304% |
| `list.copy.100k` | 330.13 µs | 72.49 µs | 0.22× | 455% |
| `list.mul.100` | 133 ns | 184 ns | 1.38× | 72% |
| `list.mul.10k` | 4.42 µs | 4.14 µs | 0.94× | 107% |
| `list.mul.100k` | 51.27 µs | 52.59 µs | 1.03× | 97% |
| `list.unpack10.100k` | 2.50 ms | 2.53 ms | 1.02× | 98% |
| `list.starargs10.100k` | 9.64 ms | 18.51 ms | 1.92× | 52% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.93 ms | 6.45 ms | 1.09× | 92% |
| `tuple.build.1` | 25 ns | 69 ns | 2.79× | 36% |
| `tuple.build.100` | 152 ns | 148 ns | 0.98× | 102% |
| `tuple.build.10k` | 13.83 µs | 31.62 µs | 2.29× | 44% |
| `tuple.unpack5.100k` | 2.05 ms | 1.94 ms | 0.94× | 106% |
| `tuple.index.100k` | 2.14 ms | 1.38 ms | 0.65× | 154% |
| `tuple.iter.100` | 1.20 µs | 221 ns | 0.18× | 541% |
| `tuple.iter.10k` | 112.96 µs | 17.09 µs | 0.15× | 661% |
| `tuple.iter.100k` | 1.67 ms | 173.16 µs | 0.10× | 963% |
| `tuple.sum.100` | 262 ns | 74 ns | 0.28× | 357% |
| `tuple.sum.10k` | 22.55 µs | 1.88 µs | 0.08× | 1203% |
| `tuple.sum.100k` | 266.76 µs | 17.52 µs | 0.07× | 1523% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.78 ms | 17.11 ms | 1.75× | 57% |
| `dict.build_int.1` | 88 ns | 166 ns | 1.89× | 53% |
| `dict.build_int.100` | 2.39 µs | 3.96 µs | 1.65× | 60% |
| `dict.build_int.10k` | 310.75 µs | 457.78 µs | 1.47× | 68% |
| `dict.build_int.100k` | 5.11 ms | 5.46 ms | 1.07× | 94% |
| `dict.build_str.1` | 46 ns | 159 ns | 3.46× | 29% |
| `dict.build_str.100` | 2.23 µs | 4.73 µs | 2.12× | 47% |
| `dict.build_str.10k` | 333.60 µs | 579.01 µs | 1.74× | 58% |
| `dict.build_str.100k` | 6.68 ms | 6.96 ms | 1.04× | 96% |
| `dict.get_int.1` | 3.24 ms | 2.69 ms | 0.83× | 120% |
| `dict.get_int.100` | 3.10 ms | 2.92 ms | 0.94× | 106% |
| `dict.get_int.10k` | 3.33 ms | 3.10 ms | 0.93× | 107% |
| `dict.get_str.1` | 2.97 ms | 2.52 ms | 0.85× | 118% |
| `dict.get_str.100` | 3.52 ms | 3.36 ms | 0.96× | 105% |
| `dict.get_str.10k` | 4.05 ms | 3.64 ms | 0.90× | 111% |
| `dict.in_miss.1` | 2.84 ms | 4.13 ms | 1.46× | 69% |
| `dict.in_miss.100` | 3.66 ms | 4.39 ms | 1.20× | 83% |
| `dict.in_miss.10k` | 5.35 ms | 4.85 ms | 0.91× | 110% |
| `dict.get_default.1` | 3.72 ms | 4.89 ms | 1.31× | 76% |
| `dict.get_default.100` | 4.51 ms | 5.07 ms | 1.12× | 89% |
| `dict.get_default.10k` | 5.62 ms | 5.38 ms | 0.96× | 105% |
| `dict.set_overwrite.1` | 2.92 ms | 2.33 ms | 0.80× | 125% |
| `dict.set_overwrite.100` | 27.79 µs | 32.21 µs | 1.16× | 86% |
| `dict.set_overwrite.10k` | 416 ns | 484 ns | 1.16× | 86% |
| `dict.del_add.1` | 164 ns | 428 ns | 2.62× | 38% |
| `dict.del_add.100` | 4.81 µs | 11.34 µs | 2.36× | 42% |
| `dict.del_add.10k` | 675.04 µs | 1.18 ms | 1.76× | 57% |
| `dict.iter_keys.1` | 42 ns | 47 ns | 1.13× | 89% |
| `dict.iter_keys.100` | 1.24 µs | 1.15 µs | 0.93× | 107% |
| `dict.iter_keys.10k` | 130.04 µs | 110.30 µs | 0.85× | 118% |
| `dict.iter_keys.100k` | 1.32 ms | 1.11 ms | 0.84× | 119% |
| `dict.iter_values.100` | 1.29 µs | 1.25 µs | 0.97× | 103% |
| `dict.iter_values.10k` | 127.45 µs | 117.52 µs | 0.92× | 108% |
| `dict.iter_values.100k` | 1.91 ms | 1.19 ms | 0.62× | 161% |
| `dict.iter_items.100` | 1.69 µs | 4.22 µs | 2.50× | 40% |
| `dict.iter_items.10k` | 171.65 µs | 407.80 µs | 2.38× | 42% |
| `dict.iter_items.100k` | 2.20 ms | 4.35 ms | 1.98× | 50% |
| `dict.items_list.1` | 8.45 ms | 13.44 ms | 1.59× | 63% |
| `dict.items_list.100` | 1.11 ms | 2.53 ms | 2.27× | 44% |
| `dict.items_list.10k` | 1.84 ms | 3.53 ms | 1.91× | 52% |
| `dict.keys_list.1` | 7.12 ms | 11.46 ms | 1.61× | 62% |
| `dict.keys_list.100` | 285.30 µs | 426.69 µs | 1.50× | 67% |
| `dict.keys_list.10k` | 212.82 µs | 318.17 µs | 1.50× | 67% |
| `dict.compr.1` | 81 ns | 148 ns | 1.82× | 55% |
| `dict.compr.100` | 2.68 µs | 3.29 µs | 1.23× | 81% |
| `dict.compr.10k` | 345.87 µs | 404.86 µs | 1.17× | 85% |
| `dict.zip.1` | 16.71 ms | 22.92 ms | 1.37× | 73% |
| `dict.zip.100` | 2.37 ms | 1.95 ms | 0.82× | 122% |
| `dict.zip.10k` | 3.30 ms | 2.26 ms | 0.68× | 146% |
| `dict.fromkeys.1` | 11.21 ms | 12.63 ms | 1.13× | 89% |
| `dict.fromkeys.100` | 1.99 ms | 1.05 ms | 0.53× | 190% |
| `dict.fromkeys.10k` | 3.25 ms | 1.52 ms | 0.47× | 215% |
| `dict.copy.1` | 53 ns | 95 ns | 1.78× | 56% |
| `dict.copy.100` | 267 ns | 260 ns | 0.97× | 103% |
| `dict.copy.10k` | 22.33 µs | 53.55 µs | 2.40× | 42% |
| `dict.copy.100k` | 1.23 ms | 481.25 µs | 0.39× | 255% |
| `dict.update.1` | 6.75 ms | 10.50 ms | 1.56× | 64% |
| `dict.update.100` | 259.03 µs | 264.20 µs | 1.02× | 98% |
| `dict.update.10k` | 391.97 µs | 545.65 µs | 1.39× | 72% |
| `dict.merge_bar.1` | 6.13 ms | 13.18 ms | 2.15× | 47% |
| `dict.merge_bar.100` | 1.77 ms | 1.81 ms | 1.02× | 98% |
| `dict.merge_bar.10k` | 3.83 ms | 2.71 ms | 0.71× | 141% |
| `dict.setdefault.100` | 4.36 µs | 9.42 µs | 2.16× | 46% |
| `dict.setdefault.1k` | 40.99 µs | 88.80 µs | 2.17× | 46% |
| `dict.pop.1` | 8.24 ms | 14.09 ms | 1.71× | 59% |
| `dict.pop.100` | 3.16 ms | 3.98 ms | 1.26× | 79% |
| `dict.pop.10k` | 3.72 ms | 4.22 ms | 1.13× | 88% |
| `dict.nested_access.100k` | 3.76 ms | 2.66 ms | 0.71× | 141% |
| `dict.wordcount.100` | 3.86 µs | 7.81 µs | 2.02× | 49% |
| `dict.wordcount.10k` | 326.69 µs | 617.81 µs | 1.89× | 53% |
| `dict.len.100k` | 1.82 ms | 2.26 ms | 1.25× | 80% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 9.03 ms | 18.81 ms | 2.08× | 48% |
| `set.build.1` | 105 ns | 241 ns | 2.29× | 44% |
| `set.build.100` | 2.16 µs | 4.35 µs | 2.01× | 50% |
| `set.build.10k` | 368.74 µs | 475.60 µs | 1.29× | 78% |
| `set.build.100k` | 4.20 ms | 5.60 ms | 1.33× | 75% |
| `set.from_list.100` | 943 ns | 1.38 µs | 1.47× | 68% |
| `set.from_list.10k` | 378.12 µs | 197.64 µs | 0.52× | 191% |
| `set.from_list.100k` | 3.08 ms | 2.22 ms | 0.72× | 139% |
| `set.in_int.1` | 3.37 ms | 3.81 ms | 1.13× | 88% |
| `set.in_int.100` | 3.25 ms | 3.99 ms | 1.23× | 81% |
| `set.in_int.10k` | 3.88 ms | 4.20 ms | 1.08× | 92% |
| `set.in_miss.1` | 2.99 ms | 3.50 ms | 1.17× | 85% |
| `set.in_miss.100` | 3.14 ms | 3.68 ms | 1.17× | 85% |
| `set.in_miss.10k` | 3.04 ms | 3.78 ms | 1.24× | 80% |
| `set.in_str.100` | 3.82 ms | 4.05 ms | 1.06× | 94% |
| `set.in_str.10k` | 4.08 ms | 4.29 ms | 1.05× | 95% |
| `set.discard_half.100` | 1.85 ms | 3.11 ms | 1.68× | 60% |
| `set.discard_half.10k` | 3.24 ms | 3.48 ms | 1.07× | 93% |
| `set.iter.100` | 1.29 µs | 893 ns | 0.69× | 144% |
| `set.iter.10k` | 137.15 µs | 84.04 µs | 0.61× | 163% |
| `set.iter.100k` | 1.81 ms | 851.95 µs | 0.47× | 212% |
| `set.union.1` | 6.04 ms | 15.90 ms | 2.63× | 38% |
| `set.union.100` | 1.33 ms | 2.69 ms | 2.03× | 49% |
| `set.union.10k` | 5.32 ms | 3.09 ms | 0.58× | 172% |
| `set.intersection.1` | 5.90 ms | 17.37 ms | 2.94× | 34% |
| `set.intersection.100` | 880.87 µs | 1.75 ms | 1.99× | 50% |
| `set.intersection.10k` | 2.27 ms | 1.77 ms | 0.78× | 128% |
| `set.difference.1` | 5.26 ms | 16.04 ms | 3.05× | 33% |
| `set.difference.100` | 727.74 µs | 1.82 ms | 2.50× | 40% |
| `set.difference.10k` | 2.27 ms | 1.79 ms | 0.79× | 127% |
| `set.compr.100` | 1.76 µs | 3.17 µs | 1.80× | 56% |
| `set.compr.10k` | 403.63 µs | 352.50 µs | 0.87× | 115% |
| `set.dedupe.100` | 895.34 µs | 1.35 ms | 1.51× | 66% |
| `set.dedupe.10k` | 1.87 ms | 1.73 ms | 0.92× | 108% |
| `set.list.100` | 370.39 µs | 178.43 µs | 0.48× | 208% |
| `set.list.10k` | 224.49 µs | 77.95 µs | 0.35× | 288% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.12 µs | 158 ns | 0.14× | 708% |
| `range.for.10k` | 130.23 µs | 9.07 µs | 0.07× | 1436% |
| `range.for.100k` | 1.86 ms | 90.17 µs | 0.05× | 2057% |
| `range.sum.100` | 383 ns | 98 ns | 0.25× | 392% |
| `range.sum.10k` | 60.58 µs | 204 ns | 0.00× | 29727% |
| `range.sum.100k` | 657.28 µs | 208 ns | 0.00× | 316760% |
| `range.index.100k` | 3.84 ms | 2.62 ms | 0.68× | 146% |
| `gen.func.100` | 1.49 µs | 3.68 µs | 2.47× | 41% |
| `gen.func.10k` | 179.44 µs | 271.55 µs | 1.51× | 66% |
| `gen.func.100k` | 1.84 ms | 2.69 ms | 1.46× | 68% |
| `gen.exp.100` | 2.12 µs | 3.50 µs | 1.65× | 61% |
| `gen.exp.10k` | 226.06 µs | 275.76 µs | 1.22× | 82% |
| `gen.exp.100k` | 3.77 ms | 3.23 ms | 0.85× | 117% |
| `gen.yield_from.100` | 1.60 µs | 5.09 µs | 3.18× | 31% |
| `gen.yield_from.10k` | 179.06 µs | 399.10 µs | 2.23× | 45% |
| `gen.yield_from.100k` | 1.86 ms | 3.94 ms | 2.11× | 47% |
| `gen.pipeline.100` | 2.64 µs | 4.70 µs | 1.78× | 56% |
| `gen.pipeline.10k` | 281.25 µs | 346.30 µs | 1.23× | 81% |
| `gen.pipeline.100k` | 2.84 ms | 3.43 ms | 1.21× | 83% |
| `gen.map_lambda.100` | 2.76 µs | 4.17 µs | 1.51× | 66% |
| `gen.map_lambda.10k` | 284.92 µs | 391.21 µs | 1.37× | 73% |
| `gen.map_lambda.100k` | 3.07 ms | 3.91 ms | 1.27× | 79% |
| `gen.filter_lambda.100` | 2.87 µs | 3.76 µs | 1.31× | 76% |
| `gen.filter_lambda.10k` | 266.66 µs | 352.43 µs | 1.32× | 76% |
| `gen.filter_lambda.100k` | 2.75 ms | 3.54 ms | 1.29× | 78% |
| `iter.next.100` | 1.99 µs | 2.46 µs | 1.23× | 81% |
| `iter.next.10k` | 241.18 µs | 235.34 µs | 0.98× | 102% |
| `iter.next.100k` | 2.83 ms | 2.36 ms | 0.83× | 120% |
| `iter.enumerate.100` | 2.07 µs | 4.71 µs | 2.28× | 44% |
| `iter.enumerate.10k` | 261.09 µs | 454.73 µs | 1.74× | 57% |
| `iter.enumerate.100k` | 3.26 ms | 4.54 ms | 1.39× | 72% |
| `iter.zip.100` | 2.03 µs | 5.36 µs | 2.65× | 38% |
| `iter.zip.10k` | 228.77 µs | 513.79 µs | 2.25× | 45% |
| `iter.zip.100k` | 3.24 ms | 5.07 ms | 1.56× | 64% |
| `iter.pairwise.100` | 2.75 µs | 7.59 µs | 2.76× | 36% |
| `iter.pairwise.10k` | 281.41 µs | 705.54 µs | 2.51× | 40% |
| `iter.pairwise.100k` | 3.95 ms | 7.60 ms | 1.92× | 52% |
| `itertools.chain.100` | 866 ns | 1.62 µs | 1.87× | 53% |
| `itertools.chain.10k` | 78.26 µs | 103.52 µs | 1.32× | 76% |
| `itertools.chain.100k` | 810.00 µs | 1.03 ms | 1.27× | 79% |
| `itertools.accumulate.100` | 1.04 µs | 1.08 µs | 1.04× | 96% |
| `itertools.accumulate.10k` | 111.22 µs | 91.18 µs | 0.82× | 122% |
| `itertools.islice_count.100` | 566 ns | 890 ns | 1.57× | 64% |
| `itertools.islice_count.10k` | 76.75 µs | 65.07 µs | 0.85× | 118% |
| `itertools.islice_count.100k` | 825.25 µs | 647.04 µs | 0.78× | 128% |
| `itertools.repeat.100` | 371 ns | 585 ns | 1.58× | 63% |
| `itertools.repeat.10k` | 24.24 µs | 41.98 µs | 1.73× | 58% |
| `itertools.repeat.100k` | 222.77 µs | 425.00 µs | 1.91× | 52% |
| `itertools.permutations.6` | 21.79 µs | 52.27 µs | 2.40× | 42% |
| `itertools.permutations.8` | 1.52 ms | 2.85 ms | 1.87× | 53% |
| `itertools.combinations.12` | 17.40 µs | 33.10 µs | 1.90× | 53% |
| `itertools.combinations.20` | 142.42 µs | 309.58 µs | 2.17× | 46% |
| `itertools.product.10` | 26.35 µs | 65.15 µs | 2.47× | 40% |
| `itertools.product.30` | 636.65 µs | 1.71 ms | 2.69× | 37% |
| `itertools.groupby.100` | 13.67 µs | 31.37 µs | 2.30× | 44% |
| `itertools.groupby.1k` | 144.47 µs | 296.21 µs | 2.05× | 49% |
| `iter.reversed.100` | 352 ns | 474 ns | 1.35× | 74% |
| `iter.reversed.10k` | 29.48 µs | 37.45 µs | 1.27× | 79% |
| `iter.reversed.100k` | 339.16 µs | 373.20 µs | 1.10× | 91% |
| `iter.starmap.100` | 3.16 µs | 4.49 µs | 1.42× | 71% |
| `iter.starmap.10k` | 334.88 µs | 428.08 µs | 1.28× | 78% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.13 ms | 3.17 ms | 1.48× | 67% |
| `call.args3.100k` | 4.42 ms | 4.36 ms | 0.99× | 101% |
| `call.kwargs.100k` | 5.46 ms | 6.11 ms | 1.12× | 89% |
| `call.default.100k` | 4.41 ms | 5.14 ms | 1.16× | 86% |
| `call.varargs.100k` | 5.02 ms | 7.21 ms | 1.44× | 70% |
| `call.varkw.100k` | 8.44 ms | 14.95 ms | 1.77× | 56% |
| `call.mixed.100k` | 9.30 ms | 18.09 ms | 1.95× | 51% |
| `call.lambda_inline.100k` | 6.89 ms | 6.00 ms | 0.87× | 115% |
| `call.lambda_precall.100k` | 3.43 ms | 2.89 ms | 0.84× | 119% |
| `call.closure.100k` | 3.63 ms | 3.09 ms | 0.85× | 118% |
| `call.closure2.100k` | 4.11 ms | 3.80 ms | 0.92× | 108% |
| `call.higher_order.100k` | 4.69 ms | 5.73 ms | 1.22× | 82% |
| `call.builtin_len.100k` | 1.74 ms | 2.52 ms | 1.45× | 69% |
| `call.builtin_isinstance.100k` | 2.38 ms | 3.92 ms | 1.65× | 61% |
| `call.from_list.100k` | 4.70 ms | 3.21 ms | 0.68× | 146% |
| `call.partial.100k` | 6.83 ms | 4.45 ms | 0.65× | 153% |
| `call.lru_cache_hit.100k` | 4.51 ms | 4.24 ms | 0.94× | 106% |
| `call.recursion_fib.20` | 443.72 µs | 544.61 µs | 1.23× | 81% |
| `call.recursion_fib.25` | 5.08 ms | 6.17 ms | 1.21× | 82% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.94 µs | 13.40 µs | 1.93× | 52% |
| `class.create.10k` | 953.34 µs | 1.77 ms | 1.86× | 54% |
| `class.attr_get.100k` | 2.02 ms | 2.74 ms | 1.36× | 74% |
| `class.attr_set.100k` | 1.06 ms | 1.75 ms | 1.65× | 61% |
| `class.getattr.100k` | 2.73 ms | 4.61 ms | 1.69× | 59% |
| `class.setattr.100k` | 3.06 ms | 4.16 ms | 1.36× | 73% |
| `class.method_noargs.100k` | 2.87 ms | 4.22 ms | 1.47× | 68% |
| `class.method_args.100k` | 3.61 ms | 3.81 ms | 1.06× | 95% |
| `class.method_other.100k` | 3.74 ms | 5.93 ms | 1.59× | 63% |
| `class.property_get.100k` | 2.36 ms | 4.11 ms | 1.74× | 58% |
| `class.property_set.100k` | 4.20 ms | 4.05 ms | 0.96× | 104% |
| `class.slots_create.100` | 6.36 µs | 11.14 µs | 1.75× | 57% |
| `class.slots_create.10k` | 639.82 µs | 1.08 ms | 1.69× | 59% |
| `class.slots_get.100k` | 1.61 ms | 1.85 ms | 1.15× | 87% |
| `class.inherit_create_call.100` | 11.94 µs | 21.67 µs | 1.81× | 55% |
| `class.inherit_create_call.10k` | 1.20 ms | 2.15 ms | 1.79× | 56% |
| `class.inherit_super_call.100k` | 6.32 ms | 11.54 ms | 1.83× | 55% |
| `class.dunder_add.100k` | 12.57 ms | 21.09 ms | 1.68× | 60% |
| `class.dunder_getitem.100k` | 3.46 ms | 4.26 ms | 1.23× | 81% |
| `class.dunder_len.100k` | 4.11 ms | 5.16 ms | 1.26× | 80% |
| `class.dunder_iter.10k` | 1.01 ms | 5.31 ms | 5.23× | 19% |
| `class.dunder_repr.10k` | 1.45 ms | 2.56 ms | 1.77× | 57% |
| `class.dunder_str.10k` | 1.41 ms | 2.68 ms | 1.90× | 53% |
| `class.dunder_eq.100k` | 6.35 ms | 11.12 ms | 1.75× | 57% |
| `class.dunder_call.100k` | 5.15 ms | 5.46 ms | 1.06× | 94% |
| `class.dunder_contains.100k` | 5.08 ms | 7.86 ms | 1.55× | 65% |
| `class.classmethod.100k` | 5.83 ms | 3.62 ms | 0.62× | 161% |
| `class.staticmethod.100k` | 4.42 ms | 3.71 ms | 0.84× | 119% |
| `class.isinstance.100k` | 2.69 ms | 4.14 ms | 1.54× | 65% |
| `class.dataclass_create.100` | 17.80 µs | 25.63 µs | 1.44× | 69% |
| `class.dataclass_create.10k` | 1.94 ms | 2.53 ms | 1.31× | 77% |
| `class.dataclass_get.100k` | 1.63 ms | 1.86 ms | 1.14× | 87% |
| `class.namedtuple_create.100` | 34.49 µs | 49.18 µs | 1.43× | 70% |
| `class.namedtuple_create.10k` | 2.82 ms | 4.90 ms | 1.74× | 58% |
| `class.namedtuple_get.100k` | 2.14 ms | 1.88 ms | 0.88× | 114% |
| `class.bind_and_call.100k` | 2.76 ms | 4.26 ms | 1.54× | 65% |
| `class.bound_method.100k` | 2.95 ms | 4.01 ms | 1.36× | 73% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.56 ms | 427.14 µs | 0.17× | 599% |
| `var.global_read.100k` | 1.38 ms | 459.74 µs | 0.33× | 301% |
| `var.global_write.100k` | 1.94 ms | 1.40 ms | 0.72× | 139% |
| `var.module_attr.100k` | 2.24 ms | 3.47 ms | 1.55× | 64% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.96 ms | 1.29 ms | 0.66× | 151% |
| `flow.for_pass.100k` | 592.34 µs | 93.22 µs | 0.16× | 635% |
| `flow.if_elif8.100k` | 3.77 ms | 1.20 ms | 0.32× | 316% |
| `flow.ternary.100k` | 2.03 ms | 548.35 µs | 0.27× | 369% |
| `flow.short_circuit.100k` | 2.14 ms | 462.94 µs | 0.22× | 462% |
| `flow.chained_cmp.100k` | 2.42 ms | 2.95 ms | 1.22× | 82% |
| `flow.break_continue.100k` | 2.03 ms | 1.74 ms | 0.85× | 117% |
| `flow.nested_loop.100x1k` | 1.11 ms | 94.85 µs | 0.09× | 1169% |
| `exc.try_no_exc.100k` | 1.40 ms | 1.47 ms | 1.05× | 95% |
| `exc.try_finally.100k` | 1.41 ms | 1.43 ms | 1.01× | 99% |
| `exc.try_else.100k` | 1.52 ms | 1.71 ms | 1.13× | 89% |
| `exc.raise_valueerror.10k` | 980.78 µs | 4.23 ms | 4.31× | 23% |
| `exc.zero_division.10k` | 1.15 ms | 2.33 ms | 2.03× | 49% |
| `exc.keyerror.10k` | 995.95 µs | 3.59 ms | 3.60× | 28% |
| `exc.indexerror.10k` | 1.03 ms | 2.32 ms | 2.26× | 44% |
| `exc.typeerror.10k` | 2.17 ms | 4.25 ms | 1.96× | 51% |
| `exc.raise_custom.10k` | 1.23 ms | 4.22 ms | 3.43× | 29% |
| `exc.exc_args.10k` | 1.02 ms | 4.85 ms | 4.74× | 21% |
| `exc.with_class.100k` | 4.88 ms | 9.17 ms | 1.88× | 53% |
| `exc.with_contextmanager.10k` | 5.46 ms | 10.82 ms | 1.98× | 50% |
| `exc.assert.100k` | 1.07 ms | 1.29 ms | 1.21× | 83% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.73 µs | 3.81 µs | 1.39× | 72% |
| `deque.push_popleft.10k` | 282.02 µs | 366.88 µs | 1.30× | 77% |
| `deque.push_popleft.100k` | 3.52 ms | 3.66 ms | 1.04× | 96% |
| `deque.append.100` | 1.48 µs | 3.18 µs | 2.14× | 47% |
| `deque.append.10k` | 180.81 µs | 281.06 µs | 1.55× | 64% |
| `deque.append.100k` | 2.16 ms | 2.64 ms | 1.22× | 82% |
| `defaultdict.group.100` | 4.90 µs | 9.81 µs | 2.00× | 50% |
| `defaultdict.group.10k` | 368.18 µs | 484.40 µs | 1.32× | 76% |
| `counter.count.100` | 3.13 µs | 4.38 µs | 1.40× | 72% |
| `counter.count.10k` | 216.09 µs | 237.27 µs | 1.10× | 91% |
| `counter.most_common.100` | 6.76 µs | 4.98 µs | 0.74× | 136% |
| `counter.most_common.10k` | 223.63 µs | 240.68 µs | 1.08× | 93% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 12.34 µs | 8.22 µs | 0.67× | 150% |
| `heapq.push_pop.1k` | 160.31 µs | 134.10 µs | 0.84× | 120% |
| `heapq.push_pop.10k` | 1.99 ms | 1.69 ms | 0.85× | 118% |
| `heapq.heapify.100` | 1.10 µs | 889 ns | 0.81× | 124% |
| `heapq.heapify.1k` | 11.89 µs | 7.16 µs | 0.60× | 166% |
| `heapq.heapify.10k` | 203.70 µs | 134.60 µs | 0.66× | 151% |
| `heapq.nlargest10.100` | 4.07 µs | 13.52 µs | 3.32× | 30% |
| `heapq.nlargest10.1k` | 14.35 µs | 33.10 µs | 2.31× | 43% |
| `heapq.nlargest10.10k` | 103.17 µs | 170.76 µs | 1.66× | 60% |
| `bisect.insort.100` | 5.21 µs | 6.93 µs | 1.33× | 75% |
| `bisect.insort.1k` | 150.53 µs | 140.16 µs | 0.93× | 107% |
| `bisect.insort.10k` | 6.38 ms | 4.80 ms | 0.75× | 133% |
| `bisect.bisect_left.1k` | 1.26 ms | 807.70 µs | 0.64× | 156% |
| `bisect.bisect_left.10k` | 1.63 ms | 1.05 ms | 0.65× | 155% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.41 µs | 1.32 µs | 0.94× | 107% |
| `array.build_int.10k` | 123.71 µs | 103.73 µs | 0.84× | 119% |
| `array.build_int.100k` | 1.28 ms | 957.84 µs | 0.75× | 134% |
| `array.build_float.100` | 1.35 µs | 1.15 µs | 0.85× | 118% |
| `array.build_float.10k` | 116.47 µs | 86.63 µs | 0.74× | 134% |
| `array.build_float.100k` | 1.23 ms | 822.18 µs | 0.67× | 149% |
| `array.iter.100` | 2.56 µs | 3.40 µs | 1.33× | 75% |
| `array.iter.10k` | 246.91 µs | 305.92 µs | 1.24× | 81% |
| `array.iter.100k` | 3.07 ms | 3.20 ms | 1.04× | 96% |
| `array.index.100k` | 2.64 ms | 2.48 ms | 0.94× | 106% |
| `array.store.100` | 2.58 µs | 2.84 µs | 1.10× | 91% |
| `array.store.10k` | 250.04 µs | 261.17 µs | 1.04× | 96% |
| `array.store.100k` | 2.89 ms | 2.52 ms | 0.87× | 115% |
| `struct.pack.100k` | 7.28 ms | 24.83 ms | 3.41× | 29% |
| `struct.unpack.100k` | 4.89 ms | 15.60 ms | 3.19× | 31% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 12.72 ms | 15.00 ms | 1.18× | 85% |
| `datetime.strptime.1k` | 3.29 ms | 5.23 ms | 1.59× | 63% |
| `datetime.add_timedelta.100k` | 5.30 ms | 8.03 ms | 1.52× | 66% |
| `datetime.diff.100k` | 4.95 ms | 7.30 ms | 1.48× | 68% |
| `datetime.fromisoformat.10k` | 788.76 µs | 858.85 µs | 1.09× | 92% |
| `datetime.isoformat.100k` | 33.49 ms | 28.68 ms | 0.86× | 117% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 1.05 ms | 1.16 ms | 1.10× | 91% |
| `decimal.mul.10k` | 1.11 ms | 1.23 ms | 1.11× | 90% |
| `decimal.div.10k` | 1.33 ms | 4.67 ms | 3.50× | 29% |
| `fraction.add.1k` | 314.02 µs | 768.97 µs | 2.45× | 41% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 984 ns | 4.55 µs | 4.62× | 22% |
| `hashlib.sha256.100k` | 51.04 µs | 262.43 µs | 5.14× | 19% |
| `hashlib.md5.1k` | 1.47 µs | 3.73 µs | 2.53× | 40% |
| `hashlib.md5.100k` | 122.99 µs | 197.34 µs | 1.60× | 62% |
| `hashlib.sha1.1k` | 924 ns | 3.80 µs | 4.12× | 24% |
| `hashlib.sha1.100k` | 44.09 µs | 195.37 µs | 4.43× | 23% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 580 ns | 639 ns | 1.10× | 91% |
| `base64.encode.100k` | 35.01 µs | 18.16 µs | 0.52× | 193% |
| `base64.decode.1k` | 798 ns | 672 ns | 0.84× | 119% |
| `base64.decode.100k` | 41.41 µs | 17.32 µs | 0.42× | 239% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 6.73 µs | 5.07 µs | 0.75× | 133% |
| `zlib.compress.100k` | 92.83 µs | 133.26 µs | 1.44× | 70% |
| `zlib.decompress.1k` | 805 ns | 2.36 µs | 2.93× | 34% |
| `zlib.decompress.100k` | 22.26 µs | 56.17 µs | 2.52× | 40% |
| `zlib.crc32.1k` | 170 ns | 143 ns | 0.84× | 119% |
| `zlib.crc32.100k` | 6.55 µs | 2.95 µs | 0.45× | 222% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 4.38 ms | 5.28 ms | 1.21× | 83% |
| `random.randint.100k` | 12.70 ms | 5.83 ms | 0.46× | 218% |
| `random.shuffle.1k` | 10.22 ms | 316.30 µs | 0.03× | 3231% |
| `random.shuffle.10k` | 102.38 ms | 3.13 ms | 0.03× | 3268% |
| `random.choice.10k` | 1.44 ms | 518.35 µs | 0.36× | 279% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.16 ms | 61.25 µs | 0.03× | 3534% |
| `statistics.mean.100k` | 223.61 ms | 5.92 ms | 0.03× | 3776% |
| `statistics.median.1k` | 373.36 µs | 551.52 µs | 1.48× | 68% |
| `statistics.median.100k` | 117.40 ms | 101.88 ms | 0.87× | 115% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 25.17 µs | 57.12 µs | 2.27× | 44% |
| `csv.writerows.10k` | 2.65 ms | 6.68 ms | 2.52× | 40% |
| `csv.reader.100` | 16.77 µs | 39.02 µs | 2.33× | 43% |
| `csv.reader.10k` | 1.77 ms | 4.33 ms | 2.44× | 41% |
| `copy.copy_list.100` | 215 ns | 545 ns | 2.53× | 40% |
| `copy.copy_list.10k` | 15.91 µs | 9.33 µs | 0.59× | 170% |
| `copy.copy_list.100k` | 297.16 µs | 112.34 µs | 0.38× | 265% |
| `copy.deepcopy_list.100` | 145.03 µs | 225.97 µs | 1.56× | 64% |
| `copy.deepcopy_list.10k` | 16.57 ms | 24.41 ms | 1.47× | 68% |
| `copy.deepcopy_records.100` | 135.25 µs | 222.49 µs | 1.65× | 61% |
| `copy.deepcopy_records.10k` | 14.71 ms | 35.39 ms | 2.41× | 42% |
| `io.stringio_write.100` | 3.76 µs | 9.30 µs | 2.47× | 40% |
| `io.stringio_write.10k` | 635.51 µs | 949.46 µs | 1.49× | 67% |
| `io.bytesio_write.100` | 4.17 µs | 4.52 µs | 1.08× | 92% |
| `io.bytesio_write.10k` | 276.23 µs | 452.96 µs | 1.64× | 61% |
| `io.stringio_iter.100` | 12.13 µs | 11.90 µs | 0.98× | 102% |
| `io.stringio_iter.1k` | 123.19 µs | 118.10 µs | 0.96× | 104% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 4.17 µs | 2.81 µs | 0.68× | 148% |
| `json.dumps_ints.10k` | 216.54 µs | 164.83 µs | 0.76× | 131% |
| `json.dumps_ints.100k` | 2.66 ms | 1.76 ms | 0.66× | 151% |
| `json.loads_ints.100` | 4.46 µs | 2.28 µs | 0.51× | 195% |
| `json.loads_ints.10k` | 422.87 µs | 168.73 µs | 0.40× | 251% |
| `json.loads_ints.100k` | 4.67 ms | 1.75 ms | 0.38× | 266% |
| `json.dumps_floats.10k` | 3.03 ms | 486.94 µs | 0.16× | 622% |
| `json.dumps_floats.100k` | 33.94 ms | 4.80 ms | 0.14× | 708% |
| `json.loads_floats.10k` | 1.95 ms | 266.89 µs | 0.14× | 731% |
| `json.loads_floats.100k` | 18.91 ms | 2.81 ms | 0.15× | 673% |
| `json.dumps_strs.100` | 3.89 µs | 3.27 µs | 0.84× | 119% |
| `json.dumps_strs.10k` | 214.79 µs | 200.78 µs | 0.93× | 107% |
| `json.loads_strs.100` | 3.64 µs | 3.81 µs | 1.05× | 96% |
| `json.loads_strs.10k` | 249.89 µs | 409.40 µs | 1.64× | 61% |
| `json.dumps_records.100` | 52.20 µs | 28.88 µs | 0.55× | 181% |
| `json.dumps_records.10k` | 5.63 ms | 3.10 ms | 0.55× | 182% |
| `json.loads_records.100` | 56.56 µs | 57.47 µs | 1.02× | 98% |
| `json.loads_records.10k` | 6.62 ms | 5.03 ms | 0.76× | 132% |
| `json.dumps_dict.100` | 6.62 µs | 4.13 µs | 0.62× | 160% |
| `json.dumps_dict.10k` | 468.38 µs | 292.26 µs | 0.62× | 160% |
| `json.dumps_dict.100k` | 5.99 ms | 3.11 ms | 0.52× | 192% |
| `json.loads_dict.100` | 10.92 µs | 7.62 µs | 0.70× | 143% |
| `json.loads_dict.10k` | 1.36 ms | 770.11 µs | 0.57× | 177% |
| `json.loads_dict.100k` | 20.72 ms | 8.62 ms | 0.42× | 240% |
| `json.dumps_cjk_text.1k` | 4.26 µs | 4.70 µs | 1.10× | 91% |
| `json.dumps_cjk_text.10k` | 34.10 µs | 38.81 µs | 1.14× | 88% |
| `json.loads_cjk_text.1k` | 9.68 µs | 3.02 µs | 0.31× | 320% |
| `json.loads_cjk_text.10k` | 199.89 µs | 24.97 µs | 0.12× | 800% |
| `json.dumps_ascii_text.1k` | 2.07 µs | 1.83 µs | 0.88× | 113% |
| `json.dumps_ascii_text.100k` | 134.15 µs | 71.91 µs | 0.54× | 187% |
| `json.loads_ascii_text.1k` | 1.33 µs | 799 ns | 0.60× | 166% |
| `json.loads_ascii_text.100k` | 62.99 µs | 35.83 µs | 0.57× | 176% |
| `json.dumps_indent_records.100` | 54.70 µs | 42.97 µs | 0.79× | 127% |
| `json.dumps_indent_records.10k` | 6.11 ms | 4.66 ms | 0.76× | 131% |
| `json.dumps_sortkeys_dict.10k` | 1.19 ms | 1.58 ms | 1.33× | 75% |
| `json.roundtrip_records.100` | 103.93 µs | 73.06 µs | 0.70× | 142% |
| `json.roundtrip_records.10k` | 13.56 ms | 8.28 ms | 0.61× | 164% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 102.18 µs | 80.30 µs | 0.79× | 127% |
| `ser.dumps_ints.100k` | 1.18 ms | 798.83 µs | 0.68× | 148% |
| `ser.loads_ints.10k` | 117.36 µs | 69.16 µs | 0.59× | 170% |
| `ser.loads_ints.100k` | 1.83 ms | 723.64 µs | 0.40× | 252% |
| `ser.dumps_floats.100k` | 1.77 ms | 570.10 µs | 0.32× | 310% |
| `ser.loads_floats.100k` | 3.21 ms | 570.69 µs | 0.18× | 563% |
| `ser.dumps_strs.10k` | 463.44 µs | 128.82 µs | 0.28× | 360% |
| `ser.loads_strs.10k` | 258.20 µs | 279.03 µs | 1.08× | 93% |
| `ser.dumps_dict.10k` | 640.60 µs | 221.81 µs | 0.35× | 289% |
| `ser.dumps_dict.100k` | 9.62 ms | 2.37 ms | 0.25× | 407% |
| `ser.loads_dict.10k` | 773.04 µs | 603.16 µs | 0.78× | 128% |
| `ser.loads_dict.100k` | 12.33 ms | 6.77 ms | 0.55× | 182% |
| `ser.dumps_bytes.65k` | 1.77 µs | 9.82 µs | 5.55× | 18% |
| `ser.dumps_bytes.1M` | 243.91 µs | 69.59 µs | 0.29× | 350% |
| `ser.loads_bytes.65k` | 1.77 µs | 9.92 µs | 5.61× | 18% |
| `ser.loads_bytes.1M` | 39.36 µs | 71.88 µs | 1.83× | 55% |
| `ser.dumps_records.1k` | 294.57 µs | 179.18 µs | 0.61× | 164% |
| `ser.dumps_records.10k` | 3.65 ms | 1.97 ms | 0.54× | 185% |
| `ser.loads_records.1k` | 278.67 µs | 423.20 µs | 1.52× | 66% |
| `ser.loads_records.10k` | 4.28 ms | 3.88 ms | 0.91× | 110% |
| `ser.dumps_tuple.100k` | 997.40 µs | 802.85 µs | 0.80× | 124% |
| `ser.loads_tuple.100k` | 1.99 ms | 808.87 µs | 0.41× | 246% |
| `ser.dumps_bigints.1k` | 37.17 µs | 32.00 µs | 0.86× | 116% |
| `ser.loads_bigints.1k` | 30.06 µs | 40.21 µs | 1.34× | 75% |
| `ser.dumps_smalllists.10k` | 833.52 µs | 493.62 µs | 0.59× | 169% |
| `ser.loads_smalllists.10k` | 1.22 ms | 821.91 µs | 0.67× | 148% |
| `ser.dumps_instances.1k` | 508.97 µs | 180.32 µs | 0.35× | 282% |
| `ser.dumps_instances.10k` | 6.75 ms | 1.84 ms | 0.27× | 367% |
| `ser.loads_instances.1k` | 160.57 µs | 293.95 µs | 1.83× | 55% |
| `ser.loads_instances.10k` | 3.02 ms | 3.17 ms | 1.05× | 95% |
| `ser.dumps_small` | 724 ns | 469 ns | 0.65× | 154% |
| `ser.loads_small` | 633 ns | 644 ns | 1.02× | 98% |
| `ser.dumps_deep200` | 6.79 µs | 3.76 µs | 0.55× | 180% |
| `ser.loads_deep200` | 11.45 µs | 7.75 µs | 0.68× | 148% |
| `ser.roundtrip_records.1k` | 647.25 µs | 575.92 µs | 0.89× | 112% |
| `ser.roundtrip_records.10k` | 8.62 ms | 6.00 ms | 0.70× | 144% |
| `ser.roundtrip_bytes.1M` | 549.44 µs | 155.73 µs | 0.28× | 353% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 307.55 µs | 369.53 µs | 1.20× | 83% |
| `file.write_text.10k` | 1.39 ms | 1.83 ms | 1.32× | 76% |
| `file.read_text.1k` | 55.23 µs | 92.35 µs | 1.67× | 60% |
| `file.read_text.10k` | 727.50 µs | 532.92 µs | 0.73× | 137% |
| `file.readlines.1k` | 166.94 µs | 170.38 µs | 1.02× | 98% |
| `file.readlines.10k` | 1.61 ms | 1.22 ms | 0.76× | 131% |
| `file.write_bin.1k` | 227.32 µs | 194.90 µs | 0.86× | 117% |
| `file.write_bin.10k` | 518.38 µs | 467.88 µs | 0.90× | 111% |
| `file.read_bin.1k` | 49.84 µs | 50.70 µs | 1.02× | 98% |
| `file.read_bin.10k` | 94.92 µs | 158.12 µs | 1.67× | 60% |
| `file.iter_lines.1k` | 178.66 µs | 163.22 µs | 0.91× | 109% |
| `file.iter_lines.10k` | 1.73 ms | 1.20 ms | 0.69× | 145% |
| `file.print_to_file.1k` | 776.20 µs | 717.12 µs | 0.92× | 108% |
| `file.print_to_file.10k` | 6.65 ms | 5.45 ms | 0.82× | 122% |

### 4.28 functools（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `functools.reduce.100` | 1.38 µs | 2.72 µs | 1.97× | 51% |
| `functools.reduce.10k` | 142.56 µs | 269.14 µs | 1.89× | 53% |
| `functools.reduce.100k` | 1.67 ms | 2.67 ms | 1.60× | 62% |
| `functools.cmp_to_key.100` | 31.05 µs | 153.61 µs | 4.95× | 20% |
| `functools.cmp_to_key.1k` | 476.74 µs | 2.24 ms | 4.70× | 21% |

### 4.29 operator（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `operator.add.10k` | 324.59 µs | 283.20 µs | 0.87× | 115% |
| `operator.add.100k` | 3.84 ms | 2.82 ms | 0.73× | 136% |
| `operator.itemgetter.10k` | 622.22 µs | 1.18 ms | 1.89× | 53% |
| `operator.itemgetter.100k` | 5.91 ms | 11.82 ms | 2.00× | 50% |

### 4.30 string（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `string.template.1k` | 886.32 µs | 793.53 µs | 0.90× | 112% |
| `string.template.10k` | 9.04 ms | 8.10 ms | 0.90× | 111% |
| `string.capwords.10k` | 3.80 ms | 10.85 ms | 2.85× | 35% |
| `string.capwords.100k` | 39.77 ms | 107.57 ms | 2.70× | 37% |

### 4.31 textwrap（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 111.83 µs | 182.17 µs | 1.63× | 61% |
| `textwrap.wrap.10k` | 1.12 ms | 1.82 ms | 1.62× | 62% |
| `textwrap.fill.1k` | 122.06 µs | 181.03 µs | 1.48× | 67% |
| `textwrap.fill.10k` | 1.16 ms | 1.84 ms | 1.58× | 63% |

### 4.32 difflib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `difflib.ratio.200` | 40.36 µs | 76.04 µs | 1.88× | 53% |
| `difflib.ratio.2k` | 328.19 µs | 616.94 µs | 1.88× | 53% |

### 4.33 urllib.parse（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 16.96 ms | 44.58 ms | 2.63× | 38% |
| `urllib.parse.urlparse.100k` | 175.92 ms | 453.51 ms | 2.58× | 39% |
| `urllib.parse.urlencode.10k` | 36.34 ms | 83.87 ms | 2.31× | 43% |
| `urllib.parse.urlencode.100k` | 354.72 ms | 845.13 ms | 2.38× | 42% |
| `urllib.parse.quote.10k` | 31.16 ms | 51.79 ms | 1.66× | 60% |
| `urllib.parse.quote.100k` | 321.63 ms | 527.14 ms | 1.64× | 61% |
| `urllib.parse.parse_qs.10k` | 34.16 ms | 70.04 ms | 2.05× | 49% |
| `urllib.parse.parse_qs.100k` | 356.71 ms | 709.00 ms | 1.99× | 50% |

### 4.34 ipaddress（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 18.59 ms | 34.26 ms | 1.84× | 54% |
| `ipaddress.parse.100k` | 192.77 ms | 354.38 ms | 1.84× | 54% |
| `ipaddress.contains.10k` | 1.08 ms | 1.19 ms | 1.11× | 90% |
| `ipaddress.contains.100k` | 10.47 ms | 12.02 ms | 1.15× | 87% |

### 4.35 fnmatch（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 2.50 ms | 2.44 ms | 0.98× | 102% |
| `fnmatch.fnmatchcase.100k` | 26.08 ms | 24.90 ms | 0.95× | 105% |

### 4.36 shlex（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `shlex.split.10k` | 90.30 ms | 160.87 ms | 1.78× | 56% |
| `shlex.split.100k` | 951.22 ms | 1626.79 ms | 1.71× | 58% |

### 4.37 configparser（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `configparser.read_string.100` | 6.48 ms | 1.25 ms | 0.19× | 519% |
| `configparser.read_string.1k` | 64.75 ms | 12.50 ms | 0.19× | 518% |
| `configparser.get.10k` | 52.64 ms | 50.67 ms | 0.96× | 104% |
| `configparser.get.100k` | 581.77 ms | 506.78 ms | 0.87× | 115% |

### 4.38 tomllib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tomllib.loads.100` | 4.33 ms | 7.01 ms | 1.62× | 62% |
| `tomllib.loads.1k` | 44.53 ms | 69.24 ms | 1.56× | 64% |

### 4.39 hmac（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hmac.sha256.1k` | 2.66 µs | 4.90 µs | 1.84× | 54% |
| `hmac.sha256.100k` | 52.36 µs | 263.78 µs | 5.04× | 20% |

### 4.40 binascii（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 643 ns | 1.03 µs | 1.61× | 62% |
| `binascii.hexlify.100k` | 50.95 µs | 64.15 µs | 1.26× | 79% |
| `binascii.unhexlify.1k` | 1.13 µs | 1.38 µs | 1.22× | 82% |
| `binascii.unhexlify.100k` | 99.82 µs | 90.08 µs | 0.90× | 111% |
| `binascii.a2b_base64.1k` | 591 ns | 872 ns | 1.48× | 68% |
| `binascii.a2b_base64.100k` | 38.48 µs | 28.03 µs | 0.73× | 137% |

### 4.41 uuid（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 1.65 ms | 4.41 ms | 2.68× | 37% |
| `uuid.uuid5.10k` | 17.37 ms | 43.68 ms | 2.51× | 40% |
| `uuid.parse.10k` | 8.76 ms | 16.41 ms | 1.87× | 53% |
| `uuid.parse.100k` | 85.23 ms | 164.13 ms | 1.93× | 52% |

### 4.42 gzip（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `gzip.compress.1k` | 6.65 µs | 6.06 µs | 0.91× | 110% |
| `gzip.compress.100k` | 98.68 µs | 112.73 µs | 1.14× | 88% |
| `gzip.decompress.1k` | 1.83 µs | 2.56 µs | 1.40× | 71% |
| `gzip.decompress.100k` | 28.55 µs | 60.98 µs | 2.14× | 47% |

### 4.43 pathlib/posixpath（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 25.07 ms | 25.14 ms | 1.00× | 100% |
| `pathlib.pure_ops.100k` | 262.36 ms | 254.90 ms | 0.97× | 103% |
| `posixpath.normpath.10k` | 5.81 ms | 13.44 ms | 2.31× | 43% |
| `posixpath.normpath.100k` | 59.01 ms | 133.44 ms | 2.26× | 44% |

### 4.44 pprint（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pprint.pformat.100` | 792.93 µs | 1.47 ms | 1.86× | 54% |
| `pprint.pformat.1k` | 8.19 ms | 14.53 ms | 1.77× | 56% |

### 4.45 colorsys（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 5.06 ms | 6.60 ms | 1.30× | 77% |
| `colorsys.hsv_rgb.100k` | 47.36 ms | 65.96 ms | 1.39× | 72% |

### 4.46 quopri（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `quopri.encode.1k` | 5.36 µs | 6.04 µs | 1.13× | 89% |
| `quopri.encode.100k` | 431.96 µs | 531.82 µs | 1.23× | 81% |
| `quopri.decode.1k` | 755 ns | 1.73 µs | 2.29× | 44% |
| `quopri.decode.100k` | 51.94 µs | 116.89 µs | 2.25× | 44% |

### 4.47 email（3 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `email.parseaddr.10k` | 67.75 ms | 25.05 ms | 0.37× | 270% |
| `email.parseaddr.100k` | 752.49 ms | 252.48 ms | 0.34× | 298% |
| `email.parser.1k` | 10.28 ms | 27.47 ms | 2.67× | 37% |

### 4.48 html（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `html.escape.10k` | 24.77 ms | 44.85 ms | 1.81× | 55% |
| `html.escape.100k` | 253.62 ms | 444.15 ms | 1.75× | 57% |

### 4.49 math（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `math.gcd.10k` | 713.04 µs | 833.04 µs | 1.17× | 86% |
| `math.gcd.100k` | 7.21 ms | 8.29 ms | 1.15× | 87% |
| `math.isqrt.10k` | 403.82 µs | 528.61 µs | 1.31× | 76% |
| `math.isqrt.100k` | 4.59 ms | 5.38 ms | 1.17× | 85% |
| `math.factorial.10k` | 2.91 ms | 3.73 ms | 1.28× | 78% |
| `math.factorial.100k` | 31.54 ms | 37.09 ms | 1.18× | 85% |
| `math.comb.10k` | 674.39 µs | 955.03 µs | 1.42× | 71% |
| `math.comb.100k` | 8.01 ms | 9.55 ms | 1.19× | 84% |

### 4.50 sqlite3（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 112.48 µs | 297.67 µs | 2.65× | 38% |
| `sqlite3.memory_crud.1k` | 1.40 ms | 2.40 ms | 1.72× | 58% |

### 4.51 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.64 ms | 3.20 ms | 1.21× | 82% |
| `utf8.cjk_len.100k` | 2.95 ms | 2.27 ms | 0.77× | 130% |
| `utf8.cjk_index10k.10k` | 5.33 ms | 5.65 ms | 1.06× | 94% |
| `utf8.cjk_index_neg.10k` | 5.68 ms | 6.00 ms | 1.06× | 95% |
| `utf8.cjk_step.10k` | 80.96 µs | 232.34 µs | 2.87× | 35% |
| `utf8.cjk_reverse.10k` | 492.88 µs | 1.15 ms | 2.33× | 43% |
| `utf8.cjk_rfind.100k` | 1.46 ms | 875.93 µs | 0.60× | 167% |
| `utf8.cjk_in.10k` | 3.08 ms | 4.00 ms | 1.30× | 77% |
| `utf8.cjk_count.100k` | 2.37 ms | 3.01 ms | 1.27× | 79% |
| `utf8.cjk_replace.10k` | 91.01 µs | 539.09 µs | 5.92× | 17% |
| `utf8.cjk_split.100k` | 54.51 ms | 60.24 ms | 1.11× | 90% |
| `utf8.cjk_join.10k` | 11.17 ms | 5.78 ms | 0.52× | 193% |
| `utf8.cjk_upper.10k` | 28.92 ms | 31.46 ms | 1.09× | 92% |
| `utf8.cjk_lower.10k` | 25.54 ms | 13.37 ms | 0.52× | 191% |
| `utf8.cjk_startswith.100k` | 2.48 ms | 3.90 ms | 1.57× | 64% |
| `utf8.cjk_iter_ord.10k` | 26.25 ms | 8.90 ms | 0.34× | 295% |
| `utf8.cjk_cmp.10k` | 4.54 ms | 6.45 ms | 1.42× | 70% |
| `utf8.cjk_hash.100k` | 3.74 ms | 3.62 ms | 0.97× | 103% |
| `utf8.cjk_index.100k` | 4.13 ms | 5.38 ms | 1.30× | 77% |
| `utf8.cjk_slice.1k` | 114 ns | 441 ns | 3.85× | 26% |
| `utf8.cjk_slice.10k` | 416 ns | 2.38 µs | 5.72× | 17% |
| `utf8.cjk_iter.10k` | 206.67 µs | 505.01 µs | 2.44× | 41% |
| `utf8.cjk_iter.100k` | 1.99 ms | 5.12 ms | 2.57× | 39% |
| `utf8.cjk_find.10k` | 380 ns | 255 ns | 0.67× | 149% |
| `utf8.cjk_find.100k` | 363 ns | 250 ns | 0.69× | 145% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`D:\RSocket\PyOnLua\build/tmp/compare_2026-12-25_round2.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.12 ms | 2.09 ms | 0.99× |
| `thread.spawn_join.10` | 4.89 ms | 4.96 ms | 1.01× |
| `thread.spawn_join.100` | 59.78 ms | 62.51 ms | 1.05× |
| `thread.spawn_join_seq.1` | 2.18 ms | 2.03 ms | 0.93× |
| `thread.spawn_join_seq.10` | 21.84 ms | 20.71 ms | 0.95× |
| `thread.spawn_join_seq.100` | 218.50 ms | 207.21 ms | 0.95× |
| `thread.spawn_join_args.1` | 2.13 ms | 2.06 ms | 0.97× |
| `thread.spawn_join_args.10` | 5.02 ms | 5.13 ms | 1.02× |
| `thread.spawn_join_args.100` | 60.85 ms | 61.46 ms | 1.01× |
| `thread.cpu_parallel.1` | 2.77 ms | 2.51 ms | 0.91× |
| `thread.cpu_parallel.2` | 3.28 ms | 3.21 ms | 0.98× |
| `thread.cpu_parallel.4` | 4.32 ms | 4.30 ms | 0.99× |
| `thread.cpu_parallel.8` | 5.78 ms | 5.62 ms | 0.97× |
| `thread.cpu_pool.1` | 675.98 µs | 616.18 µs | 0.91× |
| `thread.cpu_pool.2` | 886.71 µs | 867.08 µs | 0.98× |
| `thread.cpu_pool.4` | 1.22 ms | 1.16 ms | 0.95× |
| `thread.cpu_pool.8` | 1.43 ms | 1.36 ms | 0.95× |
| `thread.channel_copy.int.1000msgs` | 869.43 µs | 826.95 µs | 0.95× |
| `thread.channel_copy.str1k.100msgs` | 170.28 µs | 159.62 µs | 0.94× |
| `thread.channel_copy.bytes64k.20msgs` | 366.73 µs | 270.79 µs | 0.74× |
| `thread.channel_copy.list10k.20msgs` | 2.80 ms | 2.65 ms | 0.94× |
| `thread.channel_copy.dict10k.20msgs` | 14.39 ms | 15.38 ms | 1.07× |
| `thread.channel_copy.recs1k.10msgs` | 5.41 ms | 5.52 ms | 1.02× |
| `thread.sharedq_enq.1k.1000msgs` | 91.65 µs | 78.83 µs | 0.86× |
| `thread.sharedq_deq.1k.1000msgs` | 132.53 µs | 105.83 µs | 0.80× |
| `thread.sharedq_bytes.1k.1000msgs` | 545.52 µs | 518.33 µs | 0.95× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 563.18 µs | 516.86 µs | 0.92× |
| `thread.sharedq_enq.65k.20msgs` | 110.64 µs | 59.34 µs | 0.54× |
| `thread.sharedq_deq.65k.20msgs` | 88.17 µs | 73.14 µs | 0.83× |
| `thread.sharedq_bytes.65k.20msgs` | 392.61 µs | 370.04 µs | 0.94× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 354.07 µs | 347.16 µs | 0.98× |
| `thread.sharedq_enq.1M.5msgs` | 457.21 µs | 427.12 µs | 0.93× |
| `thread.sharedq_deq.1M.5msgs` | 249.18 µs | 208.38 µs | 0.84× |
| `thread.sharedq_bytes.1M.5msgs` | 1.34 ms | 1.24 ms | 0.92× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.15 ms | 1.02 ms | 0.89× |
| `thread.result_copy.bytes64k` | 2.31 ms | 2.13 ms | 0.92× |
| `thread.result_copy.list10k` | 2.66 ms | 2.42 ms | 0.91× |
| `thread.result_copy.recs1k` | 3.95 ms | 3.34 ms | 0.85× |
| `thread.shared_array_write.1` | 4.08 ms | 3.47 ms | 0.85× |
| `thread.shared_array_write.4` | 1.91 ms | 1.82 ms | 0.95× |
| `thread.shared_array_read.1` | 3.67 ms | 2.94 ms | 0.80× |
| `thread.shared_array_read.4` | 1.55 ms | 1.52 ms | 0.98× |
| `thread.pingpong.100` | 2.34 ms | 2.25 ms | 0.96× |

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

> 完整逐项对照见 `docs/性能对比_CPython3.15.2_2026-12-26_上次对照.md`；本次仅重测 PyLua 侧，CPython 沿用 `compare_2026-12-25_round2.json`。

- **本次全量口径**：850 用例，807 个与 CPython 可比，全量可比用例几何平均耗时比 **1.00×**（上次 1.17×）；同口径 806 个可比用例几何平均耗时比 **1.17× → 1.00×（-14.9%）**。
- **PyLua 自身纵向变化**：全部 849 个可纵向对照用例 raw 几何平均 **0.85x**（中位 0.92x）；变快 <0.95× 622 项、<0.90× 340 项，变慢 >1.05× 9 项、>1.10× 3 项，持平 ±5% 218 项。
- **新恢复/成功用例**：`email.parseaddr.100k`（其中 `email.parseaddr.100k` 为既有 benchmark `budget=0` 除零 bug 修复后首次正常产出）。
- **本轮主要改善（raw 本次/上次）**：`quopri.encode.100k` 0.00x（944×→1.23×）、`quopri.encode.1k` 0.02x（59.0×→1.13×）、`quopri.decode.100k` 0.02x（93.3×→2.25×）、`quopri.decode.1k` 0.03x（70.5×→2.29×）、`binascii.a2b_base64.100k` 0.12x（6.28×→0.73×）、`math.factorial.100k` 0.12x（9.98×→1.18×）、`email.parseaddr.10k` 0.12x（3.10×→0.37×）、`math.factorial.10k` 0.12x（10.6×→1.28×）、`operator.itemgetter.100k` 0.13x（15.7×→2.00×）、`operator.itemgetter.10k` 0.13x（14.6×→1.89×）、`string.template.1k` 0.16x（5.46×→0.90×）、`string.template.10k` 0.18x（4.88×→0.90×）。
- **涉及优化分组**：类与对象 1.83×→1.47×（raw 0.81x）；collections 1.45×→1.31×（raw 0.90x）；functools 3.44×→2.68×（raw 0.78x）；operator 3.53×→1.25×（raw 0.35x）；string 3.98×→1.58×（raw 0.40x）；textwrap 3.33×→1.58×（raw 0.47x）；urllib.parse 2.93×→2.12×（raw 0.72x）；ipaddress 1.86×→1.44×（raw 0.77x）；fnmatch 3.32×→0.97×（raw 0.29x）；hmac 6.00×→3.05×（raw 0.51x）；binascii 3.90×→1.16×（raw 0.30x）；quopri 138×→1.64×（raw 0.01x）；email 3.10×→0.99×（raw 0.32x）；html 1.95×→1.78×（raw 0.91x）；math 2.67×→1.23×（raw 0.46x）；sqlite3 3.16×→2.13×（raw 0.67x）；gzip 1.62×→1.33×（raw 0.82x）；pathlib/posixpath 2.62×→1.50×（raw 0.57x）。
- **明显回退项（raw >1.05×，需结合方差复测确认）**：`copy.deepcopy_records.10k` 1.39x、`json.loads_records.100` 1.22x、`list.index.100` 1.16x、`list.append.100k` 1.10x、`re.sub.100` 1.09x、`set.intersection.1` 1.07x、`thread.channel_copy.dict10k.20msgs` 1.07x、`list.index.10k` 1.07x、`str.splitlines.100` 1.06x。
- **说明**：本次仅重测 PyLua 侧，CPython 沿用上次 JSON，未重测 CPython；且未改动分组也普遍约 0.90–0.93×，含约 8–10% 整机/频率漂移，上述 raw 变化不能全部归因于代码改动；真正显著的代码收益项见改善榜前列。

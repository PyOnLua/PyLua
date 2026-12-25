# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-25）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 28 / ABI 12）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe` |
| 计时 | `time.monotonic`；每用例两侧各起独立进程；进程内校准到约 40 ms 一轮、每轮计 3 次取最小；两侧交错共 2 轮，再取最小 |
| 用例数 | 850（与 CPython 可比的 806 个；线程用例 43 个只做 PyLua 纵向比较，见 §5） |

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
| 可比较用例（与 CPython） | 806 |
| 线程用例（只做 PyLua 纵向比较） | 43 |
| 几何平均耗时比（PyOnLua / CPython） | **1.17×**（相对速度 85%） |
| 中位耗时比 | 1.29× |
| PyLua 更快（<1×） | 285 |
| 持平（1–1.5×） | 184 |
| 慢（1.5–10×） | 330 |
| 很慢（≥10×） | 7 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 109 |
| 0.5–1× | 176 |
| 1–2× | 323 |
| 2–5× | 169 |
| 5–10× | 22 |
| 10–50× | 3 |
| ≥ 50× | 4 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.60× | 0.78× | 13 | 10 | 0 | 0 |
| 字符串 | 76 | 1.24× | 1.29× | 24 | 52 | 0 | 0 |
| 正则 | 12 | 0.98× | 0.90× | 9 | 3 | 0 | 0 |
| bytes | 46 | 0.98× | 1.06× | 20 | 26 | 0 | 0 |
| list | 99 | 0.78× | 1.04× | 48 | 51 | 0 | 0 |
| tuple | 12 | 0.44× | 0.71× | 7 | 5 | 0 | 0 |
| dict | 71 | 1.39× | 1.35× | 17 | 54 | 0 | 0 |
| set | 36 | 1.29× | 1.33× | 12 | 24 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.12× | 1.72× | 12 | 49 | 0 | 0 |
| 函数调用 | 19 | 1.25× | 1.37× | 6 | 13 | 0 | 0 |
| 类与对象 | 37 | 1.83× | 1.74× | 1 | 36 | 0 | 0 |
| 变量访问 | 4 | 0.55× | 0.77× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.14× | 1.30× | 7 | 14 | 0 | 0 |
| collections | 12 | 1.45× | 1.52× | 1 | 11 | 0 | 0 |
| heapq/bisect | 14 | 1.07× | 0.89× | 9 | 5 | 0 | 0 |
| array/struct | 15 | 1.23× | 1.05× | 6 | 9 | 0 | 0 |
| datetime | 6 | 1.35× | 1.54× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.04× | 2.99× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 3.83× | 4.60× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.70× | 0.89× | 3 | 1 | 0 | 0 |
| zlib | 6 | 1.32× | 1.63× | 3 | 3 | 0 | 0 |
| random | 5 | 0.20× | 0.38× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.20× | 0.99× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.61× | 1.73× | 2 | 15 | 0 | 0 |
| JSON | 37 | 0.60× | 0.71× | 31 | 6 | 0 | 0 |
| 序列化 | 37 | 0.76× | 0.75× | 27 | 10 | 0 | 0 |
| 文件IO | 14 | 1.12× | 1.05× | 5 | 9 | 0 | 0 |
| functools | 5 | 3.44× | 2.59× | 0 | 5 | 0 | 0 |
| operator | 4 | 3.53× | 14.6× | 2 | 0 | 2 | 0 |
| string | 4 | 3.98× | 4.88× | 0 | 4 | 0 | 0 |
| textwrap | 4 | 3.33× | 3.29× | 0 | 4 | 0 | 0 |
| difflib | 2 | 2.02× | 2.07× | 0 | 2 | 0 | 0 |
| urllib.parse | 8 | 2.93× | 2.98× | 0 | 8 | 0 | 0 |
| ipaddress | 4 | 1.86× | 2.49× | 0 | 4 | 0 | 0 |
| fnmatch | 2 | 3.32× | 3.33× | 0 | 2 | 0 | 0 |
| shlex | 2 | 2.06× | 2.11× | 0 | 2 | 0 | 0 |
| configparser | 4 | 0.48× | 1.01× | 2 | 2 | 0 | 0 |
| tomllib | 2 | 1.82× | 1.84× | 0 | 2 | 0 | 0 |
| hmac | 2 | 6.00× | 6.62× | 0 | 2 | 0 | 0 |
| binascii | 6 | 3.90× | 6.28× | 0 | 6 | 0 | 0 |
| uuid | 4 | 2.95× | 3.06× | 0 | 4 | 0 | 0 |
| gzip | 4 | 1.62× | 1.63× | 0 | 4 | 0 | 0 |
| pathlib/posixpath | 4 | 2.62× | 3.46× | 0 | 4 | 0 | 0 |
| pprint | 2 | 2.10× | 2.21× | 0 | 2 | 0 | 0 |
| colorsys | 2 | 1.63× | 1.71× | 0 | 2 | 0 | 0 |
| quopri | 4 | 138× | 93.3× | 0 | 0 | 4 | 0 |
| email | 3 | 3.10× | 3.10× | 0 | 2 | 0 | 1 |
| html | 2 | 1.95× | 2.02× | 0 | 2 | 0 | 0 |
| math | 8 | 2.67× | 2.75× | 0 | 7 | 1 | 0 |
| sqlite3 | 2 | 3.16× | 4.05× | 0 | 2 | 0 | 0 |
| utf8字符串比较 | 25 | 1.47× | 1.34× | 7 | 18 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 657.28 µs | 216 ns | 0.00× |
| `range.sum.10k` | 60.58 µs | 218 ns | 0.00× |
| `statistics.mean.1k` | 2.16 ms | 66.31 µs | 0.03× |
| `statistics.mean.100k` | 223.61 ms | 6.85 ms | 0.03× |
| `random.shuffle.10k` | 102.38 ms | 3.36 ms | 0.03× |
| `list.index_method.10k` | 453.38 µs | 17.01 µs | 0.04× |
| `random.shuffle.1k` | 10.22 ms | 387.13 µs | 0.04× |
| `list.count.10k` | 437.08 µs | 17.22 µs | 0.04× |
| `bytes.sum.100k` | 259.05 µs | 12.30 µs | 0.05× |
| `range.for.100k` | 1.86 ms | 101.30 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `quopri.encode.100k` | 431.96 µs | 407.56 ms | 944× |
| `quopri.decode.100k` | 51.94 µs | 4.85 ms | 93.3× |
| `quopri.decode.1k` | 755 ns | 53.22 µs | 70.5× |
| `quopri.encode.1k` | 5.36 µs | 316.26 µs | 59.0× |
| `operator.itemgetter.100k` | 5.91 ms | 92.95 ms | 15.7× |
| `operator.itemgetter.10k` | 622.22 µs | 9.07 ms | 14.6× |
| `math.factorial.10k` | 2.91 ms | 30.86 ms | 10.6× |
| `math.factorial.100k` | 31.54 ms | 314.75 ms | 9.98× |
| `str.repeat.100k` | 3.38 µs | 27.46 µs | 8.13× |
| `bytes.repeat.100k` | 3.64 µs | 28.60 µs | 7.87× |
| `utf8.cjk_replace.10k` | 91.01 µs | 607.82 µs | 6.68× |
| `hmac.sha256.1k` | 2.66 µs | 17.63 µs | 6.62× |
| `bytes.repeat.10k` | 361 ns | 2.34 µs | 6.49× |
| `str.repeat.10k` | 367 ns | 2.38 µs | 6.47× |
| `binascii.hexlify.1k` | 643 ns | 4.14 µs | 6.45× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 4.32 ms | 432.35 µs | 0.10× | 999% |
| `int.mul.100k` | 3.89 ms | 476.56 µs | 0.12× | 815% |
| `int.divmod.100k` | 4.25 ms | 620.24 µs | 0.15× | 686% |
| `int.bitops.100k` | 5.03 ms | 625.63 µs | 0.12× | 805% |
| `int.powmod.10k` | 3.72 ms | 2.91 ms | 0.78× | 128% |
| `bigint.mul.10k` | 915.07 µs | 1.58 ms | 1.73× | 58% |
| `bigint.mul1024.1k` | 833.95 µs | 1.19 ms | 1.43× | 70% |
| `bigint.div2048d1024.1k` | 3.11 ms | 3.57 ms | 1.15× | 87% |
| `bigint.to_str1024.1k` | 2.46 ms | 5.63 ms | 2.29× | 44% |
| `bigint.from_str1024.1k` | 1.25 ms | 2.44 ms | 1.96× | 51% |
| `float.add.100k` | 1.25 ms | 300.61 µs | 0.24× | 415% |
| `float.mul.100k` | 1.89 ms | 426.78 µs | 0.23× | 442% |
| `float.div.100k` | 1.92 ms | 613.50 µs | 0.32× | 313% |
| `float.mixed.100k` | 2.80 ms | 634.62 µs | 0.23× | 442% |
| `float.sqrt.100k` | 3.84 ms | 2.44 ms | 0.64× | 157% |
| `float.trig.10k` | 1.47 ms | 1.05 ms | 0.72× | 139% |
| `int.to_str.10k` | 541.68 µs | 827.54 µs | 1.53× | 65% |
| `int.from_str.10k` | 571.34 µs | 517.24 µs | 0.91× | 110% |
| `float.str.10k` | 2.42 ms | 1.46 ms | 0.60× | 166% |
| `float.fmt_f.10k` | 1.30 ms | 1.66 ms | 1.27× | 79% |
| `float.fmt_3f.10k` | 1.45 ms | 2.33 ms | 1.61× | 62% |
| `float.fmt_e.10k` | 2.37 ms | 2.75 ms | 1.16× | 86% |
| `float.from_str.10k` | 1.07 ms | 1.19 ms | 1.11× | 90% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 251 ns | 550 ns | 2.19× | 46% |
| `str.concat_plus.1k` | 52.72 µs | 104.86 µs | 1.99× | 50% |
| `str.join.1` | 22 ns | 43 ns | 1.94× | 52% |
| `str.join.100` | 598 ns | 737 ns | 1.23× | 81% |
| `str.join.10k` | 52.73 µs | 58.54 µs | 1.11× | 90% |
| `str.join_ints.1` | 70 ns | 138 ns | 1.98× | 50% |
| `str.join_ints.100` | 4.29 µs | 4.58 µs | 1.07× | 94% |
| `str.join_ints.10k` | 380.53 µs | 445.50 µs | 1.17× | 85% |
| `str.repeat.100` | 54 ns | 105 ns | 1.95× | 51% |
| `str.repeat.10k` | 367 ns | 2.38 µs | 6.47× | 15% |
| `str.repeat.100k` | 3.38 µs | 27.46 µs | 8.13× | 12% |
| `str.slice.1` | 23 ns | 63 ns | 2.71× | 37% |
| `str.slice.100` | 38 ns | 74 ns | 1.95× | 51% |
| `str.slice.10k` | 220 ns | 891 ns | 4.06× | 25% |
| `str.index.100k` | 2.91 ms | 3.35 ms | 1.15× | 87% |
| `str.iter.1` | 18 ns | 60 ns | 3.24× | 31% |
| `str.iter.100` | 1.15 µs | 2.67 µs | 2.33× | 43% |
| `str.iter.10k` | 121.85 µs | 261.03 µs | 2.14× | 47% |
| `str.iter.100k` | 1.25 ms | 2.57 ms | 2.05× | 49% |
| `str.iter_ord.100` | 1.15 µs | 794 ns | 0.69× | 145% |
| `str.iter_ord.10k` | 96.11 µs | 75.81 µs | 0.79× | 127% |
| `str.iter_ord.100k` | 991.14 µs | 672.29 µs | 0.68× | 147% |
| `str.find_last.100` | 40 ns | 51 ns | 1.28× | 78% |
| `str.find_last.10k` | 1.09 µs | 382 ns | 0.35× | 286% |
| `str.find_last.100k` | 9.70 µs | 3.32 µs | 0.34× | 292% |
| `str.find_miss.100` | 42 ns | 48 ns | 1.14× | 87% |
| `str.find_miss.10k` | 1.11 µs | 442 ns | 0.40× | 250% |
| `str.find_miss.100k` | 9.85 µs | 3.17 µs | 0.32× | 310% |
| `str.count.100` | 72 ns | 65 ns | 0.89× | 112% |
| `str.count.10k` | 4.88 µs | 1.52 µs | 0.31× | 321% |
| `str.count.100k` | 48.01 µs | 14.07 µs | 0.29× | 341% |
| `str.replace.100` | 84 ns | 145 ns | 1.72× | 58% |
| `str.replace.10k` | 4.02 µs | 3.56 µs | 0.88× | 113% |
| `str.replace.100k` | 38.01 µs | 32.53 µs | 0.86× | 117% |
| `str.split_space.100` | 352 ns | 614 ns | 1.74× | 57% |
| `str.split_space.10k` | 32.44 µs | 38.31 µs | 1.18× | 85% |
| `str.split_space.100k` | 320.59 µs | 407.81 µs | 1.27× | 79% |
| `str.split_sep.1` | 43 ns | 99 ns | 2.29× | 44% |
| `str.split_sep.100` | 2.02 µs | 2.33 µs | 1.15× | 87% |
| `str.split_sep.10k` | 169.38 µs | 188.96 µs | 1.12× | 90% |
| `str.splitlines.1` | 82 ns | 165 ns | 2.02× | 50% |
| `str.splitlines.100` | 6.15 µs | 7.46 µs | 1.21× | 82% |
| `str.splitlines.10k` | 798.63 µs | 1.15 ms | 1.44× | 70% |
| `str.upper.100` | 69 ns | 90 ns | 1.30× | 77% |
| `str.upper.10k` | 2.46 µs | 1.11 µs | 0.45× | 222% |
| `str.upper.100k` | 24.01 µs | 11.29 µs | 0.47× | 213% |
| `str.lower.100` | 64 ns | 90 ns | 1.41× | 71% |
| `str.lower.10k` | 2.27 µs | 1.09 µs | 0.48× | 209% |
| `str.lower.100k` | 20.53 µs | 12.08 µs | 0.59× | 170% |
| `str.translate.100` | 410 ns | 201 ns | 0.49× | 204% |
| `str.translate.10k` | 6.07 µs | 9.95 µs | 1.64× | 61% |
| `str.cmp.1` | 1.85 ms | 3.36 ms | 1.82× | 55% |
| `str.cmp.100` | 21.95 µs | 42.73 µs | 1.95× | 51% |
| `str.hash.1` | 5.52 ms | 4.13 ms | 0.75× | 134% |
| `str.hash.10` | 455.99 µs | 427.31 µs | 0.94× | 107% |
| `str.hash.100` | 43.59 µs | 40.22 µs | 0.92× | 108% |
| `str.encode_ascii.100` | 47 ns | 89 ns | 1.90× | 53% |
| `str.encode_ascii.10k` | 237 ns | 893 ns | 3.77× | 27% |
| `str.encode_ascii.100k` | 2.03 µs | 10.87 µs | 5.34× | 19% |
| `str.encode_cjk.100` | 191 ns | 116 ns | 0.61× | 164% |
| `str.encode_cjk.10k` | 14.17 µs | 2.57 µs | 0.18× | 552% |
| `str.decode_ascii.100` | 52 ns | 113 ns | 2.20× | 46% |
| `str.decode_ascii.10k` | 588 ns | 1.07 µs | 1.81× | 55% |
| `str.decode_ascii.100k` | 5.05 µs | 12.06 µs | 2.39× | 42% |
| `str.decode_cjk.100` | 221 ns | 198 ns | 0.89× | 112% |
| `str.decode_cjk.10k` | 15.22 µs | 6.73 µs | 0.44× | 226% |
| `str.fmt_pct.10k` | 2.09 ms | 2.68 ms | 1.29× | 78% |
| `str.fmt_method.10k` | 2.76 ms | 3.86 ms | 1.40× | 71% |
| `str.fstring.10k` | 2.31 ms | 3.62 ms | 1.57× | 64% |
| `str.fstring_align.10k` | 5.41 ms | 7.03 ms | 1.30× | 77% |
| `str.isalpha.100k` | 3.36 ms | 4.57 ms | 1.36× | 74% |
| `str.chr_ord.100k` | 3.58 ms | 4.32 ms | 1.21× | 83% |
| `str.in_list.10k` | 1.48 ms | 1.75 ms | 1.18× | 84% |
| `str.startswith.100k` | 2.36 ms | 4.60 ms | 1.95× | 51% |
| `str.strip.100k` | 3.79 ms | 8.17 ms | 2.15× | 46% |
| `str.zfill_center.10k` | 1.40 ms | 2.97 ms | 2.12× | 47% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.57 µs | 3.03 µs | 0.85× | 118% |
| `re.search_hit.10k` | 380.66 µs | 312.25 µs | 0.82× | 122% |
| `re.search_miss.100` | 2.86 µs | 2.38 µs | 0.83× | 120% |
| `re.search_miss.10k` | 355.56 µs | 312.75 µs | 0.88× | 114% |
| `re.findall.100` | 3.14 µs | 3.03 µs | 0.96× | 104% |
| `re.findall.10k` | 207.97 µs | 189.79 µs | 0.91× | 110% |
| `re.sub.100` | 2.61 µs | 2.89 µs | 1.11× | 90% |
| `re.sub.10k` | 191.82 µs | 172.50 µs | 0.90× | 111% |
| `re.split.100` | 3.22 µs | 2.88 µs | 0.90× | 112% |
| `re.split.10k` | 196.99 µs | 159.14 µs | 0.81× | 124% |
| `re.compile_cached.10k` | 1.43 ms | 2.59 ms | 1.82× | 55% |
| `re.match_log.10k` | 4.99 ms | 6.46 ms | 1.29× | 77% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 22 ns | 43 ns | 1.95× | 51% |
| `bytes.join.100` | 750 ns | 602 ns | 0.80× | 125% |
| `bytes.join.10k` | 281.40 µs | 133.91 µs | 0.48× | 210% |
| `bytes.repeat.100` | 60 ns | 103 ns | 1.72× | 58% |
| `bytes.repeat.10k` | 361 ns | 2.34 µs | 6.49× | 15% |
| `bytes.repeat.100k` | 3.64 µs | 28.60 µs | 7.87× | 13% |
| `bytes.slice.1` | 34 ns | 59 ns | 1.75× | 57% |
| `bytes.slice.100` | 42 ns | 69 ns | 1.64× | 61% |
| `bytes.slice.10k` | 242 ns | 815 ns | 3.37× | 30% |
| `bytes.index.100k` | 2.38 ms | 1.65 ms | 0.69× | 144% |
| `bytes.iter.100` | 1.37 µs | 2.12 µs | 1.54× | 65% |
| `bytes.iter.10k` | 147.75 µs | 187.02 µs | 1.27× | 79% |
| `bytes.iter.100k` | 1.60 ms | 1.99 ms | 1.25× | 80% |
| `bytes.sum.100` | 324 ns | 63 ns | 0.19× | 513% |
| `bytes.sum.10k` | 25.49 µs | 1.46 µs | 0.06× | 1746% |
| `bytes.sum.100k` | 259.05 µs | 12.30 µs | 0.05× | 2106% |
| `bytes.find_last.100` | 48 ns | 49 ns | 1.02× | 98% |
| `bytes.find_last.10k` | 1.11 µs | 392 ns | 0.35× | 282% |
| `bytes.find_last.100k` | 9.34 µs | 3.39 µs | 0.36× | 275% |
| `bytes.hex.100` | 90 ns | 125 ns | 1.39× | 72% |
| `bytes.hex.10k` | 5.43 µs | 5.28 µs | 0.97× | 103% |
| `bytes.hex.100k` | 50.66 µs | 49.04 µs | 0.97× | 103% |
| `bytes.fromhex.100` | 156 ns | 230 ns | 1.47× | 68% |
| `bytes.fromhex.10k` | 9.67 µs | 9.43 µs | 0.98× | 103% |
| `bytes.fromhex.100k` | 98.47 µs | 95.38 µs | 0.97× | 103% |
| `bytes.split.1` | 43 ns | 105 ns | 2.42× | 41% |
| `bytes.split.100` | 1.71 µs | 2.47 µs | 1.44× | 69% |
| `bytes.split.10k` | 219.50 µs | 491.88 µs | 2.24× | 45% |
| `bytes.replace.100` | 109 ns | 108 ns | 1.00× | 100% |
| `bytes.replace.10k` | 5.54 µs | 2.78 µs | 0.50× | 199% |
| `bytes.replace.100k` | 53.14 µs | 29.62 µs | 0.56× | 179% |
| `bytes.from_list.1` | 53 ns | 56 ns | 1.06× | 94% |
| `bytes.from_list.100` | 363 ns | 175 ns | 0.48× | 207% |
| `bytes.from_list.10k` | 27.77 µs | 12.80 µs | 0.46× | 217% |
| `int.to_bytes.100k` | 4.73 ms | 9.89 ms | 2.09× | 48% |
| `int.from_bytes.100k` | 7.39 ms | 9.31 ms | 1.26× | 79% |
| `bytearray.append.1` | 130 ns | 184 ns | 1.41× | 71% |
| `bytearray.append.100` | 2.20 µs | 2.26 µs | 1.03× | 97% |
| `bytearray.append.10k` | 201.66 µs | 180.65 µs | 0.90× | 112% |
| `bytearray.extend.100` | 113 ns | 180 ns | 1.58× | 63% |
| `bytearray.extend.10k` | 5.90 µs | 5.34 µs | 0.91× | 110% |
| `bytearray.index.100k` | 2.41 ms | 1.57 ms | 0.65× | 153% |
| `bytearray.iter.100` | 1.34 µs | 1.94 µs | 1.44× | 69% |
| `bytearray.iter.10k` | 156.37 µs | 192.54 µs | 1.23× | 81% |
| `memoryview.iter.10k` | 174.10 µs | 199.33 µs | 1.14× | 87% |
| `memoryview.iter.100k` | 1.88 ms | 1.95 ms | 1.04× | 96% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 14.45 ms | 12.01 ms | 0.83× | 120% |
| `list.from_range.1` | 81 ns | 122 ns | 1.51× | 66% |
| `list.from_range.100` | 288 ns | 306 ns | 1.06× | 94% |
| `list.from_range.10k` | 80.08 µs | 12.30 µs | 0.15× | 651% |
| `list.from_range.100k` | 903.16 µs | 142.88 µs | 0.16× | 632% |
| `list.append.1` | 91 ns | 156 ns | 1.72× | 58% |
| `list.append.100` | 1.49 µs | 2.42 µs | 1.62× | 62% |
| `list.append.10k` | 196.72 µs | 194.40 µs | 0.99× | 101% |
| `list.append.100k` | 2.41 ms | 2.22 ms | 0.92× | 109% |
| `list.compr.1` | 79 ns | 123 ns | 1.56× | 64% |
| `list.compr.100` | 1.57 µs | 1.88 µs | 1.20× | 83% |
| `list.compr.10k` | 255.94 µs | 163.36 µs | 0.64× | 157% |
| `list.compr.100k` | 3.12 ms | 1.78 ms | 0.57× | 175% |
| `list.compr_cond.100` | 2.82 µs | 2.70 µs | 0.96× | 104% |
| `list.compr_cond.10k` | 341.53 µs | 233.58 µs | 0.68× | 146% |
| `list.extend.100` | 151 ns | 300 ns | 1.99× | 50% |
| `list.extend.10k` | 14.28 µs | 16.05 µs | 1.12× | 89% |
| `list.extend.100k` | 305.56 µs | 184.84 µs | 0.60× | 165% |
| `list.iter.100` | 1.11 µs | 247 ns | 0.22× | 448% |
| `list.iter.10k` | 116.47 µs | 19.39 µs | 0.17× | 601% |
| `list.iter.100k` | 1.71 ms | 197.59 µs | 0.12× | 866% |
| `list.sum.100` | 306 ns | 82 ns | 0.27× | 372% |
| `list.sum.10k` | 23.99 µs | 2.11 µs | 0.09× | 1136% |
| `list.sum.100k` | 259.64 µs | 19.67 µs | 0.08× | 1320% |
| `list.index.100` | 2.87 ms | 2.05 ms | 0.71× | 140% |
| `list.index.10k` | 3.32 ms | 2.05 ms | 0.62× | 162% |
| `list.slice_copy.100` | 145 ns | 229 ns | 1.58× | 63% |
| `list.slice_copy.10k` | 13.90 µs | 8.97 µs | 0.65× | 155% |
| `list.slice_copy.100k` | 303.56 µs | 112.58 µs | 0.37× | 270% |
| `list.slice_step.100` | 74 ns | 224 ns | 3.04× | 33% |
| `list.slice_step.10k` | 9.86 µs | 7.12 µs | 0.72× | 139% |
| `list.slice_step.100k` | 246.62 µs | 83.94 µs | 0.34× | 294% |
| `list.stack.100k` | 3.76 ms | 3.62 ms | 0.96× | 104% |
| `list.insert0.1` | 98 ns | 160 ns | 1.64× | 61% |
| `list.insert0.100` | 3.75 µs | 3.56 µs | 0.95× | 105% |
| `list.insert0.1k` | 119.58 µs | 65.09 µs | 0.54× | 184% |
| `list.pop0.1` | 48 ns | 115 ns | 2.39× | 42% |
| `list.pop0.100` | 2.80 µs | 4.61 µs | 1.65× | 61% |
| `list.pop0.1k` | 55.40 µs | 64.89 µs | 1.17× | 85% |
| `list.del0.1` | 83 ns | 212 ns | 2.57× | 39% |
| `list.del0.100` | 3.08 µs | 4.21 µs | 1.37× | 73% |
| `list.del0.1k` | 133.99 µs | 64.17 µs | 0.48× | 209% |
| `list.in_last.1` | 2.11 ms | 3.52 ms | 1.67× | 60% |
| `list.in_last.100` | 506.18 µs | 94.41 µs | 0.19× | 536% |
| `list.in_last.10k` | 527.15 µs | 49.70 µs | 0.09× | 1061% |
| `list.in_miss.1` | 2.29 ms | 3.16 ms | 1.38× | 72% |
| `list.in_miss.100` | 503.93 µs | 81.40 µs | 0.16× | 619% |
| `list.in_miss.10k` | 539.21 µs | 53.12 µs | 0.10× | 1015% |
| `list.index_method.100` | 484.72 µs | 51.55 µs | 0.11× | 940% |
| `list.index_method.10k` | 453.38 µs | 17.01 µs | 0.04× | 2665% |
| `list.count.100` | 483.85 µs | 50.48 µs | 0.10× | 958% |
| `list.count.10k` | 437.08 µs | 17.22 µs | 0.04× | 2539% |
| `list.reverse_slice.100` | 169 ns | 328 ns | 1.94× | 51% |
| `list.reverse_slice.10k` | 13.78 µs | 15.34 µs | 1.11× | 90% |
| `list.reverse_slice.100k` | 250.71 µs | 169.24 µs | 0.68× | 148% |
| `list.reverse.100` | 177 ns | 262 ns | 1.48× | 68% |
| `list.reverse.10k` | 16.21 µs | 11.20 µs | 0.69× | 145% |
| `list.reverse.100k` | 373.27 µs | 164.74 µs | 0.44× | 227% |
| `list.sort_int.1` | 92 ns | 211 ns | 2.29× | 44% |
| `list.sort_int.100` | 2.92 µs | 6.13 µs | 2.10× | 48% |
| `list.sort_int.10k` | 911.52 µs | 751.24 µs | 0.82× | 121% |
| `list.sort_float.100` | 2.64 µs | 5.91 µs | 2.24× | 45% |
| `list.sort_float.10k` | 818.23 µs | 733.28 µs | 0.90× | 112% |
| `list.sort_str.100` | 4.49 µs | 9.78 µs | 2.18× | 46% |
| `list.sort_str.1k` | 74.96 µs | 104.73 µs | 1.40× | 72% |
| `list.sort_presorted.100` | 435 ns | 1.45 µs | 3.33× | 30% |
| `list.sort_presorted.10k` | 33.72 µs | 96.17 µs | 2.85× | 35% |
| `list.sort_revsorted.100` | 515 ns | 1.38 µs | 2.69× | 37% |
| `list.sort_revsorted.10k` | 43.61 µs | 104.98 µs | 2.41× | 42% |
| `list.sort_key_lambda.100` | 5.79 µs | 9.51 µs | 1.64× | 61% |
| `list.sort_key_lambda.1k` | 84.81 µs | 79.60 µs | 0.94× | 107% |
| `list.sort_key_tuple.100` | 6.00 µs | 10.66 µs | 1.78× | 56% |
| `list.sort_key_tuple.1k` | 77.26 µs | 89.84 µs | 1.16× | 86% |
| `list.sort_key_itemgetter.100` | 3.77 µs | 15.52 µs | 4.11× | 24% |
| `list.sort_key_itemgetter.1k` | 55.85 µs | 135.50 µs | 2.43× | 41% |
| `list.sort_inplace.100` | 2.74 µs | 5.69 µs | 2.08× | 48% |
| `list.sort_inplace.10k` | 853.14 µs | 733.58 µs | 0.86× | 116% |
| `list.min_max.100` | 1.04 ms | 255.91 µs | 0.25× | 406% |
| `list.min_max.10k` | 952.53 µs | 205.88 µs | 0.22× | 463% |
| `list.min_max.100k` | 995.04 µs | 219.48 µs | 0.22× | 453% |
| `list.map_lambda.100` | 3.46 µs | 6.24 µs | 1.80× | 55% |
| `list.map_lambda.10k` | 329.33 µs | 540.56 µs | 1.64× | 61% |
| `list.compr_call.100` | 2.93 µs | 4.01 µs | 1.37× | 73% |
| `list.compr_call.10k` | 311.04 µs | 345.36 µs | 1.11× | 90% |
| `list.filter.100` | 1.24 µs | 1.42 µs | 1.15× | 87% |
| `list.filter.10k` | 127.59 µs | 124.98 µs | 0.98× | 102% |
| `list.filter.100k` | 1.27 ms | 1.30 ms | 1.02× | 98% |
| `list.zip.100` | 1.80 µs | 2.66 µs | 1.48× | 68% |
| `list.zip.10k` | 369.53 µs | 558.07 µs | 1.51× | 66% |
| `list.enumerate.100` | 1.35 µs | 2.61 µs | 1.93× | 52% |
| `list.enumerate.10k` | 277.34 µs | 601.02 µs | 2.17× | 46% |
| `list.copy.100` | 150 ns | 156 ns | 1.04× | 96% |
| `list.copy.10k` | 14.27 µs | 5.31 µs | 0.37× | 269% |
| `list.copy.100k` | 330.13 µs | 86.67 µs | 0.26× | 381% |
| `list.mul.100` | 133 ns | 193 ns | 1.45× | 69% |
| `list.mul.10k` | 4.42 µs | 3.98 µs | 0.90× | 111% |
| `list.mul.100k` | 51.27 µs | 55.46 µs | 1.08× | 92% |
| `list.unpack10.100k` | 2.50 ms | 2.72 ms | 1.09× | 92% |
| `list.starargs10.100k` | 9.64 ms | 18.38 ms | 1.91× | 52% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.93 ms | 7.17 ms | 1.21× | 83% |
| `tuple.build.1` | 25 ns | 76 ns | 3.05× | 33% |
| `tuple.build.100` | 152 ns | 157 ns | 1.04× | 96% |
| `tuple.build.10k` | 13.83 µs | 33.68 µs | 2.44× | 41% |
| `tuple.unpack5.100k` | 2.05 ms | 2.25 ms | 1.10× | 91% |
| `tuple.index.100k` | 2.14 ms | 1.52 ms | 0.71× | 141% |
| `tuple.iter.100` | 1.20 µs | 250 ns | 0.21× | 479% |
| `tuple.iter.10k` | 112.96 µs | 19.18 µs | 0.17× | 589% |
| `tuple.iter.100k` | 1.67 ms | 179.60 µs | 0.11× | 929% |
| `tuple.sum.100` | 262 ns | 77 ns | 0.29× | 340% |
| `tuple.sum.10k` | 22.55 µs | 2.13 µs | 0.09× | 1058% |
| `tuple.sum.100k` | 266.76 µs | 18.99 µs | 0.07× | 1405% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.78 ms | 18.35 ms | 1.88× | 53% |
| `dict.build_int.1` | 88 ns | 170 ns | 1.94× | 52% |
| `dict.build_int.100` | 2.39 µs | 4.71 µs | 1.97× | 51% |
| `dict.build_int.10k` | 310.75 µs | 509.61 µs | 1.64× | 61% |
| `dict.build_int.100k` | 5.11 ms | 5.82 ms | 1.14× | 88% |
| `dict.build_str.1` | 46 ns | 178 ns | 3.87× | 26% |
| `dict.build_str.100` | 2.23 µs | 5.23 µs | 2.34× | 43% |
| `dict.build_str.10k` | 333.60 µs | 613.14 µs | 1.84× | 54% |
| `dict.build_str.100k` | 6.68 ms | 8.13 ms | 1.22× | 82% |
| `dict.get_int.1` | 3.24 ms | 2.74 ms | 0.85× | 118% |
| `dict.get_int.100` | 3.10 ms | 3.15 ms | 1.01× | 99% |
| `dict.get_int.10k` | 3.33 ms | 3.78 ms | 1.14× | 88% |
| `dict.get_str.1` | 2.97 ms | 2.55 ms | 0.86× | 116% |
| `dict.get_str.100` | 3.52 ms | 3.72 ms | 1.06× | 95% |
| `dict.get_str.10k` | 4.05 ms | 3.63 ms | 0.90× | 112% |
| `dict.in_miss.1` | 2.84 ms | 4.59 ms | 1.62× | 62% |
| `dict.in_miss.100` | 3.66 ms | 4.99 ms | 1.36× | 73% |
| `dict.in_miss.10k` | 5.35 ms | 5.23 ms | 0.98× | 102% |
| `dict.get_default.1` | 3.72 ms | 5.02 ms | 1.35× | 74% |
| `dict.get_default.100` | 4.51 ms | 5.28 ms | 1.17× | 85% |
| `dict.get_default.10k` | 5.62 ms | 6.21 ms | 1.10× | 91% |
| `dict.set_overwrite.1` | 2.92 ms | 2.70 ms | 0.92× | 108% |
| `dict.set_overwrite.100` | 27.79 µs | 31.84 µs | 1.15× | 87% |
| `dict.set_overwrite.10k` | 416 ns | 530 ns | 1.27× | 78% |
| `dict.del_add.1` | 164 ns | 478 ns | 2.92× | 34% |
| `dict.del_add.100` | 4.81 µs | 11.52 µs | 2.39× | 42% |
| `dict.del_add.10k` | 675.04 µs | 1.40 ms | 2.08× | 48% |
| `dict.iter_keys.1` | 42 ns | 50 ns | 1.18× | 84% |
| `dict.iter_keys.100` | 1.24 µs | 1.21 µs | 0.98× | 102% |
| `dict.iter_keys.10k` | 130.04 µs | 121.43 µs | 0.93× | 107% |
| `dict.iter_keys.100k` | 1.32 ms | 1.17 ms | 0.88× | 113% |
| `dict.iter_values.100` | 1.29 µs | 1.23 µs | 0.96× | 104% |
| `dict.iter_values.10k` | 127.45 µs | 127.56 µs | 1.00× | 100% |
| `dict.iter_values.100k` | 1.91 ms | 1.27 ms | 0.66× | 151% |
| `dict.iter_items.100` | 1.69 µs | 4.53 µs | 2.68× | 37% |
| `dict.iter_items.10k` | 171.65 µs | 422.04 µs | 2.46× | 41% |
| `dict.iter_items.100k` | 2.20 ms | 4.69 ms | 2.14× | 47% |
| `dict.items_list.1` | 8.45 ms | 16.32 ms | 1.93× | 52% |
| `dict.items_list.100` | 1.11 ms | 2.68 ms | 2.41× | 42% |
| `dict.items_list.10k` | 1.84 ms | 3.74 ms | 2.03× | 49% |
| `dict.keys_list.1` | 7.12 ms | 13.23 ms | 1.86× | 54% |
| `dict.keys_list.100` | 285.30 µs | 504.76 µs | 1.77× | 57% |
| `dict.keys_list.10k` | 212.82 µs | 327.71 µs | 1.54× | 65% |
| `dict.compr.1` | 81 ns | 150 ns | 1.84× | 54% |
| `dict.compr.100` | 2.68 µs | 3.55 µs | 1.32× | 76% |
| `dict.compr.10k` | 345.87 µs | 409.88 µs | 1.19× | 84% |
| `dict.zip.1` | 16.71 ms | 23.14 ms | 1.38× | 72% |
| `dict.zip.100` | 2.37 ms | 2.12 ms | 0.89× | 112% |
| `dict.zip.10k` | 3.30 ms | 2.43 ms | 0.73× | 136% |
| `dict.fromkeys.1` | 11.21 ms | 21.21 ms | 1.89× | 53% |
| `dict.fromkeys.100` | 1.99 ms | 1.20 ms | 0.60× | 167% |
| `dict.fromkeys.10k` | 3.25 ms | 1.61 ms | 0.49× | 203% |
| `dict.copy.1` | 53 ns | 105 ns | 1.98× | 51% |
| `dict.copy.100` | 267 ns | 290 ns | 1.09× | 92% |
| `dict.copy.10k` | 22.33 µs | 56.37 µs | 2.52× | 40% |
| `dict.copy.100k` | 1.23 ms | 546.55 µs | 0.45× | 224% |
| `dict.update.1` | 6.75 ms | 11.62 ms | 1.72× | 58% |
| `dict.update.100` | 259.03 µs | 290.75 µs | 1.12× | 89% |
| `dict.update.10k` | 391.97 µs | 594.53 µs | 1.52× | 66% |
| `dict.merge_bar.1` | 6.13 ms | 14.13 ms | 2.30× | 43% |
| `dict.merge_bar.100` | 1.77 ms | 1.88 ms | 1.06× | 94% |
| `dict.merge_bar.10k` | 3.83 ms | 3.04 ms | 0.79× | 126% |
| `dict.setdefault.100` | 4.36 µs | 10.29 µs | 2.36× | 42% |
| `dict.setdefault.1k` | 40.99 µs | 99.63 µs | 2.43× | 41% |
| `dict.pop.1` | 8.24 ms | 16.70 ms | 2.03× | 49% |
| `dict.pop.100` | 3.16 ms | 4.32 ms | 1.37× | 73% |
| `dict.pop.10k` | 3.72 ms | 4.76 ms | 1.28× | 78% |
| `dict.nested_access.100k` | 3.76 ms | 3.00 ms | 0.80× | 125% |
| `dict.wordcount.100` | 3.86 µs | 8.31 µs | 2.15× | 46% |
| `dict.wordcount.10k` | 326.69 µs | 639.59 µs | 1.96× | 51% |
| `dict.len.100k` | 1.82 ms | 2.26 ms | 1.25× | 80% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 9.03 ms | 23.10 ms | 2.56× | 39% |
| `set.build.1` | 105 ns | 246 ns | 2.34× | 43% |
| `set.build.100` | 2.16 µs | 5.19 µs | 2.40× | 42% |
| `set.build.10k` | 368.74 µs | 498.86 µs | 1.35× | 74% |
| `set.build.100k` | 4.20 ms | 6.58 ms | 1.57× | 64% |
| `set.from_list.100` | 943 ns | 1.48 µs | 1.57× | 64% |
| `set.from_list.10k` | 378.12 µs | 240.12 µs | 0.64× | 157% |
| `set.from_list.100k` | 3.08 ms | 2.99 ms | 0.97× | 103% |
| `set.in_int.1` | 3.37 ms | 4.48 ms | 1.33× | 75% |
| `set.in_int.100` | 3.25 ms | 4.75 ms | 1.46× | 68% |
| `set.in_int.10k` | 3.88 ms | 5.16 ms | 1.33× | 75% |
| `set.in_miss.1` | 2.99 ms | 3.89 ms | 1.30× | 77% |
| `set.in_miss.100` | 3.14 ms | 4.58 ms | 1.46× | 69% |
| `set.in_miss.10k` | 3.04 ms | 3.91 ms | 1.29× | 78% |
| `set.in_str.100` | 3.82 ms | 4.50 ms | 1.18× | 85% |
| `set.in_str.10k` | 4.08 ms | 4.60 ms | 1.13× | 89% |
| `set.discard_half.100` | 1.85 ms | 3.25 ms | 1.75× | 57% |
| `set.discard_half.10k` | 3.24 ms | 3.69 ms | 1.14× | 88% |
| `set.iter.100` | 1.29 µs | 859 ns | 0.67× | 150% |
| `set.iter.10k` | 137.15 µs | 91.54 µs | 0.67× | 150% |
| `set.iter.100k` | 1.81 ms | 856.53 µs | 0.47× | 211% |
| `set.union.1` | 6.04 ms | 16.92 ms | 2.80× | 36% |
| `set.union.100` | 1.33 ms | 2.71 ms | 2.04× | 49% |
| `set.union.10k` | 5.32 ms | 3.64 ms | 0.68× | 146% |
| `set.intersection.1` | 5.90 ms | 16.25 ms | 2.75× | 36% |
| `set.intersection.100` | 880.87 µs | 2.02 ms | 2.29× | 44% |
| `set.intersection.10k` | 2.27 ms | 2.08 ms | 0.92× | 109% |
| `set.difference.1` | 5.26 ms | 17.46 ms | 3.32× | 30% |
| `set.difference.100` | 727.74 µs | 1.91 ms | 2.63× | 38% |
| `set.difference.10k` | 2.27 ms | 1.88 ms | 0.83× | 121% |
| `set.compr.100` | 1.76 µs | 3.58 µs | 2.03× | 49% |
| `set.compr.10k` | 403.63 µs | 368.30 µs | 0.91× | 110% |
| `set.dedupe.100` | 895.34 µs | 1.53 ms | 1.71× | 59% |
| `set.dedupe.10k` | 1.87 ms | 1.80 ms | 0.96× | 104% |
| `set.list.100` | 370.39 µs | 178.73 µs | 0.48× | 207% |
| `set.list.10k` | 224.49 µs | 91.64 µs | 0.41× | 245% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.12 µs | 168 ns | 0.15× | 665% |
| `range.for.10k` | 130.23 µs | 9.71 µs | 0.07× | 1342% |
| `range.for.100k` | 1.86 ms | 101.30 µs | 0.05× | 1831% |
| `range.sum.100` | 383 ns | 101 ns | 0.27× | 377% |
| `range.sum.10k` | 60.58 µs | 218 ns | 0.00× | 27841% |
| `range.sum.100k` | 657.28 µs | 216 ns | 0.00× | 304576% |
| `range.index.100k` | 3.84 ms | 2.95 ms | 0.77× | 130% |
| `gen.func.100` | 1.49 µs | 3.86 µs | 2.59× | 39% |
| `gen.func.10k` | 179.44 µs | 261.38 µs | 1.46× | 69% |
| `gen.func.100k` | 1.84 ms | 2.89 ms | 1.57× | 64% |
| `gen.exp.100` | 2.12 µs | 3.66 µs | 1.72× | 58% |
| `gen.exp.10k` | 226.06 µs | 288.35 µs | 1.28× | 78% |
| `gen.exp.100k` | 3.77 ms | 3.17 ms | 0.84× | 119% |
| `gen.yield_from.100` | 1.60 µs | 5.41 µs | 3.37× | 30% |
| `gen.yield_from.10k` | 179.06 µs | 404.43 µs | 2.26× | 44% |
| `gen.yield_from.100k` | 1.86 ms | 4.17 ms | 2.24× | 45% |
| `gen.pipeline.100` | 2.64 µs | 4.98 µs | 1.89× | 53% |
| `gen.pipeline.10k` | 281.25 µs | 340.36 µs | 1.21× | 83% |
| `gen.pipeline.100k` | 2.84 ms | 3.59 ms | 1.26× | 79% |
| `gen.map_lambda.100` | 2.76 µs | 5.37 µs | 1.95× | 51% |
| `gen.map_lambda.10k` | 284.92 µs | 473.82 µs | 1.66× | 60% |
| `gen.map_lambda.100k` | 3.07 ms | 4.69 ms | 1.53× | 65% |
| `gen.filter_lambda.100` | 2.87 µs | 5.26 µs | 1.84× | 54% |
| `gen.filter_lambda.10k` | 266.66 µs | 458.33 µs | 1.72× | 58% |
| `gen.filter_lambda.100k` | 2.75 ms | 4.81 ms | 1.75× | 57% |
| `iter.next.100` | 1.99 µs | 2.65 µs | 1.33× | 75% |
| `iter.next.10k` | 241.18 µs | 242.22 µs | 1.00× | 100% |
| `iter.next.100k` | 2.83 ms | 2.70 ms | 0.95× | 105% |
| `iter.enumerate.100` | 2.07 µs | 4.72 µs | 2.29× | 44% |
| `iter.enumerate.10k` | 261.09 µs | 484.25 µs | 1.85× | 54% |
| `iter.enumerate.100k` | 3.26 ms | 4.81 ms | 1.47× | 68% |
| `iter.zip.100` | 2.03 µs | 5.94 µs | 2.93× | 34% |
| `iter.zip.10k` | 228.77 µs | 569.48 µs | 2.49× | 40% |
| `iter.zip.100k` | 3.24 ms | 6.35 ms | 1.96× | 51% |
| `iter.pairwise.100` | 2.75 µs | 8.14 µs | 2.96× | 34% |
| `iter.pairwise.10k` | 281.41 µs | 743.25 µs | 2.64× | 38% |
| `iter.pairwise.100k` | 3.95 ms | 7.57 ms | 1.92× | 52% |
| `itertools.chain.100` | 866 ns | 1.84 µs | 2.13× | 47% |
| `itertools.chain.10k` | 78.26 µs | 118.64 µs | 1.52× | 66% |
| `itertools.chain.100k` | 810.00 µs | 1.07 ms | 1.32× | 76% |
| `itertools.accumulate.100` | 1.04 µs | 1.23 µs | 1.19× | 84% |
| `itertools.accumulate.10k` | 111.22 µs | 108.02 µs | 0.97× | 103% |
| `itertools.islice_count.100` | 566 ns | 1.03 µs | 1.82× | 55% |
| `itertools.islice_count.10k` | 76.75 µs | 73.61 µs | 0.96× | 104% |
| `itertools.islice_count.100k` | 825.25 µs | 726.77 µs | 0.88× | 114% |
| `itertools.repeat.100` | 371 ns | 697 ns | 1.88× | 53% |
| `itertools.repeat.10k` | 24.24 µs | 48.79 µs | 2.01× | 50% |
| `itertools.repeat.100k` | 222.77 µs | 474.82 µs | 2.13× | 47% |
| `itertools.permutations.6` | 21.79 µs | 53.38 µs | 2.45× | 41% |
| `itertools.permutations.8` | 1.52 ms | 2.72 ms | 1.79× | 56% |
| `itertools.combinations.12` | 17.40 µs | 37.29 µs | 2.14× | 47% |
| `itertools.combinations.20` | 142.42 µs | 324.72 µs | 2.28× | 44% |
| `itertools.product.10` | 26.35 µs | 65.73 µs | 2.49× | 40% |
| `itertools.product.30` | 636.65 µs | 1.75 ms | 2.76× | 36% |
| `itertools.groupby.100` | 13.67 µs | 33.41 µs | 2.44× | 41% |
| `itertools.groupby.1k` | 144.47 µs | 321.41 µs | 2.22× | 45% |
| `iter.reversed.100` | 352 ns | 552 ns | 1.57× | 64% |
| `iter.reversed.10k` | 29.48 µs | 40.47 µs | 1.37× | 73% |
| `iter.reversed.100k` | 339.16 µs | 421.95 µs | 1.24× | 80% |
| `iter.starmap.100` | 3.16 µs | 5.35 µs | 1.69× | 59% |
| `iter.starmap.10k` | 334.88 µs | 497.65 µs | 1.49× | 67% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.13 ms | 3.70 ms | 1.73× | 58% |
| `call.args3.100k` | 4.42 ms | 4.58 ms | 1.04× | 96% |
| `call.kwargs.100k` | 5.46 ms | 6.50 ms | 1.19× | 84% |
| `call.default.100k` | 4.41 ms | 6.05 ms | 1.37× | 73% |
| `call.varargs.100k` | 5.02 ms | 7.93 ms | 1.58× | 63% |
| `call.varkw.100k` | 8.44 ms | 16.21 ms | 1.92× | 52% |
| `call.mixed.100k` | 9.30 ms | 19.14 ms | 2.06× | 49% |
| `call.lambda_inline.100k` | 6.89 ms | 6.30 ms | 0.91× | 109% |
| `call.lambda_precall.100k` | 3.43 ms | 3.07 ms | 0.89× | 112% |
| `call.closure.100k` | 3.63 ms | 3.25 ms | 0.90× | 111% |
| `call.closure2.100k` | 4.11 ms | 3.94 ms | 0.96× | 104% |
| `call.higher_order.100k` | 4.69 ms | 6.63 ms | 1.41× | 71% |
| `call.builtin_len.100k` | 1.74 ms | 2.65 ms | 1.53× | 66% |
| `call.builtin_isinstance.100k` | 2.38 ms | 4.24 ms | 1.78× | 56% |
| `call.from_list.100k` | 4.70 ms | 3.71 ms | 0.79× | 127% |
| `call.partial.100k` | 6.83 ms | 5.48 ms | 0.80× | 125% |
| `call.lru_cache_hit.100k` | 4.51 ms | 4.91 ms | 1.09× | 92% |
| `call.recursion_fib.20` | 443.72 µs | 628.80 µs | 1.42× | 71% |
| `call.recursion_fib.25` | 5.08 ms | 7.13 ms | 1.40× | 71% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.94 µs | 13.76 µs | 1.98× | 50% |
| `class.create.10k` | 953.34 µs | 2.03 ms | 2.13× | 47% |
| `class.attr_get.100k` | 2.02 ms | 2.90 ms | 1.44× | 70% |
| `class.attr_set.100k` | 1.06 ms | 1.81 ms | 1.71× | 59% |
| `class.getattr.100k` | 2.73 ms | 5.36 ms | 1.96× | 51% |
| `class.setattr.100k` | 3.06 ms | 4.50 ms | 1.47× | 68% |
| `class.method_noargs.100k` | 2.87 ms | 4.43 ms | 1.55× | 65% |
| `class.method_args.100k` | 3.61 ms | 4.13 ms | 1.14× | 87% |
| `class.method_other.100k` | 3.74 ms | 6.03 ms | 1.61× | 62% |
| `class.property_get.100k` | 2.36 ms | 5.92 ms | 2.51× | 40% |
| `class.property_set.100k` | 4.20 ms | 8.58 ms | 2.04× | 49% |
| `class.slots_create.100` | 6.36 µs | 12.03 µs | 1.89× | 53% |
| `class.slots_create.10k` | 639.82 µs | 1.28 ms | 2.00× | 50% |
| `class.slots_get.100k` | 1.61 ms | 2.04 ms | 1.27× | 79% |
| `class.inherit_create_call.100` | 11.94 µs | 39.88 µs | 3.34× | 30% |
| `class.inherit_create_call.10k` | 1.20 ms | 3.44 ms | 2.87× | 35% |
| `class.inherit_super_call.100k` | 6.32 ms | 21.82 ms | 3.45× | 29% |
| `class.dunder_add.100k` | 12.57 ms | 25.93 ms | 2.06× | 48% |
| `class.dunder_getitem.100k` | 3.46 ms | 6.29 ms | 1.82× | 55% |
| `class.dunder_len.100k` | 4.11 ms | 6.05 ms | 1.47× | 68% |
| `class.dunder_iter.10k` | 1.01 ms | 6.16 ms | 6.07× | 16% |
| `class.dunder_repr.10k` | 1.45 ms | 2.78 ms | 1.92× | 52% |
| `class.dunder_str.10k` | 1.41 ms | 2.97 ms | 2.11× | 48% |
| `class.dunder_eq.100k` | 6.35 ms | 11.64 ms | 1.83× | 55% |
| `class.dunder_call.100k` | 5.15 ms | 5.53 ms | 1.07× | 93% |
| `class.dunder_contains.100k` | 5.08 ms | 8.40 ms | 1.65× | 60% |
| `class.classmethod.100k` | 5.83 ms | 9.79 ms | 1.68× | 60% |
| `class.staticmethod.100k` | 4.42 ms | 7.19 ms | 1.63× | 61% |
| `class.isinstance.100k` | 2.69 ms | 4.45 ms | 1.65× | 60% |
| `class.dataclass_create.100` | 17.80 µs | 30.91 µs | 1.74× | 58% |
| `class.dataclass_create.10k` | 1.94 ms | 2.71 ms | 1.40× | 71% |
| `class.dataclass_get.100k` | 1.63 ms | 1.95 ms | 1.20× | 83% |
| `class.namedtuple_create.100` | 34.49 µs | 73.92 µs | 2.14× | 47% |
| `class.namedtuple_create.10k` | 2.82 ms | 6.93 ms | 2.46× | 41% |
| `class.namedtuple_get.100k` | 2.14 ms | 1.88 ms | 0.88× | 114% |
| `class.bind_and_call.100k` | 2.76 ms | 4.61 ms | 1.67× | 60% |
| `class.bound_method.100k` | 2.95 ms | 4.43 ms | 1.50× | 67% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.56 ms | 464.01 µs | 0.18× | 551% |
| `var.global_read.100k` | 1.38 ms | 480.11 µs | 0.35× | 288% |
| `var.global_write.100k` | 1.94 ms | 1.49 ms | 0.77× | 130% |
| `var.module_attr.100k` | 2.24 ms | 4.21 ms | 1.88× | 53% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.96 ms | 1.40 ms | 0.72× | 140% |
| `flow.for_pass.100k` | 592.34 µs | 107.21 µs | 0.18× | 553% |
| `flow.if_elif8.100k` | 3.77 ms | 1.33 ms | 0.35× | 283% |
| `flow.ternary.100k` | 2.03 ms | 607.49 µs | 0.30× | 333% |
| `flow.short_circuit.100k` | 2.14 ms | 501.46 µs | 0.23× | 426% |
| `flow.chained_cmp.100k` | 2.42 ms | 3.21 ms | 1.33× | 75% |
| `flow.break_continue.100k` | 2.03 ms | 1.95 ms | 0.96× | 105% |
| `flow.nested_loop.100x1k` | 1.11 ms | 107.65 µs | 0.10× | 1030% |
| `exc.try_no_exc.100k` | 1.40 ms | 1.61 ms | 1.15× | 87% |
| `exc.try_finally.100k` | 1.41 ms | 1.68 ms | 1.19× | 84% |
| `exc.try_else.100k` | 1.52 ms | 1.86 ms | 1.22× | 82% |
| `exc.raise_valueerror.10k` | 980.78 µs | 4.64 ms | 4.73× | 21% |
| `exc.zero_division.10k` | 1.15 ms | 2.58 ms | 2.25× | 44% |
| `exc.keyerror.10k` | 995.95 µs | 3.64 ms | 3.65× | 27% |
| `exc.indexerror.10k` | 1.03 ms | 2.58 ms | 2.52× | 40% |
| `exc.typeerror.10k` | 2.17 ms | 4.94 ms | 2.27× | 44% |
| `exc.raise_custom.10k` | 1.23 ms | 4.51 ms | 3.67× | 27% |
| `exc.exc_args.10k` | 1.02 ms | 5.11 ms | 4.99× | 20% |
| `exc.with_class.100k` | 4.88 ms | 9.86 ms | 2.02× | 49% |
| `exc.with_contextmanager.10k` | 5.46 ms | 11.70 ms | 2.14× | 47% |
| `exc.assert.100k` | 1.07 ms | 1.39 ms | 1.30× | 77% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.73 µs | 4.14 µs | 1.52× | 66% |
| `deque.push_popleft.10k` | 282.02 µs | 394.75 µs | 1.40× | 71% |
| `deque.push_popleft.100k` | 3.52 ms | 4.08 ms | 1.16× | 86% |
| `deque.append.100` | 1.48 µs | 3.49 µs | 2.36× | 42% |
| `deque.append.10k` | 180.81 µs | 284.65 µs | 1.57× | 64% |
| `deque.append.100k` | 2.16 ms | 2.74 ms | 1.26× | 79% |
| `defaultdict.group.100` | 4.90 µs | 13.22 µs | 2.70× | 37% |
| `defaultdict.group.10k` | 368.18 µs | 565.13 µs | 1.53× | 65% |
| `counter.count.100` | 3.13 µs | 5.09 µs | 1.62× | 62% |
| `counter.count.10k` | 216.09 µs | 247.76 µs | 1.15× | 87% |
| `counter.most_common.100` | 6.76 µs | 5.80 µs | 0.86× | 117% |
| `counter.most_common.10k` | 223.63 µs | 252.54 µs | 1.13× | 89% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 12.34 µs | 8.67 µs | 0.70× | 142% |
| `heapq.push_pop.1k` | 160.31 µs | 143.31 µs | 0.89× | 112% |
| `heapq.push_pop.10k` | 1.99 ms | 1.78 ms | 0.90× | 111% |
| `heapq.heapify.100` | 1.10 µs | 915 ns | 0.83× | 121% |
| `heapq.heapify.1k` | 11.89 µs | 7.49 µs | 0.63× | 159% |
| `heapq.heapify.10k` | 203.70 µs | 153.66 µs | 0.75× | 133% |
| `heapq.nlargest10.100` | 4.07 µs | 14.85 µs | 3.64× | 27% |
| `heapq.nlargest10.1k` | 14.35 µs | 37.86 µs | 2.64× | 38% |
| `heapq.nlargest10.10k` | 103.17 µs | 188.13 µs | 1.82× | 55% |
| `bisect.insort.100` | 5.21 µs | 7.59 µs | 1.46× | 69% |
| `bisect.insort.1k` | 150.53 µs | 154.99 µs | 1.03× | 97% |
| `bisect.insort.10k` | 6.38 ms | 5.44 ms | 0.85× | 117% |
| `bisect.bisect_left.1k` | 1.26 ms | 864.53 µs | 0.69× | 145% |
| `bisect.bisect_left.10k` | 1.63 ms | 1.18 ms | 0.73× | 138% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.41 µs | 1.45 µs | 1.03× | 97% |
| `array.build_int.10k` | 123.71 µs | 129.85 µs | 1.05× | 95% |
| `array.build_int.100k` | 1.28 ms | 1.18 ms | 0.92× | 109% |
| `array.build_float.100` | 1.35 µs | 1.22 µs | 0.90× | 111% |
| `array.build_float.10k` | 116.47 µs | 98.88 µs | 0.85× | 118% |
| `array.build_float.100k` | 1.23 ms | 926.03 µs | 0.75× | 132% |
| `array.iter.100` | 2.56 µs | 3.89 µs | 1.52× | 66% |
| `array.iter.10k` | 246.91 µs | 321.95 µs | 1.30× | 77% |
| `array.iter.100k` | 3.07 ms | 3.41 ms | 1.11× | 90% |
| `array.index.100k` | 2.64 ms | 2.59 ms | 0.98× | 102% |
| `array.store.100` | 2.58 µs | 3.43 µs | 1.33× | 75% |
| `array.store.10k` | 250.04 µs | 294.01 µs | 1.18× | 85% |
| `array.store.100k` | 2.89 ms | 2.81 ms | 0.97× | 103% |
| `struct.pack.100k` | 7.28 ms | 26.45 ms | 3.63× | 28% |
| `struct.unpack.100k` | 4.89 ms | 16.65 ms | 3.41× | 29% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 12.72 ms | 16.69 ms | 1.31× | 76% |
| `datetime.strptime.1k` | 3.29 ms | 5.36 ms | 1.63× | 61% |
| `datetime.add_timedelta.100k` | 5.30 ms | 8.91 ms | 1.68× | 59% |
| `datetime.diff.100k` | 4.95 ms | 7.62 ms | 1.54× | 65% |
| `datetime.fromisoformat.10k` | 788.76 µs | 960.17 µs | 1.22× | 82% |
| `datetime.isoformat.100k` | 33.49 ms | 30.59 ms | 0.91× | 109% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 1.05 ms | 1.32 ms | 1.25× | 80% |
| `decimal.mul.10k` | 1.11 ms | 1.34 ms | 1.20× | 83% |
| `decimal.div.10k` | 1.33 ms | 5.16 ms | 3.87× | 26% |
| `fraction.add.1k` | 314.02 µs | 938.15 µs | 2.99× | 33% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 984 ns | 5.66 µs | 5.76× | 17% |
| `hashlib.sha256.100k` | 51.04 µs | 286.84 µs | 5.62× | 18% |
| `hashlib.md5.1k` | 1.47 µs | 4.42 µs | 3.00× | 33% |
| `hashlib.md5.100k` | 122.99 µs | 196.54 µs | 1.60× | 63% |
| `hashlib.sha1.1k` | 924 ns | 4.11 µs | 4.46× | 22% |
| `hashlib.sha1.100k` | 44.09 µs | 202.65 µs | 4.60× | 22% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 580 ns | 632 ns | 1.09× | 92% |
| `base64.encode.100k` | 35.01 µs | 20.55 µs | 0.59× | 170% |
| `base64.decode.1k` | 798 ns | 707 ns | 0.89× | 113% |
| `base64.decode.100k` | 41.41 µs | 17.88 µs | 0.43× | 232% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 6.73 µs | 5.60 µs | 0.83× | 120% |
| `zlib.compress.100k` | 92.83 µs | 151.50 µs | 1.63× | 61% |
| `zlib.decompress.1k` | 805 ns | 2.40 µs | 2.98× | 34% |
| `zlib.decompress.100k` | 22.26 µs | 66.23 µs | 2.97× | 34% |
| `zlib.crc32.1k` | 170 ns | 154 ns | 0.91× | 110% |
| `zlib.crc32.100k` | 6.55 µs | 3.14 µs | 0.48× | 208% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 4.38 ms | 5.66 ms | 1.29× | 77% |
| `random.randint.100k` | 12.70 ms | 6.33 ms | 0.50× | 200% |
| `random.shuffle.1k` | 10.22 ms | 387.13 µs | 0.04× | 2640% |
| `random.shuffle.10k` | 102.38 ms | 3.36 ms | 0.03× | 3046% |
| `random.choice.10k` | 1.44 ms | 542.39 µs | 0.38× | 266% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.16 ms | 66.31 µs | 0.03× | 3264% |
| `statistics.mean.100k` | 223.61 ms | 6.85 ms | 0.03× | 3263% |
| `statistics.median.1k` | 373.36 µs | 612.35 µs | 1.64× | 61% |
| `statistics.median.100k` | 117.40 ms | 116.00 ms | 0.99× | 101% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 25.17 µs | 62.86 µs | 2.50× | 40% |
| `csv.writerows.10k` | 2.65 ms | 7.96 ms | 3.01× | 33% |
| `csv.reader.100` | 16.77 µs | 42.83 µs | 2.55× | 39% |
| `csv.reader.10k` | 1.77 ms | 4.46 ms | 2.51× | 40% |
| `copy.copy_list.100` | 215 ns | 580 ns | 2.69× | 37% |
| `copy.copy_list.10k` | 15.91 µs | 10.51 µs | 0.66× | 151% |
| `copy.copy_list.100k` | 297.16 µs | 140.65 µs | 0.47× | 211% |
| `copy.deepcopy_list.100` | 145.03 µs | 247.07 µs | 1.70× | 59% |
| `copy.deepcopy_list.10k` | 16.57 ms | 30.21 ms | 1.82× | 55% |
| `copy.deepcopy_records.100` | 135.25 µs | 250.34 µs | 1.85× | 54% |
| `copy.deepcopy_records.10k` | 14.71 ms | 25.42 ms | 1.73× | 58% |
| `io.stringio_write.100` | 3.76 µs | 9.45 µs | 2.51× | 40% |
| `io.stringio_write.10k` | 635.51 µs | 983.60 µs | 1.55× | 65% |
| `io.bytesio_write.100` | 4.17 µs | 4.70 µs | 1.13× | 89% |
| `io.bytesio_write.10k` | 276.23 µs | 445.95 µs | 1.61× | 62% |
| `io.stringio_iter.100` | 12.13 µs | 13.32 µs | 1.10× | 91% |
| `io.stringio_iter.1k` | 123.19 µs | 125.76 µs | 1.02× | 98% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 4.17 µs | 3.16 µs | 0.76× | 132% |
| `json.dumps_ints.10k` | 216.54 µs | 163.92 µs | 0.76× | 132% |
| `json.dumps_ints.100k` | 2.66 ms | 1.77 ms | 0.67× | 150% |
| `json.loads_ints.100` | 4.46 µs | 2.56 µs | 0.57× | 174% |
| `json.loads_ints.10k` | 422.87 µs | 172.15 µs | 0.41× | 246% |
| `json.loads_ints.100k` | 4.67 ms | 1.74 ms | 0.37× | 268% |
| `json.dumps_floats.10k` | 3.03 ms | 532.38 µs | 0.18× | 569% |
| `json.dumps_floats.100k` | 33.94 ms | 5.11 ms | 0.15× | 664% |
| `json.loads_floats.10k` | 1.95 ms | 284.62 µs | 0.15× | 686% |
| `json.loads_floats.100k` | 18.91 ms | 2.96 ms | 0.16× | 639% |
| `json.dumps_strs.100` | 3.89 µs | 3.42 µs | 0.88× | 114% |
| `json.dumps_strs.10k` | 214.79 µs | 218.91 µs | 1.02× | 98% |
| `json.loads_strs.100` | 3.64 µs | 4.45 µs | 1.22× | 82% |
| `json.loads_strs.10k` | 249.89 µs | 417.64 µs | 1.67× | 60% |
| `json.dumps_records.100` | 52.20 µs | 32.76 µs | 0.63× | 159% |
| `json.dumps_records.10k` | 5.63 ms | 3.39 ms | 0.60× | 166% |
| `json.loads_records.100` | 56.56 µs | 47.05 µs | 0.83× | 120% |
| `json.loads_records.10k` | 6.62 ms | 5.18 ms | 0.78× | 128% |
| `json.dumps_dict.100` | 6.62 µs | 4.89 µs | 0.74× | 135% |
| `json.dumps_dict.10k` | 468.38 µs | 341.29 µs | 0.73× | 137% |
| `json.dumps_dict.100k` | 5.99 ms | 3.91 ms | 0.65× | 153% |
| `json.loads_dict.100` | 10.92 µs | 8.67 µs | 0.79× | 126% |
| `json.loads_dict.10k` | 1.36 ms | 839.96 µs | 0.62× | 162% |
| `json.loads_dict.100k` | 20.72 ms | 8.63 ms | 0.42× | 240% |
| `json.dumps_cjk_text.1k` | 4.26 µs | 5.39 µs | 1.26× | 79% |
| `json.dumps_cjk_text.10k` | 34.10 µs | 41.13 µs | 1.21× | 83% |
| `json.loads_cjk_text.1k` | 9.68 µs | 3.28 µs | 0.34× | 295% |
| `json.loads_cjk_text.10k` | 199.89 µs | 28.74 µs | 0.14× | 695% |
| `json.dumps_ascii_text.1k` | 2.07 µs | 2.03 µs | 0.98× | 102% |
| `json.dumps_ascii_text.100k` | 134.15 µs | 73.02 µs | 0.54× | 184% |
| `json.loads_ascii_text.1k` | 1.33 µs | 881 ns | 0.66× | 151% |
| `json.loads_ascii_text.100k` | 62.99 µs | 36.21 µs | 0.57× | 174% |
| `json.dumps_indent_records.100` | 54.70 µs | 46.93 µs | 0.86× | 117% |
| `json.dumps_indent_records.10k` | 6.11 ms | 5.19 ms | 0.85× | 118% |
| `json.dumps_sortkeys_dict.10k` | 1.19 ms | 1.69 ms | 1.42× | 70% |
| `json.roundtrip_records.100` | 103.93 µs | 74.87 µs | 0.72× | 139% |
| `json.roundtrip_records.10k` | 13.56 ms | 9.57 ms | 0.71× | 142% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 102.18 µs | 89.17 µs | 0.87× | 115% |
| `ser.dumps_ints.100k` | 1.18 ms | 901.96 µs | 0.76× | 131% |
| `ser.loads_ints.10k` | 117.36 µs | 73.88 µs | 0.63× | 159% |
| `ser.loads_ints.100k` | 1.83 ms | 812.12 µs | 0.44× | 225% |
| `ser.dumps_floats.100k` | 1.77 ms | 680.17 µs | 0.38× | 260% |
| `ser.loads_floats.100k` | 3.21 ms | 668.61 µs | 0.21× | 481% |
| `ser.dumps_strs.10k` | 463.44 µs | 140.73 µs | 0.30× | 329% |
| `ser.loads_strs.10k` | 258.20 µs | 286.03 µs | 1.11× | 90% |
| `ser.dumps_dict.10k` | 640.60 µs | 252.04 µs | 0.39× | 254% |
| `ser.dumps_dict.100k` | 9.62 ms | 2.44 ms | 0.25× | 394% |
| `ser.loads_dict.10k` | 773.04 µs | 637.01 µs | 0.82× | 121% |
| `ser.loads_dict.100k` | 12.33 ms | 8.26 ms | 0.67× | 149% |
| `ser.dumps_bytes.65k` | 1.77 µs | 10.34 µs | 5.84× | 17% |
| `ser.dumps_bytes.1M` | 243.91 µs | 79.70 µs | 0.33× | 306% |
| `ser.loads_bytes.65k` | 1.77 µs | 10.79 µs | 6.10× | 16% |
| `ser.loads_bytes.1M` | 39.36 µs | 86.99 µs | 2.21× | 45% |
| `ser.dumps_records.1k` | 294.57 µs | 182.34 µs | 0.62× | 162% |
| `ser.dumps_records.10k` | 3.65 ms | 1.95 ms | 0.53× | 188% |
| `ser.loads_records.1k` | 278.67 µs | 494.59 µs | 1.77× | 56% |
| `ser.loads_records.10k` | 4.28 ms | 4.69 ms | 1.10× | 91% |
| `ser.dumps_tuple.100k` | 997.40 µs | 887.40 µs | 0.89× | 112% |
| `ser.loads_tuple.100k` | 1.99 ms | 881.72 µs | 0.44× | 226% |
| `ser.dumps_bigints.1k` | 37.17 µs | 34.04 µs | 0.92× | 109% |
| `ser.loads_bigints.1k` | 30.06 µs | 44.97 µs | 1.50× | 67% |
| `ser.dumps_smalllists.10k` | 833.52 µs | 538.75 µs | 0.65× | 155% |
| `ser.loads_smalllists.10k` | 1.22 ms | 904.24 µs | 0.74× | 135% |
| `ser.dumps_instances.1k` | 508.97 µs | 200.03 µs | 0.39× | 254% |
| `ser.dumps_instances.10k` | 6.75 ms | 2.16 ms | 0.32× | 312% |
| `ser.loads_instances.1k` | 160.57 µs | 349.48 µs | 2.18× | 46% |
| `ser.loads_instances.10k` | 3.02 ms | 3.09 ms | 1.02× | 98% |
| `ser.dumps_small` | 724 ns | 548 ns | 0.76× | 132% |
| `ser.loads_small` | 633 ns | 696 ns | 1.10× | 91% |
| `ser.dumps_deep200` | 6.79 µs | 4.26 µs | 0.63× | 159% |
| `ser.loads_deep200` | 11.45 µs | 8.53 µs | 0.75× | 134% |
| `ser.roundtrip_records.1k` | 647.25 µs | 632.65 µs | 0.98× | 102% |
| `ser.roundtrip_records.10k` | 8.62 ms | 6.57 ms | 0.76× | 131% |
| `ser.roundtrip_bytes.1M` | 549.44 µs | 208.15 µs | 0.38× | 264% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 307.55 µs | 393.17 µs | 1.28× | 78% |
| `file.write_text.10k` | 1.39 ms | 1.96 ms | 1.41× | 71% |
| `file.read_text.1k` | 55.23 µs | 126.50 µs | 2.29× | 44% |
| `file.read_text.10k` | 727.50 µs | 626.49 µs | 0.86× | 116% |
| `file.readlines.1k` | 166.94 µs | 175.90 µs | 1.05× | 95% |
| `file.readlines.10k` | 1.61 ms | 1.34 ms | 0.84× | 120% |
| `file.write_bin.1k` | 227.32 µs | 239.63 µs | 1.05× | 95% |
| `file.write_bin.10k` | 518.38 µs | 499.74 µs | 0.96× | 104% |
| `file.read_bin.1k` | 49.84 µs | 58.41 µs | 1.17× | 85% |
| `file.read_bin.10k` | 94.92 µs | 153.15 µs | 1.61× | 62% |
| `file.iter_lines.1k` | 178.66 µs | 183.32 µs | 1.03× | 97% |
| `file.iter_lines.10k` | 1.73 ms | 1.34 ms | 0.77× | 129% |
| `file.print_to_file.1k` | 776.20 µs | 773.06 µs | 1.00× | 100% |
| `file.print_to_file.10k` | 6.65 ms | 7.26 ms | 1.09× | 92% |

### 4.28 functools（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `functools.reduce.100` | 1.38 µs | 3.58 µs | 2.59× | 39% |
| `functools.reduce.10k` | 142.56 µs | 339.23 µs | 2.38× | 42% |
| `functools.reduce.100k` | 1.67 ms | 3.44 ms | 2.07× | 48% |
| `functools.cmp_to_key.100` | 31.05 µs | 192.90 µs | 6.21× | 16% |
| `functools.cmp_to_key.1k` | 476.74 µs | 2.91 ms | 6.11× | 16% |

### 4.29 operator（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `operator.add.10k` | 324.59 µs | 279.67 µs | 0.86× | 116% |
| `operator.add.100k` | 3.84 ms | 3.02 ms | 0.79× | 127% |
| `operator.itemgetter.10k` | 622.22 µs | 9.07 ms | 14.6× | 7% |
| `operator.itemgetter.100k` | 5.91 ms | 92.95 ms | 15.7× | 6% |

### 4.30 string（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `string.template.1k` | 886.32 µs | 4.84 ms | 5.46× | 18% |
| `string.template.10k` | 9.04 ms | 44.13 ms | 4.88× | 20% |
| `string.capwords.10k` | 3.80 ms | 11.93 ms | 3.14× | 32% |
| `string.capwords.100k` | 39.77 ms | 119.30 ms | 3.00× | 33% |

### 4.31 textwrap（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 111.83 µs | 399.73 µs | 3.57× | 28% |
| `textwrap.wrap.10k` | 1.12 ms | 3.63 ms | 3.24× | 31% |
| `textwrap.fill.1k` | 122.06 µs | 401.94 µs | 3.29× | 30% |
| `textwrap.fill.10k` | 1.16 ms | 3.75 ms | 3.23× | 31% |

### 4.32 difflib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `difflib.ratio.200` | 40.36 µs | 83.64 µs | 2.07× | 48% |
| `difflib.ratio.2k` | 328.19 µs | 644.25 µs | 1.96× | 51% |

### 4.33 urllib.parse（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 16.96 ms | 62.20 ms | 3.67× | 27% |
| `urllib.parse.urlparse.100k` | 175.92 ms | 648.55 ms | 3.69× | 27% |
| `urllib.parse.urlencode.10k` | 36.34 ms | 108.38 ms | 2.98× | 34% |
| `urllib.parse.urlencode.100k` | 354.72 ms | 1145.64 ms | 3.23× | 31% |
| `urllib.parse.quote.10k` | 31.16 ms | 86.13 ms | 2.76× | 36% |
| `urllib.parse.quote.100k` | 321.63 ms | 916.19 ms | 2.85× | 35% |
| `urllib.parse.parse_qs.10k` | 34.16 ms | 78.38 ms | 2.29× | 44% |
| `urllib.parse.parse_qs.100k` | 356.71 ms | 831.98 ms | 2.33× | 43% |

### 4.34 ipaddress（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 18.59 ms | 46.28 ms | 2.49× | 40% |
| `ipaddress.parse.100k` | 192.77 ms | 509.19 ms | 2.64× | 38% |
| `ipaddress.contains.10k` | 1.08 ms | 1.36 ms | 1.26× | 79% |
| `ipaddress.contains.100k` | 10.47 ms | 15.18 ms | 1.45× | 69% |

### 4.35 fnmatch（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 2.50 ms | 8.32 ms | 3.33× | 30% |
| `fnmatch.fnmatchcase.100k` | 26.08 ms | 86.41 ms | 3.31× | 30% |

### 4.36 shlex（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `shlex.split.10k` | 90.30 ms | 182.23 ms | 2.02× | 50% |
| `shlex.split.100k` | 951.22 ms | 2006.35 ms | 2.11× | 47% |

### 4.37 configparser（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `configparser.read_string.100` | 6.48 ms | 1.33 ms | 0.21× | 486% |
| `configparser.read_string.1k` | 64.75 ms | 14.63 ms | 0.23× | 443% |
| `configparser.get.10k` | 52.64 ms | 57.39 ms | 1.09× | 92% |
| `configparser.get.100k` | 581.77 ms | 586.13 ms | 1.01× | 99% |

### 4.38 tomllib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tomllib.loads.100` | 4.33 ms | 7.97 ms | 1.84× | 54% |
| `tomllib.loads.1k` | 44.53 ms | 79.99 ms | 1.80× | 56% |

### 4.39 hmac（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hmac.sha256.1k` | 2.66 µs | 17.63 µs | 6.62× | 15% |
| `hmac.sha256.100k` | 52.36 µs | 284.84 µs | 5.44× | 18% |

### 4.40 binascii（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 643 ns | 4.14 µs | 6.45× | 16% |
| `binascii.hexlify.100k` | 50.95 µs | 326.18 µs | 6.40× | 16% |
| `binascii.unhexlify.1k` | 1.13 µs | 2.04 µs | 1.80× | 55% |
| `binascii.unhexlify.100k` | 99.82 µs | 128.69 µs | 1.29× | 78% |
| `binascii.a2b_base64.1k` | 591 ns | 3.47 µs | 5.88× | 17% |
| `binascii.a2b_base64.100k` | 38.48 µs | 241.68 µs | 6.28× | 16% |

### 4.41 uuid（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 1.65 ms | 5.70 ms | 3.46× | 29% |
| `uuid.uuid5.10k` | 17.37 ms | 53.11 ms | 3.06× | 33% |
| `uuid.parse.10k` | 8.76 ms | 22.43 ms | 2.56× | 39% |
| `uuid.parse.100k` | 85.23 ms | 237.50 ms | 2.79× | 36% |

### 4.42 gzip（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `gzip.compress.1k` | 6.65 µs | 6.87 µs | 1.03× | 97% |
| `gzip.compress.100k` | 98.68 µs | 156.01 µs | 1.58× | 63% |
| `gzip.decompress.1k` | 1.83 µs | 3.00 µs | 1.63× | 61% |
| `gzip.decompress.100k` | 28.55 µs | 73.25 µs | 2.57× | 39% |

### 4.43 pathlib/posixpath（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 25.07 ms | 46.17 ms | 1.84× | 54% |
| `pathlib.pure_ops.100k` | 262.36 ms | 506.30 ms | 1.93× | 52% |
| `posixpath.normpath.10k` | 5.81 ms | 22.42 ms | 3.86× | 26% |
| `posixpath.normpath.100k` | 59.01 ms | 203.92 ms | 3.46× | 29% |

### 4.44 pprint（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pprint.pformat.100` | 792.93 µs | 1.75 ms | 2.21× | 45% |
| `pprint.pformat.1k` | 8.19 ms | 16.35 ms | 2.00× | 50% |

### 4.45 colorsys（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 5.06 ms | 7.89 ms | 1.56× | 64% |
| `colorsys.hsv_rgb.100k` | 47.36 ms | 81.15 ms | 1.71× | 58% |

### 4.46 quopri（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `quopri.encode.1k` | 5.36 µs | 316.26 µs | 59.0× | 2% |
| `quopri.encode.100k` | 431.96 µs | 407.56 ms | 944× | 0% |
| `quopri.decode.1k` | 755 ns | 53.22 µs | 70.5× | 1% |
| `quopri.decode.100k` | 51.94 µs | 4.85 ms | 93.3× | 1% |

### 4.47 email（3 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `email.parseaddr.10k` | 67.75 ms | 210.16 ms | 3.10× | 32% |
| `email.parseaddr.100k` | 752.49 ms | — | — | — |
| `email.parser.1k` | 10.28 ms | 31.79 ms | 3.09× | 32% |

### 4.48 html（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `html.escape.10k` | 24.77 ms | 46.52 ms | 1.88× | 53% |
| `html.escape.100k` | 253.62 ms | 513.44 ms | 2.02× | 49% |

### 4.49 math（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `math.gcd.10k` | 713.04 µs | 887.96 µs | 1.25× | 80% |
| `math.gcd.100k` | 7.21 ms | 9.38 ms | 1.30× | 77% |
| `math.isqrt.10k` | 403.82 µs | 546.60 µs | 1.35× | 74% |
| `math.isqrt.100k` | 4.59 ms | 6.09 ms | 1.33× | 75% |
| `math.factorial.10k` | 2.91 ms | 30.86 ms | 10.6× | 9% |
| `math.factorial.100k` | 31.54 ms | 314.75 ms | 9.98× | 10% |
| `math.comb.10k` | 674.39 µs | 2.08 ms | 3.08× | 32% |
| `math.comb.100k` | 8.01 ms | 22.03 ms | 2.75× | 36% |

### 4.50 sqlite3（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 112.48 µs | 455.21 µs | 4.05× | 25% |
| `sqlite3.memory_crud.1k` | 1.40 ms | 3.46 ms | 2.47× | 40% |

### 4.51 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.64 ms | 4.64 ms | 1.76× | 57% |
| `utf8.cjk_len.100k` | 2.95 ms | 2.50 ms | 0.85× | 118% |
| `utf8.cjk_index10k.10k` | 5.33 ms | 6.47 ms | 1.21× | 82% |
| `utf8.cjk_index_neg.10k` | 5.68 ms | 7.09 ms | 1.25× | 80% |
| `utf8.cjk_step.10k` | 80.96 µs | 249.39 µs | 3.08× | 32% |
| `utf8.cjk_reverse.10k` | 492.88 µs | 1.38 ms | 2.80× | 36% |
| `utf8.cjk_rfind.100k` | 1.46 ms | 974.88 µs | 0.67× | 150% |
| `utf8.cjk_in.10k` | 3.08 ms | 4.79 ms | 1.56× | 64% |
| `utf8.cjk_count.100k` | 2.37 ms | 3.18 ms | 1.34× | 75% |
| `utf8.cjk_replace.10k` | 91.01 µs | 607.82 µs | 6.68× | 15% |
| `utf8.cjk_split.100k` | 54.51 ms | 71.84 ms | 1.32× | 76% |
| `utf8.cjk_join.10k` | 11.17 ms | 6.24 ms | 0.56× | 179% |
| `utf8.cjk_upper.10k` | 28.92 ms | 34.06 ms | 1.18× | 85% |
| `utf8.cjk_lower.10k` | 25.54 ms | 16.16 ms | 0.63× | 158% |
| `utf8.cjk_startswith.100k` | 2.48 ms | 4.47 ms | 1.80× | 55% |
| `utf8.cjk_iter_ord.10k` | 26.25 ms | 9.48 ms | 0.36× | 277% |
| `utf8.cjk_cmp.10k` | 4.54 ms | 6.82 ms | 1.50× | 67% |
| `utf8.cjk_hash.100k` | 3.74 ms | 3.82 ms | 1.02× | 98% |
| `utf8.cjk_index.100k` | 4.13 ms | 6.03 ms | 1.46× | 69% |
| `utf8.cjk_slice.1k` | 114 ns | 486 ns | 4.25× | 24% |
| `utf8.cjk_slice.10k` | 416 ns | 2.52 µs | 6.07× | 16% |
| `utf8.cjk_iter.10k` | 206.67 µs | 540.10 µs | 2.61× | 38% |
| `utf8.cjk_iter.100k` | 1.99 ms | 5.87 ms | 2.95× | 34% |
| `utf8.cjk_find.10k` | 380 ns | 280 ns | 0.74× | 136% |
| `utf8.cjk_find.100k` | 363 ns | 281 ns | 0.77× | 129% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`D:\RSocket\PyOnLua\build/tmp/compare_2026-12-25_opt_merged.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.04 ms | 2.12 ms | 1.04× |
| `thread.spawn_join.10` | 4.92 ms | 4.89 ms | 0.99× |
| `thread.spawn_join.100` | 61.04 ms | 59.78 ms | 0.98× |
| `thread.spawn_join_seq.1` | 1.99 ms | 2.18 ms | 1.10× |
| `thread.spawn_join_seq.10` | 20.79 ms | 21.84 ms | 1.05× |
| `thread.spawn_join_seq.100` | 209.55 ms | 218.50 ms | 1.04× |
| `thread.spawn_join_args.1` | 2.07 ms | 2.13 ms | 1.03× |
| `thread.spawn_join_args.10` | 5.00 ms | 5.02 ms | 1.00× |
| `thread.spawn_join_args.100` | 62.59 ms | 60.85 ms | 0.97× |
| `thread.cpu_parallel.1` | 2.54 ms | 2.77 ms | 1.09× |
| `thread.cpu_parallel.2` | 3.35 ms | 3.28 ms | 0.98× |
| `thread.cpu_parallel.4` | 4.30 ms | 4.32 ms | 1.01× |
| `thread.cpu_parallel.8` | 5.70 ms | 5.78 ms | 1.01× |
| `thread.cpu_pool.1` | 627.57 µs | 675.98 µs | 1.08× |
| `thread.cpu_pool.2` | 818.75 µs | 886.71 µs | 1.08× |
| `thread.cpu_pool.4` | 1.23 ms | 1.22 ms | 0.99× |
| `thread.cpu_pool.8` | 1.45 ms | 1.43 ms | 0.99× |
| `thread.channel_copy.int.1000msgs` | 834.21 µs | 869.43 µs | 1.04× |
| `thread.channel_copy.str1k.100msgs` | 182.63 µs | 170.28 µs | 0.93× |
| `thread.channel_copy.bytes64k.20msgs` | 377.17 µs | 366.73 µs | 0.97× |
| `thread.channel_copy.list10k.20msgs` | 2.45 ms | 2.80 ms | 1.14× |
| `thread.channel_copy.dict10k.20msgs` | 13.74 ms | 14.39 ms | 1.05× |
| `thread.channel_copy.recs1k.10msgs` | 5.61 ms | 5.41 ms | 0.96× |
| `thread.sharedq_enq.1k.1000msgs` | 79.23 µs | 91.65 µs | 1.16× |
| `thread.sharedq_deq.1k.1000msgs` | 105.94 µs | 132.53 µs | 1.25× |
| `thread.sharedq_bytes.1k.1000msgs` | 519.76 µs | 545.52 µs | 1.05× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 513.62 µs | 563.18 µs | 1.10× |
| `thread.sharedq_enq.65k.20msgs` | 62.17 µs | 110.64 µs | 1.78× |
| `thread.sharedq_deq.65k.20msgs` | 72.87 µs | 88.17 µs | 1.21× |
| `thread.sharedq_bytes.65k.20msgs` | 364.03 µs | 392.61 µs | 1.08× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 356.91 µs | 354.07 µs | 0.99× |
| `thread.sharedq_enq.1M.5msgs` | 427.75 µs | 457.21 µs | 1.07× |
| `thread.sharedq_deq.1M.5msgs` | 224.01 µs | 249.18 µs | 1.11× |
| `thread.sharedq_bytes.1M.5msgs` | 1.34 ms | 1.34 ms | 1.00× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.05 ms | 1.15 ms | 1.10× |
| `thread.result_copy.bytes64k` | 2.16 ms | 2.31 ms | 1.07× |
| `thread.result_copy.list10k` | 2.41 ms | 2.66 ms | 1.11× |
| `thread.result_copy.recs1k` | 3.36 ms | 3.95 ms | 1.17× |
| `thread.shared_array_write.1` | 3.56 ms | 4.08 ms | 1.14× |
| `thread.shared_array_write.4` | 1.80 ms | 1.91 ms | 1.06× |
| `thread.shared_array_read.1` | 3.02 ms | 3.67 ms | 1.22× |
| `thread.shared_array_read.4` | 1.53 ms | 1.55 ms | 1.01× |
| `thread.pingpong.100` | 2.27 ms | 2.34 ms | 1.03× |

## 6. 校验和不一致 / 未通过 / 不支持的用例（1）

| 用例 | 状态 | 说明 |
|---|---|---|
| `email.parseaddr.100k` | 不可比 | PyLua: error ZeroDivisionError: float division by zero |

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

> 完整逐项对照（含 849 项 raw 变化、CPython 漂移归一化、分组与 Top 改善/回退、全量明细）见
> `docs/性能对比_CPython3.15.2_2026-12-25_二轮_上次对照.md`。

- **本次全量口径**：850 用例，806 个与 CPython 可比（上次 723 个；新增 83 个标准库扩展模块用例，多为 2–6× 慢项），
  总几何平均耗时比 **1.17×**（中位 1.29×），285 项快于 CPython；唯一问题用例为既有失败项
  `email.parseaddr.100k`（PyLua `ZeroDivisionError: float division by zero`，两次均如此）。
- **同口径纵向对照（上次 723 个可比用例）**：PyLua/CPython 几何平均耗时比 **1.07× → 1.05×（-2.5%）**。
  两次相隔约 8.5 小时，同一 CPython 侧本次整体慢约 7%（环境漂移）；PyLua raw 自身变化 1.04×（慢 4%），
  按 CPython 漂移归一化后为 **0.97×（约 2.5% 提速）**；归一化后 <0.95× 170 项、<0.90× 93 项，
  >1.05× 241 项、>1.10× 121 项。849 个可纵向对照用例（含 43 个线程）raw 几何平均 1.05×（中位 1.08×）。
- **本轮优化主要收益（归一化本次/上次，越小越好）**：
  `utf8.cjk_lower` 0.10×、`utf8.cjk_iter_ord` 0.16×、`str.iter_ord.*` 0.19–0.22×、`utf8.cjk_upper` 0.19×、
  `dict.update.10k` 0.26×、`exc.with_contextmanager` 0.28×、`dict.copy.100/.10k/.100k` 0.34–0.42×、
  `utf8.cjk_rfind` 0.37×、`str.join.1` 0.43×、`counter.most_common` 0.48×、`itertools.accumulate/islice` 0.49–0.61×、
  `gen.yield_from.*` 0.51–0.56×、`utf8.cjk_replace` 0.55×、`bytes.fromhex.*` 0.55×、`bytes.slice.10k` 0.57×、
  `utf8.cjk_slice.10k` 0.59×、`file.read_text.10k` 0.59×、`str.encode_ascii/cjk` 0.51–0.61×。
- **P1-7 专项**：`utf8.cjk_cmp.10k` 8.68 ms → 6.82 ms（raw 0.79×，耗时比 2.10× → 1.50×，SIMD `bytes_equal` 生效）；
  `utf8.cjk_split.100k` 绝对值受环境漂移与后续列表策略开销影响，完整跑 71.8 ms（耗时比 1.23× → 1.32×）；
  交错对照测试中本次 P1-7 相对当前 HEAD 约快 6–10%，主要瓶颈已定位在每段 Str 分配与 GC/列表路径（非空白扫描）。
- **明显回退项（归一化 >1.3×，需后续排查）**：`list.extend.10k` 1.83×、`list.extend.100k` 1.77×、
  `flow.for_pass.100k` 1.77×、`str.split_sep.100` 1.72×、`list.copy.100k` 1.63×、`set.from_list.100k` 1.43×、
  `str.split_space.100` 1.42×、`ser.dumps_strs.10k` 1.33×、`dict.build_str.10k` 1.33× 等；其中 list/split 短用例
  与 JIT 同质列表策略后 `list_push` 的观察钩子（`list_observe_val`）及小规模计时噪声疑似相关，建议单独复核。

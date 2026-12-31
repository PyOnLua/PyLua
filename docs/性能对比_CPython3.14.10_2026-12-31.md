# PyOnLua 与 CPython 3.14.10 性能对比报告（2026-12-31）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | Intel(R) Core(TM) i5-14600KF，20 逻辑核 |
| 操作系统 | Linux (kernel 5.14.0-687.58.1.el9_8.x86_64) |
| CPython | 3.14.10（GIL 版=True；JIT 可用=False、启用=False；解释器=`/usr/bin/python3.14`） |
| PyLua | 0.14.0（VM 28 / ABI 13）；构建档位 release（-O2，mimalloc 默认开，Linux x86_64 clang 22.1.8）；`build/pylua` |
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
| 几何平均耗时比（PyOnLua / CPython） | **0.92×**（相对速度 109%） |
| 中位耗时比 | 1.08× |
| PyLua 更快（<1×） | 360 |
| 持平（1–1.5×） | 217 |
| 慢（1.5–10×） | 228 |
| 很慢（≥10×） | 2 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 128 |
| 0.5–1× | 232 |
| 1–2× | 346 |
| 2–5× | 95 |
| 5–10× | 4 |
| 10–50× | 2 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.51× | 0.76× | 14 | 9 | 0 | 0 |
| 字符串 | 76 | 1.01× | 1.08× | 33 | 43 | 0 | 0 |
| 正则 | 12 | 1.09× | 1.35× | 5 | 7 | 0 | 0 |
| bytes | 46 | 0.86× | 1.00× | 22 | 24 | 0 | 0 |
| list | 99 | 0.72× | 0.96× | 51 | 48 | 0 | 0 |
| tuple | 12 | 0.32× | 0.44× | 10 | 2 | 0 | 0 |
| dict | 71 | 1.17× | 1.14× | 29 | 42 | 0 | 0 |
| set | 36 | 1.37× | 1.77× | 9 | 27 | 0 | 0 |
| 迭代器与生成器 | 61 | 0.91× | 1.53× | 21 | 40 | 0 | 0 |
| 函数调用 | 19 | 1.03× | 1.05× | 8 | 11 | 0 | 0 |
| 类与对象 | 37 | 1.34× | 1.40× | 6 | 31 | 0 | 0 |
| 变量访问 | 4 | 0.41× | 0.82× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 0.74× | 0.94× | 11 | 10 | 0 | 0 |
| collections | 12 | 1.09× | 1.09× | 4 | 8 | 0 | 0 |
| heapq/bisect | 14 | 0.60× | 0.76× | 11 | 3 | 0 | 0 |
| array/struct | 15 | 1.07× | 0.96× | 9 | 6 | 0 | 0 |
| datetime | 6 | 1.16× | 1.21× | 2 | 4 | 0 | 0 |
| decimal | 4 | 1.72× | 2.63× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 1.71× | 2.20× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.32× | 0.75× | 4 | 0 | 0 | 0 |
| zlib | 6 | 0.52× | 1.04× | 3 | 3 | 0 | 0 |
| random | 5 | 0.17× | 0.34× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.22× | 0.83× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.66× | 1.69× | 2 | 15 | 0 | 0 |
| JSON | 37 | 0.49× | 0.54× | 33 | 4 | 0 | 0 |
| 序列化 | 37 | 0.86× | 0.91× | 21 | 16 | 0 | 0 |
| 文件IO | 14 | 0.97× | 0.87× | 11 | 3 | 0 | 0 |
| functools | 5 | 1.28× | 1.29× | 0 | 5 | 0 | 0 |
| operator | 4 | 1.06× | 1.61× | 2 | 2 | 0 | 0 |
| string | 4 | 1.31× | 1.88× | 2 | 2 | 0 | 0 |
| textwrap | 4 | 1.67× | 1.70× | 0 | 4 | 0 | 0 |
| difflib | 2 | 1.50× | 1.70× | 0 | 2 | 0 | 0 |
| urllib.parse | 8 | 0.86× | 1.22× | 2 | 6 | 0 | 0 |
| ipaddress | 4 | 0.90× | 1.26× | 2 | 2 | 0 | 0 |
| fnmatch | 2 | 1.03× | 1.04× | 0 | 2 | 0 | 0 |
| shlex | 2 | 1.43× | 1.44× | 0 | 2 | 0 | 0 |
| configparser | 4 | 0.44× | 0.88× | 4 | 0 | 0 | 0 |
| tomllib | 2 | 1.57× | 1.57× | 0 | 2 | 0 | 0 |
| hmac | 2 | 1.26× | 1.56× | 0 | 2 | 0 | 0 |
| binascii | 6 | 1.09× | 1.39× | 1 | 5 | 0 | 0 |
| uuid | 4 | 2.32× | 2.73× | 0 | 4 | 0 | 0 |
| gzip | 4 | 0.77× | 1.06× | 2 | 2 | 0 | 0 |
| pathlib/posixpath | 4 | 4.01× | 16.0× | 0 | 2 | 2 | 0 |
| pprint | 2 | 1.89× | 1.89× | 0 | 2 | 0 | 0 |
| colorsys | 2 | 1.17× | 1.17× | 0 | 2 | 0 | 0 |
| quopri | 4 | 1.85× | 2.03× | 0 | 4 | 0 | 0 |
| email | 3 | 0.67× | 0.35× | 2 | 1 | 0 | 0 |
| html | 2 | 0.18× | 0.18× | 2 | 0 | 0 | 0 |
| math | 8 | 1.12× | 1.17× | 2 | 6 | 0 | 0 |
| sqlite3 | 2 | 3.00× | 3.44× | 0 | 2 | 0 | 0 |
| utf8字符串比较 | 25 | 1.52× | 1.39× | 10 | 15 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 890.78 µs | 163 ns | 0.00× |
| `range.sum.10k` | 87.55 µs | 163 ns | 0.00× |
| `random.shuffle.10k` | 88.41 ms | 2.39 ms | 0.03× |
| `random.shuffle.1k` | 8.82 ms | 238.90 µs | 0.03× |
| `statistics.mean.1k` | 1.61 ms | 51.98 µs | 0.03× |
| `statistics.mean.100k` | 148.89 ms | 5.04 ms | 0.03× |
| `range.for.100k` | 2.03 ms | 78.60 µs | 0.04× |
| `list.index_method.10k` | 380.01 µs | 16.68 µs | 0.04× |
| `range.for.10k` | 179.58 µs | 8.00 µs | 0.04× |
| `list.count.10k` | 361.11 µs | 16.56 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `posixpath.normpath.10k` | 691.00 µs | 11.04 ms | 16.0× |
| `posixpath.normpath.100k` | 6.93 ms | 110.67 ms | 16.0× |
| `utf8.cjk_replace.10k` | 51.75 µs | 441.16 µs | 8.53× |
| `bytes.repeat.10k` | 236 ns | 1.71 µs | 7.25× |
| `str.repeat.10k` | 238 ns | 1.71 µs | 7.21× |
| `utf8.cjk_slice.10k` | 309 ns | 2.11 µs | 6.82× |
| `utf8.cjk_rfind.100k` | 174.25 µs | 755.02 µs | 4.33× |
| `list.sort_presorted.100` | 265 ns | 1.09 µs | 4.10× |
| `class.dunder_iter.10k` | 883.05 µs | 3.58 ms | 4.06× |
| `str.slice.10k` | 175 ns | 664 ns | 3.80× |
| `list.sort_revsorted.100` | 297 ns | 1.11 µs | 3.72× |
| `str.concat_plus.1k` | 22.19 µs | 79.87 µs | 3.60× |
| `list.sort_key_itemgetter.100` | 2.19 µs | 7.88 µs | 3.59× |
| `gen.yield_from.100` | 1.19 µs | 4.25 µs | 3.56× |
| `io.stringio_write.10k` | 184.65 µs | 650.15 µs | 3.52× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 4.22 ms | 379.98 µs | 0.09× | 1110% |
| `int.mul.100k` | 4.05 ms | 398.19 µs | 0.10× | 1016% |
| `int.divmod.100k` | 4.86 ms | 519.62 µs | 0.11× | 935% |
| `int.bitops.100k` | 6.23 ms | 548.39 µs | 0.09× | 1136% |
| `int.powmod.10k` | 4.03 ms | 988.36 µs | 0.25× | 407% |
| `bigint.mul.10k` | 863.35 µs | 1.27 ms | 1.48× | 68% |
| `bigint.mul1024.1k` | 565.01 µs | 932.68 µs | 1.65× | 61% |
| `bigint.div2048d1024.1k` | 2.47 ms | 2.95 ms | 1.19× | 84% |
| `bigint.to_str1024.1k` | 1.56 ms | 4.38 ms | 2.81× | 36% |
| `bigint.from_str1024.1k` | 933.77 µs | 2.08 ms | 2.23× | 45% |
| `float.add.100k` | 1.82 ms | 259.99 µs | 0.14× | 700% |
| `float.mul.100k` | 2.41 ms | 347.57 µs | 0.14× | 694% |
| `float.div.100k` | 2.41 ms | 511.38 µs | 0.21× | 472% |
| `float.mixed.100k` | 4.04 ms | 542.86 µs | 0.13× | 745% |
| `float.sqrt.100k` | 3.27 ms | 2.15 ms | 0.66× | 152% |
| `float.trig.10k` | 1.27 ms | 959.57 µs | 0.76× | 132% |
| `int.to_str.10k` | 649.90 µs | 621.80 µs | 0.96× | 105% |
| `int.from_str.10k` | 603.47 µs | 465.85 µs | 0.77× | 130% |
| `float.str.10k` | 2.25 ms | 1.06 ms | 0.47× | 213% |
| `float.fmt_f.10k` | 928.92 µs | 1.19 ms | 1.28× | 78% |
| `float.fmt_3f.10k` | 1.09 ms | 1.69 ms | 1.55× | 65% |
| `float.fmt_e.10k` | 1.91 ms | 2.17 ms | 1.14× | 88% |
| `float.from_str.10k` | 782.18 µs | 1.57 ms | 2.01× | 50% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 211 ns | 329 ns | 1.56× | 64% |
| `str.concat_plus.1k` | 22.19 µs | 79.87 µs | 3.60× | 28% |
| `str.join.1` | 23 ns | 32 ns | 1.38× | 73% |
| `str.join.100` | 442 ns | 669 ns | 1.51× | 66% |
| `str.join.10k` | 37.51 µs | 60.34 µs | 1.61× | 62% |
| `str.join_ints.1` | 77 ns | 113 ns | 1.47× | 68% |
| `str.join_ints.100` | 3.99 µs | 3.79 µs | 0.95× | 105% |
| `str.join_ints.10k` | 356.31 µs | 375.58 µs | 1.05× | 95% |
| `str.repeat.100` | 55 ns | 84 ns | 1.53× | 66% |
| `str.repeat.10k` | 238 ns | 1.71 µs | 7.21× | 14% |
| `str.repeat.100k` | 2.84 µs | 7.33 µs | 2.58× | 39% |
| `str.slice.1` | 30 ns | 28 ns | 0.94× | 106% |
| `str.slice.100` | 49 ns | 51 ns | 1.03× | 97% |
| `str.slice.10k` | 175 ns | 664 ns | 3.80× | 26% |
| `str.index.100k` | 3.06 ms | 2.27 ms | 0.74× | 134% |
| `str.iter.1` | 28 ns | 54 ns | 1.89× | 53% |
| `str.iter.100` | 996 ns | 2.49 µs | 2.51× | 40% |
| `str.iter.10k` | 101.70 µs | 245.43 µs | 2.41× | 41% |
| `str.iter.100k` | 1.03 ms | 2.48 ms | 2.41× | 41% |
| `str.iter_ord.100` | 926 ns | 641 ns | 0.69× | 144% |
| `str.iter_ord.10k` | 81.46 µs | 53.23 µs | 0.65× | 153% |
| `str.iter_ord.100k` | 812.56 µs | 530.46 µs | 0.65× | 153% |
| `str.find_last.100` | 33 ns | 41 ns | 1.23× | 81% |
| `str.find_last.10k` | 1.24 µs | 370 ns | 0.30× | 335% |
| `str.find_last.100k` | 11.48 µs | 3.14 µs | 0.27× | 366% |
| `str.find_miss.100` | 33 ns | 39 ns | 1.18× | 85% |
| `str.find_miss.10k` | 1.23 µs | 363 ns | 0.30× | 339% |
| `str.find_miss.100k` | 11.47 µs | 3.25 µs | 0.28× | 353% |
| `str.count.100` | 32 ns | 48 ns | 1.51× | 66% |
| `str.count.10k` | 1.76 µs | 1.16 µs | 0.66× | 152% |
| `str.count.100k` | 16.80 µs | 10.28 µs | 0.61× | 163% |
| `str.replace.100` | 69 ns | 104 ns | 1.51× | 66% |
| `str.replace.10k` | 2.76 µs | 2.46 µs | 0.89× | 112% |
| `str.replace.100k` | 27.44 µs | 18.58 µs | 0.68× | 148% |
| `str.split_space.100` | 336 ns | 393 ns | 1.17× | 85% |
| `str.split_space.10k` | 28.18 µs | 29.85 µs | 1.06× | 94% |
| `str.split_space.100k` | 277.28 µs | 308.89 µs | 1.11× | 90% |
| `str.split_sep.1` | 48 ns | 73 ns | 1.50× | 67% |
| `str.split_sep.100` | 1.59 µs | 1.51 µs | 0.95× | 105% |
| `str.split_sep.10k` | 142.26 µs | 129.81 µs | 0.91× | 110% |
| `str.splitlines.1` | 69 ns | 81 ns | 1.16× | 86% |
| `str.splitlines.100` | 4.86 µs | 2.70 µs | 0.56× | 180% |
| `str.splitlines.10k` | 616.64 µs | 421.12 µs | 0.68× | 146% |
| `str.upper.100` | 61 ns | 66 ns | 1.09× | 92% |
| `str.upper.10k` | 1.96 µs | 764 ns | 0.39× | 257% |
| `str.upper.100k` | 18.88 µs | 3.63 µs | 0.19× | 521% |
| `str.lower.100` | 63 ns | 68 ns | 1.08× | 93% |
| `str.lower.10k` | 1.94 µs | 777 ns | 0.40× | 250% |
| `str.lower.100k` | 18.38 µs | 3.63 µs | 0.20× | 506% |
| `str.translate.100` | 275 ns | 199 ns | 0.72× | 138% |
| `str.translate.10k` | 7.19 µs | 11.07 µs | 1.54× | 65% |
| `str.cmp.1` | 2.24 ms | 2.14 ms | 0.95× | 105% |
| `str.cmp.100` | 22.53 µs | 23.74 µs | 1.05× | 95% |
| `str.hash.1` | 5.03 ms | 3.38 ms | 0.67× | 149% |
| `str.hash.10` | 503.35 µs | 334.00 µs | 0.66× | 151% |
| `str.hash.100` | 47.84 µs | 33.58 µs | 0.70× | 142% |
| `str.encode_ascii.100` | 43 ns | 62 ns | 1.44× | 69% |
| `str.encode_ascii.10k` | 200 ns | 685 ns | 3.42× | 29% |
| `str.encode_ascii.100k` | 1.56 µs | 3.12 µs | 2.00× | 50% |
| `str.encode_cjk.100` | 131 ns | 82 ns | 0.62× | 161% |
| `str.encode_cjk.10k` | 7.12 µs | 2.32 µs | 0.33× | 307% |
| `str.decode_ascii.100` | 49 ns | 65 ns | 1.35× | 74% |
| `str.decode_ascii.10k` | 447 ns | 697 ns | 1.56× | 64% |
| `str.decode_ascii.100k` | 3.92 µs | 3.11 µs | 0.79× | 126% |
| `str.decode_cjk.100` | 172 ns | 159 ns | 0.92× | 108% |
| `str.decode_cjk.10k` | 11.31 µs | 4.90 µs | 0.43× | 231% |
| `str.fmt_pct.10k` | 1.79 ms | 2.27 ms | 1.27× | 79% |
| `str.fmt_method.10k` | 2.20 ms | 2.87 ms | 1.31× | 77% |
| `str.fstring.10k` | 1.89 ms | 2.25 ms | 1.19× | 84% |
| `str.fstring_align.10k` | 4.68 ms | 5.14 ms | 1.10× | 91% |
| `str.isalpha.100k` | 3.40 ms | 3.68 ms | 1.08× | 92% |
| `str.chr_ord.100k` | 3.55 ms | 3.40 ms | 0.96× | 105% |
| `str.in_list.10k` | 751.27 µs | 1.44 ms | 1.92× | 52% |
| `str.startswith.100k` | 2.19 ms | 2.88 ms | 1.31× | 76% |
| `str.strip.100k` | 4.17 ms | 5.56 ms | 1.33× | 75% |
| `str.zfill_center.10k` | 1.37 ms | 1.43 ms | 1.05× | 95% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 1.64 µs | 2.47 µs | 1.51× | 66% |
| `re.search_hit.10k` | 160.37 µs | 250.90 µs | 1.56× | 64% |
| `re.search_miss.100` | 1.35 µs | 1.82 µs | 1.35× | 74% |
| `re.search_miss.10k` | 159.43 µs | 252.83 µs | 1.59× | 63% |
| `re.findall.100` | 2.37 µs | 2.24 µs | 0.94× | 106% |
| `re.findall.10k` | 149.08 µs | 150.54 µs | 1.01× | 99% |
| `re.sub.100` | 2.26 µs | 1.97 µs | 0.87× | 115% |
| `re.sub.10k` | 185.51 µs | 116.70 µs | 0.63× | 159% |
| `re.split.100` | 2.82 µs | 2.02 µs | 0.72× | 139% |
| `re.split.10k` | 188.57 µs | 116.16 µs | 0.62× | 162% |
| `re.compile_cached.10k` | 1.30 ms | 2.05 ms | 1.58× | 63% |
| `re.match_log.10k` | 3.21 ms | 4.77 ms | 1.48× | 67% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 23 ns | 32 ns | 1.41× | 71% |
| `bytes.join.100` | 642 ns | 472 ns | 0.74× | 136% |
| `bytes.join.10k` | 71.15 µs | 38.04 µs | 0.53× | 187% |
| `bytes.repeat.100` | 53 ns | 81 ns | 1.52× | 66% |
| `bytes.repeat.10k` | 236 ns | 1.71 µs | 7.25× | 14% |
| `bytes.repeat.100k` | 2.84 µs | 7.33 µs | 2.58× | 39% |
| `bytes.slice.1` | 31 ns | 37 ns | 1.20× | 83% |
| `bytes.slice.100` | 51 ns | 47 ns | 0.91× | 109% |
| `bytes.slice.10k` | 201 ns | 648 ns | 3.21× | 31% |
| `bytes.index.100k` | 3.12 ms | 1.42 ms | 0.46× | 220% |
| `bytes.iter.100` | 1.49 µs | 1.75 µs | 1.17× | 85% |
| `bytes.iter.10k` | 153.43 µs | 170.74 µs | 1.11× | 90% |
| `bytes.iter.100k` | 1.56 ms | 1.70 ms | 1.09× | 92% |
| `bytes.sum.100` | 249 ns | 45 ns | 0.18× | 552% |
| `bytes.sum.10k` | 18.96 µs | 1.08 µs | 0.06× | 1763% |
| `bytes.sum.100k` | 186.28 µs | 9.62 µs | 0.05× | 1937% |
| `bytes.find_last.100` | 44 ns | 41 ns | 0.93× | 108% |
| `bytes.find_last.10k` | 1.24 µs | 367 ns | 0.30× | 338% |
| `bytes.find_last.100k` | 11.48 µs | 3.14 µs | 0.27× | 365% |
| `bytes.hex.100` | 76 ns | 94 ns | 1.24× | 81% |
| `bytes.hex.10k` | 4.16 µs | 3.76 µs | 0.90× | 111% |
| `bytes.hex.100k` | 40.41 µs | 30.24 µs | 0.75× | 134% |
| `bytes.fromhex.100` | 153 ns | 129 ns | 0.84× | 119% |
| `bytes.fromhex.10k` | 7.15 µs | 6.92 µs | 0.97× | 103% |
| `bytes.fromhex.100k` | 69.66 µs | 64.31 µs | 0.92× | 108% |
| `bytes.split.1` | 49 ns | 74 ns | 1.51× | 66% |
| `bytes.split.100` | 1.47 µs | 1.47 µs | 1.00× | 100% |
| `bytes.split.10k` | 183.69 µs | 305.52 µs | 1.66× | 60% |
| `bytes.replace.100` | 79 ns | 80 ns | 1.01× | 99% |
| `bytes.replace.10k` | 3.36 µs | 2.30 µs | 0.69× | 146% |
| `bytes.replace.100k` | 32.86 µs | 19.32 µs | 0.59× | 170% |
| `bytes.from_list.1` | 37 ns | 42 ns | 1.15× | 87% |
| `bytes.from_list.100` | 167 ns | 147 ns | 0.88× | 114% |
| `bytes.from_list.10k` | 10.62 µs | 9.50 µs | 0.89× | 112% |
| `int.to_bytes.100k` | 4.43 ms | 6.89 ms | 1.55× | 64% |
| `int.from_bytes.100k` | 7.40 ms | 2.98 ms | 0.40× | 248% |
| `bytearray.append.1` | 101 ns | 130 ns | 1.29× | 78% |
| `bytearray.append.100` | 1.55 µs | 1.93 µs | 1.25× | 80% |
| `bytearray.append.10k` | 169.38 µs | 172.82 µs | 1.02× | 98% |
| `bytearray.extend.100` | 89 ns | 129 ns | 1.45× | 69% |
| `bytearray.extend.10k` | 3.20 µs | 3.99 µs | 1.25× | 80% |
| `bytearray.index.100k` | 3.22 ms | 1.42 ms | 0.44× | 227% |
| `bytearray.iter.100` | 1.52 µs | 1.75 µs | 1.15× | 87% |
| `bytearray.iter.10k` | 156.60 µs | 170.37 µs | 1.09× | 92% |
| `memoryview.iter.10k` | 171.91 µs | 172.38 µs | 1.00× | 100% |
| `memoryview.iter.100k` | 1.75 ms | 1.72 ms | 0.98× | 102% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 15.48 ms | 8.22 ms | 0.53× | 188% |
| `list.from_range.1` | 66 ns | 93 ns | 1.40× | 71% |
| `list.from_range.100` | 253 ns | 234 ns | 0.93× | 108% |
| `list.from_range.10k` | 124.30 µs | 9.49 µs | 0.08× | 1309% |
| `list.from_range.100k` | 1.29 ms | 104.52 µs | 0.08× | 1231% |
| `list.append.1` | 83 ns | 114 ns | 1.38× | 72% |
| `list.append.100` | 1.11 µs | 2.08 µs | 1.88× | 53% |
| `list.append.10k` | 198.93 µs | 172.65 µs | 0.87× | 115% |
| `list.append.100k` | 1.96 ms | 1.88 ms | 0.96× | 104% |
| `list.compr.1` | 65 ns | 94 ns | 1.45× | 69% |
| `list.compr.100` | 1.30 µs | 1.62 µs | 1.25× | 80% |
| `list.compr.10k` | 319.79 µs | 137.58 µs | 0.43× | 232% |
| `list.compr.100k` | 3.15 ms | 1.56 ms | 0.50× | 201% |
| `list.compr_cond.100` | 2.22 µs | 2.47 µs | 1.11× | 90% |
| `list.compr_cond.10k` | 374.31 µs | 218.76 µs | 0.58× | 171% |
| `list.extend.100` | 116 ns | 196 ns | 1.68× | 59% |
| `list.extend.10k` | 10.71 µs | 9.16 µs | 0.85× | 117% |
| `list.extend.100k` | 139.25 µs | 91.91 µs | 0.66× | 152% |
| `list.iter.100` | 1.19 µs | 200 ns | 0.17× | 596% |
| `list.iter.10k` | 123.03 µs | 15.70 µs | 0.13× | 784% |
| `list.iter.100k` | 1.48 ms | 155.67 µs | 0.11× | 950% |
| `list.sum.100` | 272 ns | 53 ns | 0.19× | 517% |
| `list.sum.10k` | 21.15 µs | 1.80 µs | 0.09× | 1172% |
| `list.sum.100k` | 209.84 µs | 16.62 µs | 0.08× | 1262% |
| `list.index.100` | 3.50 ms | 1.97 ms | 0.56× | 178% |
| `list.index.10k` | 4.27 ms | 2.03 ms | 0.47× | 211% |
| `list.slice_copy.100` | 104 ns | 117 ns | 1.13× | 89% |
| `list.slice_copy.10k` | 10.80 µs | 3.67 µs | 0.34× | 294% |
| `list.slice_copy.100k` | 139.29 µs | 39.35 µs | 0.28× | 354% |
| `list.slice_step.100` | 64 ns | 165 ns | 2.60× | 38% |
| `list.slice_step.10k` | 7.80 µs | 5.03 µs | 0.64× | 155% |
| `list.slice_step.100k` | 114.55 µs | 55.07 µs | 0.48× | 208% |
| `list.stack.100k` | 3.47 ms | 3.12 ms | 0.90× | 111% |
| `list.insert0.1` | 89 ns | 122 ns | 1.38× | 73% |
| `list.insert0.100` | 1.91 µs | 2.80 µs | 1.47× | 68% |
| `list.insert0.1k` | 59.20 µs | 47.32 µs | 0.80× | 125% |
| `list.pop0.1` | 39 ns | 63 ns | 1.62× | 62% |
| `list.pop0.100` | 2.57 µs | 3.13 µs | 1.22× | 82% |
| `list.pop0.1k` | 47.69 µs | 51.51 µs | 1.08× | 93% |
| `list.del0.1` | 63 ns | 115 ns | 1.82× | 55% |
| `list.del0.100` | 1.36 µs | 3.05 µs | 2.25× | 44% |
| `list.del0.1k` | 38.04 µs | 51.15 µs | 1.34× | 74% |
| `list.in_last.1` | 2.45 ms | 2.64 ms | 1.08× | 93% |
| `list.in_last.100` | 365.54 µs | 74.81 µs | 0.20× | 489% |
| `list.in_last.10k` | 315.79 µs | 38.56 µs | 0.12× | 819% |
| `list.in_miss.1` | 2.16 ms | 2.66 ms | 1.23× | 81% |
| `list.in_miss.100` | 353.08 µs | 66.38 µs | 0.19× | 532% |
| `list.in_miss.10k` | 306.98 µs | 38.56 µs | 0.13× | 796% |
| `list.index_method.100` | 407.64 µs | 43.69 µs | 0.11× | 933% |
| `list.index_method.10k` | 380.01 µs | 16.68 µs | 0.04× | 2279% |
| `list.count.100` | 392.80 µs | 40.81 µs | 0.10× | 962% |
| `list.count.10k` | 361.11 µs | 16.56 µs | 0.05× | 2181% |
| `list.reverse_slice.100` | 123 ns | 229 ns | 1.86× | 54% |
| `list.reverse_slice.10k` | 10.79 µs | 9.64 µs | 0.89× | 112% |
| `list.reverse_slice.100k` | 139.81 µs | 95.26 µs | 0.68× | 147% |
| `list.reverse.100` | 116 ns | 144 ns | 1.24× | 81% |
| `list.reverse.10k` | 12.02 µs | 6.49 µs | 0.54× | 185% |
| `list.reverse.100k` | 169.31 µs | 81.67 µs | 0.48× | 207% |
| `list.sort_int.1` | 72 ns | 147 ns | 2.05× | 49% |
| `list.sort_int.100` | 1.44 µs | 2.97 µs | 2.06× | 49% |
| `list.sort_int.10k` | 709.66 µs | 584.56 µs | 0.82× | 121% |
| `list.sort_float.100` | 1.15 µs | 2.96 µs | 2.58× | 39% |
| `list.sort_float.10k` | 671.94 µs | 604.50 µs | 0.90× | 111% |
| `list.sort_str.100` | 2.22 µs | 4.90 µs | 2.20× | 45% |
| `list.sort_str.1k` | 53.05 µs | 78.09 µs | 1.47× | 68% |
| `list.sort_presorted.100` | 265 ns | 1.09 µs | 4.10× | 24% |
| `list.sort_presorted.10k` | 22.52 µs | 73.62 µs | 3.27× | 31% |
| `list.sort_revsorted.100` | 297 ns | 1.11 µs | 3.72× | 27% |
| `list.sort_revsorted.10k` | 26.18 µs | 76.01 µs | 2.90× | 34% |
| `list.sort_key_lambda.100` | 4.10 µs | 4.79 µs | 1.17× | 86% |
| `list.sort_key_lambda.1k` | 57.29 µs | 59.61 µs | 1.04× | 96% |
| `list.sort_key_tuple.100` | 3.44 µs | 5.06 µs | 1.47× | 68% |
| `list.sort_key_tuple.1k` | 46.86 µs | 61.76 µs | 1.32× | 76% |
| `list.sort_key_itemgetter.100` | 2.19 µs | 7.88 µs | 3.59× | 28% |
| `list.sort_key_itemgetter.1k` | 34.38 µs | 89.36 µs | 2.60× | 38% |
| `list.sort_inplace.100` | 1.41 µs | 2.22 µs | 1.57× | 64% |
| `list.sort_inplace.10k` | 708.26 µs | 536.13 µs | 0.76× | 132% |
| `list.min_max.100` | 1.00 ms | 233.68 µs | 0.23× | 430% |
| `list.min_max.10k` | 916.78 µs | 162.88 µs | 0.18× | 563% |
| `list.min_max.100k` | 915.55 µs | 161.39 µs | 0.18× | 567% |
| `list.map_lambda.100` | 2.35 µs | 4.12 µs | 1.76× | 57% |
| `list.map_lambda.10k` | 309.96 µs | 367.07 µs | 1.18× | 84% |
| `list.compr_call.100` | 2.31 µs | 3.48 µs | 1.51× | 66% |
| `list.compr_call.10k` | 350.35 µs | 316.52 µs | 0.90× | 111% |
| `list.filter.100` | 988 ns | 1.29 µs | 1.31× | 76% |
| `list.filter.10k` | 99.92 µs | 110.76 µs | 1.11× | 90% |
| `list.filter.100k` | 1.01 ms | 1.13 ms | 1.12× | 90% |
| `list.zip.100` | 1.89 µs | 1.76 µs | 0.93× | 108% |
| `list.zip.10k` | 344.35 µs | 377.71 µs | 1.10× | 91% |
| `list.enumerate.100` | 1.65 µs | 1.82 µs | 1.11× | 90% |
| `list.enumerate.10k` | 449.44 µs | 378.39 µs | 0.84× | 119% |
| `list.copy.100` | 118 ns | 131 ns | 1.11× | 90% |
| `list.copy.10k` | 10.76 µs | 3.97 µs | 0.37× | 271% |
| `list.copy.100k` | 139.09 µs | 55.44 µs | 0.40× | 251% |
| `list.mul.100` | 115 ns | 155 ns | 1.35× | 74% |
| `list.mul.10k` | 3.46 µs | 3.33 µs | 0.96× | 104% |
| `list.mul.100k` | 33.11 µs | 26.36 µs | 0.80× | 126% |
| `list.unpack10.100k` | 3.01 ms | 2.65 ms | 0.88× | 113% |
| `list.starargs10.100k` | 8.41 ms | 13.50 ms | 1.60× | 62% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 7.80 ms | 5.47 ms | 0.70× | 143% |
| `tuple.build.1` | 23 ns | 53 ns | 2.31× | 43% |
| `tuple.build.100` | 125 ns | 129 ns | 1.03× | 97% |
| `tuple.build.10k` | 13.42 µs | 5.85 µs | 0.44× | 229% |
| `tuple.unpack5.100k` | 2.37 ms | 1.96 ms | 0.83× | 121% |
| `tuple.index.100k` | 2.38 ms | 1.30 ms | 0.55× | 182% |
| `tuple.iter.100` | 1.18 µs | 201 ns | 0.17× | 587% |
| `tuple.iter.10k` | 122.54 µs | 15.66 µs | 0.13× | 783% |
| `tuple.iter.100k` | 1.47 ms | 155.54 µs | 0.11× | 946% |
| `tuple.sum.100` | 243 ns | 52 ns | 0.21× | 467% |
| `tuple.sum.10k` | 20.64 µs | 1.91 µs | 0.09× | 1081% |
| `tuple.sum.100k` | 214.91 µs | 17.75 µs | 0.08× | 1211% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.21 ms | 13.98 ms | 1.52× | 66% |
| `dict.build_int.1` | 75 ns | 118 ns | 1.57× | 64% |
| `dict.build_int.100` | 1.66 µs | 3.55 µs | 2.13× | 47% |
| `dict.build_int.10k` | 252.98 µs | 403.90 µs | 1.60× | 63% |
| `dict.build_int.100k` | 2.85 ms | 4.58 ms | 1.61× | 62% |
| `dict.build_str.1` | 57 ns | 103 ns | 1.82× | 55% |
| `dict.build_str.100` | 1.67 µs | 3.88 µs | 2.32× | 43% |
| `dict.build_str.10k` | 223.51 µs | 475.84 µs | 2.13× | 47% |
| `dict.build_str.100k` | 3.27 ms | 5.26 ms | 1.61× | 62% |
| `dict.get_int.1` | 3.29 ms | 2.73 ms | 0.83× | 120% |
| `dict.get_int.100` | 3.30 ms | 2.99 ms | 0.91× | 110% |
| `dict.get_int.10k` | 3.93 ms | 3.31 ms | 0.84× | 119% |
| `dict.get_str.1` | 3.15 ms | 2.46 ms | 0.78× | 128% |
| `dict.get_str.100` | 3.28 ms | 3.20 ms | 0.98× | 102% |
| `dict.get_str.10k` | 4.41 ms | 3.48 ms | 0.79× | 127% |
| `dict.in_miss.1` | 2.55 ms | 2.90 ms | 1.14× | 88% |
| `dict.in_miss.100` | 3.05 ms | 2.93 ms | 0.96× | 104% |
| `dict.in_miss.10k` | 4.83 ms | 3.04 ms | 0.63× | 159% |
| `dict.get_default.1` | 3.47 ms | 4.84 ms | 1.40× | 72% |
| `dict.get_default.100` | 4.00 ms | 4.94 ms | 1.24× | 81% |
| `dict.get_default.10k` | 5.28 ms | 5.07 ms | 0.96× | 104% |
| `dict.set_overwrite.1` | 2.51 ms | 2.31 ms | 0.92× | 108% |
| `dict.set_overwrite.100` | 26.52 µs | 29.99 µs | 1.13× | 88% |
| `dict.set_overwrite.10k` | 334 ns | 490 ns | 1.47× | 68% |
| `dict.del_add.1` | 164 ns | 268 ns | 1.64× | 61% |
| `dict.del_add.100` | 3.26 µs | 5.47 µs | 1.68× | 60% |
| `dict.del_add.10k` | 540.79 µs | 607.78 µs | 1.12× | 89% |
| `dict.iter_keys.1` | 34 ns | 44 ns | 1.30× | 77% |
| `dict.iter_keys.100` | 1.42 µs | 1.02 µs | 0.72× | 140% |
| `dict.iter_keys.10k` | 140.87 µs | 96.92 µs | 0.69× | 145% |
| `dict.iter_keys.100k` | 1.41 ms | 967.18 µs | 0.68× | 146% |
| `dict.iter_values.100` | 1.38 µs | 1.10 µs | 0.79× | 126% |
| `dict.iter_values.10k` | 135.51 µs | 104.56 µs | 0.77× | 130% |
| `dict.iter_values.100k` | 1.58 ms | 1.05 ms | 0.66× | 151% |
| `dict.iter_items.100` | 1.60 µs | 1.48 µs | 0.93× | 108% |
| `dict.iter_items.10k` | 167.72 µs | 141.06 µs | 0.84× | 119% |
| `dict.iter_items.100k` | 1.92 ms | 1.41 ms | 0.74× | 136% |
| `dict.items_list.1` | 8.75 ms | 11.25 ms | 1.29× | 78% |
| `dict.items_list.100` | 1.28 ms | 1.47 ms | 1.15× | 87% |
| `dict.items_list.10k` | 2.09 ms | 2.24 ms | 1.08× | 93% |
| `dict.keys_list.1` | 7.49 ms | 9.42 ms | 1.26× | 79% |
| `dict.keys_list.100` | 225.96 µs | 200.99 µs | 0.89× | 112% |
| `dict.keys_list.10k` | 170.41 µs | 115.93 µs | 0.68× | 147% |
| `dict.compr.1` | 79 ns | 108 ns | 1.37× | 73% |
| `dict.compr.100` | 2.31 µs | 2.76 µs | 1.19× | 84% |
| `dict.compr.10k` | 377.59 µs | 353.37 µs | 0.94× | 107% |
| `dict.zip.1` | 16.81 ms | 19.12 ms | 1.14× | 88% |
| `dict.zip.100` | 1.75 ms | 1.58 ms | 0.90× | 111% |
| `dict.zip.10k` | 2.30 ms | 1.85 ms | 0.80× | 124% |
| `dict.fromkeys.1` | 11.27 ms | 10.48 ms | 0.93× | 107% |
| `dict.fromkeys.100` | 1.29 ms | 876.07 µs | 0.68× | 147% |
| `dict.fromkeys.10k` | 1.75 ms | 1.28 ms | 0.73× | 137% |
| `dict.copy.1` | 51 ns | 78 ns | 1.54× | 65% |
| `dict.copy.100` | 211 ns | 237 ns | 1.12× | 89% |
| `dict.copy.10k` | 17.14 µs | 54.00 µs | 3.15× | 32% |
| `dict.copy.100k` | 330.59 µs | 471.99 µs | 1.43× | 70% |
| `dict.update.1` | 7.37 ms | 8.71 ms | 1.18× | 85% |
| `dict.update.100` | 230.71 µs | 243.21 µs | 1.05× | 95% |
| `dict.update.10k` | 175.33 µs | 582.08 µs | 3.32× | 30% |
| `dict.merge_bar.1` | 6.30 ms | 10.97 ms | 1.74× | 57% |
| `dict.merge_bar.100` | 1.12 ms | 1.69 ms | 1.51× | 66% |
| `dict.merge_bar.10k` | 1.23 ms | 1.93 ms | 1.57× | 64% |
| `dict.setdefault.100` | 3.71 µs | 7.88 µs | 2.12× | 47% |
| `dict.setdefault.1k` | 42.04 µs | 73.41 µs | 1.75× | 57% |
| `dict.pop.1` | 8.30 ms | 13.16 ms | 1.59× | 63% |
| `dict.pop.100` | 2.52 ms | 3.57 ms | 1.42× | 71% |
| `dict.pop.10k` | 2.82 ms | 3.98 ms | 1.41× | 71% |
| `dict.nested_access.100k` | 3.65 ms | 2.39 ms | 0.66× | 153% |
| `dict.wordcount.100` | 2.92 µs | 6.53 µs | 2.24× | 45% |
| `dict.wordcount.10k` | 273.10 µs | 440.23 µs | 1.61× | 62% |
| `dict.len.100k` | 2.84 ms | 1.79 ms | 0.63× | 159% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 8.49 ms | 15.25 ms | 1.80× | 56% |
| `set.build.1` | 90 ns | 170 ns | 1.89× | 53% |
| `set.build.100` | 1.37 µs | 3.70 µs | 2.70× | 37% |
| `set.build.10k` | 220.32 µs | 414.21 µs | 1.88× | 53% |
| `set.build.100k` | 2.31 ms | 4.57 ms | 1.98× | 51% |
| `set.from_list.100` | 521 ns | 1.13 µs | 2.18× | 46% |
| `set.from_list.10k` | 156.05 µs | 164.00 µs | 1.05× | 95% |
| `set.from_list.100k` | 1.62 ms | 1.63 ms | 1.00× | 100% |
| `set.in_int.1` | 3.23 ms | 3.22 ms | 1.00× | 100% |
| `set.in_int.100` | 3.19 ms | 3.46 ms | 1.09× | 92% |
| `set.in_int.10k` | 3.99 ms | 3.79 ms | 0.95× | 105% |
| `set.in_miss.1` | 2.59 ms | 3.03 ms | 1.17× | 85% |
| `set.in_miss.100` | 2.59 ms | 3.18 ms | 1.23× | 81% |
| `set.in_miss.10k` | 3.36 ms | 3.30 ms | 0.98× | 102% |
| `set.in_str.100` | 3.28 ms | 3.58 ms | 1.09× | 92% |
| `set.in_str.10k` | 4.17 ms | 3.77 ms | 0.90× | 111% |
| `set.discard_half.100` | 1.22 ms | 2.56 ms | 2.09× | 48% |
| `set.discard_half.10k` | 1.07 ms | 2.86 ms | 2.67× | 37% |
| `set.iter.100` | 1.51 µs | 859 ns | 0.57× | 176% |
| `set.iter.10k` | 147.68 µs | 82.68 µs | 0.56× | 179% |
| `set.iter.100k` | 1.72 ms | 827.73 µs | 0.48× | 208% |
| `set.union.1` | 5.85 ms | 14.42 ms | 2.46× | 41% |
| `set.union.100` | 816.50 µs | 1.85 ms | 2.27× | 44% |
| `set.union.10k` | 1.05 ms | 1.77 ms | 1.69× | 59% |
| `set.intersection.1` | 5.75 ms | 14.71 ms | 2.56× | 39% |
| `set.intersection.100` | 631.57 µs | 1.36 ms | 2.15× | 46% |
| `set.intersection.10k` | 770.33 µs | 1.36 ms | 1.77× | 57% |
| `set.difference.1` | 5.00 ms | 12.43 ms | 2.49× | 40% |
| `set.difference.100` | 507.26 µs | 1.44 ms | 2.84× | 35% |
| `set.difference.10k` | 693.00 µs | 1.35 ms | 1.95× | 51% |
| `set.compr.100` | 1.43 µs | 2.93 µs | 2.04× | 49% |
| `set.compr.10k` | 302.51 µs | 314.10 µs | 1.04× | 96% |
| `set.dedupe.100` | 479.96 µs | 1.11 ms | 2.32× | 43% |
| `set.dedupe.10k` | 1.06 ms | 1.44 ms | 1.36× | 73% |
| `set.list.100` | 358.82 µs | 152.99 µs | 0.43× | 235% |
| `set.list.10k` | 275.04 µs | 67.48 µs | 0.25× | 408% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.27 µs | 142 ns | 0.11× | 892% |
| `range.for.10k` | 179.58 µs | 8.00 µs | 0.04× | 2246% |
| `range.for.100k` | 2.03 ms | 78.60 µs | 0.04× | 2578% |
| `range.sum.100` | 302 ns | 66 ns | 0.22× | 455% |
| `range.sum.10k` | 87.55 µs | 163 ns | 0.00× | 53811% |
| `range.sum.100k` | 890.78 µs | 163 ns | 0.00× | 545154% |
| `range.index.100k` | 4.54 ms | 2.02 ms | 0.44× | 225% |
| `gen.func.100` | 1.24 µs | 3.03 µs | 2.44× | 41% |
| `gen.func.10k` | 166.98 µs | 246.55 µs | 1.48× | 68% |
| `gen.func.100k` | 1.68 ms | 2.49 ms | 1.48× | 68% |
| `gen.exp.100` | 2.00 µs | 3.07 µs | 1.53× | 65% |
| `gen.exp.10k` | 258.50 µs | 250.94 µs | 0.97× | 103% |
| `gen.exp.100k` | 2.90 ms | 2.92 ms | 1.01× | 100% |
| `gen.yield_from.100` | 1.19 µs | 4.25 µs | 3.56× | 28% |
| `gen.yield_from.10k` | 158.34 µs | 325.42 µs | 2.06× | 49% |
| `gen.yield_from.100k` | 1.59 ms | 3.22 ms | 2.03× | 49% |
| `gen.pipeline.100` | 2.05 µs | 3.86 µs | 1.88× | 53% |
| `gen.pipeline.10k` | 303.14 µs | 284.55 µs | 0.94× | 107% |
| `gen.pipeline.100k` | 3.05 ms | 2.93 ms | 0.96× | 104% |
| `gen.map_lambda.100` | 2.08 µs | 3.61 µs | 1.73× | 58% |
| `gen.map_lambda.10k` | 244.30 µs | 340.50 µs | 1.39× | 72% |
| `gen.map_lambda.100k` | 2.45 ms | 3.44 ms | 1.40× | 71% |
| `gen.filter_lambda.100` | 2.07 µs | 3.38 µs | 1.63× | 61% |
| `gen.filter_lambda.10k` | 196.31 µs | 317.60 µs | 1.62× | 62% |
| `gen.filter_lambda.100k` | 1.97 ms | 3.24 ms | 1.64× | 61% |
| `iter.next.100` | 1.96 µs | 2.32 µs | 1.18× | 84% |
| `iter.next.10k` | 248.86 µs | 224.78 µs | 0.90× | 111% |
| `iter.next.100k` | 2.75 ms | 2.24 ms | 0.82× | 123% |
| `iter.enumerate.100` | 1.93 µs | 1.89 µs | 0.98× | 102% |
| `iter.enumerate.10k` | 281.51 µs | 180.84 µs | 0.64× | 156% |
| `iter.enumerate.100k` | 3.09 ms | 1.80 ms | 0.58× | 171% |
| `iter.zip.100` | 2.14 µs | 2.14 µs | 1.00× | 100% |
| `iter.zip.10k` | 246.07 µs | 204.56 µs | 0.83× | 120% |
| `iter.zip.100k` | 2.71 ms | 2.04 ms | 0.75× | 133% |
| `iter.pairwise.100` | 2.53 µs | 6.17 µs | 2.44× | 41% |
| `iter.pairwise.10k` | 245.45 µs | 563.94 µs | 2.30× | 44% |
| `iter.pairwise.100k` | 2.70 ms | 6.00 ms | 2.22× | 45% |
| `itertools.chain.100` | 738 ns | 1.37 µs | 1.86× | 54% |
| `itertools.chain.10k` | 53.72 µs | 84.86 µs | 1.58× | 63% |
| `itertools.chain.100k` | 548.90 µs | 847.55 µs | 1.54× | 65% |
| `itertools.accumulate.100` | 1.21 µs | 896 ns | 0.74× | 134% |
| `itertools.accumulate.10k` | 123.12 µs | 75.77 µs | 0.62× | 162% |
| `itertools.islice_count.100` | 524 ns | 974 ns | 1.86× | 54% |
| `itertools.islice_count.10k` | 98.18 µs | 76.38 µs | 0.78× | 129% |
| `itertools.islice_count.100k` | 997.28 µs | 753.06 µs | 0.76× | 132% |
| `itertools.repeat.100` | 306 ns | 498 ns | 1.63× | 61% |
| `itertools.repeat.10k` | 18.92 µs | 36.22 µs | 1.91× | 52% |
| `itertools.repeat.100k` | 185.88 µs | 359.97 µs | 1.94× | 52% |
| `itertools.permutations.6` | 20.89 µs | 41.06 µs | 1.97× | 51% |
| `itertools.permutations.8` | 1.23 ms | 2.19 ms | 1.78× | 56% |
| `itertools.combinations.12` | 12.39 µs | 26.60 µs | 2.15× | 47% |
| `itertools.combinations.20` | 112.88 µs | 239.57 µs | 2.12× | 47% |
| `itertools.product.10` | 21.45 µs | 50.70 µs | 2.36× | 42% |
| `itertools.product.30` | 550.87 µs | 1.31 ms | 2.38× | 42% |
| `itertools.groupby.100` | 10.12 µs | 22.94 µs | 2.27× | 44% |
| `itertools.groupby.1k` | 107.91 µs | 228.67 µs | 2.12× | 47% |
| `iter.reversed.100` | 271 ns | 417 ns | 1.54× | 65% |
| `iter.reversed.10k` | 21.11 µs | 32.26 µs | 1.53× | 65% |
| `iter.reversed.100k` | 209.46 µs | 318.23 µs | 1.52× | 66% |
| `iter.starmap.100` | 2.53 µs | 3.93 µs | 1.55× | 64% |
| `iter.starmap.10k` | 248.61 µs | 367.17 µs | 1.48× | 68% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.49 ms | 2.97 ms | 1.19× | 84% |
| `call.args3.100k` | 4.22 ms | 4.23 ms | 1.00× | 100% |
| `call.kwargs.100k` | 4.95 ms | 5.67 ms | 1.15× | 87% |
| `call.default.100k` | 4.52 ms | 4.73 ms | 1.05× | 96% |
| `call.varargs.100k` | 5.09 ms | 5.78 ms | 1.14× | 88% |
| `call.varkw.100k` | 8.02 ms | 12.29 ms | 1.53× | 65% |
| `call.mixed.100k` | 10.43 ms | 15.07 ms | 1.45× | 69% |
| `call.lambda_inline.100k` | 6.35 ms | 5.41 ms | 0.85× | 117% |
| `call.lambda_precall.100k` | 3.52 ms | 2.74 ms | 0.78× | 129% |
| `call.closure.100k` | 3.73 ms | 2.94 ms | 0.79× | 127% |
| `call.closure2.100k` | 4.51 ms | 3.70 ms | 0.82× | 122% |
| `call.higher_order.100k` | 4.37 ms | 5.48 ms | 1.25× | 80% |
| `call.builtin_len.100k` | 2.44 ms | 1.97 ms | 0.81× | 124% |
| `call.builtin_isinstance.100k` | 2.77 ms | 3.16 ms | 1.14× | 88% |
| `call.from_list.100k` | 4.01 ms | 3.03 ms | 0.75× | 133% |
| `call.partial.100k` | 5.58 ms | 4.26 ms | 0.76× | 131% |
| `call.lru_cache_hit.100k` | 4.28 ms | 3.64 ms | 0.85× | 118% |
| `call.recursion_fib.20` | 372.30 µs | 507.08 µs | 1.36× | 73% |
| `call.recursion_fib.25` | 4.11 ms | 5.72 ms | 1.39× | 72% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 5.53 µs | 9.66 µs | 1.75× | 57% |
| `class.create.10k` | 802.29 µs | 1.09 ms | 1.36× | 74% |
| `class.attr_get.100k` | 2.54 ms | 2.47 ms | 0.97× | 103% |
| `class.attr_set.100k` | 987.31 µs | 1.54 ms | 1.56× | 64% |
| `class.getattr.100k` | 3.10 ms | 4.36 ms | 1.41× | 71% |
| `class.setattr.100k` | 2.38 ms | 3.88 ms | 1.63× | 61% |
| `class.method_noargs.100k` | 3.15 ms | 4.25 ms | 1.35× | 74% |
| `class.method_args.100k` | 3.72 ms | 3.86 ms | 1.04× | 97% |
| `class.method_other.100k` | 3.63 ms | 5.74 ms | 1.58× | 63% |
| `class.property_get.100k` | 2.61 ms | 3.59 ms | 1.37× | 73% |
| `class.property_set.100k` | 3.36 ms | 3.74 ms | 1.11× | 90% |
| `class.slots_create.100` | 5.54 µs | 8.66 µs | 1.56× | 64% |
| `class.slots_create.10k` | 609.87 µs | 851.48 µs | 1.40× | 72% |
| `class.slots_get.100k` | 1.99 ms | 1.63 ms | 0.82× | 122% |
| `class.inherit_create_call.100` | 10.08 µs | 16.76 µs | 1.66× | 60% |
| `class.inherit_create_call.10k` | 1.13 ms | 1.67 ms | 1.47× | 68% |
| `class.inherit_super_call.100k` | 5.49 ms | 9.43 ms | 1.72× | 58% |
| `class.dunder_add.100k` | 10.11 ms | 19.48 ms | 1.93× | 52% |
| `class.dunder_getitem.100k` | 3.34 ms | 3.87 ms | 1.16× | 86% |
| `class.dunder_len.100k` | 3.82 ms | 5.02 ms | 1.31× | 76% |
| `class.dunder_iter.10k` | 883.05 µs | 3.58 ms | 4.06× | 25% |
| `class.dunder_repr.10k` | 1.41 ms | 2.08 ms | 1.48× | 68% |
| `class.dunder_str.10k` | 1.50 ms | 2.18 ms | 1.46× | 69% |
| `class.dunder_eq.100k` | 5.12 ms | 9.36 ms | 1.83× | 55% |
| `class.dunder_call.100k` | 4.62 ms | 4.89 ms | 1.06× | 95% |
| `class.dunder_contains.100k` | 4.24 ms | 6.29 ms | 1.48× | 67% |
| `class.classmethod.100k` | 5.56 ms | 3.75 ms | 0.67× | 148% |
| `class.staticmethod.100k` | 4.59 ms | 3.88 ms | 0.85× | 118% |
| `class.isinstance.100k` | 2.78 ms | 3.53 ms | 1.27× | 79% |
| `class.dataclass_create.100` | 13.83 µs | 19.99 µs | 1.45× | 69% |
| `class.dataclass_create.10k` | 1.42 ms | 1.96 ms | 1.39× | 72% |
| `class.dataclass_get.100k` | 2.06 ms | 1.63 ms | 0.79× | 127% |
| `class.namedtuple_create.100` | 23.55 µs | 40.97 µs | 1.74× | 57% |
| `class.namedtuple_create.10k` | 2.40 ms | 4.04 ms | 1.68× | 59% |
| `class.namedtuple_get.100k` | 2.54 ms | 1.63 ms | 0.64× | 156% |
| `class.bind_and_call.100k` | 3.12 ms | 4.26 ms | 1.36× | 73% |
| `class.bound_method.100k` | 3.09 ms | 3.67 ms | 1.19× | 84% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 3.29 ms | 371.59 µs | 0.11× | 884% |
| `var.global_read.100k` | 1.92 ms | 421.16 µs | 0.22× | 455% |
| `var.global_write.100k` | 1.46 ms | 1.20 ms | 0.82× | 122% |
| `var.module_attr.100k` | 2.38 ms | 3.17 ms | 1.33× | 75% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 2.43 ms | 1.17 ms | 0.48× | 207% |
| `flow.for_pass.100k` | 892.16 µs | 81.94 µs | 0.09× | 1089% |
| `flow.if_elif8.100k` | 3.78 ms | 1.19 ms | 0.31× | 318% |
| `flow.ternary.100k` | 2.48 ms | 468.42 µs | 0.19× | 530% |
| `flow.short_circuit.100k` | 2.68 ms | 404.00 µs | 0.15× | 663% |
| `flow.chained_cmp.100k` | 2.52 ms | 2.91 ms | 1.16× | 86% |
| `flow.break_continue.100k` | 2.07 ms | 1.58 ms | 0.76× | 131% |
| `flow.nested_loop.100x1k` | 1.71 ms | 84.36 µs | 0.05× | 2029% |
| `exc.try_no_exc.100k` | 1.93 ms | 1.36 ms | 0.70× | 142% |
| `exc.try_finally.100k` | 1.93 ms | 1.34 ms | 0.69× | 144% |
| `exc.try_else.100k` | 2.00 ms | 1.56 ms | 0.78× | 128% |
| `exc.raise_valueerror.10k` | 887.78 µs | 1.84 ms | 2.07× | 48% |
| `exc.zero_division.10k` | 1.14 ms | 1.75 ms | 1.54× | 65% |
| `exc.keyerror.10k` | 904.35 µs | 2.90 ms | 3.20× | 31% |
| `exc.indexerror.10k` | 897.50 µs | 1.70 ms | 1.89× | 53% |
| `exc.typeerror.10k` | 1.74 ms | 2.47 ms | 1.42× | 71% |
| `exc.raise_custom.10k` | 1.07 ms | 1.83 ms | 1.71× | 59% |
| `exc.exc_args.10k` | 1.05 ms | 1.96 ms | 1.86× | 54% |
| `exc.with_class.100k` | 4.58 ms | 7.97 ms | 1.74× | 57% |
| `exc.with_contextmanager.10k` | 4.46 ms | 8.32 ms | 1.87× | 54% |
| `exc.assert.100k` | 1.23 ms | 1.16 ms | 0.94× | 106% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.48 µs | 3.19 µs | 1.29× | 78% |
| `deque.push_popleft.10k` | 300.60 µs | 306.40 µs | 1.02× | 98% |
| `deque.push_popleft.100k` | 3.31 ms | 3.09 ms | 0.93× | 107% |
| `deque.append.100` | 1.05 µs | 2.61 µs | 2.50× | 40% |
| `deque.append.10k` | 197.16 µs | 226.52 µs | 1.15× | 87% |
| `deque.append.100k` | 2.00 ms | 2.10 ms | 1.05× | 95% |
| `defaultdict.group.100` | 3.88 µs | 7.36 µs | 1.90× | 53% |
| `defaultdict.group.10k` | 328.10 µs | 357.71 µs | 1.09× | 92% |
| `counter.count.100` | 2.06 µs | 2.92 µs | 1.42× | 71% |
| `counter.count.10k` | 160.20 µs | 103.56 µs | 0.65× | 155% |
| `counter.most_common.100` | 5.28 µs | 3.56 µs | 0.67× | 149% |
| `counter.most_common.10k` | 169.70 µs | 105.53 µs | 0.62× | 161% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 7.85 µs | 7.61 µs | 0.97× | 103% |
| `heapq.push_pop.1k` | 134.90 µs | 118.69 µs | 0.88× | 114% |
| `heapq.push_pop.10k` | 1.78 ms | 1.48 ms | 0.83× | 120% |
| `heapq.heapify.100` | 901 ns | 688 ns | 0.76× | 131% |
| `heapq.heapify.1k` | 9.45 µs | 5.99 µs | 0.63× | 158% |
| `heapq.heapify.10k` | 161.56 µs | 115.96 µs | 0.72× | 139% |
| `heapq.nlargest10.100` | 3.44 µs | 450 ns | 0.13× | 763% |
| `heapq.nlargest10.1k` | 10.98 µs | 1.55 µs | 0.14× | 708% |
| `heapq.nlargest10.10k` | 70.25 µs | 10.75 µs | 0.15× | 654% |
| `bisect.insort.100` | 3.53 µs | 5.70 µs | 1.61× | 62% |
| `bisect.insort.1k` | 90.04 µs | 109.33 µs | 1.21× | 82% |
| `bisect.insort.10k` | 3.35 ms | 3.90 ms | 1.16× | 86% |
| `bisect.bisect_left.1k` | 1.02 ms | 714.95 µs | 0.70× | 143% |
| `bisect.bisect_left.10k` | 1.42 ms | 911.18 µs | 0.64× | 155% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.17 µs | 1.15 µs | 0.98× | 102% |
| `array.build_int.10k` | 97.81 µs | 89.83 µs | 0.92× | 109% |
| `array.build_int.100k` | 947.13 µs | 819.50 µs | 0.87× | 116% |
| `array.build_float.100` | 1.06 µs | 947 ns | 0.89× | 112% |
| `array.build_float.10k` | 92.86 µs | 69.15 µs | 0.74× | 134% |
| `array.build_float.100k` | 918.17 µs | 652.99 µs | 0.71× | 141% |
| `array.iter.100` | 2.48 µs | 3.05 µs | 1.23× | 81% |
| `array.iter.10k` | 287.04 µs | 274.75 µs | 0.96× | 104% |
| `array.iter.100k` | 3.06 ms | 2.68 ms | 0.87× | 114% |
| `array.index.100k` | 3.75 ms | 2.26 ms | 0.60× | 166% |
| `array.store.100` | 1.99 µs | 3.09 µs | 1.55× | 65% |
| `array.store.10k` | 228.62 µs | 286.31 µs | 1.25× | 80% |
| `array.store.100k` | 2.28 ms | 2.66 ms | 1.17× | 86% |
| `struct.pack.100k` | 7.63 ms | 19.73 ms | 2.59× | 39% |
| `struct.unpack.100k` | 5.43 ms | 11.87 ms | 2.19× | 46% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 10.36 ms | 10.21 ms | 0.99× | 101% |
| `datetime.strptime.1k` | 2.49 ms | 4.52 ms | 1.81× | 55% |
| `datetime.add_timedelta.100k` | 4.55 ms | 6.19 ms | 1.36× | 74% |
| `datetime.diff.100k` | 4.88 ms | 5.93 ms | 1.21× | 82% |
| `datetime.fromisoformat.10k` | 603.39 µs | 670.82 µs | 1.11× | 90% |
| `datetime.isoformat.100k` | 30.47 ms | 22.68 ms | 0.74× | 134% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 1.07 ms | 1.10 ms | 1.03× | 97% |
| `decimal.mul.10k` | 1.08 ms | 1.11 ms | 1.02× | 98% |
| `decimal.div.10k` | 1.22 ms | 3.87 ms | 3.17× | 32% |
| `fraction.add.1k` | 250.45 µs | 659.76 µs | 2.63× | 38% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 656 ns | 2.09 µs | 3.19× | 31% |
| `hashlib.sha256.100k` | 39.15 µs | 40.85 µs | 1.04× | 96% |
| `hashlib.md5.1k` | 1.13 µs | 2.49 µs | 2.20× | 45% |
| `hashlib.md5.100k` | 85.97 µs | 87.44 µs | 1.02× | 98% |
| `hashlib.sha1.1k` | 632 ns | 2.03 µs | 3.20× | 31% |
| `hashlib.sha1.100k` | 35.15 µs | 36.67 µs | 1.04× | 96% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 716 ns | 535 ns | 0.75× | 134% |
| `base64.encode.100k` | 54.38 µs | 6.11 µs | 0.11× | 890% |
| `base64.decode.1k` | 741 ns | 558 ns | 0.75× | 133% |
| `base64.decode.100k` | 54.06 µs | 9.09 µs | 0.17× | 595% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 3.81 µs | 4.27 µs | 1.12× | 89% |
| `zlib.compress.100k` | 170.09 µs | 112.31 µs | 0.66× | 151% |
| `zlib.decompress.1k` | 763 ns | 2.03 µs | 2.66× | 38% |
| `zlib.decompress.100k` | 39.80 µs | 41.25 µs | 1.04× | 96% |
| `zlib.crc32.1k` | 604 ns | 126 ns | 0.21× | 480% |
| `zlib.crc32.100k` | 53.47 µs | 2.55 µs | 0.05× | 2093% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 4.42 ms | 4.58 ms | 1.04× | 97% |
| `random.randint.100k` | 10.61 ms | 5.10 ms | 0.48× | 208% |
| `random.shuffle.1k` | 8.82 ms | 238.90 µs | 0.03× | 3690% |
| `random.shuffle.10k` | 88.41 ms | 2.39 ms | 0.03× | 3695% |
| `random.choice.10k` | 1.32 ms | 448.88 µs | 0.34× | 295% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 1.61 ms | 51.98 µs | 0.03× | 3096% |
| `statistics.mean.100k` | 148.89 ms | 5.04 ms | 0.03× | 2955% |
| `statistics.median.1k` | 184.78 µs | 436.74 µs | 2.36× | 42% |
| `statistics.median.100k` | 91.45 ms | 75.67 ms | 0.83× | 121% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 18.34 µs | 45.95 µs | 2.51× | 40% |
| `csv.writerows.10k` | 2.17 ms | 4.77 ms | 2.20× | 45% |
| `csv.reader.100` | 16.10 µs | 33.47 µs | 2.08× | 48% |
| `csv.reader.10k` | 1.73 ms | 3.40 ms | 1.96× | 51% |
| `copy.copy_list.100` | 143 ns | 242 ns | 1.69× | 59% |
| `copy.copy_list.10k` | 10.74 µs | 8.63 µs | 0.80× | 125% |
| `copy.copy_list.100k` | 139.35 µs | 94.34 µs | 0.68× | 148% |
| `copy.deepcopy_list.100` | 132.51 µs | 183.88 µs | 1.39× | 72% |
| `copy.deepcopy_list.10k` | 13.79 ms | 20.22 ms | 1.47× | 68% |
| `copy.deepcopy_records.100` | 110.47 µs | 175.50 µs | 1.59× | 63% |
| `copy.deepcopy_records.10k` | 11.70 ms | 19.86 ms | 1.70× | 59% |
| `io.stringio_write.100` | 2.26 µs | 7.31 µs | 3.23× | 31% |
| `io.stringio_write.10k` | 184.65 µs | 650.15 µs | 3.52× | 28% |
| `io.bytesio_write.100` | 2.06 µs | 3.82 µs | 1.85× | 54% |
| `io.bytesio_write.10k` | 204.94 µs | 341.50 µs | 1.67× | 60% |
| `io.stringio_iter.100` | 8.07 µs | 10.02 µs | 1.24× | 80% |
| `io.stringio_iter.1k` | 84.28 µs | 94.99 µs | 1.13× | 89% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.41 µs | 2.42 µs | 0.71× | 141% |
| `json.dumps_ints.10k` | 193.98 µs | 128.71 µs | 0.66× | 151% |
| `json.dumps_ints.100k` | 1.95 ms | 1.40 ms | 0.72× | 139% |
| `json.loads_ints.100` | 3.52 µs | 1.30 µs | 0.37× | 271% |
| `json.loads_ints.10k` | 349.60 µs | 85.41 µs | 0.24× | 409% |
| `json.loads_ints.100k` | 3.83 ms | 830.47 µs | 0.22× | 461% |
| `json.dumps_floats.10k` | 2.61 ms | 430.62 µs | 0.17× | 606% |
| `json.dumps_floats.100k` | 26.34 ms | 4.34 ms | 0.16× | 607% |
| `json.loads_floats.10k` | 1.35 ms | 169.40 µs | 0.13× | 799% |
| `json.loads_floats.100k` | 13.54 ms | 1.83 ms | 0.14× | 739% |
| `json.dumps_strs.100` | 4.41 µs | 2.78 µs | 0.63× | 158% |
| `json.dumps_strs.10k` | 282.73 µs | 160.04 µs | 0.57× | 177% |
| `json.loads_strs.100` | 3.33 µs | 3.01 µs | 0.91× | 110% |
| `json.loads_strs.10k` | 285.32 µs | 338.63 µs | 1.19× | 84% |
| `json.dumps_records.100` | 55.24 µs | 26.33 µs | 0.48× | 210% |
| `json.dumps_records.10k` | 5.32 ms | 2.62 ms | 0.49× | 203% |
| `json.loads_records.100` | 47.06 µs | 36.13 µs | 0.77× | 130% |
| `json.loads_records.10k` | 5.63 ms | 5.24 ms | 0.93× | 107% |
| `json.dumps_dict.100` | 6.40 µs | 3.67 µs | 0.57× | 174% |
| `json.dumps_dict.10k` | 493.07 µs | 256.66 µs | 0.52× | 192% |
| `json.dumps_dict.100k` | 5.23 ms | 2.70 ms | 0.52× | 194% |
| `json.loads_dict.100` | 8.45 µs | 4.70 µs | 0.56× | 180% |
| `json.loads_dict.10k` | 997.60 µs | 551.88 µs | 0.55× | 181% |
| `json.loads_dict.100k` | 15.70 ms | 6.05 ms | 0.39× | 260% |
| `json.dumps_cjk_text.1k` | 3.24 µs | 3.92 µs | 1.21× | 83% |
| `json.dumps_cjk_text.10k` | 25.77 µs | 28.82 µs | 1.12× | 89% |
| `json.loads_cjk_text.1k` | 5.59 µs | 2.61 µs | 0.47× | 214% |
| `json.loads_cjk_text.10k` | 46.28 µs | 21.89 µs | 0.47× | 211% |
| `json.dumps_ascii_text.1k` | 1.68 µs | 972 ns | 0.58× | 173% |
| `json.dumps_ascii_text.100k` | 109.57 µs | 8.88 µs | 0.08× | 1233% |
| `json.loads_ascii_text.1k` | 1.17 µs | 635 ns | 0.54× | 184% |
| `json.loads_ascii_text.100k` | 49.41 µs | 25.37 µs | 0.51× | 195% |
| `json.dumps_indent_records.100` | 57.96 µs | 30.77 µs | 0.53× | 188% |
| `json.dumps_indent_records.10k` | 5.64 ms | 3.04 ms | 0.54× | 185% |
| `json.dumps_sortkeys_dict.10k` | 985.61 µs | 1.64 ms | 1.67× | 60% |
| `json.roundtrip_records.100` | 102.39 µs | 62.71 µs | 0.61× | 163% |
| `json.roundtrip_records.10k` | 10.97 ms | 7.80 ms | 0.71× | 141% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 70.36 µs | 66.51 µs | 0.95× | 106% |
| `ser.dumps_ints.100k` | 703.57 µs | 682.04 µs | 0.97× | 103% |
| `ser.loads_ints.10k` | 150.31 µs | 46.71 µs | 0.31× | 322% |
| `ser.loads_ints.100k` | 1.61 ms | 480.95 µs | 0.30× | 334% |
| `ser.dumps_floats.100k` | 857.04 µs | 433.45 µs | 0.51× | 198% |
| `ser.loads_floats.100k` | 1.63 ms | 379.74 µs | 0.23× | 429% |
| `ser.dumps_strs.10k` | 217.88 µs | 107.58 µs | 0.49× | 203% |
| `ser.loads_strs.10k` | 187.51 µs | 347.18 µs | 1.85× | 54% |
| `ser.dumps_dict.10k` | 273.52 µs | 181.63 µs | 0.66× | 151% |
| `ser.dumps_dict.100k` | 4.11 ms | 1.88 ms | 0.46× | 219% |
| `ser.loads_dict.10k` | 563.14 µs | 597.33 µs | 1.06× | 94% |
| `ser.loads_dict.100k` | 7.63 ms | 6.28 ms | 0.82× | 121% |
| `ser.dumps_bytes.65k` | 1.29 µs | 2.79 µs | 2.15× | 46% |
| `ser.dumps_bytes.1M` | 18.47 µs | 41.52 µs | 2.25× | 44% |
| `ser.loads_bytes.65k` | 1.25 µs | 2.81 µs | 2.25× | 44% |
| `ser.loads_bytes.1M` | 18.48 µs | 41.60 µs | 2.25× | 44% |
| `ser.dumps_records.1k` | 171.13 µs | 151.78 µs | 0.89× | 113% |
| `ser.dumps_records.10k` | 2.03 ms | 1.68 ms | 0.83× | 121% |
| `ser.loads_records.1k` | 268.31 µs | 460.21 µs | 1.72× | 58% |
| `ser.loads_records.10k` | 3.35 ms | 4.69 ms | 1.40× | 71% |
| `ser.dumps_tuple.100k` | 520.82 µs | 694.93 µs | 1.33× | 75% |
| `ser.loads_tuple.100k` | 1.55 ms | 396.68 µs | 0.26× | 391% |
| `ser.dumps_bigints.1k` | 29.46 µs | 33.92 µs | 1.15× | 87% |
| `ser.loads_bigints.1k` | 22.02 µs | 28.26 µs | 1.28× | 78% |
| `ser.dumps_smalllists.10k` | 525.79 µs | 433.01 µs | 0.82× | 121% |
| `ser.loads_smalllists.10k` | 1.30 ms | 612.25 µs | 0.47× | 212% |
| `ser.dumps_instances.1k` | 391.37 µs | 142.32 µs | 0.36× | 275% |
| `ser.dumps_instances.10k` | 4.61 ms | 1.48 ms | 0.32× | 313% |
| `ser.loads_instances.1k` | 153.43 µs | 253.93 µs | 1.66× | 60% |
| `ser.loads_instances.10k` | 2.24 ms | 2.64 ms | 1.18× | 85% |
| `ser.dumps_small` | 471 ns | 399 ns | 0.85× | 118% |
| `ser.loads_small` | 564 ns | 514 ns | 0.91× | 110% |
| `ser.dumps_deep200` | 4.10 µs | 3.19 µs | 0.78× | 129% |
| `ser.loads_deep200` | 13.60 µs | 5.76 µs | 0.42× | 236% |
| `ser.roundtrip_records.1k` | 444.53 µs | 620.02 µs | 1.39× | 72% |
| `ser.roundtrip_records.10k` | 5.46 ms | 6.43 ms | 1.18× | 85% |
| `ser.roundtrip_bytes.1M` | 45.17 µs | 89.56 µs | 1.98× | 50% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 147.43 µs | 122.47 µs | 0.83× | 120% |
| `file.write_text.10k` | 1.17 ms | 988.96 µs | 0.85× | 118% |
| `file.read_text.1k` | 11.15 µs | 11.38 µs | 1.02× | 98% |
| `file.read_text.10k` | 99.53 µs | 83.22 µs | 0.84× | 120% |
| `file.readlines.1k` | 20.66 µs | 16.78 µs | 0.81× | 123% |
| `file.readlines.10k` | 185.04 µs | 158.93 µs | 0.86× | 116% |
| `file.write_bin.1k` | 124.19 µs | 108.74 µs | 0.88× | 114% |
| `file.write_bin.10k` | 895.42 µs | 877.55 µs | 0.98× | 102% |
| `file.read_bin.1k` | 4.47 µs | 10.06 µs | 2.25× | 44% |
| `file.read_bin.10k` | 30.20 µs | 68.38 µs | 2.26× | 44% |
| `file.iter_lines.1k` | 20.46 µs | 17.97 µs | 0.88× | 114% |
| `file.iter_lines.10k` | 184.64 µs | 156.61 µs | 0.85× | 118% |
| `file.print_to_file.1k` | 674.90 µs | 370.86 µs | 0.55× | 182% |
| `file.print_to_file.10k` | 3.79 ms | 3.28 ms | 0.87× | 116% |

### 4.28 functools（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `functools.reduce.100` | 1.63 µs | 2.15 µs | 1.32× | 76% |
| `functools.reduce.10k` | 167.59 µs | 211.91 µs | 1.26× | 79% |
| `functools.reduce.100k` | 1.80 ms | 2.11 ms | 1.18× | 85% |
| `functools.cmp_to_key.100` | 21.04 µs | 28.84 µs | 1.37× | 73% |
| `functools.cmp_to_key.1k` | 327.48 µs | 422.81 µs | 1.29× | 77% |

### 4.29 operator（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `operator.add.10k` | 385.17 µs | 277.14 µs | 0.72× | 139% |
| `operator.add.100k` | 4.15 ms | 2.85 ms | 0.69× | 145% |
| `operator.itemgetter.10k` | 633.30 µs | 1.02 ms | 1.61× | 62% |
| `operator.itemgetter.100k` | 6.37 ms | 10.25 ms | 1.61× | 62% |

### 4.30 string（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `string.template.1k` | 751.50 µs | 682.06 µs | 0.91× | 110% |
| `string.template.10k` | 7.55 ms | 6.83 ms | 0.90× | 111% |
| `string.capwords.10k` | 3.83 ms | 7.22 ms | 1.88× | 53% |
| `string.capwords.100k` | 38.95 ms | 73.14 ms | 1.88× | 53% |

### 4.31 textwrap（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 86.49 µs | 142.94 µs | 1.65× | 61% |
| `textwrap.wrap.10k` | 834.67 µs | 1.42 ms | 1.70× | 59% |
| `textwrap.fill.1k` | 86.81 µs | 142.71 µs | 1.64× | 61% |
| `textwrap.fill.10k` | 836.19 µs | 1.42 ms | 1.70× | 59% |

### 4.32 difflib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `difflib.ratio.200` | 36.95 µs | 62.76 µs | 1.70× | 59% |
| `difflib.ratio.2k` | 390.40 µs | 516.46 µs | 1.32× | 76% |

### 4.33 urllib.parse（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 15.74 ms | 31.05 ms | 1.97× | 51% |
| `urllib.parse.urlparse.100k` | 157.20 ms | 311.77 ms | 1.98× | 50% |
| `urllib.parse.urlencode.10k` | 29.28 ms | 34.00 ms | 1.16× | 86% |
| `urllib.parse.urlencode.100k` | 295.93 ms | 339.66 ms | 1.15× | 87% |
| `urllib.parse.quote.10k` | 26.16 ms | 5.17 ms | 0.20× | 506% |
| `urllib.parse.quote.100k` | 260.27 ms | 51.97 ms | 0.20× | 501% |
| `urllib.parse.parse_qs.10k` | 31.02 ms | 37.82 ms | 1.22× | 82% |
| `urllib.parse.parse_qs.100k` | 305.46 ms | 379.63 ms | 1.24× | 80% |

### 4.34 ipaddress（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 14.89 ms | 9.72 ms | 0.65× | 153% |
| `ipaddress.parse.100k` | 150.75 ms | 97.95 ms | 0.65× | 154% |
| `ipaddress.contains.10k` | 894.45 µs | 1.12 ms | 1.26× | 80% |
| `ipaddress.contains.100k` | 8.98 ms | 11.28 ms | 1.26× | 80% |

### 4.35 fnmatch（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 1.91 ms | 1.96 ms | 1.03× | 97% |
| `fnmatch.fnmatchcase.100k` | 19.12 ms | 19.86 ms | 1.04× | 96% |

### 4.36 shlex（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `shlex.split.10k` | 66.43 ms | 94.74 ms | 1.43× | 70% |
| `shlex.split.100k` | 660.36 ms | 952.06 ms | 1.44× | 69% |

### 4.37 configparser（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `configparser.read_string.100` | 4.34 ms | 979.40 µs | 0.23× | 444% |
| `configparser.read_string.1k` | 43.84 ms | 9.75 ms | 0.22× | 450% |
| `configparser.get.10k` | 47.04 ms | 41.39 ms | 0.88× | 114% |
| `configparser.get.100k` | 472.23 ms | 413.99 ms | 0.88× | 114% |

### 4.38 tomllib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tomllib.loads.100` | 3.65 ms | 5.75 ms | 1.57× | 64% |
| `tomllib.loads.1k` | 36.53 ms | 57.47 ms | 1.57× | 64% |

### 4.39 hmac（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hmac.sha256.1k` | 1.51 µs | 2.35 µs | 1.56× | 64% |
| `hmac.sha256.100k` | 40.08 µs | 40.98 µs | 1.02× | 98% |

### 4.40 binascii（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 514 ns | 890 ns | 1.73× | 58% |
| `binascii.hexlify.100k` | 40.47 µs | 47.75 µs | 1.18× | 85% |
| `binascii.unhexlify.1k` | 523 ns | 1.16 µs | 2.22× | 45% |
| `binascii.unhexlify.100k` | 42.62 µs | 59.22 µs | 1.39× | 72% |
| `binascii.a2b_base64.1k` | 668 ns | 700 ns | 1.05× | 95% |
| `binascii.a2b_base64.100k` | 53.98 µs | 13.43 µs | 0.25× | 402% |

### 4.41 uuid（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 1.34 ms | 3.71 ms | 2.78× | 36% |
| `uuid.uuid5.10k` | 13.50 ms | 36.91 ms | 2.73× | 37% |
| `uuid.parse.10k` | 6.61 ms | 12.88 ms | 1.95× | 51% |
| `uuid.parse.100k` | 66.35 ms | 128.92 ms | 1.94× | 51% |

### 4.42 gzip（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `gzip.compress.1k` | 4.45 µs | 5.09 µs | 1.14× | 87% |
| `gzip.compress.100k` | 204.24 µs | 95.56 µs | 0.47× | 214% |
| `gzip.decompress.1k` | 2.01 µs | 2.14 µs | 1.06× | 94% |
| `gzip.decompress.100k` | 73.86 µs | 45.79 µs | 0.62× | 161% |

### 4.43 pathlib/posixpath（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 20.83 ms | 21.04 ms | 1.01× | 99% |
| `pathlib.pure_ops.100k` | 210.06 ms | 211.06 ms | 1.00× | 100% |
| `posixpath.normpath.10k` | 691.00 µs | 11.04 ms | 16.0× | 6% |
| `posixpath.normpath.100k` | 6.93 ms | 110.67 ms | 16.0× | 6% |

### 4.44 pprint（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pprint.pformat.100` | 649.90 µs | 1.23 ms | 1.89× | 53% |
| `pprint.pformat.1k` | 6.41 ms | 12.12 ms | 1.89× | 53% |

### 4.45 colorsys（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 4.91 ms | 5.77 ms | 1.17× | 85% |
| `colorsys.hsv_rgb.100k` | 49.42 ms | 57.85 ms | 1.17× | 85% |

### 4.46 quopri（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `quopri.encode.1k` | 4.03 µs | 6.49 µs | 1.61× | 62% |
| `quopri.encode.100k` | 385.51 µs | 605.18 µs | 1.57× | 64% |
| `quopri.decode.1k` | 677 ns | 1.56 µs | 2.30× | 43% |
| `quopri.decode.100k` | 49.70 µs | 101.12 µs | 2.03× | 49% |

### 4.47 email（3 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `email.parseaddr.10k` | 57.99 ms | 20.10 ms | 0.35× | 288% |
| `email.parseaddr.100k` | 577.32 ms | 201.38 ms | 0.35× | 287% |
| `email.parser.1k` | 7.98 ms | 19.98 ms | 2.50× | 40% |

### 4.48 html（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `html.escape.10k` | 19.72 ms | 3.52 ms | 0.18× | 561% |
| `html.escape.100k` | 196.46 ms | 35.36 ms | 0.18× | 556% |

### 4.49 math（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `math.gcd.10k` | 630.59 µs | 716.22 µs | 1.14× | 88% |
| `math.gcd.100k` | 6.31 ms | 7.14 ms | 1.13× | 88% |
| `math.isqrt.10k` | 544.61 µs | 472.69 µs | 0.87× | 115% |
| `math.isqrt.100k` | 5.61 ms | 4.72 ms | 0.84× | 119% |
| `math.factorial.10k` | 2.57 ms | 3.01 ms | 1.17× | 85% |
| `math.factorial.100k` | 25.47 ms | 30.24 ms | 1.19× | 84% |
| `math.comb.10k` | 593.35 µs | 823.06 µs | 1.39× | 72% |
| `math.comb.100k` | 6.02 ms | 8.24 ms | 1.37× | 73% |

### 4.50 sqlite3（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 77.23 µs | 202.17 µs | 2.62× | 38% |
| `sqlite3.memory_crud.1k` | 508.65 µs | 1.75 ms | 3.44× | 29% |

### 4.51 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 3.13 ms | 2.29 ms | 0.73× | 136% |
| `utf8.cjk_len.100k` | 3.21 ms | 2.33 ms | 0.73× | 138% |
| `utf8.cjk_index10k.10k` | 5.35 ms | 4.93 ms | 0.92× | 109% |
| `utf8.cjk_index_neg.10k` | 6.00 ms | 5.16 ms | 0.86× | 116% |
| `utf8.cjk_step.10k` | 74.88 µs | 201.15 µs | 2.69× | 37% |
| `utf8.cjk_reverse.10k` | 481.91 µs | 1.02 ms | 2.12× | 47% |
| `utf8.cjk_rfind.100k` | 174.25 µs | 755.02 µs | 4.33× | 23% |
| `utf8.cjk_in.10k` | 2.99 ms | 3.50 ms | 1.17× | 85% |
| `utf8.cjk_count.100k` | 1.36 ms | 2.60 ms | 1.91× | 52% |
| `utf8.cjk_replace.10k` | 51.75 µs | 441.16 µs | 8.53× | 12% |
| `utf8.cjk_split.100k` | 33.24 ms | 44.70 ms | 1.34× | 74% |
| `utf8.cjk_join.10k` | 8.17 ms | 5.23 ms | 0.64× | 156% |
| `utf8.cjk_upper.10k` | 13.73 ms | 28.55 ms | 2.08× | 48% |
| `utf8.cjk_lower.10k` | 8.23 ms | 11.62 ms | 1.41× | 71% |
| `utf8.cjk_startswith.100k` | 2.32 ms | 3.23 ms | 1.39× | 72% |
| `utf8.cjk_iter_ord.10k` | 27.48 ms | 7.40 ms | 0.27× | 371% |
| `utf8.cjk_cmp.10k` | 1.89 ms | 6.62 ms | 3.50× | 29% |
| `utf8.cjk_hash.100k` | 4.12 ms | 3.36 ms | 0.82× | 122% |
| `utf8.cjk_index.100k` | 4.84 ms | 4.54 ms | 0.94× | 107% |
| `utf8.cjk_slice.1k` | 120 ns | 386 ns | 3.20× | 31% |
| `utf8.cjk_slice.10k` | 309 ns | 2.11 µs | 6.82× | 15% |
| `utf8.cjk_iter.10k` | 206.00 µs | 409.64 µs | 1.99× | 50% |
| `utf8.cjk_iter.100k` | 2.08 ms | 4.08 ms | 1.97× | 51% |
| `utf8.cjk_find.10k` | 266 ns | 242 ns | 0.91× | 110% |
| `utf8.cjk_find.100k` | 266 ns | 248 ns | 0.93× | 107% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：无（本次没有可用的 PyLua 基线 JSON）。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | — | 105.28 µs | — |
| `thread.spawn_join.10` | — | 242.30 µs | — |
| `thread.spawn_join.100` | — | 7.66 ms | — |
| `thread.spawn_join_seq.1` | — | 105.38 µs | — |
| `thread.spawn_join_seq.10` | — | 1.05 ms | — |
| `thread.spawn_join_seq.100` | — | 10.52 ms | — |
| `thread.spawn_join_args.1` | — | 106.07 µs | — |
| `thread.spawn_join_args.10` | — | 246.13 µs | — |
| `thread.spawn_join_args.100` | — | 7.04 ms | — |
| `thread.cpu_parallel.1` | — | 539.43 µs | — |
| `thread.cpu_parallel.2` | — | 550.63 µs | — |
| `thread.cpu_parallel.4` | — | 590.61 µs | — |
| `thread.cpu_parallel.8` | — | 1.27 ms | — |
| `thread.cpu_pool.1` | — | 438.87 µs | — |
| `thread.cpu_pool.2` | — | 443.74 µs | — |
| `thread.cpu_pool.4` | — | 457.62 µs | — |
| `thread.cpu_pool.8` | — | 1.06 ms | — |
| `thread.channel_copy.int.1000msgs` | — | 611.31 µs | — |
| `thread.channel_copy.str1k.100msgs` | — | 86.66 µs | — |
| `thread.channel_copy.bytes64k.20msgs` | — | 80.38 µs | — |
| `thread.channel_copy.list10k.20msgs` | — | 1.40 ms | — |
| `thread.channel_copy.dict10k.20msgs` | — | 12.37 ms | — |
| `thread.channel_copy.recs1k.10msgs` | — | 4.63 ms | — |
| `thread.sharedq_enq.1k.1000msgs` | — | 59.40 µs | — |
| `thread.sharedq_deq.1k.1000msgs` | — | 86.37 µs | — |
| `thread.sharedq_bytes.1k.1000msgs` | — | 388.67 µs | — |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | — | 362.10 µs | — |
| `thread.sharedq_enq.65k.20msgs` | — | 28.13 µs | — |
| `thread.sharedq_deq.65k.20msgs` | — | 23.08 µs | — |
| `thread.sharedq_bytes.65k.20msgs` | — | 180.31 µs | — |
| `thread.sharedq_nowait_bytes.65k.20msgs` | — | 177.37 µs | — |
| `thread.sharedq_enq.1M.5msgs` | — | 256.19 µs | — |
| `thread.sharedq_deq.1M.5msgs` | — | 107.69 µs | — |
| `thread.sharedq_bytes.1M.5msgs` | — | 650.96 µs | — |
| `thread.sharedq_nowait_bytes.1M.5msgs` | — | 541.00 µs | — |
| `thread.result_copy.bytes64k` | — | 130.11 µs | — |
| `thread.result_copy.list10k` | — | 339.69 µs | — |
| `thread.result_copy.recs1k` | — | 1.29 ms | — |
| `thread.shared_array_write.1` | — | 3.03 ms | — |
| `thread.shared_array_write.4` | — | 968.63 µs | — |
| `thread.shared_array_read.1` | — | 2.64 ms | — |
| `thread.shared_array_read.4` | — | 772.04 µs | — |
| `thread.pingpong.100` | — | 234.57 µs | — |

## 6. 校验和不一致 / 未通过 / 不支持的用例（0）

| 用例 | 状态 | 说明 |
|---|---|---|

## 7. 复现

```bash
/usr/bin/python3.14 -B benchmarks/vs_cpython/run_compare.py --rounds 2 --reps 3 --target 0.04   # 全量测量（850 个用例），出报告
/usr/bin/python3.14 -B benchmarks/vs_cpython/run_compare.py --smoke                               # 冒烟：快速跑一遍，只报失败
/usr/bin/python3.14 -B benchmarks/vs_cpython/run_compare.py --filter str --rounds 1 --no-report    # 只跑一部分
/usr/bin/python3.14 -B benchmarks/vs_cpython/run_compare.py --baseline none                       # 线程用例不与基线比较（--baseline <json> 指定基线，缺省取 build/tmp 最新）
/usr/bin/python3.14 -B benchmarks/vs_cpython/run_compare.py --from-json build/tmp/compare_2026-12-21.json   # 不重测，用已落盘的结果 JSON 重建 §1–§7（JSON 默认落在 build/tmp，未入库）
build/pylua benchmarks/vs_cpython/bench_suite.py list.append.10k                         # 单独跑一个用例
```

套件在 `benchmarks/vs_cpython/`：`bench_cases_core.py`（内置类型与语言特性）、`bench_cases_lib.py`（标准库 / 序列化 / 文件 IO / 线程）、`bench_cases_modules.py`（functools/operator/string/textwrap/difflib/urllib.parse/ipaddress/fnmatch/shlex/configparser/tomllib/hmac/binascii/uuid/gzip/pathlib/pprint/colorsys/quopri/email/html/math）、`bench_cases_utf8.py`（UTF-8 字符串，CJK 用例先开侧表）定义用例，`bench_kit.py`（注册、数据、运行时适配）、`bench_workers.py`（线程 worker）、`bench_suite.py`（两侧通用的计时 harness）、`run_compare.py`（编排与报告）。同一份源码在两个运行时上运行，差异只在适配层。

## 8. 结论（Linux 首次实测）

> 本节为人工撰写的结论；§1–§7 由 `benchmarks/vs_cpython/run_compare.py` 自动生成。本报告为 PyOnLua 在 Linux x86_64 上的首次完整基准，线程用例没有 Linux 历史基线，§5 只记录本次绝对值。

- **环境**：Intel(R) Core(TM) i5-14600KF（20 逻辑核），Linux 5.14.0-687.58.1.el9_8.x86_64；CPython 3.14.10（GIL 开启、JIT 不可用）；PyLua 0.14.0（VM 28 / ABI 13，release `-O2` + mimalloc，clang 22.1.8）。
- **总体**：850 个用例中 807 个与 CPython 可比（43 个线程用例只跑 PyLua），全部校验和一致、0 个失败。可比用例几何平均耗时比 **0.92×**（PyLua 相对速度约 109%），中位耗时比 **1.08×**；PyLua 更快 360 项，持平（1–1.5×）217 项，慢 1.5–10× 228 项，慢 ≥10× 仅 2 项。
- **明显占优的领域**：
  - JSON 解析/序列化：分组几何平均 **0.49×**（33/37 项更快）。
  - 数值计算：**0.51×**（14/23 项更快，`range.sum.*`、`range.for.*` 等接近 0.00–0.04×）。
  - tuple **0.32×**、base64 **0.32×**、random **0.17×**、statistics **0.22×**、html **0.18×**、heapq/bisect **0.60×**、list **0.72×**、控制流与异常 **0.74×**。
  - 序列化 **0.86×**、bytes **0.86×**、文件 IO **0.97×**、字符串 **1.01×**、函数调用 **1.03×**，与 CPython 基本持平。
- **主要短板**：
  - `posixpath.normpath` 约 **16×**（10k/100k 两项），是唯一 ≥10× 的分组项；`pathlib/posixpath` 分组几何平均 4.01×。
  - UTF-8/CJK 字符串操作偏慢：`utf8.cjk_replace.10k` 8.53×、`utf8.cjk_slice.10k` 6.82×、`utf8.cjk_rfind.100k` 4.33×，分组几何平均 1.52×。
  - 重复构造/小切片：`str.repeat.10k` 7.21×、`bytes.repeat.10k` 7.25×、`str.slice.10k` 3.80×、`str.encode_ascii.10k` 3.42×。
  - 小规模排序与迭代器路径：`list.sort_presorted.100` 4.10×、`class.dunder_iter.10k` 4.06×、`gen.yield_from.100` 3.56×。
  - 其他偏慢分组：uuid 2.32×、decimal 1.72×、hashlib 1.71×、textwrap 1.67×、csv/copy/io 1.66×、set 1.37×、类与对象 1.34×、dict 1.17×。
- **线程（仅 PyLua 绝对值）**：单线程 `spawn_join` 约 **105 µs**，100 线程批量起停 7.66 ms；预启动 4 worker 的 `cpu_pool.4` 约 458 µs，8 worker 约 1.06 ms；`pingpong.100` 往返 235 µs；共享队列 1M 字节 5 条消息端到端约 651 µs。首次 Linux 运行无同平台基线，后续可基于本报告 JSON 做纵向回归。
- **备注**：`file.*` 14 个文件 IO 用例首次运行时因 `TEMP/TMP` 未设置导致临时目录为相对路径而失败，已修正 `run_compare.py` 的临时目录为绝对路径后单独复测并合并进本报告；其余用例均来自同一次 2 轮 × 3 次取最小测量。

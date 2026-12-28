# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-28）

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
| 几何平均耗时比（PyOnLua / CPython） | **0.99×**（相对速度 101%） |
| 中位耗时比 | 1.18× |
| PyLua 更快（<1×） | 313 |
| 持平（1–1.5×） | 233 |
| 慢（1.5–10×） | 261 |
| 很慢（≥10×） | 0 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 124 |
| 0.5–1× | 189 |
| 1–2× | 369 |
| 2–5× | 118 |
| 5–10× | 7 |
| 10–50× | 0 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.59× | 0.79× | 13 | 10 | 0 | 0 |
| 字符串 | 76 | 1.07× | 1.19× | 28 | 48 | 0 | 0 |
| 正则 | 12 | 0.99× | 0.92× | 9 | 3 | 0 | 0 |
| bytes | 46 | 0.93× | 1.10× | 20 | 26 | 0 | 0 |
| list | 99 | 0.72× | 1.02× | 47 | 52 | 0 | 0 |
| tuple | 12 | 0.37× | 0.49× | 9 | 3 | 0 | 0 |
| dict | 71 | 1.21× | 1.18× | 22 | 49 | 0 | 0 |
| set | 36 | 1.18× | 1.22× | 12 | 24 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.09× | 1.64× | 12 | 49 | 0 | 0 |
| 函数调用 | 19 | 1.26× | 1.31× | 6 | 13 | 0 | 0 |
| 类与对象 | 37 | 1.60× | 1.69× | 3 | 34 | 0 | 0 |
| 变量访问 | 4 | 0.55× | 0.89× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.02× | 1.32× | 7 | 14 | 0 | 0 |
| collections | 12 | 1.30× | 1.24× | 2 | 10 | 0 | 0 |
| heapq/bisect | 14 | 0.58× | 0.81× | 13 | 1 | 0 | 0 |
| array/struct | 15 | 1.19× | 1.08× | 6 | 9 | 0 | 0 |
| datetime | 6 | 1.38× | 1.62× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.20× | 2.84× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 3.96× | 4.87× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.54× | 0.89× | 3 | 1 | 0 | 0 |
| zlib | 6 | 1.31× | 1.54× | 3 | 3 | 0 | 0 |
| random | 5 | 0.20× | 0.40× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.20× | 0.98× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.43× | 1.53× | 4 | 13 | 0 | 0 |
| JSON | 37 | 0.57× | 0.67× | 30 | 7 | 0 | 0 |
| 序列化 | 37 | 0.73× | 0.75× | 24 | 13 | 0 | 0 |
| 文件IO | 14 | 1.14× | 1.12× | 3 | 11 | 0 | 0 |
| functools | 5 | 1.53× | 1.52× | 0 | 5 | 0 | 0 |
| operator | 4 | 1.36× | 2.11× | 2 | 2 | 0 | 0 |
| string | 4 | 1.50× | 2.41× | 2 | 2 | 0 | 0 |
| textwrap | 4 | 1.51× | 1.53× | 0 | 4 | 0 | 0 |
| difflib | 2 | 2.10× | 2.16× | 0 | 2 | 0 | 0 |
| urllib.parse | 8 | 0.93× | 1.30× | 2 | 6 | 0 | 0 |
| ipaddress | 4 | 0.93× | 1.27× | 2 | 2 | 0 | 0 |
| fnmatch | 2 | 1.08× | 1.08× | 0 | 2 | 0 | 0 |
| shlex | 2 | 1.38× | 1.39× | 0 | 2 | 0 | 0 |
| configparser | 4 | 0.45× | 0.95× | 4 | 0 | 0 | 0 |
| tomllib | 2 | 1.71× | 1.71× | 0 | 2 | 0 | 0 |
| hmac | 2 | 3.23× | 5.59× | 0 | 2 | 0 | 0 |
| binascii | 6 | 1.04× | 1.33× | 2 | 4 | 0 | 0 |
| uuid | 4 | 2.18× | 2.37× | 0 | 4 | 0 | 0 |
| gzip | 4 | 1.38× | 1.52× | 1 | 3 | 0 | 0 |
| pathlib/posixpath | 4 | 1.59× | 2.34× | 0 | 4 | 0 | 0 |
| pprint | 2 | 1.91× | 1.92× | 0 | 2 | 0 | 0 |
| colorsys | 2 | 1.46× | 1.48× | 0 | 2 | 0 | 0 |
| quopri | 4 | 2.01× | 2.64× | 0 | 4 | 0 | 0 |
| email | 3 | 0.68× | 0.39× | 2 | 1 | 0 | 0 |
| html | 2 | 0.18× | 0.18× | 2 | 0 | 0 | 0 |
| math | 8 | 1.37× | 1.35× | 0 | 8 | 0 | 0 |
| sqlite3 | 2 | 3.21× | 3.47× | 0 | 2 | 0 | 0 |
| utf8字符串比较 | 25 | 1.41× | 1.25× | 7 | 18 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 606.51 µs | 189 ns | 0.00× |
| `range.sum.10k` | 57.92 µs | 192 ns | 0.00× |
| `statistics.mean.100k` | 196.97 ms | 5.92 ms | 0.03× |
| `statistics.mean.1k` | 2.04 ms | 61.58 µs | 0.03× |
| `random.shuffle.10k` | 94.93 ms | 3.09 ms | 0.03× |
| `random.shuffle.1k` | 9.51 ms | 311.89 µs | 0.03× |
| `list.index_method.10k` | 441.95 µs | 15.73 µs | 0.04× |
| `list.count.10k` | 419.12 µs | 16.28 µs | 0.04× |
| `bytes.sum.100k` | 230.56 µs | 11.13 µs | 0.05× |
| `bytes.sum.10k` | 23.60 µs | 1.25 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `utf8.cjk_replace.10k` | 84.03 µs | 520.93 µs | 6.20× |
| `utf8.cjk_slice.10k` | 408 ns | 2.40 µs | 5.88× |
| `hashlib.sha256.100k` | 45.33 µs | 263.36 µs | 5.81× |
| `hmac.sha256.100k` | 47.26 µs | 264.05 µs | 5.59× |
| `hashlib.sha256.1k` | 846 ns | 4.63 µs | 5.47× |
| `bytes.repeat.10k` | 338 ns | 1.82 µs | 5.39× |
| `str.repeat.10k` | 349 ns | 1.83 µs | 5.23× |
| `class.dunder_iter.10k` | 893.71 µs | 4.42 ms | 4.95× |
| `hashlib.sha1.100k` | 40.55 µs | 197.60 µs | 4.87× |
| `hashlib.sha1.1k` | 816 ns | 3.86 µs | 4.73× |
| `bytes.repeat.100k` | 3.25 µs | 14.34 µs | 4.42× |
| `str.repeat.100k` | 3.29 µs | 14.46 µs | 4.40× |
| `decimal.div.10k` | 1.09 ms | 4.73 ms | 4.33× |
| `utf8.cjk_slice.1k` | 118 ns | 452 ns | 3.84× |
| `exc.keyerror.10k` | 872.93 µs | 3.31 ms | 3.79× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.63 ms | 425.82 µs | 0.12× | 852% |
| `int.mul.100k` | 3.44 ms | 458.87 µs | 0.13× | 749% |
| `int.divmod.100k` | 4.09 ms | 603.06 µs | 0.15× | 678% |
| `int.bitops.100k` | 4.91 ms | 610.32 µs | 0.12× | 805% |
| `int.powmod.10k` | 3.65 ms | 2.87 ms | 0.79× | 127% |
| `bigint.mul.10k` | 900.89 µs | 1.52 ms | 1.68× | 59% |
| `bigint.mul1024.1k` | 802.73 µs | 1.07 ms | 1.34× | 75% |
| `bigint.div2048d1024.1k` | 2.91 ms | 3.44 ms | 1.18× | 85% |
| `bigint.to_str1024.1k` | 2.37 ms | 5.28 ms | 2.23× | 45% |
| `bigint.from_str1024.1k` | 1.20 ms | 2.06 ms | 1.71× | 59% |
| `float.add.100k` | 1.20 ms | 295.60 µs | 0.25× | 407% |
| `float.mul.100k` | 1.82 ms | 409.33 µs | 0.23× | 443% |
| `float.div.100k` | 1.83 ms | 591.21 µs | 0.32× | 310% |
| `float.mixed.100k` | 2.79 ms | 623.53 µs | 0.22× | 447% |
| `float.sqrt.100k` | 3.55 ms | 2.36 ms | 0.67× | 150% |
| `float.trig.10k` | 1.38 ms | 1.05 ms | 0.76× | 132% |
| `int.to_str.10k` | 516.05 µs | 761.47 µs | 1.48× | 68% |
| `int.from_str.10k` | 538.59 µs | 512.90 µs | 0.95× | 105% |
| `float.str.10k` | 2.38 ms | 1.19 ms | 0.50× | 201% |
| `float.fmt_f.10k` | 1.11 ms | 1.33 ms | 1.20× | 83% |
| `float.fmt_3f.10k` | 1.34 ms | 1.94 ms | 1.45× | 69% |
| `float.fmt_e.10k` | 2.32 ms | 2.54 ms | 1.09× | 91% |
| `float.from_str.10k` | 977.98 µs | 999.09 µs | 1.02× | 98% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 230 ns | 364 ns | 1.58× | 63% |
| `str.concat_plus.1k` | 45.17 µs | 85.88 µs | 1.90× | 53% |
| `str.join.1` | 21 ns | 37 ns | 1.80× | 56% |
| `str.join.100` | 596 ns | 637 ns | 1.07× | 94% |
| `str.join.10k` | 51.32 µs | 52.05 µs | 1.01× | 99% |
| `str.join_ints.1` | 64 ns | 133 ns | 2.09× | 48% |
| `str.join_ints.100` | 4.08 µs | 4.27 µs | 1.05× | 96% |
| `str.join_ints.10k` | 380.63 µs | 428.14 µs | 1.12× | 89% |
| `str.repeat.100` | 55 ns | 101 ns | 1.83× | 55% |
| `str.repeat.10k` | 349 ns | 1.83 µs | 5.23× | 19% |
| `str.repeat.100k` | 3.29 µs | 14.46 µs | 4.40× | 23% |
| `str.slice.1` | 23 ns | 33 ns | 1.41× | 71% |
| `str.slice.100` | 35 ns | 59 ns | 1.66× | 60% |
| `str.slice.10k` | 214 ns | 804 ns | 3.76× | 27% |
| `str.index.100k` | 2.71 ms | 2.50 ms | 0.92× | 108% |
| `str.iter.1` | 18 ns | 64 ns | 3.50× | 29% |
| `str.iter.100` | 1.10 µs | 2.93 µs | 2.65× | 38% |
| `str.iter.10k` | 112.71 µs | 281.75 µs | 2.50× | 40% |
| `str.iter.100k` | 1.17 ms | 2.95 ms | 2.53× | 40% |
| `str.iter_ord.100` | 1.02 µs | 776 ns | 0.76× | 131% |
| `str.iter_ord.10k` | 89.52 µs | 63.96 µs | 0.71× | 140% |
| `str.iter_ord.100k` | 920.93 µs | 634.85 µs | 0.69× | 145% |
| `str.find_last.100` | 38 ns | 48 ns | 1.27× | 79% |
| `str.find_last.10k` | 989 ns | 394 ns | 0.40× | 251% |
| `str.find_last.100k` | 9.10 µs | 3.09 µs | 0.34× | 295% |
| `str.find_miss.100` | 36 ns | 46 ns | 1.29× | 78% |
| `str.find_miss.10k` | 988 ns | 411 ns | 0.42× | 241% |
| `str.find_miss.100k` | 8.97 µs | 3.10 µs | 0.35× | 290% |
| `str.count.100` | 67 ns | 55 ns | 0.81× | 123% |
| `str.count.10k` | 4.76 µs | 1.36 µs | 0.29× | 350% |
| `str.count.100k` | 47.00 µs | 12.01 µs | 0.26× | 391% |
| `str.replace.100` | 77 ns | 127 ns | 1.65× | 61% |
| `str.replace.10k` | 3.86 µs | 3.27 µs | 0.85× | 118% |
| `str.replace.100k` | 37.81 µs | 24.18 µs | 0.64× | 156% |
| `str.split_space.100` | 325 ns | 486 ns | 1.50× | 67% |
| `str.split_space.10k` | 30.90 µs | 32.74 µs | 1.06× | 94% |
| `str.split_space.100k` | 286.64 µs | 339.74 µs | 1.19× | 84% |
| `str.split_sep.1` | 40 ns | 90 ns | 2.26× | 44% |
| `str.split_sep.100` | 1.84 µs | 1.96 µs | 1.07× | 94% |
| `str.split_sep.10k` | 155.26 µs | 166.41 µs | 1.07× | 93% |
| `str.splitlines.1` | 73 ns | 100 ns | 1.37× | 73% |
| `str.splitlines.100` | 6.09 µs | 3.27 µs | 0.54× | 186% |
| `str.splitlines.10k` | 722.83 µs | 609.59 µs | 0.84× | 119% |
| `str.upper.100` | 64 ns | 76 ns | 1.20× | 83% |
| `str.upper.10k` | 2.34 µs | 972 ns | 0.42× | 241% |
| `str.upper.100k` | 25.42 µs | 4.22 µs | 0.17× | 603% |
| `str.lower.100` | 61 ns | 78 ns | 1.28× | 78% |
| `str.lower.10k` | 2.11 µs | 952 ns | 0.45× | 222% |
| `str.lower.100k` | 19.80 µs | 4.22 µs | 0.21× | 469% |
| `str.translate.100` | 368 ns | 235 ns | 0.64× | 157% |
| `str.translate.10k` | 5.53 µs | 12.22 µs | 2.21× | 45% |
| `str.cmp.1` | 1.81 ms | 2.46 ms | 1.36× | 74% |
| `str.cmp.100` | 18.69 µs | 32.02 µs | 1.71× | 58% |
| `str.hash.1` | 4.50 ms | 3.84 ms | 0.85× | 117% |
| `str.hash.10` | 472.81 µs | 370.47 µs | 0.78× | 128% |
| `str.hash.100` | 42.86 µs | 37.54 µs | 0.88× | 114% |
| `str.encode_ascii.100` | 41 ns | 73 ns | 1.76× | 57% |
| `str.encode_ascii.10k` | 231 ns | 822 ns | 3.55× | 28% |
| `str.encode_ascii.100k` | 1.83 µs | 3.79 µs | 2.07× | 48% |
| `str.encode_cjk.100` | 178 ns | 94 ns | 0.52× | 191% |
| `str.encode_cjk.10k` | 12.43 µs | 2.53 µs | 0.20× | 491% |
| `str.decode_ascii.100` | 46 ns | 77 ns | 1.67× | 60% |
| `str.decode_ascii.10k` | 522 ns | 849 ns | 1.63× | 62% |
| `str.decode_ascii.100k` | 4.57 µs | 3.87 µs | 0.85× | 118% |
| `str.decode_cjk.100` | 199 ns | 186 ns | 0.93× | 107% |
| `str.decode_cjk.10k` | 14.19 µs | 5.82 µs | 0.41× | 244% |
| `str.fmt_pct.10k` | 2.06 ms | 2.57 ms | 1.25× | 80% |
| `str.fmt_method.10k` | 2.65 ms | 3.41 ms | 1.29× | 78% |
| `str.fstring.10k` | 2.17 ms | 2.52 ms | 1.16× | 86% |
| `str.fstring_align.10k` | 5.25 ms | 6.07 ms | 1.16× | 86% |
| `str.isalpha.100k` | 3.12 ms | 4.53 ms | 1.45× | 69% |
| `str.chr_ord.100k` | 3.42 ms | 3.82 ms | 1.12× | 89% |
| `str.in_list.10k` | 1.30 ms | 1.72 ms | 1.32× | 76% |
| `str.startswith.100k` | 2.22 ms | 3.29 ms | 1.48× | 67% |
| `str.strip.100k` | 3.53 ms | 6.53 ms | 1.85× | 54% |
| `str.zfill_center.10k` | 1.30 ms | 1.75 ms | 1.34× | 75% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.27 µs | 2.94 µs | 0.90× | 111% |
| `re.search_hit.10k` | 340.88 µs | 313.73 µs | 0.92× | 109% |
| `re.search_miss.100` | 2.67 µs | 2.16 µs | 0.81× | 123% |
| `re.search_miss.10k` | 340.80 µs | 308.96 µs | 0.91× | 110% |
| `re.findall.100` | 2.89 µs | 2.69 µs | 0.93× | 108% |
| `re.findall.10k` | 182.45 µs | 179.08 µs | 0.98× | 102% |
| `re.sub.100` | 2.37 µs | 2.50 µs | 1.06× | 95% |
| `re.sub.10k` | 193.61 µs | 157.83 µs | 0.82× | 123% |
| `re.split.100` | 2.75 µs | 2.44 µs | 0.89× | 113% |
| `re.split.10k` | 188.45 µs | 139.29 µs | 0.74× | 135% |
| `re.compile_cached.10k` | 1.25 ms | 2.42 ms | 1.94× | 52% |
| `re.match_log.10k` | 4.16 ms | 6.00 ms | 1.44× | 69% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 21 ns | 37 ns | 1.73× | 58% |
| `bytes.join.100` | 719 ns | 571 ns | 0.79× | 126% |
| `bytes.join.10k` | 298.02 µs | 113.16 µs | 0.38× | 263% |
| `bytes.repeat.100` | 48 ns | 95 ns | 2.00× | 50% |
| `bytes.repeat.10k` | 338 ns | 1.82 µs | 5.39× | 19% |
| `bytes.repeat.100k` | 3.25 µs | 14.34 µs | 4.42× | 23% |
| `bytes.slice.1` | 29 ns | 44 ns | 1.53× | 65% |
| `bytes.slice.100` | 41 ns | 54 ns | 1.30× | 77% |
| `bytes.slice.10k` | 223 ns | 783 ns | 3.51× | 28% |
| `bytes.index.100k` | 2.20 ms | 1.55 ms | 0.70× | 142% |
| `bytes.iter.100` | 1.26 µs | 2.06 µs | 1.63× | 61% |
| `bytes.iter.10k` | 137.66 µs | 203.22 µs | 1.48× | 68% |
| `bytes.iter.100k` | 1.43 ms | 2.01 ms | 1.40× | 71% |
| `bytes.sum.100` | 293 ns | 65 ns | 0.22× | 453% |
| `bytes.sum.10k` | 23.60 µs | 1.25 µs | 0.05× | 1884% |
| `bytes.sum.100k` | 230.56 µs | 11.13 µs | 0.05× | 2071% |
| `bytes.find_last.100` | 42 ns | 47 ns | 1.10× | 91% |
| `bytes.find_last.10k` | 989 ns | 388 ns | 0.39× | 255% |
| `bytes.find_last.100k` | 8.91 µs | 3.14 µs | 0.35× | 284% |
| `bytes.hex.100` | 88 ns | 115 ns | 1.30× | 77% |
| `bytes.hex.10k` | 5.07 µs | 4.63 µs | 0.91× | 110% |
| `bytes.hex.100k` | 48.78 µs | 35.26 µs | 0.72× | 138% |
| `bytes.fromhex.100` | 138 ns | 147 ns | 1.07× | 94% |
| `bytes.fromhex.10k` | 8.87 µs | 8.11 µs | 0.91× | 109% |
| `bytes.fromhex.100k` | 87.28 µs | 74.69 µs | 0.86× | 117% |
| `bytes.split.1` | 39 ns | 88 ns | 2.24× | 45% |
| `bytes.split.100` | 1.56 µs | 1.86 µs | 1.19× | 84% |
| `bytes.split.10k` | 194.03 µs | 401.36 µs | 2.07× | 48% |
| `bytes.replace.100` | 104 ns | 94 ns | 0.91× | 110% |
| `bytes.replace.10k` | 5.02 µs | 2.50 µs | 0.50× | 201% |
| `bytes.replace.100k` | 51.26 µs | 21.52 µs | 0.42× | 238% |
| `bytes.from_list.1` | 47 ns | 51 ns | 1.10× | 91% |
| `bytes.from_list.100` | 328 ns | 175 ns | 0.53× | 187% |
| `bytes.from_list.10k` | 26.53 µs | 12.09 µs | 0.46× | 220% |
| `int.to_bytes.100k` | 4.45 ms | 8.49 ms | 1.91× | 52% |
| `int.from_bytes.100k` | 6.55 ms | 3.33 ms | 0.51× | 197% |
| `bytearray.append.1` | 123 ns | 158 ns | 1.29× | 77% |
| `bytearray.append.100` | 2.10 µs | 2.25 µs | 1.07× | 93% |
| `bytearray.append.10k` | 189.56 µs | 198.88 µs | 1.05× | 95% |
| `bytearray.extend.100` | 110 ns | 161 ns | 1.46× | 69% |
| `bytearray.extend.10k` | 5.40 µs | 4.42 µs | 0.82× | 122% |
| `bytearray.index.100k` | 2.27 ms | 1.53 ms | 0.67× | 148% |
| `bytearray.iter.100` | 1.29 µs | 2.06 µs | 1.60× | 63% |
| `bytearray.iter.10k` | 144.09 µs | 201.87 µs | 1.40× | 71% |
| `memoryview.iter.10k` | 159.23 µs | 202.78 µs | 1.27× | 79% |
| `memoryview.iter.100k` | 1.64 ms | 2.03 ms | 1.24× | 81% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 11.56 ms | 9.09 ms | 0.79× | 127% |
| `list.from_range.1` | 71 ns | 114 ns | 1.60× | 63% |
| `list.from_range.100` | 266 ns | 270 ns | 1.01× | 99% |
| `list.from_range.10k` | 74.00 µs | 10.71 µs | 0.14× | 691% |
| `list.from_range.100k` | 984.01 µs | 115.45 µs | 0.12× | 852% |
| `list.append.1` | 83 ns | 136 ns | 1.63× | 61% |
| `list.append.100` | 1.46 µs | 2.21 µs | 1.51× | 66% |
| `list.append.10k` | 168.61 µs | 176.92 µs | 1.05× | 95% |
| `list.append.100k` | 2.26 ms | 1.92 ms | 0.85× | 117% |
| `list.compr.1` | 72 ns | 106 ns | 1.48× | 68% |
| `list.compr.100` | 1.44 µs | 1.76 µs | 1.22× | 82% |
| `list.compr.10k` | 233.08 µs | 144.52 µs | 0.62× | 161% |
| `list.compr.100k` | 2.86 ms | 1.61 ms | 0.56× | 178% |
| `list.compr_cond.100` | 2.60 µs | 2.66 µs | 1.02× | 98% |
| `list.compr_cond.10k` | 330.50 µs | 231.17 µs | 0.70× | 143% |
| `list.extend.100` | 139 ns | 273 ns | 1.96× | 51% |
| `list.extend.10k` | 12.57 µs | 14.15 µs | 1.13× | 89% |
| `list.extend.100k` | 302.37 µs | 147.63 µs | 0.49× | 205% |
| `list.iter.100` | 1.04 µs | 223 ns | 0.21× | 466% |
| `list.iter.10k` | 107.35 µs | 17.26 µs | 0.16× | 622% |
| `list.iter.100k` | 1.55 ms | 170.21 µs | 0.11× | 910% |
| `list.sum.100` | 287 ns | 57 ns | 0.20× | 504% |
| `list.sum.10k` | 22.43 µs | 1.87 µs | 0.08× | 1200% |
| `list.sum.100k` | 268.96 µs | 16.99 µs | 0.06× | 1583% |
| `list.index.100` | 2.75 ms | 2.03 ms | 0.74× | 135% |
| `list.index.10k` | 3.25 ms | 2.08 ms | 0.64× | 156% |
| `list.slice_copy.100` | 132 ns | 203 ns | 1.54× | 65% |
| `list.slice_copy.10k` | 12.64 µs | 7.85 µs | 0.62× | 161% |
| `list.slice_copy.100k` | 311.36 µs | 81.48 µs | 0.26× | 382% |
| `list.slice_step.100` | 68 ns | 193 ns | 2.86× | 35% |
| `list.slice_step.10k` | 8.90 µs | 6.63 µs | 0.74× | 134% |
| `list.slice_step.100k` | 380.19 µs | 69.85 µs | 0.18× | 544% |
| `list.stack.100k` | 3.63 ms | 3.37 ms | 0.93× | 108% |
| `list.insert0.1` | 88 ns | 153 ns | 1.73× | 58% |
| `list.insert0.100` | 3.18 µs | 3.43 µs | 1.08× | 93% |
| `list.insert0.1k` | 104.82 µs | 62.99 µs | 0.60× | 166% |
| `list.pop0.1` | 43 ns | 110 ns | 2.59× | 39% |
| `list.pop0.100` | 2.60 µs | 3.86 µs | 1.48× | 67% |
| `list.pop0.1k` | 47.46 µs | 57.88 µs | 1.22× | 82% |
| `list.del0.1` | 74 ns | 181 ns | 2.44× | 41% |
| `list.del0.100` | 2.70 µs | 3.76 µs | 1.39× | 72% |
| `list.del0.1k` | 119.86 µs | 56.11 µs | 0.47× | 214% |
| `list.in_last.1` | 1.97 ms | 2.95 ms | 1.50× | 67% |
| `list.in_last.100` | 481.15 µs | 87.35 µs | 0.18× | 551% |
| `list.in_last.10k` | 480.70 µs | 44.48 µs | 0.09× | 1081% |
| `list.in_miss.1` | 2.10 ms | 2.92 ms | 1.40× | 72% |
| `list.in_miss.100` | 483.54 µs | 87.83 µs | 0.18× | 551% |
| `list.in_miss.10k` | 484.12 µs | 44.51 µs | 0.09× | 1088% |
| `list.index_method.100` | 465.61 µs | 48.82 µs | 0.10× | 954% |
| `list.index_method.10k` | 441.95 µs | 15.73 µs | 0.04× | 2810% |
| `list.count.100` | 441.35 µs | 46.17 µs | 0.10× | 956% |
| `list.count.10k` | 419.12 µs | 16.28 µs | 0.04× | 2574% |
| `list.reverse_slice.100` | 153 ns | 271 ns | 1.77× | 57% |
| `list.reverse_slice.10k` | 12.73 µs | 13.00 µs | 1.02× | 98% |
| `list.reverse_slice.100k` | 436.64 µs | 127.94 µs | 0.29× | 341% |
| `list.reverse.100` | 160 ns | 232 ns | 1.45× | 69% |
| `list.reverse.10k` | 15.39 µs | 11.05 µs | 0.72× | 139% |
| `list.reverse.100k` | 319.66 µs | 133.27 µs | 0.42× | 240% |
| `list.sort_int.1` | 75 ns | 173 ns | 2.31× | 43% |
| `list.sort_int.100` | 2.63 µs | 5.92 µs | 2.25× | 44% |
| `list.sort_int.10k` | 774.59 µs | 691.88 µs | 0.89× | 112% |
| `list.sort_float.100` | 2.30 µs | 5.29 µs | 2.30× | 44% |
| `list.sort_float.10k` | 723.47 µs | 688.20 µs | 0.95× | 105% |
| `list.sort_str.100` | 3.89 µs | 9.31 µs | 2.39× | 42% |
| `list.sort_str.1k` | 71.79 µs | 96.20 µs | 1.34× | 75% |
| `list.sort_presorted.100` | 414 ns | 1.25 µs | 3.02× | 33% |
| `list.sort_presorted.10k` | 32.56 µs | 85.80 µs | 2.64× | 38% |
| `list.sort_revsorted.100` | 491 ns | 1.27 µs | 2.58× | 39% |
| `list.sort_revsorted.10k` | 41.61 µs | 88.34 µs | 2.12× | 47% |
| `list.sort_key_lambda.100` | 5.42 µs | 7.68 µs | 1.42× | 71% |
| `list.sort_key_lambda.1k` | 75.55 µs | 66.14 µs | 0.88× | 114% |
| `list.sort_key_tuple.100` | 5.02 µs | 8.78 µs | 1.75× | 57% |
| `list.sort_key_tuple.1k` | 69.14 µs | 70.57 µs | 1.02× | 98% |
| `list.sort_key_itemgetter.100` | 3.41 µs | 12.68 µs | 3.72× | 27% |
| `list.sort_key_itemgetter.1k` | 53.60 µs | 106.27 µs | 1.98× | 50% |
| `list.sort_inplace.100` | 2.64 µs | 5.11 µs | 1.93× | 52% |
| `list.sort_inplace.10k` | 776.71 µs | 637.10 µs | 0.82× | 122% |
| `list.min_max.100` | 930.92 µs | 240.51 µs | 0.26× | 387% |
| `list.min_max.10k` | 827.65 µs | 189.48 µs | 0.23× | 437% |
| `list.min_max.100k` | 873.22 µs | 187.57 µs | 0.21× | 466% |
| `list.map_lambda.100` | 3.02 µs | 5.06 µs | 1.67× | 60% |
| `list.map_lambda.10k` | 320.66 µs | 448.94 µs | 1.40× | 71% |
| `list.compr_call.100` | 2.53 µs | 3.75 µs | 1.48× | 67% |
| `list.compr_call.10k` | 301.15 µs | 338.31 µs | 1.12× | 89% |
| `list.filter.100` | 1.18 µs | 1.37 µs | 1.17× | 86% |
| `list.filter.10k` | 115.51 µs | 117.74 µs | 1.02× | 98% |
| `list.filter.100k` | 1.21 ms | 1.20 ms | 0.99× | 101% |
| `list.zip.100` | 1.75 µs | 2.18 µs | 1.24× | 80% |
| `list.zip.10k` | 332.25 µs | 489.57 µs | 1.47× | 68% |
| `list.enumerate.100` | 1.24 µs | 2.05 µs | 1.65× | 61% |
| `list.enumerate.10k` | 263.96 µs | 476.26 µs | 1.80× | 55% |
| `list.copy.100` | 146 ns | 143 ns | 0.98× | 102% |
| `list.copy.10k` | 12.74 µs | 4.49 µs | 0.35× | 284% |
| `list.copy.100k` | 425.56 µs | 64.35 µs | 0.15× | 661% |
| `list.mul.100` | 133 ns | 169 ns | 1.27× | 78% |
| `list.mul.10k` | 4.24 µs | 3.79 µs | 0.89× | 112% |
| `list.mul.100k` | 225.99 µs | 30.92 µs | 0.14× | 731% |
| `list.unpack10.100k` | 2.49 ms | 2.55 ms | 1.03× | 97% |
| `list.starargs10.100k` | 8.66 ms | 18.71 ms | 2.16× | 46% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.51 ms | 6.18 ms | 1.12× | 89% |
| `tuple.build.1` | 22 ns | 63 ns | 2.81× | 36% |
| `tuple.build.100` | 152 ns | 138 ns | 0.90× | 111% |
| `tuple.build.10k` | 13.06 µs | 6.38 µs | 0.49× | 205% |
| `tuple.unpack5.100k` | 1.94 ms | 1.96 ms | 1.01× | 99% |
| `tuple.index.100k` | 1.87 ms | 1.38 ms | 0.74× | 135% |
| `tuple.iter.100` | 1.00 µs | 225 ns | 0.22× | 447% |
| `tuple.iter.10k` | 102.50 µs | 17.17 µs | 0.17× | 597% |
| `tuple.iter.100k` | 1.51 ms | 168.20 µs | 0.11× | 896% |
| `tuple.sum.100` | 232 ns | 57 ns | 0.25× | 405% |
| `tuple.sum.10k` | 19.69 µs | 1.88 µs | 0.10× | 1045% |
| `tuple.sum.100k` | 235.70 µs | 17.21 µs | 0.07× | 1369% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 8.56 ms | 15.96 ms | 1.86× | 54% |
| `dict.build_int.1` | 72 ns | 136 ns | 1.89× | 53% |
| `dict.build_int.100` | 1.99 µs | 3.98 µs | 2.00× | 50% |
| `dict.build_int.10k` | 291.34 µs | 459.38 µs | 1.58× | 63% |
| `dict.build_int.100k` | 4.75 ms | 5.40 ms | 1.14× | 88% |
| `dict.build_str.1` | 41 ns | 119 ns | 2.88× | 35% |
| `dict.build_str.100` | 2.15 µs | 4.47 µs | 2.07× | 48% |
| `dict.build_str.10k` | 289.96 µs | 571.00 µs | 1.97× | 51% |
| `dict.build_str.100k` | 6.02 ms | 6.79 ms | 1.13× | 89% |
| `dict.get_int.1` | 2.92 ms | 2.71 ms | 0.93× | 108% |
| `dict.get_int.100` | 2.92 ms | 3.07 ms | 1.05× | 95% |
| `dict.get_int.10k` | 3.12 ms | 3.36 ms | 1.08× | 93% |
| `dict.get_str.1` | 2.91 ms | 2.55 ms | 0.88× | 114% |
| `dict.get_str.100` | 3.21 ms | 3.45 ms | 1.07× | 93% |
| `dict.get_str.10k` | 3.91 ms | 3.86 ms | 0.99× | 101% |
| `dict.in_miss.1` | 2.77 ms | 3.03 ms | 1.09× | 91% |
| `dict.in_miss.100` | 3.26 ms | 3.06 ms | 0.94× | 106% |
| `dict.in_miss.10k` | 4.82 ms | 3.29 ms | 0.68× | 146% |
| `dict.get_default.1` | 3.67 ms | 5.54 ms | 1.51× | 66% |
| `dict.get_default.100` | 4.15 ms | 5.71 ms | 1.38× | 73% |
| `dict.get_default.10k` | 5.38 ms | 6.04 ms | 1.12× | 89% |
| `dict.set_overwrite.1` | 2.69 ms | 2.40 ms | 0.89× | 112% |
| `dict.set_overwrite.100` | 27.28 µs | 31.79 µs | 1.17× | 86% |
| `dict.set_overwrite.10k` | 388 ns | 493 ns | 1.27× | 79% |
| `dict.del_add.1` | 158 ns | 368 ns | 2.32× | 43% |
| `dict.del_add.100` | 4.36 µs | 8.29 µs | 1.90× | 53% |
| `dict.del_add.10k` | 640.38 µs | 890.63 µs | 1.39× | 72% |
| `dict.iter_keys.1` | 39 ns | 49 ns | 1.24× | 81% |
| `dict.iter_keys.100` | 1.13 µs | 1.14 µs | 1.00× | 100% |
| `dict.iter_keys.10k` | 115.29 µs | 108.89 µs | 0.94× | 106% |
| `dict.iter_keys.100k` | 1.25 ms | 1.09 ms | 0.87× | 115% |
| `dict.iter_values.100` | 1.26 µs | 1.26 µs | 1.00× | 100% |
| `dict.iter_values.10k` | 123.06 µs | 118.65 µs | 0.96× | 104% |
| `dict.iter_values.100k` | 1.73 ms | 1.18 ms | 0.68× | 147% |
| `dict.iter_items.100` | 1.64 µs | 1.63 µs | 1.00× | 100% |
| `dict.iter_items.10k` | 162.91 µs | 154.65 µs | 0.95× | 105% |
| `dict.iter_items.100k` | 2.15 ms | 1.54 ms | 0.71× | 140% |
| `dict.items_list.1` | 7.31 ms | 12.95 ms | 1.77× | 56% |
| `dict.items_list.100` | 988.19 µs | 1.71 ms | 1.73× | 58% |
| `dict.items_list.10k` | 1.74 ms | 2.80 ms | 1.61× | 62% |
| `dict.keys_list.1` | 6.72 ms | 10.75 ms | 1.60× | 63% |
| `dict.keys_list.100` | 286.03 µs | 206.23 µs | 0.72× | 139% |
| `dict.keys_list.10k` | 202.73 µs | 114.93 µs | 0.57× | 176% |
| `dict.compr.1` | 77 ns | 122 ns | 1.58× | 63% |
| `dict.compr.100` | 2.43 µs | 3.06 µs | 1.26× | 79% |
| `dict.compr.10k` | 314.87 µs | 383.08 µs | 1.22× | 82% |
| `dict.zip.1` | 15.25 ms | 22.38 ms | 1.47× | 68% |
| `dict.zip.100` | 2.13 ms | 1.78 ms | 0.84× | 119% |
| `dict.zip.10k` | 3.26 ms | 2.02 ms | 0.62× | 162% |
| `dict.fromkeys.1` | 10.34 ms | 12.33 ms | 1.19× | 84% |
| `dict.fromkeys.100` | 1.81 ms | 992.38 µs | 0.55× | 183% |
| `dict.fromkeys.10k` | 2.50 ms | 1.37 ms | 0.55× | 183% |
| `dict.copy.1` | 49 ns | 91 ns | 1.86× | 54% |
| `dict.copy.100` | 239 ns | 266 ns | 1.11× | 90% |
| `dict.copy.10k` | 19.99 µs | 46.39 µs | 2.32× | 43% |
| `dict.copy.100k` | 1.07 ms | 453.09 µs | 0.42× | 236% |
| `dict.update.1` | 6.38 ms | 10.66 ms | 1.67× | 60% |
| `dict.update.100` | 242.36 µs | 263.38 µs | 1.09× | 92% |
| `dict.update.10k` | 365.69 µs | 495.77 µs | 1.36× | 74% |
| `dict.merge_bar.1` | 5.64 ms | 12.81 ms | 2.27× | 44% |
| `dict.merge_bar.100` | 1.62 ms | 1.79 ms | 1.11× | 90% |
| `dict.merge_bar.10k` | 4.04 ms | 2.13 ms | 0.53× | 189% |
| `dict.setdefault.100` | 4.13 µs | 9.80 µs | 2.38× | 42% |
| `dict.setdefault.1k` | 37.70 µs | 92.44 µs | 2.45× | 41% |
| `dict.pop.1` | 7.62 ms | 16.34 ms | 2.14× | 47% |
| `dict.pop.100` | 3.05 ms | 4.11 ms | 1.35× | 74% |
| `dict.pop.10k` | 3.53 ms | 4.64 ms | 1.32× | 76% |
| `dict.nested_access.100k` | 3.32 ms | 2.65 ms | 0.80× | 125% |
| `dict.wordcount.100` | 3.70 µs | 8.13 µs | 2.19× | 46% |
| `dict.wordcount.10k` | 329.90 µs | 500.92 µs | 1.52× | 66% |
| `dict.len.100k` | 1.68 ms | 1.99 ms | 1.18× | 85% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 8.77 ms | 18.19 ms | 2.07× | 48% |
| `set.build.1` | 99 ns | 200 ns | 2.02× | 50% |
| `set.build.100` | 1.85 µs | 4.09 µs | 2.21× | 45% |
| `set.build.10k` | 343.06 µs | 449.49 µs | 1.31× | 76% |
| `set.build.100k` | 3.66 ms | 5.34 ms | 1.46× | 69% |
| `set.from_list.100` | 926 ns | 1.25 µs | 1.35× | 74% |
| `set.from_list.10k` | 325.80 µs | 175.53 µs | 0.54× | 186% |
| `set.from_list.100k` | 2.92 ms | 2.05 ms | 0.70× | 142% |
| `set.in_int.1` | 3.11 ms | 3.70 ms | 1.19× | 84% |
| `set.in_int.100` | 3.13 ms | 3.77 ms | 1.20× | 83% |
| `set.in_int.10k` | 3.38 ms | 4.14 ms | 1.22× | 82% |
| `set.in_miss.1` | 2.78 ms | 3.36 ms | 1.21× | 83% |
| `set.in_miss.100` | 2.81 ms | 3.49 ms | 1.24× | 80% |
| `set.in_miss.10k` | 3.02 ms | 3.60 ms | 1.19× | 84% |
| `set.in_str.100` | 3.19 ms | 3.96 ms | 1.24× | 81% |
| `set.in_str.10k` | 3.64 ms | 4.11 ms | 1.13× | 89% |
| `set.discard_half.100` | 1.83 ms | 2.95 ms | 1.61× | 62% |
| `set.discard_half.10k` | 2.88 ms | 3.19 ms | 1.11× | 90% |
| `set.iter.100` | 1.25 µs | 899 ns | 0.72× | 139% |
| `set.iter.10k` | 126.62 µs | 86.14 µs | 0.68× | 147% |
| `set.iter.100k` | 1.71 ms | 859.53 µs | 0.50× | 199% |
| `set.union.1` | 5.54 ms | 15.48 ms | 2.79× | 36% |
| `set.union.100` | 1.19 ms | 2.01 ms | 1.69× | 59% |
| `set.union.10k` | 3.66 ms | 1.97 ms | 0.54× | 186% |
| `set.intersection.1` | 5.68 ms | 16.13 ms | 2.84× | 35% |
| `set.intersection.100` | 819.03 µs | 1.55 ms | 1.89× | 53% |
| `set.intersection.10k` | 2.25 ms | 1.55 ms | 0.69× | 145% |
| `set.difference.1` | 4.91 ms | 13.58 ms | 2.76× | 36% |
| `set.difference.100` | 665.41 µs | 1.64 ms | 2.47× | 41% |
| `set.difference.10k` | 2.19 ms | 1.55 ms | 0.71× | 141% |
| `set.compr.100` | 1.66 µs | 3.17 µs | 1.91× | 52% |
| `set.compr.10k` | 365.85 µs | 344.73 µs | 0.94× | 106% |
| `set.dedupe.100` | 828.67 µs | 1.23 ms | 1.48× | 67% |
| `set.dedupe.10k` | 1.62 ms | 1.57 ms | 0.97× | 103% |
| `set.list.100` | 330.76 µs | 168.39 µs | 0.51× | 196% |
| `set.list.10k` | 213.03 µs | 70.16 µs | 0.33× | 304% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.01 µs | 160 ns | 0.16× | 631% |
| `range.for.10k` | 115.72 µs | 9.27 µs | 0.08× | 1249% |
| `range.for.100k` | 1.63 ms | 91.24 µs | 0.06× | 1789% |
| `range.sum.100` | 352 ns | 82 ns | 0.23× | 428% |
| `range.sum.10k` | 57.92 µs | 192 ns | 0.00× | 30245% |
| `range.sum.100k` | 606.51 µs | 189 ns | 0.00× | 320904% |
| `range.index.100k` | 3.64 ms | 2.58 ms | 0.71× | 141% |
| `gen.func.100` | 1.48 µs | 3.39 µs | 2.29× | 44% |
| `gen.func.10k` | 157.34 µs | 270.63 µs | 1.72× | 58% |
| `gen.func.100k` | 1.59 ms | 2.70 ms | 1.69× | 59% |
| `gen.exp.100` | 2.04 µs | 3.49 µs | 1.71× | 59% |
| `gen.exp.10k` | 219.49 µs | 277.81 µs | 1.27× | 79% |
| `gen.exp.100k` | 3.43 ms | 3.21 ms | 0.94× | 107% |
| `gen.yield_from.100` | 1.52 µs | 4.95 µs | 3.26× | 31% |
| `gen.yield_from.10k` | 163.67 µs | 389.13 µs | 2.38× | 42% |
| `gen.yield_from.100k` | 1.67 ms | 3.95 ms | 2.36× | 42% |
| `gen.pipeline.100` | 2.37 µs | 4.09 µs | 1.72× | 58% |
| `gen.pipeline.10k` | 267.41 µs | 290.69 µs | 1.09× | 92% |
| `gen.pipeline.100k` | 2.73 ms | 2.87 ms | 1.05× | 95% |
| `gen.map_lambda.100` | 2.62 µs | 4.41 µs | 1.68× | 59% |
| `gen.map_lambda.10k` | 273.55 µs | 417.25 µs | 1.53× | 66% |
| `gen.map_lambda.100k` | 2.81 ms | 4.14 ms | 1.47× | 68% |
| `gen.filter_lambda.100` | 2.68 µs | 3.82 µs | 1.43× | 70% |
| `gen.filter_lambda.10k` | 249.79 µs | 356.72 µs | 1.43× | 70% |
| `gen.filter_lambda.100k` | 2.58 ms | 3.57 ms | 1.38× | 72% |
| `iter.next.100` | 1.82 µs | 2.71 µs | 1.49× | 67% |
| `iter.next.10k` | 209.47 µs | 253.76 µs | 1.21× | 83% |
| `iter.next.100k` | 2.59 ms | 2.55 ms | 0.99× | 101% |
| `iter.enumerate.100` | 1.77 µs | 4.65 µs | 2.62× | 38% |
| `iter.enumerate.10k` | 225.72 µs | 444.65 µs | 1.97× | 51% |
| `iter.enumerate.100k` | 2.92 ms | 4.34 ms | 1.49× | 67% |
| `iter.zip.100` | 1.92 µs | 5.25 µs | 2.73× | 37% |
| `iter.zip.10k` | 217.27 µs | 517.80 µs | 2.38× | 42% |
| `iter.zip.100k` | 2.78 ms | 4.94 ms | 1.78× | 56% |
| `iter.pairwise.100` | 2.52 µs | 7.25 µs | 2.88× | 35% |
| `iter.pairwise.10k` | 248.31 µs | 655.21 µs | 2.64× | 38% |
| `iter.pairwise.100k` | 3.73 ms | 6.98 ms | 1.87× | 53% |
| `itertools.chain.100` | 853 ns | 1.68 µs | 1.97× | 51% |
| `itertools.chain.10k` | 71.90 µs | 104.50 µs | 1.45× | 69% |
| `itertools.chain.100k` | 837.91 µs | 1.03 ms | 1.23× | 81% |
| `itertools.accumulate.100` | 1.00 µs | 1.09 µs | 1.08× | 92% |
| `itertools.accumulate.10k` | 105.78 µs | 91.64 µs | 0.87× | 115% |
| `itertools.islice_count.100` | 526 ns | 930 ns | 1.77× | 57% |
| `itertools.islice_count.10k` | 70.86 µs | 66.81 µs | 0.94× | 106% |
| `itertools.islice_count.100k` | 733.96 µs | 659.10 µs | 0.90× | 111% |
| `itertools.repeat.100` | 346 ns | 612 ns | 1.77× | 56% |
| `itertools.repeat.10k` | 23.87 µs | 44.15 µs | 1.85× | 54% |
| `itertools.repeat.100k` | 226.85 µs | 439.32 µs | 1.94× | 52% |
| `itertools.permutations.6` | 21.14 µs | 47.64 µs | 2.25× | 44% |
| `itertools.permutations.8` | 1.27 ms | 2.59 ms | 2.05× | 49% |
| `itertools.combinations.12` | 14.09 µs | 30.71 µs | 2.18× | 46% |
| `itertools.combinations.20` | 127.05 µs | 285.31 µs | 2.25× | 45% |
| `itertools.product.10` | 23.10 µs | 59.95 µs | 2.60× | 39% |
| `itertools.product.30` | 592.57 µs | 1.56 ms | 2.63× | 38% |
| `itertools.groupby.100` | 11.78 µs | 29.06 µs | 2.47× | 41% |
| `itertools.groupby.1k` | 120.08 µs | 276.10 µs | 2.30× | 43% |
| `iter.reversed.100` | 333 ns | 478 ns | 1.43× | 70% |
| `iter.reversed.10k` | 27.68 µs | 37.42 µs | 1.35× | 74% |
| `iter.reversed.100k` | 318.54 µs | 372.48 µs | 1.17× | 86% |
| `iter.starmap.100` | 2.88 µs | 4.73 µs | 1.64× | 61% |
| `iter.starmap.10k` | 311.21 µs | 445.64 µs | 1.43× | 70% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.00 ms | 3.38 ms | 1.69× | 59% |
| `call.args3.100k` | 3.86 ms | 4.42 ms | 1.15× | 87% |
| `call.kwargs.100k` | 4.59 ms | 6.15 ms | 1.34× | 75% |
| `call.default.100k` | 4.16 ms | 5.26 ms | 1.26× | 79% |
| `call.varargs.100k` | 4.38 ms | 7.30 ms | 1.67× | 60% |
| `call.varkw.100k` | 7.43 ms | 15.05 ms | 2.03× | 49% |
| `call.mixed.100k` | 8.35 ms | 18.28 ms | 2.19× | 46% |
| `call.lambda_inline.100k` | 6.35 ms | 6.13 ms | 0.96× | 104% |
| `call.lambda_precall.100k` | 3.18 ms | 2.99 ms | 0.94× | 106% |
| `call.closure.100k` | 3.35 ms | 3.20 ms | 0.95× | 105% |
| `call.closure2.100k` | 3.99 ms | 3.89 ms | 0.97× | 103% |
| `call.higher_order.100k` | 4.41 ms | 5.80 ms | 1.31× | 76% |
| `call.builtin_len.100k` | 1.70 ms | 2.26 ms | 1.33× | 75% |
| `call.builtin_isinstance.100k` | 2.09 ms | 3.62 ms | 1.74× | 58% |
| `call.from_list.100k` | 3.94 ms | 3.29 ms | 0.84× | 120% |
| `call.partial.100k` | 5.79 ms | 4.54 ms | 0.78× | 127% |
| `call.lru_cache_hit.100k` | 3.87 ms | 4.20 ms | 1.09× | 92% |
| `call.recursion_fib.20` | 401.54 µs | 559.34 µs | 1.39× | 72% |
| `call.recursion_fib.25` | 4.49 ms | 6.31 ms | 1.41× | 71% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.21 µs | 12.07 µs | 1.94× | 51% |
| `class.create.10k` | 822.27 µs | 1.58 ms | 1.92× | 52% |
| `class.attr_get.100k` | 1.91 ms | 2.77 ms | 1.44× | 69% |
| `class.attr_set.100k` | 968.77 µs | 1.76 ms | 1.82× | 55% |
| `class.getattr.100k` | 2.66 ms | 4.72 ms | 1.77× | 56% |
| `class.setattr.100k` | 2.69 ms | 4.07 ms | 1.51× | 66% |
| `class.method_noargs.100k` | 2.73 ms | 4.34 ms | 1.59× | 63% |
| `class.method_args.100k` | 3.42 ms | 3.91 ms | 1.14× | 88% |
| `class.method_other.100k` | 3.52 ms | 5.92 ms | 1.68× | 59% |
| `class.property_get.100k` | 2.35 ms | 4.03 ms | 1.71× | 58% |
| `class.property_set.100k` | 3.92 ms | 4.05 ms | 1.03× | 97% |
| `class.slots_create.100` | 5.35 µs | 10.58 µs | 1.98× | 51% |
| `class.slots_create.10k` | 556.20 µs | 1.02 ms | 1.84× | 54% |
| `class.slots_get.100k` | 1.39 ms | 1.86 ms | 1.34× | 75% |
| `class.inherit_create_call.100` | 10.77 µs | 21.28 µs | 1.98× | 51% |
| `class.inherit_create_call.10k` | 1.14 ms | 2.06 ms | 1.81× | 55% |
| `class.inherit_super_call.100k` | 5.70 ms | 11.25 ms | 1.97× | 51% |
| `class.dunder_add.100k` | 10.11 ms | 22.39 ms | 2.21× | 45% |
| `class.dunder_getitem.100k` | 3.06 ms | 4.31 ms | 1.41× | 71% |
| `class.dunder_len.100k` | 3.90 ms | 5.35 ms | 1.37× | 73% |
| `class.dunder_iter.10k` | 893.71 µs | 4.42 ms | 4.95× | 20% |
| `class.dunder_repr.10k` | 1.36 ms | 2.54 ms | 1.86× | 54% |
| `class.dunder_str.10k` | 1.35 ms | 2.63 ms | 1.95× | 51% |
| `class.dunder_eq.100k` | 5.61 ms | 10.61 ms | 1.89× | 53% |
| `class.dunder_call.100k` | 4.91 ms | 5.52 ms | 1.12× | 89% |
| `class.dunder_contains.100k` | 4.77 ms | 8.06 ms | 1.69× | 59% |
| `class.classmethod.100k` | 5.19 ms | 3.69 ms | 0.71× | 140% |
| `class.staticmethod.100k` | 4.18 ms | 3.81 ms | 0.91× | 110% |
| `class.isinstance.100k` | 2.15 ms | 3.69 ms | 1.72× | 58% |
| `class.dataclass_create.100` | 16.63 µs | 24.16 µs | 1.45× | 69% |
| `class.dataclass_create.10k` | 1.57 ms | 2.36 ms | 1.51× | 66% |
| `class.dataclass_get.100k` | 1.41 ms | 1.86 ms | 1.32× | 76% |
| `class.namedtuple_create.100` | 26.20 µs | 47.64 µs | 1.82× | 55% |
| `class.namedtuple_create.10k` | 2.62 ms | 4.76 ms | 1.82× | 55% |
| `class.namedtuple_get.100k` | 1.97 ms | 1.88 ms | 0.96× | 105% |
| `class.bind_and_call.100k` | 2.75 ms | 4.35 ms | 1.58× | 63% |
| `class.bound_method.100k` | 2.70 ms | 4.05 ms | 1.50× | 67% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.47 ms | 426.19 µs | 0.17× | 581% |
| `var.global_read.100k` | 1.26 ms | 456.99 µs | 0.36× | 275% |
| `var.global_write.100k` | 1.61 ms | 1.43 ms | 0.89× | 112% |
| `var.module_attr.100k` | 2.11 ms | 3.54 ms | 1.68× | 60% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.88 ms | 1.30 ms | 0.69× | 144% |
| `flow.for_pass.100k` | 541.49 µs | 93.03 µs | 0.17× | 582% |
| `flow.if_elif8.100k` | 3.61 ms | 1.18 ms | 0.33× | 306% |
| `flow.ternary.100k` | 1.91 ms | 551.39 µs | 0.29× | 346% |
| `flow.short_circuit.100k` | 1.90 ms | 464.02 µs | 0.24× | 409% |
| `flow.chained_cmp.100k` | 2.33 ms | 3.24 ms | 1.39× | 72% |
| `flow.break_continue.100k` | 1.79 ms | 1.79 ms | 1.00× | 100% |
| `flow.nested_loop.100x1k` | 958.97 µs | 95.85 µs | 0.10× | 1000% |
| `exc.try_no_exc.100k` | 1.22 ms | 1.51 ms | 1.24× | 81% |
| `exc.try_finally.100k` | 1.22 ms | 1.47 ms | 1.20× | 83% |
| `exc.try_else.100k` | 1.36 ms | 1.75 ms | 1.29× | 78% |
| `exc.raise_valueerror.10k` | 891.84 µs | 2.15 ms | 2.41× | 41% |
| `exc.zero_division.10k` | 1.04 ms | 2.04 ms | 1.96× | 51% |
| `exc.keyerror.10k` | 872.93 µs | 3.31 ms | 3.79× | 26% |
| `exc.indexerror.10k` | 901.16 µs | 2.00 ms | 2.22× | 45% |
| `exc.typeerror.10k` | 1.93 ms | 3.93 ms | 2.04× | 49% |
| `exc.raise_custom.10k` | 1.09 ms | 2.14 ms | 1.97× | 51% |
| `exc.exc_args.10k` | 989.09 µs | 2.29 ms | 2.32× | 43% |
| `exc.with_class.100k` | 4.34 ms | 9.24 ms | 2.13× | 47% |
| `exc.with_contextmanager.10k` | 5.21 ms | 9.63 ms | 1.85× | 54% |
| `exc.assert.100k` | 981.86 µs | 1.30 ms | 1.32× | 76% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.60 µs | 3.36 µs | 1.29× | 78% |
| `deque.push_popleft.10k` | 275.95 µs | 322.83 µs | 1.17× | 85% |
| `deque.push_popleft.100k` | 3.26 ms | 3.23 ms | 0.99× | 101% |
| `deque.append.100` | 1.37 µs | 2.96 µs | 2.17× | 46% |
| `deque.append.10k` | 175.07 µs | 253.65 µs | 1.45× | 69% |
| `deque.append.100k` | 2.11 ms | 2.32 ms | 1.10× | 91% |
| `defaultdict.group.100` | 4.15 µs | 9.11 µs | 2.19× | 46% |
| `defaultdict.group.10k` | 320.70 µs | 398.42 µs | 1.24× | 80% |
| `counter.count.100` | 2.60 µs | 4.13 µs | 1.59× | 63% |
| `counter.count.10k` | 194.69 µs | 234.10 µs | 1.20× | 83% |
| `counter.most_common.100` | 6.13 µs | 4.62 µs | 0.75× | 133% |
| `counter.most_common.10k` | 208.43 µs | 239.16 µs | 1.15× | 87% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 9.01 µs | 8.64 µs | 0.96× | 104% |
| `heapq.push_pop.1k` | 138.79 µs | 130.13 µs | 0.94× | 107% |
| `heapq.push_pop.10k` | 1.94 ms | 1.69 ms | 0.87× | 115% |
| `heapq.heapify.100` | 1.08 µs | 872 ns | 0.81× | 124% |
| `heapq.heapify.1k` | 11.07 µs | 7.14 µs | 0.65× | 155% |
| `heapq.heapify.10k` | 177.53 µs | 125.07 µs | 0.70× | 142% |
| `heapq.nlargest10.100` | 3.58 µs | 527 ns | 0.15× | 680% |
| `heapq.nlargest10.1k` | 13.41 µs | 1.78 µs | 0.13× | 753% |
| `heapq.nlargest10.10k` | 97.56 µs | 12.44 µs | 0.13× | 784% |
| `bisect.insort.100` | 4.87 µs | 7.19 µs | 1.48× | 68% |
| `bisect.insort.1k` | 137.62 µs | 137.36 µs | 1.00× | 100% |
| `bisect.insort.10k` | 5.54 ms | 4.85 ms | 0.87× | 114% |
| `bisect.bisect_left.1k` | 1.09 ms | 835.94 µs | 0.77× | 131% |
| `bisect.bisect_left.10k` | 1.54 ms | 1.08 ms | 0.70× | 143% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.26 µs | 1.36 µs | 1.08× | 93% |
| `array.build_int.10k` | 109.73 µs | 101.99 µs | 0.93× | 108% |
| `array.build_int.100k` | 1.14 ms | 948.24 µs | 0.83× | 120% |
| `array.build_float.100` | 1.26 µs | 1.16 µs | 0.92× | 109% |
| `array.build_float.10k` | 105.06 µs | 87.07 µs | 0.83× | 121% |
| `array.build_float.100k` | 1.23 ms | 830.83 µs | 0.67× | 148% |
| `array.iter.100` | 2.35 µs | 3.68 µs | 1.56× | 64% |
| `array.iter.10k` | 240.12 µs | 325.67 µs | 1.36× | 74% |
| `array.iter.100k` | 2.94 ms | 3.18 ms | 1.08× | 92% |
| `array.index.100k` | 2.40 ms | 2.48 ms | 1.03× | 97% |
| `array.store.100` | 2.34 µs | 2.90 µs | 1.24× | 81% |
| `array.store.10k` | 226.36 µs | 250.89 µs | 1.11× | 90% |
| `array.store.100k` | 2.61 ms | 2.48 ms | 0.95× | 106% |
| `struct.pack.100k` | 7.16 ms | 24.70 ms | 3.45× | 29% |
| `struct.unpack.100k` | 4.64 ms | 14.20 ms | 3.06× | 33% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 11.69 ms | 14.61 ms | 1.25× | 80% |
| `datetime.strptime.1k` | 3.06 ms | 4.96 ms | 1.62× | 62% |
| `datetime.add_timedelta.100k` | 4.50 ms | 8.02 ms | 1.78× | 56% |
| `datetime.diff.100k` | 4.36 ms | 7.34 ms | 1.68× | 59% |
| `datetime.fromisoformat.10k` | 683.78 µs | 887.78 µs | 1.30× | 77% |
| `datetime.isoformat.100k` | 30.64 ms | 27.02 ms | 0.88× | 113% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 873.07 µs | 1.22 ms | 1.40× | 72% |
| `decimal.mul.10k` | 860.56 µs | 1.18 ms | 1.37× | 73% |
| `decimal.div.10k` | 1.09 ms | 4.73 ms | 4.33× | 23% |
| `fraction.add.1k` | 271.14 µs | 770.60 µs | 2.84× | 35% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 846 ns | 4.63 µs | 5.47× | 18% |
| `hashlib.sha256.100k` | 45.33 µs | 263.36 µs | 5.81× | 17% |
| `hashlib.md5.1k` | 1.40 µs | 3.75 µs | 2.68× | 37% |
| `hashlib.md5.100k` | 99.54 µs | 196.79 µs | 1.98× | 51% |
| `hashlib.sha1.1k` | 816 ns | 3.86 µs | 4.73× | 21% |
| `hashlib.sha1.100k` | 40.55 µs | 197.60 µs | 4.87× | 21% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 552 ns | 623 ns | 1.13× | 89% |
| `base64.encode.100k` | 33.83 µs | 10.52 µs | 0.31× | 322% |
| `base64.decode.1k` | 735 ns | 651 ns | 0.89× | 113% |
| `base64.decode.100k` | 37.43 µs | 10.34 µs | 0.28× | 362% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.73 µs | 5.11 µs | 0.89× | 112% |
| `zlib.compress.100k` | 85.85 µs | 132.12 µs | 1.54× | 65% |
| `zlib.decompress.1k` | 736 ns | 2.41 µs | 3.27× | 31% |
| `zlib.decompress.100k` | 20.65 µs | 49.75 µs | 2.41× | 42% |
| `zlib.crc32.1k` | 151 ns | 141 ns | 0.93× | 107% |
| `zlib.crc32.100k` | 5.81 µs | 2.94 µs | 0.51× | 197% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 3.94 ms | 5.30 ms | 1.34× | 74% |
| `random.randint.100k` | 11.78 ms | 5.87 ms | 0.50× | 201% |
| `random.shuffle.1k` | 9.51 ms | 311.89 µs | 0.03× | 3050% |
| `random.shuffle.10k` | 94.93 ms | 3.09 ms | 0.03× | 3068% |
| `random.choice.10k` | 1.29 ms | 515.23 µs | 0.40× | 249% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.04 ms | 61.58 µs | 0.03× | 3321% |
| `statistics.mean.100k` | 196.97 ms | 5.92 ms | 0.03× | 3329% |
| `statistics.median.1k` | 332.44 µs | 550.80 µs | 1.66× | 60% |
| `statistics.median.100k` | 103.54 ms | 101.53 ms | 0.98× | 102% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 21.84 µs | 61.54 µs | 2.82× | 35% |
| `csv.writerows.10k` | 2.62 ms | 7.01 ms | 2.68× | 37% |
| `csv.reader.100` | 15.24 µs | 38.76 µs | 2.54× | 39% |
| `csv.reader.10k` | 1.62 ms | 4.11 ms | 2.53× | 39% |
| `copy.copy_list.100` | 184 ns | 287 ns | 1.57× | 64% |
| `copy.copy_list.10k` | 13.10 µs | 9.48 µs | 0.72× | 138% |
| `copy.copy_list.100k` | 300.56 µs | 127.83 µs | 0.43× | 235% |
| `copy.deepcopy_list.100` | 138.23 µs | 212.06 µs | 1.53× | 65% |
| `copy.deepcopy_list.10k` | 15.20 ms | 23.33 ms | 1.53× | 65% |
| `copy.deepcopy_records.100` | 118.89 µs | 191.34 µs | 1.61× | 62% |
| `copy.deepcopy_records.10k` | 12.86 ms | 22.92 ms | 1.78× | 56% |
| `io.stringio_write.100` | 3.36 µs | 9.36 µs | 2.78× | 36% |
| `io.stringio_write.10k` | 813.10 µs | 927.32 µs | 1.14× | 88% |
| `io.bytesio_write.100` | 4.10 µs | 4.84 µs | 1.18× | 85% |
| `io.bytesio_write.10k` | 505.70 µs | 429.73 µs | 0.85× | 118% |
| `io.stringio_iter.100` | 11.93 µs | 12.46 µs | 1.04× | 96% |
| `io.stringio_iter.1k` | 147.91 µs | 130.12 µs | 0.88× | 114% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.61 µs | 2.84 µs | 0.79× | 127% |
| `json.dumps_ints.10k` | 212.95 µs | 152.56 µs | 0.72× | 140% |
| `json.dumps_ints.100k` | 2.53 ms | 1.70 ms | 0.67× | 149% |
| `json.loads_ints.100` | 4.03 µs | 2.21 µs | 0.55× | 182% |
| `json.loads_ints.10k` | 359.82 µs | 166.81 µs | 0.46× | 216% |
| `json.loads_ints.100k` | 4.66 ms | 1.64 ms | 0.35× | 284% |
| `json.dumps_floats.10k` | 2.91 ms | 479.62 µs | 0.16× | 607% |
| `json.dumps_floats.100k` | 30.37 ms | 4.81 ms | 0.16× | 632% |
| `json.loads_floats.10k` | 1.78 ms | 263.56 µs | 0.15× | 674% |
| `json.loads_floats.100k` | 18.26 ms | 2.78 ms | 0.15× | 658% |
| `json.dumps_strs.100` | 3.44 µs | 3.32 µs | 0.97× | 104% |
| `json.dumps_strs.10k` | 180.13 µs | 187.35 µs | 1.04× | 96% |
| `json.loads_strs.100` | 3.29 µs | 3.75 µs | 1.14× | 88% |
| `json.loads_strs.10k` | 232.53 µs | 508.13 µs | 2.19× | 46% |
| `json.dumps_records.100` | 50.15 µs | 30.06 µs | 0.60× | 167% |
| `json.dumps_records.10k` | 5.20 ms | 3.11 ms | 0.60× | 167% |
| `json.loads_records.100` | 47.51 µs | 50.96 µs | 1.07× | 93% |
| `json.loads_records.10k` | 5.93 ms | 7.52 ms | 1.27× | 79% |
| `json.dumps_dict.100` | 5.81 µs | 4.18 µs | 0.72× | 139% |
| `json.dumps_dict.10k` | 412.89 µs | 286.00 µs | 0.69× | 144% |
| `json.dumps_dict.100k` | 5.29 ms | 3.01 ms | 0.57× | 176% |
| `json.loads_dict.100` | 9.95 µs | 6.78 µs | 0.68× | 147% |
| `json.loads_dict.10k` | 1.16 ms | 763.68 µs | 0.66× | 152% |
| `json.loads_dict.100k` | 20.34 ms | 9.64 ms | 0.47× | 211% |
| `json.dumps_cjk_text.1k` | 4.07 µs | 4.70 µs | 1.15× | 87% |
| `json.dumps_cjk_text.10k` | 34.10 µs | 33.64 µs | 0.99× | 101% |
| `json.loads_cjk_text.1k` | 9.36 µs | 2.98 µs | 0.32× | 314% |
| `json.loads_cjk_text.10k` | 184.21 µs | 24.54 µs | 0.13× | 751% |
| `json.dumps_ascii_text.1k` | 1.88 µs | 1.19 µs | 0.63× | 158% |
| `json.dumps_ascii_text.100k` | 121.24 µs | 10.46 µs | 0.09× | 1160% |
| `json.loads_ascii_text.1k` | 1.27 µs | 758 ns | 0.60× | 168% |
| `json.loads_ascii_text.100k` | 58.46 µs | 29.46 µs | 0.50× | 198% |
| `json.dumps_indent_records.100` | 54.24 µs | 42.08 µs | 0.78× | 129% |
| `json.dumps_indent_records.10k` | 5.90 ms | 4.55 ms | 0.77× | 130% |
| `json.dumps_sortkeys_dict.10k` | 1.03 ms | 1.53 ms | 1.48× | 67% |
| `json.roundtrip_records.100` | 98.53 µs | 83.35 µs | 0.85× | 118% |
| `json.roundtrip_records.10k` | 10.94 ms | 10.93 ms | 1.00× | 100% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 93.12 µs | 77.45 µs | 0.83× | 120% |
| `ser.dumps_ints.100k` | 1.00 ms | 821.38 µs | 0.82× | 122% |
| `ser.loads_ints.10k` | 109.41 µs | 68.66 µs | 0.63× | 159% |
| `ser.loads_ints.100k` | 1.86 ms | 712.77 µs | 0.38× | 262% |
| `ser.dumps_floats.100k` | 1.40 ms | 532.72 µs | 0.38× | 263% |
| `ser.loads_floats.100k` | 2.31 ms | 560.87 µs | 0.24× | 411% |
| `ser.dumps_strs.10k` | 423.34 µs | 107.47 µs | 0.25× | 394% |
| `ser.loads_strs.10k` | 233.87 µs | 414.42 µs | 1.77× | 56% |
| `ser.dumps_dict.10k` | 577.51 µs | 194.24 µs | 0.34× | 297% |
| `ser.dumps_dict.100k` | 8.58 ms | 2.07 ms | 0.24× | 414% |
| `ser.loads_dict.10k` | 701.38 µs | 715.05 µs | 1.02× | 98% |
| `ser.loads_dict.100k` | 11.31 ms | 9.09 ms | 0.80× | 124% |
| `ser.dumps_bytes.65k` | 1.59 µs | 3.41 µs | 2.14× | 47% |
| `ser.dumps_bytes.1M` | 215.00 µs | 62.82 µs | 0.29× | 342% |
| `ser.loads_bytes.65k` | 1.53 µs | 3.43 µs | 2.24× | 45% |
| `ser.loads_bytes.1M` | 34.47 µs | 63.02 µs | 1.83× | 55% |
| `ser.dumps_records.1k` | 268.11 µs | 159.40 µs | 0.59× | 168% |
| `ser.dumps_records.10k` | 3.54 ms | 1.82 ms | 0.52× | 194% |
| `ser.loads_records.1k` | 257.82 µs | 568.90 µs | 2.21× | 45% |
| `ser.loads_records.10k` | 3.79 ms | 6.56 ms | 1.73× | 58% |
| `ser.dumps_tuple.100k` | 928.96 µs | 806.39 µs | 0.87× | 115% |
| `ser.loads_tuple.100k` | 2.01 ms | 630.93 µs | 0.31× | 319% |
| `ser.dumps_bigints.1k` | 32.50 µs | 30.95 µs | 0.95× | 105% |
| `ser.loads_bigints.1k` | 27.75 µs | 35.37 µs | 1.27× | 78% |
| `ser.dumps_smalllists.10k` | 812.35 µs | 499.20 µs | 0.61× | 163% |
| `ser.loads_smalllists.10k` | 1.09 ms | 807.44 µs | 0.74× | 135% |
| `ser.dumps_instances.1k` | 448.40 µs | 168.91 µs | 0.38× | 265% |
| `ser.dumps_instances.10k` | 6.06 ms | 1.76 ms | 0.29× | 344% |
| `ser.loads_instances.1k` | 158.10 µs | 300.12 µs | 1.90× | 53% |
| `ser.loads_instances.10k` | 2.48 ms | 3.39 ms | 1.37× | 73% |
| `ser.dumps_small` | 653 ns | 455 ns | 0.70× | 143% |
| `ser.loads_small` | 570 ns | 636 ns | 1.12× | 90% |
| `ser.dumps_deep200` | 5.92 µs | 3.68 µs | 0.62× | 161% |
| `ser.loads_deep200` | 10.31 µs | 7.77 µs | 0.75× | 133% |
| `ser.roundtrip_records.1k` | 545.11 µs | 732.61 µs | 1.34× | 74% |
| `ser.roundtrip_records.10k` | 7.54 ms | 8.24 ms | 1.09× | 91% |
| `ser.roundtrip_bytes.1M` | 483.37 µs | 145.64 µs | 0.30× | 332% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 227.27 µs | 353.40 µs | 1.55× | 64% |
| `file.write_text.10k` | 1.09 ms | 1.81 ms | 1.66× | 60% |
| `file.read_text.1k` | 52.35 µs | 83.07 µs | 1.59× | 63% |
| `file.read_text.10k` | 627.94 µs | 534.50 µs | 0.85× | 117% |
| `file.readlines.1k` | 135.62 µs | 152.13 µs | 1.12× | 89% |
| `file.readlines.10k` | 1.55 ms | 1.20 ms | 0.77× | 129% |
| `file.write_bin.1k` | 177.33 µs | 179.45 µs | 1.01× | 99% |
| `file.write_bin.10k` | 429.89 µs | 444.18 µs | 1.03× | 97% |
| `file.read_bin.1k` | 39.26 µs | 45.82 µs | 1.17× | 86% |
| `file.read_bin.10k` | 79.43 µs | 139.48 µs | 1.76× | 57% |
| `file.iter_lines.1k` | 138.37 µs | 165.34 µs | 1.19× | 84% |
| `file.iter_lines.10k` | 1.52 ms | 1.21 ms | 0.80× | 126% |
| `file.print_to_file.1k` | 662.34 µs | 674.79 µs | 1.02× | 98% |
| `file.print_to_file.10k` | 5.13 ms | 5.38 ms | 1.05× | 95% |

### 4.28 functools（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `functools.reduce.100` | 1.30 µs | 2.46 µs | 1.90× | 53% |
| `functools.reduce.10k` | 130.05 µs | 241.92 µs | 1.86× | 54% |
| `functools.reduce.100k` | 1.58 ms | 2.40 ms | 1.52× | 66% |
| `functools.cmp_to_key.100` | 27.25 µs | 34.99 µs | 1.28× | 78% |
| `functools.cmp_to_key.1k` | 418.92 µs | 507.17 µs | 1.21× | 83% |

### 4.29 operator（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `operator.add.10k` | 300.58 µs | 289.92 µs | 0.96× | 104% |
| `operator.add.100k` | 3.62 ms | 2.91 ms | 0.80× | 125% |
| `operator.itemgetter.10k` | 562.62 µs | 1.19 ms | 2.11× | 47% |
| `operator.itemgetter.100k` | 5.64 ms | 11.98 ms | 2.12× | 47% |

### 4.30 string（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `string.template.1k` | 842.37 µs | 782.73 µs | 0.93× | 108% |
| `string.template.10k` | 8.43 ms | 7.89 ms | 0.94× | 107% |
| `string.capwords.10k` | 3.67 ms | 8.86 ms | 2.41× | 41% |
| `string.capwords.100k` | 36.61 ms | 88.32 ms | 2.41× | 41% |

### 4.31 textwrap（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 108.67 µs | 160.44 µs | 1.48× | 68% |
| `textwrap.wrap.10k` | 1.04 ms | 1.61 ms | 1.55× | 64% |
| `textwrap.fill.1k` | 109.08 µs | 160.59 µs | 1.47× | 68% |
| `textwrap.fill.10k` | 1.04 ms | 1.58 ms | 1.53× | 65% |

### 4.32 difflib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `difflib.ratio.200` | 35.92 µs | 77.62 µs | 2.16× | 46% |
| `difflib.ratio.2k` | 311.86 µs | 633.78 µs | 2.03× | 49% |

### 4.33 urllib.parse（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 16.02 ms | 36.88 ms | 2.30× | 43% |
| `urllib.parse.urlparse.100k` | 160.09 ms | 368.84 ms | 2.30× | 43% |
| `urllib.parse.urlencode.10k` | 32.89 ms | 36.97 ms | 1.12× | 89% |
| `urllib.parse.urlencode.100k` | 330.23 ms | 373.90 ms | 1.13× | 88% |
| `urllib.parse.quote.10k` | 28.23 ms | 6.24 ms | 0.22× | 452% |
| `urllib.parse.quote.100k` | 283.06 ms | 61.95 ms | 0.22× | 457% |
| `urllib.parse.parse_qs.10k` | 32.77 ms | 43.70 ms | 1.33× | 75% |
| `urllib.parse.parse_qs.100k` | 348.21 ms | 453.03 ms | 1.30× | 77% |

### 4.34 ipaddress（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 17.29 ms | 11.52 ms | 0.67× | 150% |
| `ipaddress.parse.100k` | 173.48 ms | 116.59 ms | 0.67× | 149% |
| `ipaddress.contains.10k` | 909.58 µs | 1.18 ms | 1.29× | 77% |
| `ipaddress.contains.100k` | 9.31 ms | 11.82 ms | 1.27× | 79% |

### 4.35 fnmatch（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 2.28 ms | 2.47 ms | 1.08× | 92% |
| `fnmatch.fnmatchcase.100k` | 23.21 ms | 25.17 ms | 1.08× | 92% |

### 4.36 shlex（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `shlex.split.10k` | 77.74 ms | 108.19 ms | 1.39× | 72% |
| `shlex.split.100k` | 811.51 ms | 1103.78 ms | 1.36× | 74% |

### 4.37 configparser（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `configparser.read_string.100` | 5.41 ms | 1.14 ms | 0.21× | 476% |
| `configparser.read_string.1k` | 54.95 ms | 11.47 ms | 0.21× | 479% |
| `configparser.get.10k` | 51.52 ms | 49.03 ms | 0.95× | 105% |
| `configparser.get.100k` | 512.09 ms | 497.09 ms | 0.97× | 103% |

### 4.38 tomllib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tomllib.loads.100` | 3.88 ms | 6.65 ms | 1.71× | 58% |
| `tomllib.loads.1k` | 38.66 ms | 66.19 ms | 1.71× | 58% |

### 4.39 hmac（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hmac.sha256.1k` | 2.68 µs | 5.03 µs | 1.87× | 53% |
| `hmac.sha256.100k` | 47.26 µs | 264.05 µs | 5.59× | 18% |

### 4.40 binascii（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 605 ns | 1.05 µs | 1.74× | 57% |
| `binascii.hexlify.100k` | 48.47 µs | 54.48 µs | 1.12× | 89% |
| `binascii.unhexlify.1k` | 1.02 µs | 1.35 µs | 1.33× | 75% |
| `binascii.unhexlify.100k` | 85.74 µs | 69.78 µs | 0.81× | 123% |
| `binascii.a2b_base64.1k` | 595 ns | 819 ns | 1.38× | 73% |
| `binascii.a2b_base64.100k` | 36.35 µs | 15.60 µs | 0.43× | 233% |

### 4.41 uuid（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 1.79 ms | 4.23 ms | 2.37× | 42% |
| `uuid.uuid5.10k` | 17.89 ms | 43.09 ms | 2.41× | 42% |
| `uuid.parse.10k` | 7.52 ms | 14.90 ms | 1.98× | 50% |
| `uuid.parse.100k` | 75.51 ms | 151.47 ms | 2.01× | 50% |

### 4.42 gzip（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `gzip.compress.1k` | 6.27 µs | 6.05 µs | 0.96× | 104% |
| `gzip.compress.100k` | 87.77 µs | 111.78 µs | 1.27× | 79% |
| `gzip.decompress.1k` | 1.70 µs | 2.58 µs | 1.52× | 66% |
| `gzip.decompress.100k` | 27.88 µs | 54.49 µs | 1.95× | 51% |

### 4.43 pathlib/posixpath（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 22.67 ms | 24.38 ms | 1.08× | 93% |
| `pathlib.pure_ops.100k` | 230.83 ms | 244.89 ms | 1.06× | 94% |
| `posixpath.normpath.10k` | 5.53 ms | 12.95 ms | 2.34× | 43% |
| `posixpath.normpath.100k` | 55.09 ms | 130.33 ms | 2.37× | 42% |

### 4.44 pprint（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pprint.pformat.100` | 731.27 µs | 1.39 ms | 1.90× | 53% |
| `pprint.pformat.1k` | 7.15 ms | 13.71 ms | 1.92× | 52% |

### 4.45 colorsys（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 4.51 ms | 6.51 ms | 1.44× | 69% |
| `colorsys.hsv_rgb.100k` | 44.02 ms | 65.36 ms | 1.48× | 67% |

### 4.46 quopri（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `quopri.encode.1k` | 4.39 µs | 6.98 µs | 1.59× | 63% |
| `quopri.encode.100k` | 414.66 µs | 589.14 µs | 1.42× | 70% |
| `quopri.decode.1k` | 700 ns | 1.92 µs | 2.75× | 36% |
| `quopri.decode.100k` | 47.95 µs | 126.62 µs | 2.64× | 38% |

### 4.47 email（3 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `email.parseaddr.10k` | 62.58 ms | 24.70 ms | 0.39× | 253% |
| `email.parseaddr.100k` | 631.18 ms | 245.85 ms | 0.39× | 257% |
| `email.parser.1k` | 10.24 ms | 20.79 ms | 2.03× | 49% |

### 4.48 html（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `html.escape.10k` | 22.98 ms | 4.25 ms | 0.18× | 541% |
| `html.escape.100k` | 230.82 ms | 42.27 ms | 0.18× | 546% |

### 4.49 math（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `math.gcd.10k` | 663.20 µs | 843.32 µs | 1.27× | 79% |
| `math.gcd.100k` | 6.66 ms | 8.39 ms | 1.26× | 79% |
| `math.isqrt.10k` | 385.43 µs | 534.35 µs | 1.39× | 72% |
| `math.isqrt.100k` | 4.32 ms | 5.38 ms | 1.25× | 80% |
| `math.factorial.10k` | 2.77 ms | 3.72 ms | 1.34× | 74% |
| `math.factorial.100k` | 27.57 ms | 37.19 ms | 1.35× | 74% |
| `math.comb.10k` | 595.43 µs | 960.28 µs | 1.61× | 62% |
| `math.comb.100k` | 6.09 ms | 9.63 ms | 1.58× | 63% |

### 4.50 sqlite3（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 104.80 µs | 310.60 µs | 2.96× | 34% |
| `sqlite3.memory_crud.1k` | 714.68 µs | 2.48 ms | 3.47× | 29% |

### 4.51 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.42 ms | 2.54 ms | 1.05× | 96% |
| `utf8.cjk_len.100k` | 2.65 ms | 2.53 ms | 0.95× | 105% |
| `utf8.cjk_index10k.10k` | 4.64 ms | 5.81 ms | 1.25× | 80% |
| `utf8.cjk_index_neg.10k` | 4.89 ms | 6.01 ms | 1.23× | 81% |
| `utf8.cjk_step.10k` | 69.47 µs | 235.80 µs | 3.39× | 29% |
| `utf8.cjk_reverse.10k` | 457.26 µs | 1.11 ms | 2.42× | 41% |
| `utf8.cjk_rfind.100k` | 1.12 ms | 879.38 µs | 0.79× | 127% |
| `utf8.cjk_in.10k` | 2.60 ms | 4.09 ms | 1.57× | 64% |
| `utf8.cjk_count.100k` | 2.23 ms | 2.94 ms | 1.32× | 76% |
| `utf8.cjk_replace.10k` | 84.03 µs | 520.93 µs | 6.20× | 16% |
| `utf8.cjk_split.100k` | 46.41 ms | 53.53 ms | 1.15× | 87% |
| `utf8.cjk_join.10k` | 10.27 ms | 4.76 ms | 0.46× | 216% |
| `utf8.cjk_upper.10k` | 26.96 ms | 30.23 ms | 1.12× | 89% |
| `utf8.cjk_lower.10k` | 23.47 ms | 12.08 ms | 0.51× | 194% |
| `utf8.cjk_startswith.100k` | 2.31 ms | 3.71 ms | 1.60× | 62% |
| `utf8.cjk_iter_ord.10k` | 24.08 ms | 8.93 ms | 0.37× | 270% |
| `utf8.cjk_cmp.10k` | 4.14 ms | 6.52 ms | 1.57× | 64% |
| `utf8.cjk_hash.100k` | 3.46 ms | 3.81 ms | 1.10× | 91% |
| `utf8.cjk_index.100k` | 3.95 ms | 5.37 ms | 1.36× | 74% |
| `utf8.cjk_slice.1k` | 118 ns | 452 ns | 3.84× | 26% |
| `utf8.cjk_slice.10k` | 408 ns | 2.40 µs | 5.88× | 17% |
| `utf8.cjk_iter.10k` | 192.05 µs | 518.96 µs | 2.70× | 37% |
| `utf8.cjk_iter.100k` | 1.90 ms | 5.22 ms | 2.75× | 36% |
| `utf8.cjk_find.10k` | 336 ns | 254 ns | 0.76× | 132% |
| `utf8.cjk_find.100k` | 338 ns | 259 ns | 0.77× | 130% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`D:\RSocket\PyOnLua\build/tmp/compare_2026-12-27.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.03 ms | 2.11 ms | 1.04× |
| `thread.spawn_join.10` | 4.68 ms | 5.23 ms | 1.12× |
| `thread.spawn_join.100` | 61.37 ms | 65.07 ms | 1.06× |
| `thread.spawn_join_seq.1` | 1.97 ms | 2.08 ms | 1.06× |
| `thread.spawn_join_seq.10` | 20.55 ms | 21.15 ms | 1.03× |
| `thread.spawn_join_seq.100` | 202.64 ms | 209.03 ms | 1.03× |
| `thread.spawn_join_args.1` | 2.04 ms | 2.09 ms | 1.02× |
| `thread.spawn_join_args.10` | 4.91 ms | 5.11 ms | 1.04× |
| `thread.spawn_join_args.100` | 61.58 ms | 65.88 ms | 1.07× |
| `thread.cpu_parallel.1` | 2.62 ms | 2.58 ms | 0.98× |
| `thread.cpu_parallel.2` | 3.36 ms | 3.27 ms | 0.97× |
| `thread.cpu_parallel.4` | 4.52 ms | 4.38 ms | 0.97× |
| `thread.cpu_parallel.8` | 5.79 ms | 5.86 ms | 1.01× |
| `thread.cpu_pool.1` | 784.23 µs | 630.96 µs | 0.80× |
| `thread.cpu_pool.2` | 962.82 µs | 853.82 µs | 0.89× |
| `thread.cpu_pool.4` | 1.29 ms | 1.20 ms | 0.93× |
| `thread.cpu_pool.8` | 1.53 ms | 1.39 ms | 0.91× |
| `thread.channel_copy.int.1000msgs` | 802.80 µs | 833.91 µs | 1.04× |
| `thread.channel_copy.str1k.100msgs` | 155.96 µs | 162.82 µs | 1.04× |
| `thread.channel_copy.bytes64k.20msgs` | 309.72 µs | 240.62 µs | 0.78× |
| `thread.channel_copy.list10k.20msgs` | 2.72 ms | 2.66 ms | 0.98× |
| `thread.channel_copy.dict10k.20msgs` | 14.04 ms | 17.15 ms | 1.22× |
| `thread.channel_copy.recs1k.10msgs` | 5.50 ms | 6.77 ms | 1.23× |
| `thread.sharedq_enq.1k.1000msgs` | 77.52 µs | 84.64 µs | 1.09× |
| `thread.sharedq_deq.1k.1000msgs` | 102.87 µs | 102.06 µs | 0.99× |
| `thread.sharedq_bytes.1k.1000msgs` | 504.89 µs | 526.50 µs | 1.04× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 505.05 µs | 520.41 µs | 1.03× |
| `thread.sharedq_enq.65k.20msgs` | 59.60 µs | 71.05 µs | 1.19× |
| `thread.sharedq_deq.65k.20msgs` | 70.04 µs | 33.21 µs | 0.47× |
| `thread.sharedq_bytes.65k.20msgs` | 372.84 µs | 277.12 µs | 0.74× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 333.15 µs | 270.87 µs | 0.81× |
| `thread.sharedq_enq.1M.5msgs` | 429.04 µs | 506.91 µs | 1.18× |
| `thread.sharedq_deq.1M.5msgs` | 216.55 µs | 192.66 µs | 0.89× |
| `thread.sharedq_bytes.1M.5msgs` | 1.26 ms | 1.53 ms | 1.22× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.05 ms | 1.32 ms | 1.26× |
| `thread.result_copy.bytes64k` | 2.10 ms | 2.16 ms | 1.03× |
| `thread.result_copy.list10k` | 2.37 ms | 2.45 ms | 1.04× |
| `thread.result_copy.recs1k` | 3.20 ms | 3.79 ms | 1.19× |
| `thread.shared_array_write.1` | 3.64 ms | 3.57 ms | 0.98× |
| `thread.shared_array_write.4` | 1.88 ms | 1.86 ms | 0.99× |
| `thread.shared_array_read.1` | 3.06 ms | 3.05 ms | 1.00× |
| `thread.shared_array_read.4` | 1.58 ms | 1.59 ms | 1.01× |
| `thread.pingpong.100` | 2.19 ms | 2.28 ms | 1.04× |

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

> 完整逐项对照见 `docs/性能对比_CPython3.15.2_2026-12-28_上次对照.md`；本次仅 PyLua 侧重新实测（2 轮取最小），CPython 沿用 `compare_2026-12-27.json` 已有结果，上次为 2026-12-27 全量实测。

- **本次全量口径**：850 用例，807 个与 CPython 可比，全量可比用例几何平均耗时比 **0.99×**（上次 1.04×）；同口径 807 个可比用例几何平均耗时比 **1.04× → 0.99×（-5.0%）**。
- **PyLua 自身纵向变化**：全部 850 个可纵向对照用例 raw 几何平均 **0.95x**（中位 1.00x）；CPython 沿用未复测，raw 几何平均 **1.00x**（中位 1.00x）。
  - 变快 <0.95× 130 项、<0.90× 84 项，变慢 >1.05× 80 项、>1.10× 36 项，持平 ±5% 640 项。
- **主要改善（raw 本次/上次）**：`heapq.nlargest10.100` 0.04x（3.78×→0.15×）、`heapq.nlargest10.1k` 0.05x（2.42×→0.13×）、`heapq.nlargest10.10k` 0.07x（1.72×→0.13×）、`html.escape.100k` 0.10x（1.87×→0.18×）、`html.escape.10k` 0.10x（1.85×→0.18×）、`json.dumps_ascii_text.100k` 0.12x（0.71×→0.09×）、`urllib.parse.quote.100k` 0.12x（1.80×→0.22×）、`urllib.parse.quote.10k` 0.12x（1.79×→0.22×）、`functools.cmp_to_key.100` 0.24x（5.39×→1.28×）、`functools.cmp_to_key.1k` 0.24x（5.05×→1.21×）、`ipaddress.parse.100k` 0.33x（2.01×→0.67×）、`ipaddress.parse.10k` 0.34x（1.95×→0.67×）、`ser.loads_bytes.65k` 0.35x（6.33×→2.24×）、`str.decode_ascii.100k` 0.36x（2.38×→0.85×）、`ser.dumps_bytes.65k` 0.36x（5.95×→2.14×）。
- **明显回退项（raw >1.05×，需结合方差复测确认）**：`ser.loads_records.10k` 1.76x、`json.loads_records.10k` 1.52x、`ser.loads_strs.10k` 1.49x、`ser.loads_records.1k` 1.44x、`ser.roundtrip_records.10k` 1.42x、`str.translate.10k` 1.33x、`ser.roundtrip_records.1k` 1.32x、`ser.loads_dict.100k` 1.30x、`str.translate.100` 1.30x、`json.roundtrip_records.10k` 1.30x、`json.loads_strs.10k` 1.26x、`thread.sharedq_nowait_bytes.1M.5msgs` 1.26x。

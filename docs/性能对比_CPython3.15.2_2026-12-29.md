# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-29）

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
| 中位耗时比 | 1.19× |
| PyLua 更快（<1×） | 309 |
| 持平（1–1.5×） | 235 |
| 慢（1.5–10×） | 263 |
| 很慢（≥10×） | 0 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 120 |
| 0.5–1× | 189 |
| 1–2× | 369 |
| 2–5× | 122 |
| 5–10× | 7 |
| 10–50× | 0 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.60× | 0.80× | 14 | 9 | 0 | 0 |
| 字符串 | 76 | 1.10× | 1.21× | 29 | 47 | 0 | 0 |
| 正则 | 12 | 0.96× | 0.86× | 9 | 3 | 0 | 0 |
| bytes | 46 | 0.96× | 1.10× | 20 | 26 | 0 | 0 |
| list | 99 | 0.74× | 1.04× | 47 | 52 | 0 | 0 |
| tuple | 12 | 0.38× | 0.51× | 9 | 3 | 0 | 0 |
| dict | 71 | 1.23× | 1.20× | 21 | 50 | 0 | 0 |
| set | 36 | 1.20× | 1.24× | 12 | 24 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.11× | 1.62× | 10 | 51 | 0 | 0 |
| 函数调用 | 19 | 1.28× | 1.33× | 6 | 13 | 0 | 0 |
| 类与对象 | 37 | 1.65× | 1.77× | 2 | 35 | 0 | 0 |
| 变量访问 | 4 | 0.56× | 0.91× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.03× | 1.33× | 6 | 15 | 0 | 0 |
| collections | 12 | 1.31× | 1.25× | 1 | 11 | 0 | 0 |
| heapq/bisect | 14 | 0.59× | 0.81× | 12 | 2 | 0 | 0 |
| array/struct | 15 | 1.22× | 1.08× | 6 | 9 | 0 | 0 |
| datetime | 6 | 1.42× | 1.69× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.23× | 2.81× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 1.79× | 2.42× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.58× | 0.92× | 3 | 1 | 0 | 0 |
| zlib | 6 | 1.34× | 1.56× | 3 | 3 | 0 | 0 |
| random | 5 | 0.20× | 0.41× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.20× | 0.98× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.37× | 1.54× | 5 | 12 | 0 | 0 |
| JSON | 37 | 0.57× | 0.67× | 30 | 7 | 0 | 0 |
| 序列化 | 37 | 0.74× | 0.79× | 24 | 13 | 0 | 0 |
| 文件IO | 14 | 1.18× | 1.12× | 3 | 11 | 0 | 0 |
| functools | 5 | 1.52× | 1.55× | 0 | 5 | 0 | 0 |
| operator | 4 | 1.34× | 2.01× | 2 | 2 | 0 | 0 |
| string | 4 | 1.52× | 2.43× | 2 | 2 | 0 | 0 |
| textwrap | 4 | 1.53× | 1.56× | 0 | 4 | 0 | 0 |
| difflib | 2 | 2.14× | 2.21× | 0 | 2 | 0 | 0 |
| urllib.parse | 8 | 0.98× | 1.34× | 2 | 6 | 0 | 0 |
| ipaddress | 4 | 0.94× | 1.28× | 2 | 2 | 0 | 0 |
| fnmatch | 2 | 1.11× | 1.12× | 0 | 2 | 0 | 0 |
| shlex | 2 | 1.39× | 1.41× | 0 | 2 | 0 | 0 |
| configparser | 4 | 0.45× | 0.94× | 4 | 0 | 0 | 0 |
| tomllib | 2 | 1.76× | 1.80× | 0 | 2 | 0 | 0 |
| hmac | 2 | 1.13× | 1.23× | 0 | 2 | 0 | 0 |
| binascii | 6 | 1.07× | 1.32× | 2 | 4 | 0 | 0 |
| uuid | 4 | 2.40× | 2.75× | 0 | 4 | 0 | 0 |
| gzip | 4 | 1.39× | 1.55× | 1 | 3 | 0 | 0 |
| pathlib/posixpath | 4 | 1.63× | 2.39× | 0 | 4 | 0 | 0 |
| pprint | 2 | 1.95× | 1.97× | 0 | 2 | 0 | 0 |
| colorsys | 2 | 1.49× | 1.50× | 0 | 2 | 0 | 0 |
| quopri | 4 | 2.02× | 2.24× | 0 | 4 | 0 | 0 |
| email | 3 | 0.69× | 0.40× | 2 | 1 | 0 | 0 |
| html | 2 | 0.19× | 0.19× | 2 | 0 | 0 | 0 |
| math | 8 | 1.40× | 1.39× | 0 | 8 | 0 | 0 |
| sqlite3 | 2 | 3.23× | 3.42× | 0 | 2 | 0 | 0 |
| utf8字符串比较 | 25 | 1.43× | 1.27× | 7 | 18 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 606.51 µs | 190 ns | 0.00× |
| `range.sum.10k` | 57.92 µs | 191 ns | 0.00× |
| `statistics.mean.100k` | 196.97 ms | 6.09 ms | 0.03× |
| `statistics.mean.1k` | 2.04 ms | 63.75 µs | 0.03× |
| `random.shuffle.10k` | 94.93 ms | 3.13 ms | 0.03× |
| `list.index_method.10k` | 441.95 µs | 14.79 µs | 0.03× |
| `random.shuffle.1k` | 9.51 ms | 320.56 µs | 0.03× |
| `list.count.10k` | 419.12 µs | 15.45 µs | 0.04× |
| `bytes.sum.100k` | 230.56 µs | 11.23 µs | 0.05× |
| `bytes.sum.10k` | 23.60 µs | 1.27 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `utf8.cjk_replace.10k` | 84.03 µs | 531.80 µs | 6.33× |
| `str.repeat.100k` | 3.29 µs | 20.68 µs | 6.29× |
| `bytes.repeat.100k` | 3.25 µs | 20.43 µs | 6.29× |
| `utf8.cjk_slice.10k` | 408 ns | 2.39 µs | 5.86× |
| `bytes.repeat.10k` | 338 ns | 1.84 µs | 5.46× |
| `class.dunder_iter.10k` | 893.71 µs | 4.54 ms | 5.08× |
| `str.repeat.10k` | 349 ns | 1.75 µs | 5.02× |
| `decimal.div.10k` | 1.09 ms | 4.63 ms | 4.24× |
| `str.slice.10k` | 214 ns | 834 ns | 3.90× |
| `utf8.cjk_slice.1k` | 118 ns | 448 ns | 3.80× |
| `exc.keyerror.10k` | 872.93 µs | 3.30 ms | 3.78× |
| `str.encode_ascii.10k` | 231 ns | 867 ns | 3.75× |
| `bytes.slice.10k` | 223 ns | 817 ns | 3.66× |
| `str.iter.1` | 18 ns | 66 ns | 3.65× |
| `list.sort_key_itemgetter.100` | 3.41 µs | 12.34 µs | 3.62× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.63 ms | 427.93 µs | 0.12× | 848% |
| `int.mul.100k` | 3.44 ms | 461.99 µs | 0.13× | 744% |
| `int.divmod.100k` | 4.09 ms | 605.83 µs | 0.15× | 675% |
| `int.bitops.100k` | 4.91 ms | 611.49 µs | 0.12× | 803% |
| `int.powmod.10k` | 3.65 ms | 2.91 ms | 0.80× | 125% |
| `bigint.mul.10k` | 900.89 µs | 1.53 ms | 1.70× | 59% |
| `bigint.mul1024.1k` | 802.73 µs | 1.10 ms | 1.36× | 73% |
| `bigint.div2048d1024.1k` | 2.91 ms | 3.43 ms | 1.18× | 85% |
| `bigint.to_str1024.1k` | 2.37 ms | 5.28 ms | 2.23× | 45% |
| `bigint.from_str1024.1k` | 1.20 ms | 2.06 ms | 1.71× | 58% |
| `float.add.100k` | 1.20 ms | 296.57 µs | 0.25× | 406% |
| `float.mul.100k` | 1.82 ms | 411.66 µs | 0.23× | 441% |
| `float.div.100k` | 1.83 ms | 597.46 µs | 0.33× | 307% |
| `float.mixed.100k` | 2.79 ms | 635.01 µs | 0.23× | 439% |
| `float.sqrt.100k` | 3.55 ms | 2.40 ms | 0.67× | 148% |
| `float.trig.10k` | 1.38 ms | 1.06 ms | 0.76× | 131% |
| `int.to_str.10k` | 516.05 µs | 737.79 µs | 1.43× | 70% |
| `int.from_str.10k` | 538.59 µs | 508.38 µs | 0.94× | 106% |
| `float.str.10k` | 2.38 ms | 1.29 ms | 0.54× | 185% |
| `float.fmt_f.10k` | 1.11 ms | 1.44 ms | 1.30× | 77% |
| `float.fmt_3f.10k` | 1.34 ms | 1.94 ms | 1.44× | 69% |
| `float.fmt_e.10k` | 2.32 ms | 2.49 ms | 1.07× | 93% |
| `float.from_str.10k` | 977.98 µs | 963.79 µs | 0.99× | 101% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 230 ns | 362 ns | 1.57× | 64% |
| `str.concat_plus.1k` | 45.17 µs | 84.22 µs | 1.86× | 54% |
| `str.join.1` | 21 ns | 38 ns | 1.81× | 55% |
| `str.join.100` | 596 ns | 670 ns | 1.12× | 89% |
| `str.join.10k` | 51.32 µs | 48.33 µs | 0.94× | 106% |
| `str.join_ints.1` | 64 ns | 140 ns | 2.20× | 45% |
| `str.join_ints.100` | 4.08 µs | 4.20 µs | 1.03× | 97% |
| `str.join_ints.10k` | 380.63 µs | 415.27 µs | 1.09× | 92% |
| `str.repeat.100` | 55 ns | 102 ns | 1.86× | 54% |
| `str.repeat.10k` | 349 ns | 1.75 µs | 5.02× | 20% |
| `str.repeat.100k` | 3.29 µs | 20.68 µs | 6.29× | 16% |
| `str.slice.1` | 23 ns | 34 ns | 1.47× | 68% |
| `str.slice.100` | 35 ns | 61 ns | 1.72× | 58% |
| `str.slice.10k` | 214 ns | 834 ns | 3.90× | 26% |
| `str.index.100k` | 2.71 ms | 2.53 ms | 0.93× | 107% |
| `str.iter.1` | 18 ns | 66 ns | 3.65× | 27% |
| `str.iter.100` | 1.10 µs | 2.90 µs | 2.63× | 38% |
| `str.iter.10k` | 112.71 µs | 282.81 µs | 2.51× | 40% |
| `str.iter.100k` | 1.17 ms | 3.10 ms | 2.66× | 38% |
| `str.iter_ord.100` | 1.02 µs | 781 ns | 0.77× | 130% |
| `str.iter_ord.10k` | 89.52 µs | 65.29 µs | 0.73× | 137% |
| `str.iter_ord.100k` | 920.93 µs | 650.93 µs | 0.71× | 141% |
| `str.find_last.100` | 38 ns | 49 ns | 1.29× | 77% |
| `str.find_last.10k` | 989 ns | 388 ns | 0.39× | 255% |
| `str.find_last.100k` | 9.10 µs | 3.51 µs | 0.39× | 259% |
| `str.find_miss.100` | 36 ns | 47 ns | 1.31× | 77% |
| `str.find_miss.10k` | 988 ns | 394 ns | 0.40× | 251% |
| `str.find_miss.100k` | 8.97 µs | 3.09 µs | 0.34× | 290% |
| `str.count.100` | 67 ns | 55 ns | 0.82× | 122% |
| `str.count.10k` | 4.76 µs | 1.39 µs | 0.29× | 343% |
| `str.count.100k` | 47.00 µs | 12.05 µs | 0.26× | 390% |
| `str.replace.100` | 77 ns | 142 ns | 1.84× | 54% |
| `str.replace.10k` | 3.86 µs | 3.31 µs | 0.86× | 117% |
| `str.replace.100k` | 37.81 µs | 25.20 µs | 0.67× | 150% |
| `str.split_space.100` | 325 ns | 530 ns | 1.63× | 61% |
| `str.split_space.10k` | 30.90 µs | 34.04 µs | 1.10× | 91% |
| `str.split_space.100k` | 286.64 µs | 347.45 µs | 1.21× | 82% |
| `str.split_sep.1` | 40 ns | 96 ns | 2.42× | 41% |
| `str.split_sep.100` | 1.84 µs | 2.00 µs | 1.09× | 92% |
| `str.split_sep.10k` | 155.26 µs | 168.85 µs | 1.09× | 92% |
| `str.splitlines.1` | 73 ns | 101 ns | 1.40× | 72% |
| `str.splitlines.100` | 6.09 µs | 3.31 µs | 0.54× | 184% |
| `str.splitlines.10k` | 722.83 µs | 615.65 µs | 0.85× | 117% |
| `str.upper.100` | 64 ns | 79 ns | 1.23× | 81% |
| `str.upper.10k` | 2.34 µs | 1.01 µs | 0.43× | 232% |
| `str.upper.100k` | 25.42 µs | 4.50 µs | 0.18× | 565% |
| `str.lower.100` | 61 ns | 79 ns | 1.29× | 77% |
| `str.lower.10k` | 2.11 µs | 993 ns | 0.47× | 213% |
| `str.lower.100k` | 19.80 µs | 4.50 µs | 0.23× | 440% |
| `str.translate.100` | 368 ns | 238 ns | 0.65× | 155% |
| `str.translate.10k` | 5.53 µs | 11.91 µs | 2.16× | 46% |
| `str.cmp.1` | 1.81 ms | 2.47 ms | 1.36× | 74% |
| `str.cmp.100` | 18.69 µs | 31.36 µs | 1.68× | 60% |
| `str.hash.1` | 4.50 ms | 3.76 ms | 0.84× | 120% |
| `str.hash.10` | 472.81 µs | 374.13 µs | 0.79× | 126% |
| `str.hash.100` | 42.86 µs | 41.86 µs | 0.98× | 102% |
| `str.encode_ascii.100` | 41 ns | 75 ns | 1.80× | 55% |
| `str.encode_ascii.10k` | 231 ns | 867 ns | 3.75× | 27% |
| `str.encode_ascii.100k` | 1.83 µs | 4.03 µs | 2.20× | 46% |
| `str.encode_cjk.100` | 178 ns | 98 ns | 0.55× | 182% |
| `str.encode_cjk.10k` | 12.43 µs | 2.48 µs | 0.20× | 501% |
| `str.decode_ascii.100` | 46 ns | 78 ns | 1.67× | 60% |
| `str.decode_ascii.10k` | 522 ns | 869 ns | 1.66× | 60% |
| `str.decode_ascii.100k` | 4.57 µs | 4.04 µs | 0.88× | 113% |
| `str.decode_cjk.100` | 199 ns | 187 ns | 0.94× | 106% |
| `str.decode_cjk.10k` | 14.19 µs | 5.80 µs | 0.41× | 245% |
| `str.fmt_pct.10k` | 2.06 ms | 2.52 ms | 1.23× | 82% |
| `str.fmt_method.10k` | 2.65 ms | 3.56 ms | 1.34× | 74% |
| `str.fstring.10k` | 2.17 ms | 2.58 ms | 1.19× | 84% |
| `str.fstring_align.10k` | 5.25 ms | 6.10 ms | 1.16× | 86% |
| `str.isalpha.100k` | 3.12 ms | 4.55 ms | 1.46× | 69% |
| `str.chr_ord.100k` | 3.42 ms | 3.87 ms | 1.13× | 88% |
| `str.in_list.10k` | 1.30 ms | 1.76 ms | 1.36× | 74% |
| `str.startswith.100k` | 2.22 ms | 3.37 ms | 1.52× | 66% |
| `str.strip.100k` | 3.53 ms | 7.79 ms | 2.21× | 45% |
| `str.zfill_center.10k` | 1.30 ms | 1.81 ms | 1.39× | 72% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.27 µs | 2.67 µs | 0.82× | 122% |
| `re.search_hit.10k` | 340.88 µs | 278.49 µs | 0.82× | 122% |
| `re.search_miss.100` | 2.67 µs | 1.97 µs | 0.74× | 136% |
| `re.search_miss.10k` | 340.80 µs | 280.17 µs | 0.82× | 122% |
| `re.findall.100` | 2.89 µs | 2.65 µs | 0.92× | 109% |
| `re.findall.10k` | 182.45 µs | 179.34 µs | 0.98× | 102% |
| `re.sub.100` | 2.37 µs | 2.54 µs | 1.07× | 93% |
| `re.sub.10k` | 193.61 µs | 158.14 µs | 0.82× | 122% |
| `re.split.100` | 2.75 µs | 2.37 µs | 0.86× | 116% |
| `re.split.10k` | 188.45 µs | 133.88 µs | 0.71× | 141% |
| `re.compile_cached.10k` | 1.25 ms | 2.55 ms | 2.04× | 49% |
| `re.match_log.10k` | 4.16 ms | 6.11 ms | 1.47× | 68% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 21 ns | 38 ns | 1.80× | 56% |
| `bytes.join.100` | 719 ns | 608 ns | 0.85× | 118% |
| `bytes.join.10k` | 298.02 µs | 113.60 µs | 0.38× | 262% |
| `bytes.repeat.100` | 48 ns | 95 ns | 2.01× | 50% |
| `bytes.repeat.10k` | 338 ns | 1.84 µs | 5.46× | 18% |
| `bytes.repeat.100k` | 3.25 µs | 20.43 µs | 6.29× | 16% |
| `bytes.slice.1` | 29 ns | 44 ns | 1.55× | 65% |
| `bytes.slice.100` | 41 ns | 55 ns | 1.33× | 75% |
| `bytes.slice.10k` | 223 ns | 817 ns | 3.66× | 27% |
| `bytes.index.100k` | 2.20 ms | 1.56 ms | 0.71× | 141% |
| `bytes.iter.100` | 1.26 µs | 2.08 µs | 1.65× | 61% |
| `bytes.iter.10k` | 137.66 µs | 201.51 µs | 1.46× | 68% |
| `bytes.iter.100k` | 1.43 ms | 2.01 ms | 1.40× | 71% |
| `bytes.sum.100` | 293 ns | 66 ns | 0.23× | 444% |
| `bytes.sum.10k` | 23.60 µs | 1.27 µs | 0.05× | 1864% |
| `bytes.sum.100k` | 230.56 µs | 11.23 µs | 0.05× | 2054% |
| `bytes.find_last.100` | 42 ns | 48 ns | 1.13× | 88% |
| `bytes.find_last.10k` | 989 ns | 403 ns | 0.41× | 246% |
| `bytes.find_last.100k` | 8.91 µs | 3.04 µs | 0.34× | 293% |
| `bytes.hex.100` | 88 ns | 120 ns | 1.36× | 73% |
| `bytes.hex.10k` | 5.07 µs | 4.97 µs | 0.98× | 102% |
| `bytes.hex.100k` | 48.78 µs | 39.59 µs | 0.81× | 123% |
| `bytes.fromhex.100` | 138 ns | 152 ns | 1.10× | 91% |
| `bytes.fromhex.10k` | 8.87 µs | 8.37 µs | 0.94× | 106% |
| `bytes.fromhex.100k` | 87.28 µs | 76.67 µs | 0.88× | 114% |
| `bytes.split.1` | 39 ns | 96 ns | 2.44× | 41% |
| `bytes.split.100` | 1.56 µs | 1.80 µs | 1.15× | 87% |
| `bytes.split.10k` | 194.03 µs | 414.30 µs | 2.14× | 47% |
| `bytes.replace.100` | 104 ns | 100 ns | 0.97× | 103% |
| `bytes.replace.10k` | 5.02 µs | 2.71 µs | 0.54× | 185% |
| `bytes.replace.100k` | 51.26 µs | 22.46 µs | 0.44× | 228% |
| `bytes.from_list.1` | 47 ns | 52 ns | 1.10× | 91% |
| `bytes.from_list.100` | 328 ns | 178 ns | 0.54× | 184% |
| `bytes.from_list.10k` | 26.53 µs | 12.20 µs | 0.46× | 218% |
| `int.to_bytes.100k` | 4.45 ms | 8.65 ms | 1.94× | 51% |
| `int.from_bytes.100k` | 6.55 ms | 3.38 ms | 0.52× | 194% |
| `bytearray.append.1` | 123 ns | 166 ns | 1.35× | 74% |
| `bytearray.append.100` | 2.10 µs | 2.28 µs | 1.09× | 92% |
| `bytearray.append.10k` | 189.56 µs | 201.94 µs | 1.07× | 94% |
| `bytearray.extend.100` | 110 ns | 162 ns | 1.46× | 68% |
| `bytearray.extend.10k` | 5.40 µs | 4.58 µs | 0.85× | 118% |
| `bytearray.index.100k` | 2.27 ms | 1.55 ms | 0.68× | 146% |
| `bytearray.iter.100` | 1.29 µs | 2.09 µs | 1.62× | 62% |
| `bytearray.iter.10k` | 144.09 µs | 201.80 µs | 1.40× | 71% |
| `memoryview.iter.10k` | 159.23 µs | 204.29 µs | 1.28× | 78% |
| `memoryview.iter.100k` | 1.64 ms | 2.05 ms | 1.25× | 80% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 11.56 ms | 9.10 ms | 0.79× | 127% |
| `list.from_range.1` | 71 ns | 112 ns | 1.58× | 63% |
| `list.from_range.100` | 266 ns | 264 ns | 0.99× | 101% |
| `list.from_range.10k` | 74.00 µs | 11.17 µs | 0.15× | 663% |
| `list.from_range.100k` | 984.01 µs | 119.39 µs | 0.12× | 824% |
| `list.append.1` | 83 ns | 137 ns | 1.65× | 61% |
| `list.append.100` | 1.46 µs | 2.21 µs | 1.51× | 66% |
| `list.append.10k` | 168.61 µs | 179.11 µs | 1.06× | 94% |
| `list.append.100k` | 2.26 ms | 1.98 ms | 0.88× | 114% |
| `list.compr.1` | 72 ns | 106 ns | 1.48× | 68% |
| `list.compr.100` | 1.44 µs | 1.77 µs | 1.24× | 81% |
| `list.compr.10k` | 233.08 µs | 146.38 µs | 0.63× | 159% |
| `list.compr.100k` | 2.86 ms | 1.65 ms | 0.58× | 174% |
| `list.compr_cond.100` | 2.60 µs | 2.72 µs | 1.04× | 96% |
| `list.compr_cond.10k` | 330.50 µs | 232.86 µs | 0.70× | 142% |
| `list.extend.100` | 139 ns | 290 ns | 2.08× | 48% |
| `list.extend.10k` | 12.57 µs | 15.00 µs | 1.19× | 84% |
| `list.extend.100k` | 302.37 µs | 154.93 µs | 0.51× | 195% |
| `list.iter.100` | 1.04 µs | 224 ns | 0.21× | 466% |
| `list.iter.10k` | 107.35 µs | 17.68 µs | 0.16× | 607% |
| `list.iter.100k` | 1.55 ms | 172.59 µs | 0.11× | 897% |
| `list.sum.100` | 287 ns | 54 ns | 0.19× | 531% |
| `list.sum.10k` | 22.43 µs | 1.88 µs | 0.08× | 1194% |
| `list.sum.100k` | 268.96 µs | 17.41 µs | 0.06× | 1545% |
| `list.index.100` | 2.75 ms | 2.05 ms | 0.75× | 134% |
| `list.index.10k` | 3.25 ms | 2.14 ms | 0.66× | 152% |
| `list.slice_copy.100` | 132 ns | 203 ns | 1.55× | 65% |
| `list.slice_copy.10k` | 12.64 µs | 8.22 µs | 0.65× | 154% |
| `list.slice_copy.100k` | 311.36 µs | 86.79 µs | 0.28× | 359% |
| `list.slice_step.100` | 68 ns | 190 ns | 2.81× | 36% |
| `list.slice_step.10k` | 8.90 µs | 7.31 µs | 0.82× | 122% |
| `list.slice_step.100k` | 380.19 µs | 72.07 µs | 0.19× | 528% |
| `list.stack.100k` | 3.63 ms | 3.43 ms | 0.95× | 106% |
| `list.insert0.1` | 88 ns | 154 ns | 1.75× | 57% |
| `list.insert0.100` | 3.18 µs | 3.46 µs | 1.09× | 92% |
| `list.insert0.1k` | 104.82 µs | 64.36 µs | 0.61× | 163% |
| `list.pop0.1` | 43 ns | 111 ns | 2.61× | 38% |
| `list.pop0.100` | 2.60 µs | 3.90 µs | 1.50× | 67% |
| `list.pop0.1k` | 47.46 µs | 59.79 µs | 1.26× | 79% |
| `list.del0.1` | 74 ns | 175 ns | 2.36× | 42% |
| `list.del0.100` | 2.70 µs | 3.76 µs | 1.39× | 72% |
| `list.del0.1k` | 119.86 µs | 57.27 µs | 0.48× | 209% |
| `list.in_last.1` | 1.97 ms | 2.97 ms | 1.51× | 66% |
| `list.in_last.100` | 481.15 µs | 88.83 µs | 0.18× | 542% |
| `list.in_last.10k` | 480.70 µs | 44.74 µs | 0.09× | 1074% |
| `list.in_miss.1` | 2.10 ms | 2.99 ms | 1.43× | 70% |
| `list.in_miss.100` | 483.54 µs | 89.49 µs | 0.19× | 540% |
| `list.in_miss.10k` | 484.12 µs | 45.32 µs | 0.09× | 1068% |
| `list.index_method.100` | 465.61 µs | 47.44 µs | 0.10× | 981% |
| `list.index_method.10k` | 441.95 µs | 14.79 µs | 0.03× | 2987% |
| `list.count.100` | 441.35 µs | 47.50 µs | 0.11× | 929% |
| `list.count.10k` | 419.12 µs | 15.45 µs | 0.04× | 2713% |
| `list.reverse_slice.100` | 153 ns | 271 ns | 1.77× | 57% |
| `list.reverse_slice.10k` | 12.73 µs | 14.36 µs | 1.13× | 89% |
| `list.reverse_slice.100k` | 436.64 µs | 131.42 µs | 0.30× | 332% |
| `list.reverse.100` | 160 ns | 246 ns | 1.54× | 65% |
| `list.reverse.10k` | 15.39 µs | 11.63 µs | 0.76× | 132% |
| `list.reverse.100k` | 319.66 µs | 139.18 µs | 0.44× | 230% |
| `list.sort_int.1` | 75 ns | 181 ns | 2.41× | 41% |
| `list.sort_int.100` | 2.63 µs | 6.06 µs | 2.30× | 43% |
| `list.sort_int.10k` | 774.59 µs | 721.07 µs | 0.93× | 107% |
| `list.sort_float.100` | 2.30 µs | 5.46 µs | 2.37× | 42% |
| `list.sort_float.10k` | 723.47 µs | 698.27 µs | 0.97× | 104% |
| `list.sort_str.100` | 3.89 µs | 9.48 µs | 2.44× | 41% |
| `list.sort_str.1k` | 71.79 µs | 98.45 µs | 1.37× | 73% |
| `list.sort_presorted.100` | 414 ns | 1.29 µs | 3.11× | 32% |
| `list.sort_presorted.10k` | 32.56 µs | 90.85 µs | 2.79× | 36% |
| `list.sort_revsorted.100` | 491 ns | 1.33 µs | 2.70× | 37% |
| `list.sort_revsorted.10k` | 41.61 µs | 93.74 µs | 2.25× | 44% |
| `list.sort_key_lambda.100` | 5.42 µs | 7.76 µs | 1.43× | 70% |
| `list.sort_key_lambda.1k` | 75.55 µs | 73.47 µs | 0.97× | 103% |
| `list.sort_key_tuple.100` | 5.02 µs | 8.80 µs | 1.75× | 57% |
| `list.sort_key_tuple.1k` | 69.14 µs | 76.15 µs | 1.10× | 91% |
| `list.sort_key_itemgetter.100` | 3.41 µs | 12.34 µs | 3.62× | 28% |
| `list.sort_key_itemgetter.1k` | 53.60 µs | 108.38 µs | 2.02× | 49% |
| `list.sort_inplace.100` | 2.64 µs | 5.15 µs | 1.95× | 51% |
| `list.sort_inplace.10k` | 776.71 µs | 662.11 µs | 0.85× | 117% |
| `list.min_max.100` | 930.92 µs | 284.33 µs | 0.31× | 327% |
| `list.min_max.10k` | 827.65 µs | 192.99 µs | 0.23× | 429% |
| `list.min_max.100k` | 873.22 µs | 196.13 µs | 0.22× | 445% |
| `list.map_lambda.100` | 3.02 µs | 4.95 µs | 1.64× | 61% |
| `list.map_lambda.10k` | 320.66 µs | 431.07 µs | 1.34× | 74% |
| `list.compr_call.100` | 2.53 µs | 3.80 µs | 1.50× | 67% |
| `list.compr_call.10k` | 301.15 µs | 342.42 µs | 1.14× | 88% |
| `list.filter.100` | 1.18 µs | 1.40 µs | 1.19× | 84% |
| `list.filter.10k` | 115.51 µs | 120.31 µs | 1.04× | 96% |
| `list.filter.100k` | 1.21 ms | 1.22 ms | 1.01× | 99% |
| `list.zip.100` | 1.75 µs | 2.16 µs | 1.23× | 81% |
| `list.zip.10k` | 332.25 µs | 505.65 µs | 1.52× | 66% |
| `list.enumerate.100` | 1.24 µs | 1.99 µs | 1.60× | 63% |
| `list.enumerate.10k` | 263.96 µs | 480.34 µs | 1.82× | 55% |
| `list.copy.100` | 146 ns | 137 ns | 0.94× | 106% |
| `list.copy.10k` | 12.74 µs | 5.06 µs | 0.40× | 252% |
| `list.copy.100k` | 425.56 µs | 66.79 µs | 0.16× | 637% |
| `list.mul.100` | 133 ns | 171 ns | 1.29× | 77% |
| `list.mul.10k` | 4.24 µs | 4.10 µs | 0.97× | 103% |
| `list.mul.100k` | 225.99 µs | 34.09 µs | 0.15× | 663% |
| `list.unpack10.100k` | 2.49 ms | 2.58 ms | 1.04× | 96% |
| `list.starargs10.100k` | 8.66 ms | 18.24 ms | 2.11× | 47% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.51 ms | 6.36 ms | 1.15× | 87% |
| `tuple.build.1` | 22 ns | 63 ns | 2.79× | 36% |
| `tuple.build.100` | 152 ns | 134 ns | 0.88× | 114% |
| `tuple.build.10k` | 13.06 µs | 6.62 µs | 0.51× | 197% |
| `tuple.unpack5.100k` | 1.94 ms | 1.98 ms | 1.02× | 98% |
| `tuple.index.100k` | 1.87 ms | 1.41 ms | 0.75× | 133% |
| `tuple.iter.100` | 1.00 µs | 224 ns | 0.22× | 448% |
| `tuple.iter.10k` | 102.50 µs | 17.25 µs | 0.17× | 594% |
| `tuple.iter.100k` | 1.51 ms | 169.29 µs | 0.11× | 891% |
| `tuple.sum.100` | 232 ns | 55 ns | 0.24× | 420% |
| `tuple.sum.10k` | 19.69 µs | 1.95 µs | 0.10× | 1012% |
| `tuple.sum.100k` | 235.70 µs | 17.91 µs | 0.08× | 1316% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 8.56 ms | 16.80 ms | 1.96× | 51% |
| `dict.build_int.1` | 72 ns | 136 ns | 1.89× | 53% |
| `dict.build_int.100` | 1.99 µs | 4.09 µs | 2.06× | 49% |
| `dict.build_int.10k` | 291.34 µs | 472.84 µs | 1.62× | 62% |
| `dict.build_int.100k` | 4.75 ms | 5.45 ms | 1.15× | 87% |
| `dict.build_str.1` | 41 ns | 117 ns | 2.85× | 35% |
| `dict.build_str.100` | 2.15 µs | 4.51 µs | 2.10× | 48% |
| `dict.build_str.10k` | 289.96 µs | 574.36 µs | 1.98× | 50% |
| `dict.build_str.100k` | 6.02 ms | 6.89 ms | 1.15× | 87% |
| `dict.get_int.1` | 2.92 ms | 2.79 ms | 0.96× | 104% |
| `dict.get_int.100` | 2.92 ms | 3.10 ms | 1.06× | 94% |
| `dict.get_int.10k` | 3.12 ms | 3.52 ms | 1.13× | 89% |
| `dict.get_str.1` | 2.91 ms | 2.57 ms | 0.88× | 113% |
| `dict.get_str.100` | 3.21 ms | 3.48 ms | 1.08× | 92% |
| `dict.get_str.10k` | 3.91 ms | 3.78 ms | 0.97× | 103% |
| `dict.in_miss.1` | 2.77 ms | 3.03 ms | 1.09× | 91% |
| `dict.in_miss.100` | 3.26 ms | 3.02 ms | 0.93× | 108% |
| `dict.in_miss.10k` | 4.82 ms | 3.15 ms | 0.66× | 153% |
| `dict.get_default.1` | 3.67 ms | 5.54 ms | 1.51× | 66% |
| `dict.get_default.100` | 4.15 ms | 5.96 ms | 1.44× | 70% |
| `dict.get_default.10k` | 5.38 ms | 6.20 ms | 1.15× | 87% |
| `dict.set_overwrite.1` | 2.69 ms | 2.38 ms | 0.88× | 113% |
| `dict.set_overwrite.100` | 27.28 µs | 31.77 µs | 1.16× | 86% |
| `dict.set_overwrite.10k` | 388 ns | 502 ns | 1.29× | 77% |
| `dict.del_add.1` | 158 ns | 373 ns | 2.35× | 42% |
| `dict.del_add.100` | 4.36 µs | 8.57 µs | 1.97× | 51% |
| `dict.del_add.10k` | 640.38 µs | 906.74 µs | 1.42× | 71% |
| `dict.iter_keys.1` | 39 ns | 49 ns | 1.25× | 80% |
| `dict.iter_keys.100` | 1.13 µs | 1.15 µs | 1.01× | 99% |
| `dict.iter_keys.10k` | 115.29 µs | 110.15 µs | 0.96× | 105% |
| `dict.iter_keys.100k` | 1.25 ms | 1.10 ms | 0.88× | 114% |
| `dict.iter_values.100` | 1.26 µs | 1.28 µs | 1.01× | 99% |
| `dict.iter_values.10k` | 123.06 µs | 119.62 µs | 0.97× | 103% |
| `dict.iter_values.100k` | 1.73 ms | 1.20 ms | 0.69× | 145% |
| `dict.iter_items.100` | 1.64 µs | 1.67 µs | 1.02× | 98% |
| `dict.iter_items.10k` | 162.91 µs | 157.00 µs | 0.96× | 104% |
| `dict.iter_items.100k` | 2.15 ms | 1.59 ms | 0.74× | 135% |
| `dict.items_list.1` | 7.31 ms | 12.77 ms | 1.75× | 57% |
| `dict.items_list.100` | 988.19 µs | 1.66 ms | 1.68× | 59% |
| `dict.items_list.10k` | 1.74 ms | 2.39 ms | 1.37× | 73% |
| `dict.keys_list.1` | 6.72 ms | 11.23 ms | 1.67× | 60% |
| `dict.keys_list.100` | 286.03 µs | 205.16 µs | 0.72× | 139% |
| `dict.keys_list.10k` | 202.73 µs | 124.55 µs | 0.61× | 163% |
| `dict.compr.1` | 77 ns | 120 ns | 1.56× | 64% |
| `dict.compr.100` | 2.43 µs | 3.05 µs | 1.26× | 80% |
| `dict.compr.10k` | 314.87 µs | 391.77 µs | 1.24× | 80% |
| `dict.zip.1` | 15.25 ms | 22.23 ms | 1.46× | 69% |
| `dict.zip.100` | 2.13 ms | 1.84 ms | 0.86× | 116% |
| `dict.zip.10k` | 3.26 ms | 2.04 ms | 0.63× | 160% |
| `dict.fromkeys.1` | 10.34 ms | 12.95 ms | 1.25× | 80% |
| `dict.fromkeys.100` | 1.81 ms | 1.01 ms | 0.56× | 179% |
| `dict.fromkeys.10k` | 2.50 ms | 1.40 ms | 0.56× | 178% |
| `dict.copy.1` | 49 ns | 93 ns | 1.90× | 53% |
| `dict.copy.100` | 239 ns | 280 ns | 1.17× | 85% |
| `dict.copy.10k` | 19.99 µs | 47.06 µs | 2.35× | 42% |
| `dict.copy.100k` | 1.07 ms | 435.31 µs | 0.41× | 246% |
| `dict.update.1` | 6.38 ms | 10.51 ms | 1.65× | 61% |
| `dict.update.100` | 242.36 µs | 287.35 µs | 1.19× | 84% |
| `dict.update.10k` | 365.69 µs | 493.28 µs | 1.35× | 74% |
| `dict.merge_bar.1` | 5.64 ms | 12.55 ms | 2.23× | 45% |
| `dict.merge_bar.100` | 1.62 ms | 1.85 ms | 1.15× | 87% |
| `dict.merge_bar.10k` | 4.04 ms | 2.15 ms | 0.53× | 188% |
| `dict.setdefault.100` | 4.13 µs | 9.67 µs | 2.34× | 43% |
| `dict.setdefault.1k` | 37.70 µs | 105.74 µs | 2.80× | 36% |
| `dict.pop.1` | 7.62 ms | 16.08 ms | 2.11× | 47% |
| `dict.pop.100` | 3.05 ms | 4.22 ms | 1.38× | 72% |
| `dict.pop.10k` | 3.53 ms | 4.67 ms | 1.32× | 75% |
| `dict.nested_access.100k` | 3.32 ms | 2.67 ms | 0.81× | 124% |
| `dict.wordcount.100` | 3.70 µs | 8.40 µs | 2.27× | 44% |
| `dict.wordcount.10k` | 329.90 µs | 500.07 µs | 1.52× | 66% |
| `dict.len.100k` | 1.68 ms | 2.01 ms | 1.20× | 84% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 8.77 ms | 18.58 ms | 2.12× | 47% |
| `set.build.1` | 99 ns | 203 ns | 2.05× | 49% |
| `set.build.100` | 1.85 µs | 4.06 µs | 2.19× | 46% |
| `set.build.10k` | 343.06 µs | 458.59 µs | 1.34× | 75% |
| `set.build.100k` | 3.66 ms | 5.59 ms | 1.52× | 66% |
| `set.from_list.100` | 926 ns | 1.30 µs | 1.41× | 71% |
| `set.from_list.10k` | 325.80 µs | 178.95 µs | 0.55× | 182% |
| `set.from_list.100k` | 2.92 ms | 2.07 ms | 0.71× | 141% |
| `set.in_int.1` | 3.11 ms | 3.50 ms | 1.13× | 89% |
| `set.in_int.100` | 3.13 ms | 3.83 ms | 1.22× | 82% |
| `set.in_int.10k` | 3.38 ms | 4.20 ms | 1.24× | 81% |
| `set.in_miss.1` | 2.78 ms | 3.34 ms | 1.20× | 83% |
| `set.in_miss.100` | 2.81 ms | 3.75 ms | 1.34× | 75% |
| `set.in_miss.10k` | 3.02 ms | 3.70 ms | 1.23× | 82% |
| `set.in_str.100` | 3.19 ms | 4.01 ms | 1.26× | 80% |
| `set.in_str.10k` | 3.64 ms | 4.14 ms | 1.14× | 88% |
| `set.discard_half.100` | 1.83 ms | 2.95 ms | 1.61× | 62% |
| `set.discard_half.10k` | 2.88 ms | 3.31 ms | 1.15× | 87% |
| `set.iter.100` | 1.25 µs | 901 ns | 0.72× | 139% |
| `set.iter.10k` | 126.62 µs | 86.75 µs | 0.69× | 146% |
| `set.iter.100k` | 1.71 ms | 878.48 µs | 0.51× | 195% |
| `set.union.1` | 5.54 ms | 15.70 ms | 2.83× | 35% |
| `set.union.100` | 1.19 ms | 2.03 ms | 1.71× | 58% |
| `set.union.10k` | 3.66 ms | 2.01 ms | 0.55× | 182% |
| `set.intersection.1` | 5.68 ms | 16.35 ms | 2.88× | 35% |
| `set.intersection.100` | 819.03 µs | 1.60 ms | 1.95× | 51% |
| `set.intersection.10k` | 2.25 ms | 1.57 ms | 0.70× | 143% |
| `set.difference.1` | 4.91 ms | 14.38 ms | 2.93× | 34% |
| `set.difference.100` | 665.41 µs | 1.68 ms | 2.52× | 40% |
| `set.difference.10k` | 2.19 ms | 1.57 ms | 0.72× | 139% |
| `set.compr.100` | 1.66 µs | 3.15 µs | 1.89× | 53% |
| `set.compr.10k` | 365.85 µs | 348.56 µs | 0.95× | 105% |
| `set.dedupe.100` | 828.67 µs | 1.28 ms | 1.55× | 65% |
| `set.dedupe.10k` | 1.62 ms | 1.57 ms | 0.97× | 103% |
| `set.list.100` | 330.76 µs | 163.77 µs | 0.50× | 202% |
| `set.list.10k` | 213.03 µs | 75.31 µs | 0.35× | 283% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.01 µs | 162 ns | 0.16× | 626% |
| `range.for.10k` | 115.72 µs | 9.49 µs | 0.08× | 1220% |
| `range.for.100k` | 1.63 ms | 94.68 µs | 0.06× | 1724% |
| `range.sum.100` | 352 ns | 83 ns | 0.23× | 426% |
| `range.sum.10k` | 57.92 µs | 191 ns | 0.00× | 30260% |
| `range.sum.100k` | 606.51 µs | 190 ns | 0.00× | 318712% |
| `range.index.100k` | 3.64 ms | 2.68 ms | 0.74× | 136% |
| `gen.func.100` | 1.48 µs | 3.46 µs | 2.34× | 43% |
| `gen.func.10k` | 157.34 µs | 271.74 µs | 1.73× | 58% |
| `gen.func.100k` | 1.59 ms | 2.70 ms | 1.70× | 59% |
| `gen.exp.100` | 2.04 µs | 3.47 µs | 1.70× | 59% |
| `gen.exp.10k` | 219.49 µs | 280.10 µs | 1.28× | 78% |
| `gen.exp.100k` | 3.43 ms | 3.21 ms | 0.94× | 107% |
| `gen.yield_from.100` | 1.52 µs | 5.16 µs | 3.40× | 29% |
| `gen.yield_from.10k` | 163.67 µs | 396.43 µs | 2.42× | 41% |
| `gen.yield_from.100k` | 1.67 ms | 3.98 ms | 2.38× | 42% |
| `gen.pipeline.100` | 2.37 µs | 4.14 µs | 1.74× | 57% |
| `gen.pipeline.10k` | 267.41 µs | 294.97 µs | 1.10× | 91% |
| `gen.pipeline.100k` | 2.73 ms | 2.88 ms | 1.05× | 95% |
| `gen.map_lambda.100` | 2.62 µs | 4.30 µs | 1.64× | 61% |
| `gen.map_lambda.10k` | 273.55 µs | 408.13 µs | 1.49× | 67% |
| `gen.map_lambda.100k` | 2.81 ms | 3.98 ms | 1.41× | 71% |
| `gen.filter_lambda.100` | 2.68 µs | 3.83 µs | 1.43× | 70% |
| `gen.filter_lambda.10k` | 249.79 µs | 358.94 µs | 1.44× | 70% |
| `gen.filter_lambda.100k` | 2.58 ms | 3.63 ms | 1.40× | 71% |
| `iter.next.100` | 1.82 µs | 2.69 µs | 1.48× | 67% |
| `iter.next.10k` | 209.47 µs | 257.55 µs | 1.23× | 81% |
| `iter.next.100k` | 2.59 ms | 2.99 ms | 1.15× | 87% |
| `iter.enumerate.100` | 1.77 µs | 4.65 µs | 2.62× | 38% |
| `iter.enumerate.10k` | 225.72 µs | 436.15 µs | 1.93× | 52% |
| `iter.enumerate.100k` | 2.92 ms | 4.24 ms | 1.45× | 69% |
| `iter.zip.100` | 1.92 µs | 5.30 µs | 2.76× | 36% |
| `iter.zip.10k` | 217.27 µs | 499.91 µs | 2.30× | 43% |
| `iter.zip.100k` | 2.78 ms | 4.90 ms | 1.76× | 57% |
| `iter.pairwise.100` | 2.52 µs | 7.60 µs | 3.01× | 33% |
| `iter.pairwise.10k` | 248.31 µs | 694.89 µs | 2.80× | 36% |
| `iter.pairwise.100k` | 3.73 ms | 7.33 ms | 1.97× | 51% |
| `itertools.chain.100` | 853 ns | 1.70 µs | 2.00× | 50% |
| `itertools.chain.10k` | 71.90 µs | 106.85 µs | 1.49× | 67% |
| `itertools.chain.100k` | 837.91 µs | 1.04 ms | 1.24× | 81% |
| `itertools.accumulate.100` | 1.00 µs | 1.09 µs | 1.09× | 92% |
| `itertools.accumulate.10k` | 105.78 µs | 92.17 µs | 0.87× | 115% |
| `itertools.islice_count.100` | 526 ns | 982 ns | 1.87× | 54% |
| `itertools.islice_count.10k` | 70.86 µs | 70.86 µs | 1.00× | 100% |
| `itertools.islice_count.100k` | 733.96 µs | 707.37 µs | 0.96× | 104% |
| `itertools.repeat.100` | 346 ns | 633 ns | 1.83× | 55% |
| `itertools.repeat.10k` | 23.87 µs | 44.33 µs | 1.86× | 54% |
| `itertools.repeat.100k` | 226.85 µs | 440.75 µs | 1.94× | 51% |
| `itertools.permutations.6` | 21.14 µs | 49.77 µs | 2.35× | 42% |
| `itertools.permutations.8` | 1.27 ms | 2.64 ms | 2.09× | 48% |
| `itertools.combinations.12` | 14.09 µs | 31.02 µs | 2.20× | 45% |
| `itertools.combinations.20` | 127.05 µs | 284.98 µs | 2.24× | 45% |
| `itertools.product.10` | 23.10 µs | 60.12 µs | 2.60× | 38% |
| `itertools.product.30` | 592.57 µs | 1.60 ms | 2.70× | 37% |
| `itertools.groupby.100` | 11.78 µs | 29.25 µs | 2.48× | 40% |
| `itertools.groupby.1k` | 120.08 µs | 275.38 µs | 2.29× | 44% |
| `iter.reversed.100` | 333 ns | 491 ns | 1.47× | 68% |
| `iter.reversed.10k` | 27.68 µs | 37.74 µs | 1.36× | 73% |
| `iter.reversed.100k` | 318.54 µs | 377.10 µs | 1.18× | 84% |
| `iter.starmap.100` | 2.88 µs | 4.67 µs | 1.62× | 62% |
| `iter.starmap.10k` | 311.21 µs | 434.65 µs | 1.40× | 72% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.00 ms | 3.40 ms | 1.70× | 59% |
| `call.args3.100k` | 3.86 ms | 4.39 ms | 1.14× | 88% |
| `call.kwargs.100k` | 4.59 ms | 6.17 ms | 1.35× | 74% |
| `call.default.100k` | 4.16 ms | 5.26 ms | 1.26× | 79% |
| `call.varargs.100k` | 4.38 ms | 7.65 ms | 1.75× | 57% |
| `call.varkw.100k` | 7.43 ms | 14.93 ms | 2.01× | 50% |
| `call.mixed.100k` | 8.35 ms | 18.61 ms | 2.23× | 45% |
| `call.lambda_inline.100k` | 6.35 ms | 6.24 ms | 0.98× | 102% |
| `call.lambda_precall.100k` | 3.18 ms | 3.04 ms | 0.96× | 105% |
| `call.closure.100k` | 3.35 ms | 3.21 ms | 0.96× | 104% |
| `call.closure2.100k` | 3.99 ms | 3.90 ms | 0.98× | 102% |
| `call.higher_order.100k` | 4.41 ms | 5.86 ms | 1.33× | 75% |
| `call.builtin_len.100k` | 1.70 ms | 2.28 ms | 1.34× | 75% |
| `call.builtin_isinstance.100k` | 2.09 ms | 3.65 ms | 1.75× | 57% |
| `call.from_list.100k` | 3.94 ms | 3.30 ms | 0.84× | 119% |
| `call.partial.100k` | 5.79 ms | 4.57 ms | 0.79× | 127% |
| `call.lru_cache_hit.100k` | 3.87 ms | 4.44 ms | 1.15× | 87% |
| `call.recursion_fib.20` | 401.54 µs | 573.42 µs | 1.43× | 70% |
| `call.recursion_fib.25` | 4.49 ms | 6.38 ms | 1.42× | 70% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.21 µs | 12.26 µs | 1.97× | 51% |
| `class.create.10k` | 822.27 µs | 1.21 ms | 1.47× | 68% |
| `class.attr_get.100k` | 1.91 ms | 2.77 ms | 1.45× | 69% |
| `class.attr_set.100k` | 968.77 µs | 1.79 ms | 1.85× | 54% |
| `class.getattr.100k` | 2.66 ms | 5.23 ms | 1.96× | 51% |
| `class.setattr.100k` | 2.69 ms | 4.56 ms | 1.70× | 59% |
| `class.method_noargs.100k` | 2.73 ms | 4.90 ms | 1.79× | 56% |
| `class.method_args.100k` | 3.42 ms | 4.48 ms | 1.31× | 76% |
| `class.method_other.100k` | 3.52 ms | 6.71 ms | 1.91× | 52% |
| `class.property_get.100k` | 2.35 ms | 4.10 ms | 1.74× | 57% |
| `class.property_set.100k` | 3.92 ms | 4.12 ms | 1.05× | 95% |
| `class.slots_create.100` | 5.35 µs | 10.50 µs | 1.96× | 51% |
| `class.slots_create.10k` | 556.20 µs | 1.06 ms | 1.90× | 53% |
| `class.slots_get.100k` | 1.39 ms | 1.89 ms | 1.36× | 73% |
| `class.inherit_create_call.100` | 10.77 µs | 21.40 µs | 1.99× | 50% |
| `class.inherit_create_call.10k` | 1.14 ms | 2.06 ms | 1.81× | 55% |
| `class.inherit_super_call.100k` | 5.70 ms | 11.09 ms | 1.95× | 51% |
| `class.dunder_add.100k` | 10.11 ms | 22.18 ms | 2.19× | 46% |
| `class.dunder_getitem.100k` | 3.06 ms | 4.32 ms | 1.41× | 71% |
| `class.dunder_len.100k` | 3.90 ms | 5.84 ms | 1.50× | 67% |
| `class.dunder_iter.10k` | 893.71 µs | 4.54 ms | 5.08× | 20% |
| `class.dunder_repr.10k` | 1.36 ms | 2.54 ms | 1.87× | 54% |
| `class.dunder_str.10k` | 1.35 ms | 2.68 ms | 1.98× | 50% |
| `class.dunder_eq.100k` | 5.61 ms | 10.42 ms | 1.86× | 54% |
| `class.dunder_call.100k` | 4.91 ms | 5.56 ms | 1.13× | 88% |
| `class.dunder_contains.100k` | 4.77 ms | 7.47 ms | 1.57× | 64% |
| `class.classmethod.100k` | 5.19 ms | 4.26 ms | 0.82× | 122% |
| `class.staticmethod.100k` | 4.18 ms | 4.31 ms | 1.03× | 97% |
| `class.isinstance.100k` | 2.15 ms | 4.17 ms | 1.94× | 52% |
| `class.dataclass_create.100` | 16.63 µs | 24.57 µs | 1.48× | 68% |
| `class.dataclass_create.10k` | 1.57 ms | 2.48 ms | 1.58× | 63% |
| `class.dataclass_get.100k` | 1.41 ms | 1.93 ms | 1.37× | 73% |
| `class.namedtuple_create.100` | 26.20 µs | 48.57 µs | 1.85× | 54% |
| `class.namedtuple_create.10k` | 2.62 ms | 4.80 ms | 1.83× | 55% |
| `class.namedtuple_get.100k` | 1.97 ms | 1.89 ms | 0.96× | 104% |
| `class.bind_and_call.100k` | 2.75 ms | 4.85 ms | 1.77× | 57% |
| `class.bound_method.100k` | 2.70 ms | 4.09 ms | 1.52× | 66% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.47 ms | 431.95 µs | 0.17× | 573% |
| `var.global_read.100k` | 1.26 ms | 460.68 µs | 0.37× | 273% |
| `var.global_write.100k` | 1.61 ms | 1.47 ms | 0.91× | 110% |
| `var.module_attr.100k` | 2.11 ms | 3.58 ms | 1.69× | 59% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.88 ms | 1.35 ms | 0.72× | 140% |
| `flow.for_pass.100k` | 541.49 µs | 93.97 µs | 0.17× | 576% |
| `flow.if_elif8.100k` | 3.61 ms | 1.22 ms | 0.34× | 295% |
| `flow.ternary.100k` | 1.91 ms | 560.63 µs | 0.29× | 341% |
| `flow.short_circuit.100k` | 1.90 ms | 467.07 µs | 0.25× | 406% |
| `flow.chained_cmp.100k` | 2.33 ms | 3.10 ms | 1.33× | 75% |
| `flow.break_continue.100k` | 1.79 ms | 1.81 ms | 1.01× | 99% |
| `flow.nested_loop.100x1k` | 958.97 µs | 98.72 µs | 0.10× | 971% |
| `exc.try_no_exc.100k` | 1.22 ms | 1.57 ms | 1.29× | 78% |
| `exc.try_finally.100k` | 1.22 ms | 1.49 ms | 1.22× | 82% |
| `exc.try_else.100k` | 1.36 ms | 1.76 ms | 1.29× | 77% |
| `exc.raise_valueerror.10k` | 891.84 µs | 2.18 ms | 2.44× | 41% |
| `exc.zero_division.10k` | 1.04 ms | 2.15 ms | 2.07× | 48% |
| `exc.keyerror.10k` | 872.93 µs | 3.30 ms | 3.78× | 26% |
| `exc.indexerror.10k` | 901.16 µs | 2.10 ms | 2.33× | 43% |
| `exc.typeerror.10k` | 1.93 ms | 4.02 ms | 2.09× | 48% |
| `exc.raise_custom.10k` | 1.09 ms | 2.19 ms | 2.01× | 50% |
| `exc.exc_args.10k` | 989.09 µs | 2.38 ms | 2.40× | 42% |
| `exc.with_class.100k` | 4.34 ms | 9.15 ms | 2.11× | 47% |
| `exc.with_contextmanager.10k` | 5.21 ms | 9.95 ms | 1.91× | 52% |
| `exc.assert.100k` | 981.86 µs | 1.31 ms | 1.34× | 75% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.60 µs | 3.43 µs | 1.32× | 76% |
| `deque.push_popleft.10k` | 275.95 µs | 325.81 µs | 1.18× | 85% |
| `deque.push_popleft.100k` | 3.26 ms | 3.27 ms | 1.00× | 100% |
| `deque.append.100` | 1.37 µs | 3.00 µs | 2.20× | 45% |
| `deque.append.10k` | 175.07 µs | 256.17 µs | 1.46× | 68% |
| `deque.append.100k` | 2.11 ms | 2.37 ms | 1.12× | 89% |
| `defaultdict.group.100` | 4.15 µs | 9.07 µs | 2.19× | 46% |
| `defaultdict.group.10k` | 320.70 µs | 400.95 µs | 1.25× | 80% |
| `counter.count.100` | 2.60 µs | 4.21 µs | 1.62× | 62% |
| `counter.count.10k` | 194.69 µs | 234.88 µs | 1.21× | 83% |
| `counter.most_common.100` | 6.13 µs | 4.70 µs | 0.77× | 130% |
| `counter.most_common.10k` | 208.43 µs | 240.00 µs | 1.15× | 87% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 9.01 µs | 8.65 µs | 0.96× | 104% |
| `heapq.push_pop.1k` | 138.79 µs | 132.25 µs | 0.95× | 105% |
| `heapq.push_pop.10k` | 1.94 ms | 1.72 ms | 0.89× | 113% |
| `heapq.heapify.100` | 1.08 µs | 876 ns | 0.81× | 123% |
| `heapq.heapify.1k` | 11.07 µs | 7.35 µs | 0.66× | 151% |
| `heapq.heapify.10k` | 177.53 µs | 137.82 µs | 0.78× | 129% |
| `heapq.nlargest10.100` | 3.58 µs | 549 ns | 0.15× | 653% |
| `heapq.nlargest10.1k` | 13.41 µs | 1.79 µs | 0.13× | 748% |
| `heapq.nlargest10.10k` | 97.56 µs | 12.53 µs | 0.13× | 779% |
| `bisect.insort.100` | 4.87 µs | 7.25 µs | 1.49× | 67% |
| `bisect.insort.1k` | 137.62 µs | 142.18 µs | 1.03× | 97% |
| `bisect.insort.10k` | 5.54 ms | 4.89 ms | 0.88× | 113% |
| `bisect.bisect_left.1k` | 1.09 ms | 862.61 µs | 0.79× | 127% |
| `bisect.bisect_left.10k` | 1.54 ms | 1.07 ms | 0.70× | 143% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.26 µs | 1.37 µs | 1.08× | 92% |
| `array.build_int.10k` | 109.73 µs | 104.57 µs | 0.95× | 105% |
| `array.build_int.100k` | 1.14 ms | 973.82 µs | 0.85× | 117% |
| `array.build_float.100` | 1.26 µs | 1.22 µs | 0.97× | 103% |
| `array.build_float.10k` | 105.06 µs | 87.67 µs | 0.83× | 120% |
| `array.build_float.100k` | 1.23 ms | 839.60 µs | 0.68× | 147% |
| `array.iter.100` | 2.35 µs | 3.73 µs | 1.58× | 63% |
| `array.iter.10k` | 240.12 µs | 331.64 µs | 1.38× | 72% |
| `array.iter.100k` | 2.94 ms | 3.21 ms | 1.09× | 92% |
| `array.index.100k` | 2.40 ms | 2.50 ms | 1.04× | 96% |
| `array.store.100` | 2.34 µs | 2.94 µs | 1.26× | 80% |
| `array.store.10k` | 226.36 µs | 263.93 µs | 1.17× | 86% |
| `array.store.100k` | 2.61 ms | 2.55 ms | 0.97× | 103% |
| `struct.pack.100k` | 7.16 ms | 24.83 ms | 3.47× | 29% |
| `struct.unpack.100k` | 4.64 ms | 14.48 ms | 3.12× | 32% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 11.69 ms | 15.12 ms | 1.29× | 77% |
| `datetime.strptime.1k` | 3.06 ms | 5.18 ms | 1.69× | 59% |
| `datetime.add_timedelta.100k` | 4.50 ms | 8.27 ms | 1.84× | 54% |
| `datetime.diff.100k` | 4.36 ms | 7.46 ms | 1.71× | 58% |
| `datetime.fromisoformat.10k` | 683.78 µs | 899.41 µs | 1.32× | 76% |
| `datetime.isoformat.100k` | 30.64 ms | 28.06 ms | 0.92× | 109% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 873.07 µs | 1.25 ms | 1.44× | 70% |
| `decimal.mul.10k` | 860.56 µs | 1.24 ms | 1.44× | 70% |
| `decimal.div.10k` | 1.09 ms | 4.63 ms | 4.24× | 24% |
| `fraction.add.1k` | 271.14 µs | 762.77 µs | 2.81× | 36% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 846 ns | 2.89 µs | 3.42× | 29% |
| `hashlib.sha256.100k` | 45.33 µs | 47.58 µs | 1.05× | 95% |
| `hashlib.md5.1k` | 1.40 µs | 3.38 µs | 2.42× | 41% |
| `hashlib.md5.100k` | 99.54 µs | 103.53 µs | 1.04× | 96% |
| `hashlib.sha1.1k` | 816 ns | 2.78 µs | 3.41× | 29% |
| `hashlib.sha1.100k` | 40.55 µs | 43.11 µs | 1.06× | 94% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 552 ns | 641 ns | 1.16× | 86% |
| `base64.encode.100k` | 33.83 µs | 11.31 µs | 0.33× | 299% |
| `base64.decode.1k` | 735 ns | 676 ns | 0.92× | 109% |
| `base64.decode.100k` | 37.43 µs | 11.56 µs | 0.31× | 324% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.73 µs | 5.19 µs | 0.91× | 110% |
| `zlib.compress.100k` | 85.85 µs | 134.02 µs | 1.56× | 64% |
| `zlib.decompress.1k` | 736 ns | 2.49 µs | 3.38× | 30% |
| `zlib.decompress.100k` | 20.65 µs | 50.20 µs | 2.43× | 41% |
| `zlib.crc32.1k` | 151 ns | 150 ns | 0.99× | 101% |
| `zlib.crc32.100k` | 5.81 µs | 2.99 µs | 0.51× | 195% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 3.94 ms | 5.46 ms | 1.39× | 72% |
| `random.randint.100k` | 11.78 ms | 5.92 ms | 0.50× | 199% |
| `random.shuffle.1k` | 9.51 ms | 320.56 µs | 0.03× | 2967% |
| `random.shuffle.10k` | 94.93 ms | 3.13 ms | 0.03× | 3035% |
| `random.choice.10k` | 1.29 ms | 521.76 µs | 0.41× | 246% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.04 ms | 63.75 µs | 0.03× | 3207% |
| `statistics.mean.100k` | 196.97 ms | 6.09 ms | 0.03× | 3233% |
| `statistics.median.1k` | 332.44 µs | 567.97 µs | 1.71× | 59% |
| `statistics.median.100k` | 103.54 ms | 101.95 ms | 0.98× | 102% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 21.84 µs | 60.93 µs | 2.79× | 36% |
| `csv.writerows.10k` | 2.62 ms | 7.12 ms | 2.72× | 37% |
| `csv.reader.100` | 15.24 µs | 40.43 µs | 2.65× | 38% |
| `csv.reader.10k` | 1.62 ms | 4.22 ms | 2.60× | 38% |
| `copy.copy_list.100` | 184 ns | 283 ns | 1.54× | 65% |
| `copy.copy_list.10k` | 13.10 µs | 10.20 µs | 0.78× | 128% |
| `copy.copy_list.100k` | 300.56 µs | 76.57 µs | 0.25× | 393% |
| `copy.deepcopy_list.100` | 138.23 µs | 212.41 µs | 1.54× | 65% |
| `copy.deepcopy_list.10k` | 15.20 ms | 24.52 ms | 1.61× | 62% |
| `copy.deepcopy_records.100` | 118.89 µs | 193.21 µs | 1.63× | 62% |
| `copy.deepcopy_records.10k` | 12.86 ms | 21.67 ms | 1.69× | 59% |
| `io.stringio_write.100` | 3.36 µs | 8.28 µs | 2.46× | 41% |
| `io.stringio_write.10k` | 813.10 µs | 848.39 µs | 1.04× | 96% |
| `io.bytesio_write.100` | 4.10 µs | 4.90 µs | 1.19× | 84% |
| `io.bytesio_write.10k` | 505.70 µs | 432.59 µs | 0.86× | 117% |
| `io.stringio_iter.100` | 11.93 µs | 11.74 µs | 0.98× | 102% |
| `io.stringio_iter.1k` | 147.91 µs | 116.84 µs | 0.79× | 127% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.61 µs | 2.83 µs | 0.78× | 127% |
| `json.dumps_ints.10k` | 212.95 µs | 145.38 µs | 0.68× | 146% |
| `json.dumps_ints.100k` | 2.53 ms | 1.69 ms | 0.67× | 150% |
| `json.loads_ints.100` | 4.03 µs | 2.21 µs | 0.55× | 182% |
| `json.loads_ints.10k` | 359.82 µs | 169.95 µs | 0.47× | 212% |
| `json.loads_ints.100k` | 4.66 ms | 1.69 ms | 0.36× | 276% |
| `json.dumps_floats.10k` | 2.91 ms | 476.25 µs | 0.16× | 611% |
| `json.dumps_floats.100k` | 30.37 ms | 4.89 ms | 0.16× | 620% |
| `json.loads_floats.10k` | 1.78 ms | 268.14 µs | 0.15× | 662% |
| `json.loads_floats.100k` | 18.26 ms | 2.82 ms | 0.15× | 648% |
| `json.dumps_strs.100` | 3.44 µs | 3.31 µs | 0.96× | 104% |
| `json.dumps_strs.10k` | 180.13 µs | 192.29 µs | 1.07× | 94% |
| `json.loads_strs.100` | 3.29 µs | 3.85 µs | 1.17× | 85% |
| `json.loads_strs.10k` | 232.53 µs | 436.15 µs | 1.88× | 53% |
| `json.dumps_records.100` | 50.15 µs | 30.32 µs | 0.60× | 165% |
| `json.dumps_records.10k` | 5.20 ms | 3.19 ms | 0.61× | 163% |
| `json.loads_records.100` | 47.51 µs | 50.61 µs | 1.07× | 94% |
| `json.loads_records.10k` | 5.93 ms | 7.52 ms | 1.27× | 79% |
| `json.dumps_dict.100` | 5.81 µs | 4.23 µs | 0.73× | 137% |
| `json.dumps_dict.10k` | 412.89 µs | 283.25 µs | 0.69× | 146% |
| `json.dumps_dict.100k` | 5.29 ms | 3.08 ms | 0.58× | 172% |
| `json.loads_dict.100` | 9.95 µs | 6.77 µs | 0.68× | 147% |
| `json.loads_dict.10k` | 1.16 ms | 765.08 µs | 0.66× | 152% |
| `json.loads_dict.100k` | 20.34 ms | 9.54 ms | 0.47× | 213% |
| `json.dumps_cjk_text.1k` | 4.07 µs | 4.95 µs | 1.22× | 82% |
| `json.dumps_cjk_text.10k` | 34.10 µs | 34.00 µs | 1.00× | 100% |
| `json.loads_cjk_text.1k` | 9.36 µs | 3.05 µs | 0.33× | 307% |
| `json.loads_cjk_text.10k` | 184.21 µs | 25.23 µs | 0.14× | 730% |
| `json.dumps_ascii_text.1k` | 1.88 µs | 1.22 µs | 0.65× | 154% |
| `json.dumps_ascii_text.100k` | 121.24 µs | 11.00 µs | 0.09× | 1102% |
| `json.loads_ascii_text.1k` | 1.27 µs | 791 ns | 0.62× | 161% |
| `json.loads_ascii_text.100k` | 58.46 µs | 30.60 µs | 0.52× | 191% |
| `json.dumps_indent_records.100` | 54.24 µs | 43.05 µs | 0.79× | 126% |
| `json.dumps_indent_records.10k` | 5.90 ms | 4.57 ms | 0.77× | 129% |
| `json.dumps_sortkeys_dict.10k` | 1.03 ms | 1.60 ms | 1.54× | 65% |
| `json.roundtrip_records.100` | 98.53 µs | 82.86 µs | 0.84× | 119% |
| `json.roundtrip_records.10k` | 10.94 ms | 10.59 ms | 0.97× | 103% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 93.12 µs | 79.61 µs | 0.85× | 117% |
| `ser.dumps_ints.100k` | 1.00 ms | 821.75 µs | 0.82× | 122% |
| `ser.loads_ints.10k` | 109.41 µs | 70.69 µs | 0.65× | 155% |
| `ser.loads_ints.100k` | 1.86 ms | 728.07 µs | 0.39× | 256% |
| `ser.dumps_floats.100k` | 1.40 ms | 553.95 µs | 0.40× | 253% |
| `ser.loads_floats.100k` | 2.31 ms | 571.96 µs | 0.25× | 403% |
| `ser.dumps_strs.10k` | 423.34 µs | 108.86 µs | 0.26× | 389% |
| `ser.loads_strs.10k` | 233.87 µs | 333.18 µs | 1.42× | 70% |
| `ser.dumps_dict.10k` | 577.51 µs | 194.86 µs | 0.34× | 296% |
| `ser.dumps_dict.100k` | 8.58 ms | 2.07 ms | 0.24× | 415% |
| `ser.loads_dict.10k` | 701.38 µs | 777.60 µs | 1.11× | 90% |
| `ser.loads_dict.100k` | 11.31 ms | 9.26 ms | 0.82× | 122% |
| `ser.dumps_bytes.65k` | 1.59 µs | 3.52 µs | 2.21× | 45% |
| `ser.dumps_bytes.1M` | 215.00 µs | 69.19 µs | 0.32× | 311% |
| `ser.loads_bytes.65k` | 1.53 µs | 3.70 µs | 2.42× | 41% |
| `ser.loads_bytes.1M` | 34.47 µs | 66.42 µs | 1.93× | 52% |
| `ser.dumps_records.1k` | 268.11 µs | 164.79 µs | 0.61× | 163% |
| `ser.dumps_records.10k` | 3.54 ms | 1.81 ms | 0.51× | 195% |
| `ser.loads_records.1k` | 257.82 µs | 590.19 µs | 2.29× | 44% |
| `ser.loads_records.10k` | 3.79 ms | 6.27 ms | 1.65× | 61% |
| `ser.dumps_tuple.100k` | 928.96 µs | 806.46 µs | 0.87× | 115% |
| `ser.loads_tuple.100k` | 2.01 ms | 643.53 µs | 0.32× | 313% |
| `ser.dumps_bigints.1k` | 32.50 µs | 32.23 µs | 0.99× | 101% |
| `ser.loads_bigints.1k` | 27.75 µs | 34.27 µs | 1.23× | 81% |
| `ser.dumps_smalllists.10k` | 812.35 µs | 501.06 µs | 0.62× | 162% |
| `ser.loads_smalllists.10k` | 1.09 ms | 837.57 µs | 0.77× | 130% |
| `ser.dumps_instances.1k` | 448.40 µs | 171.73 µs | 0.38× | 261% |
| `ser.dumps_instances.10k` | 6.06 ms | 1.74 ms | 0.29× | 349% |
| `ser.loads_instances.1k` | 158.10 µs | 297.12 µs | 1.88× | 53% |
| `ser.loads_instances.10k` | 2.48 ms | 3.26 ms | 1.32× | 76% |
| `ser.dumps_small` | 653 ns | 454 ns | 0.70× | 144% |
| `ser.loads_small` | 570 ns | 644 ns | 1.13× | 88% |
| `ser.dumps_deep200` | 5.92 µs | 3.68 µs | 0.62× | 161% |
| `ser.loads_deep200` | 10.31 µs | 8.17 µs | 0.79× | 126% |
| `ser.roundtrip_records.1k` | 545.11 µs | 743.31 µs | 1.36× | 73% |
| `ser.roundtrip_records.10k` | 7.54 ms | 8.48 ms | 1.12× | 89% |
| `ser.roundtrip_bytes.1M` | 483.37 µs | 151.24 µs | 0.31× | 320% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 227.27 µs | 363.00 µs | 1.60× | 63% |
| `file.write_text.10k` | 1.09 ms | 1.89 ms | 1.74× | 58% |
| `file.read_text.1k` | 52.35 µs | 89.88 µs | 1.72× | 58% |
| `file.read_text.10k` | 627.94 µs | 531.54 µs | 0.85× | 118% |
| `file.readlines.1k` | 135.62 µs | 151.78 µs | 1.12× | 89% |
| `file.readlines.10k` | 1.55 ms | 1.21 ms | 0.78× | 128% |
| `file.write_bin.1k` | 177.33 µs | 198.24 µs | 1.12× | 89% |
| `file.write_bin.10k` | 429.89 µs | 471.31 µs | 1.10× | 91% |
| `file.read_bin.1k` | 39.26 µs | 48.47 µs | 1.23× | 81% |
| `file.read_bin.10k` | 79.43 µs | 138.84 µs | 1.75× | 57% |
| `file.iter_lines.1k` | 138.37 µs | 157.07 µs | 1.14× | 88% |
| `file.iter_lines.10k` | 1.52 ms | 1.18 ms | 0.78× | 129% |
| `file.print_to_file.1k` | 662.34 µs | 737.25 µs | 1.11× | 90% |
| `file.print_to_file.10k` | 5.13 ms | 5.59 ms | 1.09× | 92% |

### 4.28 functools（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `functools.reduce.100` | 1.30 µs | 2.51 µs | 1.93× | 52% |
| `functools.reduce.10k` | 130.05 µs | 243.75 µs | 1.87× | 53% |
| `functools.reduce.100k` | 1.58 ms | 2.45 ms | 1.55× | 64% |
| `functools.cmp_to_key.100` | 27.25 µs | 33.51 µs | 1.23× | 81% |
| `functools.cmp_to_key.1k` | 418.92 µs | 498.68 µs | 1.19× | 84% |

### 4.29 operator（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `operator.add.10k` | 300.58 µs | 293.81 µs | 0.98× | 102% |
| `operator.add.100k` | 3.62 ms | 2.92 ms | 0.81× | 124% |
| `operator.itemgetter.10k` | 562.62 µs | 1.13 ms | 2.01× | 50% |
| `operator.itemgetter.100k` | 5.64 ms | 11.34 ms | 2.01× | 50% |

### 4.30 string（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `string.template.1k` | 842.37 µs | 800.21 µs | 0.95× | 105% |
| `string.template.10k` | 8.43 ms | 7.95 ms | 0.94× | 106% |
| `string.capwords.10k` | 3.67 ms | 8.99 ms | 2.45× | 41% |
| `string.capwords.100k` | 36.61 ms | 88.83 ms | 2.43× | 41% |

### 4.31 textwrap（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 108.67 µs | 162.83 µs | 1.50× | 67% |
| `textwrap.wrap.10k` | 1.04 ms | 1.62 ms | 1.56× | 64% |
| `textwrap.fill.1k` | 109.08 µs | 163.79 µs | 1.50× | 67% |
| `textwrap.fill.10k` | 1.04 ms | 1.63 ms | 1.58× | 63% |

### 4.32 difflib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `difflib.ratio.200` | 35.92 µs | 79.34 µs | 2.21× | 45% |
| `difflib.ratio.2k` | 311.86 µs | 646.86 µs | 2.07× | 48% |

### 4.33 urllib.parse（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 16.02 ms | 37.38 ms | 2.33× | 43% |
| `urllib.parse.urlparse.100k` | 160.09 ms | 381.67 ms | 2.38× | 42% |
| `urllib.parse.urlencode.10k` | 32.89 ms | 39.95 ms | 1.21× | 82% |
| `urllib.parse.urlencode.100k` | 330.23 ms | 412.57 ms | 1.25× | 80% |
| `urllib.parse.quote.10k` | 28.23 ms | 6.27 ms | 0.22× | 450% |
| `urllib.parse.quote.100k` | 283.06 ms | 69.14 ms | 0.24× | 409% |
| `urllib.parse.parse_qs.10k` | 32.77 ms | 44.83 ms | 1.37× | 73% |
| `urllib.parse.parse_qs.100k` | 348.21 ms | 467.53 ms | 1.34× | 74% |

### 4.34 ipaddress（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 17.29 ms | 11.70 ms | 0.68× | 148% |
| `ipaddress.parse.100k` | 173.48 ms | 117.08 ms | 0.67× | 148% |
| `ipaddress.contains.10k` | 909.58 µs | 1.19 ms | 1.31× | 76% |
| `ipaddress.contains.100k` | 9.31 ms | 11.94 ms | 1.28× | 78% |

### 4.35 fnmatch（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 2.28 ms | 2.56 ms | 1.12× | 89% |
| `fnmatch.fnmatchcase.100k` | 23.21 ms | 25.62 ms | 1.10× | 91% |

### 4.36 shlex（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `shlex.split.10k` | 77.74 ms | 109.22 ms | 1.41× | 71% |
| `shlex.split.100k` | 811.51 ms | 1117.00 ms | 1.38× | 73% |

### 4.37 configparser（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `configparser.read_string.100` | 5.41 ms | 1.16 ms | 0.21× | 466% |
| `configparser.read_string.1k` | 54.95 ms | 11.59 ms | 0.21× | 474% |
| `configparser.get.10k` | 51.52 ms | 48.47 ms | 0.94× | 106% |
| `configparser.get.100k` | 512.09 ms | 501.27 ms | 0.98× | 102% |

### 4.38 tomllib（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tomllib.loads.100` | 3.88 ms | 6.69 ms | 1.72× | 58% |
| `tomllib.loads.1k` | 38.66 ms | 69.55 ms | 1.80× | 56% |

### 4.39 hmac（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hmac.sha256.1k` | 2.68 µs | 3.31 µs | 1.23× | 81% |
| `hmac.sha256.100k` | 47.26 µs | 48.56 µs | 1.03× | 97% |

### 4.40 binascii（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 605 ns | 1.06 µs | 1.75× | 57% |
| `binascii.hexlify.100k` | 48.47 µs | 55.92 µs | 1.15× | 87% |
| `binascii.unhexlify.1k` | 1.02 µs | 1.34 µs | 1.32× | 76% |
| `binascii.unhexlify.100k` | 85.74 µs | 72.18 µs | 0.84× | 119% |
| `binascii.a2b_base64.1k` | 595 ns | 830 ns | 1.40× | 72% |
| `binascii.a2b_base64.100k` | 36.35 µs | 17.02 µs | 0.47× | 214% |

### 4.41 uuid（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 1.79 ms | 4.97 ms | 2.78× | 36% |
| `uuid.uuid5.10k` | 17.89 ms | 49.16 ms | 2.75× | 36% |
| `uuid.parse.10k` | 7.52 ms | 15.43 ms | 2.05× | 49% |
| `uuid.parse.100k` | 75.51 ms | 160.42 ms | 2.12× | 47% |

### 4.42 gzip（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `gzip.compress.1k` | 6.27 µs | 6.02 µs | 0.96× | 104% |
| `gzip.compress.100k` | 87.77 µs | 112.77 µs | 1.28× | 78% |
| `gzip.decompress.1k` | 1.70 µs | 2.62 µs | 1.55× | 65% |
| `gzip.decompress.100k` | 27.88 µs | 55.22 µs | 1.98× | 50% |

### 4.43 pathlib/posixpath（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 22.67 ms | 24.93 ms | 1.10× | 91% |
| `pathlib.pure_ops.100k` | 230.83 ms | 254.92 ms | 1.10× | 91% |
| `posixpath.normpath.10k` | 5.53 ms | 13.25 ms | 2.39× | 42% |
| `posixpath.normpath.100k` | 55.09 ms | 132.15 ms | 2.40× | 42% |

### 4.44 pprint（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `pprint.pformat.100` | 731.27 µs | 1.42 ms | 1.94× | 52% |
| `pprint.pformat.1k` | 7.15 ms | 14.08 ms | 1.97× | 51% |

### 4.45 colorsys（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 4.51 ms | 6.71 ms | 1.49× | 67% |
| `colorsys.hsv_rgb.100k` | 44.02 ms | 65.94 ms | 1.50× | 67% |

### 4.46 quopri（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `quopri.encode.1k` | 4.39 µs | 7.33 µs | 1.67× | 60% |
| `quopri.encode.100k` | 414.66 µs | 654.57 µs | 1.58× | 63% |
| `quopri.decode.1k` | 700 ns | 1.99 µs | 2.84× | 35% |
| `quopri.decode.100k` | 47.95 µs | 107.45 µs | 2.24× | 45% |

### 4.47 email（3 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `email.parseaddr.10k` | 62.58 ms | 24.25 ms | 0.39× | 258% |
| `email.parseaddr.100k` | 631.18 ms | 253.07 ms | 0.40× | 249% |
| `email.parser.1k` | 10.24 ms | 21.63 ms | 2.11× | 47% |

### 4.48 html（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `html.escape.10k` | 22.98 ms | 4.24 ms | 0.18× | 542% |
| `html.escape.100k` | 230.82 ms | 42.93 ms | 0.19× | 538% |

### 4.49 math（8 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `math.gcd.10k` | 663.20 µs | 840.72 µs | 1.27× | 79% |
| `math.gcd.100k` | 6.66 ms | 8.54 ms | 1.28× | 78% |
| `math.isqrt.10k` | 385.43 µs | 537.23 µs | 1.39× | 72% |
| `math.isqrt.100k` | 4.32 ms | 5.40 ms | 1.25× | 80% |
| `math.factorial.10k` | 2.77 ms | 3.82 ms | 1.38× | 72% |
| `math.factorial.100k` | 27.57 ms | 39.31 ms | 1.43× | 70% |
| `math.comb.10k` | 595.43 µs | 972.12 µs | 1.63× | 61% |
| `math.comb.100k` | 6.09 ms | 9.73 ms | 1.60× | 63% |

### 4.50 sqlite3（2 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 104.80 µs | 318.60 µs | 3.04× | 33% |
| `sqlite3.memory_crud.1k` | 714.68 µs | 2.45 ms | 3.42× | 29% |

### 4.51 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.42 ms | 2.54 ms | 1.05× | 96% |
| `utf8.cjk_len.100k` | 2.65 ms | 2.58 ms | 0.97× | 103% |
| `utf8.cjk_index10k.10k` | 4.64 ms | 5.71 ms | 1.23× | 81% |
| `utf8.cjk_index_neg.10k` | 4.89 ms | 6.20 ms | 1.27× | 79% |
| `utf8.cjk_step.10k` | 69.47 µs | 237.89 µs | 3.42× | 29% |
| `utf8.cjk_reverse.10k` | 457.26 µs | 1.13 ms | 2.46× | 41% |
| `utf8.cjk_rfind.100k` | 1.12 ms | 891.04 µs | 0.80× | 126% |
| `utf8.cjk_in.10k` | 2.60 ms | 4.16 ms | 1.60× | 63% |
| `utf8.cjk_count.100k` | 2.23 ms | 2.97 ms | 1.33× | 75% |
| `utf8.cjk_replace.10k` | 84.03 µs | 531.80 µs | 6.33× | 16% |
| `utf8.cjk_split.100k` | 46.41 ms | 55.45 ms | 1.19× | 84% |
| `utf8.cjk_join.10k` | 10.27 ms | 4.81 ms | 0.47× | 213% |
| `utf8.cjk_upper.10k` | 26.96 ms | 28.67 ms | 1.06× | 94% |
| `utf8.cjk_lower.10k` | 23.47 ms | 11.79 ms | 0.50× | 199% |
| `utf8.cjk_startswith.100k` | 2.31 ms | 4.77 ms | 2.06× | 48% |
| `utf8.cjk_iter_ord.10k` | 24.08 ms | 8.92 ms | 0.37× | 270% |
| `utf8.cjk_cmp.10k` | 4.14 ms | 6.38 ms | 1.54× | 65% |
| `utf8.cjk_hash.100k` | 3.46 ms | 3.95 ms | 1.14× | 87% |
| `utf8.cjk_index.100k` | 3.95 ms | 5.34 ms | 1.35× | 74% |
| `utf8.cjk_slice.1k` | 118 ns | 448 ns | 3.80× | 26% |
| `utf8.cjk_slice.10k` | 408 ns | 2.39 µs | 5.86× | 17% |
| `utf8.cjk_iter.10k` | 192.05 µs | 491.91 µs | 2.56× | 39% |
| `utf8.cjk_iter.100k` | 1.90 ms | 5.05 ms | 2.66× | 38% |
| `utf8.cjk_find.10k` | 336 ns | 279 ns | 0.83× | 121% |
| `utf8.cjk_find.100k` | 338 ns | 286 ns | 0.85× | 118% |

## 5. 线程（PyLua 纵向比较）

> 注：本节为优化前全量实测；2026-12-29 优化后的线程启动专项复测见 §9。

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`D:\RSocket\PyOnLua\build/tmp/compare_2026-12-28_pylua_only.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.11 ms | 3.59 ms | 1.70× |
| `thread.spawn_join.10` | 5.23 ms | 8.75 ms | 1.67× |
| `thread.spawn_join.100` | 65.07 ms | 86.36 ms | 1.33× |
| `thread.spawn_join_seq.1` | 2.08 ms | 3.59 ms | 1.73× |
| `thread.spawn_join_seq.10` | 21.15 ms | 35.68 ms | 1.69× |
| `thread.spawn_join_seq.100` | 209.03 ms | 362.71 ms | 1.74× |
| `thread.spawn_join_args.1` | 2.09 ms | 3.58 ms | 1.71× |
| `thread.spawn_join_args.10` | 5.11 ms | 8.38 ms | 1.64× |
| `thread.spawn_join_args.100` | 65.88 ms | 87.09 ms | 1.32× |
| `thread.cpu_parallel.1` | 2.58 ms | 4.05 ms | 1.57× |
| `thread.cpu_parallel.2` | 3.27 ms | 4.89 ms | 1.50× |
| `thread.cpu_parallel.4` | 4.38 ms | 6.47 ms | 1.48× |
| `thread.cpu_parallel.8` | 5.86 ms | 8.64 ms | 1.47× |
| `thread.cpu_pool.1` | 630.96 µs | 687.14 µs | 1.09× |
| `thread.cpu_pool.2` | 853.82 µs | 917.60 µs | 1.07× |
| `thread.cpu_pool.4` | 1.20 ms | 1.34 ms | 1.11× |
| `thread.cpu_pool.8` | 1.39 ms | 1.71 ms | 1.23× |
| `thread.channel_copy.int.1000msgs` | 833.91 µs | 880.88 µs | 1.06× |
| `thread.channel_copy.str1k.100msgs` | 162.82 µs | 158.66 µs | 0.97× |
| `thread.channel_copy.bytes64k.20msgs` | 240.62 µs | 428.17 µs | 1.78× |
| `thread.channel_copy.list10k.20msgs` | 2.66 ms | 2.91 ms | 1.09× |
| `thread.channel_copy.dict10k.20msgs` | 17.15 ms | 16.91 ms | 0.99× |
| `thread.channel_copy.recs1k.10msgs` | 6.77 ms | 7.22 ms | 1.07× |
| `thread.sharedq_enq.1k.1000msgs` | 84.64 µs | 83.42 µs | 0.99× |
| `thread.sharedq_deq.1k.1000msgs` | 102.06 µs | 113.43 µs | 1.11× |
| `thread.sharedq_bytes.1k.1000msgs` | 526.50 µs | 731.48 µs | 1.39× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 520.41 µs | 690.20 µs | 1.33× |
| `thread.sharedq_enq.65k.20msgs` | 71.05 µs | 63.69 µs | 0.90× |
| `thread.sharedq_deq.65k.20msgs` | 33.21 µs | 34.94 µs | 1.05× |
| `thread.sharedq_bytes.65k.20msgs` | 277.12 µs | 413.26 µs | 1.49× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 270.87 µs | 406.36 µs | 1.50× |
| `thread.sharedq_enq.1M.5msgs` | 506.91 µs | 429.28 µs | 0.85× |
| `thread.sharedq_deq.1M.5msgs` | 192.66 µs | 170.30 µs | 0.88× |
| `thread.sharedq_bytes.1M.5msgs` | 1.53 ms | 1.72 ms | 1.12× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.32 ms | 1.15 ms | 0.87× |
| `thread.result_copy.bytes64k` | 2.16 ms | 3.66 ms | 1.69× |
| `thread.result_copy.list10k` | 2.45 ms | 3.97 ms | 1.62× |
| `thread.result_copy.recs1k` | 3.79 ms | 5.07 ms | 1.34× |
| `thread.shared_array_write.1` | 3.57 ms | 3.63 ms | 1.02× |
| `thread.shared_array_write.4` | 1.86 ms | 2.07 ms | 1.11× |
| `thread.shared_array_read.1` | 3.05 ms | 3.18 ms | 1.04× |
| `thread.shared_array_read.4` | 1.59 ms | 1.80 ms | 1.13× |
| `thread.pingpong.100` | 2.28 ms | 3.65 ms | 1.60× |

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

> 完整逐项对照见 `docs/性能对比_CPython3.15.2_2026-12-29_上次对照.md`；本次仅 PyLua 侧重新实测（2 轮取最小），CPython 沿用 `compare_2026-12-28_pylua_only.json` 已有结果，上次为 2026-12-28 仅 PyLua 侧复测。

- **本次全量口径**：850 用例，807 个与 CPython 可比，全量可比用例几何平均耗时比 **1.00×**（上次 0.99×）；同口径 807 个可比用例几何平均耗时比 **0.99× → 1.00×（+0.8%）**。
- **PyLua 自身纵向变化**：全部 850 个可纵向对照用例 raw 几何平均 **1.02x**（中位 1.01x）；CPython 沿用未复测，raw 几何平均 **1.00x**（中位 1.00x）。
  - 变快 <0.95× 38 项、<0.90× 20 项，变慢 >1.05× 135 项、>1.10× 63 项，持平 ±5% 677 项。
- **主要改善（raw 本次/上次）**：`hashlib.sha256.100k` 0.18x（5.81×→1.05×）、`hmac.sha256.100k` 0.18x（5.59×→1.03×）、`hashlib.sha1.100k` 0.22x（4.87×→1.06×）、`hashlib.md5.100k` 0.53x（1.98×→1.04×）、`copy.copy_list.100k` 0.60x（0.43×→0.25×）、`hashlib.sha256.1k` 0.63x（5.47×→3.42×）、`hmac.sha256.1k` 0.66x（1.87×→1.23×）、`hashlib.sha1.1k` 0.72x（4.73×→3.41×）、`class.create.10k` 0.77x（1.92×→1.47×）、`ser.loads_strs.10k` 0.80x（1.77×→1.42×）、`thread.sharedq_enq.1M.5msgs` 0.85x（—→—）、`quopri.decode.100k` 0.85x（2.64×→2.24×）、`dict.items_list.10k` 0.85x（1.61×→1.37×）、`json.loads_strs.10k` 0.86x（2.19×→1.88×）、`thread.sharedq_nowait_bytes.1M.5msgs` 0.87x（—→—）。
- **明显回退项（raw >1.05×，需结合方差复测确认）**：`thread.channel_copy.bytes64k.20msgs` 1.78x、`thread.spawn_join_seq.100` 1.74x、`thread.spawn_join_seq.1` 1.73x、`thread.spawn_join_args.1` 1.71x、`thread.spawn_join.1` 1.70x、`thread.result_copy.bytes64k` 1.69x、`thread.spawn_join_seq.10` 1.69x、`thread.spawn_join.10` 1.67x、`thread.spawn_join_args.10` 1.64x、`thread.result_copy.list10k` 1.62x、`thread.pingpong.100` 1.60x、`thread.cpu_parallel.1` 1.57x。

## 9. 线程启动专项复测（2026-12-29 优化后）

> 全量 §5 为优化前实测；随后完成 `_prelude.pyl` / `threads.pyl` / `thread_shared.pyl` 存根化与懒加载、`bench_workers.py` 按需导入 `thread_shared`、`_os.stat_result` 原生化等改动。本节仅重跑线程启动相关 21 个用例（仅 PyLua 侧，2 轮 × 每用例 3 次取最小，单轮目标 40 ms，`build/tmp/thread_spawn_check_1229.json`），基线为 12-29 全量结果与 12-28 基线。

| 用例 | 12-28 PyLua | 12-29 PyLua | 本次 PyLua | 本次/12-29 | 本次/12-28 |
|---|---:|---:|---:|---:|---:|
| `thread.spawn_join.1` | 2.11 ms | 3.59 ms | 402.75 µs | **0.11×** | **0.19×** |
| `thread.spawn_join.10` | 5.23 ms | 8.75 ms | 1.64 ms | **0.19×** | **0.31×** |
| `thread.spawn_join.100` | 65.07 ms | 86.36 ms | 36.09 ms | **0.42×** | **0.55×** |
| `thread.spawn_join_seq.1` | 2.08 ms | 3.59 ms | 396.80 µs | **0.11×** | **0.19×** |
| `thread.spawn_join_seq.10` | 21.15 ms | 35.68 ms | 3.82 ms | **0.11×** | **0.18×** |
| `thread.spawn_join_seq.100` | 209.03 ms | 362.71 ms | 38.87 ms | **0.11×** | **0.19×** |
| `thread.spawn_join_args.1` | 2.09 ms | 3.58 ms | 407.14 µs | **0.11×** | **0.19×** |
| `thread.spawn_join_args.10` | 5.11 ms | 8.38 ms | 1.59 ms | **0.19×** | **0.31×** |
| `thread.spawn_join_args.100` | 65.88 ms | 87.09 ms | 36.29 ms | **0.42×** | **0.55×** |
| `thread.cpu_parallel.1` | 2.58 ms | 4.05 ms | 976.02 µs | **0.24×** | **0.38×** |
| `thread.cpu_parallel.2` | 3.27 ms | 4.89 ms | 1.15 ms | **0.24×** | **0.35×** |
| `thread.cpu_parallel.4` | 4.38 ms | 6.47 ms | 1.64 ms | **0.25×** | **0.38×** |
| `thread.cpu_parallel.8` | 5.86 ms | 8.64 ms | 2.61 ms | **0.30×** | **0.44×** |
| `thread.cpu_pool.1` | 630.96 µs | 687.14 µs | 545.46 µs | **0.79×** | **0.86×** |
| `thread.cpu_pool.2` | 853.82 µs | 917.60 µs | 588.94 µs | **0.64×** | **0.69×** |
| `thread.cpu_pool.4` | 1.20 ms | 1.34 ms | 720.83 µs | **0.54×** | **0.60×** |
| `thread.cpu_pool.8` | 1.39 ms | 1.71 ms | 1.32 ms | **0.77×** | **0.95×** |
| `thread.result_copy.bytes64k` | 2.16 ms | 3.66 ms | 469.70 µs | **0.13×** | **0.22×** |
| `thread.result_copy.list10k` | 2.45 ms | 3.97 ms | 751.58 µs | **0.19×** | **0.31×** |
| `thread.result_copy.recs1k` | 3.79 ms | 5.07 ms | 2.07 ms | **0.41×** | **0.54×** |
| `thread.pingpong.100` | 2.28 ms | 3.65 ms | 567.26 µs | **0.16×** | **0.25×** |

- 全部 21 个线程启动相关用例几何平均：本次/12-29 **0.244×（约 4.1 倍加速）**；本次/12-28 **0.360×（约 2.8 倍加速）**。
- 线程创建主路径（`spawn_join*` / `spawn_join_seq*` / `spawn_join_args*`）单线程延迟由 12-29 的约 3.6 ms 降至约 **0.40 ms**；`thread.cpu_pool.*`（预启动 worker）变化较小，说明收益主要来自子 VM 启动/模块导入路径。

复现：`C:\Python\Python315\python.exe -B build\tmp\run_thread_spawn_check.py`

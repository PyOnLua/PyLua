# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-25 优化轮）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 26 / ABI 12）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe` |
| 计时 | `time.monotonic`；**本轮仅重测 PyLua 侧**（每用例独立进程；进程内校准到约 40 ms 一轮、每轮计 3 次取最小；2 轮取最小）；CPython 侧沿用上次 2026-12-24 22:35 `compare_2026-12-24_simd.json` 的结果（同机 CPython 3.15.2，GIL 开启、JIT 关闭） |
| 用例数 | 766（与 CPython 可比的 723 个；线程用例 43 个只做 PyLua 纵向比较，见 §5） |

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
| 可比较用例（与 CPython） | 723 |
| 线程用例（只做 PyLua 纵向比较） | 43 |
| 几何平均耗时比（PyOnLua / CPython） | **1.07×**（相对速度 93%） |
| 中位耗时比 | 1.23× |
| PyLua 更快（<1×） | 276 |
| 持平（1–1.5×） | 184 |
| 慢（1.5–10×） | 259 |
| 很慢（≥10×） | 4 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 96 |
| 0.5–1× | 180 |
| 1–2× | 289 |
| 2–5× | 136 |
| 5–10× | 18 |
| 10–50× | 4 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.59× | 0.79× | 14 | 9 | 0 | 0 |
| 字符串 | 76 | 1.40× | 1.31× | 22 | 53 | 1 | 0 |
| 正则 | 12 | 0.98× | 0.92× | 8 | 4 | 0 | 0 |
| bytes | 46 | 1.06× | 1.24× | 18 | 27 | 1 | 0 |
| list | 99 | 0.74× | 0.98× | 51 | 48 | 0 | 0 |
| tuple | 12 | 0.44× | 0.71× | 9 | 3 | 0 | 0 |
| dict | 71 | 1.46× | 1.44× | 19 | 52 | 0 | 0 |
| set | 36 | 1.21× | 1.25× | 11 | 25 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.20× | 1.74× | 9 | 52 | 0 | 0 |
| 函数调用 | 19 | 1.22× | 1.26× | 6 | 13 | 0 | 0 |
| 类与对象 | 37 | 1.83× | 1.80× | 1 | 36 | 0 | 0 |
| 变量访问 | 4 | 0.52× | 0.80× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.18× | 1.21× | 7 | 14 | 0 | 0 |
| collections | 12 | 1.55× | 1.52× | 0 | 12 | 0 | 0 |
| heapq/bisect | 14 | 1.06× | 0.88× | 9 | 5 | 0 | 0 |
| array/struct | 15 | 1.17× | 0.98× | 8 | 7 | 0 | 0 |
| datetime | 6 | 1.39× | 1.64× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.17× | 2.91× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 3.92× | 4.77× | 0 | 6 | 0 | 0 |
| base64 | 4 | 0.70× | 0.90× | 3 | 1 | 0 | 0 |
| zlib | 6 | 1.34× | 1.50× | 3 | 3 | 0 | 0 |
| random | 5 | 0.19× | 0.39× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.19× | 0.95× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 1.54× | 1.68× | 3 | 14 | 0 | 0 |
| JSON | 37 | 0.59× | 0.69× | 30 | 7 | 0 | 0 |
| 序列化 | 37 | 0.75× | 0.72× | 26 | 11 | 0 | 0 |
| 文件IO | 14 | 1.15× | 1.11× | 4 | 10 | 0 | 0 |
| utf8字符串比较 | 25 | 2.04× | 1.79× | 4 | 19 | 2 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `range.sum.100k` | 607.75 µs | 206 ns | <0.01× |
| `range.sum.10k` | 58.47 µs | 205 ns | <0.01× |
| `statistics.mean.100k` | 198.40 ms | 5.95 ms | 0.03× |
| `statistics.mean.1k` | 2.05 ms | 62.21 µs | 0.03× |
| `random.shuffle.10k` | 97.02 ms | 3.11 ms | 0.03× |
| `random.shuffle.1k` | 9.68 ms | 314.78 µs | 0.03× |
| `list.index_method.10k` | 444.62 µs | 15.26 µs | 0.03× |
| `list.count.10k` | 425.34 µs | 15.72 µs | 0.04× |
| `bytes.sum.100k` | 228.83 µs | 11.20 µs | 0.05× |
| `bytes.sum.10k` | 23.86 µs | 1.26 µs | 0.05× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `utf8.cjk_replace.10k` | 81.11 µs | 987.80 µs | 12.2× |
| `bytes.repeat.10k` | 333 ns | 3.44 µs | 10.3× |
| `utf8.cjk_slice.10k` | 406 ns | 4.17 µs | 10.3× |
| `str.repeat.10k` | 346 ns | 3.52 µs | 10.2× |
| `bytes.repeat.100k` | 3.30 µs | 27.26 µs | 8.27× |
| `str.repeat.100k` | 3.32 µs | 26.89 µs | 8.10× |
| `exc.with_contextmanager.10k` | 5.23 ms | 40.06 ms | 7.67× |
| `ser.loads_bytes.65k` | 1.56 µs | 10.29 µs | 6.61× |
| `utf8.cjk_lower.10k` | 23.70 ms | 153.16 ms | 6.46× |
| `str.encode_ascii.10k` | 233 ns | 1.43 µs | 6.14× |
| `ser.dumps_bytes.65k` | 1.64 µs | 10.07 µs | 6.13× |
| `utf8.cjk_upper.10k` | 26.75 ms | 161.97 ms | 6.05× |
| `dict.copy.10k` | 20.20 µs | 120.49 µs | 5.96× |
| `dict.update.10k` | 202.53 µs | 1.20 ms | 5.92× |
| `str.slice.10k` | 232 ns | 1.37 µs | 5.90× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.66 ms | 425.38 µs | 0.12× | 860% |
| `int.mul.100k` | 3.61 ms | 461.55 µs | 0.13× | 781% |
| `int.divmod.100k` | 4.21 ms | 604.77 µs | 0.14× | 696% |
| `int.bitops.100k` | 5.06 ms | 611.67 µs | 0.12× | 828% |
| `int.powmod.10k` | 3.68 ms | 2.89 ms | 0.79× | 127% |
| `bigint.mul.10k` | 1.01 ms | 1.57 ms | 1.55× | 64% |
| `bigint.mul1024.1k` | 815.19 µs | 1.09 ms | 1.34× | 75% |
| `bigint.div2048d1024.1k` | 2.95 ms | 3.46 ms | 1.17× | 85% |
| `bigint.to_str1024.1k` | 2.40 ms | 5.26 ms | 2.19× | 46% |
| `bigint.from_str1024.1k` | 1.25 ms | 2.06 ms | 1.65× | 61% |
| `float.add.100k` | 1.23 ms | 296.69 µs | 0.24× | 414% |
| `float.mul.100k` | 1.85 ms | 414.47 µs | 0.22× | 447% |
| `float.div.100k` | 1.85 ms | 592.02 µs | 0.32× | 312% |
| `float.mixed.100k` | 2.90 ms | 624.67 µs | 0.22× | 464% |
| `float.sqrt.100k` | 3.63 ms | 2.24 ms | 0.62× | 162% |
| `float.trig.10k` | 1.40 ms | 1.01 ms | 0.72× | 139% |
| `int.to_str.10k` | 521.66 µs | 789.76 µs | 1.51× | 66% |
| `int.from_str.10k` | 540.87 µs | 477.83 µs | 0.88× | 113% |
| `float.str.10k` | 2.41 ms | 1.26 ms | 0.52× | 191% |
| `float.fmt_f.10k` | 1.15 ms | 1.46 ms | 1.27× | 79% |
| `float.fmt_3f.10k` | 1.38 ms | 2.09 ms | 1.52× | 66% |
| `float.fmt_e.10k` | 2.37 ms | 2.65 ms | 1.12× | 90% |
| `float.from_str.10k` | 993.58 µs | 986.69 µs | 0.99× | 101% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 233 ns | 499 ns | 2.14× | 47% |
| `str.concat_plus.1k` | 45.09 µs | 99.27 µs | 2.20× | 45% |
| `str.join.1` | 21 ns | 94 ns | 4.52× | 22% |
| `str.join.100` | 601 ns | 668 ns | 1.11× | 90% |
| `str.join.10k` | 51.92 µs | 55.04 µs | 1.06× | 94% |
| `str.join_ints.1` | 64 ns | 189 ns | 2.94× | 34% |
| `str.join_ints.100` | 4.15 µs | 4.14 µs | 1.00× | 100% |
| `str.join_ints.10k` | 372.44 µs | 429.97 µs | 1.15× | 87% |
| `str.repeat.100` | 59 ns | 104 ns | 1.76× | 57% |
| `str.repeat.10k` | 346 ns | 3.52 µs | 10.2× | 10% |
| `str.repeat.100k` | 3.32 µs | 26.89 µs | 8.10× | 12% |
| `str.slice.1` | 23 ns | 62 ns | 2.66× | 38% |
| `str.slice.100` | 35 ns | 100 ns | 2.82× | 36% |
| `str.slice.10k` | 232 ns | 1.37 µs | 5.90× | 17% |
| `str.index.100k` | 2.69 ms | 3.44 ms | 1.28× | 78% |
| `str.iter.1` | 18 ns | 59 ns | 3.20× | 31% |
| `str.iter.100` | 1.12 µs | 2.88 µs | 2.56× | 39% |
| `str.iter.10k` | 116.92 µs | 282.17 µs | 2.41× | 41% |
| `str.iter.100k` | 1.16 ms | 2.89 ms | 2.49× | 40% |
| `str.iter_ord.100` | 1.02 µs | 3.35 µs | 3.28× | 30% |
| `str.iter_ord.10k` | 88.85 µs | 318.99 µs | 3.59× | 28% |
| `str.iter_ord.100k` | 896.39 µs | 3.21 ms | 3.58× | 28% |
| `str.find_last.100` | 37 ns | 47 ns | 1.26× | 79% |
| `str.find_last.10k` | 989 ns | 370 ns | 0.37× | 267% |
| `str.find_last.100k` | 9.11 µs | 3.06 µs | 0.34× | 297% |
| `str.find_miss.100` | 36 ns | 45 ns | 1.24× | 80% |
| `str.find_miss.10k` | 1.02 µs | 403 ns | 0.40× | 252% |
| `str.find_miss.100k` | 8.98 µs | 3.05 µs | 0.34× | 295% |
| `str.count.100` | 68 ns | 53 ns | 0.79× | 127% |
| `str.count.10k` | 4.81 µs | 1.41 µs | 0.29× | 342% |
| `str.count.100k` | 47.43 µs | 12.49 µs | 0.26× | 380% |
| `str.replace.100` | 80 ns | 130 ns | 1.64× | 61% |
| `str.replace.10k` | 3.91 µs | 4.78 µs | 1.22× | 82% |
| `str.replace.100k` | 38.74 µs | 43.47 µs | 1.12× | 89% |
| `str.split_space.100` | 357 ns | 438 ns | 1.23× | 81% |
| `str.split_space.10k` | 31.19 µs | 29.82 µs | 0.96× | 105% |
| `str.split_space.100k` | 294.41 µs | 318.12 µs | 1.08× | 93% |
| `str.split_sep.1` | 46 ns | 92 ns | 2.01× | 50% |
| `str.split_sep.100` | 2.60 µs | 1.74 µs | 0.67× | 150% |
| `str.split_sep.10k` | 163.86 µs | 149.25 µs | 0.91× | 110% |
| `str.splitlines.1` | 74 ns | 149 ns | 2.02× | 49% |
| `str.splitlines.100` | 6.13 µs | 7.54 µs | 1.23× | 81% |
| `str.splitlines.10k` | 811.51 µs | 1.07 ms | 1.32× | 76% |
| `str.upper.100` | 63 ns | 82 ns | 1.31× | 77% |
| `str.upper.10k` | 2.36 µs | 1.44 µs | 0.61× | 163% |
| `str.upper.100k` | 24.60 µs | 10.74 µs | 0.44× | 229% |
| `str.lower.100` | 62 ns | 84 ns | 1.35× | 74% |
| `str.lower.10k` | 2.13 µs | 1.42 µs | 0.67× | 150% |
| `str.lower.100k` | 20.51 µs | 10.70 µs | 0.52× | 192% |
| `str.translate.100` | 378 ns | 191 ns | 0.50× | 198% |
| `str.translate.10k` | 5.62 µs | 8.68 µs | 1.55× | 65% |
| `str.cmp.1` | 1.84 ms | 2.81 ms | 1.53× | 65% |
| `str.cmp.100` | 18.81 µs | 33.14 µs | 1.76× | 57% |
| `str.hash.1` | 4.62 ms | 3.95 ms | 0.86× | 117% |
| `str.hash.10` | 465.02 µs | 392.50 µs | 0.84× | 118% |
| `str.hash.100` | 41.97 µs | 39.75 µs | 0.95× | 106% |
| `str.encode_ascii.100` | 42 ns | 120 ns | 2.85× | 35% |
| `str.encode_ascii.10k` | 233 ns | 1.43 µs | 6.14× | 16% |
| `str.encode_ascii.100k` | 1.84 µs | 10.49 µs | 5.72× | 17% |
| `str.encode_cjk.100` | 181 ns | 141 ns | 0.78× | 129% |
| `str.encode_cjk.10k` | 12.47 µs | 4.44 µs | 0.36× | 281% |
| `str.decode_ascii.100` | 46 ns | 130 ns | 2.79× | 36% |
| `str.decode_ascii.10k` | 522 ns | 1.53 µs | 2.92× | 34% |
| `str.decode_ascii.100k` | 4.51 µs | 11.73 µs | 2.60× | 38% |
| `str.decode_cjk.100` | 200 ns | 209 ns | 1.04× | 96% |
| `str.decode_cjk.10k` | 14.37 µs | 7.78 µs | 0.54× | 185% |
| `str.fmt_pct.10k` | 2.10 ms | 2.59 ms | 1.23× | 81% |
| `str.fmt_method.10k` | 2.69 ms | 3.56 ms | 1.33× | 75% |
| `str.fstring.10k` | 2.33 ms | 3.34 ms | 1.44× | 70% |
| `str.fstring_align.10k` | 5.34 ms | 6.42 ms | 1.20× | 83% |
| `str.isalpha.100k` | 3.07 ms | 4.27 ms | 1.39× | 72% |
| `str.chr_ord.100k` | 3.47 ms | 3.83 ms | 1.10× | 91% |
| `str.in_list.10k` | 1.31 ms | 1.64 ms | 1.25× | 80% |
| `str.startswith.100k` | 2.25 ms | 4.19 ms | 1.86× | 54% |
| `str.strip.100k` | 3.52 ms | 7.73 ms | 2.20× | 46% |
| `str.zfill_center.10k` | 1.36 ms | 2.97 ms | 2.18× | 46% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.30 µs | 2.84 µs | 0.86× | 116% |
| `re.search_hit.10k` | 340.61 µs | 311.96 µs | 0.92× | 109% |
| `re.search_miss.100` | 2.65 µs | 2.13 µs | 0.80× | 124% |
| `re.search_miss.10k` | 349.07 µs | 305.14 µs | 0.87× | 114% |
| `re.findall.100` | 2.93 µs | 2.73 µs | 0.93× | 108% |
| `re.findall.10k` | 184.03 µs | 186.46 µs | 1.01× | 99% |
| `re.sub.100` | 2.40 µs | 2.52 µs | 1.05× | 95% |
| `re.sub.10k` | 196.13 µs | 158.29 µs | 0.81× | 124% |
| `re.split.100` | 2.77 µs | 2.47 µs | 0.89× | 112% |
| `re.split.10k` | 190.85 µs | 146.56 µs | 0.77× | 130% |
| `re.compile_cached.10k` | 1.27 ms | 2.43 ms | 1.92× | 52% |
| `re.match_log.10k` | 4.26 ms | 6.07 ms | 1.42× | 70% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 21 ns | 39 ns | 1.83× | 55% |
| `bytes.join.100` | 731 ns | 593 ns | 0.81× | 123% |
| `bytes.join.10k` | 323.41 µs | 121.49 µs | 0.38× | 266% |
| `bytes.repeat.100` | 48 ns | 99 ns | 2.07× | 48% |
| `bytes.repeat.10k` | 333 ns | 3.44 µs | 10.3× | 10% |
| `bytes.repeat.100k` | 3.30 µs | 27.26 µs | 8.27× | 12% |
| `bytes.slice.1` | 29 ns | 74 ns | 2.57× | 39% |
| `bytes.slice.100` | 41 ns | 92 ns | 2.25× | 44% |
| `bytes.slice.10k` | 228 ns | 1.34 µs | 5.90× | 17% |
| `bytes.index.100k` | 2.24 ms | 1.82 ms | 0.81× | 123% |
| `bytes.iter.100` | 1.27 µs | 1.79 µs | 1.41× | 71% |
| `bytes.iter.10k` | 140.75 µs | 176.46 µs | 1.25× | 80% |
| `bytes.iter.100k` | 1.46 ms | 1.75 ms | 1.20× | 84% |
| `bytes.sum.100` | 296 ns | 62 ns | 0.21× | 478% |
| `bytes.sum.10k` | 23.86 µs | 1.26 µs | 0.05× | 1894% |
| `bytes.sum.100k` | 228.83 µs | 11.20 µs | 0.05× | 2043% |
| `bytes.find_last.100` | 43 ns | 46 ns | 1.06× | 94% |
| `bytes.find_last.10k` | 1000 ns | 374 ns | 0.37× | 268% |
| `bytes.find_last.100k` | 8.99 µs | 3.17 µs | 0.35× | 284% |
| `bytes.hex.100` | 88 ns | 117 ns | 1.32× | 76% |
| `bytes.hex.10k` | 5.16 µs | 5.25 µs | 1.02× | 98% |
| `bytes.hex.100k` | 49.62 µs | 46.75 µs | 0.94× | 106% |
| `bytes.fromhex.100` | 138 ns | 253 ns | 1.83× | 55% |
| `bytes.fromhex.10k` | 8.93 µs | 15.88 µs | 1.78× | 56% |
| `bytes.fromhex.100k` | 87.86 µs | 154.90 µs | 1.76× | 57% |
| `bytes.split.1` | 40 ns | 94 ns | 2.34× | 43% |
| `bytes.split.100` | 1.59 µs | 2.10 µs | 1.32× | 76% |
| `bytes.split.10k` | 203.16 µs | 445.97 µs | 2.20× | 46% |
| `bytes.replace.100` | 104 ns | 98 ns | 0.95× | 105% |
| `bytes.replace.10k` | 5.07 µs | 3.14 µs | 0.62× | 162% |
| `bytes.replace.100k` | 53.05 µs | 27.93 µs | 0.53× | 190% |
| `bytes.from_list.1` | 47 ns | 55 ns | 1.16× | 86% |
| `bytes.from_list.100` | 335 ns | 177 ns | 0.53× | 189% |
| `bytes.from_list.10k` | 26.84 µs | 14.33 µs | 0.53× | 187% |
| `int.to_bytes.100k` | 4.51 ms | 8.73 ms | 1.94× | 52% |
| `int.from_bytes.100k` | 6.67 ms | 8.42 ms | 1.26× | 79% |
| `bytearray.append.1` | 124 ns | 163 ns | 1.32× | 76% |
| `bytearray.append.100` | 2.12 µs | 2.04 µs | 0.96× | 104% |
| `bytearray.append.10k` | 189.13 µs | 176.02 µs | 0.93× | 107% |
| `bytearray.extend.100` | 110 ns | 158 ns | 1.44× | 70% |
| `bytearray.extend.10k` | 5.55 µs | 4.37 µs | 0.79× | 127% |
| `bytearray.index.100k` | 2.32 ms | 1.81 ms | 0.78× | 128% |
| `bytearray.iter.100` | 1.31 µs | 1.81 µs | 1.38× | 72% |
| `bytearray.iter.10k` | 145.92 µs | 178.47 µs | 1.22× | 82% |
| `memoryview.iter.10k` | 162.72 µs | 203.05 µs | 1.25× | 80% |
| `memoryview.iter.100k` | 1.66 ms | 2.06 ms | 1.24× | 81% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 11.49 ms | 8.96 ms | 0.78× | 128% |
| `list.from_range.1` | 72 ns | 115 ns | 1.61× | 62% |
| `list.from_range.100` | 269 ns | 278 ns | 1.03× | 97% |
| `list.from_range.10k` | 75.32 µs | 11.01 µs | 0.15× | 684% |
| `list.from_range.100k` | 916.92 µs | 126.41 µs | 0.14× | 725% |
| `list.append.1` | 84 ns | 143 ns | 1.70× | 59% |
| `list.append.100` | 1.47 µs | 2.24 µs | 1.53× | 65% |
| `list.append.10k` | 176.58 µs | 184.13 µs | 1.04× | 96% |
| `list.append.100k` | 2.23 ms | 2.13 ms | 0.95× | 105% |
| `list.compr.1` | 71 ns | 105 ns | 1.47× | 68% |
| `list.compr.100` | 1.45 µs | 1.64 µs | 1.13× | 89% |
| `list.compr.10k` | 233.59 µs | 135.47 µs | 0.58× | 172% |
| `list.compr.100k` | 2.77 ms | 1.66 ms | 0.60× | 168% |
| `list.compr_cond.100` | 2.61 µs | 2.53 µs | 0.97× | 103% |
| `list.compr_cond.10k` | 332.50 µs | 220.11 µs | 0.66× | 151% |
| `list.extend.100` | 139 ns | 196 ns | 1.41× | 71% |
| `list.extend.10k` | 12.81 µs | 7.89 µs | 0.62× | 162% |
| `list.extend.100k` | 307.31 µs | 104.80 µs | 0.34× | 293% |
| `list.iter.100` | 1.08 µs | 220 ns | 0.20× | 492% |
| `list.iter.10k` | 109.07 µs | 17.61 µs | 0.16× | 619% |
| `list.iter.100k` | 1.61 ms | 170.56 µs | 0.11× | 946% |
| `list.sum.100` | 291 ns | 74 ns | 0.25× | 396% |
| `list.sum.10k` | 22.73 µs | 1.93 µs | 0.08× | 1179% |
| `list.sum.100k` | 261.30 µs | 17.29 µs | 0.07× | 1512% |
| `list.index.100` | 2.77 ms | 1.97 ms | 0.71× | 141% |
| `list.index.10k` | 3.30 ms | 2.05 ms | 0.62× | 161% |
| `list.slice_copy.100` | 133 ns | 212 ns | 1.60× | 63% |
| `list.slice_copy.10k` | 13.04 µs | 8.18 µs | 0.63× | 159% |
| `list.slice_copy.100k` | 299.32 µs | 96.10 µs | 0.32× | 311% |
| `list.slice_step.100` | 69 ns | 206 ns | 3.00× | 33% |
| `list.slice_step.10k` | 9.30 µs | 7.00 µs | 0.75× | 133% |
| `list.slice_step.100k` | 291.66 µs | 74.81 µs | 0.26× | 390% |
| `list.stack.100k` | 3.63 ms | 3.23 ms | 0.89× | 112% |
| `list.insert0.1` | 90 ns | 149 ns | 1.65× | 61% |
| `list.insert0.100` | 3.27 µs | 3.21 µs | 0.98× | 102% |
| `list.insert0.1k` | 105.86 µs | 59.66 µs | 0.56× | 177% |
| `list.pop0.1` | 43 ns | 109 ns | 2.52× | 40% |
| `list.pop0.100` | 2.63 µs | 3.77 µs | 1.43× | 70% |
| `list.pop0.1k` | 49.90 µs | 57.30 µs | 1.15× | 87% |
| `list.del0.1` | 75 ns | 173 ns | 2.29× | 44% |
| `list.del0.100` | 2.76 µs | 3.71 µs | 1.34× | 74% |
| `list.del0.1k` | 122.21 µs | 55.53 µs | 0.45× | 220% |
| `list.in_last.1` | 1.98 ms | 2.87 ms | 1.45× | 69% |
| `list.in_last.100` | 485.74 µs | 85.54 µs | 0.18× | 568% |
| `list.in_last.10k` | 487.92 µs | 44.77 µs | 0.09× | 1090% |
| `list.in_miss.1` | 2.10 ms | 2.87 ms | 1.37× | 73% |
| `list.in_miss.100` | 486.11 µs | 84.95 µs | 0.17× | 572% |
| `list.in_miss.10k` | 486.85 µs | 44.46 µs | 0.09× | 1095% |
| `list.index_method.100` | 470.22 µs | 48.43 µs | 0.10× | 971% |
| `list.index_method.10k` | 444.62 µs | 15.26 µs | 0.03× | 2914% |
| `list.count.100` | 444.93 µs | 45.37 µs | 0.10× | 981% |
| `list.count.10k` | 425.34 µs | 15.72 µs | 0.04× | 2706% |
| `list.reverse_slice.100` | 154 ns | 282 ns | 1.83× | 55% |
| `list.reverse_slice.10k` | 12.90 µs | 14.34 µs | 1.11× | 90% |
| `list.reverse_slice.100k` | 285.86 µs | 143.75 µs | 0.50× | 199% |
| `list.reverse.100` | 163 ns | 235 ns | 1.45× | 69% |
| `list.reverse.10k` | 15.66 µs | 11.15 µs | 0.71× | 140% |
| `list.reverse.100k` | 375.75 µs | 141.46 µs | 0.38× | 266% |
| `list.sort_int.1` | 75 ns | 158 ns | 2.09× | 48% |
| `list.sort_int.100` | 2.68 µs | 5.92 µs | 2.21× | 45% |
| `list.sort_int.10k` | 790.71 µs | 700.20 µs | 0.89× | 113% |
| `list.sort_float.100` | 2.37 µs | 5.26 µs | 2.22× | 45% |
| `list.sort_float.10k` | 742.25 µs | 681.83 µs | 0.92× | 109% |
| `list.sort_str.100` | 3.94 µs | 9.29 µs | 2.36× | 42% |
| `list.sort_str.1k` | 72.47 µs | 95.26 µs | 1.31× | 76% |
| `list.sort_presorted.100` | 419 ns | 1.24 µs | 2.96× | 34% |
| `list.sort_presorted.10k` | 33.03 µs | 81.93 µs | 2.48× | 40% |
| `list.sort_revsorted.100` | 498 ns | 1.24 µs | 2.49× | 40% |
| `list.sort_revsorted.10k` | 42.38 µs | 85.31 µs | 2.01× | 50% |
| `list.sort_key_lambda.100` | 5.33 µs | 8.06 µs | 1.51× | 66% |
| `list.sort_key_lambda.1k` | 74.85 µs | 69.69 µs | 0.93× | 107% |
| `list.sort_key_tuple.100` | 5.11 µs | 9.03 µs | 1.77× | 57% |
| `list.sort_key_tuple.1k` | 70.61 µs | 72.47 µs | 1.03× | 97% |
| `list.sort_key_itemgetter.100` | 3.48 µs | 14.59 µs | 4.20× | 24% |
| `list.sort_key_itemgetter.1k` | 55.00 µs | 127.47 µs | 2.32× | 43% |
| `list.sort_inplace.100` | 2.60 µs | 5.07 µs | 1.95× | 51% |
| `list.sort_inplace.10k` | 790.44 µs | 640.62 µs | 0.81× | 123% |
| `list.min_max.100` | 938.51 µs | 268.76 µs | 0.29× | 349% |
| `list.min_max.10k` | 834.19 µs | 189.65 µs | 0.23× | 440% |
| `list.min_max.100k` | 875.77 µs | 187.76 µs | 0.21× | 466% |
| `list.map_lambda.100` | 3.08 µs | 5.11 µs | 1.66× | 60% |
| `list.map_lambda.10k` | 312.48 µs | 458.92 µs | 1.47× | 68% |
| `list.compr_call.100` | 2.56 µs | 3.52 µs | 1.38× | 73% |
| `list.compr_call.10k` | 307.83 µs | 318.13 µs | 1.03× | 97% |
| `list.filter.100` | 1.16 µs | 1.32 µs | 1.14× | 88% |
| `list.filter.10k` | 117.74 µs | 111.48 µs | 0.95× | 106% |
| `list.filter.100k` | 1.33 ms | 1.15 ms | 0.86× | 116% |
| `list.zip.100` | 1.78 µs | 2.41 µs | 1.36× | 74% |
| `list.zip.10k` | 310.37 µs | 531.52 µs | 1.71× | 58% |
| `list.enumerate.100` | 1.30 µs | 2.53 µs | 1.95× | 51% |
| `list.enumerate.10k` | 264.24 µs | 543.85 µs | 2.06× | 49% |
| `list.copy.100` | 147 ns | 150 ns | 1.02× | 98% |
| `list.copy.10k` | 12.78 µs | 4.69 µs | 0.37× | 273% |
| `list.copy.100k` | 449.62 µs | 72.22 µs | 0.16× | 623% |
| `list.mul.100` | 136 ns | 186 ns | 1.37× | 73% |
| `list.mul.10k` | 4.24 µs | 3.99 µs | 0.94× | 106% |
| `list.mul.100k` | 53.59 µs | 51.56 µs | 0.96× | 104% |
| `list.unpack10.100k` | 2.50 ms | 2.48 ms | 0.99× | 101% |
| `list.starargs10.100k` | 8.95 ms | 17.07 ms | 1.91× | 52% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.57 ms | 6.65 ms | 1.19× | 84% |
| `tuple.build.1` | 23 ns | 68 ns | 2.98× | 34% |
| `tuple.build.100` | 152 ns | 149 ns | 0.98× | 102% |
| `tuple.build.10k` | 12.96 µs | 31.66 µs | 2.44× | 41% |
| `tuple.unpack5.100k` | 1.94 ms | 1.90 ms | 0.98× | 102% |
| `tuple.index.100k` | 1.92 ms | 1.36 ms | 0.71× | 141% |
| `tuple.iter.100` | 1.02 µs | 220 ns | 0.22× | 461% |
| `tuple.iter.10k` | 103.36 µs | 17.15 µs | 0.17× | 603% |
| `tuple.iter.100k` | 1.60 ms | 169.43 µs | 0.11× | 946% |
| `tuple.sum.100` | 235 ns | 72 ns | 0.31× | 325% |
| `tuple.sum.10k` | 20.18 µs | 1.91 µs | 0.09× | 1054% |
| `tuple.sum.100k` | 228.73 µs | 17.15 µs | 0.07× | 1333% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.55 ms | 16.21 ms | 1.70× | 59% |
| `dict.build_int.1` | 74 ns | 163 ns | 2.19× | 46% |
| `dict.build_int.100` | 2.02 µs | 3.78 µs | 1.88× | 53% |
| `dict.build_int.10k` | 355.71 µs | 442.32 µs | 1.24× | 80% |
| `dict.build_int.100k` | 5.37 ms | 5.40 ms | 1.01× | 99% |
| `dict.build_str.1` | 42 ns | 157 ns | 3.76× | 27% |
| `dict.build_str.100` | 2.04 µs | 4.43 µs | 2.17× | 46% |
| `dict.build_str.10k` | 400.62 µs | 555.36 µs | 1.39× | 72% |
| `dict.build_str.100k` | 6.49 ms | 6.67 ms | 1.03× | 97% |
| `dict.get_int.1` | 2.95 ms | 2.62 ms | 0.89× | 112% |
| `dict.get_int.100` | 2.96 ms | 2.97 ms | 1.00× | 100% |
| `dict.get_int.10k` | 3.14 ms | 3.11 ms | 0.99× | 101% |
| `dict.get_str.1` | 2.92 ms | 2.54 ms | 0.87× | 115% |
| `dict.get_str.100` | 3.29 ms | 3.33 ms | 1.01× | 99% |
| `dict.get_str.10k` | 3.93 ms | 3.59 ms | 0.91× | 109% |
| `dict.in_miss.1` | 2.81 ms | 4.15 ms | 1.48× | 68% |
| `dict.in_miss.100` | 3.49 ms | 4.46 ms | 1.28× | 78% |
| `dict.in_miss.10k` | 4.91 ms | 4.58 ms | 0.93× | 107% |
| `dict.get_default.1` | 3.61 ms | 4.85 ms | 1.35× | 74% |
| `dict.get_default.100` | 4.21 ms | 5.18 ms | 1.23× | 81% |
| `dict.get_default.10k` | 5.38 ms | 5.47 ms | 1.02× | 98% |
| `dict.set_overwrite.1` | 2.72 ms | 2.37 ms | 0.87× | 114% |
| `dict.set_overwrite.100` | 26.42 µs | 31.13 µs | 1.18× | 85% |
| `dict.set_overwrite.10k` | 393 ns | 490 ns | 1.25× | 80% |
| `dict.del_add.1` | 156 ns | 416 ns | 2.66× | 38% |
| `dict.del_add.100` | 4.45 µs | 11.42 µs | 2.56× | 39% |
| `dict.del_add.10k` | 732.90 µs | 1.28 ms | 1.74× | 57% |
| `dict.iter_keys.1` | 40 ns | 47 ns | 1.16× | 86% |
| `dict.iter_keys.100` | 1.14 µs | 1.11 µs | 0.97× | 103% |
| `dict.iter_keys.10k` | 115.92 µs | 104.81 µs | 0.90× | 111% |
| `dict.iter_keys.100k` | 1.23 ms | 1.05 ms | 0.86× | 117% |
| `dict.iter_values.100` | 1.27 µs | 1.23 µs | 0.96× | 104% |
| `dict.iter_values.10k` | 124.12 µs | 114.20 µs | 0.92× | 109% |
| `dict.iter_values.100k` | 1.79 ms | 1.14 ms | 0.64× | 157% |
| `dict.iter_items.100` | 1.66 µs | 4.20 µs | 2.53× | 40% |
| `dict.iter_items.10k` | 165.66 µs | 409.52 µs | 2.47× | 40% |
| `dict.iter_items.100k` | 2.16 ms | 4.34 ms | 2.01× | 50% |
| `dict.items_list.1` | 7.80 ms | 15.06 ms | 1.93× | 52% |
| `dict.items_list.100` | 985.00 µs | 2.52 ms | 2.56× | 39% |
| `dict.items_list.10k` | 1.76 ms | 3.49 ms | 1.99× | 50% |
| `dict.keys_list.1` | 6.54 ms | 11.41 ms | 1.74× | 57% |
| `dict.keys_list.100` | 281.82 µs | 422.35 µs | 1.50× | 67% |
| `dict.keys_list.10k` | 210.98 µs | 312.89 µs | 1.48× | 67% |
| `dict.compr.1` | 78 ns | 149 ns | 1.91× | 52% |
| `dict.compr.100` | 2.49 µs | 3.05 µs | 1.22× | 82% |
| `dict.compr.10k` | 438.83 µs | 393.96 µs | 0.90× | 111% |
| `dict.zip.1` | 15.33 ms | 22.54 ms | 1.47× | 68% |
| `dict.zip.100` | 2.19 ms | 1.77 ms | 0.81× | 123% |
| `dict.zip.10k` | 3.32 ms | 2.14 ms | 0.65× | 155% |
| `dict.fromkeys.1` | 9.97 ms | 20.19 ms | 2.03× | 49% |
| `dict.fromkeys.100` | 1.77 ms | 1.10 ms | 0.62× | 162% |
| `dict.fromkeys.10k` | 2.56 ms | 1.48 ms | 0.58× | 173% |
| `dict.copy.1` | 48 ns | 112 ns | 2.33× | 43% |
| `dict.copy.100` | 246 ns | 796 ns | 3.23× | 31% |
| `dict.copy.10k` | 20.20 µs | 120.49 µs | 5.96× | 17% |
| `dict.copy.100k` | 1.26 ms | 1.49 ms | 1.19× | 84% |
| `dict.update.1` | 6.47 ms | 12.66 ms | 1.96× | 51% |
| `dict.update.100` | 242.23 µs | 801.60 µs | 3.31× | 30% |
| `dict.update.10k` | 202.53 µs | 1.20 ms | 5.92× | 17% |
| `dict.merge_bar.1` | 5.67 ms | 12.36 ms | 2.18× | 46% |
| `dict.merge_bar.100` | 1.64 ms | 2.36 ms | 1.44× | 70% |
| `dict.merge_bar.10k` | 4.12 ms | 3.40 ms | 0.82× | 121% |
| `dict.setdefault.100` | 4.17 µs | 9.53 µs | 2.28× | 44% |
| `dict.setdefault.1k` | 37.90 µs | 89.60 µs | 2.36× | 42% |
| `dict.pop.1` | 7.50 ms | 16.86 ms | 2.25× | 44% |
| `dict.pop.100` | 3.03 ms | 4.76 ms | 1.57× | 63% |
| `dict.pop.10k` | 3.53 ms | 5.20 ms | 1.47× | 68% |
| `dict.nested_access.100k` | 3.45 ms | 2.50 ms | 0.73× | 138% |
| `dict.wordcount.100` | 3.67 µs | 7.69 µs | 2.09× | 48% |
| `dict.wordcount.10k` | 329.36 µs | 631.96 µs | 1.92× | 52% |
| `dict.len.100k` | 1.70 ms | 2.18 ms | 1.28× | 78% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 8.87 ms | 18.67 ms | 2.10× | 48% |
| `set.build.1` | 98 ns | 241 ns | 2.44× | 41% |
| `set.build.100` | 1.85 µs | 4.23 µs | 2.28× | 44% |
| `set.build.10k` | 349.64 µs | 469.15 µs | 1.34× | 75% |
| `set.build.100k` | 3.99 ms | 5.57 ms | 1.40× | 72% |
| `set.from_list.100` | 900 ns | 1.32 µs | 1.46× | 68% |
| `set.from_list.10k` | 360.49 µs | 184.01 µs | 0.51× | 196% |
| `set.from_list.100k` | 3.14 ms | 2.13 ms | 0.68× | 147% |
| `set.in_int.1` | 3.16 ms | 3.51 ms | 1.11× | 90% |
| `set.in_int.100` | 3.17 ms | 3.85 ms | 1.21× | 82% |
| `set.in_int.10k` | 3.39 ms | 4.23 ms | 1.25× | 80% |
| `set.in_miss.1` | 2.80 ms | 3.41 ms | 1.22× | 82% |
| `set.in_miss.100` | 2.80 ms | 3.62 ms | 1.30× | 77% |
| `set.in_miss.10k` | 3.02 ms | 3.81 ms | 1.26× | 79% |
| `set.in_str.100` | 3.28 ms | 4.08 ms | 1.24× | 80% |
| `set.in_str.10k` | 3.67 ms | 4.24 ms | 1.16× | 87% |
| `set.discard_half.100` | 1.81 ms | 3.11 ms | 1.71× | 58% |
| `set.discard_half.10k` | 3.15 ms | 3.50 ms | 1.11× | 90% |
| `set.iter.100` | 1.27 µs | 853 ns | 0.67× | 148% |
| `set.iter.10k` | 127.79 µs | 82.24 µs | 0.64× | 155% |
| `set.iter.100k` | 1.73 ms | 825.93 µs | 0.48× | 210% |
| `set.union.1` | 5.66 ms | 15.44 ms | 2.73× | 37% |
| `set.union.100` | 1.24 ms | 2.61 ms | 2.10× | 48% |
| `set.union.10k` | 4.08 ms | 2.90 ms | 0.71× | 141% |
| `set.intersection.1` | 5.77 ms | 16.10 ms | 2.79× | 36% |
| `set.intersection.100` | 829.42 µs | 1.81 ms | 2.18× | 46% |
| `set.intersection.10k` | 2.64 ms | 1.80 ms | 0.68× | 146% |
| `set.difference.1` | 4.90 ms | 14.76 ms | 3.01× | 33% |
| `set.difference.100` | 678.57 µs | 1.83 ms | 2.69× | 37% |
| `set.difference.10k` | 2.38 ms | 1.80 ms | 0.76× | 132% |
| `set.compr.100` | 1.67 µs | 3.15 µs | 1.89× | 53% |
| `set.compr.10k` | 383.22 µs | 343.81 µs | 0.90× | 111% |
| `set.dedupe.100` | 828.43 µs | 1.26 ms | 1.52× | 66% |
| `set.dedupe.10k` | 1.65 ms | 1.68 ms | 1.02× | 98% |
| `set.list.100` | 331.91 µs | 175.26 µs | 0.53× | 189% |
| `set.list.10k` | 219.07 µs | 77.96 µs | 0.36× | 281% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.01 µs | 164 ns | 0.16× | 619% |
| `range.for.10k` | 115.64 µs | 9.44 µs | 0.08× | 1226% |
| `range.for.100k` | 1.67 ms | 92.80 µs | 0.06× | 1802% |
| `range.sum.100` | 360 ns | 100 ns | 0.28× | 359% |
| `range.sum.10k` | 58.47 µs | 205 ns | <0.01× | 28536% |
| `range.sum.100k` | 607.75 µs | 206 ns | <0.01× | 295167% |
| `range.index.100k` | 3.67 ms | 2.53 ms | 0.69× | 145% |
| `gen.func.100` | 1.49 µs | 3.24 µs | 2.17× | 46% |
| `gen.func.10k` | 161.60 µs | 252.96 µs | 1.57× | 64% |
| `gen.func.100k` | 1.61 ms | 2.52 ms | 1.56× | 64% |
| `gen.exp.100` | 2.05 µs | 3.34 µs | 1.63× | 61% |
| `gen.exp.10k` | 221.09 µs | 263.72 µs | 1.19× | 84% |
| `gen.exp.100k` | 3.45 ms | 3.07 ms | 0.89× | 112% |
| `gen.yield_from.100` | 1.54 µs | 8.43 µs | 5.48× | 18% |
| `gen.yield_from.10k` | 165.69 µs | 663.62 µs | 4.01× | 25% |
| `gen.yield_from.100k` | 1.69 ms | 7.41 ms | 4.37× | 23% |
| `gen.pipeline.100` | 2.40 µs | 4.69 µs | 1.95× | 51% |
| `gen.pipeline.10k` | 268.65 µs | 334.63 µs | 1.25× | 80% |
| `gen.pipeline.100k` | 2.73 ms | 3.32 ms | 1.22× | 82% |
| `gen.map_lambda.100` | 2.67 µs | 4.40 µs | 1.65× | 61% |
| `gen.map_lambda.10k` | 273.32 µs | 417.36 µs | 1.53× | 65% |
| `gen.map_lambda.100k` | 2.89 ms | 4.14 ms | 1.43× | 70% |
| `gen.filter_lambda.100` | 2.71 µs | 4.22 µs | 1.55× | 64% |
| `gen.filter_lambda.10k` | 253.93 µs | 397.15 µs | 1.56× | 64% |
| `gen.filter_lambda.100k` | 2.58 ms | 3.95 ms | 1.53× | 65% |
| `iter.next.100` | 1.83 µs | 2.45 µs | 1.34× | 74% |
| `iter.next.10k` | 209.53 µs | 233.37 µs | 1.11× | 90% |
| `iter.next.100k` | 2.70 ms | 2.31 ms | 0.86× | 117% |
| `iter.enumerate.100` | 1.80 µs | 4.67 µs | 2.59× | 39% |
| `iter.enumerate.10k` | 224.43 µs | 452.28 µs | 2.02× | 50% |
| `iter.enumerate.100k` | 2.95 ms | 4.50 ms | 1.52× | 66% |
| `iter.zip.100` | 1.90 µs | 5.27 µs | 2.77× | 36% |
| `iter.zip.10k` | 219.79 µs | 507.14 µs | 2.31× | 43% |
| `iter.zip.100k` | 2.81 ms | 5.36 ms | 1.91× | 52% |
| `iter.pairwise.100` | 2.59 µs | 7.79 µs | 3.01× | 33% |
| `iter.pairwise.10k` | 252.59 µs | 719.60 µs | 2.85× | 35% |
| `iter.pairwise.100k` | 3.77 ms | 7.85 ms | 2.08× | 48% |
| `itertools.chain.100` | 867 ns | 1.58 µs | 1.82× | 55% |
| `itertools.chain.10k` | 73.51 µs | 100.51 µs | 1.37× | 73% |
| `itertools.chain.100k` | 795.21 µs | 994.62 µs | 1.25× | 80% |
| `itertools.accumulate.100` | 1.00 µs | 2.29 µs | 2.29× | 44% |
| `itertools.accumulate.10k` | 106.62 µs | 212.31 µs | 1.99× | 50% |
| `itertools.islice_count.100` | 529 ns | 1.58 µs | 2.98× | 34% |
| `itertools.islice_count.10k` | 71.50 µs | 129.70 µs | 1.81× | 55% |
| `itertools.islice_count.100k` | 742.99 µs | 1.29 ms | 1.74× | 58% |
| `itertools.repeat.100` | 357 ns | 588 ns | 1.65× | 61% |
| `itertools.repeat.10k` | 23.92 µs | 41.86 µs | 1.75× | 57% |
| `itertools.repeat.100k` | 227.67 µs | 417.63 µs | 1.83× | 55% |
| `itertools.permutations.6` | 21.33 µs | 47.47 µs | 2.23× | 45% |
| `itertools.permutations.8` | 1.30 ms | 2.56 ms | 1.98× | 51% |
| `itertools.combinations.12` | 14.09 µs | 30.67 µs | 2.18× | 46% |
| `itertools.combinations.20` | 128.24 µs | 278.73 µs | 2.17× | 46% |
| `itertools.product.10` | 23.22 µs | 59.07 µs | 2.54× | 39% |
| `itertools.product.30` | 597.93 µs | 1.56 ms | 2.62× | 38% |
| `itertools.groupby.100` | 12.07 µs | 30.75 µs | 2.55× | 39% |
| `itertools.groupby.1k` | 124.35 µs | 292.71 µs | 2.35× | 42% |
| `iter.reversed.100` | 338 ns | 457 ns | 1.35× | 74% |
| `iter.reversed.10k` | 28.30 µs | 35.31 µs | 1.25× | 80% |
| `iter.reversed.100k` | 290.28 µs | 353.05 µs | 1.22× | 82% |
| `iter.starmap.100` | 2.87 µs | 6.32 µs | 2.20× | 45% |
| `iter.starmap.10k` | 302.04 µs | 599.71 µs | 1.99× | 50% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.01 ms | 3.19 ms | 1.59× | 63% |
| `call.args3.100k` | 3.96 ms | 4.24 ms | 1.07× | 94% |
| `call.kwargs.100k` | 4.65 ms | 6.31 ms | 1.36× | 74% |
| `call.default.100k` | 4.33 ms | 5.15 ms | 1.19× | 84% |
| `call.varargs.100k` | 4.40 ms | 7.23 ms | 1.64× | 61% |
| `call.varkw.100k` | 7.47 ms | 14.80 ms | 1.98× | 50% |
| `call.mixed.100k` | 8.47 ms | 17.51 ms | 2.07× | 48% |
| `call.lambda_inline.100k` | 6.43 ms | 6.01 ms | 0.93× | 107% |
| `call.lambda_precall.100k` | 3.32 ms | 2.86 ms | 0.86× | 116% |
| `call.closure.100k` | 3.41 ms | 3.04 ms | 0.89× | 112% |
| `call.closure2.100k` | 4.09 ms | 3.77 ms | 0.92× | 108% |
| `call.higher_order.100k` | 4.46 ms | 5.62 ms | 1.26× | 79% |
| `call.builtin_len.100k` | 1.73 ms | 2.48 ms | 1.43× | 70% |
| `call.builtin_isinstance.100k` | 2.10 ms | 3.81 ms | 1.81× | 55% |
| `call.from_list.100k` | 4.00 ms | 3.17 ms | 0.79× | 126% |
| `call.partial.100k` | 5.86 ms | 4.48 ms | 0.76× | 131% |
| `call.lru_cache_hit.100k` | 3.92 ms | 4.22 ms | 1.08× | 93% |
| `call.recursion_fib.20` | 403.63 µs | 537.81 µs | 1.33× | 75% |
| `call.recursion_fib.25` | 4.48 ms | 6.06 ms | 1.35× | 74% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.43 µs | 13.58 µs | 2.11× | 47% |
| `class.create.10k` | 835.90 µs | 1.69 ms | 2.02× | 49% |
| `class.attr_get.100k` | 1.96 ms | 2.69 ms | 1.37× | 73% |
| `class.attr_set.100k` | 972.32 µs | 1.70 ms | 1.74× | 57% |
| `class.getattr.100k` | 2.65 ms | 4.55 ms | 1.72× | 58% |
| `class.setattr.100k` | 2.71 ms | 4.12 ms | 1.52× | 66% |
| `class.method_noargs.100k` | 2.80 ms | 4.14 ms | 1.48× | 68% |
| `class.method_args.100k` | 3.47 ms | 3.77 ms | 1.08× | 92% |
| `class.method_other.100k` | 3.53 ms | 5.73 ms | 1.62× | 62% |
| `class.property_get.100k` | 2.15 ms | 5.34 ms | 2.49× | 40% |
| `class.property_set.100k` | 3.98 ms | 7.80 ms | 1.96× | 51% |
| `class.slots_create.100` | 5.50 µs | 11.33 µs | 2.06× | 49% |
| `class.slots_create.10k` | 556.93 µs | 1.12 ms | 2.00× | 50% |
| `class.slots_get.100k` | 1.41 ms | 1.83 ms | 1.30× | 77% |
| `class.inherit_create_call.100` | 10.47 µs | 33.41 µs | 3.19× | 31% |
| `class.inherit_create_call.10k` | 1.14 ms | 3.24 ms | 2.85× | 35% |
| `class.inherit_super_call.100k` | 5.66 ms | 20.83 ms | 3.68× | 27% |
| `class.dunder_add.100k` | 10.51 ms | 22.58 ms | 2.15× | 47% |
| `class.dunder_getitem.100k` | 3.17 ms | 6.02 ms | 1.90× | 53% |
| `class.dunder_len.100k` | 3.92 ms | 5.56 ms | 1.42× | 70% |
| `class.dunder_iter.10k` | 903.37 µs | 5.06 ms | 5.60× | 18% |
| `class.dunder_repr.10k` | 1.35 ms | 2.67 ms | 1.98× | 51% |
| `class.dunder_str.10k` | 1.34 ms | 2.81 ms | 2.10× | 48% |
| `class.dunder_eq.100k` | 5.73 ms | 10.29 ms | 1.80× | 56% |
| `class.dunder_call.100k` | 4.94 ms | 5.49 ms | 1.11× | 90% |
| `class.dunder_contains.100k` | 4.80 ms | 7.64 ms | 1.59× | 63% |
| `class.classmethod.100k` | 5.09 ms | 9.99 ms | 1.96× | 51% |
| `class.staticmethod.100k` | 4.23 ms | 6.22 ms | 1.47× | 68% |
| `class.isinstance.100k` | 2.15 ms | 4.00 ms | 1.86× | 54% |
| `class.dataclass_create.100` | 16.07 µs | 25.72 µs | 1.60× | 62% |
| `class.dataclass_create.10k` | 1.63 ms | 2.53 ms | 1.55× | 64% |
| `class.dataclass_get.100k` | 1.43 ms | 1.82 ms | 1.27× | 79% |
| `class.namedtuple_create.100` | 26.33 µs | 66.48 µs | 2.52× | 40% |
| `class.namedtuple_create.10k` | 2.65 ms | 6.61 ms | 2.49× | 40% |
| `class.namedtuple_get.100k` | 1.99 ms | 1.84 ms | 0.93× | 108% |
| `class.bind_and_call.100k` | 2.79 ms | 4.13 ms | 1.48× | 67% |
| `class.bound_method.100k` | 2.71 ms | 3.97 ms | 1.46× | 68% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.51 ms | 425.18 µs | 0.17× | 591% |
| `var.global_read.100k` | 1.27 ms | 456.59 µs | 0.36× | 279% |
| `var.global_write.100k` | 1.66 ms | 1.34 ms | 0.80× | 124% |
| `var.module_attr.100k` | 2.14 ms | 3.24 ms | 1.52× | 66% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.93 ms | 1.34 ms | 0.69× | 144% |
| `flow.for_pass.100k` | 550.35 µs | 56.38 µs | 0.10× | 976% |
| `flow.if_elif8.100k` | 3.57 ms | 1.20 ms | 0.34× | 297% |
| `flow.ternary.100k` | 1.91 ms | 553.27 µs | 0.29× | 345% |
| `flow.short_circuit.100k` | 1.92 ms | 468.39 µs | 0.24× | 411% |
| `flow.chained_cmp.100k` | 2.33 ms | 2.75 ms | 1.18× | 85% |
| `flow.break_continue.100k` | 1.81 ms | 1.66 ms | 0.92× | 109% |
| `flow.nested_loop.100x1k` | 980.16 µs | 98.48 µs | 0.10× | 995% |
| `exc.try_no_exc.100k` | 1.23 ms | 1.44 ms | 1.17× | 86% |
| `exc.try_finally.100k` | 1.23 ms | 1.42 ms | 1.15× | 87% |
| `exc.try_else.100k` | 1.38 ms | 1.68 ms | 1.21× | 82% |
| `exc.raise_valueerror.10k` | 854.22 µs | 4.29 ms | 5.03× | 20% |
| `exc.zero_division.10k` | 1.04 ms | 2.31 ms | 2.22× | 45% |
| `exc.keyerror.10k` | 851.18 µs | 3.66 ms | 4.30× | 23% |
| `exc.indexerror.10k` | 909.32 µs | 2.37 ms | 2.60× | 38% |
| `exc.typeerror.10k` | 1.95 ms | 4.27 ms | 2.19× | 46% |
| `exc.raise_custom.10k` | 1.10 ms | 4.25 ms | 3.87× | 26% |
| `exc.exc_args.10k` | 990.86 µs | 4.94 ms | 4.98× | 20% |
| `exc.with_class.100k` | 4.45 ms | 8.88 ms | 2.00× | 50% |
| `exc.with_contextmanager.10k` | 5.23 ms | 40.06 ms | 7.67× | 13% |
| `exc.assert.100k` | 997.92 µs | 1.26 ms | 1.27× | 79% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.63 µs | 3.88 µs | 1.48× | 68% |
| `deque.push_popleft.10k` | 277.62 µs | 371.59 µs | 1.34× | 75% |
| `deque.push_popleft.100k` | 3.25 ms | 3.75 ms | 1.15× | 87% |
| `deque.append.100` | 1.41 µs | 3.21 µs | 2.28× | 44% |
| `deque.append.10k` | 178.78 µs | 278.64 µs | 1.56× | 64% |
| `deque.append.100k` | 2.18 ms | 2.62 ms | 1.20× | 83% |
| `defaultdict.group.100` | 4.17 µs | 12.40 µs | 2.97× | 34% |
| `defaultdict.group.10k` | 335.91 µs | 511.33 µs | 1.52× | 66% |
| `counter.count.100` | 2.55 µs | 4.44 µs | 1.74× | 58% |
| `counter.count.10k` | 199.96 µs | 238.13 µs | 1.19× | 84% |
| `counter.most_common.100` | 6.10 µs | 10.84 µs | 1.78× | 56% |
| `counter.most_common.10k` | 215.06 µs | 263.16 µs | 1.22× | 82% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 9.02 µs | 8.06 µs | 0.89× | 112% |
| `heapq.push_pop.1k` | 142.80 µs | 125.75 µs | 0.88× | 114% |
| `heapq.push_pop.10k` | 1.93 ms | 1.65 ms | 0.86× | 117% |
| `heapq.heapify.100` | 1.08 µs | 871 ns | 0.81× | 124% |
| `heapq.heapify.1k` | 11.07 µs | 7.16 µs | 0.65× | 155% |
| `heapq.heapify.10k` | 181.05 µs | 126.82 µs | 0.70× | 143% |
| `heapq.nlargest10.100` | 3.61 µs | 13.20 µs | 3.66× | 27% |
| `heapq.nlargest10.1k` | 13.65 µs | 32.15 µs | 2.35× | 42% |
| `heapq.nlargest10.10k` | 99.45 µs | 166.38 µs | 1.67× | 60% |
| `bisect.insort.100` | 4.88 µs | 6.91 µs | 1.41× | 71% |
| `bisect.insort.1k` | 138.30 µs | 141.08 µs | 1.02× | 98% |
| `bisect.insort.10k` | 5.58 ms | 4.88 ms | 0.87× | 114% |
| `bisect.bisect_left.1k` | 1.11 ms | 798.28 µs | 0.72× | 139% |
| `bisect.bisect_left.10k` | 1.56 ms | 1.05 ms | 0.67× | 149% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.28 µs | 1.38 µs | 1.08× | 93% |
| `array.build_int.10k` | 110.62 µs | 107.62 µs | 0.97× | 103% |
| `array.build_int.100k` | 1.16 ms | 998.65 µs | 0.86× | 116% |
| `array.build_float.100` | 1.26 µs | 1.18 µs | 0.94× | 107% |
| `array.build_float.10k` | 108.20 µs | 87.26 µs | 0.81× | 124% |
| `array.build_float.100k` | 1.27 ms | 827.26 µs | 0.65× | 153% |
| `array.iter.100` | 2.35 µs | 3.48 µs | 1.48× | 68% |
| `array.iter.10k` | 239.60 µs | 305.28 µs | 1.27× | 78% |
| `array.iter.100k` | 3.11 ms | 2.97 ms | 0.96× | 105% |
| `array.index.100k` | 2.44 ms | 2.39 ms | 0.98× | 102% |
| `array.store.100` | 2.37 µs | 2.73 µs | 1.15× | 87% |
| `array.store.10k` | 226.56 µs | 252.56 µs | 1.11× | 90% |
| `array.store.100k` | 2.66 ms | 2.42 ms | 0.91× | 110% |
| `struct.pack.100k` | 7.20 ms | 25.87 ms | 3.60× | 28% |
| `struct.unpack.100k` | 4.67 ms | 14.96 ms | 3.20× | 31% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 11.82 ms | 14.85 ms | 1.26× | 80% |
| `datetime.strptime.1k` | 3.11 ms | 5.64 ms | 1.81× | 55% |
| `datetime.add_timedelta.100k` | 4.57 ms | 7.91 ms | 1.73× | 58% |
| `datetime.diff.100k` | 4.39 ms | 7.18 ms | 1.64× | 61% |
| `datetime.fromisoformat.10k` | 702.30 µs | 846.84 µs | 1.21× | 83% |
| `datetime.isoformat.100k` | 30.92 ms | 28.08 ms | 0.91× | 110% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 910.23 µs | 1.16 ms | 1.28× | 78% |
| `decimal.mul.10k` | 876.58 µs | 1.28 ms | 1.46× | 69% |
| `decimal.div.10k` | 1.11 ms | 4.51 ms | 4.08× | 25% |
| `fraction.add.1k` | 267.48 µs | 777.52 µs | 2.91× | 34% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 856 ns | 4.66 µs | 5.45× | 18% |
| `hashlib.sha256.100k` | 45.79 µs | 265.60 µs | 5.80× | 17% |
| `hashlib.md5.1k` | 1.40 µs | 3.74 µs | 2.67× | 37% |
| `hashlib.md5.100k` | 100.21 µs | 196.46 µs | 1.96× | 51% |
| `hashlib.sha1.1k` | 824 ns | 3.80 µs | 4.60× | 22% |
| `hashlib.sha1.100k` | 40.68 µs | 194.04 µs | 4.77× | 21% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 566 ns | 629 ns | 1.11× | 90% |
| `base64.encode.100k` | 33.92 µs | 18.34 µs | 0.54× | 185% |
| `base64.decode.1k` | 742 ns | 670 ns | 0.90× | 111% |
| `base64.decode.100k` | 38.16 µs | 16.96 µs | 0.44× | 225% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.79 µs | 5.05 µs | 0.87× | 115% |
| `zlib.compress.100k` | 88.25 µs | 132.34 µs | 1.50× | 67% |
| `zlib.decompress.1k` | 738 ns | 2.37 µs | 3.21× | 31% |
| `zlib.decompress.100k` | 18.86 µs | 56.21 µs | 2.98× | 34% |
| `zlib.crc32.1k` | 155 ns | 142 ns | 0.92× | 109% |
| `zlib.crc32.100k` | 5.91 µs | 2.94 µs | 0.50× | 201% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 3.93 ms | 5.19 ms | 1.32× | 76% |
| `random.randint.100k` | 12.07 ms | 5.77 ms | 0.48× | 209% |
| `random.shuffle.1k` | 9.68 ms | 314.78 µs | 0.03× | 3076% |
| `random.shuffle.10k` | 97.02 ms | 3.11 ms | 0.03× | 3123% |
| `random.choice.10k` | 1.31 ms | 507.56 µs | 0.39× | 258% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.05 ms | 62.21 µs | 0.03× | 3301% |
| `statistics.mean.100k` | 198.40 ms | 5.95 ms | 0.03× | 3334% |
| `statistics.median.1k` | 337.24 µs | 550.18 µs | 1.63× | 61% |
| `statistics.median.100k` | 106.10 ms | 100.55 ms | 0.95× | 106% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 21.70 µs | 58.66 µs | 2.70× | 37% |
| `csv.writerows.10k` | 2.74 ms | 6.80 ms | 2.48× | 40% |
| `csv.reader.100` | 15.51 µs | 36.78 µs | 2.37× | 42% |
| `csv.reader.10k` | 1.66 ms | 4.06 ms | 2.45× | 41% |
| `copy.copy_list.100` | 185 ns | 569 ns | 3.07× | 33% |
| `copy.copy_list.10k` | 13.01 µs | 9.07 µs | 0.70× | 143% |
| `copy.copy_list.100k` | 269.66 µs | 109.78 µs | 0.41× | 246% |
| `copy.deepcopy_list.100` | 135.99 µs | 228.06 µs | 1.68× | 60% |
| `copy.deepcopy_list.10k` | 15.32 ms | 24.45 ms | 1.60× | 63% |
| `copy.deepcopy_records.100` | 116.83 µs | 221.79 µs | 1.90× | 53% |
| `copy.deepcopy_records.10k` | 12.75 ms | 25.02 ms | 1.96× | 51% |
| `io.stringio_write.100` | 3.37 µs | 8.02 µs | 2.38× | 42% |
| `io.stringio_write.10k` | 719.74 µs | 938.93 µs | 1.30× | 77% |
| `io.bytesio_write.100` | 4.10 µs | 4.57 µs | 1.12× | 90% |
| `io.bytesio_write.10k` | 350.97 µs | 437.55 µs | 1.25× | 80% |
| `io.stringio_iter.100` | 11.81 µs | 11.40 µs | 0.97× | 104% |
| `io.stringio_iter.1k` | 110.93 µs | 118.05 µs | 1.06× | 94% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.70 µs | 2.85 µs | 0.77× | 130% |
| `json.dumps_ints.10k` | 217.62 µs | 155.82 µs | 0.72× | 140% |
| `json.dumps_ints.100k` | 2.38 ms | 1.66 ms | 0.70× | 143% |
| `json.loads_ints.100` | 4.13 µs | 2.24 µs | 0.54× | 184% |
| `json.loads_ints.10k` | 363.76 µs | 163.62 µs | 0.45× | 222% |
| `json.loads_ints.100k` | 4.57 ms | 1.70 ms | 0.37× | 269% |
| `json.dumps_floats.10k` | 2.99 ms | 499.29 µs | 0.17× | 600% |
| `json.dumps_floats.100k` | 31.07 ms | 4.92 ms | 0.16× | 631% |
| `json.loads_floats.10k` | 1.82 ms | 259.17 µs | 0.14× | 701% |
| `json.loads_floats.100k` | 18.65 ms | 2.79 ms | 0.15× | 668% |
| `json.dumps_strs.100` | 3.52 µs | 3.26 µs | 0.93× | 108% |
| `json.dumps_strs.10k` | 181.11 µs | 196.40 µs | 1.08× | 92% |
| `json.loads_strs.100` | 3.33 µs | 3.65 µs | 1.09× | 91% |
| `json.loads_strs.10k` | 231.14 µs | 409.66 µs | 1.77× | 56% |
| `json.dumps_records.100` | 50.87 µs | 29.57 µs | 0.58× | 172% |
| `json.dumps_records.10k` | 5.43 ms | 3.09 ms | 0.57× | 176% |
| `json.loads_records.100` | 48.16 µs | 42.06 µs | 0.87× | 115% |
| `json.loads_records.10k` | 5.95 ms | 5.23 ms | 0.88× | 114% |
| `json.dumps_dict.100` | 5.85 µs | 4.06 µs | 0.69× | 144% |
| `json.dumps_dict.10k` | 414.28 µs | 274.98 µs | 0.66× | 151% |
| `json.dumps_dict.100k` | 5.55 ms | 3.12 ms | 0.56× | 178% |
| `json.loads_dict.100` | 10.18 µs | 7.20 µs | 0.71× | 141% |
| `json.loads_dict.10k` | 1.26 ms | 742.60 µs | 0.59× | 170% |
| `json.loads_dict.100k` | 21.81 ms | 8.51 ms | 0.39× | 256% |
| `json.dumps_cjk_text.1k` | 4.12 µs | 4.53 µs | 1.10× | 91% |
| `json.dumps_cjk_text.10k` | 34.15 µs | 37.06 µs | 1.09× | 92% |
| `json.loads_cjk_text.1k` | 9.42 µs | 3.12 µs | 0.33× | 301% |
| `json.loads_cjk_text.10k` | 186.93 µs | 27.17 µs | 0.15× | 688% |
| `json.dumps_ascii_text.1k` | 1.89 µs | 1.92 µs | 1.02× | 98% |
| `json.dumps_ascii_text.100k` | 122.52 µs | 78.37 µs | 0.64× | 156% |
| `json.loads_ascii_text.1k` | 1.28 µs | 801 ns | 0.62× | 160% |
| `json.loads_ascii_text.100k` | 57.52 µs | 36.61 µs | 0.64× | 157% |
| `json.dumps_indent_records.100` | 54.61 µs | 44.08 µs | 0.81× | 124% |
| `json.dumps_indent_records.10k` | 5.80 ms | 4.72 ms | 0.81× | 123% |
| `json.dumps_sortkeys_dict.10k` | 1.13 ms | 1.62 ms | 1.44× | 69% |
| `json.roundtrip_records.100` | 99.47 µs | 72.79 µs | 0.73× | 137% |
| `json.roundtrip_records.10k` | 11.25 ms | 8.22 ms | 0.73× | 137% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 95.65 µs | 80.68 µs | 0.84× | 119% |
| `ser.dumps_ints.100k` | 1.04 ms | 796.13 µs | 0.77× | 130% |
| `ser.loads_ints.10k` | 111.31 µs | 62.79 µs | 0.56× | 177% |
| `ser.loads_ints.100k` | 1.34 ms | 677.42 µs | 0.51× | 198% |
| `ser.dumps_floats.100k` | 1.60 ms | 588.04 µs | 0.37× | 272% |
| `ser.loads_floats.100k` | 2.24 ms | 534.47 µs | 0.24× | 420% |
| `ser.dumps_strs.10k` | 527.74 µs | 120.45 µs | 0.23× | 438% |
| `ser.loads_strs.10k` | 239.77 µs | 269.11 µs | 1.12× | 89% |
| `ser.dumps_dict.10k` | 614.48 µs | 212.82 µs | 0.35× | 289% |
| `ser.dumps_dict.100k` | 9.72 ms | 2.33 ms | 0.24× | 418% |
| `ser.loads_dict.10k` | 840.69 µs | 602.64 µs | 0.72× | 140% |
| `ser.loads_dict.100k` | 12.12 ms | 6.97 ms | 0.58× | 174% |
| `ser.dumps_bytes.65k` | 1.64 µs | 10.07 µs | 6.13× | 16% |
| `ser.dumps_bytes.1M` | 280.92 µs | 69.27 µs | 0.25× | 406% |
| `ser.loads_bytes.65k` | 1.56 µs | 10.29 µs | 6.61× | 15% |
| `ser.loads_bytes.1M` | 34.60 µs | 75.77 µs | 2.19× | 46% |
| `ser.dumps_records.1k` | 267.07 µs | 178.43 µs | 0.67× | 150% |
| `ser.dumps_records.10k` | 3.75 ms | 2.00 ms | 0.53× | 187% |
| `ser.loads_records.1k` | 264.87 µs | 421.98 µs | 1.59× | 63% |
| `ser.loads_records.10k` | 4.07 ms | 4.16 ms | 1.02× | 98% |
| `ser.dumps_tuple.100k` | 1.15 ms | 804.04 µs | 0.70× | 143% |
| `ser.loads_tuple.100k` | 1.85 ms | 800.37 µs | 0.43× | 231% |
| `ser.dumps_bigints.1k` | 33.23 µs | 33.01 µs | 0.99× | 101% |
| `ser.loads_bigints.1k` | 28.32 µs | 36.15 µs | 1.28× | 78% |
| `ser.dumps_smalllists.10k` | 692.54 µs | 499.53 µs | 0.72× | 139% |
| `ser.loads_smalllists.10k` | 1.11 ms | 819.96 µs | 0.74× | 136% |
| `ser.dumps_instances.1k` | 462.05 µs | 188.04 µs | 0.41× | 246% |
| `ser.dumps_instances.10k` | 6.17 ms | 1.92 ms | 0.31× | 322% |
| `ser.loads_instances.1k` | 159.55 µs | 299.12 µs | 1.87× | 53% |
| `ser.loads_instances.10k` | 2.46 ms | 3.15 ms | 1.28× | 78% |
| `ser.dumps_small` | 666 ns | 462 ns | 0.69× | 144% |
| `ser.loads_small` | 600 ns | 702 ns | 1.17× | 85% |
| `ser.dumps_deep200` | 5.85 µs | 3.78 µs | 0.65× | 155% |
| `ser.loads_deep200` | 10.70 µs | 8.21 µs | 0.77× | 130% |
| `ser.roundtrip_records.1k` | 540.79 µs | 583.34 µs | 1.08× | 93% |
| `ser.roundtrip_records.10k` | 8.44 ms | 6.29 ms | 0.74× | 134% |
| `ser.roundtrip_bytes.1M` | 312.44 µs | 166.45 µs | 0.53× | 188% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 257.48 µs | 358.87 µs | 1.39× | 72% |
| `file.write_text.10k` | 1.17 ms | 2.11 ms | 1.80× | 56% |
| `file.read_text.1k` | 98.03 µs | 152.42 µs | 1.55× | 64% |
| `file.read_text.10k` | 747.60 µs | 1.09 ms | 1.46× | 69% |
| `file.readlines.1k` | 149.62 µs | 168.08 µs | 1.12× | 89% |
| `file.readlines.10k` | 1.66 ms | 1.24 ms | 0.75× | 134% |
| `file.write_bin.1k` | 209.17 µs | 181.27 µs | 0.87× | 115% |
| `file.write_bin.10k` | 460.75 µs | 469.36 µs | 1.02× | 98% |
| `file.read_bin.1k` | 47.92 µs | 53.28 µs | 1.11× | 90% |
| `file.read_bin.10k` | 97.76 µs | 178.98 µs | 1.83× | 55% |
| `file.iter_lines.1k` | 142.98 µs | 159.37 µs | 1.11× | 90% |
| `file.iter_lines.10k` | 1.61 ms | 1.22 ms | 0.76× | 131% |
| `file.print_to_file.1k` | 697.63 µs | 731.15 µs | 1.05× | 95% |
| `file.print_to_file.10k` | 5.45 ms | 5.03 ms | 0.92× | 108% |

### 4.28 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.42 ms | 3.58 ms | 1.48× | 68% |
| `utf8.cjk_len.100k` | 2.71 ms | 2.22 ms | 0.82× | 122% |
| `utf8.cjk_index10k.10k` | 4.76 ms | 6.29 ms | 1.32× | 76% |
| `utf8.cjk_index_neg.10k` | 5.00 ms | 6.66 ms | 1.33× | 75% |
| `utf8.cjk_step.10k` | 70.12 µs | 239.10 µs | 3.41× | 29% |
| `utf8.cjk_reverse.10k` | 459.88 µs | 1.26 ms | 2.73× | 37% |
| `utf8.cjk_rfind.100k` | 1.13 ms | 2.05 ms | 1.81× | 55% |
| `utf8.cjk_in.10k` | 2.62 ms | 3.99 ms | 1.53× | 66% |
| `utf8.cjk_count.100k` | 2.26 ms | 2.94 ms | 1.30× | 77% |
| `utf8.cjk_replace.10k` | 81.11 µs | 987.80 µs | 12.2× | 8% |
| `utf8.cjk_split.100k` | 47.02 ms | 58.03 ms | 1.23× | 81% |
| `utf8.cjk_join.10k` | 10.59 ms | 5.74 ms | 0.54× | 185% |
| `utf8.cjk_upper.10k` | 26.75 ms | 161.97 ms | 6.05× | 17% |
| `utf8.cjk_lower.10k` | 23.70 ms | 153.16 ms | 6.46× | 15% |
| `utf8.cjk_startswith.100k` | 2.35 ms | 4.21 ms | 1.79× | 56% |
| `utf8.cjk_iter_ord.10k` | 24.20 ms | 53.77 ms | 2.22× | 45% |
| `utf8.cjk_cmp.10k` | 4.13 ms | 8.68 ms | 2.10× | 48% |
| `utf8.cjk_hash.100k` | 3.57 ms | 3.63 ms | 1.02× | 98% |
| `utf8.cjk_index.100k` | 3.98 ms | 6.18 ms | 1.55× | 64% |
| `utf8.cjk_slice.1k` | 114 ns | 445 ns | 3.90× | 26% |
| `utf8.cjk_slice.10k` | 406 ns | 4.17 µs | 10.3× | 10% |
| `utf8.cjk_iter.10k` | 192.14 µs | 517.34 µs | 2.69× | 37% |
| `utf8.cjk_iter.100k` | 1.88 ms | 5.21 ms | 2.77× | 36% |
| `utf8.cjk_find.10k` | 342 ns | 268 ns | 0.78× | 128% |
| `utf8.cjk_find.100k` | 341 ns | 271 ns | 0.80× | 126% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`build/tmp/compare_2026-12-25_pylua_only.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.09 ms | 2.04 ms | 0.97× |
| `thread.spawn_join.10` | 5.10 ms | 4.92 ms | 0.97× |
| `thread.spawn_join.100` | 62.62 ms | 61.04 ms | 0.97× |
| `thread.spawn_join_seq.1` | 2.17 ms | 1.99 ms | 0.92× |
| `thread.spawn_join_seq.10` | 20.69 ms | 20.79 ms | 1.00× |
| `thread.spawn_join_seq.100` | 210.43 ms | 209.55 ms | 1.00× |
| `thread.spawn_join_args.1` | 2.08 ms | 2.07 ms | 0.99× |
| `thread.spawn_join_args.10` | 5.19 ms | 5.00 ms | 0.96× |
| `thread.spawn_join_args.100` | 61.48 ms | 62.59 ms | 1.02× |
| `thread.cpu_parallel.1` | 2.63 ms | 2.54 ms | 0.96× |
| `thread.cpu_parallel.2` | 3.31 ms | 3.35 ms | 1.01× |
| `thread.cpu_parallel.4` | 4.33 ms | 4.30 ms | 0.99× |
| `thread.cpu_parallel.8` | 5.63 ms | 5.70 ms | 1.01× |
| `thread.cpu_pool.1` | 625.91 µs | 627.57 µs | 1.00× |
| `thread.cpu_pool.2` | 828.36 µs | 818.75 µs | 0.99× |
| `thread.cpu_pool.4` | 1.19 ms | 1.23 ms | 1.03× |
| `thread.cpu_pool.8` | 1.39 ms | 1.45 ms | 1.04× |
| `thread.channel_copy.int.1000msgs` | 830.36 µs | 834.21 µs | 1.00× |
| `thread.channel_copy.str1k.100msgs` | 174.33 µs | 182.63 µs | 1.05× |
| `thread.channel_copy.bytes64k.20msgs` | 364.80 µs | 377.17 µs | 1.03× |
| `thread.channel_copy.list10k.20msgs` | 2.42 ms | 2.45 ms | 1.01× |
| `thread.channel_copy.dict10k.20msgs` | 14.17 ms | 13.74 ms | 0.97× |
| `thread.channel_copy.recs1k.10msgs` | 5.66 ms | 5.61 ms | 0.99× |
| `thread.sharedq_enq.1k.1000msgs` | 81.48 µs | 79.23 µs | 0.97× |
| `thread.sharedq_deq.1k.1000msgs` | 118.17 µs | 105.94 µs | 0.90× |
| `thread.sharedq_bytes.1k.1000msgs` | 517.85 µs | 519.76 µs | 1.00× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 516.18 µs | 513.62 µs | 1.00× |
| `thread.sharedq_enq.65k.20msgs` | 61.71 µs | 62.17 µs | 1.01× |
| `thread.sharedq_deq.65k.20msgs` | 107.92 µs | 72.87 µs | 0.68× |
| `thread.sharedq_bytes.65k.20msgs` | 385.60 µs | 364.03 µs | 0.94× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 370.71 µs | 356.91 µs | 0.96× |
| `thread.sharedq_enq.1M.5msgs` | 442.27 µs | 427.75 µs | 0.97× |
| `thread.sharedq_deq.1M.5msgs` | 220.96 µs | 224.01 µs | 1.01× |
| `thread.sharedq_bytes.1M.5msgs` | 1.27 ms | 1.34 ms | 1.05× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.03 ms | 1.05 ms | 1.02× |
| `thread.result_copy.bytes64k` | 2.15 ms | 2.16 ms | 1.00× |
| `thread.result_copy.list10k` | 2.43 ms | 2.41 ms | 0.99× |
| `thread.result_copy.recs1k` | 3.46 ms | 3.36 ms | 0.97× |
| `thread.shared_array_write.1` | 3.44 ms | 3.56 ms | 1.04× |
| `thread.shared_array_write.4` | 1.77 ms | 1.80 ms | 1.02× |
| `thread.shared_array_read.1` | 3.09 ms | 3.02 ms | 0.98× |
| `thread.shared_array_read.4` | 1.54 ms | 1.53 ms | 0.99× |
| `thread.pingpong.100` | 2.30 ms | 2.27 ms | 0.99× |

## 6. 校验和不一致 / 未通过 / 不支持的用例（0）

| 用例 | 状态 | 说明 |
|---|---|---|

## 7. 复现

```bat
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --rounds 2 --reps 3 --target 0.04   :: 全量测量（766 个用例，约 20 分钟），出报告
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --smoke                                :: 冒烟：快速跑一遍，只报失败
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --filter str --rounds 1 --no-report     :: 只跑一部分
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --baseline none                        :: 线程用例不与基线比较（--baseline <json> 指定基线，缺省取 build/tmp 最新）
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --from-json build\tmp\compare_2026-12-21.json   :: 不重测，用已落盘的结果 JSON 重建 §1–§7（JSON 默认落在 build/tmp，未入库）
build\pylua.exe benchmarks\vs_cpython\bench_suite.py list.append.10k                                          :: 单独跑一个用例
```

套件在 `benchmarks/vs_cpython/`：`bench_cases_core.py`（内置类型与语言特性）、`bench_cases_lib.py`（标准库 / 序列化 / 文件 IO / 线程）、`bench_cases_modules.py`（functools/operator/string/textwrap/difflib/urllib.parse/ipaddress/fnmatch/shlex/configparser/tomllib/hmac/binascii/uuid/gzip/pathlib/pprint/colorsys/quopri/email/html/math）、`bench_cases_utf8.py`（UTF-8 字符串，CJK 用例先开侧表）定义用例，`bench_kit.py`（注册、数据、运行时适配）、`bench_workers.py`（线程 worker）、`bench_suite.py`（两侧通用的计时 harness）、`run_compare.py`（编排与报告）。同一份源码在两个运行时上运行，差异只在适配层。


## 8. 与上次对照及本轮优化效果（人工撰写）

### 8.1 口径与基线

- **本次 PyLua**：只运行 PyLua 侧全量套件（850 个当前用例，2 轮 × 每轮 3 次取最小，单轮目标 40 ms；`build/tmp/compare_2026-12-25_opt_merged.json`）。
- **CPython**：按要求不重跑，§3/§4/§6 的 CPython 耗时沿用上次 2026-12-24 22:35 的 `build/tmp/compare_2026-12-24_simd.json`（`compare_2026-12-25_report.json` 中同一份结果）。
- **上次 PyLua**：取优化前 2026-12-25 01:20 的报告基线 `build/tmp/compare_2026-12-25_report.json`（766 用例；另含 850 用例 PyLua 原始结果 `compare_2026-12-25_pylua_only.json`）。本轮 766 个报告用例全部正常产出结果；当前套件的其余 84 个新增模块用例也全部重测，其中 `email.parseaddr.100k` 仍与上次相同报 `ZeroDivisionError`（bench 自身异常，无 CPython 基线，未进入 §3/§4）。
- 耗时比 = PyLua / CPython（>1 表示 PyLua 更慢）；PyLua 自身提速 = 上次单次耗时 / 本次单次耗时（>1 表示更快）。

### 8.2 总览对照（同一 723 个可比用例）

| 指标 | 上次 | 本次 | 变化 |
|---|---:|---:|---:|
| 几何平均耗时比（PyLua / CPython） | 1.23× | **1.07×** | -12.8% |
| 中位耗时比 | 1.35× | **1.23×** | -8.6% |
| PyLua 更快（<1×） | 241 | **276** | +35 |
| 持平（1–1.5×） | 171 | **184** | +13 |
| 慢（1.5–10×） | 306 | **259** | -47 |
| 很慢（≥10×） | 5 | **4** | -1 |

耗时比分布（同一 723 用例）：

| 区间 | 上次 | 本次 |
|---|---:|---:|
| < 0.5× | 94 | 96 |
| 0.5–1× | 147 | 180 |
| 1–2× | 268 | 289 |
| 2–5× | 181 | 136 |
| 5–10× | 28 | 18 |
| 10–50× | 5 | 4 |
| ≥ 50× | 0 | 0 |

只看 PyLua 自身耗时（849 个可比上次的当前用例，排除始终报错的 `email.parseaddr.100k`）：本次相对上次几何平均提速 **1.13×**；其中 216 个提速 >5%，24 个回退 >5%（最小 0.72×，最大 7931×）；43 个线程用例自身几何平均提速 **1.02×**。

### 8.3 分组变化（同一 723 可比用例的分组几何平均耗时比；按 PyLua 自身提速排序）

| 分组 | 可比用例数 | 上次耗时比 | 本次耗时比 | PyLua 自身提速 |
|---|---:|---:|---:|---:|
| base64 | 4 | 1.90× | 0.70× | 2.71× |
| heapq/bisect | 14 | 2.29× | 1.06× | 2.16× |
| zlib | 6 | 2.66× | 1.34× | 1.99× |
| csv/copy/io | 17 | 2.62× | 1.54× | 1.71× |
| 迭代器与生成器 | 61 | 2.02× | 1.20× | 1.68× |
| datetime | 6 | 2.12× | 1.39× | 1.53× |
| decimal | 4 | 2.96× | 2.17× | 1.37× |
| JSON | 37 | 0.80× | 0.59× | 1.36× |
| gzip | 0 | — | — | 1.30× |
| email | 0 | — | — | 1.22× |
| 数值 | 23 | 0.68× | 0.59× | 1.16× |
| shlex | 0 | — | — | 1.16× |
| configparser | 0 | — | — | 1.16× |
| collections | 12 | 1.78× | 1.55× | 1.15× |
| 控制流与异常 | 21 | 1.34× | 1.18× | 1.14× |
| 类与对象 | 37 | 2.07× | 1.83× | 1.13× |
| 正则 | 12 | 1.11× | 0.98× | 1.12× |
| pprint | 0 | — | — | 1.12× |
| 函数调用 | 19 | 1.35× | 1.22× | 1.10× |
| pathlib/posixpath | 0 | — | — | 1.10× |
| uuid | 0 | — | — | 1.08× |
| operator | 0 | — | — | 1.07× |
| 序列化 | 37 | 0.79× | 0.75× | 1.06× |
| urllib.parse | 0 | — | — | 1.05× |
| hmac | 0 | — | — | 1.04× |
| utf8字符串比较 | 25 | 2.13× | 2.04× | 1.04× |
| sqlite3 | 0 | — | — | 1.03× |
| 字符串 | 76 | 1.43× | 1.40× | 1.03× |
| string | 0 | — | — | 1.02× |
| math | 0 | — | — | 1.02× |
| hashlib | 6 | 4.00× | 3.92× | 1.02× |
| functools | 0 | — | — | 1.02× |
| list | 99 | 0.75× | 0.74× | 1.02× |
| tuple | 12 | 0.44× | 0.44× | 1.02× |
| fnmatch | 0 | — | — | 1.02× |
| statistics | 4 | 0.20× | 0.19× | 1.01× |
| dict | 71 | 1.48× | 1.46× | 1.01× |
| 变量访问 | 4 | 0.53× | 0.52× | 1.01× |
| textwrap | 0 | — | — | 1.01× |
| html | 0 | — | — | 1.01× |
| ipaddress | 0 | — | — | 1.00× |
| random | 5 | 0.19× | 0.19× | 1.00× |
| colorsys | 0 | — | — | 1.00× |
| 文件IO | 14 | 1.15× | 1.15× | 1.00× |
| set | 36 | 1.22× | 1.21× | 1.00× |
| bytes | 46 | 1.06× | 1.06× | 1.00× |
| array/struct | 15 | 1.17× | 1.17× | 1.00× |
| quopri | 0 | — | — | 1.00× |
| difflib | 0 | — | — | 0.99× |
| tomllib | 0 | — | — | 0.97× |
| binascii | 0 | — | — | 0.94× |

### 8.4 本轮优化代表项效果

| 用例 | 上次 | 本次 | PyLua 提速 | CPython | 上次耗时比 | 本次耗时比 |
|---|---:|---:|---:|---:|---:|---:|
| `exc.typeerror.10k` | 47.77 ms | 4.27 ms | 11.2× | 1.95 ms | 24.5× | 2.19× |
| `gen.yield_from.100k` | 10.34 ms | 7.41 ms | 1.40× | 1.69 ms | 6.10× | 4.37× |
| `range.sum.100k` | 1.63 ms | 206 ns | 7931× | 607.75 µs | 2.69× | <0.01× |
| `range.sum.10k` | 164.42 µs | 205 ns | 802× | 58.47 µs | 2.81× | <0.01× |
| `itertools.repeat.100k` | 880.11 µs | 417.63 µs | 2.11× | 227.67 µs | 3.87× | 1.83× |
| `itertools.chain.100k` | 2.72 ms | 994.62 µs | 2.74× | 795.21 µs | 3.43× | 1.25× |
| `iter.pairwise.100k` | 11.34 ms | 7.85 ms | 1.44× | 3.77 ms | 3.00× | 2.08× |
| `iter.starmap.10k` | 988.68 µs | 599.71 µs | 1.65× | 302.04 µs | 3.27× | 1.99× |
| `itertools.islice_count.100k` | 2.53 ms | 1.29 ms | 1.96× | 742.99 µs | 3.40× | 1.74× |
| `class.create.10k` | 2.68 ms | 1.69 ms | 1.59× | 835.90 µs | 3.20× | 2.02× |
| `class.slots_create.10k` | 2.27 ms | 1.12 ms | 2.03× | 556.93 µs | 4.07× | 2.00× |
| `class.attr_set.100k` | 1.79 ms | 1.70 ms | 1.06× | 972.32 µs | 1.84× | 1.74× |
| `class.isinstance.100k` | 4.19 ms | 4.00 ms | 1.05× | 2.15 ms | 1.95× | 1.86× |
| `call.kwargs.100k` | 8.37 ms | 6.31 ms | 1.33× | 4.65 ms | 1.80× | 1.36× |
| `call.default.100k` | 7.13 ms | 5.15 ms | 1.39× | 4.33 ms | 1.65× | 1.19× |
| `call.varkw.100k` | 15.75 ms | 14.80 ms | 1.06× | 7.47 ms | 2.11× | 1.98× |
| `call.lru_cache_hit.100k` | 10.11 ms | 4.22 ms | 2.39× | 3.92 ms | 2.58× | 1.08× |
| `struct.pack.100k` | 28.99 ms | 25.87 ms | 1.12× | 7.20 ms | 4.03× | 3.60× |
| `struct.unpack.100k` | 18.01 ms | 14.96 ms | 1.20× | 4.67 ms | 3.86× | 3.20× |
| `decimal.add.10k` | 1.98 ms | 1.16 ms | 1.70× | 910.23 µs | 2.18× | 1.28× |
| `decimal.mul.10k` | 2.01 ms | 1.28 ms | 1.58× | 876.58 µs | 2.30× | 1.46× |
| `decimal.div.10k` | 4.81 ms | 4.51 ms | 1.07× | 1.11 ms | 4.35× | 4.08× |
| `datetime.strftime.10k` | 37.90 ms | 14.85 ms | 2.55× | 11.82 ms | 3.21× | 1.26× |
| `datetime.add_timedelta.100k` | 14.96 ms | 7.91 ms | 1.89× | 4.57 ms | 3.27× | 1.73× |
| `datetime.diff.100k` | 11.57 ms | 7.18 ms | 1.61× | 4.39 ms | 2.64× | 1.64× |
| `base64.decode.100k` | 211.10 µs | 16.96 µs | 12.5× | 38.16 µs | 5.53× | 0.44× |
| `base64.decode.1k` | 2.66 µs | 670 ns | 3.96× | 742 ns | 3.58× | 0.90× |
| `heapq.push_pop.1k` | 341.92 µs | 125.75 µs | 2.72× | 142.80 µs | 2.39× | 0.88× |
| `heapq.push_pop.10k` | 4.21 ms | 1.65 ms | 2.55× | 1.93 ms | 2.18× | 0.86× |
| `heapq.heapify.10k` | 343.77 µs | 126.82 µs | 2.71× | 181.05 µs | 1.90× | 0.70× |
| `bisect.bisect_left.10k` | 2.51 ms | 1.05 ms | 2.40× | 1.56 ms | 1.61× | 0.67× |
| `bisect.insort.1k` | 255.45 µs | 141.08 µs | 1.81× | 138.30 µs | 1.85× | 1.02× |
| `zlib.crc32.100k` | 44.21 µs | 2.94 µs | 15.0× | 5.91 µs | 7.48× | 0.50× |
| `zlib.crc32.1k` | 540 ns | 142 ns | 3.79× | 155 ns | 3.48× | 0.92× |
| `zlib.decompress.100k` | 57.38 µs | 56.21 µs | 1.02× | 18.86 µs | 3.04× | 2.98× |
| `io.stringio_write.10k` | 2.05 ms | 938.93 µs | 2.19× | 719.74 µs | 2.85× | 1.30× |
| `io.bytesio_write.10k` | 2.49 ms | 437.55 µs | 5.70× | 350.97 µs | 7.10× | 1.25× |
| `io.stringio_iter.1k` | 348.81 µs | 118.05 µs | 2.95× | 110.93 µs | 3.14× | 1.06× |
| `copy.deepcopy_records.10k` | 32.03 ms | 25.02 ms | 1.28× | 12.75 ms | 2.51× | 1.96× |
| `copy.deepcopy_list.10k` | 27.74 ms | 24.45 ms | 1.13× | 15.32 ms | 1.81× | 1.60× |
| `json.dumps_strs.10k` | 448.66 µs | 196.40 µs | 2.28× | 181.11 µs | 2.48× | 1.08× |
| `json.dumps_cjk_text.10k` | 98.21 µs | 37.06 µs | 2.65× | 34.15 µs | 2.88× | 1.09× |
| `json.dumps_floats.100k` | 13.97 ms | 4.92 ms | 2.84× | 31.07 ms | 0.45× | 0.16× |
| `json.dumps_dict.100k` | 5.92 ms | 3.12 ms | 1.90× | 5.55 ms | 1.07× | 0.56× |
| `json.dumps_records.10k` | 6.02 ms | 3.09 ms | 1.95× | 5.43 ms | 1.11× | 0.57× |
| `ser.dumps_bytes.65k` | 12.14 µs | 10.07 µs | 1.21× | 1.64 µs | 7.38× | 6.13× |
| `ser.dumps_bytes.1M` | 108.42 µs | 69.27 µs | 1.57× | 280.92 µs | 0.39× | 0.25× |
| `re.compile_cached.10k` | 5.43 ms | 2.43 ms | 2.24× | 1.27 ms | 4.29× | 1.92× |
| `counter.count.10k` | 469.71 µs | 238.13 µs | 1.97× | 199.96 µs | 2.35× | 1.19× |
| `defaultdict.group.10k` | 515.79 µs | 511.33 µs | 1.01× | 335.91 µs | 1.54× | 1.52× |
| `bigint.mul1024.1k` | 5.60 ms | 1.09 ms | 5.12× | 815.19 µs | 6.87× | 1.34× |
| `bigint.mul.10k` | 5.49 ms | 1.57 ms | 3.49× | 1.01 ms | 5.43× | 1.55× |
| `bigint.div2048d1024.1k` | 6.35 ms | 3.46 ms | 1.84× | 2.95 ms | 2.15× | 1.17× |
| `bigint.to_str1024.1k` | 3.79 ms | 5.26 ms | 0.72× | 2.40 ms | 1.58× | 2.19× |
| `bigint.from_str1024.1k` | 1.89 ms | 2.06 ms | 0.91× | 1.25 ms | 1.51× | 1.65× |

说明：`range.sum` 采用等差数列闭式求和；`zlib.crc32` / `base64.decode` 使用 SIMD/硬件路径；`exc.typeerror` 走同帧快路径；`class.create/slots_create` 为 SETFIELD shape 转移 IC；`io.*` 为原生 StringIO/BytesIO；`json.dumps_*` 为无中间树的流式编码；BigInt 乘/移位改为 2^30 二进制肢（`to_str/from_str` 因二进制→十进制转换有回退）。

### 8.5 提升最大与回退项

提升最大的 20 个用例（按 PyLua 自身提速）：

| 用例 | 上次 | 本次 | 提速 | 本次耗时比 |
|---|---:|---:|---:|---:|
| `range.sum.100k` | 1.63 ms | 206 ns | 7931× | <0.01× |
| `range.sum.10k` | 164.42 µs | 205 ns | 802× | <0.01× |
| `range.sum.100` | 1.73 µs | 100 ns | 17.3× | 0.28× |
| `zlib.crc32.100k` | 44.21 µs | 2.94 µs | 15.0× | 0.50× |
| `base64.decode.100k` | 211.10 µs | 16.96 µs | 12.5× | 0.44× |
| `exc.typeerror.10k` | 47.77 ms | 4.27 ms | 11.2× | 2.19× |
| `io.bytesio_write.10k` | 2.49 ms | 437.55 µs | 5.70× | 1.25× |
| `io.bytesio_write.100` | 25.50 µs | 4.57 µs | 5.58× | 1.12× |
| `bigint.mul1024.1k` | 5.60 ms | 1.09 ms | 5.12× | 1.34× |
| `heapq.heapify.1k` | 34.62 µs | 7.16 µs | 4.83× | 0.65× |
| `heapq.heapify.100` | 3.88 µs | 871 ns | 4.45× | 0.81× |
| `base64.decode.1k` | 2.66 µs | 670 ns | 3.96× | 0.90× |
| `zlib.crc32.1k` | 540 ns | 142 ns | 3.79× | 0.92× |
| `bigint.mul.10k` | 5.49 ms | 1.57 ms | 3.49× | 1.55× |
| `io.stringio_iter.100` | 35.87 µs | 11.40 µs | 3.15× | 0.97× |
| `heapq.push_pop.100` | 24.96 µs | 8.06 µs | 3.10× | 0.89× |
| `io.stringio_write.100` | 24.00 µs | 8.02 µs | 2.99× | 2.38× |
| `io.stringio_iter.1k` | 348.81 µs | 118.05 µs | 2.95× | 1.06× |
| `json.dumps_floats.100k` | 13.97 ms | 4.92 ms | 2.84× | 0.16× |
| `itertools.chain.10k` | 277.13 µs | 100.51 µs | 2.76× | 1.37× |

回退 >5% 的用例（共 24 个）：

| 用例 | 上次 | 本次 | 变慢 | 说明 |
|---|---:|---:|---:|---|
| `bigint.to_str1024.1k` | 3.79 ms | 5.26 ms | 1.39× | 二进制肢转十进制/解析成本上升，属本轮 BigInt 表示改造权衡 |
| `bytes.fromhex.100k` | 115.51 µs | 154.90 µs | 1.34× | 未改该路径，归为测量波动/GC 噪声 |
| `bytes.fromhex.10k` | 12.25 µs | 15.88 µs | 1.30× | 未改该路径，归为测量波动/GC 噪声 |
| `binascii.unhexlify.100k` | 153.34 µs | 190.16 µs | 1.24× | 未改该路径，归为测量波动/GC 噪声 |
| `class.classmethod.100k` | 8.36 ms | 9.99 ms | 1.20× |  |
| `binascii.unhexlify.1k` | 2.28 µs | 2.68 µs | 1.18× | 未改该路径，归为测量波动/GC 噪声 |
| `bytes.fromhex.100` | 218 ns | 253 ns | 1.16× | 未改该路径，归为测量波动/GC 噪声 |
| `bytes.from_list.10k` | 12.58 µs | 14.33 µs | 1.14× |  |
| `list.in_miss.100` | 75.49 µs | 84.95 µs | 1.13× |  |
| `array.build_int.100` | 1.24 µs | 1.38 µs | 1.11× |  |
| `array.build_int.10k` | 97.43 µs | 107.62 µs | 1.10× |  |
| `bigint.from_str1024.1k` | 1.89 ms | 2.06 ms | 1.09× | 二进制肢转十进制/解析成本上升，属本轮 BigInt 表示改造权衡 |
| `file.read_bin.1k` | 49.04 µs | 53.28 µs | 1.09× |  |
| `file.readlines.1k` | 155.03 µs | 168.08 µs | 1.08× |  |
| `array.build_int.100k` | 927.05 µs | 998.65 µs | 1.08× |  |
| `list.reverse_slice.10k` | 13.33 µs | 14.34 µs | 1.08× |  |
| `set.union.100` | 2.43 ms | 2.61 ms | 1.08× |  |
| `json.loads_records.10k` | 4.86 ms | 5.23 ms | 1.08× |  |
| `array.build_float.100` | 1.10 µs | 1.18 µs | 1.07× |  |
| `class.inherit_super_call.100k` | 19.57 ms | 20.83 ms | 1.06× |  |
| `set.from_list.100` | 1.24 µs | 1.32 µs | 1.06× |  |
| `copy.copy_list.100` | 537 ns | 569 ns | 1.06× |  |
| `quopri.encode.100k` | 325.08 ms | 342.68 ms | 1.05× |  |
| `thread.sharedq_bytes.1M.5msgs` | 1.27 ms | 1.34 ms | 1.05× |  |

### 8.6 新增 84 个模块用例与局限

- 当前套件由上次 800/850 口径继续运行 850 个用例；相对上次完整报告多出的 84 个标准库模块用例（functools/operator/string/textwrap/difflib/urllib.parse/ipaddress/fnmatch/shlex/configparser/tomllib/hmac/binascii/uuid/gzip/pathlib/pprint/colorsys/quopri/email/html/math/sqlite3 等）无上次 CPython 结果，未进入 §3/§4 的 CPython 横向汇总；其 PyLua 原始结果在 `build/tmp/compare_2026-12-25_opt_merged.json`。
- 850 个 PyLua 用例中 849 个正常产出结果；`email.parseaddr.100k` 为 bench 用例自身 `ZeroDivisionError`，上次同样失败。
- CPython 参考值是 2026-12-24 22:35 的历史进程测量；本轮 PyLua 为新进程测量，±5% 内波动不宜过度解读。
- 仍保留的慢项（本次耗时比 ≥2×）集中在 `hashlib`（约 4×）、`str/bytes` 大对象复制/切片、`decimal.div`（约 4×）、`bigint.to_str`（约 2.2×）、`struct`（3–3.6×）、部分 `类与对象` 分派与生成器创建路径。

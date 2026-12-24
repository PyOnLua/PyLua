# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-24）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 25 / ABI 12）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe` |
| 计时 | `time.monotonic`；每用例两侧各起独立进程；进程内校准到约 40 ms 一轮、每轮计 3 次取最小；两侧交错共 2 轮，再取最小 |
| 用例数 | 800（两侧都有有效结果的 794 个） |

## 2. 口径

- **命名** `类别.操作.规模`：规模是元素数 / 字符数 / 字节数，或“每次调用的迭代次数”（如 `int.add.100k` = 10 万次加法）。表里的“每次”已除掉用例内部的重复数，即单个负载的时间。
- **校验和** 每个用例返回整数校验和，两侧必须一致；不一致或出错的用例列在 §6，不参与汇总。
- **序列化** PyOnLua 用内建 `serialize`（v4 二进制），CPython 用 `pickle`（默认协议）；JSON 两侧都是 `json.dumps/loads`，其中 dumps 显式传同一组分隔符 `(', ', ': ')`（CPython 的默认值；PyOnLua 的默认值是紧凑的 `(',', ':')`，不指定则两边输出字节数不同、负载不可比）。
- **线程** 模型不同（PyOnLua 每线程一个独立 VM、数据必须拷贝或走共享区；CPython 共享内存 + GIL），按“语义对齐”配对，详见 §5：
  - `thread.spawn_join.*`（批量：先起 N 个再逐个 join）/ `spawn_join_seq.*`（顺序：起一个、join 一个）/`spawn_join_args.*`（带参数与返回值）：线程创建 + 回收的成本。
  - `thread.cpu_parallel.k`：起 k 个线程各算 10 万次迭代再全部 join（含起线程开销）；`thread.cpu_pool.k`：k 个预启动 worker 就绪后同时开跑，只计并行计算段。
  - `thread.channel_copy.*`：线程间**拷贝**传值 —— PyOnLua `threads.channel`（固有序列化）对 CPython `queue.Queue` + `pickle` 往返；`thread.queue_ref.*` 是 CPython Queue 传引用（不拷贝）的参照，PyLua 无此语义。
  - `thread.result_copy.*`：spawn 传参 + join 取回大对象（两侧都是序列化拷贝；含起线程）。
  - `thread.sharedq_enq_*` / `sharedq_deq_*`：共享队列纯入队 / 纯出队（不跨线程等待），即数据拷贝成本；`sharedq_bytes_*`：有界（容量 64）生产者→消费者端到端；`sharedq_nowait_bytes_*`：容量充足、生产者不阻塞。PyOnLua 为 `thread_shared` 零拷贝槽队列，CPython 为 `queue.Queue` 传 bytes 引用（不拷贝）。
  - `thread.shared_array_*`：10 万个 int64 的共享数组，k 个线程各处理自己那段，只计计算段（PyOnLua `thread_shared.array`；CPython 共享 `array`）。
  - `thread.pingpong.100`：主线程 ↔ 子线程 100 次往返（每条消息的延迟）。

## 3. 总览

| 统计 | 值 |
|---|---|
| 可比较用例 | 794 |
| 几何平均耗时比（PyOnLua / CPython） | **1.55×**（相对速度 65%） |
| 中位耗时比 | 1.61× |
| PyLua 更快（<1×） | 203 |
| 持平（1–1.5×） | 150 |
| 慢（1.5–10×） | 420 |
| 很慢（≥10×） | 21 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 68 |
| 0.5–1× | 135 |
| 1–2× | 295 |
| 2–5× | 238 |
| 5–10× | 37 |
| 10–50× | 17 |
| ≥ 50× | 4 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.82× | 0.90× | 12 | 11 | 0 | 0 |
| 字符串 | 76 | 1.85× | 1.71× | 12 | 64 | 0 | 0 |
| 正则 | 12 | 1.19× | 1.06× | 5 | 7 | 0 | 0 |
| bytes | 46 | 1.43× | 1.32× | 11 | 34 | 1 | 0 |
| list | 99 | 1.24× | 1.34× | 35 | 64 | 0 | 0 |
| tuple | 12 | 0.89× | 1.45× | 5 | 7 | 0 | 0 |
| dict | 71 | 1.72× | 1.67× | 6 | 65 | 0 | 0 |
| set | 36 | 1.85× | 1.95× | 3 | 33 | 0 | 0 |
| 迭代器与生成器 | 61 | 1.93× | 2.19× | 5 | 56 | 0 | 0 |
| 函数调用 | 19 | 1.41× | 1.45× | 5 | 14 | 0 | 0 |
| 类与对象 | 37 | 2.13× | 1.98× | 0 | 37 | 0 | 0 |
| 变量访问 | 4 | 0.55× | 0.88× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.40× | 1.62× | 5 | 15 | 1 | 0 |
| collections | 12 | 1.71× | 1.57× | 0 | 12 | 0 | 0 |
| heapq/bisect | 14 | 2.12× | 2.15× | 0 | 14 | 0 | 0 |
| array/struct | 15 | 1.86× | 2.08× | 3 | 12 | 0 | 0 |
| datetime | 6 | 1.89× | 2.58× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.84× | 3.51× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 4.69× | 5.92× | 0 | 6 | 0 | 0 |
| base64 | 4 | 2.56× | 3.33× | 0 | 4 | 0 | 0 |
| zlib | 6 | 2.61× | 3.28× | 1 | 5 | 0 | 0 |
| random | 5 | 0.20× | 0.44× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.14× | 0.74× | 4 | 0 | 0 | 0 |
| csv/copy/io | 17 | 2.64× | 2.79× | 2 | 15 | 0 | 0 |
| JSON | 37 | 0.69× | 0.79× | 28 | 9 | 0 | 0 |
| 序列化 | 37 | 0.80× | 0.71× | 27 | 10 | 0 | 0 |
| 文件IO | 14 | 1.29× | 1.21× | 4 | 10 | 0 | 0 |
| 多线程 | 49 | 2.57× | 1.68× | 17 | 12 | 14 | 6 |
| u32str | 53 | 2.65× | 2.16× | 5 | 43 | 5 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `statistics.mean.1k` | 2.12 ms | 57.28 µs | 0.03× |
| `statistics.mean.100k` | 220.75 ms | 6.02 ms | 0.03× |
| `thread.cpu_pool.8` | 41.56 ms | 1.39 ms | 0.03× |
| `random.shuffle.10k` | 102.34 ms | 3.42 ms | 0.03× |
| `random.shuffle.1k` | 10.14 ms | 349.05 µs | 0.03× |
| `range.for.100k` | 1.76 ms | 94.72 µs | 0.05× |
| `thread.cpu_pool.4` | 20.14 ms | 1.19 ms | 0.06× |
| `range.for.10k` | 126.77 µs | 9.29 µs | 0.07× |
| `thread.cpu_pool.2` | 9.94 ms | 781.25 µs | 0.08× |
| `tuple.iter.100k` | 1.73 ms | 168.88 µs | 0.10× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `thread.sharedq_deq.1M.5msgs` | 712 ns | 319.01 µs | 448× |
| `thread.sharedq_enq.1M.5msgs` | 1.74 µs | 283.51 µs | 163× |
| `thread.sharedq_deq.65k.20msgs` | 2.00 µs | 118.44 µs | 59.3× |
| `thread.sharedq_bytes.1M.5msgs` | 28.39 µs | 1.50 ms | 52.9× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 28.47 µs | 1.33 ms | 46.6× |
| `utf8.cjk_step.10k` | 72.33 µs | 2.75 ms | 38.1× |
| `sidestr.cjk_replace.10k` | 84.45 µs | 2.29 ms | 27.1× |
| `utf8.cjk_replace.10k` | 84.18 µs | 2.18 ms | 25.9× |
| `thread.spawn_join_args.1` | 81.50 µs | 2.09 ms | 25.6× |
| `thread.spawn_join.1` | 82.01 µs | 2.05 ms | 25.0× |
| `thread.spawn_join_seq.1` | 89.54 µs | 2.12 ms | 23.7× |
| `thread.spawn_join_seq.100` | 9.12 ms | 215.50 ms | 23.6× |
| `thread.spawn_join_seq.10` | 861.46 µs | 20.28 ms | 23.5× |
| `thread.result_copy.bytes64k` | 144.91 µs | 2.21 ms | 15.3× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 35.52 µs | 413.44 µs | 11.6× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.80 ms | 492.77 µs | 0.13× | 771% |
| `int.mul.100k` | 3.68 ms | 466.50 µs | 0.13× | 790% |
| `int.divmod.100k` | 4.32 ms | 640.42 µs | 0.15× | 674% |
| `int.bitops.100k` | 5.30 ms | 687.60 µs | 0.13× | 771% |
| `int.powmod.10k` | 3.68 ms | 2.09 ms | 0.57× | 176% |
| `bigint.mul.10k` | 1.03 ms | 5.92 ms | 5.75× | 17% |
| `bigint.mul1024.1k` | 946.12 µs | 5.69 ms | 6.02× | 17% |
| `bigint.div2048d1024.1k` | 3.01 ms | 6.69 ms | 2.23× | 45% |
| `bigint.to_str1024.1k` | 2.78 ms | 3.17 ms | 1.14× | 88% |
| `bigint.from_str1024.1k` | 1.35 ms | 1.91 ms | 1.42× | 70% |
| `float.add.100k` | 1.33 ms | 303.44 µs | 0.23× | 437% |
| `float.mul.100k` | 1.90 ms | 450.34 µs | 0.24× | 423% |
| `float.div.100k` | 1.98 ms | 650.91 µs | 0.33× | 304% |
| `float.mixed.100k` | 2.93 ms | 659.40 µs | 0.23× | 444% |
| `float.sqrt.100k` | 3.78 ms | 2.69 ms | 0.71× | 141% |
| `float.trig.10k` | 1.55 ms | 2.19 ms | 1.42× | 71% |
| `int.to_str.10k` | 563.72 µs | 1.42 ms | 2.52× | 40% |
| `int.from_str.10k` | 596.32 µs | 537.55 µs | 0.90× | 111% |
| `float.str.10k` | 2.49 ms | 1.45 ms | 0.58× | 172% |
| `float.fmt_f.10k` | 1.22 ms | 4.68 ms | 3.85× | 26% |
| `float.fmt_3f.10k` | 1.34 ms | 3.47 ms | 2.59× | 39% |
| `float.fmt_e.10k` | 2.46 ms | 4.18 ms | 1.70× | 59% |
| `float.from_str.10k` | 1.03 ms | 5.13 ms | 4.99× | 20% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 241 ns | 552 ns | 2.29× | 44% |
| `str.concat_plus.1k` | 48.44 µs | 107.62 µs | 2.22× | 45% |
| `str.join.1` | 22 ns | 97 ns | 4.42× | 23% |
| `str.join.100` | 640 ns | 821 ns | 1.28× | 78% |
| `str.join.10k` | 56.17 µs | 82.19 µs | 1.46× | 68% |
| `str.join_ints.1` | 68 ns | 210 ns | 3.08× | 32% |
| `str.join_ints.100` | 4.29 µs | 5.59 µs | 1.31× | 77% |
| `str.join_ints.10k` | 397.62 µs | 597.29 µs | 1.50× | 67% |
| `str.repeat.100` | 58 ns | 103 ns | 1.78× | 56% |
| `str.repeat.10k` | 383 ns | 3.75 µs | 9.77× | 10% |
| `str.repeat.100k` | 3.38 µs | 27.78 µs | 8.22× | 12% |
| `str.slice.1` | 24 ns | 74 ns | 3.07× | 33% |
| `str.slice.100` | 37 ns | 107 ns | 2.89× | 35% |
| `str.slice.10k` | 223 ns | 1.94 µs | 8.72× | 11% |
| `str.index.100k` | 2.74 ms | 3.91 ms | 1.43× | 70% |
| `str.iter.1` | 18 ns | 71 ns | 3.88× | 26% |
| `str.iter.100` | 1.11 µs | 2.93 µs | 2.64× | 38% |
| `str.iter.10k` | 123.82 µs | 292.51 µs | 2.36× | 42% |
| `str.iter.100k` | 1.31 ms | 2.94 ms | 2.24× | 45% |
| `str.iter_ord.100` | 1.06 µs | 3.26 µs | 3.08× | 32% |
| `str.iter_ord.10k` | 93.02 µs | 318.70 µs | 3.43× | 29% |
| `str.iter_ord.100k` | 978.62 µs | 3.27 ms | 3.34× | 30% |
| `str.find_last.100` | 38 ns | 52 ns | 1.36× | 73% |
| `str.find_last.10k` | 1.10 µs | 1.11 µs | 1.01× | 99% |
| `str.find_last.100k` | 9.32 µs | 9.08 µs | 0.97× | 103% |
| `str.find_miss.100` | 38 ns | 50 ns | 1.31× | 76% |
| `str.find_miss.10k` | 1.05 µs | 1.14 µs | 1.08× | 92% |
| `str.find_miss.100k` | 10.24 µs | 9.50 µs | 0.93× | 108% |
| `str.count.100` | 69 ns | 52 ns | 0.75× | 134% |
| `str.count.10k` | 5.04 µs | 1.84 µs | 0.37× | 274% |
| `str.count.100k` | 48.18 µs | 15.62 µs | 0.32× | 308% |
| `str.replace.100` | 80 ns | 179 ns | 2.24× | 45% |
| `str.replace.10k` | 4.16 µs | 8.84 µs | 2.12× | 47% |
| `str.replace.100k` | 42.85 µs | 73.38 µs | 1.71× | 58% |
| `str.split_space.100` | 352 ns | 510 ns | 1.45× | 69% |
| `str.split_space.10k` | 31.31 µs | 33.73 µs | 1.08× | 93% |
| `str.split_space.100k` | 309.59 µs | 339.66 µs | 1.10× | 91% |
| `str.split_sep.1` | 42 ns | 100 ns | 2.39× | 42% |
| `str.split_sep.100` | 2.01 µs | 1.87 µs | 0.93× | 107% |
| `str.split_sep.10k` | 169.63 µs | 179.45 µs | 1.06× | 95% |
| `str.splitlines.1` | 80 ns | 278 ns | 3.45× | 29% |
| `str.splitlines.100` | 6.31 µs | 19.78 µs | 3.13× | 32% |
| `str.splitlines.10k` | 737.25 µs | 2.29 ms | 3.10× | 32% |
| `str.upper.100` | 63 ns | 102 ns | 1.61× | 62% |
| `str.upper.10k` | 2.56 µs | 3.42 µs | 1.33× | 75% |
| `str.upper.100k` | 25.14 µs | 31.43 µs | 1.25× | 80% |
| `str.lower.100` | 63 ns | 105 ns | 1.66× | 60% |
| `str.lower.10k` | 2.17 µs | 3.65 µs | 1.69× | 59% |
| `str.lower.100k` | 20.57 µs | 32.46 µs | 1.58× | 63% |
| `str.translate.100` | 415 ns | 191 ns | 0.46× | 217% |
| `str.translate.10k` | 5.98 µs | 9.94 µs | 1.66× | 60% |
| `str.cmp.1` | 1.93 ms | 3.08 ms | 1.59× | 63% |
| `str.cmp.100` | 20.40 µs | 36.79 µs | 1.80× | 55% |
| `str.hash.1` | 5.21 ms | 5.03 ms | 0.96× | 104% |
| `str.hash.10` | 506.31 µs | 426.54 µs | 0.84× | 119% |
| `str.hash.100` | 44.03 µs | 46.72 µs | 1.06× | 94% |
| `str.encode_ascii.100` | 44 ns | 120 ns | 2.71× | 37% |
| `str.encode_ascii.10k` | 268 ns | 1.70 µs | 6.35× | 16% |
| `str.encode_ascii.100k` | 1.87 µs | 12.19 µs | 6.53× | 15% |
| `str.encode_cjk.100` | 190 ns | 152 ns | 0.80× | 125% |
| `str.encode_cjk.10k` | 13.20 µs | 4.86 µs | 0.37× | 272% |
| `str.decode_ascii.100` | 53 ns | 144 ns | 2.70× | 37% |
| `str.decode_ascii.10k` | 525 ns | 2.28 µs | 4.35× | 23% |
| `str.decode_ascii.100k` | 4.63 µs | 20.18 µs | 4.36× | 23% |
| `str.decode_cjk.100` | 222 ns | 1.01 µs | 4.55× | 22% |
| `str.decode_cjk.10k` | 15.96 µs | 69.04 µs | 4.33× | 23% |
| `str.fmt_pct.10k` | 2.19 ms | 5.32 ms | 2.43× | 41% |
| `str.fmt_method.10k` | 2.66 ms | 5.18 ms | 1.95× | 51% |
| `str.fstring.10k` | 2.19 ms | 5.05 ms | 2.31× | 43% |
| `str.fstring_align.10k` | 5.58 ms | 8.95 ms | 1.60× | 62% |
| `str.isalpha.100k` | 3.26 ms | 4.74 ms | 1.46× | 69% |
| `str.chr_ord.100k` | 4.06 ms | 3.75 ms | 0.93× | 108% |
| `str.in_list.10k` | 1.52 ms | 1.97 ms | 1.30× | 77% |
| `str.startswith.100k` | 2.48 ms | 4.07 ms | 1.65× | 61% |
| `str.strip.100k` | 3.91 ms | 8.08 ms | 2.07× | 48% |
| `str.zfill_center.10k` | 1.50 ms | 3.29 ms | 2.19× | 46% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.56 µs | 3.71 µs | 1.04× | 96% |
| `re.search_hit.10k` | 375.47 µs | 348.18 µs | 0.93× | 108% |
| `re.search_miss.100` | 2.90 µs | 2.43 µs | 0.84× | 119% |
| `re.search_miss.10k` | 362.95 µs | 351.36 µs | 0.97× | 103% |
| `re.findall.100` | 3.03 µs | 3.64 µs | 1.20× | 83% |
| `re.findall.10k` | 186.65 µs | 217.70 µs | 1.17× | 86% |
| `re.sub.100` | 2.49 µs | 3.33 µs | 1.34× | 75% |
| `re.sub.10k` | 202.73 µs | 185.75 µs | 0.92× | 109% |
| `re.split.100` | 3.03 µs | 3.22 µs | 1.06× | 94% |
| `re.split.10k` | 187.49 µs | 171.45 µs | 0.91× | 109% |
| `re.compile_cached.10k` | 1.37 ms | 5.32 ms | 3.87× | 26% |
| `re.match_log.10k` | 4.30 ms | 6.82 ms | 1.59× | 63% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 22 ns | 41 ns | 1.82× | 55% |
| `bytes.join.100` | 721 ns | 789 ns | 1.09× | 91% |
| `bytes.join.10k` | 303.47 µs | 137.22 µs | 0.45× | 221% |
| `bytes.repeat.100` | 51 ns | 94 ns | 1.83× | 55% |
| `bytes.repeat.10k` | 335 ns | 3.56 µs | 10.6× | 9% |
| `bytes.repeat.100k` | 3.28 µs | 29.20 µs | 8.91× | 11% |
| `bytes.slice.1` | 30 ns | 88 ns | 2.96× | 34% |
| `bytes.slice.100` | 47 ns | 92 ns | 1.94× | 51% |
| `bytes.slice.10k` | 229 ns | 1.59 µs | 6.96× | 14% |
| `bytes.index.100k` | 2.46 ms | 2.12 ms | 0.86× | 116% |
| `bytes.iter.100` | 1.31 µs | 1.92 µs | 1.47× | 68% |
| `bytes.iter.10k` | 146.44 µs | 203.12 µs | 1.39× | 72% |
| `bytes.iter.100k` | 1.44 ms | 1.76 ms | 1.22× | 82% |
| `bytes.sum.100` | 331 ns | 585 ns | 1.76× | 57% |
| `bytes.sum.10k` | 23.93 µs | 46.76 µs | 1.95× | 51% |
| `bytes.sum.100k` | 232.80 µs | 489.09 µs | 2.10× | 48% |
| `bytes.find_last.100` | 47 ns | 49 ns | 1.06× | 95% |
| `bytes.find_last.10k` | 1.09 µs | 1.07 µs | 0.99× | 101% |
| `bytes.find_last.100k` | 9.09 µs | 9.00 µs | 0.99× | 101% |
| `bytes.hex.100` | 96 ns | 125 ns | 1.30× | 77% |
| `bytes.hex.10k` | 5.35 µs | 7.23 µs | 1.35× | 74% |
| `bytes.hex.100k` | 49.19 µs | 62.07 µs | 1.26× | 79% |
| `bytes.fromhex.100` | 149 ns | 239 ns | 1.61× | 62% |
| `bytes.fromhex.10k` | 9.13 µs | 12.02 µs | 1.32× | 76% |
| `bytes.fromhex.100k` | 87.89 µs | 106.74 µs | 1.21× | 82% |
| `bytes.split.1` | 42 ns | 89 ns | 2.10× | 48% |
| `bytes.split.100` | 1.80 µs | 2.70 µs | 1.50× | 67% |
| `bytes.split.10k` | 199.47 µs | 559.31 µs | 2.80× | 36% |
| `bytes.replace.100` | 104 ns | 107 ns | 1.03× | 97% |
| `bytes.replace.10k` | 5.15 µs | 4.74 µs | 0.92× | 109% |
| `bytes.replace.100k` | 52.49 µs | 41.58 µs | 0.79× | 126% |
| `bytes.from_list.1` | 51 ns | 58 ns | 1.14× | 88% |
| `bytes.from_list.100` | 365 ns | 185 ns | 0.51× | 198% |
| `bytes.from_list.10k` | 27.55 µs | 13.39 µs | 0.49× | 206% |
| `int.to_bytes.100k` | 4.45 ms | 9.76 ms | 2.19× | 46% |
| `int.from_bytes.100k` | 6.71 ms | 9.98 ms | 1.49× | 67% |
| `bytearray.append.1` | 124 ns | 175 ns | 1.41× | 71% |
| `bytearray.append.100` | 2.19 µs | 2.22 µs | 1.02× | 98% |
| `bytearray.append.10k` | 189.09 µs | 181.47 µs | 0.96× | 104% |
| `bytearray.extend.100` | 111 ns | 179 ns | 1.62× | 62% |
| `bytearray.extend.10k` | 5.75 µs | 5.06 µs | 0.88× | 114% |
| `bytearray.index.100k` | 2.29 ms | 2.08 ms | 0.91× | 110% |
| `bytearray.iter.100` | 1.33 µs | 1.81 µs | 1.36× | 74% |
| `bytearray.iter.10k` | 152.76 µs | 192.75 µs | 1.26× | 79% |
| `memoryview.iter.10k` | 172.51 µs | 209.07 µs | 1.21× | 83% |
| `memoryview.iter.100k` | 1.87 ms | 2.23 ms | 1.19× | 84% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 12.01 ms | 12.05 ms | 1.00× | 100% |
| `list.from_range.1` | 79 ns | 138 ns | 1.75× | 57% |
| `list.from_range.100` | 291 ns | 1.38 µs | 4.74× | 21% |
| `list.from_range.10k` | 76.66 µs | 126.83 µs | 1.65× | 60% |
| `list.from_range.100k` | 934.59 µs | 1.25 ms | 1.34× | 75% |
| `list.append.1` | 86 ns | 153 ns | 1.77× | 57% |
| `list.append.100` | 1.50 µs | 2.34 µs | 1.57× | 64% |
| `list.append.10k` | 185.48 µs | 193.38 µs | 1.04× | 96% |
| `list.append.100k` | 2.28 ms | 2.52 ms | 1.10× | 91% |
| `list.compr.1` | 74 ns | 113 ns | 1.52× | 66% |
| `list.compr.100` | 1.70 µs | 2.06 µs | 1.21× | 83% |
| `list.compr.10k` | 231.22 µs | 160.14 µs | 0.69× | 144% |
| `list.compr.100k` | 3.08 ms | 2.14 ms | 0.69× | 144% |
| `list.compr_cond.100` | 2.91 µs | 3.22 µs | 1.11× | 90% |
| `list.compr_cond.10k` | 365.84 µs | 277.70 µs | 0.76× | 132% |
| `list.extend.100` | 139 ns | 214 ns | 1.53× | 65% |
| `list.extend.10k` | 13.40 µs | 9.26 µs | 0.69× | 145% |
| `list.extend.100k` | 287.18 µs | 146.75 µs | 0.51× | 196% |
| `list.iter.100` | 1.09 µs | 249 ns | 0.23× | 440% |
| `list.iter.10k` | 110.42 µs | 18.53 µs | 0.17× | 596% |
| `list.iter.100k` | 1.56 ms | 169.46 µs | 0.11× | 920% |
| `list.sum.100` | 301 ns | 513 ns | 1.71× | 59% |
| `list.sum.10k` | 23.05 µs | 40.87 µs | 1.77× | 56% |
| `list.sum.100k` | 262.43 µs | 399.91 µs | 1.52× | 66% |
| `list.index.100` | 2.87 ms | 2.59 ms | 0.90× | 111% |
| `list.index.10k` | 3.72 ms | 2.18 ms | 0.58× | 171% |
| `list.slice_copy.100` | 143 ns | 366 ns | 2.55× | 39% |
| `list.slice_copy.10k` | 13.12 µs | 12.30 µs | 0.94× | 107% |
| `list.slice_copy.100k` | 282.33 µs | 219.29 µs | 0.78× | 129% |
| `list.slice_step.100` | 70 ns | 275 ns | 3.94× | 25% |
| `list.slice_step.10k` | 10.27 µs | 6.23 µs | 0.61× | 165% |
| `list.slice_step.100k` | 262.92 µs | 100.10 µs | 0.38× | 263% |
| `list.stack.100k` | 3.74 ms | 3.54 ms | 0.95× | 106% |
| `list.insert0.1` | 91 ns | 152 ns | 1.66× | 60% |
| `list.insert0.100` | 3.32 µs | 3.56 µs | 1.07× | 93% |
| `list.insert0.1k` | 105.33 µs | 62.10 µs | 0.59× | 170% |
| `list.pop0.1` | 44 ns | 107 ns | 2.41× | 41% |
| `list.pop0.100` | 2.79 µs | 4.05 µs | 1.45× | 69% |
| `list.pop0.1k` | 52.87 µs | 66.72 µs | 1.26× | 79% |
| `list.del0.1` | 81 ns | 180 ns | 2.21× | 45% |
| `list.del0.100` | 2.85 µs | 3.89 µs | 1.36× | 73% |
| `list.del0.1k` | 130.87 µs | 71.56 µs | 0.55× | 183% |
| `list.in_last.1` | 2.25 ms | 3.60 ms | 1.60× | 62% |
| `list.in_last.100` | 579.57 µs | 1.07 ms | 1.85× | 54% |
| `list.in_last.10k` | 506.81 µs | 1.01 ms | 1.99× | 50% |
| `list.in_miss.1` | 2.30 ms | 4.78 ms | 2.07× | 48% |
| `list.in_miss.100` | 490.24 µs | 1.02 ms | 2.08× | 48% |
| `list.in_miss.10k` | 498.35 µs | 1.02 ms | 2.06× | 49% |
| `list.index_method.100` | 490.89 µs | 942.09 µs | 1.92× | 52% |
| `list.index_method.10k` | 447.65 µs | 1.00 ms | 2.23× | 45% |
| `list.count.100` | 469.63 µs | 953.89 µs | 2.03× | 49% |
| `list.count.10k` | 419.84 µs | 928.71 µs | 2.21× | 45% |
| `list.reverse_slice.100` | 164 ns | 346 ns | 2.11× | 47% |
| `list.reverse_slice.10k` | 13.83 µs | 11.78 µs | 0.85× | 117% |
| `list.reverse_slice.100k` | 322.10 µs | 197.09 µs | 0.61× | 163% |
| `list.reverse.100` | 162 ns | 410 ns | 2.53× | 40% |
| `list.reverse.10k` | 15.99 µs | 15.22 µs | 0.95× | 105% |
| `list.reverse.100k` | 366.96 µs | 246.64 µs | 0.67× | 149% |
| `list.sort_int.1` | 82 ns | 167 ns | 2.03× | 49% |
| `list.sort_int.100` | 2.82 µs | 2.54 µs | 0.90× | 111% |
| `list.sort_int.10k` | 836.52 µs | 677.46 µs | 0.81× | 123% |
| `list.sort_float.100` | 2.34 µs | 1.90 µs | 0.81× | 123% |
| `list.sort_float.10k` | 731.16 µs | 592.27 µs | 0.81× | 123% |
| `list.sort_str.100` | 4.27 µs | 3.50 µs | 0.82× | 122% |
| `list.sort_str.1k` | 72.90 µs | 63.59 µs | 0.87× | 115% |
| `list.sort_presorted.100` | 425 ns | 1.07 µs | 2.53× | 40% |
| `list.sort_presorted.10k` | 33.61 µs | 66.71 µs | 1.98× | 50% |
| `list.sort_revsorted.100` | 516 ns | 1.09 µs | 2.11× | 47% |
| `list.sort_revsorted.10k` | 42.66 µs | 79.05 µs | 1.85× | 54% |
| `list.sort_key_lambda.100` | 5.56 µs | 6.30 µs | 1.13× | 88% |
| `list.sort_key_lambda.1k` | 77.00 µs | 68.12 µs | 0.88× | 113% |
| `list.sort_key_tuple.100` | 5.44 µs | 6.51 µs | 1.20× | 84% |
| `list.sort_key_tuple.1k` | 69.46 µs | 63.55 µs | 0.91× | 109% |
| `list.sort_key_itemgetter.100` | 3.51 µs | 11.62 µs | 3.31× | 30% |
| `list.sort_key_itemgetter.1k` | 55.66 µs | 119.22 µs | 2.14× | 47% |
| `list.sort_inplace.100` | 2.74 µs | 2.06 µs | 0.75× | 133% |
| `list.sort_inplace.10k` | 801.55 µs | 696.29 µs | 0.87× | 115% |
| `list.min_max.100` | 1.00 ms | 2.72 ms | 2.71× | 37% |
| `list.min_max.10k` | 911.56 µs | 2.87 ms | 3.15× | 32% |
| `list.min_max.100k` | 923.35 µs | 2.76 ms | 2.99× | 33% |
| `list.map_lambda.100` | 3.37 µs | 5.09 µs | 1.51× | 66% |
| `list.map_lambda.10k` | 325.36 µs | 438.61 µs | 1.35× | 74% |
| `list.compr_call.100` | 2.67 µs | 3.74 µs | 1.40× | 71% |
| `list.compr_call.10k` | 316.38 µs | 330.15 µs | 1.04× | 96% |
| `list.filter.100` | 1.23 µs | 1.62 µs | 1.32× | 76% |
| `list.filter.10k` | 121.54 µs | 144.18 µs | 1.19× | 84% |
| `list.filter.100k` | 1.30 ms | 1.34 ms | 1.03× | 97% |
| `list.zip.100` | 1.94 µs | 4.56 µs | 2.35× | 43% |
| `list.zip.10k` | 322.43 µs | 817.46 µs | 2.54× | 39% |
| `list.enumerate.100` | 1.35 µs | 3.95 µs | 2.93× | 34% |
| `list.enumerate.10k` | 273.81 µs | 719.75 µs | 2.63× | 38% |
| `list.copy.100` | 151 ns | 146 ns | 0.97× | 103% |
| `list.copy.10k` | 14.83 µs | 4.99 µs | 0.34× | 297% |
| `list.copy.100k` | 302.71 µs | 103.92 µs | 0.34× | 291% |
| `list.mul.100` | 138 ns | 225 ns | 1.63× | 61% |
| `list.mul.10k` | 4.40 µs | 4.37 µs | 0.99× | 101% |
| `list.mul.100k` | 55.19 µs | 66.71 µs | 1.21× | 83% |
| `list.unpack10.100k` | 2.52 ms | 3.64 ms | 1.44× | 69% |
| `list.starargs10.100k` | 8.72 ms | 18.02 ms | 2.07× | 48% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.65 ms | 8.22 ms | 1.45× | 69% |
| `tuple.build.1` | 23 ns | 64 ns | 2.80× | 36% |
| `tuple.build.100` | 152 ns | 142 ns | 0.93× | 107% |
| `tuple.build.10k` | 12.90 µs | 31.49 µs | 2.44× | 41% |
| `tuple.unpack5.100k` | 1.94 ms | 2.62 ms | 1.35× | 74% |
| `tuple.index.100k` | 1.98 ms | 1.59 ms | 0.80× | 125% |
| `tuple.iter.100` | 1.02 µs | 258 ns | 0.25× | 397% |
| `tuple.iter.10k` | 109.88 µs | 17.62 µs | 0.16× | 624% |
| `tuple.iter.100k` | 1.73 ms | 168.88 µs | 0.10× | 1022% |
| `tuple.sum.100` | 255 ns | 468 ns | 1.83× | 55% |
| `tuple.sum.10k` | 21.83 µs | 44.50 µs | 2.04× | 49% |
| `tuple.sum.100k` | 241.86 µs | 401.04 µs | 1.66× | 60% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 8.32 ms | 18.47 ms | 2.22× | 45% |
| `dict.build_int.1` | 78 ns | 163 ns | 2.10× | 48% |
| `dict.build_int.100` | 2.09 µs | 5.67 µs | 2.72× | 37% |
| `dict.build_int.10k` | 338.73 µs | 626.26 µs | 1.85× | 54% |
| `dict.build_int.100k` | 4.73 ms | 6.76 ms | 1.43× | 70% |
| `dict.build_str.1` | 42 ns | 173 ns | 4.15× | 24% |
| `dict.build_str.100` | 2.19 µs | 6.02 µs | 2.75× | 36% |
| `dict.build_str.10k` | 293.86 µs | 723.96 µs | 2.46× | 41% |
| `dict.build_str.100k` | 5.88 ms | 7.83 ms | 1.33× | 75% |
| `dict.get_int.1` | 2.90 ms | 3.62 ms | 1.25× | 80% |
| `dict.get_int.100` | 3.39 ms | 4.17 ms | 1.23× | 81% |
| `dict.get_int.10k` | 3.19 ms | 4.73 ms | 1.48× | 67% |
| `dict.get_str.1` | 2.97 ms | 2.64 ms | 0.89× | 112% |
| `dict.get_str.100` | 3.30 ms | 4.61 ms | 1.40× | 72% |
| `dict.get_str.10k` | 4.05 ms | 4.59 ms | 1.13× | 88% |
| `dict.in_miss.1` | 2.77 ms | 4.10 ms | 1.48× | 68% |
| `dict.in_miss.100` | 3.37 ms | 5.11 ms | 1.52× | 66% |
| `dict.in_miss.10k` | 5.02 ms | 4.54 ms | 0.90× | 111% |
| `dict.get_default.1` | 3.68 ms | 5.80 ms | 1.58× | 63% |
| `dict.get_default.100` | 4.94 ms | 6.06 ms | 1.22× | 82% |
| `dict.get_default.10k` | 5.62 ms | 5.99 ms | 1.07× | 94% |
| `dict.set_overwrite.1` | 2.80 ms | 2.74 ms | 0.98× | 102% |
| `dict.set_overwrite.100` | 27.81 µs | 42.74 µs | 1.54× | 65% |
| `dict.set_overwrite.10k` | 401 ns | 666 ns | 1.66× | 60% |
| `dict.del_add.1` | 165 ns | 432 ns | 2.61× | 38% |
| `dict.del_add.100` | 4.78 µs | 12.92 µs | 2.70× | 37% |
| `dict.del_add.10k` | 669.85 µs | 1.35 ms | 2.01× | 50% |
| `dict.iter_keys.1` | 42 ns | 63 ns | 1.52× | 66% |
| `dict.iter_keys.100` | 1.24 µs | 1.46 µs | 1.17× | 85% |
| `dict.iter_keys.10k` | 126.42 µs | 146.86 µs | 1.16× | 86% |
| `dict.iter_keys.100k` | 1.40 ms | 1.48 ms | 1.06× | 94% |
| `dict.iter_values.100` | 1.33 µs | 1.60 µs | 1.21× | 83% |
| `dict.iter_values.10k` | 127.67 µs | 144.40 µs | 1.13× | 88% |
| `dict.iter_values.100k` | 1.90 ms | 1.48 ms | 0.78× | 128% |
| `dict.iter_items.100` | 1.66 µs | 4.66 µs | 2.80× | 36% |
| `dict.iter_items.10k` | 172.84 µs | 438.05 µs | 2.53× | 39% |
| `dict.iter_items.100k` | 2.25 ms | 4.41 ms | 1.96× | 51% |
| `dict.items_list.1` | 7.91 ms | 14.27 ms | 1.80× | 55% |
| `dict.items_list.100` | 978.62 µs | 2.23 ms | 2.27× | 44% |
| `dict.items_list.10k` | 1.75 ms | 3.29 ms | 1.89× | 53% |
| `dict.keys_list.1` | 6.49 ms | 13.05 ms | 2.01× | 50% |
| `dict.keys_list.100` | 283.22 µs | 409.39 µs | 1.45× | 69% |
| `dict.keys_list.10k` | 204.30 µs | 286.05 µs | 1.40× | 71% |
| `dict.compr.1` | 89 ns | 149 ns | 1.67× | 60% |
| `dict.compr.100` | 2.45 µs | 3.96 µs | 1.62× | 62% |
| `dict.compr.10k` | 329.68 µs | 467.41 µs | 1.42× | 71% |
| `dict.zip.1` | 16.18 ms | 27.07 ms | 1.67× | 60% |
| `dict.zip.100` | 2.27 ms | 6.28 ms | 2.77× | 36% |
| `dict.zip.10k` | 3.52 ms | 6.97 ms | 1.98× | 51% |
| `dict.fromkeys.1` | 10.09 ms | 21.74 ms | 2.15× | 46% |
| `dict.fromkeys.100` | 1.79 ms | 2.72 ms | 1.52× | 66% |
| `dict.fromkeys.10k` | 2.62 ms | 4.00 ms | 1.52× | 66% |
| `dict.copy.1` | 48 ns | 106 ns | 2.19× | 46% |
| `dict.copy.100` | 239 ns | 633 ns | 2.65× | 38% |
| `dict.copy.10k` | 19.82 µs | 112.11 µs | 5.66× | 18% |
| `dict.copy.100k` | 1.23 ms | 1.30 ms | 1.06× | 94% |
| `dict.update.1` | 6.49 ms | 12.76 ms | 1.97× | 51% |
| `dict.update.100` | 239.75 µs | 758.56 µs | 3.16× | 32% |
| `dict.update.10k` | 198.89 µs | 1.21 ms | 6.09× | 16% |
| `dict.merge_bar.1` | 5.73 ms | 11.98 ms | 2.09× | 48% |
| `dict.merge_bar.100` | 1.72 ms | 1.98 ms | 1.15× | 87% |
| `dict.merge_bar.10k` | 4.10 ms | 3.07 ms | 0.75× | 134% |
| `dict.setdefault.100` | 4.11 µs | 9.45 µs | 2.30× | 43% |
| `dict.setdefault.1k` | 41.07 µs | 84.89 µs | 2.07× | 48% |
| `dict.pop.1` | 8.24 ms | 20.89 ms | 2.53× | 39% |
| `dict.pop.100` | 2.99 ms | 6.41 ms | 2.14× | 47% |
| `dict.pop.10k` | 3.37 ms | 7.16 ms | 2.12× | 47% |
| `dict.nested_access.100k` | 3.51 ms | 2.96 ms | 0.84× | 118% |
| `dict.wordcount.100` | 3.97 µs | 8.01 µs | 2.02× | 50% |
| `dict.wordcount.10k` | 315.35 µs | 644.55 µs | 2.04× | 49% |
| `dict.len.100k` | 1.78 ms | 2.23 ms | 1.25× | 80% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 9.52 ms | 21.89 ms | 2.30× | 43% |
| `set.build.1` | 102 ns | 245 ns | 2.41× | 42% |
| `set.build.100` | 1.92 µs | 5.67 µs | 2.95× | 34% |
| `set.build.10k` | 374.50 µs | 568.07 µs | 1.52× | 66% |
| `set.build.100k` | 3.90 ms | 6.70 ms | 1.71× | 58% |
| `set.from_list.100` | 1.02 µs | 2.47 µs | 2.43× | 41% |
| `set.from_list.10k` | 360.56 µs | 372.13 µs | 1.03× | 97% |
| `set.from_list.100k` | 2.82 ms | 3.78 ms | 1.34× | 75% |
| `set.in_int.1` | 3.20 ms | 5.11 ms | 1.60× | 63% |
| `set.in_int.100` | 3.37 ms | 5.28 ms | 1.57× | 64% |
| `set.in_int.10k` | 3.37 ms | 6.08 ms | 1.80× | 55% |
| `set.in_miss.1` | 2.83 ms | 4.96 ms | 1.75× | 57% |
| `set.in_miss.100` | 2.86 ms | 6.73 ms | 2.35× | 43% |
| `set.in_miss.10k` | 3.05 ms | 6.27 ms | 2.06× | 49% |
| `set.in_str.100` | 3.27 ms | 5.11 ms | 1.56× | 64% |
| `set.in_str.10k` | 3.64 ms | 5.60 ms | 1.54× | 65% |
| `set.discard_half.100` | 1.77 ms | 4.97 ms | 2.80× | 36% |
| `set.discard_half.10k` | 3.03 ms | 5.91 ms | 1.95× | 51% |
| `set.iter.100` | 1.26 µs | 1.01 µs | 0.80× | 124% |
| `set.iter.10k` | 128.78 µs | 95.01 µs | 0.74× | 136% |
| `set.iter.100k` | 1.85 ms | 977.16 µs | 0.53× | 190% |
| `set.union.1` | 5.88 ms | 14.23 ms | 2.42× | 41% |
| `set.union.100` | 1.35 ms | 5.49 ms | 4.06× | 25% |
| `set.union.10k` | 4.26 ms | 6.59 ms | 1.55× | 65% |
| `set.intersection.1` | 6.22 ms | 14.92 ms | 2.40× | 42% |
| `set.intersection.100` | 827.45 µs | 2.60 ms | 3.14× | 32% |
| `set.intersection.10k` | 2.40 ms | 3.49 ms | 1.45× | 69% |
| `set.difference.1` | 5.07 ms | 13.51 ms | 2.66× | 38% |
| `set.difference.100` | 676.77 µs | 2.50 ms | 3.69× | 27% |
| `set.difference.10k` | 2.41 ms | 3.35 ms | 1.39× | 72% |
| `set.compr.100` | 1.66 µs | 4.17 µs | 2.52× | 40% |
| `set.compr.10k` | 373.38 µs | 421.44 µs | 1.13× | 89% |
| `set.dedupe.100` | 885.53 µs | 2.26 ms | 2.55× | 39% |
| `set.dedupe.10k` | 1.71 ms | 3.13 ms | 1.84× | 54% |
| `set.list.100` | 344.11 µs | 829.57 µs | 2.41× | 41% |
| `set.list.10k` | 226.82 µs | 594.88 µs | 2.62× | 38% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.01 µs | 173 ns | 0.17× | 583% |
| `range.for.10k` | 126.77 µs | 9.29 µs | 0.07× | 1364% |
| `range.for.100k` | 1.76 ms | 94.72 µs | 0.05× | 1860% |
| `range.sum.100` | 355 ns | 1.13 µs | 3.17× | 32% |
| `range.sum.10k` | 63.91 µs | 104.32 µs | 1.63× | 61% |
| `range.sum.100k` | 649.96 µs | 1.07 ms | 1.65× | 61% |
| `range.index.100k` | 3.66 ms | 2.49 ms | 0.68× | 147% |
| `gen.func.100` | 1.58 µs | 3.28 µs | 2.08× | 48% |
| `gen.func.10k` | 172.44 µs | 253.92 µs | 1.47× | 68% |
| `gen.func.100k` | 1.72 ms | 2.38 ms | 1.38× | 72% |
| `gen.exp.100` | 2.05 µs | 3.42 µs | 1.67× | 60% |
| `gen.exp.10k` | 230.35 µs | 279.71 µs | 1.21× | 82% |
| `gen.exp.100k` | 3.45 ms | 2.91 ms | 0.84× | 118% |
| `gen.yield_from.100` | 1.55 µs | 11.63 µs | 7.50× | 13% |
| `gen.yield_from.10k` | 165.44 µs | 945.00 µs | 5.71× | 18% |
| `gen.yield_from.100k` | 1.77 ms | 10.70 ms | 6.04× | 17% |
| `gen.pipeline.100` | 2.58 µs | 5.62 µs | 2.18× | 46% |
| `gen.pipeline.10k` | 287.28 µs | 372.38 µs | 1.30× | 77% |
| `gen.pipeline.100k` | 2.82 ms | 3.64 ms | 1.29× | 77% |
| `gen.map_lambda.100` | 2.88 µs | 4.53 µs | 1.57× | 64% |
| `gen.map_lambda.10k` | 286.76 µs | 418.80 µs | 1.46× | 68% |
| `gen.map_lambda.100k` | 2.80 ms | 4.19 ms | 1.50× | 67% |
| `gen.filter_lambda.100` | 2.91 µs | 4.33 µs | 1.49× | 67% |
| `gen.filter_lambda.10k` | 252.37 µs | 405.33 µs | 1.61× | 62% |
| `gen.filter_lambda.100k` | 2.70 ms | 4.12 ms | 1.52× | 66% |
| `iter.next.100` | 1.96 µs | 2.76 µs | 1.41× | 71% |
| `iter.next.10k` | 209.50 µs | 248.28 µs | 1.19× | 84% |
| `iter.next.100k` | 2.63 ms | 2.74 ms | 1.04× | 96% |
| `iter.enumerate.100` | 1.79 µs | 4.68 µs | 2.61× | 38% |
| `iter.enumerate.10k` | 229.58 µs | 502.48 µs | 2.19× | 46% |
| `iter.enumerate.100k` | 2.94 ms | 4.79 ms | 1.63× | 61% |
| `iter.zip.100` | 1.90 µs | 5.17 µs | 2.72× | 37% |
| `iter.zip.10k` | 226.31 µs | 506.15 µs | 2.24× | 45% |
| `iter.zip.100k` | 2.84 ms | 5.31 ms | 1.87× | 53% |
| `iter.pairwise.100` | 2.67 µs | 12.95 µs | 4.85× | 21% |
| `iter.pairwise.10k` | 251.15 µs | 1.23 ms | 4.88× | 20% |
| `iter.pairwise.100k` | 3.75 ms | 12.09 ms | 3.22× | 31% |
| `itertools.chain.100` | 862 ns | 3.68 µs | 4.27× | 23% |
| `itertools.chain.10k` | 72.45 µs | 295.80 µs | 4.08× | 24% |
| `itertools.chain.100k` | 801.11 µs | 2.72 ms | 3.39× | 29% |
| `itertools.accumulate.100` | 1.02 µs | 2.17 µs | 2.13× | 47% |
| `itertools.accumulate.10k` | 116.27 µs | 180.70 µs | 1.55× | 64% |
| `itertools.islice_count.100` | 524 ns | 2.63 µs | 5.02× | 20% |
| `itertools.islice_count.10k` | 73.53 µs | 245.24 µs | 3.34× | 30% |
| `itertools.islice_count.100k` | 803.98 µs | 2.27 ms | 2.83× | 35% |
| `itertools.repeat.100` | 364 ns | 1.05 µs | 2.88× | 35% |
| `itertools.repeat.10k` | 23.70 µs | 92.08 µs | 3.89× | 26% |
| `itertools.repeat.100k` | 230.21 µs | 933.82 µs | 4.06× | 25% |
| `itertools.permutations.6` | 21.27 µs | 48.66 µs | 2.29× | 44% |
| `itertools.permutations.8` | 1.28 ms | 2.78 ms | 2.18× | 46% |
| `itertools.combinations.12` | 14.13 µs | 32.51 µs | 2.30× | 43% |
| `itertools.combinations.20` | 128.69 µs | 290.19 µs | 2.26× | 44% |
| `itertools.product.10` | 24.20 µs | 67.38 µs | 2.78× | 36% |
| `itertools.product.30` | 621.65 µs | 1.58 ms | 2.54× | 39% |
| `itertools.groupby.100` | 12.30 µs | 29.78 µs | 2.42× | 41% |
| `itertools.groupby.1k` | 136.44 µs | 290.55 µs | 2.13× | 47% |
| `iter.reversed.100` | 356 ns | 822 ns | 2.31× | 43% |
| `iter.reversed.10k` | 29.25 µs | 70.31 µs | 2.40× | 42% |
| `iter.reversed.100k` | 298.82 µs | 677.45 µs | 2.27× | 44% |
| `iter.starmap.100` | 3.18 µs | 10.62 µs | 3.34× | 30% |
| `iter.starmap.10k` | 294.40 µs | 1.08 ms | 3.67× | 27% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.15 ms | 3.01 ms | 1.40× | 71% |
| `call.args3.100k` | 3.91 ms | 4.31 ms | 1.10× | 91% |
| `call.kwargs.100k` | 4.85 ms | 10.33 ms | 2.13× | 47% |
| `call.default.100k` | 4.30 ms | 8.21 ms | 1.91× | 52% |
| `call.varargs.100k` | 4.39 ms | 6.47 ms | 1.47× | 68% |
| `call.varkw.100k` | 7.95 ms | 15.24 ms | 1.92× | 52% |
| `call.mixed.100k` | 8.63 ms | 21.31 ms | 2.47× | 40% |
| `call.lambda_inline.100k` | 6.40 ms | 6.07 ms | 0.95× | 105% |
| `call.lambda_precall.100k` | 3.21 ms | 3.00 ms | 0.93× | 107% |
| `call.closure.100k` | 3.39 ms | 3.18 ms | 0.94× | 107% |
| `call.closure2.100k` | 4.14 ms | 4.18 ms | 1.01× | 99% |
| `call.higher_order.100k` | 4.53 ms | 6.50 ms | 1.43× | 70% |
| `call.builtin_len.100k` | 1.80 ms | 2.70 ms | 1.50× | 67% |
| `call.builtin_isinstance.100k` | 2.16 ms | 4.71 ms | 2.18× | 46% |
| `call.from_list.100k` | 4.00 ms | 3.63 ms | 0.91× | 110% |
| `call.partial.100k` | 6.21 ms | 4.54 ms | 0.73× | 137% |
| `call.lru_cache_hit.100k` | 3.95 ms | 10.71 ms | 2.71× | 37% |
| `call.recursion_fib.20` | 417.24 µs | 606.61 µs | 1.45× | 69% |
| `call.recursion_fib.25` | 4.52 ms | 7.01 ms | 1.55× | 64% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.81 µs | 24.66 µs | 3.62× | 28% |
| `class.create.10k` | 837.80 µs | 2.72 ms | 3.25× | 31% |
| `class.attr_get.100k` | 2.14 ms | 2.95 ms | 1.38× | 73% |
| `class.attr_set.100k` | 1.04 ms | 2.05 ms | 1.98× | 51% |
| `class.getattr.100k` | 2.67 ms | 5.90 ms | 2.21× | 45% |
| `class.setattr.100k` | 2.80 ms | 4.40 ms | 1.57× | 64% |
| `class.method_noargs.100k` | 2.79 ms | 4.29 ms | 1.54× | 65% |
| `class.method_args.100k` | 3.82 ms | 3.85 ms | 1.01× | 99% |
| `class.method_other.100k` | 3.73 ms | 6.04 ms | 1.62× | 62% |
| `class.property_get.100k` | 2.16 ms | 5.68 ms | 2.63× | 38% |
| `class.property_set.100k` | 4.28 ms | 8.20 ms | 1.92× | 52% |
| `class.slots_create.100` | 5.64 µs | 22.91 µs | 4.06× | 25% |
| `class.slots_create.10k` | 597.33 µs | 2.24 ms | 3.75× | 27% |
| `class.slots_get.100k` | 1.40 ms | 2.18 ms | 1.56× | 64% |
| `class.inherit_create_call.100` | 10.87 µs | 51.09 µs | 4.70× | 21% |
| `class.inherit_create_call.10k` | 1.22 ms | 4.94 ms | 4.03× | 25% |
| `class.inherit_super_call.100k` | 5.85 ms | 21.95 ms | 3.75× | 27% |
| `class.dunder_add.100k` | 10.77 ms | 35.53 ms | 3.30× | 30% |
| `class.dunder_getitem.100k` | 3.14 ms | 6.91 ms | 2.20× | 45% |
| `class.dunder_len.100k` | 4.11 ms | 5.71 ms | 1.39× | 72% |
| `class.dunder_iter.10k` | 922.91 µs | 6.52 ms | 7.06× | 14% |
| `class.dunder_repr.10k` | 1.49 ms | 2.98 ms | 2.00× | 50% |
| `class.dunder_str.10k` | 1.44 ms | 3.13 ms | 2.18× | 46% |
| `class.dunder_eq.100k` | 6.11 ms | 11.37 ms | 1.86× | 54% |
| `class.dunder_call.100k` | 5.24 ms | 6.29 ms | 1.20× | 83% |
| `class.dunder_contains.100k` | 5.09 ms | 8.68 ms | 1.70× | 59% |
| `class.classmethod.100k` | 5.29 ms | 8.93 ms | 1.69× | 59% |
| `class.staticmethod.100k` | 4.19 ms | 7.01 ms | 1.67× | 60% |
| `class.isinstance.100k` | 2.22 ms | 4.34 ms | 1.96× | 51% |
| `class.dataclass_create.100` | 16.23 µs | 39.26 µs | 2.42× | 41% |
| `class.dataclass_create.10k` | 1.70 ms | 3.85 ms | 2.26× | 44% |
| `class.dataclass_get.100k` | 1.43 ms | 2.00 ms | 1.40× | 71% |
| `class.namedtuple_create.100` | 26.96 µs | 63.37 µs | 2.35× | 43% |
| `class.namedtuple_create.10k` | 2.90 ms | 6.57 ms | 2.26× | 44% |
| `class.namedtuple_get.100k` | 2.04 ms | 2.16 ms | 1.06× | 94% |
| `class.bind_and_call.100k` | 2.89 ms | 4.17 ms | 1.44× | 69% |
| `class.bound_method.100k` | 2.73 ms | 4.18 ms | 1.53× | 65% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.57 ms | 437.32 µs | 0.17× | 588% |
| `var.global_read.100k` | 1.30 ms | 481.67 µs | 0.37× | 270% |
| `var.global_write.100k` | 1.70 ms | 1.49 ms | 0.88× | 114% |
| `var.module_attr.100k` | 2.12 ms | 3.47 ms | 1.64× | 61% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.88 ms | 1.91 ms | 1.01× | 99% |
| `flow.for_pass.100k` | 544.60 µs | 55.80 µs | 0.10× | 976% |
| `flow.if_elif8.100k` | 3.67 ms | 1.30 ms | 0.35× | 282% |
| `flow.ternary.100k` | 1.92 ms | 566.45 µs | 0.29× | 339% |
| `flow.short_circuit.100k` | 2.12 ms | 519.41 µs | 0.25× | 407% |
| `flow.chained_cmp.100k` | 2.36 ms | 3.24 ms | 1.37× | 73% |
| `flow.break_continue.100k` | 1.94 ms | 2.37 ms | 1.23× | 82% |
| `flow.nested_loop.100x1k` | 1.05 ms | 104.68 µs | 0.10× | 1004% |
| `exc.try_no_exc.100k` | 1.29 ms | 2.03 ms | 1.57× | 64% |
| `exc.try_finally.100k` | 1.23 ms | 1.98 ms | 1.60× | 62% |
| `exc.try_else.100k` | 1.38 ms | 2.28 ms | 1.64× | 61% |
| `exc.raise_valueerror.10k` | 911.75 µs | 4.41 ms | 4.84× | 21% |
| `exc.zero_division.10k` | 1.07 ms | 2.44 ms | 2.28× | 44% |
| `exc.keyerror.10k` | 848.59 µs | 3.57 ms | 4.20× | 24% |
| `exc.indexerror.10k` | 901.47 µs | 2.38 ms | 2.65× | 38% |
| `exc.typeerror.10k` | 2.06 ms | 22.88 ms | 11.1× | 9% |
| `exc.raise_custom.10k` | 1.17 ms | 4.60 ms | 3.94× | 25% |
| `exc.exc_args.10k` | 1.10 ms | 5.26 ms | 4.79× | 21% |
| `exc.with_class.100k` | 4.39 ms | 10.05 ms | 2.29× | 44% |
| `exc.with_contextmanager.10k` | 5.87 ms | 38.36 ms | 6.53× | 15% |
| `exc.assert.100k` | 1.05 ms | 1.70 ms | 1.62× | 62% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.68 µs | 5.00 µs | 1.86× | 54% |
| `deque.push_popleft.10k` | 290.63 µs | 442.23 µs | 1.52× | 66% |
| `deque.push_popleft.100k` | 3.24 ms | 4.33 ms | 1.34× | 75% |
| `deque.append.100` | 1.52 µs | 3.89 µs | 2.55× | 39% |
| `deque.append.10k` | 176.02 µs | 363.53 µs | 2.07× | 48% |
| `deque.append.100k` | 2.08 ms | 3.05 ms | 1.46× | 68% |
| `defaultdict.group.100` | 4.28 µs | 11.41 µs | 2.67× | 38% |
| `defaultdict.group.10k` | 344.40 µs | 539.20 µs | 1.57× | 64% |
| `counter.count.100` | 2.76 µs | 4.18 µs | 1.52× | 66% |
| `counter.count.10k` | 205.28 µs | 273.39 µs | 1.33× | 75% |
| `counter.most_common.100` | 6.31 µs | 10.59 µs | 1.68× | 60% |
| `counter.most_common.10k` | 211.06 µs | 319.32 µs | 1.51× | 66% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 9.11 µs | 22.81 µs | 2.50× | 40% |
| `heapq.push_pop.1k` | 143.00 µs | 307.58 µs | 2.15× | 46% |
| `heapq.push_pop.10k` | 2.03 ms | 3.96 ms | 1.95× | 51% |
| `heapq.heapify.100` | 1.16 µs | 3.28 µs | 2.83× | 35% |
| `heapq.heapify.1k` | 11.18 µs | 33.70 µs | 3.01× | 33% |
| `heapq.heapify.10k` | 185.50 µs | 333.07 µs | 1.80× | 56% |
| `heapq.nlargest10.100` | 3.86 µs | 12.82 µs | 3.32× | 30% |
| `heapq.nlargest10.1k` | 13.54 µs | 36.70 µs | 2.71× | 37% |
| `heapq.nlargest10.10k` | 103.37 µs | 198.29 µs | 1.92× | 52% |
| `bisect.insort.100` | 5.26 µs | 13.89 µs | 2.64× | 38% |
| `bisect.insort.1k` | 155.97 µs | 276.15 µs | 1.77× | 56% |
| `bisect.insort.10k` | 6.12 ms | 6.38 ms | 1.04× | 96% |
| `bisect.bisect_left.1k` | 1.18 ms | 2.09 ms | 1.77× | 57% |
| `bisect.bisect_left.10k` | 1.59 ms | 2.43 ms | 1.53× | 65% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.26 µs | 3.16 µs | 2.50× | 40% |
| `array.build_int.10k` | 113.27 µs | 254.25 µs | 2.24× | 45% |
| `array.build_int.100k` | 1.39 ms | 2.54 ms | 1.83× | 55% |
| `array.build_float.100` | 1.35 µs | 1.11 µs | 0.83× | 121% |
| `array.build_float.10k` | 120.63 µs | 90.24 µs | 0.75× | 134% |
| `array.build_float.100k` | 1.38 ms | 821.91 µs | 0.60× | 168% |
| `array.iter.100` | 2.56 µs | 6.61 µs | 2.58× | 39% |
| `array.iter.10k` | 239.44 µs | 632.38 µs | 2.64× | 38% |
| `array.iter.100k` | 3.08 ms | 6.64 ms | 2.16× | 46% |
| `array.index.100k` | 2.43 ms | 4.51 ms | 1.86× | 54% |
| `array.store.100` | 2.49 µs | 5.18 µs | 2.08× | 48% |
| `array.store.10k` | 225.09 µs | 468.10 µs | 2.08× | 48% |
| `array.store.100k` | 2.70 ms | 4.61 ms | 1.71× | 59% |
| `struct.pack.100k` | 7.46 ms | 30.83 ms | 4.13× | 24% |
| `struct.unpack.100k` | 4.74 ms | 16.07 ms | 3.39× | 29% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 12.88 ms | 33.83 ms | 2.63× | 38% |
| `datetime.strptime.1k` | 3.24 ms | 6.09 ms | 1.88× | 53% |
| `datetime.add_timedelta.100k` | 4.86 ms | 13.67 ms | 2.81× | 36% |
| `datetime.diff.100k` | 4.47 ms | 11.54 ms | 2.58× | 39% |
| `datetime.fromisoformat.10k` | 698.18 µs | 1.19 ms | 1.70× | 59% |
| `datetime.isoformat.100k` | 32.63 ms | 24.63 ms | 0.75× | 132% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 928.14 µs | 1.96 ms | 2.11× | 47% |
| `decimal.mul.10k` | 929.04 µs | 2.07 ms | 2.23× | 45% |
| `decimal.div.10k` | 1.11 ms | 4.39 ms | 3.94× | 25% |
| `fraction.add.1k` | 278.53 µs | 977.64 µs | 3.51× | 28% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 877 ns | 5.18 µs | 5.91× | 17% |
| `hashlib.sha256.100k` | 46.28 µs | 274.04 µs | 5.92× | 17% |
| `hashlib.md5.1k` | 1.41 µs | 3.95 µs | 2.81× | 36% |
| `hashlib.md5.100k` | 106.57 µs | 171.80 µs | 1.61× | 62% |
| `hashlib.sha1.1k` | 818 ns | 6.34 µs | 7.76× | 13% |
| `hashlib.sha1.100k` | 43.20 µs | 374.06 µs | 8.66× | 12% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 594 ns | 1.07 µs | 1.80× | 55% |
| `base64.encode.100k` | 41.62 µs | 57.84 µs | 1.39× | 72% |
| `base64.decode.1k` | 742 ns | 2.47 µs | 3.33× | 30% |
| `base64.decode.100k` | 38.54 µs | 197.22 µs | 5.12× | 20% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 6.20 µs | 5.95 µs | 0.96× | 104% |
| `zlib.compress.100k` | 88.24 µs | 152.88 µs | 1.73× | 58% |
| `zlib.decompress.1k` | 760 ns | 2.63 µs | 3.47× | 29% |
| `zlib.decompress.100k` | 18.57 µs | 60.95 µs | 3.28× | 30% |
| `zlib.crc32.1k` | 167 ns | 473 ns | 2.83× | 35% |
| `zlib.crc32.100k` | 5.94 µs | 35.35 µs | 5.95× | 17% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 3.94 ms | 5.48 ms | 1.39× | 72% |
| `random.randint.100k` | 12.85 ms | 6.14 ms | 0.48× | 209% |
| `random.shuffle.1k` | 10.14 ms | 349.05 µs | 0.03× | 2906% |
| `random.shuffle.10k` | 102.34 ms | 3.42 ms | 0.03× | 2990% |
| `random.choice.10k` | 1.33 ms | 583.19 µs | 0.44× | 228% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.12 ms | 57.28 µs | 0.03× | 3703% |
| `statistics.mean.100k` | 220.75 ms | 6.02 ms | 0.03× | 3669% |
| `statistics.median.1k` | 343.89 µs | 265.79 µs | 0.77× | 129% |
| `statistics.median.100k` | 112.25 ms | 83.28 ms | 0.74× | 135% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 23.51 µs | 88.26 µs | 3.75× | 27% |
| `csv.writerows.10k` | 2.74 ms | 9.72 ms | 3.55× | 28% |
| `csv.reader.100` | 15.69 µs | 37.76 µs | 2.41× | 42% |
| `csv.reader.10k` | 1.71 ms | 4.34 ms | 2.53× | 39% |
| `copy.copy_list.100` | 184 ns | 551 ns | 2.99× | 33% |
| `copy.copy_list.10k` | 14.16 µs | 9.95 µs | 0.70× | 142% |
| `copy.copy_list.100k` | 428.67 µs | 100.82 µs | 0.24× | 425% |
| `copy.deepcopy_list.100` | 143.68 µs | 263.97 µs | 1.84× | 54% |
| `copy.deepcopy_list.10k` | 15.73 ms | 29.24 ms | 1.86× | 54% |
| `copy.deepcopy_records.100` | 118.36 µs | 330.51 µs | 2.79× | 36% |
| `copy.deepcopy_records.10k` | 13.07 ms | 35.36 ms | 2.71× | 37% |
| `io.stringio_write.100` | 3.34 µs | 26.57 µs | 7.95× | 13% |
| `io.stringio_write.10k` | 824.92 µs | 2.09 ms | 2.53× | 40% |
| `io.bytesio_write.100` | 4.32 µs | 29.66 µs | 6.86× | 15% |
| `io.bytesio_write.10k` | 324.74 µs | 2.70 ms | 8.30× | 12% |
| `io.stringio_iter.100` | 11.73 µs | 39.68 µs | 3.38× | 30% |
| `io.stringio_iter.1k` | 112.47 µs | 399.61 µs | 3.55× | 28% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.64 µs | 3.33 µs | 0.91× | 109% |
| `json.dumps_ints.10k` | 223.75 µs | 175.72 µs | 0.79× | 127% |
| `json.dumps_ints.100k` | 2.22 ms | 1.88 ms | 0.85× | 118% |
| `json.loads_ints.100` | 4.37 µs | 1.68 µs | 0.38× | 261% |
| `json.loads_ints.10k` | 365.24 µs | 95.84 µs | 0.26× | 381% |
| `json.loads_ints.100k` | 4.65 ms | 1.03 ms | 0.22× | 449% |
| `json.dumps_floats.10k` | 3.10 ms | 1.12 ms | 0.36× | 276% |
| `json.dumps_floats.100k` | 30.54 ms | 10.85 ms | 0.36× | 282% |
| `json.loads_floats.10k` | 1.79 ms | 197.74 µs | 0.11× | 905% |
| `json.loads_floats.100k` | 18.61 ms | 2.35 ms | 0.13× | 793% |
| `json.dumps_strs.100` | 3.69 µs | 4.96 µs | 1.35× | 74% |
| `json.dumps_strs.10k` | 180.32 µs | 341.08 µs | 1.89× | 53% |
| `json.loads_strs.100` | 3.38 µs | 2.99 µs | 0.88× | 113% |
| `json.loads_strs.10k` | 232.76 µs | 271.89 µs | 1.17× | 86% |
| `json.dumps_records.100` | 50.62 µs | 49.90 µs | 0.99× | 101% |
| `json.dumps_records.10k` | 5.34 ms | 4.85 ms | 0.91× | 110% |
| `json.loads_records.100` | 51.38 µs | 36.60 µs | 0.71× | 140% |
| `json.loads_records.10k` | 5.95 ms | 4.28 ms | 0.72× | 139% |
| `json.dumps_dict.100` | 5.68 µs | 5.61 µs | 0.99× | 101% |
| `json.dumps_dict.10k` | 414.13 µs | 477.61 µs | 1.15× | 87% |
| `json.dumps_dict.100k` | 5.47 ms | 5.07 ms | 0.93× | 108% |
| `json.loads_dict.100` | 10.96 µs | 5.63 µs | 0.51× | 195% |
| `json.loads_dict.10k` | 1.35 ms | 697.85 µs | 0.52× | 193% |
| `json.loads_dict.100k` | 20.77 ms | 7.99 ms | 0.38× | 260% |
| `json.dumps_cjk_text.1k` | 4.30 µs | 10.85 µs | 2.52× | 40% |
| `json.dumps_cjk_text.10k` | 34.49 µs | 89.15 µs | 2.59× | 39% |
| `json.loads_cjk_text.1k` | 9.51 µs | 4.94 µs | 0.52× | 192% |
| `json.loads_cjk_text.10k` | 184.70 µs | 42.35 µs | 0.23× | 436% |
| `json.dumps_ascii_text.1k` | 2.04 µs | 2.82 µs | 1.38× | 72% |
| `json.dumps_ascii_text.100k` | 133.72 µs | 165.54 µs | 1.24× | 81% |
| `json.loads_ascii_text.1k` | 1.34 µs | 865 ns | 0.65× | 155% |
| `json.loads_ascii_text.100k` | 59.23 µs | 41.17 µs | 0.70× | 144% |
| `json.dumps_indent_records.100` | 55.09 µs | 39.84 µs | 0.72× | 138% |
| `json.dumps_indent_records.10k` | 6.14 ms | 3.65 ms | 0.59× | 168% |
| `json.dumps_sortkeys_dict.10k` | 1.18 ms | 2.19 ms | 1.85× | 54% |
| `json.roundtrip_records.100` | 100.53 µs | 81.53 µs | 0.81× | 123% |
| `json.roundtrip_records.10k` | 12.34 ms | 10.05 ms | 0.81× | 123% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 97.47 µs | 76.81 µs | 0.79× | 127% |
| `ser.dumps_ints.100k` | 996.79 µs | 839.89 µs | 0.84× | 119% |
| `ser.loads_ints.10k` | 113.17 µs | 51.05 µs | 0.45× | 222% |
| `ser.loads_ints.100k` | 1.53 ms | 633.26 µs | 0.41× | 242% |
| `ser.dumps_floats.100k` | 1.41 ms | 958.57 µs | 0.68× | 147% |
| `ser.loads_floats.100k` | 2.18 ms | 610.14 µs | 0.28× | 357% |
| `ser.dumps_strs.10k` | 490.57 µs | 142.87 µs | 0.29× | 343% |
| `ser.loads_strs.10k` | 238.44 µs | 267.57 µs | 1.12× | 89% |
| `ser.dumps_dict.10k` | 452.48 µs | 274.20 µs | 0.61× | 165% |
| `ser.dumps_dict.100k` | 9.00 ms | 2.49 ms | 0.28× | 361% |
| `ser.loads_dict.10k` | 798.02 µs | 562.51 µs | 0.70× | 142% |
| `ser.loads_dict.100k` | 12.06 ms | 6.48 ms | 0.54× | 186% |
| `ser.dumps_bytes.65k` | 1.61 µs | 12.26 µs | 7.61× | 13% |
| `ser.dumps_bytes.1M` | 242.48 µs | 211.60 µs | 0.87× | 115% |
| `ser.loads_bytes.65k` | 1.61 µs | 11.19 µs | 6.95× | 14% |
| `ser.loads_bytes.1M` | 251.64 µs | 124.38 µs | 0.49× | 202% |
| `ser.dumps_records.1k` | 267.53 µs | 188.77 µs | 0.71× | 142% |
| `ser.dumps_records.10k` | 3.82 ms | 2.03 ms | 0.53× | 188% |
| `ser.loads_records.1k` | 257.19 µs | 347.91 µs | 1.35× | 74% |
| `ser.loads_records.10k` | 4.08 ms | 3.71 ms | 0.91× | 110% |
| `ser.dumps_tuple.100k` | 1.14 ms | 839.01 µs | 0.74× | 136% |
| `ser.loads_tuple.100k` | 1.80 ms | 726.53 µs | 0.40× | 248% |
| `ser.dumps_bigints.1k` | 33.41 µs | 43.39 µs | 1.30× | 77% |
| `ser.loads_bigints.1k` | 28.54 µs | 42.57 µs | 1.49× | 67% |
| `ser.dumps_smalllists.10k` | 850.64 µs | 510.30 µs | 0.60× | 167% |
| `ser.loads_smalllists.10k` | 1.11 ms | 785.20 µs | 0.71× | 142% |
| `ser.dumps_instances.1k` | 478.80 µs | 183.39 µs | 0.38× | 261% |
| `ser.dumps_instances.10k` | 6.21 ms | 1.91 ms | 0.31× | 325% |
| `ser.loads_instances.1k` | 178.41 µs | 539.41 µs | 3.02× | 33% |
| `ser.loads_instances.10k` | 2.52 ms | 4.98 ms | 1.97× | 51% |
| `ser.dumps_small` | 670 ns | 450 ns | 0.67× | 149% |
| `ser.loads_small` | 629 ns | 634 ns | 1.01× | 99% |
| `ser.dumps_deep200` | 5.74 µs | 3.77 µs | 0.66× | 152% |
| `ser.loads_deep200` | 11.13 µs | 6.56 µs | 0.59× | 170% |
| `ser.roundtrip_records.1k` | 538.78 µs | 533.52 µs | 0.99× | 101% |
| `ser.roundtrip_records.10k` | 8.35 ms | 5.94 ms | 0.71× | 141% |
| `ser.roundtrip_bytes.1M` | 266.68 µs | 350.89 µs | 1.32× | 76% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 257.59 µs | 402.54 µs | 1.56× | 64% |
| `file.write_text.10k` | 1.16 ms | 2.22 ms | 1.92× | 52% |
| `file.read_text.1k` | 55.31 µs | 162.54 µs | 2.94× | 34% |
| `file.read_text.10k` | 692.13 µs | 1.15 ms | 1.66× | 60% |
| `file.readlines.1k` | 155.11 µs | 167.57 µs | 1.08× | 93% |
| `file.readlines.10k` | 1.49 ms | 1.26 ms | 0.85× | 118% |
| `file.write_bin.1k` | 189.00 µs | 195.20 µs | 1.03× | 97% |
| `file.write_bin.10k` | 458.45 µs | 456.18 µs | 1.00× | 100% |
| `file.read_bin.1k` | 57.85 µs | 53.28 µs | 0.92× | 109% |
| `file.read_bin.10k` | 88.45 µs | 183.88 µs | 2.08× | 48% |
| `file.iter_lines.1k` | 151.43 µs | 183.11 µs | 1.21× | 83% |
| `file.iter_lines.10k` | 1.57 ms | 1.40 ms | 0.89× | 112% |
| `file.print_to_file.1k` | 686.16 µs | 706.58 µs | 1.03× | 97% |
| `file.print_to_file.10k` | 5.89 ms | 7.14 ms | 1.21× | 82% |

### 4.29 u32str（53 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.66 ms | 4.09 ms | 1.54× | 65% |
| `utf8.cvt_from.10k` | 379 ns | 632 ns | 1.67× | 60% |
| `utf8.cvt_from.100k` | 2.38 µs | 4.32 µs | 1.81× | 55% |
| `utf8.cvt_to.10k` | 358 ns | 630 ns | 1.76× | 57% |
| `utf8.cvt_to.100k` | 2.40 µs | 4.68 µs | 1.95× | 51% |
| `utf8.cjk_index.100k` | 4.02 ms | 11.57 ms | 2.88× | 35% |
| `sidestr.cjk_index.100k` | 4.01 ms | 6.65 ms | 1.66× | 60% |
| `utf8.cjk_slice.1k` | 120 ns | 593 ns | 4.93× | 20% |
| `utf8.cjk_slice.10k` | 423 ns | 4.90 µs | 11.6× | 9% |
| `sidestr.cjk_slice.1k` | 115 ns | 479 ns | 4.16× | 24% |
| `sidestr.cjk_slice.10k` | 416 ns | 4.68 µs | 11.3× | 9% |
| `utf8.cjk_iter.10k` | 197.29 µs | 523.93 µs | 2.66× | 38% |
| `utf8.cjk_iter.100k` | 1.88 ms | 5.39 ms | 2.87× | 35% |
| `sidestr.cjk_iter.10k` | 188.31 µs | 540.49 µs | 2.87× | 35% |
| `sidestr.cjk_iter.100k` | 1.96 ms | 4.96 ms | 2.53× | 40% |
| `utf8.cjk_find.10k` | 337 ns | 600 ns | 1.78× | 56% |
| `utf8.cjk_find.100k` | 349 ns | 584 ns | 1.67× | 60% |
| `sidestr.cjk_find.10k` | 339 ns | 567 ns | 1.67× | 60% |
| `sidestr.cjk_find.100k` | 345 ns | 528 ns | 1.53× | 65% |
| `utf8.cjk_len.100k` | 2.72 ms | 2.25 ms | 0.83× | 121% |
| `sidestr.cjk_len.100k` | 2.76 ms | 2.30 ms | 0.83× | 120% |
| `utf8.cjk_index10k.10k` | 5.12 ms | 11.07 ms | 2.16× | 46% |
| `sidestr.cjk_index10k.10k` | 5.08 ms | 6.72 ms | 1.32× | 76% |
| `utf8.cjk_index_neg.10k` | 5.00 ms | 11.44 ms | 2.29× | 44% |
| `sidestr.cjk_index_neg.10k` | 5.19 ms | 7.33 ms | 1.41× | 71% |
| `utf8.cjk_step.10k` | 72.33 µs | 2.75 ms | 38.1× | 3% |
| `sidestr.cjk_step.10k` | 74.38 µs | 249.55 µs | 3.36× | 30% |
| `utf8.cjk_reverse.10k` | 458.23 µs | 3.98 ms | 8.69× | 12% |
| `sidestr.cjk_reverse.10k` | 484.93 µs | 1.14 ms | 2.35× | 42% |
| `utf8.cjk_rfind.100k` | 1.20 ms | 3.06 ms | 2.55× | 39% |
| `sidestr.cjk_rfind.100k` | 1.20 ms | 3.12 ms | 2.61× | 38% |
| `utf8.cjk_in.10k` | 2.68 ms | 7.91 ms | 2.95× | 34% |
| `sidestr.cjk_in.10k` | 2.83 ms | 8.36 ms | 2.95× | 34% |
| `utf8.cjk_count.100k` | 2.23 ms | 3.85 ms | 1.73× | 58% |
| `sidestr.cjk_count.100k` | 2.24 ms | 3.78 ms | 1.69× | 59% |
| `utf8.cjk_replace.10k` | 84.18 µs | 2.18 ms | 25.9× | 4% |
| `sidestr.cjk_replace.10k` | 84.45 µs | 2.29 ms | 27.1× | 4% |
| `utf8.cjk_split.100k` | 46.67 ms | 58.95 ms | 1.26× | 79% |
| `sidestr.cjk_split.100k` | 46.34 ms | 56.73 ms | 1.22× | 82% |
| `utf8.cjk_join.10k` | 10.30 ms | 5.88 ms | 0.57× | 175% |
| `sidestr.cjk_join.10k` | 10.30 ms | 5.35 ms | 0.52× | 192% |
| `utf8.cjk_upper.10k` | 29.64 ms | 226.54 ms | 7.64× | 13% |
| `sidestr.cjk_upper.10k` | 31.01 ms | 223.67 ms | 7.21× | 14% |
| `utf8.cjk_lower.10k` | 22.85 ms | 221.68 ms | 9.70× | 10% |
| `sidestr.cjk_lower.10k` | 24.59 ms | 230.23 ms | 9.36× | 11% |
| `utf8.cjk_startswith.100k` | 2.33 ms | 4.41 ms | 1.89× | 53% |
| `sidestr.cjk_startswith.100k` | 2.39 ms | 4.36 ms | 1.83× | 55% |
| `utf8.cjk_iter_ord.10k` | 25.64 ms | 54.05 ms | 2.11× | 47% |
| `sidestr.cjk_iter_ord.10k` | 25.58 ms | 52.55 ms | 2.05× | 49% |
| `utf8.cjk_cmp.10k` | 4.12 ms | 9.45 ms | 2.29× | 44% |
| `sidestr.cjk_cmp.10k` | 4.20 ms | 9.40 ms | 2.24× | 45% |
| `utf8.cjk_hash.100k` | 3.51 ms | 3.52 ms | 1.00× | 100% |
| `sidestr.cjk_hash.100k` | 3.77 ms | 3.43 ms | 0.91× | 110% |

## 5. 线程与序列化

线程用例里 `channel_copy`（拷贝语义，两侧对齐）与 `queue_ref`（CPython 传引用，不拷贝）成对出现；读法是：PyOnLua 线程间传对象必须付 `channel_copy` 的代价，而 CPython 多线程共享内存、原生只需要 `queue_ref` 的代价。`sharedq_*` 一组里 CPython 侧只是移动引用（不拷贝），PyOnLua 侧是真实的入队 / 出队拷贝，比值反映的是“拷贝 vs 不拷贝”加等待策略的差距，不是拷贝本身的快慢。

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 82.01 µs | 2.05 ms | 25.0× |
| `thread.spawn_join.10` | 707.24 µs | 4.17 ms | 5.89× |
| `thread.spawn_join.100` | 7.52 ms | 60.31 ms | 8.01× |
| `thread.spawn_join_seq.1` | 89.54 µs | 2.12 ms | 23.7× |
| `thread.spawn_join_seq.10` | 861.46 µs | 20.28 ms | 23.5× |
| `thread.spawn_join_seq.100` | 9.12 ms | 215.50 ms | 23.6× |
| `thread.spawn_join_args.1` | 81.50 µs | 2.09 ms | 25.6× |
| `thread.spawn_join_args.10` | 721.29 µs | 4.16 ms | 5.77× |
| `thread.spawn_join_args.100` | 7.51 ms | 57.66 ms | 7.68× |
| `thread.cpu_parallel.1` | 4.99 ms | 2.66 ms | 0.53× |
| `thread.cpu_parallel.2` | 10.80 ms | 3.18 ms | 0.29× |
| `thread.cpu_parallel.4` | 20.27 ms | 4.08 ms | 0.20× |
| `thread.cpu_parallel.8` | 38.56 ms | 4.86 ms | 0.13× |
| `thread.cpu_pool.1` | 4.67 ms | 628.41 µs | 0.13× |
| `thread.cpu_pool.2` | 9.94 ms | 781.25 µs | 0.08× |
| `thread.cpu_pool.4` | 20.14 ms | 1.19 ms | 0.06× |
| `thread.cpu_pool.8` | 41.56 ms | 1.39 ms | 0.03× |
| `thread.channel_copy.int.1000msgs` | 1.06 ms | 820.53 µs | 0.77× |
| `thread.channel_copy.str1k.100msgs` | 152.36 µs | 192.04 µs | 1.26× |
| `thread.channel_copy.bytes64k.20msgs` | 718.97 µs | 407.13 µs | 0.57× |
| `thread.channel_copy.list10k.20msgs` | 5.18 ms | 2.29 ms | 0.44× |
| `thread.channel_copy.dict10k.20msgs` | 32.96 ms | 13.94 ms | 0.42× |
| `thread.channel_copy.recs1k.10msgs` | 6.95 ms | 5.43 ms | 0.78× |
| `thread.sharedq_enq.1k.1000msgs` | 242.74 µs | 100.64 µs | 0.41× |
| `thread.sharedq_deq.1k.1000msgs` | 88.56 µs | 137.92 µs | 1.56× |
| `thread.sharedq_bytes.1k.1000msgs` | 742.87 µs | 563.39 µs | 0.76× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 493.01 µs | 602.11 µs | 1.22× |
| `thread.sharedq_enq.65k.20msgs` | 5.49 µs | 60.83 µs | 11.1× |
| `thread.sharedq_deq.65k.20msgs` | 2.00 µs | 118.44 µs | 59.3× |
| `thread.sharedq_bytes.65k.20msgs` | 38.49 µs | 410.08 µs | 10.7× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 35.52 µs | 413.44 µs | 11.6× |
| `thread.sharedq_enq.1M.5msgs` | 1.74 µs | 283.51 µs | 163× |
| `thread.sharedq_deq.1M.5msgs` | 712 ns | 319.01 µs | 448× |
| `thread.sharedq_bytes.1M.5msgs` | 28.39 µs | 1.50 ms | 52.9× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 28.47 µs | 1.33 ms | 46.6× |
| `thread.result_copy.bytes64k` | 144.91 µs | 2.21 ms | 15.3× |
| `thread.result_copy.list10k` | 574.50 µs | 2.34 ms | 4.07× |
| `thread.result_copy.recs1k` | 1.32 ms | 3.44 ms | 2.60× |
| `thread.shared_array_write.1` | 2.36 ms | 3.96 ms | 1.68× |
| `thread.shared_array_write.4` | 2.53 ms | 1.71 ms | 0.67× |
| `thread.shared_array_read.1` | 1.90 ms | 3.57 ms | 1.88× |
| `thread.shared_array_read.4` | 1.96 ms | 1.58 ms | 0.80× |
| `thread.pingpong.100` | 1.45 ms | 2.21 ms | 1.52× |

仅 CPython 可测（PyOnLua 无对应语义）：

| 用例 | CPython 每次 | 说明 |
|---|---:|---|
| `thread.queue_ref.int.1000msgs` | 559.97 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.str1k.100msgs` | 82.96 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.bytes64k.20msgs` | 37.62 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.list10k.20msgs` | 39.06 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.dict10k.20msgs` | 40.68 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.recs1k.10msgs` | 28.69 µs | PyOnLua 线程间不能传引用 |

## 6. 校验和不一致 / 未通过 / 不支持的用例（6）

| 用例 | 状态 | 说明 |
|---|---|---|
| `thread.queue_ref.int.1000msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM）：只能经 channel 序列化拷贝或 thread_shared 共享区 |
| `thread.queue_ref.str1k.100msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM）：只能经 channel 序列化拷贝或 thread_shared 共享区 |
| `thread.queue_ref.bytes64k.20msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM）：只能经 channel 序列化拷贝或 thread_shared 共享区 |
| `thread.queue_ref.list10k.20msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM）：只能经 channel 序列化拷贝或 thread_shared 共享区 |
| `thread.queue_ref.dict10k.20msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM）：只能经 channel 序列化拷贝或 thread_shared 共享区 |
| `thread.queue_ref.recs1k.10msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM）：只能经 channel 序列化拷贝或 thread_shared 共享区 |

## 7. 复现

```bat
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --rounds 2 --reps 3 --target 0.04   :: 全量测量（800 个用例，约 20 分钟），出报告
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --smoke                                :: 冒烟：快速跑一遍，只报失败
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --filter str --rounds 1 --no-report     :: 只跑一部分
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --from-json build\tmp\compare_2026-12-21.json   :: 不重测，用已落盘的结果 JSON 重建 §1–§7（JSON 默认落在 build/tmp，未入库）
build\pylua.exe benchmarks\vs_cpython\bench_suite.py list.append.10k                                          :: 单独跑一个用例
```

套件在 `benchmarks/vs_cpython/`：`bench_cases_core.py`（内置类型与语言特性）、`bench_cases_lib.py`（标准库 / 序列化 / 文件 IO / 线程）定义用例，`bench_kit.py`（注册、数据、运行时适配）、`bench_workers.py`（线程 worker）、`bench_suite.py`（两侧通用的计时 harness）、`run_compare.py`（编排与报告）。同一份源码在两个运行时上运行，差异只在适配层。

## 8. 结论（人工撰写）

本次测量在 `fiber` 分支当前工作树（VM 25 / ABI 12，release `-O2`，mimalloc 默认开）上进行；测量前已完成操作码槽位回收（5 对 `k` 位合并、`OP_MISC` 收编 7 条冷指令、`FORITER_ENUM/ZIP/REVERSED` 合并为 `FORITER_SPEC`，`OP_COUNT` 123 → 110），并包含近期 JIT 与迭代/异常/容器快路径更新。共 800 个用例，794 个可比，6 个不可比均为 `thread.queue_ref.*`（PyOnLua 无传引用语义，预期跳过）；**无校验和不一致**。

### 8.1 总览与历次对比

| 指标 | 2026-12-21 | 2026-12-23 复测 | 2026-12-24（本次） |
|---|---:|---:|---:|
| 可比较用例（同口径，排除 `u32str` 53 项） | 741 | 741 | **741** |
| 几何平均耗时比（PyOnLua / CPython） | 2.76× | 1.83× | **1.49×** |
| 中位耗时比 | 2.15× | 1.85× | **1.57×** |
| PyLua 更快（<1×） | 106 | 135 | **198** |
| 很慢（≥10×） | 97 | 25 | **16** |

含 `u32str` 全量 794 个可比用例：几何平均 **1.55×**、中位 **1.61×**；PyLua 更快 203 项、持平（1–1.5×）150 项、慢 1.5–10× 420 项、≥10× 21 项。整体较 2026-12-23 继续改善，且本次 opcode 槽位回收未引入热路径回退（见 §8.3）。

### 8.2 分组表现（本次）

- **优于 CPython**：`statistics` 0.14×、`random` 0.20×、`变量访问` 0.55×、`JSON` 0.69×、`序列化` 0.80×、`数值` 0.82×、`tuple` 0.89×。
- **接近持平**：`正则` 1.19×、`list` 1.24×、`文件IO` 1.29×、`控制流与异常` 1.40×、`函数调用` 1.41×、`bytes` 1.43×。
- **仍偏慢**：`类与对象` 2.13×、`heapq/bisect` 2.12×、`迭代器与生成器` 1.93×、`set` 1.85×、`字符串` 1.85×、`dict` 1.72×、`collections` 1.71×、`多线程` 2.57×（排除 `queue_ref` 后）；脚本层标准库 `hashlib` 4.69×、`decimal` 2.84×、`base64` 2.56×、`zlib` 2.61×、`csv/copy/io` 2.64×。

### 8.3 操作码槽位回收相关核验

| 用例 | 耗时比 | 说明 |
|---|---:|---|
| `int.add.100k` / `int.mul.100k` / `int.bitops.100k` | 0.13× | 热算术与位运算无回退 |
| `int.divmod.100k` | 0.15× | `IDIVK/MODK` 保留 |
| `range.for.100k` | 0.05× | 数值 for 快路径 |
| `iter.enumerate.100k` | 1.63× | `FORITER_SPEC` 子类型 0 |
| `iter.zip.100k` | 1.87× | `FORITER_SPEC` 子类型 1 |
| `iter.reversed.100k` | 2.27× | `FORITER_SPEC` 子类型 2 |
| `list.iter.100k` | 0.11× | 迭代器快路径保持 |
| `list.compr.10k` | 0.69× | 推导式仍快于 CPython |

补充验证：新增回归用例 `tests/suite/897_opcode_slot_reclaim.pyl` 覆盖全部 5 对 `k` 位合并、`OP_MISC` 7 个子操作码、`FORITER_SPEC` 三个子类型与 deopt；JIT 开/关及 `PYLUA_GC_STRESS=1` 输出一致；`build/tests.exe` 36460 passed / 0 failed，suite 713 passed / 0 failed，`build.sh check` PASS。

### 8.4 仍值得关注的最慢项

1. **共享队列/线程创建**：`thread.sharedq_deq/enq.*` 仍是 60–448×（阻塞等待为 sleep 退避）；`thread.spawn_join*` 约 24–26×（每线程独立 VM 启动开销）。`thread.pingpong.100` 已降至 1.52×。
2. **CJK/UTF-8 字符串路径**：`utf8.cjk_step.10k` 38.1×、`cjk_replace.10k` 25.9×、`sidestr.cjk_replace.10k` 27.1×、`cjk_slice` 约 11×（`u32str` 组几何平均 2.65×）。
3. **异常路径**：`exc.typeerror.10k` 11.1×、`exc.raise_valueerror.10k` 4.84×。
4. **对象/脚本层标准库**：`class.create.10k` 3.25×、`struct.pack.100k` 4.13×、`datetime.add_timedelta.100k` 2.81×、`hashlib` 组 4.69×。

### 8.5 局限与注意事项

- 单机一次测量（两侧交错 2 轮、每轮 3 次取最小，单轮目标 40 ms）；10% 以内的差异不宜解读。
- 线程用例受 Windows 调度与定时器粒度影响，波动大于其他组。
- CPython 为 GIL 版且 JIT 关闭；PyLua 为 release（`-O2`，mimalloc 默认开）。

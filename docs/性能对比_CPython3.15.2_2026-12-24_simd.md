# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-24，SIMD 轮）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论与对上次（2026-12-24 上午基线）的对照。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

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
| 几何平均耗时比（PyOnLua / CPython） | **1.40×**（相对速度 71%） |
| 中位耗时比 | 1.48× |
| PyLua 更快（<1×） | 245 |
| 持平（1–1.5×） | 161 |
| 慢（1.5–10×） | 367 |
| 很慢（≥10×） | 21 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 93 |
| 0.5–1× | 152 |
| 1–2× | 272 |
| 2–5× | 217 |
| 5–10× | 39 |
| 10–50× | 17 |
| ≥ 50× | 4 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.77× | 0.78× | 13 | 10 | 0 | 0 |
| 字符串 | 76 | 1.64× | 1.63× | 19 | 56 | 1 | 0 |
| 正则 | 12 | 1.09× | 1.00× | 7 | 5 | 0 | 0 |
| bytes | 46 | 1.32× | 1.25× | 14 | 31 | 1 | 0 |
| list | 99 | 0.74× | 1.02× | 48 | 51 | 0 | 0 |
| tuple | 12 | 0.44× | 0.72× | 7 | 5 | 0 | 0 |
| dict | 71 | 1.48× | 1.44× | 19 | 52 | 0 | 0 |
| set | 36 | 1.94× | 2.08× | 3 | 33 | 0 | 0 |
| 迭代器与生成器 | 61 | 2.02× | 2.36× | 6 | 55 | 0 | 0 |
| 函数调用 | 19 | 1.35× | 1.36× | 6 | 13 | 0 | 0 |
| 类与对象 | 37 | 2.10× | 1.89× | 1 | 36 | 0 | 0 |
| 变量访问 | 4 | 0.54× | 0.84× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.33× | 1.26× | 7 | 13 | 1 | 0 |
| collections | 12 | 1.78× | 1.97× | 0 | 12 | 0 | 0 |
| heapq/bisect | 14 | 2.33× | 2.41× | 0 | 14 | 0 | 0 |
| array/struct | 15 | 1.18× | 0.98× | 8 | 7 | 0 | 0 |
| datetime | 6 | 2.09× | 2.45× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.94× | 3.51× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 4.04× | 4.83× | 0 | 6 | 0 | 0 |
| base64 | 4 | 1.91× | 3.52× | 1 | 3 | 0 | 0 |
| zlib | 6 | 2.66× | 3.32× | 1 | 5 | 0 | 0 |
| random | 5 | 0.19× | 0.39× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.19× | 0.94× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 2.66× | 2.84× | 2 | 15 | 0 | 0 |
| JSON | 37 | 0.82× | 0.99× | 19 | 18 | 0 | 0 |
| 序列化 | 37 | 0.82× | 0.73× | 24 | 13 | 0 | 0 |
| 文件IO | 14 | 1.16× | 1.03× | 4 | 10 | 0 | 0 |
| 多线程 | 49 | 2.72× | 1.68× | 17 | 13 | 13 | 6 |
| u32str | 53 | 2.69× | 2.27× | 8 | 40 | 5 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `statistics.mean.1k` | 2.05 ms | 62.08 µs | 0.03× |
| `statistics.mean.100k` | 198.40 ms | 6.02 ms | 0.03× |
| `random.shuffle.10k` | 97.02 ms | 3.13 ms | 0.03× |
| `random.shuffle.1k` | 9.68 ms | 317.04 µs | 0.03× |
| `list.index_method.10k` | 444.62 µs | 15.39 µs | 0.03× |
| `list.count.10k` | 425.34 µs | 14.93 µs | 0.04× |
| `thread.cpu_pool.8` | 37.93 ms | 1.44 ms | 0.04× |
| `range.for.100k` | 1.67 ms | 91.24 µs | 0.05× |
| `thread.cpu_pool.4` | 18.80 ms | 1.23 ms | 0.07× |
| `list.sum.100k` | 261.30 µs | 17.23 µs | 0.07× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `thread.sharedq_deq.1M.5msgs` | 693 ns | 312.94 µs | 452× |
| `thread.sharedq_enq.1M.5msgs` | 2.16 µs | 538.03 µs | 249× |
| `thread.sharedq_deq.65k.20msgs` | 1.87 µs | 110.27 µs | 58.9× |
| `thread.sharedq_bytes.1M.5msgs` | 32.96 µs | 1.74 ms | 52.7× |
| `utf8.cjk_step.10k` | 70.12 µs | 3.01 ms | 42.9× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 34.53 µs | 1.43 ms | 41.5× |
| `thread.spawn_join_seq.10` | 772.69 µs | 21.18 ms | 27.4× |
| `thread.spawn_join.1` | 79.25 µs | 2.11 ms | 26.6× |
| `utf8.cjk_replace.10k` | 81.11 µs | 2.15 ms | 26.5× |
| `thread.spawn_join_seq.100` | 7.97 ms | 210.05 ms | 26.4× |
| `thread.spawn_join_args.1` | 81.00 µs | 2.12 ms | 26.2× |
| `thread.spawn_join_seq.1` | 80.85 µs | 2.12 ms | 26.2× |
| `sidestr.cjk_replace.10k` | 85.55 µs | 2.13 ms | 24.9× |
| `exc.typeerror.10k` | 1.95 ms | 43.50 ms | 22.3× |
| `thread.result_copy.bytes64k` | 142.92 µs | 2.23 ms | 15.6× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.66 ms | 426.06 µs | 0.12× | 859% |
| `int.mul.100k` | 3.61 ms | 461.97 µs | 0.13× | 781% |
| `int.divmod.100k` | 4.21 ms | 601.51 µs | 0.14× | 700% |
| `int.bitops.100k` | 5.06 ms | 616.53 µs | 0.12× | 821% |
| `int.powmod.10k` | 3.68 ms | 2.88 ms | 0.78× | 128% |
| `bigint.mul.10k` | 1.01 ms | 5.67 ms | 5.60× | 18% |
| `bigint.mul1024.1k` | 815.19 µs | 5.63 ms | 6.91× | 14% |
| `bigint.div2048d1024.1k` | 2.95 ms | 6.20 ms | 2.10× | 48% |
| `bigint.to_str1024.1k` | 2.40 ms | 3.75 ms | 1.57× | 64% |
| `bigint.from_str1024.1k` | 1.25 ms | 1.87 ms | 1.50× | 67% |
| `float.add.100k` | 1.23 ms | 297.37 µs | 0.24× | 413% |
| `float.mul.100k` | 1.85 ms | 412.11 µs | 0.22× | 449% |
| `float.div.100k` | 1.85 ms | 600.26 µs | 0.32× | 308% |
| `float.mixed.100k` | 2.90 ms | 627.95 µs | 0.22× | 461% |
| `float.sqrt.100k` | 3.63 ms | 2.53 ms | 0.70× | 143% |
| `float.trig.10k` | 1.40 ms | 1.03 ms | 0.73× | 137% |
| `int.to_str.10k` | 521.66 µs | 1.34 ms | 2.57× | 39% |
| `int.from_str.10k` | 540.87 µs | 496.51 µs | 0.92× | 109% |
| `float.str.10k` | 2.41 ms | 1.29 ms | 0.54× | 186% |
| `float.fmt_f.10k` | 1.15 ms | 3.96 ms | 3.45× | 29% |
| `float.fmt_3f.10k` | 1.38 ms | 3.15 ms | 2.28× | 44% |
| `float.fmt_e.10k` | 2.37 ms | 3.78 ms | 1.59× | 63% |
| `float.from_str.10k` | 993.58 µs | 1.99 ms | 2.00× | 50% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 233 ns | 486 ns | 2.09× | 48% |
| `str.concat_plus.1k` | 45.09 µs | 105.72 µs | 2.34× | 43% |
| `str.join.1` | 21 ns | 100 ns | 4.77× | 21% |
| `str.join.100` | 601 ns | 676 ns | 1.12× | 89% |
| `str.join.10k` | 51.92 µs | 59.55 µs | 1.15× | 87% |
| `str.join_ints.1` | 64 ns | 190 ns | 2.96× | 34% |
| `str.join_ints.100` | 4.15 µs | 4.30 µs | 1.04× | 96% |
| `str.join_ints.10k` | 372.44 µs | 515.67 µs | 1.38× | 72% |
| `str.repeat.100` | 59 ns | 104 ns | 1.76× | 57% |
| `str.repeat.10k` | 346 ns | 3.60 µs | 10.4× | 10% |
| `str.repeat.100k` | 3.32 µs | 29.62 µs | 8.92× | 11% |
| `str.slice.1` | 23 ns | 67 ns | 2.88× | 35% |
| `str.slice.100` | 35 ns | 105 ns | 2.97× | 34% |
| `str.slice.10k` | 232 ns | 1.61 µs | 6.92× | 14% |
| `str.index.100k` | 2.69 ms | 3.49 ms | 1.30× | 77% |
| `str.iter.1` | 18 ns | 60 ns | 3.26× | 31% |
| `str.iter.100` | 1.12 µs | 2.95 µs | 2.63× | 38% |
| `str.iter.10k` | 116.92 µs | 288.24 µs | 2.47× | 41% |
| `str.iter.100k` | 1.16 ms | 2.92 ms | 2.52× | 40% |
| `str.iter_ord.100` | 1.02 µs | 3.74 µs | 3.66× | 27% |
| `str.iter_ord.10k` | 88.85 µs | 352.79 µs | 3.97× | 25% |
| `str.iter_ord.100k` | 896.39 µs | 3.45 ms | 3.85× | 26% |
| `str.find_last.100` | 37 ns | 48 ns | 1.31× | 76% |
| `str.find_last.10k` | 989 ns | 386 ns | 0.39× | 256% |
| `str.find_last.100k` | 9.11 µs | 3.51 µs | 0.39× | 259% |
| `str.find_miss.100` | 36 ns | 46 ns | 1.27× | 79% |
| `str.find_miss.10k` | 1.02 µs | 376 ns | 0.37× | 270% |
| `str.find_miss.100k` | 8.98 µs | 3.24 µs | 0.36× | 277% |
| `str.count.100` | 68 ns | 78 ns | 1.15× | 87% |
| `str.count.10k` | 4.81 µs | 4.71 µs | 0.98× | 102% |
| `str.count.100k` | 47.43 µs | 45.50 µs | 0.96× | 104% |
| `str.replace.100` | 80 ns | 187 ns | 2.36× | 42% |
| `str.replace.10k` | 3.91 µs | 9.77 µs | 2.50× | 40% |
| `str.replace.100k` | 38.74 µs | 92.10 µs | 2.38× | 42% |
| `str.split_space.100` | 357 ns | 467 ns | 1.31× | 76% |
| `str.split_space.10k` | 31.19 µs | 34.75 µs | 1.11× | 90% |
| `str.split_space.100k` | 294.41 µs | 371.74 µs | 1.26× | 79% |
| `str.split_sep.1` | 46 ns | 94 ns | 2.04× | 49% |
| `str.split_sep.100` | 2.60 µs | 1.79 µs | 0.69× | 145% |
| `str.split_sep.10k` | 163.86 µs | 153.81 µs | 0.94× | 107% |
| `str.splitlines.1` | 74 ns | 324 ns | 4.40× | 23% |
| `str.splitlines.100` | 6.13 µs | 22.24 µs | 3.63× | 28% |
| `str.splitlines.10k` | 811.51 µs | 2.55 ms | 3.14× | 32% |
| `str.upper.100` | 63 ns | 82 ns | 1.31× | 76% |
| `str.upper.10k` | 2.36 µs | 1.57 µs | 0.66× | 150% |
| `str.upper.100k` | 24.60 µs | 12.43 µs | 0.51× | 198% |
| `str.lower.100` | 62 ns | 85 ns | 1.37× | 73% |
| `str.lower.10k` | 2.13 µs | 1.61 µs | 0.76× | 132% |
| `str.lower.100k` | 20.51 µs | 12.32 µs | 0.60× | 166% |
| `str.translate.100` | 378 ns | 178 ns | 0.47× | 212% |
| `str.translate.10k` | 5.62 µs | 9.06 µs | 1.61× | 62% |
| `str.cmp.1` | 1.84 ms | 3.00 ms | 1.63× | 61% |
| `str.cmp.100` | 18.81 µs | 34.44 µs | 1.83× | 55% |
| `str.hash.1` | 4.62 ms | 4.07 ms | 0.88× | 113% |
| `str.hash.10` | 465.02 µs | 395.97 µs | 0.85× | 117% |
| `str.hash.100` | 41.97 µs | 39.58 µs | 0.94× | 106% |
| `str.encode_ascii.100` | 42 ns | 131 ns | 3.11× | 32% |
| `str.encode_ascii.10k` | 233 ns | 1.53 µs | 6.56× | 15% |
| `str.encode_ascii.100k` | 1.84 µs | 11.44 µs | 6.23× | 16% |
| `str.encode_cjk.100` | 181 ns | 148 ns | 0.82× | 123% |
| `str.encode_cjk.10k` | 12.47 µs | 4.90 µs | 0.39× | 255% |
| `str.decode_ascii.100` | 46 ns | 140 ns | 3.01× | 33% |
| `str.decode_ascii.10k` | 522 ns | 1.80 µs | 3.45× | 29% |
| `str.decode_ascii.100k` | 4.51 µs | 14.18 µs | 3.14× | 32% |
| `str.decode_cjk.100` | 200 ns | 219 ns | 1.09× | 91% |
| `str.decode_cjk.10k` | 14.37 µs | 8.47 µs | 0.59× | 170% |
| `str.fmt_pct.10k` | 2.10 ms | 5.40 ms | 2.58× | 39% |
| `str.fmt_method.10k` | 2.69 ms | 4.66 ms | 1.74× | 58% |
| `str.fstring.10k` | 2.33 ms | 4.36 ms | 1.87× | 53% |
| `str.fstring_align.10k` | 5.34 ms | 7.79 ms | 1.46× | 69% |
| `str.isalpha.100k` | 3.07 ms | 4.28 ms | 1.40× | 72% |
| `str.chr_ord.100k` | 3.47 ms | 3.94 ms | 1.13× | 88% |
| `str.in_list.10k` | 1.31 ms | 1.70 ms | 1.30× | 77% |
| `str.startswith.100k` | 2.25 ms | 4.52 ms | 2.01× | 50% |
| `str.strip.100k` | 3.52 ms | 7.53 ms | 2.14× | 47% |
| `str.zfill_center.10k` | 1.36 ms | 3.01 ms | 2.20× | 45% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.30 µs | 2.94 µs | 0.89× | 112% |
| `re.search_hit.10k` | 340.61 µs | 313.85 µs | 0.92× | 109% |
| `re.search_miss.100` | 2.65 µs | 2.22 µs | 0.84× | 120% |
| `re.search_miss.10k` | 349.07 µs | 312.14 µs | 0.89× | 112% |
| `re.findall.100` | 2.93 µs | 2.99 µs | 1.02× | 98% |
| `re.findall.10k` | 184.03 µs | 183.22 µs | 1.00× | 100% |
| `re.sub.100` | 2.40 µs | 2.89 µs | 1.21× | 83% |
| `re.sub.10k` | 196.13 µs | 161.33 µs | 0.82× | 122% |
| `re.split.100` | 2.77 µs | 2.79 µs | 1.01× | 99% |
| `re.split.10k` | 190.85 µs | 145.18 µs | 0.76× | 131% |
| `re.compile_cached.10k` | 1.27 ms | 5.14 ms | 4.06× | 25% |
| `re.match_log.10k` | 4.26 ms | 6.11 ms | 1.43× | 70% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 21 ns | 39 ns | 1.83× | 55% |
| `bytes.join.100` | 731 ns | 573 ns | 0.78× | 127% |
| `bytes.join.10k` | 323.41 µs | 122.89 µs | 0.38× | 263% |
| `bytes.repeat.100` | 48 ns | 100 ns | 2.07× | 48% |
| `bytes.repeat.10k` | 333 ns | 3.64 µs | 10.9× | 9% |
| `bytes.repeat.100k` | 3.30 µs | 30.23 µs | 9.17× | 11% |
| `bytes.slice.1` | 29 ns | 74 ns | 2.58× | 39% |
| `bytes.slice.100` | 41 ns | 90 ns | 2.21× | 45% |
| `bytes.slice.10k` | 228 ns | 1.44 µs | 6.31× | 16% |
| `bytes.index.100k` | 2.24 ms | 1.85 ms | 0.83× | 121% |
| `bytes.iter.100` | 1.27 µs | 1.80 µs | 1.42× | 70% |
| `bytes.iter.10k` | 140.75 µs | 176.32 µs | 1.25× | 80% |
| `bytes.iter.100k` | 1.46 ms | 1.75 ms | 1.20× | 84% |
| `bytes.sum.100` | 296 ns | 643 ns | 2.17× | 46% |
| `bytes.sum.10k` | 23.86 µs | 56.31 µs | 2.36× | 42% |
| `bytes.sum.100k` | 228.83 µs | 565.54 µs | 2.47× | 40% |
| `bytes.find_last.100` | 43 ns | 46 ns | 1.06× | 95% |
| `bytes.find_last.10k` | 1000 ns | 382 ns | 0.38× | 262% |
| `bytes.find_last.100k` | 8.99 µs | 3.34 µs | 0.37× | 269% |
| `bytes.hex.100` | 88 ns | 128 ns | 1.45× | 69% |
| `bytes.hex.10k` | 5.16 µs | 6.15 µs | 1.19× | 84% |
| `bytes.hex.100k` | 49.62 µs | 53.41 µs | 1.08× | 93% |
| `bytes.fromhex.100` | 138 ns | 223 ns | 1.62× | 62% |
| `bytes.fromhex.10k` | 8.93 µs | 12.19 µs | 1.36× | 73% |
| `bytes.fromhex.100k` | 87.86 µs | 116.74 µs | 1.33× | 75% |
| `bytes.split.1` | 40 ns | 93 ns | 2.30× | 43% |
| `bytes.split.100` | 1.59 µs | 1.99 µs | 1.25× | 80% |
| `bytes.split.10k` | 203.16 µs | 454.52 µs | 2.24× | 45% |
| `bytes.replace.100` | 104 ns | 102 ns | 0.98× | 102% |
| `bytes.replace.10k` | 5.07 µs | 3.37 µs | 0.66× | 150% |
| `bytes.replace.100k` | 53.05 µs | 31.20 µs | 0.59× | 170% |
| `bytes.from_list.1` | 47 ns | 53 ns | 1.12× | 90% |
| `bytes.from_list.100` | 335 ns | 175 ns | 0.52× | 191% |
| `bytes.from_list.10k` | 26.84 µs | 13.65 µs | 0.51× | 197% |
| `int.to_bytes.100k` | 4.51 ms | 8.53 ms | 1.89× | 53% |
| `int.from_bytes.100k` | 6.67 ms | 8.08 ms | 1.21× | 82% |
| `bytearray.append.1` | 124 ns | 160 ns | 1.30× | 77% |
| `bytearray.append.100` | 2.12 µs | 2.07 µs | 0.98× | 102% |
| `bytearray.append.10k` | 189.13 µs | 182.15 µs | 0.96× | 104% |
| `bytearray.extend.100` | 110 ns | 160 ns | 1.46× | 69% |
| `bytearray.extend.10k` | 5.55 µs | 4.38 µs | 0.79× | 127% |
| `bytearray.index.100k` | 2.32 ms | 1.88 ms | 0.81× | 123% |
| `bytearray.iter.100` | 1.31 µs | 1.80 µs | 1.37× | 73% |
| `bytearray.iter.10k` | 145.92 µs | 177.03 µs | 1.21× | 82% |
| `memoryview.iter.10k` | 162.72 µs | 205.21 µs | 1.26× | 79% |
| `memoryview.iter.100k` | 1.66 ms | 2.03 ms | 1.22× | 82% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 11.49 ms | 9.35 ms | 0.81× | 123% |
| `list.from_range.1` | 72 ns | 117 ns | 1.64× | 61% |
| `list.from_range.100` | 269 ns | 285 ns | 1.06× | 95% |
| `list.from_range.10k` | 75.32 µs | 10.90 µs | 0.14× | 691% |
| `list.from_range.100k` | 916.92 µs | 133.88 µs | 0.15× | 685% |
| `list.append.1` | 84 ns | 139 ns | 1.65× | 60% |
| `list.append.100` | 1.47 µs | 2.23 µs | 1.52× | 66% |
| `list.append.10k` | 176.58 µs | 182.41 µs | 1.03× | 97% |
| `list.append.100k` | 2.23 ms | 2.20 ms | 0.99× | 101% |
| `list.compr.1` | 71 ns | 109 ns | 1.53× | 65% |
| `list.compr.100` | 1.45 µs | 1.65 µs | 1.13× | 88% |
| `list.compr.10k` | 233.59 µs | 137.67 µs | 0.59× | 170% |
| `list.compr.100k` | 2.77 ms | 1.71 ms | 0.62× | 162% |
| `list.compr_cond.100` | 2.61 µs | 2.63 µs | 1.01× | 99% |
| `list.compr_cond.10k` | 332.50 µs | 225.01 µs | 0.68× | 148% |
| `list.extend.100` | 139 ns | 201 ns | 1.45× | 69% |
| `list.extend.10k` | 12.81 µs | 7.76 µs | 0.61× | 165% |
| `list.extend.100k` | 307.31 µs | 109.69 µs | 0.36× | 280% |
| `list.iter.100` | 1.08 µs | 221 ns | 0.20× | 489% |
| `list.iter.10k` | 109.07 µs | 17.23 µs | 0.16× | 633% |
| `list.iter.100k` | 1.61 ms | 173.22 µs | 0.11× | 931% |
| `list.sum.100` | 291 ns | 76 ns | 0.26× | 381% |
| `list.sum.10k` | 22.73 µs | 1.87 µs | 0.08× | 1217% |
| `list.sum.100k` | 261.30 µs | 17.23 µs | 0.07× | 1517% |
| `list.index.100` | 2.77 ms | 2.04 ms | 0.74× | 135% |
| `list.index.10k` | 3.30 ms | 2.13 ms | 0.64× | 155% |
| `list.slice_copy.100` | 133 ns | 213 ns | 1.61× | 62% |
| `list.slice_copy.10k` | 13.04 µs | 8.12 µs | 0.62× | 161% |
| `list.slice_copy.100k` | 299.32 µs | 99.82 µs | 0.33× | 300% |
| `list.slice_step.100` | 69 ns | 193 ns | 2.81× | 36% |
| `list.slice_step.10k` | 9.30 µs | 6.77 µs | 0.73× | 137% |
| `list.slice_step.100k` | 291.66 µs | 77.84 µs | 0.27× | 375% |
| `list.stack.100k` | 3.63 ms | 3.21 ms | 0.89× | 113% |
| `list.insert0.1` | 90 ns | 143 ns | 1.59× | 63% |
| `list.insert0.100` | 3.27 µs | 3.20 µs | 0.98× | 102% |
| `list.insert0.1k` | 105.86 µs | 62.32 µs | 0.59× | 170% |
| `list.pop0.1` | 43 ns | 113 ns | 2.62× | 38% |
| `list.pop0.100` | 2.63 µs | 3.83 µs | 1.45× | 69% |
| `list.pop0.1k` | 49.90 µs | 57.64 µs | 1.16× | 87% |
| `list.del0.1` | 75 ns | 173 ns | 2.30× | 44% |
| `list.del0.100` | 2.76 µs | 3.85 µs | 1.39× | 72% |
| `list.del0.1k` | 122.21 µs | 55.84 µs | 0.46× | 219% |
| `list.in_last.1` | 1.98 ms | 2.95 ms | 1.49× | 67% |
| `list.in_last.100` | 485.74 µs | 88.75 µs | 0.18× | 547% |
| `list.in_last.10k` | 487.92 µs | 45.07 µs | 0.09× | 1083% |
| `list.in_miss.1` | 2.10 ms | 2.97 ms | 1.41× | 71% |
| `list.in_miss.100` | 486.11 µs | 76.16 µs | 0.16× | 638% |
| `list.in_miss.10k` | 486.85 µs | 45.53 µs | 0.09× | 1069% |
| `list.index_method.100` | 470.22 µs | 48.13 µs | 0.10× | 977% |
| `list.index_method.10k` | 444.62 µs | 15.39 µs | 0.03× | 2889% |
| `list.count.100` | 444.93 µs | 45.73 µs | 0.10× | 973% |
| `list.count.10k` | 425.34 µs | 14.93 µs | 0.04× | 2849% |
| `list.reverse_slice.100` | 154 ns | 284 ns | 1.84× | 54% |
| `list.reverse_slice.10k` | 12.90 µs | 13.54 µs | 1.05× | 95% |
| `list.reverse_slice.100k` | 285.86 µs | 148.37 µs | 0.52× | 193% |
| `list.reverse.100` | 163 ns | 238 ns | 1.46× | 68% |
| `list.reverse.10k` | 15.66 µs | 11.30 µs | 0.72× | 139% |
| `list.reverse.100k` | 375.75 µs | 148.61 µs | 0.40× | 253% |
| `list.sort_int.1` | 75 ns | 166 ns | 2.20× | 45% |
| `list.sort_int.100` | 2.68 µs | 5.88 µs | 2.19× | 46% |
| `list.sort_int.10k` | 790.71 µs | 715.16 µs | 0.90× | 111% |
| `list.sort_float.100` | 2.37 µs | 5.27 µs | 2.22× | 45% |
| `list.sort_float.10k` | 742.25 µs | 685.90 µs | 0.92× | 108% |
| `list.sort_str.100` | 3.94 µs | 9.33 µs | 2.37× | 42% |
| `list.sort_str.1k` | 72.47 µs | 96.81 µs | 1.34× | 75% |
| `list.sort_presorted.100` | 419 ns | 1.24 µs | 2.96× | 34% |
| `list.sort_presorted.10k` | 33.03 µs | 82.39 µs | 2.49× | 40% |
| `list.sort_revsorted.100` | 498 ns | 1.25 µs | 2.50× | 40% |
| `list.sort_revsorted.10k` | 42.38 µs | 84.79 µs | 2.00× | 50% |
| `list.sort_key_lambda.100` | 5.33 µs | 8.12 µs | 1.52× | 66% |
| `list.sort_key_lambda.1k` | 74.85 µs | 70.50 µs | 0.94× | 106% |
| `list.sort_key_tuple.100` | 5.11 µs | 8.99 µs | 1.76× | 57% |
| `list.sort_key_tuple.1k` | 70.61 µs | 73.57 µs | 1.04× | 96% |
| `list.sort_key_itemgetter.100` | 3.48 µs | 14.61 µs | 4.20× | 24% |
| `list.sort_key_itemgetter.1k` | 55.00 µs | 128.81 µs | 2.34× | 43% |
| `list.sort_inplace.100` | 2.60 µs | 5.13 µs | 1.97× | 51% |
| `list.sort_inplace.10k` | 790.44 µs | 650.07 µs | 0.82× | 122% |
| `list.min_max.100` | 938.51 µs | 273.82 µs | 0.29× | 343% |
| `list.min_max.10k` | 834.19 µs | 191.94 µs | 0.23× | 435% |
| `list.min_max.100k` | 875.77 µs | 189.47 µs | 0.22× | 462% |
| `list.map_lambda.100` | 3.08 µs | 5.00 µs | 1.62× | 62% |
| `list.map_lambda.10k` | 312.48 µs | 449.52 µs | 1.44× | 70% |
| `list.compr_call.100` | 2.56 µs | 3.78 µs | 1.48× | 68% |
| `list.compr_call.10k` | 307.83 µs | 331.95 µs | 1.08× | 93% |
| `list.filter.100` | 1.16 µs | 1.37 µs | 1.18× | 85% |
| `list.filter.10k` | 117.74 µs | 115.53 µs | 0.98× | 102% |
| `list.filter.100k` | 1.33 ms | 1.20 ms | 0.90× | 111% |
| `list.zip.100` | 1.78 µs | 2.41 µs | 1.35× | 74% |
| `list.zip.10k` | 310.37 µs | 518.27 µs | 1.67× | 60% |
| `list.enumerate.100` | 1.30 µs | 2.36 µs | 1.82× | 55% |
| `list.enumerate.10k` | 264.24 µs | 515.68 µs | 1.95× | 51% |
| `list.copy.100` | 147 ns | 152 ns | 1.03× | 97% |
| `list.copy.10k` | 12.78 µs | 4.78 µs | 0.37× | 268% |
| `list.copy.100k` | 449.62 µs | 75.08 µs | 0.17× | 599% |
| `list.mul.100` | 136 ns | 189 ns | 1.39× | 72% |
| `list.mul.10k` | 4.24 µs | 3.99 µs | 0.94× | 106% |
| `list.mul.100k` | 53.59 µs | 54.73 µs | 1.02× | 98% |
| `list.unpack10.100k` | 2.50 ms | 2.67 ms | 1.07× | 94% |
| `list.starargs10.100k` | 8.95 ms | 16.52 ms | 1.85× | 54% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.57 ms | 6.61 ms | 1.19× | 84% |
| `tuple.build.1` | 23 ns | 68 ns | 2.98× | 34% |
| `tuple.build.100` | 152 ns | 153 ns | 1.01× | 99% |
| `tuple.build.10k` | 12.96 µs | 29.92 µs | 2.31× | 43% |
| `tuple.unpack5.100k` | 1.94 ms | 1.97 ms | 1.01× | 99% |
| `tuple.index.100k` | 1.92 ms | 1.39 ms | 0.72× | 139% |
| `tuple.iter.100` | 1.02 µs | 233 ns | 0.23× | 436% |
| `tuple.iter.10k` | 103.36 µs | 17.18 µs | 0.17× | 602% |
| `tuple.iter.100k` | 1.60 ms | 171.45 µs | 0.11× | 935% |
| `tuple.sum.100` | 235 ns | 77 ns | 0.33× | 306% |
| `tuple.sum.10k` | 20.18 µs | 1.90 µs | 0.09× | 1062% |
| `tuple.sum.100k` | 228.73 µs | 17.68 µs | 0.08× | 1294% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.55 ms | 16.58 ms | 1.74× | 58% |
| `dict.build_int.1` | 74 ns | 172 ns | 2.31× | 43% |
| `dict.build_int.100` | 2.02 µs | 3.75 µs | 1.86× | 54% |
| `dict.build_int.10k` | 355.71 µs | 443.74 µs | 1.25× | 80% |
| `dict.build_int.100k` | 5.37 ms | 5.33 ms | 0.99× | 101% |
| `dict.build_str.1` | 42 ns | 164 ns | 3.94× | 25% |
| `dict.build_str.100` | 2.04 µs | 4.61 µs | 2.26× | 44% |
| `dict.build_str.10k` | 400.62 µs | 554.95 µs | 1.39× | 72% |
| `dict.build_str.100k` | 6.49 ms | 6.86 ms | 1.06× | 95% |
| `dict.get_int.1` | 2.95 ms | 2.73 ms | 0.92× | 108% |
| `dict.get_int.100` | 2.96 ms | 2.99 ms | 1.01× | 99% |
| `dict.get_int.10k` | 3.14 ms | 3.36 ms | 1.07× | 93% |
| `dict.get_str.1` | 2.92 ms | 2.60 ms | 0.89× | 112% |
| `dict.get_str.100` | 3.29 ms | 3.46 ms | 1.05× | 95% |
| `dict.get_str.10k` | 3.93 ms | 3.79 ms | 0.96× | 104% |
| `dict.in_miss.1` | 2.81 ms | 4.37 ms | 1.56× | 64% |
| `dict.in_miss.100` | 3.49 ms | 4.61 ms | 1.32× | 76% |
| `dict.in_miss.10k` | 4.91 ms | 4.85 ms | 0.99× | 101% |
| `dict.get_default.1` | 3.61 ms | 4.87 ms | 1.35× | 74% |
| `dict.get_default.100` | 4.21 ms | 5.27 ms | 1.25× | 80% |
| `dict.get_default.10k` | 5.38 ms | 5.44 ms | 1.01× | 99% |
| `dict.set_overwrite.1` | 2.72 ms | 2.33 ms | 0.86× | 117% |
| `dict.set_overwrite.100` | 26.42 µs | 31.98 µs | 1.21× | 83% |
| `dict.set_overwrite.10k` | 393 ns | 492 ns | 1.25× | 80% |
| `dict.del_add.1` | 156 ns | 414 ns | 2.65× | 38% |
| `dict.del_add.100` | 4.45 µs | 11.49 µs | 2.58× | 39% |
| `dict.del_add.10k` | 732.90 µs | 1.23 ms | 1.68× | 59% |
| `dict.iter_keys.1` | 40 ns | 48 ns | 1.20× | 83% |
| `dict.iter_keys.100` | 1.14 µs | 1.12 µs | 0.98× | 102% |
| `dict.iter_keys.10k` | 115.92 µs | 109.20 µs | 0.94× | 106% |
| `dict.iter_keys.100k` | 1.23 ms | 1.08 ms | 0.88× | 114% |
| `dict.iter_values.100` | 1.27 µs | 1.21 µs | 0.95× | 105% |
| `dict.iter_values.10k` | 124.12 µs | 114.13 µs | 0.92× | 109% |
| `dict.iter_values.100k` | 1.79 ms | 1.14 ms | 0.64× | 156% |
| `dict.iter_items.100` | 1.66 µs | 4.27 µs | 2.57× | 39% |
| `dict.iter_items.10k` | 165.66 µs | 429.61 µs | 2.59× | 39% |
| `dict.iter_items.100k` | 2.16 ms | 4.47 ms | 2.07× | 48% |
| `dict.items_list.1` | 7.80 ms | 14.14 ms | 1.81× | 55% |
| `dict.items_list.100` | 985.00 µs | 2.34 ms | 2.38× | 42% |
| `dict.items_list.10k` | 1.76 ms | 3.39 ms | 1.93× | 52% |
| `dict.keys_list.1` | 6.54 ms | 11.97 ms | 1.83× | 55% |
| `dict.keys_list.100` | 281.82 µs | 428.56 µs | 1.52× | 66% |
| `dict.keys_list.10k` | 210.98 µs | 320.15 µs | 1.52× | 66% |
| `dict.compr.1` | 78 ns | 152 ns | 1.95× | 51% |
| `dict.compr.100` | 2.49 µs | 3.10 µs | 1.24× | 80% |
| `dict.compr.10k` | 438.83 µs | 394.18 µs | 0.90× | 111% |
| `dict.zip.1` | 15.33 ms | 22.18 ms | 1.45× | 69% |
| `dict.zip.100` | 2.19 ms | 1.77 ms | 0.81× | 124% |
| `dict.zip.10k` | 3.32 ms | 2.17 ms | 0.65× | 153% |
| `dict.fromkeys.1` | 9.97 ms | 20.00 ms | 2.01× | 50% |
| `dict.fromkeys.100` | 1.77 ms | 1.06 ms | 0.60× | 167% |
| `dict.fromkeys.10k` | 2.56 ms | 1.51 ms | 0.59× | 169% |
| `dict.copy.1` | 48 ns | 115 ns | 2.39× | 42% |
| `dict.copy.100` | 246 ns | 807 ns | 3.27× | 31% |
| `dict.copy.10k` | 20.20 µs | 118.16 µs | 5.85× | 17% |
| `dict.copy.100k` | 1.26 ms | 1.41 ms | 1.12× | 89% |
| `dict.update.1` | 6.47 ms | 13.30 ms | 2.05× | 49% |
| `dict.update.100` | 242.23 µs | 816.54 µs | 3.37× | 30% |
| `dict.update.10k` | 202.53 µs | 1.17 ms | 5.80× | 17% |
| `dict.merge_bar.1` | 5.67 ms | 13.85 ms | 2.44× | 41% |
| `dict.merge_bar.100` | 1.64 ms | 2.36 ms | 1.44× | 69% |
| `dict.merge_bar.10k` | 4.12 ms | 3.43 ms | 0.83× | 120% |
| `dict.setdefault.100` | 4.17 µs | 9.90 µs | 2.37× | 42% |
| `dict.setdefault.1k` | 37.90 µs | 90.97 µs | 2.40× | 42% |
| `dict.pop.1` | 7.50 ms | 17.51 ms | 2.34× | 43% |
| `dict.pop.100` | 3.03 ms | 4.77 ms | 1.58× | 63% |
| `dict.pop.10k` | 3.53 ms | 5.32 ms | 1.51× | 66% |
| `dict.nested_access.100k` | 3.45 ms | 2.58 ms | 0.75× | 134% |
| `dict.wordcount.100` | 3.67 µs | 7.92 µs | 2.16× | 46% |
| `dict.wordcount.10k` | 329.36 µs | 627.20 µs | 1.90× | 53% |
| `dict.len.100k` | 1.70 ms | 2.22 ms | 1.30× | 77% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 8.87 ms | 23.62 ms | 2.66× | 38% |
| `set.build.1` | 98 ns | 236 ns | 2.40× | 42% |
| `set.build.100` | 1.85 µs | 5.58 µs | 3.01× | 33% |
| `set.build.10k` | 349.64 µs | 592.40 µs | 1.69× | 59% |
| `set.build.100k` | 3.99 ms | 7.10 ms | 1.78× | 56% |
| `set.from_list.100` | 900 ns | 2.83 µs | 3.15× | 32% |
| `set.from_list.10k` | 360.49 µs | 413.83 µs | 1.15× | 87% |
| `set.from_list.100k` | 3.14 ms | 4.79 ms | 1.53× | 66% |
| `set.in_int.1` | 3.16 ms | 4.44 ms | 1.41× | 71% |
| `set.in_int.100` | 3.17 ms | 4.93 ms | 1.55× | 64% |
| `set.in_int.10k` | 3.39 ms | 5.03 ms | 1.48× | 68% |
| `set.in_miss.1` | 2.80 ms | 4.42 ms | 1.58× | 63% |
| `set.in_miss.100` | 2.80 ms | 6.28 ms | 2.25× | 45% |
| `set.in_miss.10k` | 3.02 ms | 5.66 ms | 1.87× | 53% |
| `set.in_str.100` | 3.28 ms | 6.29 ms | 1.92× | 52% |
| `set.in_str.10k` | 3.67 ms | 6.06 ms | 1.65× | 61% |
| `set.discard_half.100` | 1.81 ms | 5.18 ms | 2.85× | 35% |
| `set.discard_half.10k` | 3.15 ms | 6.54 ms | 2.08× | 48% |
| `set.iter.100` | 1.27 µs | 861 ns | 0.68× | 147% |
| `set.iter.10k` | 127.79 µs | 82.55 µs | 0.65× | 155% |
| `set.iter.100k` | 1.73 ms | 819.52 µs | 0.47× | 211% |
| `set.union.1` | 5.66 ms | 15.59 ms | 2.75× | 36% |
| `set.union.100` | 1.24 ms | 6.17 ms | 4.98× | 20% |
| `set.union.10k` | 4.08 ms | 7.85 ms | 1.92× | 52% |
| `set.intersection.1` | 5.77 ms | 14.20 ms | 2.46× | 41% |
| `set.intersection.100` | 829.42 µs | 2.79 ms | 3.36× | 30% |
| `set.intersection.10k` | 2.64 ms | 3.79 ms | 1.44× | 70% |
| `set.difference.1` | 4.90 ms | 11.51 ms | 2.35× | 43% |
| `set.difference.100` | 678.57 µs | 2.71 ms | 4.00× | 25% |
| `set.difference.10k` | 2.38 ms | 3.71 ms | 1.56× | 64% |
| `set.compr.100` | 1.67 µs | 4.32 µs | 2.59× | 39% |
| `set.compr.10k` | 383.22 µs | 455.86 µs | 1.19× | 84% |
| `set.dedupe.100` | 828.43 µs | 2.75 ms | 3.33× | 30% |
| `set.dedupe.10k` | 1.65 ms | 3.88 ms | 2.35× | 42% |
| `set.list.100` | 331.91 µs | 911.19 µs | 2.75× | 36% |
| `set.list.10k` | 219.07 µs | 624.36 µs | 2.85× | 35% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.01 µs | 158 ns | 0.16× | 642% |
| `range.for.10k` | 115.64 µs | 9.12 µs | 0.08× | 1267% |
| `range.for.100k` | 1.67 ms | 91.24 µs | 0.05× | 1833% |
| `range.sum.100` | 360 ns | 1.77 µs | 4.92× | 20% |
| `range.sum.10k` | 58.47 µs | 162.78 µs | 2.78× | 36% |
| `range.sum.100k` | 607.75 µs | 1.61 ms | 2.65× | 38% |
| `range.index.100k` | 3.67 ms | 2.54 ms | 0.69× | 144% |
| `gen.func.100` | 1.49 µs | 3.35 µs | 2.25× | 45% |
| `gen.func.10k` | 161.60 µs | 254.00 µs | 1.57× | 64% |
| `gen.func.100k` | 1.61 ms | 2.53 ms | 1.57× | 64% |
| `gen.exp.100` | 2.05 µs | 3.44 µs | 1.68× | 60% |
| `gen.exp.10k` | 221.09 µs | 262.55 µs | 1.19× | 84% |
| `gen.exp.100k` | 3.45 ms | 3.10 ms | 0.90× | 112% |
| `gen.yield_from.100` | 1.54 µs | 12.33 µs | 8.02× | 12% |
| `gen.yield_from.10k` | 165.69 µs | 1.06 ms | 6.39× | 16% |
| `gen.yield_from.100k` | 1.69 ms | 10.67 ms | 6.30× | 16% |
| `gen.pipeline.100` | 2.40 µs | 4.78 µs | 1.99× | 50% |
| `gen.pipeline.10k` | 268.65 µs | 334.74 µs | 1.25× | 80% |
| `gen.pipeline.100k` | 2.73 ms | 3.39 ms | 1.24× | 80% |
| `gen.map_lambda.100` | 2.67 µs | 4.66 µs | 1.74× | 57% |
| `gen.map_lambda.10k` | 273.32 µs | 432.79 µs | 1.58× | 63% |
| `gen.map_lambda.100k` | 2.89 ms | 4.33 ms | 1.50× | 67% |
| `gen.filter_lambda.100` | 2.71 µs | 4.37 µs | 1.61× | 62% |
| `gen.filter_lambda.10k` | 253.93 µs | 410.15 µs | 1.62× | 62% |
| `gen.filter_lambda.100k` | 2.58 ms | 4.08 ms | 1.58× | 63% |
| `iter.next.100` | 1.83 µs | 2.53 µs | 1.38× | 72% |
| `iter.next.10k` | 209.53 µs | 234.93 µs | 1.12× | 89% |
| `iter.next.100k` | 2.70 ms | 2.34 ms | 0.87× | 115% |
| `iter.enumerate.100` | 1.80 µs | 4.65 µs | 2.58× | 39% |
| `iter.enumerate.10k` | 224.43 µs | 451.75 µs | 2.01× | 50% |
| `iter.enumerate.100k` | 2.95 ms | 4.45 ms | 1.51× | 66% |
| `iter.zip.100` | 1.90 µs | 5.24 µs | 2.76× | 36% |
| `iter.zip.10k` | 219.79 µs | 505.75 µs | 2.30× | 43% |
| `iter.zip.100k` | 2.81 ms | 5.07 ms | 1.81× | 55% |
| `iter.pairwise.100` | 2.59 µs | 11.95 µs | 4.61× | 22% |
| `iter.pairwise.10k` | 252.59 µs | 1.08 ms | 4.29× | 23% |
| `iter.pairwise.100k` | 3.77 ms | 11.36 ms | 3.01× | 33% |
| `itertools.chain.100` | 867 ns | 3.65 µs | 4.21× | 24% |
| `itertools.chain.10k` | 73.51 µs | 280.73 µs | 3.82× | 26% |
| `itertools.chain.100k` | 795.21 µs | 2.79 ms | 3.51× | 28% |
| `itertools.accumulate.100` | 1.00 µs | 2.58 µs | 2.58× | 39% |
| `itertools.accumulate.10k` | 106.62 µs | 231.65 µs | 2.17× | 46% |
| `itertools.islice_count.100` | 529 ns | 2.78 µs | 5.25× | 19% |
| `itertools.islice_count.10k` | 71.50 µs | 242.63 µs | 3.39× | 29% |
| `itertools.islice_count.100k` | 742.99 µs | 2.43 ms | 3.27× | 31% |
| `itertools.repeat.100` | 357 ns | 1.07 µs | 3.00× | 33% |
| `itertools.repeat.10k` | 23.92 µs | 88.18 µs | 3.69× | 27% |
| `itertools.repeat.100k` | 227.67 µs | 898.44 µs | 3.95× | 25% |
| `itertools.permutations.6` | 21.33 µs | 53.28 µs | 2.50× | 40% |
| `itertools.permutations.8` | 1.30 ms | 2.90 ms | 2.24× | 45% |
| `itertools.combinations.12` | 14.09 µs | 34.44 µs | 2.44× | 41% |
| `itertools.combinations.20` | 128.24 µs | 313.41 µs | 2.44× | 41% |
| `itertools.product.10` | 23.22 µs | 64.07 µs | 2.76× | 36% |
| `itertools.product.30` | 597.93 µs | 1.69 ms | 2.83× | 35% |
| `itertools.groupby.100` | 12.07 µs | 31.28 µs | 2.59× | 39% |
| `itertools.groupby.1k` | 124.35 µs | 296.59 µs | 2.39× | 42% |
| `iter.reversed.100` | 338 ns | 763 ns | 2.26× | 44% |
| `iter.reversed.10k` | 28.30 µs | 66.78 µs | 2.36× | 42% |
| `iter.reversed.100k` | 290.28 µs | 640.78 µs | 2.21× | 45% |
| `iter.starmap.100` | 2.87 µs | 10.78 µs | 3.75× | 27% |
| `iter.starmap.10k` | 302.04 µs | 975.72 µs | 3.23× | 31% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.01 ms | 3.21 ms | 1.60× | 63% |
| `call.args3.100k` | 3.96 ms | 4.33 ms | 1.09× | 91% |
| `call.kwargs.100k` | 4.65 ms | 8.43 ms | 1.81× | 55% |
| `call.default.100k` | 4.33 ms | 7.08 ms | 1.64× | 61% |
| `call.varargs.100k` | 4.40 ms | 7.12 ms | 1.62× | 62% |
| `call.varkw.100k` | 7.47 ms | 15.54 ms | 2.08× | 48% |
| `call.mixed.100k` | 8.47 ms | 17.89 ms | 2.11× | 47% |
| `call.lambda_inline.100k` | 6.43 ms | 5.99 ms | 0.93× | 107% |
| `call.lambda_precall.100k` | 3.32 ms | 2.89 ms | 0.87× | 115% |
| `call.closure.100k` | 3.41 ms | 3.09 ms | 0.91× | 110% |
| `call.closure2.100k` | 4.09 ms | 3.83 ms | 0.94× | 107% |
| `call.higher_order.100k` | 4.46 ms | 5.73 ms | 1.28× | 78% |
| `call.builtin_len.100k` | 1.73 ms | 2.49 ms | 1.44× | 69% |
| `call.builtin_isinstance.100k` | 2.10 ms | 4.24 ms | 2.02× | 50% |
| `call.from_list.100k` | 4.00 ms | 3.22 ms | 0.81× | 124% |
| `call.partial.100k` | 5.86 ms | 4.46 ms | 0.76× | 131% |
| `call.lru_cache_hit.100k` | 3.92 ms | 10.86 ms | 2.77× | 36% |
| `call.recursion_fib.20` | 403.63 µs | 546.78 µs | 1.35× | 74% |
| `call.recursion_fib.25` | 4.48 ms | 6.11 ms | 1.36× | 73% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.43 µs | 26.07 µs | 4.05× | 25% |
| `class.create.10k` | 835.90 µs | 3.22 ms | 3.85× | 26% |
| `class.attr_get.100k` | 1.96 ms | 2.71 ms | 1.38× | 72% |
| `class.attr_set.100k` | 972.32 µs | 1.73 ms | 1.78× | 56% |
| `class.getattr.100k` | 2.65 ms | 4.55 ms | 1.72× | 58% |
| `class.setattr.100k` | 2.71 ms | 4.28 ms | 1.58× | 63% |
| `class.method_noargs.100k` | 2.80 ms | 4.19 ms | 1.50× | 67% |
| `class.method_args.100k` | 3.47 ms | 3.74 ms | 1.08× | 93% |
| `class.method_other.100k` | 3.53 ms | 5.81 ms | 1.64× | 61% |
| `class.property_get.100k` | 2.15 ms | 5.49 ms | 2.56× | 39% |
| `class.property_set.100k` | 3.98 ms | 7.73 ms | 1.95× | 51% |
| `class.slots_create.100` | 5.50 µs | 23.50 µs | 4.28× | 23% |
| `class.slots_create.10k` | 556.93 µs | 2.28 ms | 4.10× | 24% |
| `class.slots_get.100k` | 1.41 ms | 1.82 ms | 1.30× | 77% |
| `class.inherit_create_call.100` | 10.47 µs | 46.20 µs | 4.41× | 23% |
| `class.inherit_create_call.10k` | 1.14 ms | 4.56 ms | 4.01× | 25% |
| `class.inherit_super_call.100k` | 5.66 ms | 19.77 ms | 3.49× | 29% |
| `class.dunder_add.100k` | 10.51 ms | 35.28 ms | 3.36× | 30% |
| `class.dunder_getitem.100k` | 3.17 ms | 5.99 ms | 1.89× | 53% |
| `class.dunder_len.100k` | 3.92 ms | 5.89 ms | 1.50× | 67% |
| `class.dunder_iter.10k` | 903.37 µs | 6.03 ms | 6.68× | 15% |
| `class.dunder_repr.10k` | 1.35 ms | 2.65 ms | 1.97× | 51% |
| `class.dunder_str.10k` | 1.34 ms | 2.77 ms | 2.07× | 48% |
| `class.dunder_eq.100k` | 5.73 ms | 10.26 ms | 1.79× | 56% |
| `class.dunder_call.100k` | 4.94 ms | 5.57 ms | 1.13× | 89% |
| `class.dunder_contains.100k` | 4.80 ms | 7.86 ms | 1.64× | 61% |
| `class.classmethod.100k` | 5.09 ms | 8.61 ms | 1.69× | 59% |
| `class.staticmethod.100k` | 4.23 ms | 6.51 ms | 1.54× | 65% |
| `class.isinstance.100k` | 2.15 ms | 4.26 ms | 1.98× | 50% |
| `class.dataclass_create.100` | 16.07 µs | 38.75 µs | 2.41× | 41% |
| `class.dataclass_create.10k` | 1.63 ms | 3.82 ms | 2.34× | 43% |
| `class.dataclass_get.100k` | 1.43 ms | 1.83 ms | 1.27× | 79% |
| `class.namedtuple_create.100` | 26.33 µs | 66.72 µs | 2.53× | 39% |
| `class.namedtuple_create.10k` | 2.65 ms | 6.50 ms | 2.45× | 41% |
| `class.namedtuple_get.100k` | 1.99 ms | 1.86 ms | 0.94× | 107% |
| `class.bind_and_call.100k` | 2.79 ms | 4.16 ms | 1.49× | 67% |
| `class.bound_method.100k` | 2.71 ms | 3.99 ms | 1.47× | 68% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.51 ms | 427.40 µs | 0.17× | 587% |
| `var.global_read.100k` | 1.27 ms | 461.99 µs | 0.36× | 276% |
| `var.global_write.100k` | 1.66 ms | 1.39 ms | 0.84× | 120% |
| `var.module_attr.100k` | 2.14 ms | 3.42 ms | 1.60× | 62% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.93 ms | 1.29 ms | 0.67× | 149% |
| `flow.for_pass.100k` | 550.35 µs | 56.43 µs | 0.10× | 975% |
| `flow.if_elif8.100k` | 3.57 ms | 1.21 ms | 0.34× | 295% |
| `flow.ternary.100k` | 1.91 ms | 560.58 µs | 0.29× | 340% |
| `flow.short_circuit.100k` | 1.92 ms | 471.26 µs | 0.24× | 408% |
| `flow.chained_cmp.100k` | 2.33 ms | 2.79 ms | 1.20× | 83% |
| `flow.break_continue.100k` | 1.81 ms | 1.76 ms | 0.98× | 102% |
| `flow.nested_loop.100x1k` | 980.16 µs | 96.62 µs | 0.10× | 1014% |
| `exc.try_no_exc.100k` | 1.23 ms | 1.49 ms | 1.21× | 82% |
| `exc.try_finally.100k` | 1.23 ms | 1.46 ms | 1.18× | 85% |
| `exc.try_else.100k` | 1.38 ms | 1.74 ms | 1.26× | 79% |
| `exc.raise_valueerror.10k` | 854.22 µs | 4.26 ms | 4.99× | 20% |
| `exc.zero_division.10k` | 1.04 ms | 2.36 ms | 2.27× | 44% |
| `exc.keyerror.10k` | 851.18 µs | 3.41 ms | 4.01× | 25% |
| `exc.indexerror.10k` | 909.32 µs | 2.33 ms | 2.56× | 39% |
| `exc.typeerror.10k` | 1.95 ms | 43.50 ms | 22.3× | 4% |
| `exc.raise_custom.10k` | 1.10 ms | 4.26 ms | 3.88× | 26% |
| `exc.exc_args.10k` | 990.86 µs | 4.83 ms | 4.88× | 21% |
| `exc.with_class.100k` | 4.45 ms | 9.09 ms | 2.04× | 49% |
| `exc.with_contextmanager.10k` | 5.23 ms | 46.42 ms | 8.88× | 11% |
| `exc.assert.100k` | 997.92 µs | 1.27 ms | 1.27× | 79% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.63 µs | 3.96 µs | 1.51× | 66% |
| `deque.push_popleft.10k` | 277.62 µs | 372.25 µs | 1.34× | 75% |
| `deque.push_popleft.100k` | 3.25 ms | 3.73 ms | 1.15× | 87% |
| `deque.append.100` | 1.41 µs | 3.24 µs | 2.29× | 44% |
| `deque.append.10k` | 178.78 µs | 280.26 µs | 1.57× | 64% |
| `deque.append.100k` | 2.18 ms | 2.57 ms | 1.18× | 85% |
| `defaultdict.group.100` | 4.17 µs | 12.14 µs | 2.91× | 34% |
| `defaultdict.group.10k` | 335.91 µs | 520.73 µs | 1.55× | 65% |
| `counter.count.100` | 2.55 µs | 5.60 µs | 2.19× | 46% |
| `counter.count.10k` | 199.96 µs | 473.87 µs | 2.37× | 42% |
| `counter.most_common.100` | 6.10 µs | 12.00 µs | 1.97× | 51% |
| `counter.most_common.10k` | 215.06 µs | 493.93 µs | 2.30× | 44% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 9.02 µs | 25.67 µs | 2.84× | 35% |
| `heapq.push_pop.1k` | 142.80 µs | 351.11 µs | 2.46× | 41% |
| `heapq.push_pop.10k` | 1.93 ms | 4.65 ms | 2.41× | 41% |
| `heapq.heapify.100` | 1.08 µs | 4.05 µs | 3.76× | 27% |
| `heapq.heapify.1k` | 11.07 µs | 36.74 µs | 3.32× | 30% |
| `heapq.heapify.10k` | 181.05 µs | 364.14 µs | 2.01× | 50% |
| `heapq.nlargest10.100` | 3.61 µs | 13.43 µs | 3.72× | 27% |
| `heapq.nlargest10.1k` | 13.65 µs | 32.38 µs | 2.37× | 42% |
| `heapq.nlargest10.10k` | 99.45 µs | 166.00 µs | 1.67× | 60% |
| `bisect.insort.100` | 4.88 µs | 18.18 µs | 3.72× | 27% |
| `bisect.insort.1k` | 138.30 µs | 254.18 µs | 1.84× | 54% |
| `bisect.insort.10k` | 5.58 ms | 6.27 ms | 1.12× | 89% |
| `bisect.bisect_left.1k` | 1.11 ms | 1.98 ms | 1.79× | 56% |
| `bisect.bisect_left.10k` | 1.56 ms | 2.46 ms | 1.58× | 63% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.28 µs | 1.33 µs | 1.04× | 96% |
| `array.build_int.10k` | 110.62 µs | 102.43 µs | 0.93× | 108% |
| `array.build_int.100k` | 1.16 ms | 971.44 µs | 0.84× | 119% |
| `array.build_float.100` | 1.26 µs | 1.09 µs | 0.86× | 116% |
| `array.build_float.10k` | 108.20 µs | 87.77 µs | 0.81× | 123% |
| `array.build_float.100k` | 1.27 ms | 834.76 µs | 0.66× | 152% |
| `array.iter.100` | 2.35 µs | 3.42 µs | 1.45× | 69% |
| `array.iter.10k` | 239.60 µs | 304.84 µs | 1.27× | 79% |
| `array.iter.100k` | 3.11 ms | 2.97 ms | 0.96× | 104% |
| `array.index.100k` | 2.44 ms | 2.40 ms | 0.98× | 102% |
| `array.store.100` | 2.37 µs | 2.71 µs | 1.14× | 87% |
| `array.store.10k` | 226.56 µs | 256.18 µs | 1.13× | 88% |
| `array.store.100k` | 2.66 ms | 2.36 ms | 0.89× | 113% |
| `struct.pack.100k` | 7.20 ms | 28.15 ms | 3.91× | 26% |
| `struct.unpack.100k` | 4.67 ms | 18.14 ms | 3.88× | 26% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 11.82 ms | 38.21 ms | 3.23× | 31% |
| `datetime.strptime.1k` | 3.11 ms | 5.89 ms | 1.89× | 53% |
| `datetime.add_timedelta.100k` | 4.57 ms | 15.28 ms | 3.34× | 30% |
| `datetime.diff.100k` | 4.39 ms | 10.75 ms | 2.45× | 41% |
| `datetime.fromisoformat.10k` | 702.30 µs | 1.24 ms | 1.76× | 57% |
| `datetime.isoformat.100k` | 30.92 ms | 29.24 ms | 0.95× | 106% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 910.23 µs | 1.99 ms | 2.18× | 46% |
| `decimal.mul.10k` | 876.58 µs | 2.03 ms | 2.32× | 43% |
| `decimal.div.10k` | 1.11 ms | 4.64 ms | 4.20× | 24% |
| `fraction.add.1k` | 267.48 µs | 937.70 µs | 3.51× | 29% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 856 ns | 4.81 µs | 5.62× | 18% |
| `hashlib.sha256.100k` | 45.79 µs | 267.42 µs | 5.84× | 17% |
| `hashlib.md5.1k` | 1.40 µs | 3.99 µs | 2.85× | 35% |
| `hashlib.md5.100k` | 100.21 µs | 199.00 µs | 1.99× | 50% |
| `hashlib.sha1.1k` | 824 ns | 3.98 µs | 4.83× | 21% |
| `hashlib.sha1.100k` | 40.68 µs | 196.45 µs | 4.83× | 21% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 566 ns | 648 ns | 1.15× | 87% |
| `base64.encode.100k` | 33.92 µs | 19.98 µs | 0.59× | 170% |
| `base64.decode.1k` | 742 ns | 2.61 µs | 3.52× | 28% |
| `base64.decode.100k` | 38.16 µs | 214.21 µs | 5.61× | 18% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.79 µs | 5.12 µs | 0.88× | 113% |
| `zlib.compress.100k` | 88.25 µs | 134.53 µs | 1.52× | 66% |
| `zlib.decompress.1k` | 738 ns | 2.45 µs | 3.32× | 30% |
| `zlib.decompress.100k` | 18.86 µs | 57.47 µs | 3.05× | 33% |
| `zlib.crc32.1k` | 155 ns | 541 ns | 3.49× | 29% |
| `zlib.crc32.100k` | 5.91 µs | 44.01 µs | 7.45× | 13% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 3.93 ms | 5.31 ms | 1.35× | 74% |
| `random.randint.100k` | 12.07 ms | 5.83 ms | 0.48× | 207% |
| `random.shuffle.1k` | 9.68 ms | 317.04 µs | 0.03× | 3054% |
| `random.shuffle.10k` | 97.02 ms | 3.13 ms | 0.03× | 3097% |
| `random.choice.10k` | 1.31 ms | 504.83 µs | 0.39× | 260% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.05 ms | 62.08 µs | 0.03× | 3308% |
| `statistics.mean.100k` | 198.40 ms | 6.02 ms | 0.03× | 3298% |
| `statistics.median.1k` | 337.24 µs | 562.61 µs | 1.67× | 60% |
| `statistics.median.100k` | 106.10 ms | 100.25 ms | 0.94× | 106% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 21.70 µs | 82.94 µs | 3.82× | 26% |
| `csv.writerows.10k` | 2.74 ms | 9.92 ms | 3.62× | 28% |
| `csv.reader.100` | 15.51 µs | 36.65 µs | 2.36× | 42% |
| `csv.reader.10k` | 1.66 ms | 4.07 ms | 2.46× | 41% |
| `copy.copy_list.100` | 185 ns | 547 ns | 2.95× | 34% |
| `copy.copy_list.10k` | 13.01 µs | 10.10 µs | 0.78× | 129% |
| `copy.copy_list.100k` | 269.66 µs | 132.63 µs | 0.49× | 203% |
| `copy.deepcopy_list.100` | 135.99 µs | 254.94 µs | 1.87× | 53% |
| `copy.deepcopy_list.10k` | 15.32 ms | 27.56 ms | 1.80× | 56% |
| `copy.deepcopy_records.100` | 116.83 µs | 294.14 µs | 2.52× | 40% |
| `copy.deepcopy_records.10k` | 12.75 ms | 31.62 ms | 2.48× | 40% |
| `io.stringio_write.100` | 3.37 µs | 24.31 µs | 7.22× | 14% |
| `io.stringio_write.10k` | 719.74 µs | 2.05 ms | 2.84× | 35% |
| `io.bytesio_write.100` | 4.10 µs | 24.82 µs | 6.06× | 17% |
| `io.bytesio_write.10k` | 350.97 µs | 2.44 ms | 6.95× | 14% |
| `io.stringio_iter.100` | 11.81 µs | 36.75 µs | 3.11× | 32% |
| `io.stringio_iter.1k` | 110.93 µs | 351.14 µs | 3.17× | 32% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.70 µs | 3.67 µs | 0.99× | 101% |
| `json.dumps_ints.10k` | 217.62 µs | 233.72 µs | 1.07× | 93% |
| `json.dumps_ints.100k` | 2.38 ms | 2.53 ms | 1.06× | 94% |
| `json.loads_ints.100` | 4.13 µs | 2.25 µs | 0.54× | 184% |
| `json.loads_ints.10k` | 363.76 µs | 167.40 µs | 0.46× | 217% |
| `json.loads_ints.100k` | 4.57 ms | 1.69 ms | 0.37× | 270% |
| `json.dumps_floats.10k` | 2.99 ms | 1.41 ms | 0.47× | 212% |
| `json.dumps_floats.100k` | 31.07 ms | 14.57 ms | 0.47× | 213% |
| `json.loads_floats.10k` | 1.82 ms | 255.25 µs | 0.14× | 711% |
| `json.loads_floats.100k` | 18.65 ms | 2.80 ms | 0.15× | 666% |
| `json.dumps_strs.100` | 3.52 µs | 5.92 µs | 1.68× | 59% |
| `json.dumps_strs.10k` | 181.11 µs | 448.02 µs | 2.47× | 40% |
| `json.loads_strs.100` | 3.33 µs | 3.78 µs | 1.14× | 88% |
| `json.loads_strs.10k` | 231.14 µs | 399.52 µs | 1.73× | 58% |
| `json.dumps_records.100` | 50.87 µs | 58.94 µs | 1.16× | 86% |
| `json.dumps_records.10k` | 5.43 ms | 6.45 ms | 1.19× | 84% |
| `json.loads_records.100` | 48.16 µs | 42.91 µs | 0.89× | 112% |
| `json.loads_records.10k` | 5.95 ms | 5.06 ms | 0.85× | 118% |
| `json.dumps_dict.100` | 5.85 µs | 6.63 µs | 1.13× | 88% |
| `json.dumps_dict.10k` | 414.28 µs | 599.27 µs | 1.45× | 69% |
| `json.dumps_dict.100k` | 5.55 ms | 6.49 ms | 1.17× | 86% |
| `json.loads_dict.100` | 10.18 µs | 7.51 µs | 0.74× | 136% |
| `json.loads_dict.10k` | 1.26 ms | 751.34 µs | 0.60× | 168% |
| `json.loads_dict.100k` | 21.81 ms | 9.05 ms | 0.42× | 241% |
| `json.dumps_cjk_text.1k` | 4.12 µs | 11.84 µs | 2.87× | 35% |
| `json.dumps_cjk_text.10k` | 34.15 µs | 105.07 µs | 3.08× | 33% |
| `json.loads_cjk_text.1k` | 9.42 µs | 3.19 µs | 0.34× | 295% |
| `json.loads_cjk_text.10k` | 186.93 µs | 28.14 µs | 0.15× | 664% |
| `json.dumps_ascii_text.1k` | 1.89 µs | 3.03 µs | 1.60× | 62% |
| `json.dumps_ascii_text.100k` | 122.52 µs | 174.64 µs | 1.43× | 70% |
| `json.loads_ascii_text.1k` | 1.28 µs | 802 ns | 0.62× | 160% |
| `json.loads_ascii_text.100k` | 57.52 µs | 37.98 µs | 0.66× | 151% |
| `json.dumps_indent_records.100` | 54.61 µs | 44.98 µs | 0.82× | 121% |
| `json.dumps_indent_records.10k` | 5.80 ms | 4.91 ms | 0.85× | 118% |
| `json.dumps_sortkeys_dict.10k` | 1.13 ms | 1.64 ms | 1.45× | 69% |
| `json.roundtrip_records.100` | 99.47 µs | 101.84 µs | 1.02× | 98% |
| `json.roundtrip_records.10k` | 11.25 ms | 12.31 ms | 1.09× | 91% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 95.65 µs | 81.87 µs | 0.86× | 117% |
| `ser.dumps_ints.100k` | 1.04 ms | 847.87 µs | 0.82× | 122% |
| `ser.loads_ints.10k` | 111.31 µs | 64.11 µs | 0.58× | 174% |
| `ser.loads_ints.100k` | 1.34 ms | 684.37 µs | 0.51× | 196% |
| `ser.dumps_floats.100k` | 1.60 ms | 637.53 µs | 0.40× | 251% |
| `ser.loads_floats.100k` | 2.24 ms | 538.31 µs | 0.24× | 417% |
| `ser.dumps_strs.10k` | 527.74 µs | 117.97 µs | 0.22× | 447% |
| `ser.loads_strs.10k` | 239.77 µs | 272.72 µs | 1.14× | 88% |
| `ser.dumps_dict.10k` | 614.48 µs | 213.00 µs | 0.35× | 288% |
| `ser.dumps_dict.100k` | 9.72 ms | 2.32 ms | 0.24× | 419% |
| `ser.loads_dict.10k` | 840.69 µs | 613.92 µs | 0.73× | 137% |
| `ser.loads_dict.100k` | 12.12 ms | 6.98 ms | 0.58× | 174% |
| `ser.dumps_bytes.65k` | 1.64 µs | 12.79 µs | 7.78× | 13% |
| `ser.dumps_bytes.1M` | 280.92 µs | 141.16 µs | 0.50× | 199% |
| `ser.loads_bytes.65k` | 1.56 µs | 11.36 µs | 7.30× | 14% |
| `ser.loads_bytes.1M` | 34.60 µs | 104.30 µs | 3.01× | 33% |
| `ser.dumps_records.1k` | 267.07 µs | 174.93 µs | 0.66× | 153% |
| `ser.dumps_records.10k` | 3.75 ms | 1.97 ms | 0.53× | 190% |
| `ser.loads_records.1k` | 264.87 µs | 428.88 µs | 1.62× | 62% |
| `ser.loads_records.10k` | 4.07 ms | 4.25 ms | 1.05× | 96% |
| `ser.dumps_tuple.100k` | 1.15 ms | 824.74 µs | 0.72× | 140% |
| `ser.loads_tuple.100k` | 1.85 ms | 802.25 µs | 0.43× | 230% |
| `ser.dumps_bigints.1k` | 33.23 µs | 33.95 µs | 1.02× | 98% |
| `ser.loads_bigints.1k` | 28.32 µs | 36.76 µs | 1.30× | 77% |
| `ser.dumps_smalllists.10k` | 692.54 µs | 520.69 µs | 0.75× | 133% |
| `ser.loads_smalllists.10k` | 1.11 ms | 809.72 µs | 0.73× | 138% |
| `ser.dumps_instances.1k` | 462.05 µs | 184.72 µs | 0.40× | 250% |
| `ser.dumps_instances.10k` | 6.17 ms | 1.90 ms | 0.31× | 325% |
| `ser.loads_instances.1k` | 159.55 µs | 525.83 µs | 3.30× | 30% |
| `ser.loads_instances.10k` | 2.46 ms | 5.32 ms | 2.16× | 46% |
| `ser.dumps_small` | 666 ns | 437 ns | 0.66× | 152% |
| `ser.loads_small` | 600 ns | 719 ns | 1.20× | 83% |
| `ser.dumps_deep200` | 5.85 µs | 3.67 µs | 0.63× | 159% |
| `ser.loads_deep200` | 10.70 µs | 8.63 µs | 0.81× | 124% |
| `ser.roundtrip_records.1k` | 540.79 µs | 594.93 µs | 1.10× | 91% |
| `ser.roundtrip_records.10k` | 8.44 ms | 6.46 ms | 0.77× | 131% |
| `ser.roundtrip_bytes.1M` | 312.44 µs | 326.91 µs | 1.05× | 96% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 257.48 µs | 361.34 µs | 1.40× | 71% |
| `file.write_text.10k` | 1.17 ms | 1.99 ms | 1.70× | 59% |
| `file.read_text.1k` | 98.03 µs | 151.91 µs | 1.55× | 65% |
| `file.read_text.10k` | 747.60 µs | 1.15 ms | 1.54× | 65% |
| `file.readlines.1k` | 149.62 µs | 154.00 µs | 1.03× | 97% |
| `file.readlines.10k` | 1.66 ms | 1.32 ms | 0.80× | 125% |
| `file.write_bin.1k` | 209.17 µs | 201.06 µs | 0.96× | 104% |
| `file.write_bin.10k` | 460.75 µs | 472.13 µs | 1.02× | 98% |
| `file.read_bin.1k` | 47.92 µs | 48.94 µs | 1.02× | 98% |
| `file.read_bin.10k` | 97.76 µs | 190.72 µs | 1.95× | 51% |
| `file.iter_lines.1k` | 142.98 µs | 162.47 µs | 1.14× | 88% |
| `file.iter_lines.10k` | 1.61 ms | 1.34 ms | 0.83× | 120% |
| `file.print_to_file.1k` | 697.63 µs | 678.02 µs | 0.97× | 103% |
| `file.print_to_file.10k` | 5.45 ms | 5.46 ms | 1.00× | 100% |

### 4.29 u32str（53 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.42 ms | 3.59 ms | 1.48× | 67% |
| `utf8.cvt_from.10k` | 360 ns | 637 ns | 1.77× | 56% |
| `utf8.cvt_from.100k` | 2.37 µs | 4.63 µs | 1.95× | 51% |
| `utf8.cvt_to.10k` | 359 ns | 671 ns | 1.87× | 53% |
| `utf8.cvt_to.100k` | 2.39 µs | 5.04 µs | 2.11× | 47% |
| `utf8.cjk_index.100k` | 3.98 ms | 10.46 ms | 2.63× | 38% |
| `sidestr.cjk_index.100k` | 4.00 ms | 6.00 ms | 1.50× | 67% |
| `utf8.cjk_slice.1k` | 114 ns | 537 ns | 4.72× | 21% |
| `utf8.cjk_slice.10k` | 406 ns | 4.81 µs | 11.8× | 8% |
| `sidestr.cjk_slice.1k` | 115 ns | 448 ns | 3.89× | 26% |
| `sidestr.cjk_slice.10k` | 400 ns | 4.69 µs | 11.7× | 9% |
| `utf8.cjk_iter.10k` | 192.14 µs | 534.24 µs | 2.78× | 36% |
| `utf8.cjk_iter.100k` | 1.88 ms | 5.39 ms | 2.86× | 35% |
| `sidestr.cjk_iter.10k` | 189.47 µs | 529.90 µs | 2.80× | 36% |
| `sidestr.cjk_iter.100k` | 1.89 ms | 5.31 ms | 2.82× | 36% |
| `utf8.cjk_find.10k` | 342 ns | 302 ns | 0.88× | 113% |
| `utf8.cjk_find.100k` | 341 ns | 307 ns | 0.90× | 111% |
| `sidestr.cjk_find.10k` | 338 ns | 258 ns | 0.76× | 131% |
| `sidestr.cjk_find.100k` | 343 ns | 275 ns | 0.80× | 125% |
| `utf8.cjk_len.100k` | 2.71 ms | 2.25 ms | 0.83× | 121% |
| `sidestr.cjk_len.100k` | 2.76 ms | 2.23 ms | 0.81× | 124% |
| `utf8.cjk_index10k.10k` | 4.76 ms | 10.94 ms | 2.30× | 44% |
| `sidestr.cjk_index10k.10k` | 4.67 ms | 6.64 ms | 1.42× | 70% |
| `utf8.cjk_index_neg.10k` | 5.00 ms | 11.33 ms | 2.27× | 44% |
| `sidestr.cjk_index_neg.10k` | 4.96 ms | 6.86 ms | 1.38× | 72% |
| `utf8.cjk_step.10k` | 70.12 µs | 3.01 ms | 42.9× | 2% |
| `sidestr.cjk_step.10k` | 69.89 µs | 235.63 µs | 3.37× | 30% |
| `utf8.cjk_reverse.10k` | 459.88 µs | 4.48 ms | 9.74× | 10% |
| `sidestr.cjk_reverse.10k` | 460.99 µs | 1.30 ms | 2.83× | 35% |
| `utf8.cjk_rfind.100k` | 1.13 ms | 6.80 ms | 6.01× | 17% |
| `sidestr.cjk_rfind.100k` | 1.14 ms | 6.83 ms | 5.98× | 17% |
| `utf8.cjk_in.10k` | 2.62 ms | 4.03 ms | 1.54× | 65% |
| `sidestr.cjk_in.10k` | 2.66 ms | 4.03 ms | 1.51× | 66% |
| `utf8.cjk_count.100k` | 2.26 ms | 14.12 ms | 6.25× | 16% |
| `sidestr.cjk_count.100k` | 2.26 ms | 14.09 ms | 6.23× | 16% |
| `utf8.cjk_replace.10k` | 81.11 µs | 2.15 ms | 26.5× | 4% |
| `sidestr.cjk_replace.10k` | 85.55 µs | 2.13 ms | 24.9× | 4% |
| `utf8.cjk_split.100k` | 47.02 ms | 58.87 ms | 1.25× | 80% |
| `sidestr.cjk_split.100k` | 46.13 ms | 59.84 ms | 1.30× | 77% |
| `utf8.cjk_join.10k` | 10.59 ms | 6.14 ms | 0.58× | 172% |
| `sidestr.cjk_join.10k` | 10.56 ms | 6.14 ms | 0.58× | 172% |
| `utf8.cjk_upper.10k` | 26.75 ms | 188.09 ms | 7.03× | 14% |
| `sidestr.cjk_upper.10k` | 27.28 ms | 190.12 ms | 6.97× | 14% |
| `utf8.cjk_lower.10k` | 23.70 ms | 186.03 ms | 7.85× | 13% |
| `sidestr.cjk_lower.10k` | 24.11 ms | 187.57 ms | 7.78× | 13% |
| `utf8.cjk_startswith.100k` | 2.35 ms | 4.33 ms | 1.84× | 54% |
| `sidestr.cjk_startswith.100k` | 2.32 ms | 4.25 ms | 1.83× | 55% |
| `utf8.cjk_iter_ord.10k` | 24.20 ms | 56.27 ms | 2.32× | 43% |
| `sidestr.cjk_iter_ord.10k` | 23.95 ms | 56.33 ms | 2.35× | 43% |
| `utf8.cjk_cmp.10k` | 4.13 ms | 8.61 ms | 2.08× | 48% |
| `sidestr.cjk_cmp.10k` | 4.05 ms | 8.91 ms | 2.20× | 45% |
| `utf8.cjk_hash.100k` | 3.57 ms | 3.76 ms | 1.05× | 95% |
| `sidestr.cjk_hash.100k` | 3.61 ms | 3.70 ms | 1.02× | 98% |

## 5. 线程与序列化

线程用例里 `channel_copy`（拷贝语义，两侧对齐）与 `queue_ref`（CPython 传引用，不拷贝）成对出现；读法是：PyOnLua 线程间传对象必须付 `channel_copy` 的代价，而 CPython 多线程共享内存、原生只需要 `queue_ref` 的代价。`sharedq_*` 一组里 CPython 侧只是移动引用（不拷贝），PyOnLua 侧是真实的入队 / 出队拷贝，比值反映的是“拷贝 vs 不拷贝”加等待策略的差距，不是拷贝本身的快慢。

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 79.25 µs | 2.11 ms | 26.6× |
| `thread.spawn_join.10` | 686.36 µs | 5.09 ms | 7.42× |
| `thread.spawn_join.100` | 7.01 ms | 63.99 ms | 9.13× |
| `thread.spawn_join_seq.1` | 80.85 µs | 2.12 ms | 26.2× |
| `thread.spawn_join_seq.10` | 772.69 µs | 21.18 ms | 27.4× |
| `thread.spawn_join_seq.100` | 7.97 ms | 210.05 ms | 26.4× |
| `thread.spawn_join_args.1` | 81.00 µs | 2.12 ms | 26.2× |
| `thread.spawn_join_args.10` | 698.10 µs | 5.11 ms | 7.31× |
| `thread.spawn_join_args.100` | 7.07 ms | 64.96 ms | 9.18× |
| `thread.cpu_parallel.1` | 4.82 ms | 2.62 ms | 0.54× |
| `thread.cpu_parallel.2` | 9.54 ms | 3.36 ms | 0.35× |
| `thread.cpu_parallel.4` | 19.34 ms | 4.39 ms | 0.23× |
| `thread.cpu_parallel.8` | 38.69 ms | 5.81 ms | 0.15× |
| `thread.cpu_pool.1` | 4.64 ms | 628.90 µs | 0.14× |
| `thread.cpu_pool.2` | 9.46 ms | 840.23 µs | 0.09× |
| `thread.cpu_pool.4` | 18.80 ms | 1.23 ms | 0.07× |
| `thread.cpu_pool.8` | 37.93 ms | 1.44 ms | 0.04× |
| `thread.channel_copy.int.1000msgs` | 1.02 ms | 829.49 µs | 0.81× |
| `thread.channel_copy.str1k.100msgs` | 151.78 µs | 174.71 µs | 1.15× |
| `thread.channel_copy.bytes64k.20msgs` | 716.95 µs | 402.71 µs | 0.56× |
| `thread.channel_copy.list10k.20msgs` | 4.75 ms | 2.36 ms | 0.50× |
| `thread.channel_copy.dict10k.20msgs` | 29.43 ms | 14.85 ms | 0.50× |
| `thread.channel_copy.recs1k.10msgs` | 6.16 ms | 5.77 ms | 0.94× |
| `thread.sharedq_enq.1k.1000msgs` | 227.39 µs | 79.81 µs | 0.35× |
| `thread.sharedq_deq.1k.1000msgs` | 81.70 µs | 113.35 µs | 1.39× |
| `thread.sharedq_bytes.1k.1000msgs` | 869.12 µs | 538.38 µs | 0.62× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 493.37 µs | 521.53 µs | 1.06× |
| `thread.sharedq_enq.65k.20msgs` | 4.98 µs | 72.71 µs | 14.6× |
| `thread.sharedq_deq.65k.20msgs` | 1.87 µs | 110.27 µs | 58.9× |
| `thread.sharedq_bytes.65k.20msgs` | 41.85 µs | 412.87 µs | 9.86× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 35.11 µs | 404.78 µs | 11.5× |
| `thread.sharedq_enq.1M.5msgs` | 2.16 µs | 538.03 µs | 249× |
| `thread.sharedq_deq.1M.5msgs` | 693 ns | 312.94 µs | 452× |
| `thread.sharedq_bytes.1M.5msgs` | 32.96 µs | 1.74 ms | 52.7× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 34.53 µs | 1.43 ms | 41.5× |
| `thread.result_copy.bytes64k` | 142.92 µs | 2.23 ms | 15.6× |
| `thread.result_copy.list10k` | 555.01 µs | 2.49 ms | 4.49× |
| `thread.result_copy.recs1k` | 1.38 ms | 3.44 ms | 2.49× |
| `thread.shared_array_write.1` | 2.34 ms | 3.60 ms | 1.54× |
| `thread.shared_array_write.4` | 2.46 ms | 1.76 ms | 0.71× |
| `thread.shared_array_read.1` | 1.83 ms | 3.08 ms | 1.68× |
| `thread.shared_array_read.4` | 1.95 ms | 1.56 ms | 0.80× |
| `thread.pingpong.100` | 1.38 ms | 2.31 ms | 1.68× |

仅 CPython 可测（PyOnLua 无对应语义）：

| 用例 | CPython 每次 | 说明 |
|---|---:|---|
| `thread.queue_ref.int.1000msgs` | 554.99 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.str1k.100msgs` | 79.94 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.bytes64k.20msgs` | 37.55 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.list10k.20msgs` | 38.32 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.dict10k.20msgs` | 37.27 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.recs1k.10msgs` | 28.42 µs | PyOnLua 线程间不能传引用 |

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

本轮实际命令与产物：

```bat
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --rounds 2 --reps 3 --target 0.04 ^
  --out build\tmp\compare_2026-12-24_simd.json --report docs\性能对比_CPython3.15.2_2026-12-24_simd.md
```

上次基线为同日上午的 `docs/性能对比_CPython3.15.2_2026-12-24.md` 与 `build/tmp/compare_2026-12-24.json`。

## 8. 结论（人工撰写）

本次测量在 `fiber` 分支当前工作树（commit `4ae55517`，VM 25 / ABI 12，release `-O2`，mimalloc 默认开，已切换 llvm-mingw / Clang + UCRT）上进行。相对上次基线（`ccd248ab`，10:32 测量）新增的提交为：`d35e6cb1` 移除 pthread 依赖、`16d9374a` 切换 llvm-mingw 编译并适配源码、`36fb3408` SIMD 向量基础、`4ae55517` 将 SIMD 接入字符串/子串/编码/哈希/Immix/列表/Dict/词法/base64。共 800 个用例，794 个可比，6 个不可比均为 `thread.queue_ref.*`（PyOnLua 无传引用语义，预期跳过）；**无校验和不一致或出错用例**。

### 8.1 总览与上次对照

| 指标 | 上次（10:32 基线） | 本次（SIMD 轮） | 变化 |
|---|---:|---:|---|
| 可比较用例（全量，含 u32str） | 794 | 794 | — |
| 几何平均耗时比（PyOnLua / CPython，全量） | 1.55× | **1.40×** | −9.4% |
| 中位耗时比（全量） | 1.61× | **1.48×** | −8.1% |
| 可比较用例（同口径，排除 u32str 53 项） | 741 | 741 | — |
| 几何平均耗时比（排除 u32str） | 1.49× | **1.34×** | −10.2% |
| 中位耗时比（排除 u32str） | 1.57× | **1.44×** | −8.1% |
| PyLua 更快（<1×，全量） | 203 | **245** | +42 |
| 很慢（≥10×，全量） | 21 | 21 | 0 |

只统计 PyOnLua 自身耗时（不看 CPython），本轮相对上次的几何平均提速为 **1.14×**（排除 u32str 为 **1.15×**）；794 个用例中 363 个提速 >5%，182 个回退 >5%（见 §8.3）。

耗时比分布对照：

| 区间 | 上次 | 本次 |
|---|---:|---:|
| < 0.5× | 68 | 93 |
| 0.5–1× | 135 | 152 |
| 1–2× | 295 | 272 |
| 2–5× | 238 | 217 |
| 5–10× | 37 | 39 |
| 10–50× | 17 | 17 |
| ≥ 50× | 4 | 4 |

### 8.2 分组表现（上次 → 本次）

| 分组 | 用例数 | 上次耗时比 | 本次耗时比 | PyOnLua 自身提速 |
|---|---:|---:|---:|---:|
| list | 99 | 1.24× | **0.74×** | ×1.72 |
| tuple | 12 | 0.89× | **0.44×** | ×2.07 |
| array/struct | 15 | 1.86× | **1.18×** | ×1.65 |
| base64 | 4 | 2.56× | **1.91×** | ×1.43 |
| 正则 | 12 | 1.19× | 1.09× | ×1.15 |
| 字符串 | 76 | 1.85× | 1.64× | ×1.18 |
| dict | 71 | 1.72× | 1.48× | ×1.17 |
| bytes | 46 | 1.43× | 1.32× | ×1.12 |
| 数值 | 23 | 0.82× | 0.77× | ×1.12 |
| hashlib | 6 | 4.69× | 4.04× | ×1.19 |
| 文件IO | 14 | 1.29× | 1.16× | ×1.06 |
| 函数调用 | 19 | 1.41× | 1.35× | ×1.07 |
| 类与对象 | 37 | 2.13× | 2.10× | ×1.06 |
| 控制流与异常 | 21 | 1.40× | 1.33× | ×1.09 |
| 变量访问 | 4 | 0.55× | 0.54× | ×1.04 |
| 序列化 | 37 | 0.80× | 0.82× | ×1.01 |
| u32str | 53 | 2.65× | 2.69× | ×1.01 |
| zlib | 6 | 2.61× | 2.66× | ×1.01 |
| decimal | 4 | 2.84× | 2.94× | ×1.00 |
| 迭代器与生成器 | 61 | 1.93× | 2.02× | ×0.99 |
| collections | 12 | 1.71× | 1.78× | ×0.98 |
| set | 36 | 1.85× | 1.94× | ×0.97 |
| 多线程 | 43 | 2.57× | 2.72× | ×0.97 |
| heapq/bisect | 14 | 2.12× | 2.33× | ×0.95 |
| datetime | 6 | 1.89× | 2.09× | ×0.95 |
| JSON | 37 | 0.69× | 0.82× | ×0.85 |
| csv/copy/io | 17 | 2.64× | 2.66× | ×1.05 |
| statistics | 4 | 0.14× | 0.19× | ×0.78 |

- **明显变快**：`list`（1.24× → 0.74×，本轮首次整体快于 CPython）、`tuple`（0.89× → 0.44×）、`array/struct`（1.86× → 1.18×）、`base64`（2.56× → 1.91×）、`字符串`/`dict`/`bytes`/`hashlib` 均有 12–19% 自身提速。
- **基本持平**：`迭代器与生成器`、`set`、`u32str`、`序列化`、`多线程`。
- **明显回退**：`JSON`（0.69× → 0.82×）、`statistics`（0.14× → 0.19×），以及 `heapq/bisect`/`datetime`/`collections`/`多线程` 约 −3~−5%（详见 §8.3）。

### 8.3 显著提速项（相对上次基线）

| 用例 | 上次 | 本次 | PyOnLua 提速 |
|---|---:|---:|---:|
| `list.index_method.10k` | 1.00 ms | 15.4 µs | ×65.0 |
| `list.count.10k` | 929 µs | 14.9 µs | ×62.2 |
| `tuple.sum.10k` | 44.5 µs | 1.90 µs | ×23.4 |
| `list.sum.100k` | 400 µs | 17.2 µs | ×23.2 |
| `list.in_miss.10k` / `list.in_last.10k` | 1.02 ms / 1.01 ms | 45.5 µs / 45.1 µs | ×22.5 / ×22.3 |
| `list.min_max.10k` | 2.87 ms | 192 µs | ×15.0 |
| `list.from_range.10k` | 127 µs | 10.9 µs | ×11.6 |
| `str.decode_cjk.10k` | 69.0 µs | 8.47 µs | ×8.16 |
| `dict.zip.100` | 6.28 ms | 1.77 ms | ×3.56 |
| `str.find_miss.10k` / `str.find_last.10k` | 1.14 µs / 1.11 µs | 377 ns / 386 ns | ×3.0 / ×2.9 |
| `base64.encode.100k` | 57.8 µs | 20.0 µs | ×2.89 |
| `bytes.find_last.100k` | 9.00 µs | 3.34 µs | ×2.70 |

### 8.4 确认的回退项（相对上次基线）

以下回退已在全量测量后单独用 `--rounds 3 --reps 5 --target 0.06` 复测，数值稳定（非单次噪声）：

| 用例 | 上次 | 本次（复测） | PyOnLua 变化 | 耗时比 上次 → 本次 |
|---|---:|---:|---:|---:|
| `str.count.10k` | 1.84 µs | 4.71 µs（4.78 µs） | ×0.39 | 0.37× → 0.98× |
| `str.count.100k` | 15.6 µs | 45.5 µs（46.3 µs） | ×0.34 | 0.32× → 0.96× |
| `utf8.cjk_count.100k` | 3.85 ms | 14.1 ms | ×0.27 | 1.73× → 6.25× |
| `utf8.cjk_rfind.100k` | 3.06 ms | 6.80 ms | ×0.45 | 2.55× → 6.01× |
| `list.sort_int.100` | 2.54 µs | 5.88 µs（6.09 µs） | ×0.43 | 0.90× → 2.19× |
| `list.sort_float.100` | 1.90 µs | 5.27 µs | ×0.36 | 0.81× → 2.22× |
| `list.sort_str.100` | 3.50 µs | 9.33 µs | ×0.38 | 0.82× → 2.37× |
| `list.sort_str.1k` | 63.6 µs | 96.8 µs | ×0.66 | 0.87× → 1.34× |
| `json.loads_ints.10k` | 95.8 µs | 167 µs（173 µs） | ×0.57 | 0.26× → 0.45× |
| `json.loads_ints.100k` | 1.03 ms | 1.69 ms（1.79 ms） | ×0.61 | 0.22× → 0.37× |
| `range.sum.100k` | 1.07 ms | 1.61 ms（1.65 ms） | ×0.67 | 1.65× → 2.65× |
| `counter.count.10k` | 273 µs | 474 µs（488 µs） | ×0.58 | 1.33× → 2.33× |
| `statistics.median.1k` | 266 µs | 563 µs | ×0.47 | 0.77× → 1.67× |
| `exc.typeerror.10k` | 22.9 ms | 43.5 ms（45.8 ms） | ×0.53 | 11.1× → 22.3× |
| `int.powmod.10k` | 2.09 ms | 2.88 ms | ×0.73 | 0.57× → 0.78× |

- **字符串 count/rfind**、**小规模排序**、**JSON 整数/字符串解析**、**range.sum**、`counter`、`statistics.median` 的回退集中在新接入 SIMD 的路径附近：`str.count` 100k 从快于 CPython 3 倍退到与 CPython 持平，CJK `count`/`rfind` 从 1.7×/2.6× 退到约 6×。
- 注意本期同时切换了编译器（llvm-mingw / Clang + UCRT）并移除了 pthread 依赖，上述回退是“SIMD 接入”与“编译器/构建切换”叠加的结果，尚未拆分定位到单一提交；本报告只记录现象，未改动源码。
- `exc.typeerror.10k` 在上次报告中已偏慢（11.1×），本轮进一步翻倍；`int.powmod.10k`、`statistics.median` 的波动幅度较小，但也稳定可复现。

### 8.5 仍值得关注的最慢项（本次）

1. **共享队列/线程创建**：`thread.sharedq_deq/enq.1M/65k` 仍为 14–452×（阻塞等待为 sleep 退避）；`thread.spawn_join*` 约 26–27×（每线程独立 VM 启动开销）；`thread.result_copy.bytes64k` 15.6×。
2. **CJK/UTF-8 字符串路径**：`utf8.cjk_step.10k` 42.9×、`cjk_replace.10k` 26.5×、`sidestr.cjk_replace.10k` 24.9×、`cjk_slice.10k` 约 11.8×，以及本轮回退后的 `cjk_count/cjk_rfind` 约 6×（`u32str` 组几何平均 2.69×）。
3. **异常路径**：`exc.typeerror.10k` 22.3×、`exc.with_contextmanager.10k` 8.88×、`exc.raise_valueerror.10k` 4.99×。
4. **对象/脚本层标准库**：`struct.pack.100k` 3.91×、`class.create.10k` 3.85×、`datetime.strftime.10k` 3.23×、`hashlib` 组 4.04×、`decimal` 组 2.94×。
5. **本轮新暴露的回退项**：见 §8.4 表格，建议下一轮优先核对 `str.count`/`cjk_rfind` 与小规模 `list.sort` 的 SIMD 接入分支，以及 JSON 解析/`range.sum` 路径。

### 8.6 局限与注意事项

- 单机一次测量（两侧交错 2 轮、每轮 3 次取最小，单轮目标 40 ms）；10% 以内的差异不宜解读。
- 线程用例受 Windows 调度与定时器粒度影响，波动大于其他组（`thread.sharedq_enq.1M.5msgs` 本次数值相对上次 0.53× 属于该组高波动项）。
- 上次基线与本次测量间隔约 12 小时，期间除 SIMD 外还包含移除 pthread 与 llvm-mingw 编译切换；若需精确归因，应分别回退/固定编译器做 A/B。
- CPython 为 GIL 版且 JIT 关闭；PyLua 为 release（`-O2`，mimalloc 默认开）。

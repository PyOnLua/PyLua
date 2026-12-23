# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-21）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 18 / ABI 10）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe`（2026-12-21 15:07 构建，早于 §8.5 #1、#2 两项修复） |
| 计时 | `time.monotonic`；每用例两侧各起独立进程；进程内校准到约 40 ms 一轮、每轮计 3 次取最小；两侧交错共 2 轮，再取最小 |
| 用例数 | 747（两侧都有有效结果的 741 个） |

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
| 可比较用例 | 741 |
| 几何平均耗时比（PyOnLua / CPython） | **2.76×**（相对速度 36%） |
| 中位耗时比 | 2.15× |
| PyLua 更快（<1×） | 106 |
| 持平（1–1.5×） | 104 |
| 慢（1.5–10×） | 434 |
| 很慢（≥10×） | 97 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 36 |
| 0.5–1× | 70 |
| 1–2× | 226 |
| 2–5× | 249 |
| 5–10× | 63 |
| 10–50× | 68 |
| ≥ 50× | 29 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 1.52× | 1.46× | 7 | 16 | 0 | 0 |
| 字符串 | 76 | 4.00× | 3.33× | 3 | 61 | 12 | 0 |
| 正则 | 12 | 1.18× | 1.03× | 6 | 6 | 0 | 0 |
| bytes | 46 | 2.73× | 2.42× | 1 | 42 | 3 | 0 |
| list | 99 | 1.88× | 2.01× | 14 | 84 | 1 | 0 |
| tuple | 12 | 2.52× | 1.87× | 1 | 11 | 0 | 0 |
| dict | 71 | 2.47× | 2.14× | 2 | 64 | 5 | 0 |
| set | 36 | 2.02× | 1.98× | 0 | 36 | 0 | 0 |
| 迭代器与生成器 | 61 | 5.20× | 4.11× | 1 | 42 | 18 | 0 |
| 函数调用 | 19 | 2.30× | 2.10× | 0 | 19 | 0 | 0 |
| 类与对象 | 37 | 3.09× | 2.43× | 0 | 36 | 1 | 0 |
| 变量访问 | 4 | 1.43× | 1.55× | 1 | 3 | 0 | 0 |
| 控制流与异常 | 21 | 4.72× | 1.87× | 1 | 13 | 7 | 0 |
| collections | 12 | 5.13× | 6.06× | 0 | 9 | 3 | 0 |
| heapq/bisect | 14 | 9.41× | 14.5× | 0 | 7 | 7 | 0 |
| array/struct | 15 | 2.95× | 2.05× | 3 | 10 | 2 | 0 |
| datetime | 6 | 24.3× | 87.4× | 0 | 2 | 4 | 0 |
| decimal | 4 | 4.40× | 3.64× | 0 | 3 | 1 | 0 |
| hashlib | 6 | 4.62× | 6.20× | 0 | 6 | 0 | 0 |
| base64 | 4 | 4.24× | 4.98× | 0 | 4 | 0 | 0 |
| zlib | 6 | 4.01× | 3.52× | 1 | 3 | 2 | 0 |
| random | 5 | 0.93× | 0.57× | 3 | 1 | 1 | 0 |
| statistics | 4 | 0.37× | 1.84× | 2 | 2 | 0 | 0 |
| csv/copy/io | 17 | 6.41× | 3.45× | 0 | 13 | 4 | 0 |
| JSON | 37 | 0.81× | 0.88× | 22 | 15 | 0 | 0 |
| 序列化 | 37 | 0.76× | 0.70× | 26 | 11 | 0 | 0 |
| 文件IO | 14 | 3.09× | 2.62× | 1 | 8 | 5 | 0 |
| 多线程 | 49 | 8.81× | 8.10× | 11 | 11 | 21 | 6 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `random.shuffle.10k` | 111.00 ms | 4.41 ms | 0.04× |
| `random.shuffle.1k` | 10.10 ms | 430.00 µs | 0.04× |
| `statistics.mean.1k` | 2.20 ms | 123.00 µs | 0.06× |
| `statistics.mean.100k` | 212.00 ms | 12.10 ms | 0.06× |
| `thread.cpu_pool.8` | 48.80 ms | 4.62 ms | 0.09× |
| `json.loads_floats.10k` | 1.90 ms | 209.86 µs | 0.11× |
| `json.loads_floats.100k` | 19.76 ms | 2.27 ms | 0.11× |
| `thread.cpu_pool.4` | 24.30 ms | 4.35 ms | 0.18× |
| `json.loads_ints.100k` | 5.12 ms | 1.06 ms | 0.21× |
| `ser.dumps_dict.100k` | 10.60 ms | 2.55 ms | 0.24× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `io.stringio_iter.1k` | 156.00 µs | 110.00 ms | 705× |
| `random.choice.10k` | 1.42 ms | 641.00 ms | 451× |
| `thread.sharedq_deq.1M.5msgs` | 764 ns | 306.00 µs | 401× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 35.40 µs | 12.10 ms | 342× |
| `thread.sharedq_bytes.65k.20msgs` | 36.70 µs | 12.20 ms | 332× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 38.00 µs | 10.10 ms | 266× |
| `thread.sharedq_bytes.1k.1000msgs` | 892.00 µs | 208.00 ms | 233× |
| `thread.sharedq_bytes.1M.5msgs` | 49.70 µs | 8.96 ms | 180× |
| `thread.spawn_join_args.1` | 81.40 µs | 13.80 ms | 170× |
| `thread.spawn_join_seq.100` | 8.72 ms | 1470.00 ms | 169× |
| `thread.spawn_join_seq.1` | 84.60 µs | 13.50 ms | 160× |
| `struct.unpack.100k` | 4.70 ms | 722.00 ms | 154× |
| `thread.spawn_join.1` | 87.40 µs | 13.10 ms | 150× |
| `thread.sharedq_enq.1M.5msgs` | 2.21 µs | 321.00 µs | 145× |
| `datetime.add_timedelta.100k` | 4.59 ms | 660.00 ms | 144× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.84 ms | 2.19 ms | 0.57× | 175% |
| `int.mul.100k` | 3.45 ms | 2.10 ms | 0.61× | 164% |
| `int.divmod.100k` | 4.32 ms | 4.03 ms | 0.93× | 107% |
| `int.bitops.100k` | 5.09 ms | 2.71 ms | 0.53× | 188% |
| `int.powmod.10k` | 3.73 ms | 2.06 ms | 0.55× | 181% |
| `bigint.mul.10k` | 962.00 µs | 6.46 ms | 6.72× | 15% |
| `bigint.mul1024.1k` | 833.00 µs | 5.59 ms | 6.71× | 15% |
| `bigint.div2048d1024.1k` | 2.99 ms | 6.58 ms | 2.20× | 45% |
| `bigint.to_str1024.1k` | 2.51 ms | 3.13 ms | 1.25× | 80% |
| `bigint.from_str1024.1k` | 1.36 ms | 1.98 ms | 1.46× | 69% |
| `float.add.100k` | 1.36 ms | 2.00 ms | 1.47× | 68% |
| `float.mul.100k` | 2.02 ms | 2.87 ms | 1.42× | 70% |
| `float.div.100k` | 2.05 ms | 3.05 ms | 1.49× | 67% |
| `float.mixed.100k` | 2.96 ms | 3.18 ms | 1.07× | 93% |
| `float.sqrt.100k` | 3.80 ms | 3.70 ms | 0.97× | 103% |
| `float.trig.10k` | 1.55 ms | 2.49 ms | 1.61× | 62% |
| `int.to_str.10k` | 552.00 µs | 1.62 ms | 2.93× | 34% |
| `int.from_str.10k` | 575.00 µs | 687.00 µs | 1.19× | 84% |
| `float.str.10k` | 2.63 ms | 1.73 ms | 0.66× | 152% |
| `float.fmt_f.10k` | 1.24 ms | 4.40 ms | 3.55× | 28% |
| `float.fmt_3f.10k` | 1.46 ms | 3.93 ms | 2.69× | 37% |
| `float.fmt_e.10k` | 2.51 ms | 4.64 ms | 1.85× | 54% |
| `float.from_str.10k` | 1.24 ms | 5.35 ms | 4.31× | 23% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 252 ns | 731 ns | 2.90× | 34% |
| `str.concat_plus.1k` | 53.00 µs | 180.00 µs | 3.40× | 29% |
| `str.join.1` | 25 ns | 214 ns | 8.46× | 12% |
| `str.join.100` | 613 ns | 2.25 µs | 3.67× | 27% |
| `str.join.10k` | 54.20 µs | 186.00 µs | 3.43× | 29% |
| `str.join_ints.1` | 72 ns | 293 ns | 4.07× | 25% |
| `str.join_ints.100` | 4.09 µs | 8.77 µs | 2.14× | 47% |
| `str.join_ints.10k` | 383.00 µs | 871.00 µs | 2.27× | 44% |
| `str.repeat.100` | 56 ns | 326 ns | 5.83× | 17% |
| `str.repeat.10k` | 355 ns | 24.20 µs | 68.2× | 1% |
| `str.repeat.100k` | 3.43 µs | 272.00 µs | 79.3× | 1% |
| `str.slice.1` | 23 ns | 117 ns | 5.06× | 20% |
| `str.slice.100` | 37 ns | 236 ns | 6.45× | 16% |
| `str.slice.10k` | 217 ns | 10.40 µs | 47.9× | 2% |
| `str.index.100k` | 2.73 ms | 4.31 ms | 1.58× | 63% |
| `str.iter.1` | 19 ns | 80 ns | 4.17× | 24% |
| `str.iter.100` | 1.15 µs | 3.31 µs | 2.88× | 35% |
| `str.iter.10k` | 115.00 µs | 322.00 µs | 2.80× | 36% |
| `str.iter.100k` | 1.16 ms | 3.19 ms | 2.75× | 36% |
| `str.iter_ord.100` | 1.01 µs | 3.68 µs | 3.64× | 27% |
| `str.iter_ord.10k` | 92.90 µs | 332.00 µs | 3.57× | 28% |
| `str.iter_ord.100k` | 926.00 µs | 3.28 ms | 3.54× | 28% |
| `str.find_last.100` | 36 ns | 172 ns | 4.71× | 21% |
| `str.find_last.10k` | 1.02 µs | 12.40 µs | 12.2× | 8% |
| `str.find_last.100k` | 9.07 µs | 126.00 µs | 13.9× | 7% |
| `str.find_miss.100` | 38 ns | 81 ns | 2.15× | 47% |
| `str.find_miss.10k` | 1.02 µs | 4.17 µs | 4.09× | 24% |
| `str.find_miss.100k` | 9.08 µs | 39.30 µs | 4.33× | 23% |
| `str.count.100` | 67 ns | 86 ns | 1.29× | 77% |
| `str.count.10k` | 4.90 µs | 5.56 µs | 1.13× | 88% |
| `str.count.100k` | 47.00 µs | 52.80 µs | 1.12× | 89% |
| `str.replace.100` | 80 ns | 208 ns | 2.59× | 39% |
| `str.replace.10k` | 3.94 µs | 13.10 µs | 3.32× | 30% |
| `str.replace.100k` | 39.60 µs | 132.00 µs | 3.33× | 30% |
| `str.split_space.100` | 334 ns | 484 ns | 1.45× | 69% |
| `str.split_space.10k` | 31.50 µs | 35.40 µs | 1.12× | 89% |
| `str.split_space.100k` | 290.00 µs | 388.00 µs | 1.34× | 75% |
| `str.split_sep.1` | 40 ns | 110 ns | 2.78× | 36% |
| `str.split_sep.100` | 1.88 µs | 1.78 µs | 0.95× | 106% |
| `str.split_sep.10k` | 160.00 µs | 170.00 µs | 1.06× | 94% |
| `str.splitlines.1` | 74 ns | 354 ns | 4.76× | 21% |
| `str.splitlines.100` | 6.13 µs | 27.70 µs | 4.52× | 22% |
| `str.splitlines.10k` | 735.00 µs | 3.07 ms | 4.18× | 24% |
| `str.upper.100` | 65 ns | 1.99 µs | 30.5× | 3% |
| `str.upper.10k` | 2.37 µs | 188.00 µs | 79.3× | 1% |
| `str.upper.100k` | 26.00 µs | 1.86 ms | 71.5× | 1% |
| `str.lower.100` | 66 ns | 2.03 µs | 31.0× | 3% |
| `str.lower.10k` | 2.12 µs | 188.00 µs | 88.7× | 1% |
| `str.lower.100k` | 19.90 µs | 1.85 ms | 93.0× | 1% |
| `str.translate.100` | 372 ns | 1.59 µs | 4.27× | 23% |
| `str.translate.10k` | 6.03 µs | 143.00 µs | 23.7× | 4% |
| `str.cmp.1` | 1.87 ms | 3.33 ms | 1.78× | 56% |
| `str.cmp.100` | 19.10 µs | 38.70 µs | 2.03× | 49% |
| `str.hash.1` | 4.61 ms | 5.22 ms | 1.13× | 88% |
| `str.hash.10` | 480.00 µs | 516.00 µs | 1.07× | 93% |
| `str.hash.100` | 43.50 µs | 51.90 µs | 1.19× | 84% |
| `str.encode_ascii.100` | 43 ns | 135 ns | 3.14× | 32% |
| `str.encode_ascii.10k` | 229 ns | 1.49 µs | 6.51× | 15% |
| `str.encode_ascii.100k` | 1.89 µs | 14.20 µs | 7.51× | 13% |
| `str.encode_cjk.100` | 181 ns | 160 ns | 0.88× | 113% |
| `str.encode_cjk.10k` | 12.90 µs | 4.39 µs | 0.34× | 294% |
| `str.decode_ascii.100` | 51 ns | 160 ns | 3.16× | 32% |
| `str.decode_ascii.10k` | 528 ns | 1.89 µs | 3.58× | 28% |
| `str.decode_ascii.100k` | 4.77 µs | 24.10 µs | 5.05× | 20% |
| `str.decode_cjk.100` | 209 ns | 1.00 µs | 4.78× | 21% |
| `str.decode_cjk.10k` | 15.00 µs | 68.40 µs | 4.56× | 22% |
| `str.fmt_pct.10k` | 2.84 ms | 5.55 ms | 1.95× | 51% |
| `str.fmt_method.10k` | 2.70 ms | 5.71 ms | 2.11× | 47% |
| `str.fstring.10k` | 2.18 ms | 5.14 ms | 2.36× | 42% |
| `str.fstring_align.10k` | 6.13 ms | 8.39 ms | 1.37× | 73% |
| `str.isalpha.100k` | 3.16 ms | 5.48 ms | 1.73× | 58% |
| `str.chr_ord.100k` | 3.44 ms | 5.14 ms | 1.49× | 67% |
| `str.in_list.10k` | 1.33 ms | 1.85 ms | 1.39× | 72% |
| `str.startswith.100k` | 2.27 ms | 4.63 ms | 2.04× | 49% |
| `str.strip.100k` | 3.55 ms | 9.78 ms | 2.75× | 36% |
| `str.zfill_center.10k` | 1.33 ms | 3.50 ms | 2.63× | 38% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.33 µs | 3.42 µs | 1.03× | 97% |
| `re.search_hit.10k` | 358.00 µs | 341.00 µs | 0.95× | 105% |
| `re.search_miss.100` | 2.82 µs | 2.51 µs | 0.89× | 112% |
| `re.search_miss.10k` | 390.00 µs | 360.00 µs | 0.92× | 108% |
| `re.findall.100` | 3.72 µs | 4.01 µs | 1.08× | 93% |
| `re.findall.10k` | 257.00 µs | 240.00 µs | 0.93× | 107% |
| `re.sub.100` | 2.52 µs | 3.13 µs | 1.24× | 81% |
| `re.sub.10k` | 203.00 µs | 183.00 µs | 0.90× | 111% |
| `re.split.100` | 2.95 µs | 3.44 µs | 1.17× | 86% |
| `re.split.10k` | 193.00 µs | 185.00 µs | 0.96× | 104% |
| `re.compile_cached.10k` | 1.27 ms | 5.73 ms | 4.51× | 22% |
| `re.match_log.10k` | 4.29 ms | 6.54 ms | 1.52× | 66% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 21 ns | 198 ns | 9.34× | 11% |
| `bytes.join.100` | 718 ns | 1.80 µs | 2.51× | 40% |
| `bytes.join.10k` | 264.00 µs | 202.00 µs | 0.77× | 131% |
| `bytes.repeat.100` | 50 ns | 203 ns | 4.06× | 25% |
| `bytes.repeat.10k` | 342 ns | 13.90 µs | 40.6× | 2% |
| `bytes.repeat.100k` | 3.29 µs | 140.00 µs | 42.6× | 2% |
| `bytes.slice.1` | 29 ns | 126 ns | 4.34× | 23% |
| `bytes.slice.100` | 42 ns | 187 ns | 4.48× | 22% |
| `bytes.slice.10k` | 227 ns | 4.91 µs | 21.6× | 5% |
| `bytes.index.100k` | 2.25 ms | 2.88 ms | 1.28× | 78% |
| `bytes.iter.100` | 1.29 µs | 2.34 µs | 1.81× | 55% |
| `bytes.iter.10k` | 144.00 µs | 223.00 µs | 1.55× | 65% |
| `bytes.iter.100k` | 1.47 ms | 2.23 ms | 1.52× | 66% |
| `bytes.sum.100` | 303 ns | 560 ns | 1.85× | 54% |
| `bytes.sum.10k` | 23.90 µs | 47.20 µs | 1.97× | 51% |
| `bytes.sum.100k` | 231.00 µs | 461.00 µs | 2.00× | 50% |
| `bytes.find_last.100` | 43 ns | 78 ns | 1.81× | 55% |
| `bytes.find_last.10k` | 1.01 µs | 4.15 µs | 4.11× | 24% |
| `bytes.find_last.100k` | 9.12 µs | 39.70 µs | 4.35× | 23% |
| `bytes.hex.100` | 119 ns | 436 ns | 3.66× | 27% |
| `bytes.hex.10k` | 6.01 µs | 32.10 µs | 5.34× | 19% |
| `bytes.hex.100k` | 49.20 µs | 280.00 µs | 5.69× | 18% |
| `bytes.fromhex.100` | 140 ns | 515 ns | 3.68× | 27% |
| `bytes.fromhex.10k` | 9.35 µs | 28.80 µs | 3.08× | 32% |
| `bytes.fromhex.100k` | 88.90 µs | 261.00 µs | 2.94× | 34% |
| `bytes.split.1` | 40 ns | 113 ns | 2.85× | 35% |
| `bytes.split.100` | 1.62 µs | 2.87 µs | 1.77× | 56% |
| `bytes.split.10k` | 197.00 µs | 512.00 µs | 2.60× | 38% |
| `bytes.replace.100` | 104 ns | 188 ns | 1.81× | 55% |
| `bytes.replace.10k` | 5.10 µs | 7.97 µs | 1.56× | 64% |
| `bytes.replace.100k` | 52.30 µs | 78.70 µs | 1.50× | 66% |
| `bytes.from_list.1` | 50 ns | 140 ns | 2.78× | 36% |
| `bytes.from_list.100` | 332 ns | 834 ns | 2.51× | 40% |
| `bytes.from_list.10k` | 27.10 µs | 65.70 µs | 2.42× | 41% |
| `int.to_bytes.100k` | 4.60 ms | 16.50 ms | 3.59× | 28% |
| `int.from_bytes.100k` | 6.69 ms | 22.10 ms | 3.30× | 30% |
| `bytearray.append.1` | 130 ns | 224 ns | 1.72× | 58% |
| `bytearray.append.100` | 3.15 µs | 3.54 µs | 1.12× | 89% |
| `bytearray.append.10k` | 195.00 µs | 336.00 µs | 1.72× | 58% |
| `bytearray.extend.100` | 114 ns | 183 ns | 1.61× | 62% |
| `bytearray.extend.10k` | 5.63 µs | 6.09 µs | 1.08× | 92% |
| `bytearray.index.100k` | 2.29 ms | 2.78 ms | 1.21× | 82% |
| `bytearray.iter.100` | 1.34 µs | 2.24 µs | 1.67× | 60% |
| `bytearray.iter.10k` | 145.00 µs | 212.00 µs | 1.46× | 68% |
| `memoryview.iter.10k` | 163.00 µs | 254.00 µs | 1.56× | 64% |
| `memoryview.iter.100k` | 1.70 ms | 2.57 ms | 1.51× | 66% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 12.10 ms | 12.00 ms | 0.99× | 101% |
| `list.from_range.1` | 73 ns | 174 ns | 2.39× | 42% |
| `list.from_range.100` | 273 ns | 1.40 µs | 5.13× | 20% |
| `list.from_range.10k` | 73.30 µs | 122.00 µs | 1.66× | 60% |
| `list.from_range.100k` | 875.00 µs | 1.24 ms | 1.42× | 71% |
| `list.append.1` | 84 ns | 203 ns | 2.41× | 42% |
| `list.append.100` | 1.48 µs | 3.58 µs | 2.42× | 41% |
| `list.append.10k` | 180.00 µs | 315.00 µs | 1.75× | 57% |
| `list.append.100k` | 2.25 ms | 3.46 ms | 1.54× | 65% |
| `list.compr.1` | 73 ns | 150 ns | 2.07× | 48% |
| `list.compr.100` | 1.46 µs | 2.45 µs | 1.68× | 60% |
| `list.compr.10k` | 238.00 µs | 220.00 µs | 0.92× | 108% |
| `list.compr.100k` | 2.69 ms | 2.40 ms | 0.89× | 112% |
| `list.compr_cond.100` | 2.65 µs | 4.50 µs | 1.70× | 59% |
| `list.compr_cond.10k` | 331.00 µs | 423.00 µs | 1.28× | 78% |
| `list.extend.100` | 141 ns | 204 ns | 1.45× | 69% |
| `list.extend.10k` | 13.00 µs | 11.80 µs | 0.91× | 110% |
| `list.extend.100k` | 464.00 µs | 132.00 µs | 0.28× | 352% |
| `list.iter.100` | 1.08 µs | 1.87 µs | 1.73× | 58% |
| `list.iter.10k` | 110.00 µs | 185.00 µs | 1.68× | 59% |
| `list.iter.100k` | 1.61 ms | 1.81 ms | 1.12× | 89% |
| `list.sum.100` | 291 ns | 511 ns | 1.76× | 57% |
| `list.sum.10k` | 23.60 µs | 46.10 µs | 1.95× | 51% |
| `list.sum.100k` | 261.00 µs | 426.00 µs | 1.63× | 61% |
| `list.index.100` | 2.78 ms | 2.93 ms | 1.05× | 95% |
| `list.index.10k` | 3.67 ms | 2.93 ms | 0.80× | 125% |
| `list.slice_copy.100` | 143 ns | 381 ns | 2.66× | 38% |
| `list.slice_copy.10k` | 13.90 µs | 19.50 µs | 1.40× | 71% |
| `list.slice_copy.100k` | 534.00 µs | 203.00 µs | 0.38× | 263% |
| `list.slice_step.100` | 72 ns | 327 ns | 4.52× | 22% |
| `list.slice_step.10k` | 9.87 µs | 8.88 µs | 0.90× | 111% |
| `list.slice_step.100k` | 256.00 µs | 103.00 µs | 0.40× | 249% |
| `list.stack.100k` | 3.61 ms | 5.77 ms | 1.60× | 63% |
| `list.insert0.1` | 97 ns | 205 ns | 2.11× | 47% |
| `list.insert0.100` | 3.29 µs | 5.05 µs | 1.53× | 65% |
| `list.insert0.1k` | 115.00 µs | 72.10 µs | 0.63× | 160% |
| `list.pop0.1` | 50 ns | 168 ns | 3.35× | 30% |
| `list.pop0.100` | 2.78 µs | 4.50 µs | 1.62× | 62% |
| `list.pop0.1k` | 49.90 µs | 73.70 µs | 1.48× | 68% |
| `list.del0.1` | 80 ns | 242 ns | 3.04× | 33% |
| `list.del0.100` | 2.83 µs | 4.87 µs | 1.72× | 58% |
| `list.del0.1k` | 132.00 µs | 72.70 µs | 0.55× | 182% |
| `list.in_last.1` | 2.24 ms | 4.68 ms | 2.09× | 48% |
| `list.in_last.100` | 693.00 µs | 1.10 ms | 1.59× | 63% |
| `list.in_last.10k` | 493.00 µs | 1.03 ms | 2.09× | 48% |
| `list.in_miss.1` | 2.27 ms | 5.21 ms | 2.30× | 44% |
| `list.in_miss.100` | 506.00 µs | 1.13 ms | 2.23× | 45% |
| `list.in_miss.10k` | 539.00 µs | 1.03 ms | 1.91× | 52% |
| `list.index_method.100` | 469.00 µs | 1.10 ms | 2.35× | 43% |
| `list.index_method.10k` | 493.00 µs | 993.00 µs | 2.01× | 50% |
| `list.count.100` | 472.00 µs | 937.00 µs | 1.99× | 50% |
| `list.count.10k` | 431.00 µs | 965.00 µs | 2.24× | 45% |
| `list.reverse_slice.100` | 168 ns | 441 ns | 2.62× | 38% |
| `list.reverse_slice.10k` | 14.40 µs | 19.80 µs | 1.38× | 73% |
| `list.reverse_slice.100k` | 479.00 µs | 183.00 µs | 0.38× | 262% |
| `list.reverse.100` | 164 ns | 444 ns | 2.71× | 37% |
| `list.reverse.10k` | 17.60 µs | 22.70 µs | 1.29× | 78% |
| `list.reverse.100k` | 365.00 µs | 262.00 µs | 0.72× | 139% |
| `list.sort_int.1` | 87 ns | 215 ns | 2.46× | 41% |
| `list.sort_int.100` | 3.01 µs | 9.04 µs | 3.00× | 33% |
| `list.sort_int.10k` | 843.00 µs | 2.07 ms | 2.46× | 41% |
| `list.sort_float.100` | 2.49 µs | 6.34 µs | 2.55× | 39% |
| `list.sort_float.10k` | 815.00 µs | 1.68 ms | 2.06× | 49% |
| `list.sort_str.100` | 4.59 µs | 8.77 µs | 1.91× | 52% |
| `list.sort_str.1k` | 87.10 µs | 183.00 µs | 2.10× | 48% |
| `list.sort_presorted.100` | 481 ns | 3.15 µs | 6.55× | 15% |
| `list.sort_presorted.10k` | 37.70 µs | 259.00 µs | 6.87× | 15% |
| `list.sort_revsorted.100` | 557 ns | 3.28 µs | 5.89× | 17% |
| `list.sort_revsorted.10k` | 45.10 µs | 259.00 µs | 5.74× | 17% |
| `list.sort_key_lambda.100` | 6.17 µs | 13.20 µs | 2.14× | 47% |
| `list.sort_key_lambda.1k` | 84.90 µs | 190.00 µs | 2.24× | 45% |
| `list.sort_key_tuple.100` | 5.47 µs | 14.80 µs | 2.71× | 37% |
| `list.sort_key_tuple.1k` | 74.90 µs | 203.00 µs | 2.71× | 37% |
| `list.sort_key_itemgetter.100` | 3.84 µs | 19.90 µs | 5.18× | 19% |
| `list.sort_key_itemgetter.1k` | 55.40 µs | 260.00 µs | 4.69× | 21% |
| `list.sort_inplace.100` | 2.91 µs | 8.87 µs | 3.05× | 33% |
| `list.sort_inplace.10k` | 826.00 µs | 2.16 ms | 2.62× | 38% |
| `list.min_max.100` | 1.05 ms | 3.07 ms | 2.92× | 34% |
| `list.min_max.10k` | 913.00 µs | 2.88 ms | 3.15× | 32% |
| `list.min_max.100k` | 1.02 ms | 2.74 ms | 2.69× | 37% |
| `list.map_lambda.100` | 3.16 µs | 6.75 µs | 2.14× | 47% |
| `list.map_lambda.10k` | 321.00 µs | 566.00 µs | 1.76× | 57% |
| `list.compr_call.100` | 2.64 µs | 5.73 µs | 2.17× | 46% |
| `list.compr_call.10k` | 344.00 µs | 501.00 µs | 1.46× | 69% |
| `list.filter.100` | 1.27 µs | 2.58 µs | 2.03× | 49% |
| `list.filter.10k` | 130.00 µs | 216.00 µs | 1.66× | 60% |
| `list.filter.100k` | 1.52 ms | 2.00 ms | 1.32× | 76% |
| `list.zip.100` | 1.97 µs | 5.03 µs | 2.55× | 39% |
| `list.zip.10k` | 351.00 µs | 769.00 µs | 2.19× | 46% |
| `list.enumerate.100` | 1.41 µs | 4.50 µs | 3.19× | 31% |
| `list.enumerate.10k` | 276.00 µs | 758.00 µs | 2.75× | 36% |
| `list.copy.100` | 158 ns | 881 ns | 5.58× | 18% |
| `list.copy.10k` | 14.50 µs | 65.20 µs | 4.50× | 22% |
| `list.copy.100k` | 489.00 µs | 658.00 µs | 1.35× | 74% |
| `list.mul.100` | 136 ns | 226 ns | 1.66× | 60% |
| `list.mul.10k` | 4.69 µs | 5.10 µs | 1.09× | 92% |
| `list.mul.100k` | 253.00 µs | 76.30 µs | 0.30× | 332% |
| `list.unpack10.100k` | 2.63 ms | 29.30 ms | 11.1× | 9% |
| `list.starargs10.100k` | 11.10 ms | 17.60 ms | 1.59× | 63% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 6.44 ms | 9.01 ms | 1.40× | 71% |
| `tuple.build.1` | 24 ns | 159 ns | 6.49× | 15% |
| `tuple.build.100` | 162 ns | 858 ns | 5.30× | 19% |
| `tuple.build.10k` | 13.30 µs | 107.00 µs | 8.05× | 12% |
| `tuple.unpack5.100k` | 2.23 ms | 20.00 ms | 8.97× | 11% |
| `tuple.index.100k` | 2.32 ms | 2.31 ms | 1.00× | 100% |
| `tuple.iter.100` | 1.16 µs | 2.03 µs | 1.75× | 57% |
| `tuple.iter.10k` | 126.00 µs | 184.00 µs | 1.46× | 68% |
| `tuple.iter.100k` | 1.70 ms | 1.83 ms | 1.08× | 93% |
| `tuple.sum.100` | 273 ns | 570 ns | 2.09× | 48% |
| `tuple.sum.10k` | 23.20 µs | 43.40 µs | 1.87× | 53% |
| `tuple.sum.100k` | 248.00 µs | 437.00 µs | 1.76× | 57% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.56 ms | 19.20 ms | 2.01× | 50% |
| `dict.build_int.1` | 82 ns | 216 ns | 2.63× | 38% |
| `dict.build_int.100` | 2.28 µs | 5.70 µs | 2.50× | 40% |
| `dict.build_int.10k` | 349.00 µs | 599.00 µs | 1.72× | 58% |
| `dict.build_int.100k` | 5.52 ms | 7.05 ms | 1.28× | 78% |
| `dict.build_str.1` | 48 ns | 183 ns | 3.78× | 26% |
| `dict.build_str.100` | 2.86 µs | 6.03 µs | 2.11× | 47% |
| `dict.build_str.10k` | 375.00 µs | 806.00 µs | 2.15× | 47% |
| `dict.build_str.100k` | 6.44 ms | 7.74 ms | 1.20× | 83% |
| `dict.get_int.1` | 3.12 ms | 4.34 ms | 1.39× | 72% |
| `dict.get_int.100` | 3.60 ms | 5.29 ms | 1.47× | 68% |
| `dict.get_int.10k` | 3.28 ms | 5.50 ms | 1.68× | 60% |
| `dict.get_str.1` | 3.07 ms | 4.69 ms | 1.53× | 65% |
| `dict.get_str.100` | 4.47 ms | 4.83 ms | 1.08× | 93% |
| `dict.get_str.10k` | 4.11 ms | 5.21 ms | 1.27× | 79% |
| `dict.in_miss.1` | 2.88 ms | 4.27 ms | 1.48× | 67% |
| `dict.in_miss.100` | 3.37 ms | 5.09 ms | 1.51× | 66% |
| `dict.in_miss.10k` | 5.13 ms | 4.91 ms | 0.96× | 104% |
| `dict.get_default.1` | 3.84 ms | 6.54 ms | 1.70× | 59% |
| `dict.get_default.100` | 4.76 ms | 7.63 ms | 1.60× | 62% |
| `dict.get_default.10k` | 6.78 ms | 7.93 ms | 1.17× | 85% |
| `dict.set_overwrite.1` | 3.15 ms | 3.02 ms | 0.96× | 104% |
| `dict.set_overwrite.100` | 29.50 µs | 48.10 µs | 1.63× | 61% |
| `dict.set_overwrite.10k` | 413 ns | 771 ns | 1.87× | 54% |
| `dict.del_add.1` | 214 ns | 643 ns | 3.00× | 33% |
| `dict.del_add.100` | 5.81 µs | 33.20 µs | 5.71× | 18% |
| `dict.del_add.10k` | 710.00 µs | 3.22 ms | 4.54× | 22% |
| `dict.iter_keys.1` | 46 ns | 94 ns | 2.04× | 49% |
| `dict.iter_keys.100` | 1.16 µs | 2.13 µs | 1.84× | 54% |
| `dict.iter_keys.10k` | 136.00 µs | 216.00 µs | 1.59× | 63% |
| `dict.iter_keys.100k` | 1.47 ms | 2.20 ms | 1.50× | 67% |
| `dict.iter_values.100` | 1.29 µs | 2.31 µs | 1.79× | 56% |
| `dict.iter_values.10k` | 147.00 µs | 205.00 µs | 1.39× | 72% |
| `dict.iter_values.100k` | 2.00 ms | 2.05 ms | 1.02× | 98% |
| `dict.iter_items.100` | 1.75 µs | 18.00 µs | 10.3× | 10% |
| `dict.iter_items.10k` | 189.00 µs | 2.47 ms | 13.1× | 8% |
| `dict.iter_items.100k` | 2.35 ms | 19.00 ms | 8.09× | 12% |
| `dict.items_list.1` | 8.46 ms | 21.80 ms | 2.58× | 39% |
| `dict.items_list.100` | 1.08 ms | 3.62 ms | 3.35× | 30% |
| `dict.items_list.10k` | 2.02 ms | 6.97 ms | 3.45× | 29% |
| `dict.keys_list.1` | 7.62 ms | 20.10 ms | 2.64× | 38% |
| `dict.keys_list.100` | 290.00 µs | 1.00 ms | 3.45× | 29% |
| `dict.keys_list.10k` | 231.00 µs | 878.00 µs | 3.80× | 26% |
| `dict.compr.1` | 88 ns | 203 ns | 2.32× | 43% |
| `dict.compr.100` | 2.79 µs | 5.96 µs | 2.14× | 47% |
| `dict.compr.10k` | 434.00 µs | 650.00 µs | 1.50× | 67% |
| `dict.zip.1` | 17.40 ms | 32.20 ms | 1.85× | 54% |
| `dict.zip.100` | 2.31 ms | 7.00 ms | 3.03× | 33% |
| `dict.zip.10k` | 3.21 ms | 8.87 ms | 2.76× | 36% |
| `dict.fromkeys.1` | 13.40 ms | 32.30 ms | 2.41× | 41% |
| `dict.fromkeys.100` | 1.91 ms | 2.95 ms | 1.54× | 65% |
| `dict.fromkeys.10k` | 2.61 ms | 4.19 ms | 1.61× | 62% |
| `dict.copy.1` | 58 ns | 124 ns | 2.13× | 47% |
| `dict.copy.100` | 264 ns | 3.42 µs | 13.0× | 8% |
| `dict.copy.10k` | 20.50 µs | 461.00 µs | 22.5× | 4% |
| `dict.copy.100k` | 1.31 ms | 5.60 ms | 4.27× | 23% |
| `dict.update.1` | 7.32 ms | 13.90 ms | 1.90× | 53% |
| `dict.update.100` | 272.00 µs | 2.65 ms | 9.74× | 10% |
| `dict.update.10k` | 207.00 µs | 3.77 ms | 18.2× | 5% |
| `dict.merge_bar.1` | 5.95 ms | 12.80 ms | 2.15× | 46% |
| `dict.merge_bar.100` | 1.61 ms | 7.07 ms | 4.39× | 23% |
| `dict.merge_bar.10k` | 4.46 ms | 10.20 ms | 2.29× | 44% |
| `dict.setdefault.100` | 4.31 µs | 11.40 µs | 2.65× | 38% |
| `dict.setdefault.1k` | 40.90 µs | 126.00 µs | 3.08× | 32% |
| `dict.pop.1` | 8.75 ms | 20.60 ms | 2.35× | 42% |
| `dict.pop.100` | 3.36 ms | 10.10 ms | 3.01× | 33% |
| `dict.pop.10k` | 4.27 ms | 12.10 ms | 2.83× | 35% |
| `dict.nested_access.100k` | 3.96 ms | 7.99 ms | 2.02× | 50% |
| `dict.wordcount.100` | 3.90 µs | 9.14 µs | 2.34× | 43% |
| `dict.wordcount.10k` | 349.00 µs | 777.00 µs | 2.23× | 45% |
| `dict.len.100k` | 1.76 ms | 3.62 ms | 2.06× | 49% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 9.23 ms | 24.60 ms | 2.67× | 38% |
| `set.build.1` | 113 ns | 298 ns | 2.64× | 38% |
| `set.build.100` | 1.89 µs | 6.95 µs | 3.68× | 27% |
| `set.build.10k` | 363.00 µs | 719.00 µs | 1.98× | 50% |
| `set.build.100k` | 4.05 ms | 9.79 ms | 2.42× | 41% |
| `set.from_list.100` | 936 ns | 2.31 µs | 2.47× | 41% |
| `set.from_list.10k` | 361.00 µs | 370.00 µs | 1.02× | 98% |
| `set.from_list.100k` | 3.18 ms | 4.23 ms | 1.33× | 75% |
| `set.in_int.1` | 3.28 ms | 4.62 ms | 1.41× | 71% |
| `set.in_int.100` | 3.66 ms | 5.47 ms | 1.49× | 67% |
| `set.in_int.10k` | 3.67 ms | 6.04 ms | 1.65× | 61% |
| `set.in_miss.1` | 2.84 ms | 4.76 ms | 1.68× | 60% |
| `set.in_miss.100` | 2.89 ms | 6.60 ms | 2.28× | 44% |
| `set.in_miss.10k` | 3.25 ms | 6.01 ms | 1.85× | 54% |
| `set.in_str.100` | 3.49 ms | 5.69 ms | 1.63× | 61% |
| `set.in_str.10k` | 4.38 ms | 5.19 ms | 1.18× | 84% |
| `set.discard_half.100` | 2.15 ms | 5.59 ms | 2.60× | 38% |
| `set.discard_half.10k` | 3.29 ms | 6.29 ms | 1.91× | 52% |
| `set.iter.100` | 1.56 µs | 2.16 µs | 1.38× | 72% |
| `set.iter.10k` | 143.00 µs | 220.00 µs | 1.54× | 65% |
| `set.iter.100k` | 1.94 ms | 2.05 ms | 1.06× | 95% |
| `set.union.1` | 6.01 ms | 15.20 ms | 2.53× | 40% |
| `set.union.100` | 1.34 ms | 5.60 ms | 4.18× | 24% |
| `set.union.10k` | 3.95 ms | 6.87 ms | 1.74× | 57% |
| `set.intersection.1` | 6.65 ms | 16.00 ms | 2.41× | 42% |
| `set.intersection.100` | 908.00 µs | 2.78 ms | 3.06× | 33% |
| `set.intersection.10k` | 2.39 ms | 3.48 ms | 1.46× | 69% |
| `set.difference.1` | 5.11 ms | 14.80 ms | 2.90× | 35% |
| `set.difference.100` | 709.00 µs | 2.61 ms | 3.68× | 27% |
| `set.difference.10k` | 2.21 ms | 3.43 ms | 1.55× | 64% |
| `set.compr.100` | 1.85 µs | 5.17 µs | 2.79× | 36% |
| `set.compr.10k` | 420.00 µs | 495.00 µs | 1.18× | 85% |
| `set.dedupe.100` | 853.00 µs | 2.37 ms | 2.78× | 36% |
| `set.dedupe.10k` | 1.76 ms | 3.40 ms | 1.93× | 52% |
| `set.list.100` | 332.00 µs | 869.00 µs | 2.62× | 38% |
| `set.list.10k` | 241.00 µs | 754.00 µs | 3.13× | 32% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.09 µs | 2.12 µs | 1.94× | 51% |
| `range.for.10k` | 131.00 µs | 187.00 µs | 1.43× | 70% |
| `range.for.100k` | 1.88 ms | 2.07 ms | 1.10× | 91% |
| `range.sum.100` | 382 ns | 1.16 µs | 3.04× | 33% |
| `range.sum.10k` | 63.80 µs | 108.00 µs | 1.69× | 59% |
| `range.sum.100k` | 681.00 µs | 1.06 ms | 1.56× | 64% |
| `range.index.100k` | 3.80 ms | 3.47 ms | 0.91× | 110% |
| `gen.func.100` | 1.50 µs | 4.65 µs | 3.10× | 32% |
| `gen.func.10k` | 160.00 µs | 317.00 µs | 1.98× | 50% |
| `gen.func.100k` | 1.67 ms | 3.16 ms | 1.89× | 53% |
| `gen.exp.100` | 2.35 µs | 4.64 µs | 1.97× | 51% |
| `gen.exp.10k` | 243.00 µs | 316.00 µs | 1.30× | 77% |
| `gen.exp.100k` | 3.71 ms | 3.78 ms | 1.02× | 98% |
| `gen.yield_from.100` | 1.59 µs | 15.70 µs | 9.87× | 10% |
| `gen.yield_from.10k` | 168.00 µs | 1.42 ms | 8.45× | 12% |
| `gen.yield_from.100k` | 1.77 ms | 13.60 ms | 7.68× | 13% |
| `gen.pipeline.100` | 2.50 µs | 6.37 µs | 2.55× | 39% |
| `gen.pipeline.10k` | 271.00 µs | 416.00 µs | 1.54× | 65% |
| `gen.pipeline.100k` | 2.89 ms | 4.23 ms | 1.46× | 68% |
| `gen.map_lambda.100` | 2.79 µs | 6.23 µs | 2.23× | 45% |
| `gen.map_lambda.10k` | 279.00 µs | 530.00 µs | 1.90× | 53% |
| `gen.map_lambda.100k` | 2.96 ms | 5.39 ms | 1.82× | 55% |
| `gen.filter_lambda.100` | 2.90 µs | 6.13 µs | 2.11× | 47% |
| `gen.filter_lambda.10k` | 268.00 µs | 542.00 µs | 2.02× | 49% |
| `gen.filter_lambda.100k` | 2.85 ms | 6.23 ms | 2.19× | 46% |
| `iter.next.100` | 1.90 µs | 4.13 µs | 2.17× | 46% |
| `iter.next.10k` | 218.00 µs | 350.00 µs | 1.61× | 62% |
| `iter.next.100k` | 2.86 ms | 3.78 ms | 1.32× | 76% |
| `iter.enumerate.100` | 1.88 µs | 19.00 µs | 10.1× | 10% |
| `iter.enumerate.10k` | 240.00 µs | 1.97 ms | 8.21× | 12% |
| `iter.enumerate.100k` | 3.34 ms | 20.50 ms | 6.14× | 16% |
| `iter.zip.100` | 2.02 µs | 19.70 µs | 9.75× | 10% |
| `iter.zip.10k` | 228.00 µs | 2.02 ms | 8.86× | 11% |
| `iter.zip.100k` | 2.98 ms | 20.20 ms | 6.78× | 15% |
| `iter.pairwise.100` | 2.59 µs | 29.00 µs | 11.2× | 9% |
| `iter.pairwise.10k` | 255.00 µs | 2.98 ms | 11.7× | 9% |
| `iter.pairwise.100k` | 3.99 ms | 27.70 ms | 6.94× | 14% |
| `itertools.chain.100` | 921 ns | 35.50 µs | 38.5× | 3% |
| `itertools.chain.10k` | 76.50 µs | 2.40 ms | 31.4× | 3% |
| `itertools.chain.100k` | 820.00 µs | 24.00 ms | 29.3× | 3% |
| `itertools.accumulate.100` | 1.01 µs | 6.72 µs | 6.65× | 15% |
| `itertools.accumulate.10k` | 106.00 µs | 492.00 µs | 4.64× | 22% |
| `itertools.islice_count.100` | 620 ns | 13.90 µs | 22.4× | 4% |
| `itertools.islice_count.10k` | 74.80 µs | 1.23 ms | 16.4× | 6% |
| `itertools.islice_count.100k` | 763.00 µs | 11.40 ms | 14.9× | 7% |
| `itertools.repeat.100` | 359 ns | 5.02 µs | 14.0× | 7% |
| `itertools.repeat.10k` | 26.80 µs | 302.00 µs | 11.3× | 9% |
| `itertools.repeat.100k` | 240.00 µs | 3.38 ms | 14.1× | 7% |
| `itertools.permutations.6` | 22.40 µs | 2.05 ms | 91.5× | 1% |
| `itertools.permutations.8` | 1.40 ms | 108.00 ms | 77.1× | 1% |
| `itertools.combinations.12` | 16.40 µs | 657.00 µs | 40.1× | 2% |
| `itertools.combinations.20` | 135.00 µs | 5.65 ms | 41.9× | 2% |
| `itertools.product.10` | 23.40 µs | 453.00 µs | 19.4× | 5% |
| `itertools.product.30` | 650.00 µs | 13.40 ms | 20.6× | 5% |
| `itertools.groupby.100` | 12.80 µs | 42.60 µs | 3.33× | 30% |
| `itertools.groupby.1k` | 136.00 µs | 493.00 µs | 3.62× | 28% |
| `iter.reversed.100` | 355 ns | 969 ns | 2.73× | 37% |
| `iter.reversed.10k` | 30.40 µs | 83.20 µs | 2.74× | 37% |
| `iter.reversed.100k` | 422.00 µs | 819.00 µs | 1.94× | 52% |
| `iter.starmap.100` | 3.00 µs | 13.80 µs | 4.60× | 22% |
| `iter.starmap.10k` | 358.00 µs | 1.47 ms | 4.11× | 24% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.24 ms | 4.73 ms | 2.11× | 47% |
| `call.args3.100k` | 4.24 ms | 7.09 ms | 1.67× | 60% |
| `call.kwargs.100k` | 5.19 ms | 31.00 ms | 5.97× | 17% |
| `call.default.100k` | 4.43 ms | 11.40 ms | 2.57× | 39% |
| `call.varargs.100k` | 4.45 ms | 8.33 ms | 1.87× | 53% |
| `call.varkw.100k` | 7.85 ms | 31.20 ms | 3.97× | 25% |
| `call.mixed.100k` | 8.46 ms | 38.40 ms | 4.54× | 22% |
| `call.lambda_inline.100k` | 6.57 ms | 7.62 ms | 1.16× | 86% |
| `call.lambda_precall.100k` | 3.35 ms | 4.56 ms | 1.36× | 73% |
| `call.closure.100k` | 3.48 ms | 4.82 ms | 1.39× | 72% |
| `call.closure2.100k` | 4.05 ms | 6.25 ms | 1.54× | 65% |
| `call.higher_order.100k` | 4.42 ms | 7.56 ms | 1.71× | 58% |
| `call.builtin_len.100k` | 1.71 ms | 3.42 ms | 2.00× | 50% |
| `call.builtin_isinstance.100k` | 2.20 ms | 4.80 ms | 2.18× | 46% |
| `call.from_list.100k` | 4.03 ms | 5.11 ms | 1.27× | 79% |
| `call.partial.100k` | 5.89 ms | 53.80 ms | 9.13× | 11% |
| `call.lru_cache_hit.100k` | 4.02 ms | 12.30 ms | 3.06× | 33% |
| `call.recursion_fib.20` | 410.00 µs | 861.00 µs | 2.10× | 48% |
| `call.recursion_fib.25` | 4.52 ms | 9.86 ms | 2.18× | 46% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.39 µs | 27.00 µs | 4.23× | 24% |
| `class.create.10k` | 847.00 µs | 2.89 ms | 3.41× | 29% |
| `class.attr_get.100k` | 1.96 ms | 2.95 ms | 1.51× | 66% |
| `class.attr_set.100k` | 987.00 µs | 1.89 ms | 1.91× | 52% |
| `class.getattr.100k` | 2.67 ms | 6.30 ms | 2.36× | 42% |
| `class.setattr.100k` | 2.73 ms | 4.88 ms | 1.79× | 56% |
| `class.method_noargs.100k` | 2.80 ms | 5.75 ms | 2.05× | 49% |
| `class.method_args.100k` | 3.47 ms | 5.33 ms | 1.54× | 65% |
| `class.method_other.100k` | 3.66 ms | 7.56 ms | 2.07× | 48% |
| `class.property_get.100k` | 2.18 ms | 8.04 ms | 3.69× | 27% |
| `class.property_set.100k` | 3.95 ms | 8.79 ms | 2.23× | 45% |
| `class.slots_create.100` | 5.85 µs | 24.90 µs | 4.26× | 23% |
| `class.slots_create.10k` | 584.00 µs | 3.51 ms | 6.01× | 17% |
| `class.slots_get.100k` | 1.41 ms | 2.16 ms | 1.53× | 65% |
| `class.inherit_create_call.100` | 10.70 µs | 52.10 µs | 4.87× | 21% |
| `class.inherit_create_call.10k` | 1.15 ms | 5.02 ms | 4.37× | 23% |
| `class.inherit_super_call.100k` | 5.76 ms | 25.30 ms | 4.39× | 23% |
| `class.dunder_add.100k` | 10.30 ms | 37.90 ms | 3.68× | 27% |
| `class.dunder_getitem.100k` | 3.12 ms | 7.58 ms | 2.43× | 41% |
| `class.dunder_len.100k` | 4.02 ms | 8.03 ms | 2.00× | 50% |
| `class.dunder_iter.10k` | 914.00 µs | 7.42 ms | 8.12× | 12% |
| `class.dunder_repr.10k` | 1.40 ms | 3.34 ms | 2.39× | 42% |
| `class.dunder_str.10k` | 1.38 ms | 3.40 ms | 2.46× | 41% |
| `class.dunder_eq.100k` | 5.70 ms | 11.50 ms | 2.02× | 50% |
| `class.dunder_call.100k` | 5.20 ms | 7.11 ms | 1.37× | 73% |
| `class.dunder_contains.100k` | 4.81 ms | 8.71 ms | 1.81× | 55% |
| `class.classmethod.100k` | 5.43 ms | 18.40 ms | 3.39× | 30% |
| `class.staticmethod.100k` | 4.27 ms | 15.50 ms | 3.63× | 28% |
| `class.isinstance.100k` | 2.20 ms | 4.81 ms | 2.19× | 46% |
| `class.dataclass_create.100` | 15.90 µs | 110.00 µs | 6.92× | 14% |
| `class.dataclass_create.10k` | 1.61 ms | 11.00 ms | 6.83× | 15% |
| `class.dataclass_get.100k` | 1.42 ms | 2.17 ms | 1.53× | 65% |
| `class.namedtuple_create.100` | 26.30 µs | 247.00 µs | 9.39× | 11% |
| `class.namedtuple_create.10k` | 2.73 ms | 24.80 ms | 9.08× | 11% |
| `class.namedtuple_get.100k` | 2.02 ms | 25.70 ms | 12.7× | 8% |
| `class.bind_and_call.100k` | 2.77 ms | 5.83 ms | 2.10× | 48% |
| `class.bound_method.100k` | 2.72 ms | 5.88 ms | 2.16× | 46% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.48 ms | 2.86 ms | 1.15× | 87% |
| `var.global_read.100k` | 1.28 ms | 1.99 ms | 1.55× | 64% |
| `var.global_write.100k` | 1.80 ms | 1.71 ms | 0.95× | 105% |
| `var.module_attr.100k` | 2.15 ms | 5.34 ms | 2.48× | 40% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.99 ms | 1.88 ms | 0.94× | 106% |
| `flow.for_pass.100k` | 583.00 µs | 1.24 ms | 2.13× | 47% |
| `flow.if_elif8.100k` | 3.62 ms | 5.79 ms | 1.60× | 63% |
| `flow.ternary.100k` | 1.97 ms | 2.59 ms | 1.31× | 76% |
| `flow.short_circuit.100k` | 1.95 ms | 2.27 ms | 1.16× | 86% |
| `flow.chained_cmp.100k` | 2.37 ms | 3.48 ms | 1.47× | 68% |
| `flow.break_continue.100k` | 1.82 ms | 2.45 ms | 1.35× | 74% |
| `flow.nested_loop.100x1k` | 974.00 µs | 1.79 ms | 1.84× | 54% |
| `exc.try_no_exc.100k` | 1.25 ms | 2.04 ms | 1.63× | 61% |
| `exc.try_finally.100k` | 1.24 ms | 2.00 ms | 1.61× | 62% |
| `exc.try_else.100k` | 1.39 ms | 2.60 ms | 1.87× | 53% |
| `exc.raise_valueerror.10k` | 870.00 µs | 38.70 ms | 44.5× | 2% |
| `exc.zero_division.10k` | 1.07 ms | 38.20 ms | 35.7× | 3% |
| `exc.keyerror.10k` | 861.00 µs | 40.60 ms | 47.2× | 2% |
| `exc.indexerror.10k` | 918.00 µs | 20.40 ms | 22.2× | 4% |
| `exc.typeerror.10k` | 1.95 ms | 33.20 ms | 17.0× | 6% |
| `exc.raise_custom.10k` | 1.10 ms | 38.70 ms | 35.2× | 3% |
| `exc.exc_args.10k` | 1.00 ms | 40.00 ms | 40.0× | 2% |
| `exc.with_class.100k` | 4.42 ms | 13.90 ms | 3.14× | 32% |
| `exc.with_contextmanager.10k` | 5.28 ms | 38.50 ms | 7.29× | 14% |
| `exc.assert.100k` | 1.01 ms | 1.79 ms | 1.77× | 56% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.65 µs | 45.20 µs | 17.1× | 6% |
| `deque.push_popleft.10k` | 276.00 µs | 4.48 ms | 16.2× | 6% |
| `deque.push_popleft.100k` | 3.29 ms | 44.00 ms | 13.4× | 7% |
| `deque.append.100` | 1.40 µs | 11.70 µs | 8.36× | 12% |
| `deque.append.10k` | 180.00 µs | 1.09 ms | 6.06× | 17% |
| `deque.append.100k` | 2.09 ms | 11.00 ms | 5.26× | 19% |
| `defaultdict.group.100` | 4.32 µs | 29.10 µs | 6.74× | 15% |
| `defaultdict.group.10k` | 341.00 µs | 1.68 ms | 4.93× | 20% |
| `counter.count.100` | 2.68 µs | 4.15 µs | 1.55× | 65% |
| `counter.count.10k` | 210.00 µs | 289.00 µs | 1.38× | 73% |
| `counter.most_common.100` | 6.39 µs | 18.40 µs | 2.88× | 35% |
| `counter.most_common.10k` | 212.00 µs | 353.00 µs | 1.67× | 60% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 12.10 µs | 228.00 µs | 18.8× | 5% |
| `heapq.push_pop.1k` | 158.00 µs | 2.76 ms | 17.5× | 6% |
| `heapq.push_pop.10k` | 2.13 ms | 43.00 ms | 20.2× | 5% |
| `heapq.heapify.100` | 1.22 µs | 30.40 µs | 24.9× | 4% |
| `heapq.heapify.1k` | 12.30 µs | 278.00 µs | 22.6× | 4% |
| `heapq.heapify.10k` | 198.00 µs | 2.88 ms | 14.5× | 7% |
| `heapq.nlargest10.100` | 3.97 µs | 35.80 µs | 9.02× | 11% |
| `heapq.nlargest10.1k` | 14.40 µs | 69.40 µs | 4.82× | 21% |
| `heapq.nlargest10.10k` | 103.00 µs | 272.00 µs | 2.64× | 38% |
| `bisect.insort.100` | 4.93 µs | 75.20 µs | 15.3× | 7% |
| `bisect.insort.1k` | 143.00 µs | 961.00 µs | 6.72× | 15% |
| `bisect.insort.10k` | 5.63 ms | 13.70 ms | 2.43× | 41% |
| `bisect.bisect_left.1k` | 1.12 ms | 6.36 ms | 5.68× | 18% |
| `bisect.bisect_left.10k` | 1.57 ms | 7.53 ms | 4.80× | 21% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.29 µs | 2.81 µs | 2.18× | 46% |
| `array.build_int.10k` | 111.00 µs | 261.00 µs | 2.35× | 43% |
| `array.build_int.100k` | 1.17 ms | 2.55 ms | 2.18× | 46% |
| `array.build_float.100` | 1.35 µs | 1.00 µs | 0.74× | 135% |
| `array.build_float.10k` | 110.00 µs | 83.80 µs | 0.76× | 131% |
| `array.build_float.100k` | 1.12 ms | 808.00 µs | 0.72× | 139% |
| `array.iter.100` | 2.47 µs | 6.60 µs | 2.67× | 37% |
| `array.iter.10k` | 243.00 µs | 662.00 µs | 2.72× | 37% |
| `array.iter.100k` | 3.14 ms | 6.38 ms | 2.03× | 49% |
| `array.index.100k` | 2.48 ms | 4.70 ms | 1.90× | 53% |
| `array.store.100` | 2.38 µs | 4.89 µs | 2.05× | 49% |
| `array.store.10k` | 229.00 µs | 469.00 µs | 2.05× | 49% |
| `array.store.100k` | 2.73 ms | 4.65 ms | 1.70× | 59% |
| `struct.pack.100k` | 8.16 ms | 665.00 ms | 81.5× | 1% |
| `struct.unpack.100k` | 4.70 ms | 722.00 ms | 154× | 1% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 12.30 ms | 52.80 ms | 4.29× | 23% |
| `datetime.strptime.1k` | 3.09 ms | 11.00 ms | 3.56× | 28% |
| `datetime.add_timedelta.100k` | 4.59 ms | 660.00 ms | 144× | 1% |
| `datetime.diff.100k` | 4.75 ms | 415.00 ms | 87.4× | 1% |
| `datetime.fromisoformat.10k` | 700.00 µs | 66.60 ms | 95.1× | 1% |
| `datetime.isoformat.100k` | 31.20 ms | 348.00 ms | 11.2× | 9% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 906.00 µs | 2.34 ms | 2.58× | 39% |
| `decimal.mul.10k` | 899.00 µs | 2.11 ms | 2.35× | 43% |
| `decimal.div.10k` | 1.10 ms | 4.00 ms | 3.64× | 28% |
| `fraction.add.1k` | 265.00 µs | 4.49 ms | 16.9× | 6% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 883 ns | 5.18 µs | 5.87× | 17% |
| `hashlib.sha256.100k` | 46.10 µs | 286.00 µs | 6.20× | 16% |
| `hashlib.md5.1k` | 1.46 µs | 3.75 µs | 2.57× | 39% |
| `hashlib.md5.100k` | 102.00 µs | 163.00 µs | 1.60× | 63% |
| `hashlib.sha1.1k` | 833 ns | 6.04 µs | 7.25× | 14% |
| `hashlib.sha1.100k` | 41.60 µs | 375.00 µs | 9.01× | 11% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 569 ns | 1.45 µs | 2.55× | 39% |
| `base64.encode.100k` | 34.50 µs | 103.00 µs | 2.99× | 33% |
| `base64.decode.1k` | 745 ns | 3.71 µs | 4.98× | 20% |
| `base64.decode.100k` | 39.70 µs | 340.00 µs | 8.56× | 12% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.92 µs | 5.68 µs | 0.96× | 104% |
| `zlib.compress.100k` | 87.90 µs | 147.00 µs | 1.67× | 60% |
| `zlib.decompress.1k` | 745 ns | 2.62 µs | 3.52× | 28% |
| `zlib.decompress.100k` | 30.40 µs | 62.30 µs | 2.05× | 49% |
| `zlib.crc32.1k` | 155 ns | 1.90 µs | 12.3× | 8% |
| `zlib.crc32.100k` | 6.14 µs | 180.00 µs | 29.3× | 3% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 4.25 ms | 6.64 ms | 1.56× | 64% |
| `random.randint.100k` | 12.20 ms | 6.97 ms | 0.57× | 175% |
| `random.shuffle.1k` | 10.10 ms | 430.00 µs | 0.04× | 2349% |
| `random.shuffle.10k` | 111.00 ms | 4.41 ms | 0.04× | 2517% |
| `random.choice.10k` | 1.42 ms | 641.00 ms | 451× | 0% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.20 ms | 123.00 µs | 0.06× | 1789% |
| `statistics.mean.100k` | 212.00 ms | 12.10 ms | 0.06× | 1752% |
| `statistics.median.1k` | 399.00 µs | 1.23 ms | 3.08× | 32% |
| `statistics.median.100k` | 114.00 ms | 210.00 ms | 1.84× | 54% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 24.70 µs | 85.30 µs | 3.45× | 29% |
| `csv.writerows.10k` | 3.18 ms | 8.36 ms | 2.63× | 38% |
| `csv.reader.100` | 17.50 µs | 33.10 µs | 1.89× | 53% |
| `csv.reader.10k` | 1.92 ms | 3.65 ms | 1.90× | 53% |
| `copy.copy_list.100` | 191 ns | 1.29 µs | 6.75× | 15% |
| `copy.copy_list.10k` | 13.30 µs | 66.30 µs | 4.98× | 20% |
| `copy.copy_list.100k` | 299.00 µs | 726.00 µs | 2.43× | 41% |
| `copy.deepcopy_list.100` | 139.00 µs | 335.00 µs | 2.41× | 41% |
| `copy.deepcopy_list.10k` | 16.20 ms | 39.10 ms | 2.41× | 41% |
| `copy.deepcopy_records.100` | 128.00 µs | 376.00 µs | 2.94× | 34% |
| `copy.deepcopy_records.10k` | 14.60 ms | 37.70 ms | 2.58× | 39% |
| `io.stringio_write.100` | 3.52 µs | 43.90 µs | 12.5× | 8% |
| `io.stringio_write.10k` | 758.00 µs | 3.57 ms | 4.71× | 21% |
| `io.bytesio_write.100` | 4.75 µs | 42.50 µs | 8.95× | 11% |
| `io.bytesio_write.10k` | 375.00 µs | 4.37 ms | 11.7× | 9% |
| `io.stringio_iter.100` | 12.10 µs | 1.25 ms | 103× | 1% |
| `io.stringio_iter.1k` | 156.00 µs | 110.00 ms | 705× | 0% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.92 µs | 3.68 µs | 0.94× | 107% |
| `json.dumps_ints.10k` | 237.31 µs | 220.37 µs | 0.93× | 108% |
| `json.dumps_ints.100k` | 2.40 ms | 2.51 ms | 1.05× | 96% |
| `json.loads_ints.100` | 4.58 µs | 1.72 µs | 0.38× | 266% |
| `json.loads_ints.10k` | 385.59 µs | 109.43 µs | 0.28× | 352% |
| `json.loads_ints.100k` | 5.12 ms | 1.06 ms | 0.21× | 484% |
| `json.dumps_floats.10k` | 3.12 ms | 1.32 ms | 0.42× | 237% |
| `json.dumps_floats.100k` | 32.48 ms | 13.73 ms | 0.42× | 237% |
| `json.loads_floats.10k` | 1.90 ms | 209.86 µs | 0.11× | 905% |
| `json.loads_floats.100k` | 19.76 ms | 2.27 ms | 0.11× | 871% |
| `json.dumps_strs.100` | 3.66 µs | 5.63 µs | 1.54× | 65% |
| `json.dumps_strs.10k` | 192.32 µs | 435.79 µs | 2.27× | 44% |
| `json.loads_strs.100` | 3.52 µs | 2.90 µs | 0.82× | 122% |
| `json.loads_strs.10k` | 237.16 µs | 307.03 µs | 1.29× | 77% |
| `json.dumps_records.100` | 52.91 µs | 51.93 µs | 0.98× | 102% |
| `json.dumps_records.10k` | 5.83 ms | 5.96 ms | 1.02× | 98% |
| `json.loads_records.100` | 51.45 µs | 37.01 µs | 0.72× | 139% |
| `json.loads_records.10k` | 6.39 ms | 4.50 ms | 0.70× | 142% |
| `json.dumps_dict.100` | 6.01 µs | 6.67 µs | 1.11× | 90% |
| `json.dumps_dict.10k` | 424.60 µs | 590.54 µs | 1.39× | 72% |
| `json.dumps_dict.100k` | 5.89 ms | 6.37 ms | 1.08× | 92% |
| `json.loads_dict.100` | 10.37 µs | 5.14 µs | 0.50× | 202% |
| `json.loads_dict.10k` | 1.27 ms | 690.46 µs | 0.55× | 183% |
| `json.loads_dict.100k` | 20.79 ms | 8.61 ms | 0.41× | 242% |
| `json.dumps_cjk_text.1k` | 4.27 µs | 14.20 µs | 3.33× | 30% |
| `json.dumps_cjk_text.10k` | 35.33 µs | 132.13 µs | 3.74× | 27% |
| `json.loads_cjk_text.1k` | 9.72 µs | 7.66 µs | 0.79× | 127% |
| `json.loads_cjk_text.10k` | 197.81 µs | 67.25 µs | 0.34× | 294% |
| `json.dumps_ascii_text.1k` | 1.95 µs | 3.66 µs | 1.88× | 53% |
| `json.dumps_ascii_text.100k` | 125.05 µs | 217.95 µs | 1.74× | 57% |
| `json.loads_ascii_text.1k` | 1.31 µs | 1.91 µs | 1.46× | 69% |
| `json.loads_ascii_text.100k` | 60.26 µs | 135.53 µs | 2.25× | 44% |
| `json.dumps_indent_records.100` | 57.72 µs | 39.25 µs | 0.68× | 147% |
| `json.dumps_indent_records.10k` | 6.27 ms | 3.91 ms | 0.62× | 160% |
| `json.dumps_sortkeys_dict.10k` | 1.08 ms | 2.21 ms | 2.05× | 49% |
| `json.roundtrip_records.100` | 104.88 µs | 91.81 µs | 0.88× | 114% |
| `json.roundtrip_records.10k` | 12.41 ms | 10.74 ms | 0.87× | 116% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 95.50 µs | 74.90 µs | 0.78× | 128% |
| `ser.dumps_ints.100k` | 1.18 ms | 857.00 µs | 0.73× | 138% |
| `ser.loads_ints.10k` | 124.00 µs | 64.40 µs | 0.52× | 193% |
| `ser.loads_ints.100k` | 2.70 ms | 764.00 µs | 0.28× | 353% |
| `ser.dumps_floats.100k` | 1.67 ms | 1.02 ms | 0.61× | 164% |
| `ser.loads_floats.100k` | 2.34 ms | 782.00 µs | 0.33× | 299% |
| `ser.dumps_strs.10k` | 581.00 µs | 150.00 µs | 0.26× | 387% |
| `ser.loads_strs.10k` | 246.00 µs | 295.00 µs | 1.20× | 83% |
| `ser.dumps_dict.10k` | 801.00 µs | 263.00 µs | 0.33× | 305% |
| `ser.dumps_dict.100k` | 10.60 ms | 2.55 ms | 0.24× | 416% |
| `ser.loads_dict.10k` | 818.00 µs | 599.00 µs | 0.73× | 137% |
| `ser.loads_dict.100k` | 12.50 ms | 7.94 ms | 0.64× | 157% |
| `ser.dumps_bytes.65k` | 1.74 µs | 11.20 µs | 6.44× | 16% |
| `ser.dumps_bytes.1M` | 231.00 µs | 252.00 µs | 1.09× | 92% |
| `ser.loads_bytes.65k` | 1.79 µs | 9.37 µs | 5.23× | 19% |
| `ser.loads_bytes.1M` | 264.00 µs | 125.00 µs | 0.47× | 211% |
| `ser.dumps_records.1k` | 293.00 µs | 202.00 µs | 0.69× | 145% |
| `ser.dumps_records.10k` | 4.32 ms | 2.14 ms | 0.50× | 202% |
| `ser.loads_records.1k` | 280.00 µs | 347.00 µs | 1.24× | 81% |
| `ser.loads_records.10k` | 4.05 ms | 3.89 ms | 0.96× | 104% |
| `ser.dumps_tuple.100k` | 1.21 ms | 867.00 µs | 0.72× | 140% |
| `ser.loads_tuple.100k` | 1.92 ms | 809.00 µs | 0.42× | 237% |
| `ser.dumps_bigints.1k` | 39.90 µs | 45.90 µs | 1.15× | 87% |
| `ser.loads_bigints.1k` | 29.30 µs | 47.30 µs | 1.61× | 62% |
| `ser.dumps_smalllists.10k` | 932.00 µs | 495.00 µs | 0.53× | 188% |
| `ser.loads_smalllists.10k` | 1.18 ms | 907.00 µs | 0.77× | 130% |
| `ser.dumps_instances.1k` | 505.00 µs | 201.00 µs | 0.40× | 251% |
| `ser.dumps_instances.10k` | 7.70 ms | 2.02 ms | 0.26× | 381% |
| `ser.loads_instances.1k` | 197.00 µs | 772.00 µs | 3.92× | 26% |
| `ser.loads_instances.10k` | 3.17 ms | 7.34 ms | 2.32× | 43% |
| `ser.dumps_small` | 784 ns | 550 ns | 0.70× | 143% |
| `ser.loads_small` | 619 ns | 677 ns | 1.09× | 91% |
| `ser.dumps_deep200` | 6.59 µs | 3.20 µs | 0.49× | 206% |
| `ser.loads_deep200` | 12.20 µs | 6.75 µs | 0.55× | 181% |
| `ser.roundtrip_records.1k` | 661.00 µs | 552.00 µs | 0.84× | 120% |
| `ser.roundtrip_records.10k` | 8.51 ms | 5.93 ms | 0.70× | 144% |
| `ser.roundtrip_bytes.1M` | 271.00 µs | 360.00 µs | 1.33× | 75% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 342.00 µs | 472.00 µs | 1.38× | 72% |
| `file.write_text.10k` | 1.87 ms | 2.53 ms | 1.35× | 74% |
| `file.read_text.1k` | 58.70 µs | 183.00 µs | 3.12× | 32% |
| `file.read_text.10k` | 717.00 µs | 1.42 ms | 1.98× | 50% |
| `file.readlines.1k` | 206.00 µs | 2.13 ms | 10.3× | 10% |
| `file.readlines.10k` | 1.54 ms | 21.00 ms | 13.6× | 7% |
| `file.write_bin.1k` | 257.00 µs | 243.00 µs | 0.95× | 106% |
| `file.write_bin.10k` | 541.00 µs | 549.00 µs | 1.01× | 99% |
| `file.read_bin.1k` | 46.50 µs | 122.00 µs | 2.62× | 38% |
| `file.read_bin.10k` | 82.30 µs | 872.00 µs | 10.6× | 9% |
| `file.iter_lines.1k` | 181.00 µs | 2.19 ms | 12.1× | 8% |
| `file.iter_lines.10k` | 1.60 ms | 18.20 ms | 11.4× | 9% |
| `file.print_to_file.1k` | 771.00 µs | 915.00 µs | 1.19× | 84% |
| `file.print_to_file.10k` | 6.91 ms | 6.97 ms | 1.01× | 99% |

## 5. 线程与序列化

线程用例里 `channel_copy`（拷贝语义，两侧对齐）与 `queue_ref`（CPython 传引用，不拷贝）成对出现；读法是：PyOnLua 线程间传对象必须付 `channel_copy` 的代价，而 CPython 多线程共享内存、原生只需要 `queue_ref` 的代价。`sharedq_*` 一组里 CPython 侧只是移动引用（不拷贝），PyOnLua 侧是真实的入队 / 出队拷贝，比值反映的是“拷贝 vs 不拷贝”加等待策略的差距，不是拷贝本身的快慢。

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 87.40 µs | 13.10 ms | 150× |
| `thread.spawn_join.10` | 781.00 µs | 21.40 ms | 27.4× |
| `thread.spawn_join.100` | 7.39 ms | 210.00 ms | 28.4× |
| `thread.spawn_join_seq.1` | 84.60 µs | 13.50 ms | 160× |
| `thread.spawn_join_seq.10` | 976.00 µs | 131.00 ms | 134× |
| `thread.spawn_join_seq.100` | 8.72 ms | 1470.00 ms | 169× |
| `thread.spawn_join_args.1` | 81.40 µs | 13.80 ms | 170× |
| `thread.spawn_join_args.10` | 756.00 µs | 22.70 ms | 30.0× |
| `thread.spawn_join_args.100` | 9.27 ms | 210.00 ms | 22.7× |
| `thread.cpu_parallel.1` | 5.72 ms | 17.30 ms | 3.02× |
| `thread.cpu_parallel.2` | 10.80 ms | 18.60 ms | 1.72× |
| `thread.cpu_parallel.4` | 19.10 ms | 20.90 ms | 1.09× |
| `thread.cpu_parallel.8` | 44.40 ms | 24.40 ms | 0.55× |
| `thread.cpu_pool.1` | 4.74 ms | 2.96 ms | 0.62× |
| `thread.cpu_pool.2` | 10.20 ms | 3.32 ms | 0.33× |
| `thread.cpu_pool.4` | 24.30 ms | 4.35 ms | 0.18× |
| `thread.cpu_pool.8` | 48.80 ms | 4.62 ms | 0.09× |
| `thread.channel_copy.int.1000msgs` | 1.06 ms | 2.25 ms | 2.12× |
| `thread.channel_copy.str1k.100msgs` | 155.00 µs | 683.00 µs | 4.41× |
| `thread.channel_copy.bytes64k.20msgs` | 807.00 µs | 826.00 µs | 1.02× |
| `thread.channel_copy.list10k.20msgs` | 5.43 ms | 3.00 ms | 0.55× |
| `thread.channel_copy.dict10k.20msgs` | 37.60 ms | 15.40 ms | 0.41× |
| `thread.channel_copy.recs1k.10msgs` | 6.29 ms | 7.95 ms | 1.26× |
| `thread.sharedq_enq.1k.1000msgs` | 224.00 µs | 62.20 µs | 0.28× |
| `thread.sharedq_deq.1k.1000msgs` | 89.60 µs | 78.20 µs | 0.87× |
| `thread.sharedq_bytes.1k.1000msgs` | 892.00 µs | 208.00 ms | 233× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 520.00 µs | 4.21 ms | 8.10× |
| `thread.sharedq_enq.65k.20msgs` | 5.06 µs | 60.40 µs | 11.9× |
| `thread.sharedq_deq.65k.20msgs` | 2.06 µs | 67.50 µs | 32.8× |
| `thread.sharedq_bytes.65k.20msgs` | 36.70 µs | 12.20 ms | 332× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 38.00 µs | 10.10 ms | 266× |
| `thread.sharedq_enq.1M.5msgs` | 2.21 µs | 321.00 µs | 145× |
| `thread.sharedq_deq.1M.5msgs` | 764 ns | 306.00 µs | 401× |
| `thread.sharedq_bytes.1M.5msgs` | 49.70 µs | 8.96 ms | 180× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 35.40 µs | 12.10 ms | 342× |
| `thread.result_copy.bytes64k` | 157.00 µs | 18.80 ms | 120× |
| `thread.result_copy.list10k` | 615.00 µs | 13.10 ms | 21.3× |
| `thread.result_copy.recs1k` | 1.93 ms | 15.10 ms | 7.82× |
| `thread.shared_array_write.1` | 2.92 ms | 4.95 ms | 1.70× |
| `thread.shared_array_write.4` | 2.51 ms | 2.05 ms | 0.82× |
| `thread.shared_array_read.1` | 2.32 ms | 4.47 ms | 1.93× |
| `thread.shared_array_read.4` | 2.01 ms | 1.97 ms | 0.98× |
| `thread.pingpong.100` | 1.52 ms | 15.20 ms | 10.0× |

仅 CPython 可测（PyOnLua 无对应语义）：

| 用例 | CPython 每次 | 说明 |
|---|---:|---|
| `thread.queue_ref.int.1000msgs` | 575.00 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.str1k.100msgs` | 83.40 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.bytes64k.20msgs` | 38.10 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.list10k.20msgs` | 40.20 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.dict10k.20msgs` | 37.00 µs | PyOnLua 线程间不能传引用 |
| `thread.queue_ref.recs1k.10msgs` | 28.30 µs | PyOnLua 线程间不能传引用 |

## 6. 校验和不一致 / 未通过 / 不支持的用例（6）

| 用例 | 状态 | 说明 |
|---|---|---|
| `thread.queue_ref.int.1000msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM） |
| `thread.queue_ref.str1k.100msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM） |
| `thread.queue_ref.bytes64k.20msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM） |
| `thread.queue_ref.list10k.20msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM） |
| `thread.queue_ref.dict10k.20msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM） |
| `thread.queue_ref.recs1k.10msgs` | 不可比 | PyLua: skip PyOnLua 线程间不能传引用（每线程独立 VM） |

## 7. 复现

```bat
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --rounds 2 --reps 3 --target 0.04   :: 全量测量（747 个用例，约 20 分钟），出报告
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --smoke                                :: 冒烟：快速跑一遍，只报失败
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --filter str --rounds 1 --no-report     :: 只跑一部分
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --from-json build\tmp\compare_2026-12-21.json   :: 不重测，用已落盘的结果 JSON 重建 §1–§7（JSON 默认落在 build/tmp，未入库）
build\pylua.exe benchmarks\vs_cpython\bench_suite.py list.append.10k                                          :: 单独跑一个用例
```

套件在 `benchmarks/vs_cpython/`：`bench_cases_core.py`（内置类型与语言特性）、`bench_cases_lib.py`（标准库 / 序列化 / 文件 IO / 线程）定义用例，`bench_kit.py`（注册、数据、运行时适配）、`bench_workers.py`（线程 worker）、`bench_suite.py`（两侧通用的计时 harness）、`run_compare.py`（编排与报告）。同一份源码在两个运行时上运行，差异只在适配层。

## 8. 结论（人工撰写）

**一句话**：一段逻辑快不快，主要取决于它在 PyOnLua 里是哪一层实现的，而不是它是什么操作。C++ 原生路径（整数/浮点运算、math、正则引擎、JSON、serialize、压缩哈希内核）持平或更快；需要在 VM 里逐元素执行字节码的部分（容器操作、函数调用、对象协议、逐字符的字符串处理）普遍慢 2–5 倍；脚本层（`.pyl`）实现的标准库慢 5–450 倍。综合 741 项的几何平均耗时比是 **2.76×**（中位 2.15×）。

### 8.1 总体规律

- **分布**：PyLua 更快 106 项（14%），持平 104 项（14%），慢 1.5–10× 434 项（59%），慢 10× 以上 97 项（13%）。
- **规模效应**：数据越大，PyLua 的相对表现越好——每个对象的固定开销被摊薄。`dict.build_int` 从 1 个键的 2.63× 到 10 万键的 1.28×；`list.iter` 从 100 个的 1.73× 到 10 万个的 1.12×；`list.compr` 在 1 万个以上是 0.9×。反过来，**小对象、高频调用**的场景劣势最大。
- **原生 vs 脚本**：同样是“库函数”，`random.shuffle`、`statistics.mean` 在 PyOnLua 里是原生实现，比 CPython 的纯 Python 版本快 17–25 倍；而 `datetime`、`struct`、`heapq`、`itertools` 排列组合是脚本实现，慢 1–2 个数量级。

### 8.2 PyLua 占优的场景

| 场景 | 代表数据（耗时比） |
|---|---|
| 常驻 worker 的并行计算 | 8 个 worker：4.6 ms 对 48.8 ms（**0.09×**）；4 个 0.18× |
| JSON `loads` | 浮点 **0.11×**、整数 0.21–0.38×、dict 0.41–0.55×、记录行 0.70× |
| `serialize` 对 `pickle` | dict 10 万键 dumps **0.24×**、字符串列表 0.26×、实例 0.26–0.40×；整数列表 loads 0.28–0.52× |
| 整数运算 | `int.add` 0.57×、`pow(3, e, m)` 0.55× |
| 正则 | 0.89–1.08×（自研引擎与 CPython `_sre` 相当） |
| 原生库函数 | `random.shuffle` 0.04×、`statistics.mean` 0.06× |
| 线程间拷贝大容器（对 pickle） | list 1 万元素 0.55×、dict 1 万键 **0.41×** |
| 共享数组多线程写 | 4 线程 0.82×（真并行，CPython 受 GIL 限制无加速） |

### 8.3 PyLua 明显落后的场景（按对实际代码的影响排序）

1. **异常路径**：抛出并捕获一次约 4 µs，是 CPython 的 17–47×（`try/finally` 不抛异常时只有 1.6×）。用异常做常规控制流的代码会严重变慢。
2. **线程创建/回收**：每线程新建 VM 约 13 ms（150–170×）；批量创建时并行启动，摊薄到 2–3 ms/个（27–30×）。即用即弃的短线程代价很高。
3. **脚本层标准库**：`datetime` 加减/差 87–144×、`fromisoformat` 95×；`struct.pack/unpack` 82–154×；`heapq`/`bisect` 9.4×（`heapify` 1 万元素 14.5×）；`itertools.permutations` 77–92×、`combinations` 42–46×；`collections`（Counter/defaultdict/deque）5.1×；`random.choice` 每次 64 µs（451×）。
4. **字符串整串操作**：`upper/lower` 71–93×（约 19 ns/字符）、`* n` 重复 68–79×、1 万字符切片 48×、`find` 命中 12–14×、`encode` 6.5–7.5×、`join` 3.4×、格式化 1.4–2.4×。`split` 和 `replace` 相对好（1.1–3.3×）。
5. **对象模型与迭代协议**：实例创建 3.4–4.2×、`__add__` 3.7×、`dict.items()` 迭代 8–13×、`yield from` 7.7–9.9×、函数调用 2.1×、`with` + 上下文管理器 3.1×。
6. **文件读取**：`readlines` / 逐行读 10–14×、二进制读 10×；写入基本持平（1.0–1.4×）。`io.StringIO` 逐行迭代是 O(n²)（1 千行 110 ms）。
7. **线程间消息延迟**：channel 一次乒乓往返 152 µs（10×）；共享队列跨线程交接一个突发要 4–12 ms，与消息大小基本无关。

### 8.4 线程与数据复制

| 关注点 | 结论 |
|---|---|
| 创建与回收 | 慢 1–2 个数量级（每线程一个 VM）。适合线程池 / 常驻 worker，不适合即用即弃。 |
| 并行计算 | worker 就绪后是真并行：1→8 个 worker 总耗时只增加 56%；CPython（GIL）增加 10 倍。每线程计算量要明显大于约 13 ms 的启动开销，否则起线程成本会盖过收益（`cpu_parallel.1` 是 3.0×）。 |
| 线程间拷贝 | 必须拷贝（无共享引用）。大容器比 CPython 的 pickle 快，小消息更慢：int ×1000 2.1×、1k str ×100 4.4×、bytes 64k 1.0×。CPython 传引用则只要 30–600 µs，这一语义 PyOnLua 没有。 |
| 共享区 | 拷贝本身很快（1k 消息入队 62 ns/条），`thread_shared.array` 多线程读写可并行；但**队列的阻塞等待是 sleep 退避**，生产者→消费者的端到端交接被等待主导，有界队列（容量 64）传 1000 条 1k 消息要 208 ms。 |

### 8.5 测量过程中确认的 PyOnLua 问题

测量用的是 15:07 的构建。测量之后，#1、#2 已修复并提交，并在 18:34 的新构建上用同一复现脚本复验通过（#1 十项、#2 全部与 CPython 一致）；#3–#7 未改动。这两项修复不在本报告的测量范围内，含默认参数的函数调用性能未重测。

| # | 现象 | 证据 |
|---|---|---|
| 1 | **默认参数晚绑定**：`def`/`lambda` 的默认值在调用时才于定义作用域求值（语义缺陷，`def`、`lambda`、模块级、函数内都受影响）。**已修复**：`464c137 fix(vm): evaluate parameter defaults once at definition time` | `benchmarks/vs_cpython/repro_default_binding.py`，修复前 10 项中 A/B/C/F/G/J 与 CPython 不符（如循环结束后改 `k`，已创建的 lambda 返回新值） |
| 2 | `json.dumps` 默认分隔符与 CPython 不同（紧凑 `,`/`:` 对 `, `/`: `）；显式传 `separators` 时正常。**已修复**：`d55bb6a fix(json): default dumps separators match CPython` | `benchmarks/vs_cpython/repro_json_separators.py` |
| 3 | channel 收发共用一个全局 mutex 和一个全局条件变量，`notify_all` 唤醒所有等待者 | `src/core/channel.cpp:107-108`、`:906-931`；乒乓 152 µs/次 |
| 4 | `thread_shared` 队列阻塞等待是 yield → sleep 退避（50 → 250 → 1000 µs），Windows 上实际受定时器粒度影响 | `src/core/thread_shared.cpp:447-459`；端到端交接 4–12 ms/突发 |
| 5 | `io.StringIO` 逐行迭代 O(n²) | `io.stringio_iter`：100 行 1.25 ms，1 千行 110 ms |
| 6 | 异常抛出/捕获约 4 µs | `exc.*` 一组 |
| 7 | 每线程新建 VM 的启动开销约 13 ms | `thread.spawn_join*` |

另外，以下 API 在 PyOnLua 上缺失，未能纳入对比：`time.perf_counter` / `process_time`、`str.casefold` / `expandtabs` / `format_map` / `isnumeric`、`int.bit_count`、`float.hex`、`bytes.strip`、`bytearray.pop`、`range` 切片，以及 `queue` / `pickle` / `multiprocessing` / `concurrent.futures` 模块。

### 8.6 局限与注意事项

- 表中数值保留 3 位有效数字。单机一次测量（两侧交错 2 轮、各取最小），**10% 以内的差异不宜解读**。
- 约 1%（29/2988）的用例-运行时结果在 3 次计时的极差超过 1.5×（GC 或调度抖动），已取最小值。
- JSON 一组是为对齐分隔符单独重测的结果（见 §2），其余用例来自同一次全量测量。
- 按要求迭代次数降到了 1/10：固定循环上限 10 万次，数据规模上限 10 万元素 / 字符，未覆盖百万级数据；线程用例每线程 10 万次迭代。
- 线程用例受 Windows 调度与定时器粒度影响，波动明显大于其他组。
- CPython 为 GIL 版且 JIT 关闭；PyLua 为 release（`-O2`）。CPython 的 JIT（默认关闭）与自由线程构建未测。

---

## 9. 2026-12-23 优化后复测（P0/P1 完成）

测量时间：2026-12-23；构建：release（`-O2`，mimalloc 默认开），P0/P1 优化全部提交后的 `d6dc84a8`。
复测命令：`python -B benchmarks/vs_cpython/run_compare.py --rounds 1 --reps 2 --target 0.03 --no-report`（1 轮、每用例进程内 2 次取小、单轮目标 30 ms）；原始日志 `build/_compare_after.log`。共 800 个用例，794 个可比，6 个不可比均为 `thread.queue_ref.*`（PyOnLua 无传引用语义，预期跳过），无校验和不一致。

### 9.1 总览对比（与 2026-12-21 报告同口径，排除已删除的 `u32str` 53 项）

| 指标 | 2026-12-21 | 2026-12-23 复测 |
|---|---:|---:|
| 可比较用例 | 741 | 741 |
| 几何平均耗时比（PyOnLua / CPython） | 2.76× | **1.83×** |
| 中位耗时比 | 2.15× | **1.85×** |
| PyLua 更快（<1×） | 106 | **135** |
| 很慢（≥10×） | 97 | **25** |

含 `u32str` 全量 794 个可比用例：几何平均 1.95×，中位约 1.88×。

### 9.2 按分组汇总变化（旧报告 → 复测）

| 分组 | 用例数 | 旧几何平均 | 新几何平均 |
|---|---:|---:|---:|
| 数值 | 23 | 1.52× | 1.48× |
| 字符串 | 76 | 4.00× | **2.00×** |
| 正则 | 12 | 1.18× | 1.18× |
| bytes | 46 | 2.73× | **1.64×** |
| list | 99 | 1.88× | **1.72×** |
| tuple | 12 | 2.52× | **1.74×** |
| dict | 70 | 2.47× | **1.78×** |
| set | 36 | 2.02× | 1.96× |
| 迭代器与生成器 | 61 | 5.20× | **2.44×** |
| 函数调用 | 19 | 2.30× | **2.02×** |
| 类与对象 | 37 | 3.09× | **2.43×** |
| 变量访问 | 4 | 1.43× | **1.31×** |
| 控制流与异常 | 21 | 4.72× | **2.22×** |
| collections | 12 | 5.13× | **4.33×** |
| heapq/bisect | 14 | 9.41× | **2.23×** |
| array/struct | 15 | 2.95× | **1.93×** |
| datetime | 6 | 24.3× | **6.31×** |
| decimal | 4 | 4.40× | 3.24× |
| hashlib | 6 | 4.62× | 4.59× |
| base64 | 4 | 4.24× | 2.69× |
| zlib | 6 | 4.01× | 3.34× |
| random | 5 | 0.93× | 0.22× |
| statistics | 4 | 0.37× | 0.26× |
| csv/copy/io | 17 | 6.41× | **2.59×** |
| JSON | 37 | 0.81× | 0.70× |
| 序列化 | 37 | 0.76× | 0.77× |
| 文件IO | 14 | 3.09× | **1.22×** |
| 多线程 | 43 | 8.81× | **4.10×** |

### 9.3 代表用例变化

| 用例 | 旧报告 | 2026-12-23 复测 |
|---|---:|---:|
| `itertools.permutations.8` | 77.1× | **2.09×** |
| `itertools.combinations.20` | 41.9× | **2.30×** |
| `itertools.chain.100k` | 29.3× | **3.36×** |
| `itertools.islice_count.100k` | 14.9× | **3.08×** |
| `itertools.product.30` | 20.6× | **2.79×** |
| `heapq.heapify.10k` | 14.5× | **1.87×** |
| `heapq.push_pop.10k` | 20.2× | **2.05×** |
| `bisect.bisect_left.1k` | 5.68× | **1.90×** |
| `struct.pack.100k` | 81.5× | **4.06×** |
| `struct.unpack.100k` | 154× | **3.79×** |
| `file.readlines.10k` | 13.6× | **0.76×（快于 CPython）** |
| `file.iter_lines.10k` | 11.4× | **0.85×（快于 CPython）** |
| `file.read_bin.10k` | 10.6× | **0.56×（快于 CPython）** |
| `io.stringio_iter.1k` | 705× | **2.79×** |
| `copy.copy_list.100k` | 2.43× | **0.26×（快于 CPython）** |
| `datetime.isoformat.100k` | 11.2× | **1.38×** |
| `datetime.fromisoformat.10k` | 95.1× | **12.31×** |
| `datetime.add_timedelta.100k` | 144× | **19.83×** |
| `datetime.diff.100k` | 87.4× | **22.22×** |
| `fraction.add.1k` | 16.9× | **4.08×** |
| `class.namedtuple_get.100k` | 12.7× | **1.17×** |
| `class.namedtuple_create.10k` | 9.08× | **2.38×** |
| `class.dataclass_create.10k` | 6.83× | **2.56×** |
| `deque.push_popleft.100k` | 13.4× | **8.25×** |
| `call.partial.100k` | 9.13× | **6.12×** |
| `thread.pingpong.100` | 10.0× | **3.30×** |
| `thread.spawn_join_seq.1` | 160× | **64.7×** |

### 9.4 本次复测后剩余的重点慢项

- `utf8.cjk_index10k` / `cjk_index_neg` / `cjk_rfind` / `cjk_slice`：200× 量级（字符串码点下标/搜索类，未包含在本轮 P0/P1 优化范围）。
- `thread.sharedq_*`：共享队列纯入队/出队、`thread.spawn_join*`（每线程新建 VM bootstrap 约 5–6 ms，仍约 65–70×）、`thread.result_copy.bytes64k` 约 48×。
- `datetime.add_timedelta` / `diff` 约 20×、`fromisoformat` 约 12×（脚本对象构造仍有开销）。
- `deque.push_popleft` 约 8×、`call.partial` 约 6×、`defaultdict.group` 约 5×、`struct.pack/unpack` 约 4×、`fraction.add` 约 4×。

### 9.5 附：P2 `list.sort` / `crc32` 单项复测（提交 `91fca8b0` 后）

全量 800 例复测完成后，又提交了 P2 的 `list.sort` 同质快路径与 slice-by-8 `crc32`（`91fca8b0`）。单项复测（同机、同轮次口径）：

| 用例 | 优化前（旧报告） | P2 后复测 |
|---|---:|---:|
| `list.sort_int.10k` | 2.46× | **1.05×** |
| `list.sort_float.10k` | 2.06× | **0.83×（快于 CPython）** |
| `list.sort_str.1k` | 2.10× | **1.11×** |
| `list.sort_presorted.10k` | 6.87× | **2.36×** |
| `list.sort_revsorted.10k` | 5.74× | **1.76×** |
| `list.sort_key_lambda.1k` | 2.24× | **0.92×（快于 CPython）** |
| `list.sort_key_tuple.1k` | 2.71× | **1.22×** |
| `list.sort_key_itemgetter.1k` | 4.69× | **2.53×** |
| `list.sort_inplace.10k` | 2.62× | **0.68×（快于 CPython）** |
| `zlib.crc32.1k` | 12–29×（旧报告区间） | **1.14×** |
| `zlib.crc32.100k` | 12–29×（旧报告区间） | **1.23×** |

验证：`894_p2_sort_crc32.pyl` 与 CPython 逐行对拍一致；release 构建通过。

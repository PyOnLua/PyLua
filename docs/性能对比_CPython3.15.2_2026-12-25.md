# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-25）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 25 / ABI 12）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe` |
| 计时 | `time.monotonic`；每用例两侧各起独立进程；进程内校准到约 40 ms 一轮、每轮计 3 次取最小；两侧交错共 2 轮，再取最小 |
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
| 几何平均耗时比（PyOnLua / CPython） | **1.23×**（相对速度 81%） |
| 中位耗时比 | 1.35× |
| PyLua 更快（<1×） | 241 |
| 持平（1–1.5×） | 171 |
| 慢（1.5–10×） | 306 |
| 很慢（≥10×） | 5 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 94 |
| 0.5–1× | 147 |
| 1–2× | 268 |
| 2–5× | 181 |
| 5–10× | 28 |
| 10–50× | 5 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.68× | 0.78× | 14 | 9 | 0 | 0 |
| 字符串 | 76 | 1.43× | 1.34× | 21 | 54 | 1 | 0 |
| 正则 | 12 | 1.11× | 1.04× | 6 | 6 | 0 | 0 |
| bytes | 46 | 1.06× | 1.25× | 17 | 28 | 1 | 0 |
| list | 99 | 0.75× | 1.00× | 48 | 51 | 0 | 0 |
| tuple | 12 | 0.44× | 0.72× | 8 | 4 | 0 | 0 |
| dict | 71 | 1.48× | 1.46× | 18 | 53 | 0 | 0 |
| set | 36 | 1.22× | 1.26× | 12 | 24 | 0 | 0 |
| 迭代器与生成器 | 61 | 2.02× | 2.33× | 6 | 55 | 0 | 0 |
| 函数调用 | 19 | 1.35× | 1.37× | 6 | 13 | 0 | 0 |
| 类与对象 | 37 | 2.07× | 1.86× | 1 | 36 | 0 | 0 |
| 变量访问 | 4 | 0.53× | 0.84× | 3 | 1 | 0 | 0 |
| 控制流与异常 | 21 | 1.34× | 1.27× | 7 | 13 | 1 | 0 |
| collections | 12 | 1.78× | 1.96× | 0 | 12 | 0 | 0 |
| heapq/bisect | 14 | 2.29× | 2.39× | 0 | 14 | 0 | 0 |
| array/struct | 15 | 1.17× | 0.97× | 9 | 6 | 0 | 0 |
| datetime | 6 | 2.12× | 2.64× | 1 | 5 | 0 | 0 |
| decimal | 4 | 2.96× | 3.53× | 0 | 4 | 0 | 0 |
| hashlib | 6 | 4.00× | 4.80× | 0 | 6 | 0 | 0 |
| base64 | 4 | 1.90× | 3.58× | 1 | 3 | 0 | 0 |
| zlib | 6 | 2.66× | 3.20× | 1 | 5 | 0 | 0 |
| random | 5 | 0.19× | 0.38× | 4 | 1 | 0 | 0 |
| statistics | 4 | 0.20× | 0.95× | 3 | 1 | 0 | 0 |
| csv/copy/io | 17 | 2.62× | 2.85× | 2 | 15 | 0 | 0 |
| JSON | 37 | 0.80× | 0.93× | 20 | 17 | 0 | 0 |
| 序列化 | 37 | 0.79× | 0.72× | 25 | 12 | 0 | 0 |
| 文件IO | 14 | 1.15× | 1.04× | 4 | 10 | 0 | 0 |
| utf8字符串比较 | 25 | 2.13× | 1.83× | 4 | 19 | 2 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `statistics.mean.1k` | 2.05 ms | 61.55 µs | 0.03× |
| `statistics.mean.100k` | 198.40 ms | 6.28 ms | 0.03× |
| `random.shuffle.10k` | 97.02 ms | 3.13 ms | 0.03× |
| `random.shuffle.1k` | 9.68 ms | 316.67 µs | 0.03× |
| `list.index_method.10k` | 444.62 µs | 14.81 µs | 0.03× |
| `list.count.10k` | 425.34 µs | 15.70 µs | 0.04× |
| `bytes.sum.100k` | 228.83 µs | 11.24 µs | 0.05× |
| `bytes.sum.10k` | 23.86 µs | 1.27 µs | 0.05× |
| `range.for.100k` | 1.67 ms | 92.16 µs | 0.06× |
| `list.sum.100k` | 261.30 µs | 17.37 µs | 0.07× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `exc.typeerror.10k` | 1.95 ms | 47.77 ms | 24.5× |
| `utf8.cjk_replace.10k` | 81.11 µs | 1.01 ms | 12.5× |
| `utf8.cjk_slice.10k` | 406 ns | 4.64 µs | 11.4× |
| `bytes.repeat.10k` | 333 ns | 3.56 µs | 10.7× |
| `str.repeat.10k` | 346 ns | 3.51 µs | 10.2× |
| `exc.with_contextmanager.10k` | 5.23 ms | 45.50 ms | 8.70× |
| `bytes.repeat.100k` | 3.30 µs | 27.61 µs | 8.37× |
| `str.repeat.100k` | 3.32 µs | 27.26 µs | 8.21× |
| `utf8.cjk_lower.10k` | 23.70 ms | 185.37 ms | 7.82× |
| `gen.yield_from.100` | 1.54 µs | 11.81 µs | 7.68× |
| `zlib.crc32.100k` | 5.91 µs | 44.21 µs | 7.48× |
| `ser.dumps_bytes.65k` | 1.64 µs | 12.14 µs | 7.38× |
| `utf8.cjk_upper.10k` | 26.75 ms | 190.82 ms | 7.13× |
| `io.stringio_write.100` | 3.37 µs | 24.00 µs | 7.13× |
| `io.bytesio_write.10k` | 350.97 µs | 2.49 ms | 7.10× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 数值（23 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `int.add.100k` | 3.66 ms | 430.56 µs | 0.12× | 850% |
| `int.mul.100k` | 3.61 ms | 458.90 µs | 0.13× | 786% |
| `int.divmod.100k` | 4.21 ms | 615.35 µs | 0.15× | 684% |
| `int.bitops.100k` | 5.06 ms | 635.07 µs | 0.13× | 797% |
| `int.powmod.10k` | 3.68 ms | 2.88 ms | 0.78× | 128% |
| `bigint.mul.10k` | 1.01 ms | 5.49 ms | 5.43× | 18% |
| `bigint.mul1024.1k` | 815.19 µs | 5.60 ms | 6.87× | 15% |
| `bigint.div2048d1024.1k` | 2.95 ms | 6.35 ms | 2.15× | 46% |
| `bigint.to_str1024.1k` | 2.40 ms | 3.79 ms | 1.58× | 63% |
| `bigint.from_str1024.1k` | 1.25 ms | 1.89 ms | 1.51× | 66% |
| `float.add.100k` | 1.23 ms | 300.46 µs | 0.24× | 409% |
| `float.mul.100k` | 1.85 ms | 411.00 µs | 0.22× | 450% |
| `float.div.100k` | 1.85 ms | 593.54 µs | 0.32× | 312% |
| `float.mixed.100k` | 2.90 ms | 640.08 µs | 0.22× | 452% |
| `float.sqrt.100k` | 3.63 ms | 2.35 ms | 0.65× | 154% |
| `float.trig.10k` | 1.40 ms | 1.03 ms | 0.74× | 136% |
| `int.to_str.10k` | 521.66 µs | 819.31 µs | 1.57× | 64% |
| `int.from_str.10k` | 540.87 µs | 503.77 µs | 0.93× | 107% |
| `float.str.10k` | 2.41 ms | 1.39 ms | 0.58× | 173% |
| `float.fmt_f.10k` | 1.15 ms | 1.51 ms | 1.32× | 76% |
| `float.fmt_3f.10k` | 1.38 ms | 2.05 ms | 1.49× | 67% |
| `float.fmt_e.10k` | 2.37 ms | 2.71 ms | 1.14× | 88% |
| `float.from_str.10k` | 993.58 µs | 989.84 µs | 1.00× | 100% |

### 4.2 字符串（76 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `str.concat_plus.10` | 233 ns | 492 ns | 2.11× | 47% |
| `str.concat_plus.1k` | 45.09 µs | 103.15 µs | 2.29× | 44% |
| `str.join.1` | 21 ns | 98 ns | 4.69× | 21% |
| `str.join.100` | 601 ns | 658 ns | 1.09× | 91% |
| `str.join.10k` | 51.92 µs | 56.36 µs | 1.09× | 92% |
| `str.join_ints.1` | 64 ns | 194 ns | 3.01× | 33% |
| `str.join_ints.100` | 4.15 µs | 4.16 µs | 1.00× | 100% |
| `str.join_ints.10k` | 372.44 µs | 442.74 µs | 1.19× | 84% |
| `str.repeat.100` | 59 ns | 114 ns | 1.93× | 52% |
| `str.repeat.10k` | 346 ns | 3.51 µs | 10.2× | 10% |
| `str.repeat.100k` | 3.32 µs | 27.26 µs | 8.21× | 12% |
| `str.slice.1` | 23 ns | 64 ns | 2.76× | 36% |
| `str.slice.100` | 35 ns | 100 ns | 2.84× | 35% |
| `str.slice.10k` | 232 ns | 1.40 µs | 6.03× | 17% |
| `str.index.100k` | 2.69 ms | 3.45 ms | 1.28× | 78% |
| `str.iter.1` | 18 ns | 59 ns | 3.24× | 31% |
| `str.iter.100` | 1.12 µs | 3.04 µs | 2.70× | 37% |
| `str.iter.10k` | 116.92 µs | 290.97 µs | 2.49× | 40% |
| `str.iter.100k` | 1.16 ms | 2.90 ms | 2.51× | 40% |
| `str.iter_ord.100` | 1.02 µs | 3.59 µs | 3.52× | 28% |
| `str.iter_ord.10k` | 88.85 µs | 346.10 µs | 3.90× | 26% |
| `str.iter_ord.100k` | 896.39 µs | 3.37 ms | 3.76× | 27% |
| `str.find_last.100` | 37 ns | 48 ns | 1.29× | 77% |
| `str.find_last.10k` | 989 ns | 388 ns | 0.39× | 255% |
| `str.find_last.100k` | 9.11 µs | 3.22 µs | 0.35× | 283% |
| `str.find_miss.100` | 36 ns | 46 ns | 1.28× | 78% |
| `str.find_miss.10k` | 1.02 µs | 410 ns | 0.40× | 248% |
| `str.find_miss.100k` | 8.98 µs | 3.05 µs | 0.34× | 294% |
| `str.count.100` | 68 ns | 54 ns | 0.80× | 125% |
| `str.count.10k` | 4.81 µs | 1.43 µs | 0.30× | 337% |
| `str.count.100k` | 47.43 µs | 12.05 µs | 0.25× | 394% |
| `str.replace.100` | 80 ns | 129 ns | 1.62× | 62% |
| `str.replace.10k` | 3.91 µs | 5.04 µs | 1.29× | 78% |
| `str.replace.100k` | 38.74 µs | 43.78 µs | 1.13× | 88% |
| `str.split_space.100` | 357 ns | 431 ns | 1.21× | 83% |
| `str.split_space.10k` | 31.19 µs | 30.12 µs | 0.97× | 104% |
| `str.split_space.100k` | 294.41 µs | 319.72 µs | 1.09× | 92% |
| `str.split_sep.1` | 46 ns | 92 ns | 2.02× | 50% |
| `str.split_sep.100` | 2.60 µs | 1.74 µs | 0.67× | 150% |
| `str.split_sep.10k` | 163.86 µs | 149.45 µs | 0.91× | 110% |
| `str.splitlines.1` | 74 ns | 147 ns | 2.00× | 50% |
| `str.splitlines.100` | 6.13 µs | 7.93 µs | 1.29× | 77% |
| `str.splitlines.10k` | 811.51 µs | 1.09 ms | 1.34× | 75% |
| `str.upper.100` | 63 ns | 86 ns | 1.36× | 73% |
| `str.upper.10k` | 2.36 µs | 1.51 µs | 0.64× | 157% |
| `str.upper.100k` | 24.60 µs | 11.01 µs | 0.45× | 223% |
| `str.lower.100` | 62 ns | 86 ns | 1.38× | 73% |
| `str.lower.10k` | 2.13 µs | 1.48 µs | 0.70× | 143% |
| `str.lower.100k` | 20.51 µs | 10.95 µs | 0.53× | 187% |
| `str.translate.100` | 378 ns | 188 ns | 0.50× | 201% |
| `str.translate.10k` | 5.62 µs | 10.36 µs | 1.84× | 54% |
| `str.cmp.1` | 1.84 ms | 2.86 ms | 1.55× | 64% |
| `str.cmp.100` | 18.81 µs | 34.27 µs | 1.82× | 55% |
| `str.hash.1` | 4.62 ms | 4.15 ms | 0.90× | 111% |
| `str.hash.10` | 465.02 µs | 398.21 µs | 0.86× | 117% |
| `str.hash.100` | 41.97 µs | 40.47 µs | 0.96× | 104% |
| `str.encode_ascii.100` | 42 ns | 127 ns | 3.03× | 33% |
| `str.encode_ascii.10k` | 233 ns | 1.49 µs | 6.41× | 16% |
| `str.encode_ascii.100k` | 1.84 µs | 10.66 µs | 5.81× | 17% |
| `str.encode_cjk.100` | 181 ns | 149 ns | 0.83× | 121% |
| `str.encode_cjk.10k` | 12.47 µs | 4.69 µs | 0.38× | 266% |
| `str.decode_ascii.100` | 46 ns | 141 ns | 3.04× | 33% |
| `str.decode_ascii.10k` | 522 ns | 1.61 µs | 3.09× | 32% |
| `str.decode_ascii.100k` | 4.51 µs | 12.06 µs | 2.67× | 37% |
| `str.decode_cjk.100` | 200 ns | 235 ns | 1.17× | 85% |
| `str.decode_cjk.10k` | 14.37 µs | 8.00 µs | 0.56× | 180% |
| `str.fmt_pct.10k` | 2.10 ms | 2.58 ms | 1.23× | 81% |
| `str.fmt_method.10k` | 2.69 ms | 3.68 ms | 1.37× | 73% |
| `str.fstring.10k` | 2.33 ms | 3.19 ms | 1.37× | 73% |
| `str.fstring_align.10k` | 5.34 ms | 6.37 ms | 1.19× | 84% |
| `str.isalpha.100k` | 3.07 ms | 4.42 ms | 1.44× | 69% |
| `str.chr_ord.100k` | 3.47 ms | 3.94 ms | 1.14× | 88% |
| `str.in_list.10k` | 1.31 ms | 1.74 ms | 1.32× | 76% |
| `str.startswith.100k` | 2.25 ms | 4.22 ms | 1.87× | 53% |
| `str.strip.100k` | 3.52 ms | 7.71 ms | 2.19× | 46% |
| `str.zfill_center.10k` | 1.36 ms | 3.06 ms | 2.24× | 45% |

### 4.3 正则（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `re.search_hit.100` | 3.30 µs | 2.99 µs | 0.91× | 110% |
| `re.search_hit.10k` | 340.61 µs | 310.39 µs | 0.91× | 110% |
| `re.search_miss.100` | 2.65 µs | 2.13 µs | 0.80× | 125% |
| `re.search_miss.10k` | 349.07 µs | 309.73 µs | 0.89× | 113% |
| `re.findall.100` | 2.93 µs | 3.07 µs | 1.05× | 96% |
| `re.findall.10k` | 184.03 µs | 196.81 µs | 1.07× | 94% |
| `re.sub.100` | 2.40 µs | 2.88 µs | 1.20× | 83% |
| `re.sub.10k` | 196.13 µs | 156.73 µs | 0.80× | 125% |
| `re.split.100` | 2.77 µs | 2.87 µs | 1.04× | 97% |
| `re.split.10k` | 190.85 µs | 157.88 µs | 0.83× | 121% |
| `re.compile_cached.10k` | 1.27 ms | 5.43 ms | 4.29× | 23% |
| `re.match_log.10k` | 4.26 ms | 6.11 ms | 1.43× | 70% |

### 4.4 bytes（46 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `bytes.join.1` | 21 ns | 39 ns | 1.85× | 54% |
| `bytes.join.100` | 731 ns | 590 ns | 0.81× | 124% |
| `bytes.join.10k` | 323.41 µs | 122.63 µs | 0.38× | 264% |
| `bytes.repeat.100` | 48 ns | 102 ns | 2.13× | 47% |
| `bytes.repeat.10k` | 333 ns | 3.56 µs | 10.7× | 9% |
| `bytes.repeat.100k` | 3.30 µs | 27.61 µs | 8.37× | 12% |
| `bytes.slice.1` | 29 ns | 76 ns | 2.62× | 38% |
| `bytes.slice.100` | 41 ns | 92 ns | 2.26× | 44% |
| `bytes.slice.10k` | 228 ns | 1.39 µs | 6.08× | 16% |
| `bytes.index.100k` | 2.24 ms | 1.87 ms | 0.83× | 120% |
| `bytes.iter.100` | 1.27 µs | 1.80 µs | 1.42× | 71% |
| `bytes.iter.10k` | 140.75 µs | 182.10 µs | 1.29× | 77% |
| `bytes.iter.100k` | 1.46 ms | 1.79 ms | 1.23× | 81% |
| `bytes.sum.100` | 296 ns | 65 ns | 0.22× | 457% |
| `bytes.sum.10k` | 23.86 µs | 1.27 µs | 0.05× | 1883% |
| `bytes.sum.100k` | 228.83 µs | 11.24 µs | 0.05× | 2036% |
| `bytes.find_last.100` | 43 ns | 46 ns | 1.06× | 94% |
| `bytes.find_last.10k` | 1000 ns | 371 ns | 0.37× | 269% |
| `bytes.find_last.100k` | 8.99 µs | 3.04 µs | 0.34× | 295% |
| `bytes.hex.100` | 88 ns | 120 ns | 1.37× | 73% |
| `bytes.hex.10k` | 5.16 µs | 5.80 µs | 1.12× | 89% |
| `bytes.hex.100k` | 49.62 µs | 50.95 µs | 1.03× | 97% |
| `bytes.fromhex.100` | 138 ns | 218 ns | 1.58× | 63% |
| `bytes.fromhex.10k` | 8.93 µs | 12.25 µs | 1.37× | 73% |
| `bytes.fromhex.100k` | 87.86 µs | 115.51 µs | 1.31× | 76% |
| `bytes.split.1` | 40 ns | 98 ns | 2.44× | 41% |
| `bytes.split.100` | 1.59 µs | 2.23 µs | 1.40× | 71% |
| `bytes.split.10k` | 203.16 µs | 445.89 µs | 2.19× | 46% |
| `bytes.replace.100` | 104 ns | 100 ns | 0.97× | 103% |
| `bytes.replace.10k` | 5.07 µs | 3.35 µs | 0.66× | 151% |
| `bytes.replace.100k` | 53.05 µs | 29.23 µs | 0.55× | 182% |
| `bytes.from_list.1` | 47 ns | 55 ns | 1.18× | 85% |
| `bytes.from_list.100` | 335 ns | 180 ns | 0.54× | 186% |
| `bytes.from_list.10k` | 26.84 µs | 12.58 µs | 0.47× | 213% |
| `int.to_bytes.100k` | 4.51 ms | 8.68 ms | 1.92× | 52% |
| `int.from_bytes.100k` | 6.67 ms | 8.21 ms | 1.23× | 81% |
| `bytearray.append.1` | 124 ns | 159 ns | 1.28× | 78% |
| `bytearray.append.100` | 2.12 µs | 2.05 µs | 0.97× | 103% |
| `bytearray.append.10k` | 189.13 µs | 182.91 µs | 0.97× | 103% |
| `bytearray.extend.100` | 110 ns | 158 ns | 1.44× | 70% |
| `bytearray.extend.10k` | 5.55 µs | 4.55 µs | 0.82× | 122% |
| `bytearray.index.100k` | 2.32 ms | 1.84 ms | 0.79× | 126% |
| `bytearray.iter.100` | 1.31 µs | 1.80 µs | 1.37× | 73% |
| `bytearray.iter.10k` | 145.92 µs | 181.88 µs | 1.25× | 80% |
| `memoryview.iter.10k` | 162.72 µs | 206.67 µs | 1.27× | 79% |
| `memoryview.iter.100k` | 1.66 ms | 2.10 ms | 1.26× | 79% |

### 4.5 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 11.49 ms | 9.65 ms | 0.84× | 119% |
| `list.from_range.1` | 72 ns | 131 ns | 1.82× | 55% |
| `list.from_range.100` | 269 ns | 292 ns | 1.08× | 92% |
| `list.from_range.10k` | 75.32 µs | 11.39 µs | 0.15× | 661% |
| `list.from_range.100k` | 916.92 µs | 137.37 µs | 0.15× | 667% |
| `list.append.1` | 84 ns | 151 ns | 1.80× | 56% |
| `list.append.100` | 1.47 µs | 2.25 µs | 1.53× | 65% |
| `list.append.10k` | 176.58 µs | 184.29 µs | 1.04× | 96% |
| `list.append.100k` | 2.23 ms | 2.23 ms | 1.00× | 100% |
| `list.compr.1` | 71 ns | 108 ns | 1.52× | 66% |
| `list.compr.100` | 1.45 µs | 1.66 µs | 1.14× | 87% |
| `list.compr.10k` | 233.59 µs | 135.35 µs | 0.58× | 173% |
| `list.compr.100k` | 2.77 ms | 1.75 ms | 0.63× | 158% |
| `list.compr_cond.100` | 2.61 µs | 2.62 µs | 1.00× | 100% |
| `list.compr_cond.10k` | 332.50 µs | 234.43 µs | 0.71× | 142% |
| `list.extend.100` | 139 ns | 203 ns | 1.45× | 69% |
| `list.extend.10k` | 12.81 µs | 7.92 µs | 0.62× | 162% |
| `list.extend.100k` | 307.31 µs | 112.31 µs | 0.37× | 274% |
| `list.iter.100` | 1.08 µs | 219 ns | 0.20× | 493% |
| `list.iter.10k` | 109.07 µs | 17.20 µs | 0.16× | 634% |
| `list.iter.100k` | 1.61 ms | 168.87 µs | 0.10× | 955% |
| `list.sum.100` | 291 ns | 76 ns | 0.26× | 384% |
| `list.sum.10k` | 22.73 µs | 1.92 µs | 0.08× | 1181% |
| `list.sum.100k` | 261.30 µs | 17.37 µs | 0.07× | 1505% |
| `list.index.100` | 2.77 ms | 2.10 ms | 0.76× | 132% |
| `list.index.10k` | 3.30 ms | 2.10 ms | 0.64× | 157% |
| `list.slice_copy.100` | 133 ns | 214 ns | 1.61× | 62% |
| `list.slice_copy.10k` | 13.04 µs | 8.54 µs | 0.65× | 153% |
| `list.slice_copy.100k` | 299.32 µs | 102.03 µs | 0.34× | 293% |
| `list.slice_step.100` | 69 ns | 199 ns | 2.90× | 34% |
| `list.slice_step.10k` | 9.30 µs | 7.07 µs | 0.76× | 132% |
| `list.slice_step.100k` | 291.66 µs | 76.45 µs | 0.26× | 381% |
| `list.stack.100k` | 3.63 ms | 3.21 ms | 0.89× | 113% |
| `list.insert0.1` | 90 ns | 143 ns | 1.58× | 63% |
| `list.insert0.100` | 3.27 µs | 3.24 µs | 0.99× | 101% |
| `list.insert0.1k` | 105.86 µs | 61.14 µs | 0.58× | 173% |
| `list.pop0.1` | 43 ns | 108 ns | 2.50× | 40% |
| `list.pop0.100` | 2.63 µs | 3.79 µs | 1.44× | 70% |
| `list.pop0.1k` | 49.90 µs | 58.71 µs | 1.18× | 85% |
| `list.del0.1` | 75 ns | 175 ns | 2.31× | 43% |
| `list.del0.100` | 2.76 µs | 4.02 µs | 1.45× | 69% |
| `list.del0.1k` | 122.21 µs | 55.95 µs | 0.46× | 218% |
| `list.in_last.1` | 1.98 ms | 2.88 ms | 1.45× | 69% |
| `list.in_last.100` | 485.74 µs | 88.09 µs | 0.18× | 551% |
| `list.in_last.10k` | 487.92 µs | 47.66 µs | 0.10× | 1024% |
| `list.in_miss.1` | 2.10 ms | 3.00 ms | 1.43× | 70% |
| `list.in_miss.100` | 486.11 µs | 75.49 µs | 0.16× | 644% |
| `list.in_miss.10k` | 486.85 µs | 46.14 µs | 0.09× | 1055% |
| `list.index_method.100` | 470.22 µs | 49.03 µs | 0.10× | 959% |
| `list.index_method.10k` | 444.62 µs | 14.81 µs | 0.03× | 3003% |
| `list.count.100` | 444.93 µs | 45.35 µs | 0.10× | 981% |
| `list.count.10k` | 425.34 µs | 15.70 µs | 0.04× | 2709% |
| `list.reverse_slice.100` | 154 ns | 280 ns | 1.81× | 55% |
| `list.reverse_slice.10k` | 12.90 µs | 13.33 µs | 1.03× | 97% |
| `list.reverse_slice.100k` | 285.86 µs | 142.60 µs | 0.50× | 200% |
| `list.reverse.100` | 163 ns | 239 ns | 1.47× | 68% |
| `list.reverse.10k` | 15.66 µs | 11.34 µs | 0.72× | 138% |
| `list.reverse.100k` | 375.75 µs | 147.17 µs | 0.39× | 255% |
| `list.sort_int.1` | 75 ns | 160 ns | 2.13× | 47% |
| `list.sort_int.100` | 2.68 µs | 5.90 µs | 2.20× | 45% |
| `list.sort_int.10k` | 790.71 µs | 693.73 µs | 0.88× | 114% |
| `list.sort_float.100` | 2.37 µs | 5.22 µs | 2.20× | 45% |
| `list.sort_float.10k` | 742.25 µs | 687.41 µs | 0.93× | 108% |
| `list.sort_str.100` | 3.94 µs | 9.31 µs | 2.36× | 42% |
| `list.sort_str.1k` | 72.47 µs | 95.10 µs | 1.31× | 76% |
| `list.sort_presorted.100` | 419 ns | 1.25 µs | 2.98× | 34% |
| `list.sort_presorted.10k` | 33.03 µs | 83.01 µs | 2.51× | 40% |
| `list.sort_revsorted.100` | 498 ns | 1.21 µs | 2.43× | 41% |
| `list.sort_revsorted.10k` | 42.38 µs | 86.45 µs | 2.04× | 49% |
| `list.sort_key_lambda.100` | 5.33 µs | 8.13 µs | 1.53× | 66% |
| `list.sort_key_lambda.1k` | 74.85 µs | 70.87 µs | 0.95× | 106% |
| `list.sort_key_tuple.100` | 5.11 µs | 9.14 µs | 1.79× | 56% |
| `list.sort_key_tuple.1k` | 70.61 µs | 72.97 µs | 1.03× | 97% |
| `list.sort_key_itemgetter.100` | 3.48 µs | 14.67 µs | 4.22× | 24% |
| `list.sort_key_itemgetter.1k` | 55.00 µs | 125.17 µs | 2.28× | 44% |
| `list.sort_inplace.100` | 2.60 µs | 5.11 µs | 1.97× | 51% |
| `list.sort_inplace.10k` | 790.44 µs | 642.69 µs | 0.81× | 123% |
| `list.min_max.100` | 938.51 µs | 258.76 µs | 0.28× | 363% |
| `list.min_max.10k` | 834.19 µs | 189.44 µs | 0.23× | 440% |
| `list.min_max.100k` | 875.77 µs | 194.32 µs | 0.22× | 451% |
| `list.map_lambda.100` | 3.08 µs | 5.02 µs | 1.63× | 61% |
| `list.map_lambda.10k` | 312.48 µs | 438.03 µs | 1.40× | 71% |
| `list.compr_call.100` | 2.56 µs | 3.68 µs | 1.44× | 70% |
| `list.compr_call.10k` | 307.83 µs | 328.34 µs | 1.07× | 94% |
| `list.filter.100` | 1.16 µs | 1.38 µs | 1.19× | 84% |
| `list.filter.10k` | 117.74 µs | 116.91 µs | 0.99× | 101% |
| `list.filter.100k` | 1.33 ms | 1.19 ms | 0.89× | 112% |
| `list.zip.100` | 1.78 µs | 2.53 µs | 1.42× | 70% |
| `list.zip.10k` | 310.37 µs | 538.50 µs | 1.74× | 58% |
| `list.enumerate.100` | 1.30 µs | 2.52 µs | 1.94× | 51% |
| `list.enumerate.10k` | 264.24 µs | 546.07 µs | 2.07× | 48% |
| `list.copy.100` | 147 ns | 155 ns | 1.05× | 95% |
| `list.copy.10k` | 12.78 µs | 4.75 µs | 0.37× | 269% |
| `list.copy.100k` | 449.62 µs | 75.67 µs | 0.17× | 594% |
| `list.mul.100` | 136 ns | 190 ns | 1.39× | 72% |
| `list.mul.10k` | 4.24 µs | 4.15 µs | 0.98× | 102% |
| `list.mul.100k` | 53.59 µs | 53.75 µs | 1.00× | 100% |
| `list.unpack10.100k` | 2.50 ms | 2.60 ms | 1.04× | 96% |
| `list.starargs10.100k` | 8.95 ms | 16.93 ms | 1.89× | 53% |

### 4.6 tuple（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `tuple.literal5.100k` | 5.57 ms | 6.40 ms | 1.15× | 87% |
| `tuple.build.1` | 23 ns | 70 ns | 3.08× | 32% |
| `tuple.build.100` | 152 ns | 154 ns | 1.02× | 98% |
| `tuple.build.10k` | 12.96 µs | 34.02 µs | 2.62× | 38% |
| `tuple.unpack5.100k` | 1.94 ms | 1.92 ms | 0.99× | 101% |
| `tuple.index.100k` | 1.92 ms | 1.38 ms | 0.72× | 139% |
| `tuple.iter.100` | 1.02 µs | 220 ns | 0.22× | 462% |
| `tuple.iter.10k` | 103.36 µs | 17.25 µs | 0.17× | 599% |
| `tuple.iter.100k` | 1.60 ms | 170.34 µs | 0.11× | 941% |
| `tuple.sum.100` | 235 ns | 75 ns | 0.32× | 314% |
| `tuple.sum.10k` | 20.18 µs | 1.91 µs | 0.09× | 1055% |
| `tuple.sum.100k` | 228.73 µs | 17.43 µs | 0.08× | 1313% |

### 4.7 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 9.55 ms | 16.37 ms | 1.71× | 58% |
| `dict.build_int.1` | 74 ns | 171 ns | 2.30× | 44% |
| `dict.build_int.100` | 2.02 µs | 3.72 µs | 1.84× | 54% |
| `dict.build_int.10k` | 355.71 µs | 440.17 µs | 1.24× | 81% |
| `dict.build_int.100k` | 5.37 ms | 5.47 ms | 1.02× | 98% |
| `dict.build_str.1` | 42 ns | 158 ns | 3.79× | 26% |
| `dict.build_str.100` | 2.04 µs | 4.50 µs | 2.21× | 45% |
| `dict.build_str.10k` | 400.62 µs | 550.35 µs | 1.37× | 73% |
| `dict.build_str.100k` | 6.49 ms | 6.71 ms | 1.03× | 97% |
| `dict.get_int.1` | 2.95 ms | 2.70 ms | 0.92× | 109% |
| `dict.get_int.100` | 2.96 ms | 3.00 ms | 1.01× | 99% |
| `dict.get_int.10k` | 3.14 ms | 3.28 ms | 1.05× | 96% |
| `dict.get_str.1` | 2.92 ms | 2.51 ms | 0.86× | 117% |
| `dict.get_str.100` | 3.29 ms | 3.49 ms | 1.06× | 94% |
| `dict.get_str.10k` | 3.93 ms | 3.67 ms | 0.93× | 107% |
| `dict.in_miss.1` | 2.81 ms | 4.27 ms | 1.52× | 66% |
| `dict.in_miss.100` | 3.49 ms | 4.54 ms | 1.30× | 77% |
| `dict.in_miss.10k` | 4.91 ms | 4.73 ms | 0.96× | 104% |
| `dict.get_default.1` | 3.61 ms | 4.83 ms | 1.34× | 75% |
| `dict.get_default.100` | 4.21 ms | 5.16 ms | 1.22× | 82% |
| `dict.get_default.10k` | 5.38 ms | 5.63 ms | 1.05× | 95% |
| `dict.set_overwrite.1` | 2.72 ms | 2.39 ms | 0.88× | 114% |
| `dict.set_overwrite.100` | 26.42 µs | 31.36 µs | 1.19× | 84% |
| `dict.set_overwrite.10k` | 393 ns | 508 ns | 1.29× | 77% |
| `dict.del_add.1` | 156 ns | 429 ns | 2.75× | 36% |
| `dict.del_add.100` | 4.45 µs | 11.57 µs | 2.60× | 38% |
| `dict.del_add.10k` | 732.90 µs | 1.25 ms | 1.71× | 58% |
| `dict.iter_keys.1` | 40 ns | 47 ns | 1.18× | 85% |
| `dict.iter_keys.100` | 1.14 µs | 1.12 µs | 0.98× | 102% |
| `dict.iter_keys.10k` | 115.92 µs | 107.99 µs | 0.93× | 107% |
| `dict.iter_keys.100k` | 1.23 ms | 1.08 ms | 0.88× | 114% |
| `dict.iter_values.100` | 1.27 µs | 1.22 µs | 0.96× | 104% |
| `dict.iter_values.10k` | 124.12 µs | 114.17 µs | 0.92× | 109% |
| `dict.iter_values.100k` | 1.79 ms | 1.13 ms | 0.63× | 158% |
| `dict.iter_items.100` | 1.66 µs | 4.25 µs | 2.56× | 39% |
| `dict.iter_items.10k` | 165.66 µs | 420.46 µs | 2.54× | 39% |
| `dict.iter_items.100k` | 2.16 ms | 4.55 ms | 2.10× | 48% |
| `dict.items_list.1` | 7.80 ms | 14.73 ms | 1.89× | 53% |
| `dict.items_list.100` | 985.00 µs | 2.62 ms | 2.65× | 38% |
| `dict.items_list.10k` | 1.76 ms | 3.54 ms | 2.02× | 50% |
| `dict.keys_list.1` | 6.54 ms | 11.54 ms | 1.76× | 57% |
| `dict.keys_list.100` | 281.82 µs | 448.43 µs | 1.59× | 63% |
| `dict.keys_list.10k` | 210.98 µs | 336.10 µs | 1.59× | 63% |
| `dict.compr.1` | 78 ns | 158 ns | 2.04× | 49% |
| `dict.compr.100` | 2.49 µs | 3.09 µs | 1.24× | 81% |
| `dict.compr.10k` | 438.83 µs | 399.36 µs | 0.91× | 110% |
| `dict.zip.1` | 15.33 ms | 23.75 ms | 1.55× | 65% |
| `dict.zip.100` | 2.19 ms | 1.73 ms | 0.79× | 126% |
| `dict.zip.10k` | 3.32 ms | 2.07 ms | 0.62× | 160% |
| `dict.fromkeys.1` | 9.97 ms | 20.22 ms | 2.03× | 49% |
| `dict.fromkeys.100` | 1.77 ms | 1.06 ms | 0.60× | 167% |
| `dict.fromkeys.10k` | 2.56 ms | 1.48 ms | 0.58× | 172% |
| `dict.copy.1` | 48 ns | 112 ns | 2.33× | 43% |
| `dict.copy.100` | 246 ns | 803 ns | 3.26× | 31% |
| `dict.copy.10k` | 20.20 µs | 127.48 µs | 6.31× | 16% |
| `dict.copy.100k` | 1.26 ms | 1.55 ms | 1.24× | 81% |
| `dict.update.1` | 6.47 ms | 12.52 ms | 1.94× | 52% |
| `dict.update.100` | 242.23 µs | 813.58 µs | 3.36× | 30% |
| `dict.update.10k` | 202.53 µs | 1.25 ms | 6.17× | 16% |
| `dict.merge_bar.1` | 5.67 ms | 12.82 ms | 2.26× | 44% |
| `dict.merge_bar.100` | 1.64 ms | 2.38 ms | 1.46× | 69% |
| `dict.merge_bar.10k` | 4.12 ms | 3.44 ms | 0.83× | 120% |
| `dict.setdefault.100` | 4.17 µs | 9.62 µs | 2.31× | 43% |
| `dict.setdefault.1k` | 37.90 µs | 89.18 µs | 2.35× | 43% |
| `dict.pop.1` | 7.50 ms | 16.57 ms | 2.21× | 45% |
| `dict.pop.100` | 3.03 ms | 4.76 ms | 1.57× | 63% |
| `dict.pop.10k` | 3.53 ms | 5.16 ms | 1.46× | 68% |
| `dict.nested_access.100k` | 3.45 ms | 2.50 ms | 0.73× | 138% |
| `dict.wordcount.100` | 3.67 µs | 7.98 µs | 2.17× | 46% |
| `dict.wordcount.10k` | 329.36 µs | 606.70 µs | 1.84× | 54% |
| `dict.len.100k` | 1.70 ms | 2.25 ms | 1.32× | 76% |

### 4.8 set（36 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `set.literal5.100k` | 8.87 ms | 19.17 ms | 2.16× | 46% |
| `set.build.1` | 98 ns | 232 ns | 2.36× | 42% |
| `set.build.100` | 1.85 µs | 4.24 µs | 2.29× | 44% |
| `set.build.10k` | 349.64 µs | 471.39 µs | 1.35× | 74% |
| `set.build.100k` | 3.99 ms | 5.59 ms | 1.40× | 71% |
| `set.from_list.100` | 900 ns | 1.24 µs | 1.38× | 73% |
| `set.from_list.10k` | 360.49 µs | 182.86 µs | 0.51× | 197% |
| `set.from_list.100k` | 3.14 ms | 2.16 ms | 0.69× | 146% |
| `set.in_int.1` | 3.16 ms | 3.62 ms | 1.15× | 87% |
| `set.in_int.100` | 3.17 ms | 3.95 ms | 1.24× | 80% |
| `set.in_int.10k` | 3.39 ms | 4.40 ms | 1.30× | 77% |
| `set.in_miss.1` | 2.80 ms | 3.42 ms | 1.22× | 82% |
| `set.in_miss.100` | 2.80 ms | 3.72 ms | 1.33× | 75% |
| `set.in_miss.10k` | 3.02 ms | 3.81 ms | 1.26× | 79% |
| `set.in_str.100` | 3.28 ms | 4.01 ms | 1.22× | 82% |
| `set.in_str.10k` | 3.67 ms | 4.20 ms | 1.15× | 87% |
| `set.discard_half.100` | 1.81 ms | 3.10 ms | 1.71× | 59% |
| `set.discard_half.10k` | 3.15 ms | 3.43 ms | 1.09× | 92% |
| `set.iter.100` | 1.27 µs | 858 ns | 0.68× | 147% |
| `set.iter.10k` | 127.79 µs | 81.90 µs | 0.64× | 156% |
| `set.iter.100k` | 1.73 ms | 828.35 µs | 0.48× | 209% |
| `set.union.1` | 5.66 ms | 16.42 ms | 2.90× | 34% |
| `set.union.100` | 1.24 ms | 2.43 ms | 1.96× | 51% |
| `set.union.10k` | 4.08 ms | 2.77 ms | 0.68× | 147% |
| `set.intersection.1` | 5.77 ms | 17.26 ms | 2.99× | 33% |
| `set.intersection.100` | 829.42 µs | 1.80 ms | 2.17× | 46% |
| `set.intersection.10k` | 2.64 ms | 1.78 ms | 0.68× | 148% |
| `set.difference.1` | 4.90 ms | 14.92 ms | 3.04× | 33% |
| `set.difference.100` | 678.57 µs | 1.82 ms | 2.69× | 37% |
| `set.difference.10k` | 2.38 ms | 1.83 ms | 0.77× | 130% |
| `set.compr.100` | 1.67 µs | 3.17 µs | 1.90× | 53% |
| `set.compr.10k` | 383.22 µs | 346.89 µs | 0.91× | 110% |
| `set.dedupe.100` | 828.43 µs | 1.21 ms | 1.47× | 68% |
| `set.dedupe.10k` | 1.65 ms | 1.60 ms | 0.97× | 103% |
| `set.list.100` | 331.91 µs | 179.47 µs | 0.54× | 185% |
| `set.list.10k` | 219.07 µs | 79.85 µs | 0.36× | 274% |

### 4.9 迭代器与生成器（61 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `range.for.100` | 1.01 µs | 158 ns | 0.16× | 642% |
| `range.for.10k` | 115.64 µs | 9.14 µs | 0.08× | 1265% |
| `range.for.100k` | 1.67 ms | 92.16 µs | 0.06× | 1814% |
| `range.sum.100` | 360 ns | 1.73 µs | 4.81× | 21% |
| `range.sum.10k` | 58.47 µs | 164.42 µs | 2.81× | 36% |
| `range.sum.100k` | 607.75 µs | 1.63 ms | 2.69× | 37% |
| `range.index.100k` | 3.67 ms | 2.57 ms | 0.70× | 143% |
| `gen.func.100` | 1.49 µs | 3.30 µs | 2.21× | 45% |
| `gen.func.10k` | 161.60 µs | 257.37 µs | 1.59× | 63% |
| `gen.func.100k` | 1.61 ms | 2.56 ms | 1.59× | 63% |
| `gen.exp.100` | 2.05 µs | 3.38 µs | 1.65× | 61% |
| `gen.exp.10k` | 221.09 µs | 264.29 µs | 1.20× | 84% |
| `gen.exp.100k` | 3.45 ms | 3.05 ms | 0.88× | 113% |
| `gen.yield_from.100` | 1.54 µs | 11.81 µs | 7.68× | 13% |
| `gen.yield_from.10k` | 165.69 µs | 1.02 ms | 6.13× | 16% |
| `gen.yield_from.100k` | 1.69 ms | 10.34 ms | 6.10× | 16% |
| `gen.pipeline.100` | 2.40 µs | 4.87 µs | 2.03× | 49% |
| `gen.pipeline.10k` | 268.65 µs | 339.63 µs | 1.26× | 79% |
| `gen.pipeline.100k` | 2.73 ms | 3.35 ms | 1.23× | 81% |
| `gen.map_lambda.100` | 2.67 µs | 4.70 µs | 1.76× | 57% |
| `gen.map_lambda.10k` | 273.32 µs | 430.24 µs | 1.57× | 64% |
| `gen.map_lambda.100k` | 2.89 ms | 4.31 ms | 1.49× | 67% |
| `gen.filter_lambda.100` | 2.71 µs | 4.30 µs | 1.58× | 63% |
| `gen.filter_lambda.10k` | 253.93 µs | 407.28 µs | 1.60× | 62% |
| `gen.filter_lambda.100k` | 2.58 ms | 4.12 ms | 1.60× | 63% |
| `iter.next.100` | 1.83 µs | 2.51 µs | 1.37× | 73% |
| `iter.next.10k` | 209.53 µs | 234.10 µs | 1.12× | 90% |
| `iter.next.100k` | 2.70 ms | 2.39 ms | 0.89× | 113% |
| `iter.enumerate.100` | 1.80 µs | 4.71 µs | 2.61× | 38% |
| `iter.enumerate.10k` | 224.43 µs | 451.89 µs | 2.01× | 50% |
| `iter.enumerate.100k` | 2.95 ms | 4.69 ms | 1.59× | 63% |
| `iter.zip.100` | 1.90 µs | 5.24 µs | 2.76× | 36% |
| `iter.zip.10k` | 219.79 µs | 516.16 µs | 2.35× | 43% |
| `iter.zip.100k` | 2.81 ms | 5.24 ms | 1.86× | 54% |
| `iter.pairwise.100` | 2.59 µs | 12.07 µs | 4.66× | 21% |
| `iter.pairwise.10k` | 252.59 µs | 1.10 ms | 4.35× | 23% |
| `iter.pairwise.100k` | 3.77 ms | 11.34 ms | 3.00× | 33% |
| `itertools.chain.100` | 867 ns | 3.54 µs | 4.09× | 24% |
| `itertools.chain.10k` | 73.51 µs | 277.13 µs | 3.77× | 27% |
| `itertools.chain.100k` | 795.21 µs | 2.72 ms | 3.43× | 29% |
| `itertools.accumulate.100` | 1.00 µs | 2.59 µs | 2.59× | 39% |
| `itertools.accumulate.10k` | 106.62 µs | 232.43 µs | 2.18× | 46% |
| `itertools.islice_count.100` | 529 ns | 2.82 µs | 5.33× | 19% |
| `itertools.islice_count.10k` | 71.50 µs | 252.19 µs | 3.53× | 28% |
| `itertools.islice_count.100k` | 742.99 µs | 2.53 ms | 3.40× | 29% |
| `itertools.repeat.100` | 357 ns | 1.08 µs | 3.02× | 33% |
| `itertools.repeat.10k` | 23.92 µs | 87.46 µs | 3.66× | 27% |
| `itertools.repeat.100k` | 227.67 µs | 880.11 µs | 3.87× | 26% |
| `itertools.permutations.6` | 21.33 µs | 52.85 µs | 2.48× | 40% |
| `itertools.permutations.8` | 1.30 ms | 2.87 ms | 2.22× | 45% |
| `itertools.combinations.12` | 14.09 µs | 34.16 µs | 2.42× | 41% |
| `itertools.combinations.20` | 128.24 µs | 315.46 µs | 2.46× | 41% |
| `itertools.product.10` | 23.22 µs | 67.39 µs | 2.90× | 34% |
| `itertools.product.30` | 597.93 µs | 1.75 ms | 2.93× | 34% |
| `itertools.groupby.100` | 12.07 µs | 30.17 µs | 2.50× | 40% |
| `itertools.groupby.1k` | 124.35 µs | 287.29 µs | 2.31× | 43% |
| `iter.reversed.100` | 338 ns | 779 ns | 2.31× | 43% |
| `iter.reversed.10k` | 28.30 µs | 65.91 µs | 2.33× | 43% |
| `iter.reversed.100k` | 290.28 µs | 640.45 µs | 2.21× | 45% |
| `iter.starmap.100` | 2.87 µs | 10.55 µs | 3.67× | 27% |
| `iter.starmap.10k` | 302.04 µs | 988.68 µs | 3.27× | 31% |

### 4.10 函数调用（19 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `call.noargs.100k` | 2.01 ms | 3.21 ms | 1.60× | 63% |
| `call.args3.100k` | 3.96 ms | 4.31 ms | 1.09× | 92% |
| `call.kwargs.100k` | 4.65 ms | 8.37 ms | 1.80× | 56% |
| `call.default.100k` | 4.33 ms | 7.13 ms | 1.65× | 61% |
| `call.varargs.100k` | 4.40 ms | 7.17 ms | 1.63× | 61% |
| `call.varkw.100k` | 7.47 ms | 15.75 ms | 2.11× | 47% |
| `call.mixed.100k` | 8.47 ms | 18.04 ms | 2.13× | 47% |
| `call.lambda_inline.100k` | 6.43 ms | 5.93 ms | 0.92× | 108% |
| `call.lambda_precall.100k` | 3.32 ms | 2.93 ms | 0.88× | 113% |
| `call.closure.100k` | 3.41 ms | 3.07 ms | 0.90× | 111% |
| `call.closure2.100k` | 4.09 ms | 3.83 ms | 0.93× | 107% |
| `call.higher_order.100k` | 4.46 ms | 5.75 ms | 1.29× | 78% |
| `call.builtin_len.100k` | 1.73 ms | 2.46 ms | 1.42× | 70% |
| `call.builtin_isinstance.100k` | 2.10 ms | 4.16 ms | 1.98× | 51% |
| `call.from_list.100k` | 4.00 ms | 3.22 ms | 0.81× | 124% |
| `call.partial.100k` | 5.86 ms | 4.69 ms | 0.80× | 125% |
| `call.lru_cache_hit.100k` | 3.92 ms | 10.11 ms | 2.58× | 39% |
| `call.recursion_fib.20` | 403.63 µs | 545.10 µs | 1.35× | 74% |
| `call.recursion_fib.25` | 4.48 ms | 6.14 ms | 1.37× | 73% |

### 4.11 类与对象（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `class.create.100` | 6.43 µs | 25.33 µs | 3.94× | 25% |
| `class.create.10k` | 835.90 µs | 2.68 ms | 3.20× | 31% |
| `class.attr_get.100k` | 1.96 ms | 2.68 ms | 1.37× | 73% |
| `class.attr_set.100k` | 972.32 µs | 1.79 ms | 1.84× | 54% |
| `class.getattr.100k` | 2.65 ms | 4.57 ms | 1.73× | 58% |
| `class.setattr.100k` | 2.71 ms | 4.09 ms | 1.51× | 66% |
| `class.method_noargs.100k` | 2.80 ms | 4.11 ms | 1.47× | 68% |
| `class.method_args.100k` | 3.47 ms | 3.73 ms | 1.07× | 93% |
| `class.method_other.100k` | 3.53 ms | 5.81 ms | 1.64× | 61% |
| `class.property_get.100k` | 2.15 ms | 5.39 ms | 2.51× | 40% |
| `class.property_set.100k` | 3.98 ms | 7.66 ms | 1.93× | 52% |
| `class.slots_create.100` | 5.50 µs | 23.38 µs | 4.25× | 24% |
| `class.slots_create.10k` | 556.93 µs | 2.27 ms | 4.07× | 25% |
| `class.slots_get.100k` | 1.41 ms | 1.84 ms | 1.31× | 76% |
| `class.inherit_create_call.100` | 10.47 µs | 45.05 µs | 4.30× | 23% |
| `class.inherit_create_call.10k` | 1.14 ms | 4.49 ms | 3.95× | 25% |
| `class.inherit_super_call.100k` | 5.66 ms | 19.57 ms | 3.46× | 29% |
| `class.dunder_add.100k` | 10.51 ms | 35.47 ms | 3.37× | 30% |
| `class.dunder_getitem.100k` | 3.17 ms | 5.90 ms | 1.86× | 54% |
| `class.dunder_len.100k` | 3.92 ms | 5.70 ms | 1.46× | 69% |
| `class.dunder_iter.10k` | 903.37 µs | 6.00 ms | 6.64× | 15% |
| `class.dunder_repr.10k` | 1.35 ms | 2.67 ms | 1.98× | 50% |
| `class.dunder_str.10k` | 1.34 ms | 2.83 ms | 2.11× | 47% |
| `class.dunder_eq.100k` | 5.73 ms | 10.26 ms | 1.79× | 56% |
| `class.dunder_call.100k` | 4.94 ms | 5.44 ms | 1.10× | 91% |
| `class.dunder_contains.100k` | 4.80 ms | 7.50 ms | 1.56× | 64% |
| `class.classmethod.100k` | 5.09 ms | 8.36 ms | 1.64× | 61% |
| `class.staticmethod.100k` | 4.23 ms | 6.42 ms | 1.52× | 66% |
| `class.isinstance.100k` | 2.15 ms | 4.19 ms | 1.95× | 51% |
| `class.dataclass_create.100` | 16.07 µs | 38.46 µs | 2.39× | 42% |
| `class.dataclass_create.10k` | 1.63 ms | 3.77 ms | 2.31× | 43% |
| `class.dataclass_get.100k` | 1.43 ms | 1.84 ms | 1.28× | 78% |
| `class.namedtuple_create.100` | 26.33 µs | 65.48 µs | 2.49× | 40% |
| `class.namedtuple_create.10k` | 2.65 ms | 6.60 ms | 2.49× | 40% |
| `class.namedtuple_get.100k` | 1.99 ms | 1.84 ms | 0.92× | 108% |
| `class.bind_and_call.100k` | 2.79 ms | 4.21 ms | 1.51× | 66% |
| `class.bound_method.100k` | 2.71 ms | 3.95 ms | 1.45× | 69% |

### 4.12 变量访问（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `var.local.100k` | 2.51 ms | 428.57 µs | 0.17× | 586% |
| `var.global_read.100k` | 1.27 ms | 471.77 µs | 0.37× | 270% |
| `var.global_write.100k` | 1.66 ms | 1.39 ms | 0.84× | 119% |
| `var.module_attr.100k` | 2.14 ms | 3.15 ms | 1.47× | 68% |

### 4.13 控制流与异常（21 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `flow.while.100k` | 1.93 ms | 1.31 ms | 0.68× | 147% |
| `flow.for_pass.100k` | 550.35 µs | 53.89 µs | 0.10× | 1021% |
| `flow.if_elif8.100k` | 3.57 ms | 1.21 ms | 0.34× | 295% |
| `flow.ternary.100k` | 1.91 ms | 553.04 µs | 0.29× | 345% |
| `flow.short_circuit.100k` | 1.92 ms | 464.53 µs | 0.24× | 414% |
| `flow.chained_cmp.100k` | 2.33 ms | 2.66 ms | 1.15× | 87% |
| `flow.break_continue.100k` | 1.81 ms | 1.66 ms | 0.92× | 109% |
| `flow.nested_loop.100x1k` | 980.16 µs | 95.33 µs | 0.10× | 1028% |
| `exc.try_no_exc.100k` | 1.23 ms | 1.48 ms | 1.21× | 83% |
| `exc.try_finally.100k` | 1.23 ms | 1.45 ms | 1.18× | 85% |
| `exc.try_else.100k` | 1.38 ms | 1.75 ms | 1.27× | 79% |
| `exc.raise_valueerror.10k` | 854.22 µs | 4.33 ms | 5.07× | 20% |
| `exc.zero_division.10k` | 1.04 ms | 2.53 ms | 2.43× | 41% |
| `exc.keyerror.10k` | 851.18 µs | 3.65 ms | 4.29× | 23% |
| `exc.indexerror.10k` | 909.32 µs | 2.43 ms | 2.67× | 37% |
| `exc.typeerror.10k` | 1.95 ms | 47.77 ms | 24.5× | 4% |
| `exc.raise_custom.10k` | 1.10 ms | 4.29 ms | 3.91× | 26% |
| `exc.exc_args.10k` | 990.86 µs | 4.94 ms | 4.98× | 20% |
| `exc.with_class.100k` | 4.45 ms | 8.99 ms | 2.02× | 49% |
| `exc.with_contextmanager.10k` | 5.23 ms | 45.50 ms | 8.70× | 11% |
| `exc.assert.100k` | 997.92 µs | 1.28 ms | 1.28× | 78% |

### 4.14 collections（12 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `deque.push_popleft.100` | 2.63 µs | 3.96 µs | 1.51× | 66% |
| `deque.push_popleft.10k` | 277.62 µs | 376.65 µs | 1.36× | 74% |
| `deque.push_popleft.100k` | 3.25 ms | 3.74 ms | 1.15× | 87% |
| `deque.append.100` | 1.41 µs | 3.22 µs | 2.28× | 44% |
| `deque.append.10k` | 178.78 µs | 281.58 µs | 1.57× | 63% |
| `deque.append.100k` | 2.18 ms | 2.60 ms | 1.20× | 84% |
| `defaultdict.group.100` | 4.17 µs | 11.99 µs | 2.88× | 35% |
| `defaultdict.group.10k` | 335.91 µs | 515.79 µs | 1.54× | 65% |
| `counter.count.100` | 2.55 µs | 5.58 µs | 2.18× | 46% |
| `counter.count.10k` | 199.96 µs | 469.71 µs | 2.35× | 43% |
| `counter.most_common.100` | 6.10 µs | 11.96 µs | 1.96× | 51% |
| `counter.most_common.10k` | 215.06 µs | 493.18 µs | 2.29× | 44% |

### 4.15 heapq/bisect（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `heapq.push_pop.100` | 9.02 µs | 24.96 µs | 2.77× | 36% |
| `heapq.push_pop.1k` | 142.80 µs | 341.92 µs | 2.39× | 42% |
| `heapq.push_pop.10k` | 1.93 ms | 4.21 ms | 2.18× | 46% |
| `heapq.heapify.100` | 1.08 µs | 3.88 µs | 3.61× | 28% |
| `heapq.heapify.1k` | 11.07 µs | 34.62 µs | 3.13× | 32% |
| `heapq.heapify.10k` | 181.05 µs | 343.77 µs | 1.90× | 53% |
| `heapq.nlargest10.100` | 3.61 µs | 13.84 µs | 3.84× | 26% |
| `heapq.nlargest10.1k` | 13.65 µs | 33.19 µs | 2.43× | 41% |
| `heapq.nlargest10.10k` | 99.45 µs | 171.11 µs | 1.72× | 58% |
| `bisect.insort.100` | 4.88 µs | 17.44 µs | 3.57× | 28% |
| `bisect.insort.1k` | 138.30 µs | 255.45 µs | 1.85× | 54% |
| `bisect.insort.10k` | 5.58 ms | 6.31 ms | 1.13× | 88% |
| `bisect.bisect_left.1k` | 1.11 ms | 1.98 ms | 1.79× | 56% |
| `bisect.bisect_left.10k` | 1.56 ms | 2.51 ms | 1.61× | 62% |

### 4.16 array/struct（15 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `array.build_int.100` | 1.28 µs | 1.24 µs | 0.97× | 103% |
| `array.build_int.10k` | 110.62 µs | 97.43 µs | 0.88× | 114% |
| `array.build_int.100k` | 1.16 ms | 927.05 µs | 0.80× | 125% |
| `array.build_float.100` | 1.26 µs | 1.10 µs | 0.87× | 115% |
| `array.build_float.10k` | 108.20 µs | 88.48 µs | 0.82× | 122% |
| `array.build_float.100k` | 1.27 ms | 840.22 µs | 0.66× | 151% |
| `array.iter.100` | 2.35 µs | 3.40 µs | 1.44× | 69% |
| `array.iter.10k` | 239.60 µs | 302.72 µs | 1.26× | 79% |
| `array.iter.100k` | 3.11 ms | 2.92 ms | 0.94× | 106% |
| `array.index.100k` | 2.44 ms | 2.40 ms | 0.99× | 102% |
| `array.store.100` | 2.37 µs | 2.79 µs | 1.18× | 85% |
| `array.store.10k` | 226.56 µs | 260.83 µs | 1.15× | 87% |
| `array.store.100k` | 2.66 ms | 2.37 ms | 0.89× | 112% |
| `struct.pack.100k` | 7.20 ms | 28.99 ms | 4.03× | 25% |
| `struct.unpack.100k` | 4.67 ms | 18.01 ms | 3.86× | 26% |

### 4.17 datetime（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `datetime.strftime.10k` | 11.82 ms | 37.90 ms | 3.21× | 31% |
| `datetime.strptime.1k` | 3.11 ms | 6.01 ms | 1.93× | 52% |
| `datetime.add_timedelta.100k` | 4.57 ms | 14.96 ms | 3.27× | 31% |
| `datetime.diff.100k` | 4.39 ms | 11.57 ms | 2.64× | 38% |
| `datetime.fromisoformat.10k` | 702.30 µs | 1.25 ms | 1.78× | 56% |
| `datetime.isoformat.100k` | 30.92 ms | 29.62 ms | 0.96× | 104% |

### 4.18 decimal（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `decimal.add.10k` | 910.23 µs | 1.98 ms | 2.18× | 46% |
| `decimal.mul.10k` | 876.58 µs | 2.01 ms | 2.30× | 44% |
| `decimal.div.10k` | 1.11 ms | 4.81 ms | 4.35× | 23% |
| `fraction.add.1k` | 267.48 µs | 943.58 µs | 3.53× | 28% |

### 4.19 hashlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 856 ns | 4.81 µs | 5.62× | 18% |
| `hashlib.sha256.100k` | 45.79 µs | 265.96 µs | 5.81× | 17% |
| `hashlib.md5.1k` | 1.40 µs | 3.91 µs | 2.79× | 36% |
| `hashlib.md5.100k` | 100.21 µs | 197.08 µs | 1.97× | 51% |
| `hashlib.sha1.1k` | 824 ns | 3.95 µs | 4.80× | 21% |
| `hashlib.sha1.100k` | 40.68 µs | 194.42 µs | 4.78× | 21% |

### 4.20 base64（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `base64.encode.1k` | 566 ns | 648 ns | 1.14× | 87% |
| `base64.encode.100k` | 33.92 µs | 19.41 µs | 0.57× | 175% |
| `base64.decode.1k` | 742 ns | 2.66 µs | 3.58× | 28% |
| `base64.decode.100k` | 38.16 µs | 211.10 µs | 5.53× | 18% |

### 4.21 zlib（6 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.79 µs | 5.25 µs | 0.91× | 110% |
| `zlib.compress.100k` | 88.25 µs | 136.39 µs | 1.55× | 65% |
| `zlib.decompress.1k` | 738 ns | 2.36 µs | 3.20× | 31% |
| `zlib.decompress.100k` | 18.86 µs | 57.38 µs | 3.04× | 33% |
| `zlib.crc32.1k` | 155 ns | 540 ns | 3.48× | 29% |
| `zlib.crc32.100k` | 5.91 µs | 44.21 µs | 7.48× | 13% |

### 4.22 random（5 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `random.random.100k` | 3.93 ms | 5.29 ms | 1.35× | 74% |
| `random.randint.100k` | 12.07 ms | 5.77 ms | 0.48× | 209% |
| `random.shuffle.1k` | 9.68 ms | 316.67 µs | 0.03× | 3058% |
| `random.shuffle.10k` | 97.02 ms | 3.13 ms | 0.03× | 3102% |
| `random.choice.10k` | 1.31 ms | 502.36 µs | 0.38× | 261% |

### 4.23 statistics（4 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `statistics.mean.1k` | 2.05 ms | 61.55 µs | 0.03× | 3337% |
| `statistics.mean.100k` | 198.40 ms | 6.28 ms | 0.03× | 3157% |
| `statistics.median.1k` | 337.24 µs | 555.14 µs | 1.65× | 61% |
| `statistics.median.100k` | 106.10 ms | 101.05 ms | 0.95× | 105% |

### 4.24 csv/copy/io（17 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `csv.writerows.100` | 21.70 µs | 85.96 µs | 3.96× | 25% |
| `csv.writerows.10k` | 2.74 ms | 9.23 ms | 3.37× | 30% |
| `csv.reader.100` | 15.51 µs | 36.97 µs | 2.38× | 42% |
| `csv.reader.10k` | 1.66 ms | 4.11 ms | 2.48× | 40% |
| `copy.copy_list.100` | 185 ns | 537 ns | 2.90× | 34% |
| `copy.copy_list.10k` | 13.01 µs | 9.62 µs | 0.74× | 135% |
| `copy.copy_list.100k` | 269.66 µs | 111.63 µs | 0.41× | 242% |
| `copy.deepcopy_list.100` | 135.99 µs | 259.05 µs | 1.90× | 52% |
| `copy.deepcopy_list.10k` | 15.32 ms | 27.74 ms | 1.81× | 55% |
| `copy.deepcopy_records.100` | 116.83 µs | 295.57 µs | 2.53× | 40% |
| `copy.deepcopy_records.10k` | 12.75 ms | 32.03 ms | 2.51× | 40% |
| `io.stringio_write.100` | 3.37 µs | 24.00 µs | 7.13× | 14% |
| `io.stringio_write.10k` | 719.74 µs | 2.05 ms | 2.85× | 35% |
| `io.bytesio_write.100` | 4.10 µs | 25.50 µs | 6.22× | 16% |
| `io.bytesio_write.10k` | 350.97 µs | 2.49 ms | 7.10× | 14% |
| `io.stringio_iter.100` | 11.81 µs | 35.87 µs | 3.04× | 33% |
| `io.stringio_iter.1k` | 110.93 µs | 348.81 µs | 3.14× | 32% |

### 4.25 JSON（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `json.dumps_ints.100` | 3.70 µs | 3.46 µs | 0.93× | 107% |
| `json.dumps_ints.10k` | 217.62 µs | 221.57 µs | 1.02× | 98% |
| `json.dumps_ints.100k` | 2.38 ms | 2.36 ms | 0.99× | 101% |
| `json.loads_ints.100` | 4.13 µs | 2.23 µs | 0.54× | 185% |
| `json.loads_ints.10k` | 363.76 µs | 164.22 µs | 0.45× | 222% |
| `json.loads_ints.100k` | 4.57 ms | 1.68 ms | 0.37× | 272% |
| `json.dumps_floats.10k` | 2.99 ms | 1.36 ms | 0.45× | 220% |
| `json.dumps_floats.100k` | 31.07 ms | 13.97 ms | 0.45× | 222% |
| `json.loads_floats.10k` | 1.82 ms | 263.02 µs | 0.14× | 690% |
| `json.loads_floats.100k` | 18.65 ms | 2.79 ms | 0.15× | 668% |
| `json.dumps_strs.100` | 3.52 µs | 6.09 µs | 1.73× | 58% |
| `json.dumps_strs.10k` | 181.11 µs | 448.66 µs | 2.48× | 40% |
| `json.loads_strs.100` | 3.33 µs | 3.73 µs | 1.12× | 89% |
| `json.loads_strs.10k` | 231.14 µs | 415.01 µs | 1.80× | 56% |
| `json.dumps_records.100` | 50.87 µs | 57.46 µs | 1.13× | 89% |
| `json.dumps_records.10k` | 5.43 ms | 6.02 ms | 1.11× | 90% |
| `json.loads_records.100` | 48.16 µs | 43.06 µs | 0.89× | 112% |
| `json.loads_records.10k` | 5.95 ms | 4.86 ms | 0.82× | 122% |
| `json.dumps_dict.100` | 5.85 µs | 6.36 µs | 1.09× | 92% |
| `json.dumps_dict.10k` | 414.28 µs | 572.54 µs | 1.38× | 72% |
| `json.dumps_dict.100k` | 5.55 ms | 5.92 ms | 1.07× | 94% |
| `json.loads_dict.100` | 10.18 µs | 7.21 µs | 0.71× | 141% |
| `json.loads_dict.10k` | 1.26 ms | 738.69 µs | 0.59× | 170% |
| `json.loads_dict.100k` | 21.81 ms | 8.84 ms | 0.41× | 247% |
| `json.dumps_cjk_text.1k` | 4.12 µs | 11.48 µs | 2.79× | 36% |
| `json.dumps_cjk_text.10k` | 34.15 µs | 98.21 µs | 2.88× | 35% |
| `json.loads_cjk_text.1k` | 9.42 µs | 3.10 µs | 0.33× | 304% |
| `json.loads_cjk_text.10k` | 186.93 µs | 26.95 µs | 0.14× | 694% |
| `json.dumps_ascii_text.1k` | 1.89 µs | 2.99 µs | 1.58× | 63% |
| `json.dumps_ascii_text.100k` | 122.52 µs | 178.16 µs | 1.45× | 69% |
| `json.loads_ascii_text.1k` | 1.28 µs | 806 ns | 0.63× | 159% |
| `json.loads_ascii_text.100k` | 57.52 µs | 36.62 µs | 0.64× | 157% |
| `json.dumps_indent_records.100` | 54.61 µs | 44.90 µs | 0.82× | 122% |
| `json.dumps_indent_records.10k` | 5.80 ms | 4.69 ms | 0.81× | 124% |
| `json.dumps_sortkeys_dict.10k` | 1.13 ms | 1.57 ms | 1.39× | 72% |
| `json.roundtrip_records.100` | 99.47 µs | 99.60 µs | 1.00× | 100% |
| `json.roundtrip_records.10k` | 11.25 ms | 11.78 ms | 1.05× | 96% |

### 4.26 序列化（37 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 95.65 µs | 80.14 µs | 0.84× | 119% |
| `ser.dumps_ints.100k` | 1.04 ms | 808.37 µs | 0.78× | 128% |
| `ser.loads_ints.10k` | 111.31 µs | 63.62 µs | 0.57× | 175% |
| `ser.loads_ints.100k` | 1.34 ms | 672.53 µs | 0.50× | 199% |
| `ser.dumps_floats.100k` | 1.60 ms | 575.74 µs | 0.36× | 278% |
| `ser.loads_floats.100k` | 2.24 ms | 544.46 µs | 0.24× | 412% |
| `ser.dumps_strs.10k` | 527.74 µs | 131.00 µs | 0.25× | 403% |
| `ser.loads_strs.10k` | 239.77 µs | 271.29 µs | 1.13× | 88% |
| `ser.dumps_dict.10k` | 614.48 µs | 220.37 µs | 0.36× | 279% |
| `ser.dumps_dict.100k` | 9.72 ms | 2.37 ms | 0.24× | 410% |
| `ser.loads_dict.10k` | 840.69 µs | 602.83 µs | 0.72× | 139% |
| `ser.loads_dict.100k` | 12.12 ms | 7.01 ms | 0.58× | 173% |
| `ser.dumps_bytes.65k` | 1.64 µs | 12.14 µs | 7.38× | 14% |
| `ser.dumps_bytes.1M` | 280.92 µs | 108.42 µs | 0.39× | 259% |
| `ser.loads_bytes.65k` | 1.56 µs | 10.38 µs | 6.67× | 15% |
| `ser.loads_bytes.1M` | 34.60 µs | 74.27 µs | 2.15× | 47% |
| `ser.dumps_records.1k` | 267.07 µs | 185.07 µs | 0.69× | 144% |
| `ser.dumps_records.10k` | 3.75 ms | 1.98 ms | 0.53× | 189% |
| `ser.loads_records.1k` | 264.87 µs | 419.80 µs | 1.58× | 63% |
| `ser.loads_records.10k` | 4.07 ms | 4.12 ms | 1.01× | 99% |
| `ser.dumps_tuple.100k` | 1.15 ms | 800.17 µs | 0.69× | 144% |
| `ser.loads_tuple.100k` | 1.85 ms | 797.65 µs | 0.43× | 232% |
| `ser.dumps_bigints.1k` | 33.23 µs | 35.32 µs | 1.06× | 94% |
| `ser.loads_bigints.1k` | 28.32 µs | 36.96 µs | 1.30× | 77% |
| `ser.dumps_smalllists.10k` | 692.54 µs | 494.00 µs | 0.71× | 140% |
| `ser.loads_smalllists.10k` | 1.11 ms | 810.37 µs | 0.73× | 137% |
| `ser.dumps_instances.1k` | 462.05 µs | 189.34 µs | 0.41× | 244% |
| `ser.dumps_instances.10k` | 6.17 ms | 1.91 ms | 0.31× | 323% |
| `ser.loads_instances.1k` | 159.55 µs | 523.81 µs | 3.28× | 30% |
| `ser.loads_instances.10k` | 2.46 ms | 5.21 ms | 2.12× | 47% |
| `ser.dumps_small` | 666 ns | 468 ns | 0.70× | 142% |
| `ser.loads_small` | 600 ns | 710 ns | 1.18× | 84% |
| `ser.dumps_deep200` | 5.85 µs | 3.85 µs | 0.66× | 152% |
| `ser.loads_deep200` | 10.70 µs | 8.32 µs | 0.78× | 129% |
| `ser.roundtrip_records.1k` | 540.79 µs | 603.69 µs | 1.12× | 90% |
| `ser.roundtrip_records.10k` | 8.44 ms | 6.22 ms | 0.74× | 136% |
| `ser.roundtrip_bytes.1M` | 312.44 µs | 224.13 µs | 0.72× | 139% |

### 4.27 文件IO（14 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `file.write_text.1k` | 257.48 µs | 356.92 µs | 1.39× | 72% |
| `file.write_text.10k` | 1.17 ms | 2.04 ms | 1.74× | 57% |
| `file.read_text.1k` | 98.03 µs | 146.71 µs | 1.50× | 67% |
| `file.read_text.10k` | 747.60 µs | 1.16 ms | 1.55× | 64% |
| `file.readlines.1k` | 149.62 µs | 155.03 µs | 1.04× | 97% |
| `file.readlines.10k` | 1.66 ms | 1.21 ms | 0.73× | 137% |
| `file.write_bin.1k` | 209.17 µs | 198.48 µs | 0.95× | 105% |
| `file.write_bin.10k` | 460.75 µs | 461.65 µs | 1.00× | 100% |
| `file.read_bin.1k` | 47.92 µs | 49.04 µs | 1.02× | 98% |
| `file.read_bin.10k` | 97.76 µs | 188.85 µs | 1.93× | 52% |
| `file.iter_lines.1k` | 142.98 µs | 160.82 µs | 1.12× | 89% |
| `file.iter_lines.10k` | 1.61 ms | 1.27 ms | 0.79× | 126% |
| `file.print_to_file.1k` | 697.63 µs | 713.49 µs | 1.02× | 98% |
| `file.print_to_file.10k` | 5.45 ms | 5.44 ms | 1.00× | 100% |

### 4.28 utf8字符串比较（25 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `utf8.index.100k` | 2.42 ms | 3.63 ms | 1.50× | 67% |
| `utf8.cjk_len.100k` | 2.71 ms | 2.25 ms | 0.83× | 120% |
| `utf8.cjk_index10k.10k` | 4.76 ms | 6.62 ms | 1.39× | 72% |
| `utf8.cjk_index_neg.10k` | 5.00 ms | 7.07 ms | 1.41× | 71% |
| `utf8.cjk_step.10k` | 70.12 µs | 238.90 µs | 3.41× | 29% |
| `utf8.cjk_reverse.10k` | 459.88 µs | 1.28 ms | 2.79× | 36% |
| `utf8.cjk_rfind.100k` | 1.13 ms | 2.07 ms | 1.83× | 55% |
| `utf8.cjk_in.10k` | 2.62 ms | 4.05 ms | 1.55× | 65% |
| `utf8.cjk_count.100k` | 2.26 ms | 2.95 ms | 1.31× | 76% |
| `utf8.cjk_replace.10k` | 81.11 µs | 1.01 ms | 12.5× | 8% |
| `utf8.cjk_split.100k` | 47.02 ms | 58.25 ms | 1.24× | 81% |
| `utf8.cjk_join.10k` | 10.59 ms | 5.85 ms | 0.55× | 181% |
| `utf8.cjk_upper.10k` | 26.75 ms | 190.82 ms | 7.13× | 14% |
| `utf8.cjk_lower.10k` | 23.70 ms | 185.37 ms | 7.82× | 13% |
| `utf8.cjk_startswith.100k` | 2.35 ms | 4.34 ms | 1.85× | 54% |
| `utf8.cjk_iter_ord.10k` | 24.20 ms | 55.71 ms | 2.30× | 43% |
| `utf8.cjk_cmp.10k` | 4.13 ms | 8.70 ms | 2.11× | 47% |
| `utf8.cjk_hash.100k` | 3.57 ms | 3.63 ms | 1.02× | 98% |
| `utf8.cjk_index.100k` | 3.98 ms | 6.65 ms | 1.67× | 60% |
| `utf8.cjk_slice.1k` | 114 ns | 453 ns | 3.98× | 25% |
| `utf8.cjk_slice.10k` | 406 ns | 4.64 µs | 11.4× | 9% |
| `utf8.cjk_iter.10k` | 192.14 µs | 524.88 µs | 2.73× | 37% |
| `utf8.cjk_iter.100k` | 1.88 ms | 5.61 ms | 2.98× | 34% |
| `utf8.cjk_find.10k` | 342 ns | 282 ns | 0.83× | 121% |
| `utf8.cjk_find.100k` | 341 ns | 281 ns | 0.82× | 121% |

## 5. 线程（PyLua 纵向比较）

线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：`D:\RSocket\PyOnLua\build/tmp/compare_2026-12-24_simd.json`。

| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |
|---|---:|---:|---:|
| `thread.spawn_join.1` | 2.11 ms | 2.09 ms | 0.99× |
| `thread.spawn_join.10` | 5.09 ms | 5.10 ms | 1.00× |
| `thread.spawn_join.100` | 63.99 ms | 62.62 ms | 0.98× |
| `thread.spawn_join_seq.1` | 2.12 ms | 2.17 ms | 1.03× |
| `thread.spawn_join_seq.10` | 21.18 ms | 20.69 ms | 0.98× |
| `thread.spawn_join_seq.100` | 210.05 ms | 210.43 ms | 1.00× |
| `thread.spawn_join_args.1` | 2.12 ms | 2.08 ms | 0.98× |
| `thread.spawn_join_args.10` | 5.11 ms | 5.19 ms | 1.02× |
| `thread.spawn_join_args.100` | 64.96 ms | 61.48 ms | 0.95× |
| `thread.cpu_parallel.1` | 2.62 ms | 2.63 ms | 1.00× |
| `thread.cpu_parallel.2` | 3.36 ms | 3.31 ms | 0.99× |
| `thread.cpu_parallel.4` | 4.39 ms | 4.33 ms | 0.99× |
| `thread.cpu_parallel.8` | 5.81 ms | 5.63 ms | 0.97× |
| `thread.cpu_pool.1` | 628.90 µs | 625.91 µs | 1.00× |
| `thread.cpu_pool.2` | 840.23 µs | 828.36 µs | 0.99× |
| `thread.cpu_pool.4` | 1.23 ms | 1.19 ms | 0.97× |
| `thread.cpu_pool.8` | 1.44 ms | 1.39 ms | 0.97× |
| `thread.channel_copy.int.1000msgs` | 829.49 µs | 830.36 µs | 1.00× |
| `thread.channel_copy.str1k.100msgs` | 174.71 µs | 174.33 µs | 1.00× |
| `thread.channel_copy.bytes64k.20msgs` | 402.71 µs | 364.80 µs | 0.91× |
| `thread.channel_copy.list10k.20msgs` | 2.36 ms | 2.42 ms | 1.03× |
| `thread.channel_copy.dict10k.20msgs` | 14.85 ms | 14.17 ms | 0.95× |
| `thread.channel_copy.recs1k.10msgs` | 5.77 ms | 5.66 ms | 0.98× |
| `thread.sharedq_enq.1k.1000msgs` | 79.81 µs | 81.48 µs | 1.02× |
| `thread.sharedq_deq.1k.1000msgs` | 113.35 µs | 118.17 µs | 1.04× |
| `thread.sharedq_bytes.1k.1000msgs` | 538.38 µs | 517.85 µs | 0.96× |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 521.53 µs | 516.18 µs | 0.99× |
| `thread.sharedq_enq.65k.20msgs` | 72.71 µs | 61.71 µs | 0.85× |
| `thread.sharedq_deq.65k.20msgs` | 110.27 µs | 107.92 µs | 0.98× |
| `thread.sharedq_bytes.65k.20msgs` | 412.87 µs | 385.60 µs | 0.93× |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 404.78 µs | 370.71 µs | 0.92× |
| `thread.sharedq_enq.1M.5msgs` | 538.03 µs | 442.27 µs | 0.82× |
| `thread.sharedq_deq.1M.5msgs` | 312.94 µs | 220.96 µs | 0.71× |
| `thread.sharedq_bytes.1M.5msgs` | 1.74 ms | 1.27 ms | 0.73× |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.43 ms | 1.03 ms | 0.72× |
| `thread.result_copy.bytes64k` | 2.23 ms | 2.15 ms | 0.97× |
| `thread.result_copy.list10k` | 2.49 ms | 2.43 ms | 0.98× |
| `thread.result_copy.recs1k` | 3.44 ms | 3.46 ms | 1.01× |
| `thread.shared_array_write.1` | 3.60 ms | 3.44 ms | 0.95× |
| `thread.shared_array_write.4` | 1.76 ms | 1.77 ms | 1.01× |
| `thread.shared_array_read.1` | 3.08 ms | 3.09 ms | 1.00× |
| `thread.shared_array_read.4` | 1.56 ms | 1.54 ms | 0.99× |
| `thread.pingpong.100` | 2.31 ms | 2.30 ms | 1.00× |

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

## 8. 结论（人工撰写）

### 8.1 本轮测量口径与上次对照说明

本轮只重新运行了 **PyLua 侧** 全量套件（2 轮 × 每用例 3 次取最小，单轮目标 40 ms，`build/tmp/compare_2026-12-25_pylua_only.json`）；**CPython 侧计时沿用上次 2026-12-24 22:35 的 `build/tmp/compare_2026-12-24_simd.json`**（同一台机器、同一 CPython 3.15.2 / GIL / JIT 关闭）。当前套件在第 453bc703 / cde82e2e 后发生变化：800 → 850 个用例（新增 84 个标准库模块用例；移除 34 个旧用例，主要是 `sidestr.*` 重复项、`thread.queue_ref.*`、`utf8.cvt_*`），与上次可映射同名的用例为 766 个（其中 723 个参与 CPython 横向比较，43 个线程用例只做 PyLua 纵向比较）。§3/§4 的 766 个用例即按上述 CPython 基线生成；新增 84 个标准库用例已测 PyLua 但无上次 CPython 结果，未纳入汇总（结果见 `compare_2026-12-25_pylua_only.json`；其中 `email.parseaddr.100k` 在 PyLua 侧 bench_suite 报 `ZeroDivisionError`，为新增用例自身异常，未进入 §3/§4）。

### 8.2 总览对照（同一 723 个可比用例）

| 指标 | 上次（2026-12-24 SIMD 轮，同 723 用例） | 本次（2026-12-25） | 变化 |
|---|---:|---:|---:|
| 几何平均耗时比（PyOnLua / CPython） | 1.32× | **1.23×** | −6.9% |
| 中位耗时比 | 1.45× | **1.35×** | −7.0% |
| PyLua 更快（<1×） | 224 | **241** | +17 |
| 持平（1–1.5×） | 153 | **171** | +18 |
| 慢（1.5–10×） | 340 | **306** | −34 |
| 很慢（≥10×） | 6 | **5** | −1 |

耗时比分布（同 723 用例）：

| 区间 | 上次 | 本次 |
|---|---:|---:|
| < 0.5× | 84 | 94 |
| 0.5–1× | 140 | 147 |
| 1–2× | 256 | 268 |
| 2–5× | 207 | 181 |
| 5–10× | 30 | 28 |
| 10–50× | 6 | 5 |
| ≥ 50× | 0 | 0 |

只看 PyLua 自身耗时（766 个同名可映射用例，含线程）：本次相对上次的几何平均提速 **×1.073**（排除 CJK/utf8 组为 **×1.062**）；766 个中 126 个提速 >5%、33 个回退 >5%（最大回退为小规模 `set.difference.1` ×0.77，属固定开销/波动）。43 个线程用例的 PyLua 自身几何平均提速 **×1.047**。

### 8.3 分组变化（上次 → 本次，723 可比用例中的分组几何平均耗时比）

| 分组 | 上次 | 本次 | PyLua 自身提速 |
|---|---:|---:|---:|
| set | 1.94× | **1.22×** | ×1.60 |
| bytes | 1.32× | **1.06×** | ×1.25 |
| 字符串 | 1.64× | **1.43×** | ×1.15 |
| 数值 | 0.77× | **0.68×** | ×1.13 |
| utf8字符串比较（现统一开侧表） | 3.06× | **2.13×** | ×1.44* |
| 多线程（仅 PyLua） | — | — | ×1.047 |
| list / tuple / dict / 类与对象 / 迭代器 / 正则 / 文件IO / JSON / 序列化 | 基本持平 | 基本持平 | 变化 ≤ ±3% |

\* `utf8字符串比较` 的变化主要来自基准约定调整：所有 CJK 比较现在计时前先调用 `_enable_side_table()`（手动 opt-in，不自动建表），因此 `utf8.cjk_step` 等从“无侧表”基线变为“有侧表”；按同口径（旧 `sidestr.*` 对本次 `utf8.cjk_*`）比较，见 §8.4。

### 8.4 本次优化效果（PyLua 自身耗时，同用例名；括号为耗时比）

| 优化项 | 代表用例 | 上次 → 本次 | PyLua 提速 | 耗时比变化 |
|---|---|---:|---:|---:|
| strfind Clang 分支回归修复 | `str.count.100k` | 45.5 µs → 12.0 µs | ×3.78 | 0.96× → 0.25× |
| 同上 | `str.count.10k` | 4.71 µs → 1.43 µs | ×3.30 | 0.98× → 0.30× |
| 同上 + 侧表 CJK | `utf8.cjk_count.100k` | 14.1 ms → 2.95 ms | ×4.78 | 6.25× → 1.31× |
| 同上 | `utf8.cjk_rfind.100k` | 6.80 ms → 2.07 ms | ×3.29 | 6.01× → 1.83× |
| 同上 | `utf8.cjk_replace.10k` | 2.15 ms → 1.01 ms | ×2.12 | 26.5× → 12.5× |
| 数值快速路径 | `int.to_str.10k` | 1.34 ms → 819 µs | ×1.64 | 2.57× → 1.57× |
| 同上 | `float.fmt_f.10k` | 3.96 ms → 1.51 ms | ×2.62 | 3.45× → 1.32× |
| 同上 | `float.fmt_3f.10k` | 3.15 ms → 2.05 ms | ×1.53 | 2.28× → 1.49× |
| 同上 | `float.from_str.10k` | 1.99 ms → 990 µs | ×2.01 | 2.00× → 1.00× |
| 同上 | `str.fmt_pct.10k` | 5.40 ms → 2.58 ms | ×2.09 | 2.58× → 1.23× |
| set 快速路径 | `set.list.10k` | 624 µs → 79.8 µs | ×7.82 | 2.85× → 0.36× |
| 同上 | `set.union.10k` | 7.85 ms → 2.77 ms | ×2.83 | 1.92× → 0.68× |
| 同上 | `set.intersection.10k` | 3.79 ms → 1.78 ms | ×2.13 | 1.44× → 0.68× |
| 同上 | `set.difference.10k` | 3.71 ms → 1.83 ms | ×2.03 | 1.56× → 0.77× |
| 同上 | `set.dedupe.10k` | 3.88 ms → 1.60 ms | ×2.42 | 2.35× → 0.97× |
| 同上 | `set.from_list.10k` | 414 µs → 183 µs | ×2.26 | 1.15× → 0.51× |
| 同上 | `set.discard_half.10k` | 6.54 ms → 3.43 ms | ×1.91 | 2.08× → 1.09× |
| bytes.sum / ASCII 快路径 | `bytes.sum.100k` | 566 µs → 11.2 µs | ×50.3 | 2.47× → 0.05× |
| 同上 | `str.splitlines.10k` | 2.55 ms → 1.09 ms | ×2.34 | 3.14× → 1.34× |
| 同上 | `str.replace.100k` | 92.1 µs → 43.8 µs | ×2.10 | 2.38× → 1.13× |
| 同上 | `str.splitlines.100` | 22.2 µs → 7.93 µs | ×2.80 | 3.63× → 1.29× |

CJK 同口径（旧 `sidestr.*` 对本次 `utf8.cjk_*`，两者均已开侧表）：`cjk_count` ×4.77、`cjk_rfind` ×3.31、`cjk_replace` ×2.10，其余 CJK 项在 ±15% 内（`cjk_len/index/step/reverse/in/split/join/upper/lower/iter/...` 基本持平）；说明本轮 CJK 收益来自 count/rfind/replace 的 strfind 修复，不涉及自动侧表。

**仍待解决/未变**：`str/bytes.repeat`、`str/bytes.slice.10k`、`str.encode_ascii/decode_ascii.100k` 仍约 5–9×（大对象老年代 `alloc_large_page` + 分配/GC/页管理）；`set.build`/`set.literal5`/`set.union.1` 等小规模 set 仍 1.5–3×（对象分配与方法调用固定开销）；`tuple.build.10k` 约 2.6×（80 KB 大元组分配）；`hashlib` 4.0×、`datetime` 2.1×、`decimal` 2.9×、`heapq/bisect` 2.29×、`迭代器与生成器` 2.02×、`类与对象` 2.07× 未见变化。

### 8.5 局限

- CPython 结果来自 2026-12-24 22:35 的测量（同一机器）；本轮 PyLua 侧为 2026-12-25 的新测量，进程/系统状态可能带来小幅差异；10% 以内变化不宜过度解读。
- 当前套件与上次报告用例集不同（新增 84 个标准库模块用例，移除 34 个），总体指标仅在同一 723 个可比用例上对比；新增 84 项的 PyLua 原始耗时在 `build/tmp/compare_2026-12-25_pylua_only.json`，尚无 CPython 对照。
- `email.parseaddr.100k`（新增用例）在 PyLua 侧 bench_suite 报 `ZeroDivisionError`，未计入统计；其余 849/850 个 PyLua 用例正常产出结果。
- `utf8字符串比较` 分组因 CJK 比较统一先开启侧表，与旧 `utf8.*`（未开侧表）数值不可直接比较；同口径请参考旧 `sidestr.*` 与 §8.4 说明。

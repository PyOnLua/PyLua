# PyOnLua 与 CPython 3.15.2 性能对比报告（2026-12-24）

> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。

## 1. 环境

| 项 | 值 |
|---|---|
| 机器 | 12th Gen Intel(R) Core(TM) i5-12500，12 逻辑核 |
| 操作系统 | Windows 10.0.26300 |
| CPython | 3.15.2（GIL 版=True；JIT 可用=True、启用=False；解释器=`C:\Python\Python315\python.exe`） |
| PyLua | 0.14.0（VM 25 / ABI 12）；构建档位 release（-O2，mimalloc 默认开）；`build/pylua.exe` |
| 计时 | `time.monotonic`；每用例两侧各起独立进程；进程内校准到约 50 ms 一轮、每轮计 3 次取最小；两侧交错共 2 轮，再取最小 |
| 用例数 | 170（两侧都有有效结果的 170 个） |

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
| 可比较用例 | 170 |
| 几何平均耗时比（PyOnLua / CPython） | **1.04×**（相对速度 96%） |
| 中位耗时比 | 1.26× |
| PyLua 更快（<1×） | 61 |
| 持平（1–1.5×） | 54 |
| 慢（1.5–10×） | 55 |
| 很慢（≥10×） | 0 |
| PyLua 最快项 / 最慢项 | 见下 |

耗时比分布：

| 区间 | 用例数 |
|---|---:|
| < 0.5× | 24 |
| 0.5–1× | 37 |
| 1–2× | 83 |
| 2–5× | 26 |
| 5–10× | 0 |
| 10–50× | 0 |
| ≥ 50× | 0 |

### 3.1 按分组汇总

| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| list | 99 | 0.83× | 1.04× | 47 | 52 | 0 | 0 |
| dict | 71 | 1.43× | 1.37× | 14 | 57 | 0 | 0 |

### 3.2 PyLua 相对最快的 10 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `list.iter.100k` | 1.72 ms | 176.27 µs | 0.10× |
| `list.index_method.10k` | 514.42 µs | 71.83 µs | 0.14× |
| `list.from_range.100k` | 1.03 ms | 145.27 µs | 0.14× |
| `list.from_range.10k` | 83.28 µs | 11.86 µs | 0.14× |
| `list.in_last.10k` | 519.70 µs | 74.15 µs | 0.14× |
| `list.in_miss.10k` | 492.61 µs | 71.04 µs | 0.14× |
| `list.count.10k` | 449.89 µs | 69.89 µs | 0.16× |
| `list.iter.10k` | 120.39 µs | 19.16 µs | 0.16× |
| `list.count.100` | 518.79 µs | 112.22 µs | 0.22× |
| `list.in_last.100` | 522.11 µs | 118.98 µs | 0.23× |

### 3.3 PyLua 相对最慢的 15 项

| 用例 | CPython | PyLua | 耗时比 |
|---|---:|---:|---:|
| `dict.update.10k` | 216.62 µs | 1.06 ms | 4.91× |
| `dict.copy.10k` | 26.53 µs | 120.84 µs | 4.55× |
| `dict.build_str.1` | 46 ns | 188 ns | 4.08× |
| `list.slice_step.100` | 73 ns | 247 ns | 3.40× |
| `list.sort_key_itemgetter.100` | 3.84 µs | 12.76 µs | 3.32× |
| `dict.copy.100` | 262 ns | 732 ns | 2.79× |
| `dict.iter_items.10k` | 180.45 µs | 501.38 µs | 2.78× |
| `dict.update.100` | 252.27 µs | 648.86 µs | 2.57× |
| `list.sort_presorted.100` | 477 ns | 1.17 µs | 2.46× |
| `dict.del_add.100` | 4.39 µs | 10.72 µs | 2.44× |
| `list.del0.1` | 89 ns | 215 ns | 2.41× |
| `dict.build_int.1` | 76 ns | 183 ns | 2.40× |
| `dict.copy.1` | 55 ns | 132 ns | 2.39× |
| `dict.iter_items.100` | 1.96 µs | 4.67 µs | 2.38× |
| `list.pop0.1` | 52 ns | 123 ns | 2.34× |

## 4. 分类明细

“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。多线程用例见 §5。

### 4.1 list（99 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `list.literal10.100k` | 12.91 ms | 12.35 ms | 0.96× | 105% |
| `list.from_range.1` | 85 ns | 114 ns | 1.35× | 74% |
| `list.from_range.100` | 290 ns | 300 ns | 1.04× | 96% |
| `list.from_range.10k` | 83.28 µs | 11.86 µs | 0.14× | 702% |
| `list.from_range.100k` | 1.03 ms | 145.27 µs | 0.14× | 706% |
| `list.append.1` | 91 ns | 149 ns | 1.64× | 61% |
| `list.append.100` | 1.60 µs | 2.38 µs | 1.48× | 67% |
| `list.append.10k` | 182.06 µs | 212.02 µs | 1.16× | 86% |
| `list.append.100k` | 2.31 ms | 2.33 ms | 1.01× | 99% |
| `list.compr.1` | 83 ns | 121 ns | 1.46× | 68% |
| `list.compr.100` | 1.63 µs | 2.05 µs | 1.26× | 80% |
| `list.compr.10k` | 253.78 µs | 185.60 µs | 0.73× | 137% |
| `list.compr.100k` | 2.79 ms | 2.12 ms | 0.76× | 132% |
| `list.compr_cond.100` | 2.66 µs | 3.13 µs | 1.17× | 85% |
| `list.compr_cond.10k` | 381.69 µs | 277.58 µs | 0.73× | 138% |
| `list.extend.100` | 154 ns | 225 ns | 1.46× | 68% |
| `list.extend.10k` | 13.93 µs | 10.09 µs | 0.72× | 138% |
| `list.extend.100k` | 476.49 µs | 145.80 µs | 0.31× | 327% |
| `list.iter.100` | 1.15 µs | 275 ns | 0.24× | 419% |
| `list.iter.10k` | 120.39 µs | 19.16 µs | 0.16× | 628% |
| `list.iter.100k` | 1.72 ms | 176.27 µs | 0.10× | 975% |
| `list.sum.100` | 327 ns | 582 ns | 1.78× | 56% |
| `list.sum.10k` | 23.36 µs | 45.22 µs | 1.94× | 52% |
| `list.sum.100k` | 276.87 µs | 419.23 µs | 1.51× | 66% |
| `list.index.100` | 2.80 ms | 2.46 ms | 0.88× | 114% |
| `list.index.10k` | 3.48 ms | 2.49 ms | 0.71× | 140% |
| `list.slice_copy.100` | 135 ns | 238 ns | 1.77× | 57% |
| `list.slice_copy.10k` | 12.97 µs | 9.02 µs | 0.70× | 144% |
| `list.slice_copy.100k` | 256.20 µs | 146.81 µs | 0.57× | 175% |
| `list.slice_step.100` | 73 ns | 247 ns | 3.40× | 29% |
| `list.slice_step.10k` | 9.54 µs | 6.85 µs | 0.72× | 139% |
| `list.slice_step.100k` | 293.09 µs | 82.84 µs | 0.28× | 354% |
| `list.stack.100k` | 3.96 ms | 3.91 ms | 0.99× | 101% |
| `list.insert0.1` | 99 ns | 164 ns | 1.65× | 61% |
| `list.insert0.100` | 3.74 µs | 3.90 µs | 1.04× | 96% |
| `list.insert0.1k` | 117.56 µs | 64.11 µs | 0.55× | 183% |
| `list.pop0.1` | 52 ns | 123 ns | 2.34× | 43% |
| `list.pop0.100` | 3.17 µs | 4.21 µs | 1.33× | 75% |
| `list.pop0.1k` | 50.78 µs | 74.34 µs | 1.46× | 68% |
| `list.del0.1` | 89 ns | 215 ns | 2.41× | 41% |
| `list.del0.100` | 3.22 µs | 3.83 µs | 1.19× | 84% |
| `list.del0.1k` | 151.95 µs | 68.14 µs | 0.45× | 223% |
| `list.in_last.1` | 2.48 ms | 3.18 ms | 1.28× | 78% |
| `list.in_last.100` | 522.11 µs | 118.98 µs | 0.23× | 439% |
| `list.in_last.10k` | 519.70 µs | 74.15 µs | 0.14× | 701% |
| `list.in_miss.1` | 2.60 ms | 3.58 ms | 1.38× | 73% |
| `list.in_miss.100` | 500.31 µs | 115.96 µs | 0.23× | 431% |
| `list.in_miss.10k` | 492.61 µs | 71.04 µs | 0.14× | 693% |
| `list.index_method.100` | 478.36 µs | 118.24 µs | 0.25× | 405% |
| `list.index_method.10k` | 514.42 µs | 71.83 µs | 0.14× | 716% |
| `list.count.100` | 518.79 µs | 112.22 µs | 0.22× | 462% |
| `list.count.10k` | 449.89 µs | 69.89 µs | 0.16× | 644% |
| `list.reverse_slice.100` | 164 ns | 342 ns | 2.08× | 48% |
| `list.reverse_slice.10k` | 14.28 µs | 15.46 µs | 1.08× | 92% |
| `list.reverse_slice.100k` | 275.00 µs | 147.45 µs | 0.54× | 187% |
| `list.reverse.100` | 176 ns | 277 ns | 1.57× | 64% |
| `list.reverse.10k` | 17.75 µs | 11.39 µs | 0.64× | 156% |
| `list.reverse.100k` | 491.73 µs | 183.90 µs | 0.37× | 267% |
| `list.sort_int.1` | 82 ns | 165 ns | 2.01× | 50% |
| `list.sort_int.100` | 2.70 µs | 2.82 µs | 1.04× | 96% |
| `list.sort_int.10k` | 936.72 µs | 685.68 µs | 0.73× | 137% |
| `list.sort_float.100` | 2.51 µs | 2.05 µs | 0.82× | 122% |
| `list.sort_float.10k` | 777.39 µs | 618.76 µs | 0.80× | 126% |
| `list.sort_str.100` | 4.48 µs | 3.59 µs | 0.80× | 125% |
| `list.sort_str.1k` | 74.98 µs | 69.08 µs | 0.92× | 109% |
| `list.sort_presorted.100` | 477 ns | 1.17 µs | 2.46× | 41% |
| `list.sort_presorted.10k` | 34.52 µs | 68.44 µs | 1.98× | 50% |
| `list.sort_revsorted.100` | 516 ns | 1.09 µs | 2.11× | 47% |
| `list.sort_revsorted.10k` | 42.50 µs | 72.65 µs | 1.71× | 59% |
| `list.sort_key_lambda.100` | 5.79 µs | 6.45 µs | 1.11× | 90% |
| `list.sort_key_lambda.1k` | 79.93 µs | 60.59 µs | 0.76× | 132% |
| `list.sort_key_tuple.100` | 5.07 µs | 6.93 µs | 1.37× | 73% |
| `list.sort_key_tuple.1k` | 69.23 µs | 65.49 µs | 0.95× | 106% |
| `list.sort_key_itemgetter.100` | 3.84 µs | 12.76 µs | 3.32× | 30% |
| `list.sort_key_itemgetter.1k` | 56.14 µs | 122.92 µs | 2.19× | 46% |
| `list.sort_inplace.100` | 2.95 µs | 1.85 µs | 0.63× | 160% |
| `list.sort_inplace.10k` | 855.17 µs | 693.97 µs | 0.81× | 123% |
| `list.min_max.100` | 1.00 ms | 343.58 µs | 0.34× | 291% |
| `list.min_max.10k` | 852.45 µs | 276.29 µs | 0.32× | 309% |
| `list.min_max.100k` | 1.03 ms | 264.76 µs | 0.26× | 388% |
| `list.map_lambda.100` | 3.26 µs | 5.51 µs | 1.69× | 59% |
| `list.map_lambda.10k` | 340.46 µs | 483.34 µs | 1.42× | 70% |
| `list.compr_call.100` | 2.86 µs | 3.68 µs | 1.29× | 78% |
| `list.compr_call.10k` | 315.09 µs | 326.05 µs | 1.03× | 97% |
| `list.filter.100` | 1.19 µs | 1.57 µs | 1.32× | 76% |
| `list.filter.10k` | 127.81 µs | 133.14 µs | 1.04× | 96% |
| `list.filter.100k` | 1.35 ms | 1.45 ms | 1.08× | 93% |
| `list.zip.100` | 1.83 µs | 2.50 µs | 1.37× | 73% |
| `list.zip.10k` | 374.20 µs | 600.50 µs | 1.60× | 62% |
| `list.enumerate.100` | 1.33 µs | 2.10 µs | 1.57× | 64% |
| `list.enumerate.10k` | 282.15 µs | 554.89 µs | 1.97× | 51% |
| `list.copy.100` | 162 ns | 146 ns | 0.90× | 111% |
| `list.copy.10k` | 13.13 µs | 4.65 µs | 0.35× | 282% |
| `list.copy.100k` | 286.85 µs | 107.69 µs | 0.38× | 266% |
| `list.mul.100` | 146 ns | 226 ns | 1.54× | 65% |
| `list.mul.10k` | 4.99 µs | 4.30 µs | 0.86× | 116% |
| `list.mul.100k` | 51.49 µs | 65.39 µs | 1.27× | 79% |
| `list.unpack10.100k` | 2.95 ms | 3.69 ms | 1.25× | 80% |
| `list.starargs10.100k` | 10.08 ms | 18.26 ms | 1.81× | 55% |

### 4.2 dict（71 项）

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |
|---|---:|---:|---:|---:|
| `dict.literal5.100k` | 10.30 ms | 15.54 ms | 1.51× | 66% |
| `dict.build_int.1` | 76 ns | 183 ns | 2.40× | 42% |
| `dict.build_int.100` | 1.99 µs | 4.19 µs | 2.10× | 48% |
| `dict.build_int.10k` | 231.45 µs | 490.30 µs | 2.12× | 47% |
| `dict.build_int.100k` | 5.53 ms | 5.30 ms | 0.96× | 104% |
| `dict.build_str.1` | 46 ns | 188 ns | 4.08× | 25% |
| `dict.build_str.100` | 2.18 µs | 4.10 µs | 1.88× | 53% |
| `dict.build_str.10k` | 382.47 µs | 501.58 µs | 1.31× | 76% |
| `dict.build_str.100k` | 6.89 ms | 6.31 ms | 0.92× | 109% |
| `dict.get_int.1` | 2.97 ms | 3.16 ms | 1.06× | 94% |
| `dict.get_int.100` | 3.05 ms | 3.94 ms | 1.29× | 77% |
| `dict.get_int.10k` | 3.54 ms | 3.69 ms | 1.04× | 96% |
| `dict.get_str.1` | 3.13 ms | 2.52 ms | 0.81× | 124% |
| `dict.get_str.100` | 3.63 ms | 3.54 ms | 0.98× | 103% |
| `dict.get_str.10k` | 4.46 ms | 4.29 ms | 0.96× | 104% |
| `dict.in_miss.1` | 2.97 ms | 4.06 ms | 1.37× | 73% |
| `dict.in_miss.100` | 3.67 ms | 5.10 ms | 1.39× | 72% |
| `dict.in_miss.10k` | 5.14 ms | 5.23 ms | 1.02× | 98% |
| `dict.get_default.1` | 3.79 ms | 6.09 ms | 1.61× | 62% |
| `dict.get_default.100` | 4.16 ms | 6.32 ms | 1.52× | 66% |
| `dict.get_default.10k` | 5.85 ms | 6.76 ms | 1.16× | 86% |
| `dict.set_overwrite.1` | 3.19 ms | 2.87 ms | 0.90× | 111% |
| `dict.set_overwrite.100` | 28.10 µs | 30.42 µs | 1.08× | 92% |
| `dict.set_overwrite.10k` | 396 ns | 500 ns | 1.26× | 79% |
| `dict.del_add.1` | 190 ns | 407 ns | 2.15× | 47% |
| `dict.del_add.100` | 4.39 µs | 10.72 µs | 2.44× | 41% |
| `dict.del_add.10k` | 840.83 µs | 1.10 ms | 1.31× | 76% |
| `dict.iter_keys.1` | 41 ns | 66 ns | 1.61× | 62% |
| `dict.iter_keys.100` | 1.13 µs | 1.48 µs | 1.30× | 77% |
| `dict.iter_keys.10k` | 131.82 µs | 153.46 µs | 1.16× | 86% |
| `dict.iter_keys.100k` | 1.39 ms | 1.44 ms | 1.04× | 96% |
| `dict.iter_values.100` | 1.36 µs | 1.60 µs | 1.17× | 85% |
| `dict.iter_values.10k` | 149.92 µs | 150.74 µs | 1.01× | 99% |
| `dict.iter_values.100k` | 1.85 ms | 1.52 ms | 0.82× | 121% |
| `dict.iter_items.100` | 1.96 µs | 4.67 µs | 2.38× | 42% |
| `dict.iter_items.10k` | 180.45 µs | 501.38 µs | 2.78× | 36% |
| `dict.iter_items.100k` | 2.37 ms | 4.55 ms | 1.92× | 52% |
| `dict.items_list.1` | 8.55 ms | 14.61 ms | 1.71× | 59% |
| `dict.items_list.100` | 1.25 ms | 2.09 ms | 1.68× | 60% |
| `dict.items_list.10k` | 2.00 ms | 3.41 ms | 1.70× | 59% |
| `dict.keys_list.1` | 8.39 ms | 13.26 ms | 1.58× | 63% |
| `dict.keys_list.100` | 309.79 µs | 391.14 µs | 1.26× | 79% |
| `dict.keys_list.10k` | 222.93 µs | 291.85 µs | 1.31× | 76% |
| `dict.compr.1` | 85 ns | 160 ns | 1.88× | 53% |
| `dict.compr.100` | 2.49 µs | 3.39 µs | 1.36× | 73% |
| `dict.compr.10k` | 428.09 µs | 380.35 µs | 0.89× | 113% |
| `dict.zip.1` | 16.41 ms | 22.06 ms | 1.34× | 74% |
| `dict.zip.100` | 2.27 ms | 1.63 ms | 0.72× | 139% |
| `dict.zip.10k` | 3.92 ms | 2.15 ms | 0.55× | 182% |
| `dict.fromkeys.1` | 11.31 ms | 18.18 ms | 1.61× | 62% |
| `dict.fromkeys.100` | 2.04 ms | 909.61 µs | 0.45× | 224% |
| `dict.fromkeys.10k` | 3.60 ms | 1.34 ms | 0.37× | 268% |
| `dict.copy.1` | 55 ns | 132 ns | 2.39× | 42% |
| `dict.copy.100` | 262 ns | 732 ns | 2.79× | 36% |
| `dict.copy.10k` | 26.53 µs | 120.84 µs | 4.55× | 22% |
| `dict.copy.100k` | 1.29 ms | 1.50 ms | 1.16× | 86% |
| `dict.update.1` | 6.58 ms | 14.02 ms | 2.13× | 47% |
| `dict.update.100` | 252.27 µs | 648.86 µs | 2.57× | 39% |
| `dict.update.10k` | 216.62 µs | 1.06 ms | 4.91× | 20% |
| `dict.merge_bar.1` | 6.35 ms | 11.85 ms | 1.86× | 54% |
| `dict.merge_bar.100` | 1.77 ms | 2.22 ms | 1.25× | 80% |
| `dict.merge_bar.10k` | 4.11 ms | 3.28 ms | 0.80× | 125% |
| `dict.setdefault.100` | 4.56 µs | 10.22 µs | 2.24× | 45% |
| `dict.setdefault.1k` | 40.71 µs | 85.76 µs | 2.11× | 47% |
| `dict.pop.1` | 8.47 ms | 18.12 ms | 2.14× | 47% |
| `dict.pop.100` | 3.20 ms | 4.62 ms | 1.44× | 69% |
| `dict.pop.10k` | 3.78 ms | 5.53 ms | 1.46× | 68% |
| `dict.nested_access.100k` | 3.94 ms | 3.38 ms | 0.86× | 117% |
| `dict.wordcount.100` | 3.79 µs | 6.55 µs | 1.73× | 58% |
| `dict.wordcount.10k` | 355.08 µs | 519.89 µs | 1.46× | 68% |
| `dict.len.100k` | 1.82 ms | 2.29 ms | 1.26× | 79% |

## 5. 线程与序列化

线程用例里 `channel_copy`（拷贝语义，两侧对齐）与 `queue_ref`（CPython 传引用，不拷贝）成对出现；读法是：PyOnLua 线程间传对象必须付 `channel_copy` 的代价，而 CPython 多线程共享内存、原生只需要 `queue_ref` 的代价。`sharedq_*` 一组里 CPython 侧只是移动引用（不拷贝），PyOnLua 侧是真实的入队 / 出队拷贝，比值反映的是“拷贝 vs 不拷贝”加等待策略的差距，不是拷贝本身的快慢。

| 用例 | CPython 每次 | PyLua 每次 | 耗时比 |
|---|---:|---:|---:|

仅 CPython 可测（PyOnLua 无对应语义）：

| 用例 | CPython 每次 | 说明 |
|---|---:|---|

## 6. 校验和不一致 / 未通过 / 不支持的用例（0）

| 用例 | 状态 | 说明 |
|---|---|---|

## 7. 复现

```bat
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --rounds 2 --reps 3 --target 0.04   :: 全量测量（170 个用例，约 20 分钟），出报告
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --smoke                                :: 冒烟：快速跑一遍，只报失败
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --filter str --rounds 1 --no-report     :: 只跑一部分
C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --from-json build\tmp\compare_2026-12-21.json   :: 不重测，用已落盘的结果 JSON 重建 §1–§7（JSON 默认落在 build/tmp，未入库）
build\pylua.exe benchmarks\vs_cpython\bench_suite.py list.append.10k                                          :: 单独跑一个用例
```

套件在 `benchmarks/vs_cpython/`：`bench_cases_core.py`（内置类型与语言特性）、`bench_cases_lib.py`（标准库 / 序列化 / 文件 IO / 线程）定义用例，`bench_kit.py`（注册、数据、运行时适配）、`bench_workers.py`（线程 worker）、`bench_suite.py`（两侧通用的计时 harness）、`run_compare.py`（编排与报告）。同一份源码在两个运行时上运行，差异只在适配层。

## 8. 结论（人工撰写）

本次仅针对容器主线测量：`run_compare.py --filter dict.,list.` 共测 198 项（含名称含 `list.`/`dict.` 的其他分组侧项），报告按类别收敛为 **list 99 项 + dict 71 项 = 170 项**，校验和全部一致，无不可比或失败项。测量基线为提交 `811b998e`（release `-O2`，VM 25 / ABI 12，mimalloc 默认开），完整测试 `build/tests.exe` 36460 passed / 0 failed / 26 skipped，suite 713 passed / 0 failed / 22 helper skipped，`./build.sh check` PASS。

### 8.1 总体与分组变化

- 170 项总体几何平均耗时比 **1.04×**、中位 **1.26×**；PyOnLua 更快 61 项，持平（1–1.5×）54 项，偏慢（1.5–10×）55 项，≥10× 为 0。
- 与 2026-12-24 早前全量报告同口径相比：
  - **list**：几何平均 **1.24× → 0.83×**，中位 **1.34× → 1.04×**，更快项 35 → 47；
  - **dict**：几何平均 **1.72× → 1.43×**，中位 **1.67× → 1.37×**，更快项 6 → 14。

### 8.2 本批 dict/list 优化命中的收益

| 用例 | 耗时比 | 说明 |
|---|---:|---|
| `list.from_range.10k` / `.100k` | 0.14× | 已知长度 range 构造直接预分配 |
| `list.min_max.100` / `.10k` / `.100k` | 0.34× / 0.32× / 0.26× | 同质序列直扫 |
| `list.count.10k` / `list.index_method.10k` | 0.16× / 0.14× | int 列表快路径 |
| `list.in_last.10k` / `list.in_miss.10k` | 0.14× / 0.14× | int 列表成员检查快路径 |
| `list.slice_copy.10k` / `.100k` | 0.70× / 0.57× | 预分配切片拷贝 |
| `dict.fromkeys.100` / `.10k` | 0.45× / 0.37× | 空 dict 批量填充 |
| `dict.zip.100` / `.10k` | 0.72× / 0.55× | dict(zip(...)) 预留直写 |
| `dict.del_add.10k` | 1.31× | 墓碑复用，避免删除时反复 rehash |
| `dict.get_str.1` / `.100` / `.10k` | 0.81× / 0.98× / 0.96× | str 键单次探测 |
| `dict.build_int.100k` / `dict.build_str.100k` | 0.96× / 0.92× | 大批量构建与 CPython 持平略快 |

### 8.3 仍偏慢的项

- **dict 小表/更新**：`dict.update.10k` 4.91×、`dict.copy.10k` 4.55×、`dict.build_str.1` 4.08×、`dict.copy.100` 2.79×、`dict.update.100` 2.57×、`dict.iter_items.10k` 2.78×、`dict.del_add.100` 2.44×、`dict.setdefault.100` 2.24×。主要来自逐项 Python 层循环/调用开销与小字典初始化路径。
- **list 细碎开销**：`list.slice_step.100` 3.40×、`list.sort_key_itemgetter.100` 3.32×、`list.sort_presorted.100` 2.46×、`list.del0.1` 2.41×、`list.pop0.1` 2.34×、`list.zip.10k` 1.60×、`list.enumerate.10k` 1.97×；后续若继续压缩小规模调用/分配成本，可优先看这些路径。

### 8.4 复现与数据

- 测量命令：`C:\Python\Python315\python.exe -B benchmarks\vs_cpython\run_compare.py --filter dict.,list. --rounds 2 --reps 3 --target 0.05 --out build\tmp\compare_dict_list_2026-12-24.json`
- 精确 `list`/`dict` 分组结果 JSON（本报告 §1–§7 的来源）：`build\tmp\compare_dict_list_only_2026-12-24.json`
- 原始全 filter 结果：`build\tmp\compare_dict_list_2026-12-24.json`
- 注：测量过程暴露并修复了 `zip(it, it)` 共享迭代器快路径与 GC 根/屏障、切片快路径问题（`811b998e`）；修复后相关 suite 回归项 `699_stdlib_p1_fixes`、`717_slab_page_reclaim`、`806_redis_commands_callbacks` 均通过。

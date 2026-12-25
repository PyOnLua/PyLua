# PyLua 性能对比 — 本次（二轮收尾）与上次对照

口径：两次均为 `benchmarks/vs_cpython/run_compare.py --rounds 2 --reps 3 --target 0.04` 的全量结果，每侧取各轮最小值、`每次` = 总耗时 / 用例内重复数。`本次/上次 < 1` 表示 PyLua 变快。

**读表提示**：上次报告（`性能对比_CPython3.15.2_2026-12-25_优化轮.md`）只重测了 PyLua 侧、CPython 侧沿用 12-24 的结果，且 CPython 可比用例只有 723 个；本次两侧都重测且 CPython 可比用例扩展到 806 个（新增 83 个标准库扩展模块用例，多为 2–6× 慢项，会抬高总几何平均，不能与上次的 1.07× 直接比）。且两次相隔约 8.5 小时，本机整体频率/负载有漂移（同一 CPython 侧本次也整体慢约 7%）；因此纵向对照同时给出 raw（含漂移）与按 CPython 同用例漂移归一化的 `归一化` 列。

- 上次 JSON：`compare_2026-12-25_opt_merged.json`（PyLua 850 项 / CPython 766 项）
- 本次 JSON：`compare_2026-12-25_round2.json`（PyLua 850 项 / CPython 807 项）

## 总览对照

| 指标 | 上次 | 本次 | 变化 |
|---|---:|---:|---:|
| 同一 723 可比用例的 PyLua/CPython 几何平均耗时比 | 1.07x | 1.05x | -2.5% |
| 同一 723 用例的 CPython 自身耗时变化（环境漂移参照） | — | — | 本次/上次 1.07x |
| 同一 723 用例的 PyLua 自身变化（raw，含环境漂移） | — | — | 本次/上次 1.04x（中位 1.09x） |
| 同一 723 用例的环境归一化变化（PyLua变化/CPython漂移） | — | — | **0.97x**（中位 1.01x） |
| 归一化后变快 / 变慢计数 | — | — | <0.95× 170 项、<0.90× 93 项；>1.05× 241 项、>1.10× 121 项 |
| 本次全量可比用例数 / 几何平均耗时比 | 723 / 1.07× | 806 / 1.17× | 用例集扩大，非同比 |
| 全部 849 个可纵向对照用例的 PyLua 变化（raw） | — | — | 本次/上次 1.05x（中位 1.08x） |

- 全部 849 个可纵向对照用例 raw：变快 <95% 77 项、<88% 56 项；变慢 >105% 580 项、>112% 261 项；持平（±5%）192 项
- 说明：`email.parseaddr.100k` 两次均为 PyLua `ZeroDivisionError: float division by zero`（既有失败项），不参与纵向对照。

## 分组汇总（同一可比用例集）

| 分组 | 可比 | 上次 PyLua/CPython | 本次 PyLua/CPython | raw 本次/上次 | CPython 漂移 | 归一化本次/上次 | 归一化变快(<0.95) | 归一化变慢(>1.05) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 数值 | 23 | 0.59x | 0.60x | 1.06x | 1.03x | 1.03x | 1 | 6 |
| 字符串 | 76 | 1.40x | 1.24x | 0.93x | 1.05x | 0.89x | 32 | 24 |
| 正则 | 12 | 0.98x | 0.98x | 1.08x | 1.09x | 0.99x | 4 | 3 |
| bytes | 46 | 1.06x | 0.98x | 0.99x | 1.07x | 0.93x | 18 | 12 |
| list | 99 | 0.74x | 0.78x | 1.13x | 1.06x | 1.06x | 8 | 48 |
| tuple | 12 | 0.44x | 0.44x | 1.10x | 1.09x | 1.01x | 1 | 2 |
| dict | 71 | 1.46x | 1.39x | 1.00x | 1.06x | 0.95x | 17 | 25 |
| set | 36 | 1.21x | 1.29x | 1.13x | 1.06x | 1.06x | 3 | 18 |
| 迭代器与生成器 | 61 | 1.20x | 1.12x | 1.01x | 1.08x | 0.94x | 21 | 23 |
| 函数调用 | 19 | 1.22x | 1.25x | 1.12x | 1.09x | 1.02x | 1 | 5 |
| 类与对象 | 37 | 1.83x | 1.83x | 1.09x | 1.10x | 1.00x | 9 | 7 |
| 变量访问 | 4 | 0.52x | 0.55x | 1.14x | 1.08x | 1.05x | 0 | 2 |
| 控制流与异常 | 21 | 1.18x | 1.14x | 1.06x | 1.10x | 0.97x | 4 | 2 |
| collections | 12 | 1.55x | 1.45x | 1.00x | 1.07x | 0.93x | 4 | 1 |
| heapq/bisect | 14 | 1.06x | 1.07x | 1.11x | 1.10x | 1.01x | 1 | 4 |
| array/struct | 15 | 1.17x | 1.23x | 1.12x | 1.06x | 1.05x | 0 | 9 |
| datetime | 6 | 1.39x | 1.35x | 1.08x | 1.10x | 0.98x | 2 | 0 |
| decimal | 4 | 2.17x | 2.04x | 1.13x | 1.20x | 0.94x | 2 | 0 |
| hashlib | 6 | 3.92x | 3.83x | 1.10x | 1.12x | 0.98x | 1 | 2 |
| base64 | 4 | 0.70x | 0.70x | 1.06x | 1.05x | 1.00x | 0 | 1 |
| zlib | 6 | 1.34x | 1.32x | 1.10x | 1.11x | 0.99x | 1 | 1 |
| random | 5 | 0.19x | 0.20x | 1.11x | 1.08x | 1.03x | 0 | 1 |
| statistics | 4 | 0.19x | 0.20x | 1.12x | 1.10x | 1.02x | 0 | 0 |
| csv/copy/io | 17 | 1.54x | 1.61x | 1.11x | 1.06x | 1.05x | 4 | 8 |
| JSON | 37 | 0.59x | 0.60x | 1.09x | 1.07x | 1.01x | 7 | 15 |
| 序列化 | 37 | 0.75x | 0.76x | 1.11x | 1.09x | 1.02x | 10 | 13 |
| 文件IO | 14 | 1.15x | 1.12x | 1.02x | 1.05x | 0.98x | 7 | 5 |
| utf8字符串比较 | 25 | 2.04x | 1.47x | 0.79x | 1.09x | 0.72x | 12 | 4 |

## 改善最大（Top 30，按归一化本次/上次从小到大）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化本次/上次 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `utf8.cjk_lower.10k` | 153.16 ms | 16.16 ms | 0.11x | 0.10x | 6.46x | 0.63x |
| `utf8.cjk_iter_ord.10k` | 53.77 ms | 9.48 ms | 0.18x | 0.16x | 2.22x | 0.36x |
| `str.iter_ord.100k` | 3.21 ms | 672.29 us | 0.21x | 0.19x | 3.58x | 0.68x |
| `utf8.cjk_upper.10k` | 161.97 ms | 34.06 ms | 0.21x | 0.19x | 6.05x | 1.18x |
| `str.iter_ord.100` | 3.35 us | 794.0 ns | 0.24x | 0.21x | 3.28x | 0.69x |
| `str.iter_ord.10k` | 318.99 us | 75.81 us | 0.24x | 0.22x | 3.59x | 0.79x |
| `dict.update.10k` | 1.20 ms | 594.53 us | 0.50x | 0.26x | 5.92x | 1.52x |
| `exc.with_contextmanager.10k` | 40.06 ms | 11.70 ms | 0.29x | 0.28x | 7.67x | 2.14x |
| `dict.copy.100` | 795.7 ns | 290.4 ns | 0.36x | 0.34x | 3.23x | 1.09x |
| `dict.update.100` | 801.60 us | 290.75 us | 0.36x | 0.34x | 3.31x | 1.12x |
| `utf8.cjk_rfind.100k` | 2.05 ms | 974.88 us | 0.48x | 0.37x | 1.81x | 0.67x |
| `dict.copy.100k` | 1.49 ms | 546.55 us | 0.37x | 0.38x | 1.19x | 0.45x |
| `dict.copy.10k` | 120.49 us | 56.37 us | 0.47x | 0.42x | 5.96x | 2.52x |
| `str.join.1` | 94.4 ns | 42.7 ns | 0.45x | 0.43x | 4.52x | 1.94x |
| `counter.most_common.100` | 10.84 us | 5.80 us | 0.53x | 0.48x | 1.78x | 0.86x |
| `itertools.accumulate.10k` | 212.31 us | 108.02 us | 0.51x | 0.49x | 1.99x | 0.97x |
| `itertools.islice_count.100k` | 1.29 ms | 726.77 us | 0.56x | 0.51x | 1.74x | 0.88x |
| `str.encode_cjk.10k` | 4.44 us | 2.57 us | 0.58x | 0.51x | 0.36x | 0.18x |
| `gen.yield_from.100k` | 7.41 ms | 4.17 ms | 0.56x | 0.51x | 4.37x | 2.24x |
| `itertools.accumulate.100` | 2.29 us | 1.23 us | 0.54x | 0.52x | 2.29x | 1.19x |
| `itertools.islice_count.10k` | 129.70 us | 73.61 us | 0.57x | 0.53x | 1.81x | 0.96x |
| `utf8.cjk_replace.10k` | 987.80 us | 607.82 us | 0.62x | 0.55x | 12.2x | 6.68x |
| `bytes.fromhex.10k` | 15.88 us | 9.43 us | 0.59x | 0.55x | 1.78x | 0.98x |
| `bytes.fromhex.100k` | 154.90 us | 95.38 us | 0.62x | 0.55x | 1.76x | 0.97x |
| `gen.yield_from.10k` | 663.62 us | 404.43 us | 0.61x | 0.56x | 4.01x | 2.26x |
| `bytes.slice.10k` | 1.34 us | 814.8 ns | 0.61x | 0.57x | 5.90x | 3.37x |
| `file.read_text.10k` | 1.09 ms | 626.49 us | 0.57x | 0.59x | 1.46x | 0.86x |
| `utf8.cjk_slice.10k` | 4.17 us | 2.52 us | 0.61x | 0.59x | 10.3x | 6.07x |
| `itertools.islice_count.100` | 1.58 us | 1.03 us | 0.65x | 0.61x | 2.98x | 1.82x |
| `str.encode_ascii.10k` | 1.43 us | 893.2 ns | 0.62x | 0.61x | 6.14x | 3.77x |

## 回退最大（Top 30，按归一化本次/上次从大到小）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化本次/上次 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `list.extend.10k` | 7.89 us | 16.05 us | 2.03x | 1.83x | 0.62x | 1.12x |
| `list.extend.100k` | 104.80 us | 184.84 us | 1.76x | 1.77x | 0.34x | 0.60x |
| `flow.for_pass.100k` | 56.38 us | 107.21 us | 1.90x | 1.77x | 0.10x | 0.18x |
| `str.split_sep.100` | 1.74 us | 2.33 us | 1.34x | 1.72x | 0.67x | 1.15x |
| `list.copy.100k` | 72.22 us | 86.67 us | 1.20x | 1.63x | 0.16x | 0.26x |
| `file.read_text.1k` | 152.42 us | 126.50 us | 0.83x | 1.47x | 1.55x | 2.29x |
| `set.from_list.100k` | 2.13 ms | 2.99 ms | 1.40x | 1.43x | 0.68x | 0.97x |
| `str.split_space.100` | 438.1 ns | 613.9 ns | 1.40x | 1.42x | 1.23x | 1.74x |
| `list.extend.100` | 196.2 ns | 299.8 ns | 1.53x | 1.41x | 1.41x | 1.99x |
| `set.intersection.10k` | 1.80 ms | 2.08 ms | 1.16x | 1.35x | 0.68x | 0.92x |
| `list.reverse_slice.100k` | 143.75 us | 169.24 us | 1.18x | 1.34x | 0.50x | 0.68x |
| `ser.dumps_strs.10k` | 120.45 us | 140.73 us | 1.17x | 1.33x | 0.23x | 0.30x |
| `list.slice_step.100k` | 74.81 us | 83.94 us | 1.12x | 1.33x | 0.26x | 0.34x |
| `dict.build_str.10k` | 555.36 us | 613.14 us | 1.10x | 1.33x | 1.39x | 1.84x |
| `ser.dumps_bytes.1M` | 69.27 us | 79.70 us | 1.15x | 1.33x | 0.25x | 0.33x |
| `dict.compr.10k` | 393.96 us | 409.88 us | 1.04x | 1.32x | 0.90x | 1.19x |
| `dict.build_int.10k` | 442.32 us | 509.61 us | 1.15x | 1.32x | 1.24x | 1.64x |
| `io.bytesio_write.10k` | 437.55 us | 445.95 us | 1.02x | 1.29x | 1.25x | 1.61x |
| `ser.dumps_tuple.100k` | 804.04 us | 887.40 us | 1.10x | 1.27x | 0.70x | 0.89x |
| `bytes.join.10k` | 121.49 us | 133.91 us | 1.10x | 1.27x | 0.38x | 0.48x |
| `set.from_list.10k` | 184.01 us | 240.12 us | 1.30x | 1.24x | 0.51x | 0.64x |
| `var.module_attr.100k` | 3.24 ms | 4.21 ms | 1.30x | 1.24x | 1.52x | 1.88x |
| `str.split_space.10k` | 29.82 us | 38.31 us | 1.28x | 1.23x | 0.96x | 1.18x |
| `str.split_sep.10k` | 149.25 us | 188.96 us | 1.27x | 1.22x | 0.91x | 1.12x |
| `file.write_bin.1k` | 181.27 us | 239.63 us | 1.32x | 1.22x | 0.87x | 1.05x |
| `set.literal5.100k` | 18.67 ms | 23.10 ms | 1.24x | 1.22x | 2.10x | 2.56x |
| `csv.writerows.10k` | 6.80 ms | 7.96 ms | 1.17x | 1.21x | 2.48x | 3.01x |
| `set.in_int.100` | 3.85 ms | 4.75 ms | 1.23x | 1.20x | 1.21x | 1.46x |
| `list.sort_revsorted.10k` | 85.31 us | 104.98 us | 1.23x | 1.20x | 2.01x | 2.41x |
| `set.in_int.1` | 3.51 ms | 4.48 ms | 1.28x | 1.19x | 1.11x | 1.33x |

## PyLua 绝对提速最大（Top 20，raw 本次/上次从小到大）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化本次/上次 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `utf8.cjk_lower.10k` | 153.16 ms | 16.16 ms | 0.11x | 0.10x | 6.46x | 0.63x |
| `utf8.cjk_iter_ord.10k` | 53.77 ms | 9.48 ms | 0.18x | 0.16x | 2.22x | 0.36x |
| `str.iter_ord.100k` | 3.21 ms | 672.29 us | 0.21x | 0.19x | 3.58x | 0.68x |
| `utf8.cjk_upper.10k` | 161.97 ms | 34.06 ms | 0.21x | 0.19x | 6.05x | 1.18x |
| `str.iter_ord.100` | 3.35 us | 794.0 ns | 0.24x | 0.21x | 3.28x | 0.69x |
| `str.iter_ord.10k` | 318.99 us | 75.81 us | 0.24x | 0.22x | 3.59x | 0.79x |
| `exc.with_contextmanager.10k` | 40.06 ms | 11.70 ms | 0.29x | 0.28x | 7.67x | 2.14x |
| `dict.update.100` | 801.60 us | 290.75 us | 0.36x | 0.34x | 3.31x | 1.12x |
| `dict.copy.100` | 795.7 ns | 290.4 ns | 0.36x | 0.34x | 3.23x | 1.09x |
| `dict.copy.100k` | 1.49 ms | 546.55 us | 0.37x | 0.38x | 1.19x | 0.45x |
| `str.join.1` | 94.4 ns | 42.7 ns | 0.45x | 0.43x | 4.52x | 1.94x |
| `dict.copy.10k` | 120.49 us | 56.37 us | 0.47x | 0.42x | 5.96x | 2.52x |
| `utf8.cjk_rfind.100k` | 2.05 ms | 974.88 us | 0.48x | 0.37x | 1.81x | 0.67x |
| `dict.update.10k` | 1.20 ms | 594.53 us | 0.50x | 0.26x | 5.92x | 1.52x |
| `itertools.accumulate.10k` | 212.31 us | 108.02 us | 0.51x | 0.49x | 1.99x | 0.97x |
| `counter.most_common.100` | 10.84 us | 5.80 us | 0.53x | 0.48x | 1.78x | 0.86x |
| `itertools.accumulate.100` | 2.29 us | 1.23 us | 0.54x | 0.52x | 2.29x | 1.19x |
| `gen.yield_from.100k` | 7.41 ms | 4.17 ms | 0.56x | 0.51x | 4.37x | 2.24x |
| `itertools.islice_count.100k` | 1.29 ms | 726.77 us | 0.56x | 0.51x | 1.74x | 0.88x |
| `itertools.islice_count.10k` | 129.70 us | 73.61 us | 0.57x | 0.53x | 1.81x | 0.96x |

## 全量明细（按分组）

### 数值（23 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `int.add.100k` | 425.38 us | 432.35 us | 1.02x | 0.86x | 0.12x | 0.10x |
| `int.mul.100k` | 461.55 us | 476.56 us | 1.03x | 0.96x | 0.13x | 0.12x |
| `int.divmod.100k` | 604.77 us | 620.24 us | 1.03x | 1.02x | 0.14x | 0.15x |
| `int.bitops.100k` | 611.67 us | 625.63 us | 1.02x | 1.03x | 0.12x | 0.12x |
| `int.powmod.10k` | 2.89 ms | 2.91 ms | 1.01x | 0.99x | 0.79x | 0.78x |
| `bigint.mul.10k` | 1.57 ms | 1.58 ms | 1.00x | 1.11x | 1.55x | 1.73x |
| `bigint.mul1024.1k` | 1.09 ms | 1.19 ms | 1.09x | 1.06x | 1.34x | 1.43x |
| `bigint.div2048d1024.1k` | 3.46 ms | 3.57 ms | 1.03x | 0.98x | 1.17x | 1.15x |
| `bigint.to_str1024.1k` | 5.26 ms | 5.63 ms | 1.07x | 1.04x | 2.19x | 2.29x |
| `bigint.from_str1024.1k` | 2.06 ms | 2.44 ms | 1.18x | 1.19x | 1.65x | 1.96x |
| `float.add.100k` | 296.69 us | 300.61 us | 1.01x | 1.00x | 0.24x | 0.24x |
| `float.mul.100k` | 414.47 us | 426.78 us | 1.03x | 1.01x | 0.22x | 0.23x |
| `float.div.100k` | 592.02 us | 613.50 us | 1.04x | 1.00x | 0.32x | 0.32x |
| `float.mixed.100k` | 624.67 us | 634.62 us | 1.02x | 1.05x | 0.22x | 0.23x |
| `float.sqrt.100k` | 2.24 ms | 2.44 ms | 1.09x | 1.03x | 0.62x | 0.64x |
| `float.trig.10k` | 1.01 ms | 1.05 ms | 1.04x | 1.00x | 0.72x | 0.72x |
| `int.to_str.10k` | 789.76 us | 827.54 us | 1.05x | 1.01x | 1.51x | 1.53x |
| `int.from_str.10k` | 477.83 us | 517.24 us | 1.08x | 1.02x | 0.88x | 0.91x |
| `float.str.10k` | 1.26 ms | 1.46 ms | 1.15x | 1.15x | 0.52x | 0.60x |
| `float.fmt_f.10k` | 1.46 ms | 1.66 ms | 1.13x | 1.00x | 1.27x | 1.27x |
| `float.fmt_3f.10k` | 2.09 ms | 2.33 ms | 1.12x | 1.06x | 1.52x | 1.61x |
| `float.fmt_e.10k` | 2.65 ms | 2.75 ms | 1.04x | 1.04x | 1.12x | 1.16x |
| `float.from_str.10k` | 986.69 us | 1.19 ms | 1.20x | 1.12x | 0.99x | 1.11x |

### 字符串（76 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `str.concat_plus.10` | 499.4 ns | 549.6 ns | 1.10x | 1.02x | 2.14x | 2.19x |
| `str.concat_plus.1k` | 99.27 us | 104.86 us | 1.06x | 0.90x | 2.20x | 1.99x |
| `str.join.1` | 94.4 ns | 42.7 ns | 0.45x | 0.43x | 4.52x | 1.94x |
| `str.join.100` | 668.3 ns | 736.6 ns | 1.10x | 1.11x | 1.11x | 1.23x |
| `str.join.10k` | 55.04 us | 58.54 us | 1.06x | 1.05x | 1.06x | 1.11x |
| `str.join_ints.1` | 189.2 ns | 138.0 ns | 0.73x | 0.67x | 2.94x | 1.98x |
| `str.join_ints.100` | 4.14 us | 4.58 us | 1.11x | 1.07x | 1.00x | 1.07x |
| `str.join_ints.10k` | 429.97 us | 445.50 us | 1.04x | 1.01x | 1.15x | 1.17x |
| `str.repeat.100` | 103.9 ns | 105.3 ns | 1.01x | 1.11x | 1.76x | 1.95x |
| `str.repeat.10k` | 3.52 us | 2.38 us | 0.68x | 0.64x | 10.2x | 6.47x |
| `str.repeat.100k` | 26.89 us | 27.46 us | 1.02x | 1.00x | 8.10x | 8.13x |
| `str.slice.1` | 61.7 ns | 63.2 ns | 1.03x | 1.02x | 2.66x | 2.71x |
| `str.slice.100` | 99.6 ns | 73.6 ns | 0.74x | 0.69x | 2.82x | 1.95x |
| `str.slice.10k` | 1.37 us | 891.4 ns | 0.65x | 0.69x | 5.90x | 4.06x |
| `str.index.100k` | 3.44 ms | 3.35 ms | 0.97x | 0.90x | 1.28x | 1.15x |
| `str.iter.1` | 58.8 ns | 59.8 ns | 1.02x | 1.01x | 3.20x | 3.24x |
| `str.iter.100` | 2.88 us | 2.67 us | 0.93x | 0.91x | 2.56x | 2.33x |
| `str.iter.10k` | 282.17 us | 261.03 us | 0.93x | 0.89x | 2.41x | 2.14x |
| `str.iter.100k` | 2.89 ms | 2.57 ms | 0.89x | 0.82x | 2.49x | 2.05x |
| `str.iter_ord.100` | 3.35 us | 794.0 ns | 0.24x | 0.21x | 3.28x | 0.69x |
| `str.iter_ord.10k` | 318.99 us | 75.81 us | 0.24x | 0.22x | 3.59x | 0.79x |
| `str.iter_ord.100k` | 3.21 ms | 672.29 us | 0.21x | 0.19x | 3.58x | 0.68x |
| `str.find_last.100` | 46.6 ns | 50.8 ns | 1.09x | 1.01x | 1.26x | 1.28x |
| `str.find_last.10k` | 369.8 ns | 382.0 ns | 1.03x | 0.93x | 0.37x | 0.35x |
| `str.find_last.100k` | 3.06 us | 3.32 us | 1.08x | 1.02x | 0.34x | 0.34x |
| `str.find_miss.100` | 45.1 ns | 48.2 ns | 1.07x | 0.92x | 1.24x | 1.14x |
| `str.find_miss.10k` | 402.8 ns | 442.5 ns | 1.10x | 1.01x | 0.40x | 0.40x |
| `str.find_miss.100k` | 3.05 us | 3.17 us | 1.04x | 0.95x | 0.34x | 0.32x |
| `str.count.100` | 53.5 ns | 64.7 ns | 1.21x | 1.13x | 0.79x | 0.89x |
| `str.count.10k` | 1.41 us | 1.52 us | 1.08x | 1.07x | 0.29x | 0.31x |
| `str.count.100k` | 12.49 us | 14.07 us | 1.13x | 1.11x | 0.26x | 0.29x |
| `str.replace.100` | 130.3 ns | 144.8 ns | 1.11x | 1.05x | 1.64x | 1.72x |
| `str.replace.10k` | 4.78 us | 3.56 us | 0.74x | 0.72x | 1.22x | 0.88x |
| `str.replace.100k` | 43.47 us | 32.53 us | 0.75x | 0.76x | 1.12x | 0.86x |
| `str.split_space.100` | 438.1 ns | 613.9 ns | 1.40x | 1.42x | 1.23x | 1.74x |
| `str.split_space.10k` | 29.82 us | 38.31 us | 1.28x | 1.23x | 0.96x | 1.18x |
| `str.split_space.100k` | 318.12 us | 407.81 us | 1.28x | 1.18x | 1.08x | 1.27x |
| `str.split_sep.1` | 92.1 ns | 99.2 ns | 1.08x | 1.14x | 2.01x | 2.29x |
| `str.split_sep.100` | 1.74 us | 2.33 us | 1.34x | 1.72x | 0.67x | 1.15x |
| `str.split_sep.10k` | 149.25 us | 188.96 us | 1.27x | 1.22x | 0.91x | 1.12x |
| `str.splitlines.1` | 148.8 ns | 164.6 ns | 1.11x | 1.00x | 2.02x | 2.02x |
| `str.splitlines.100` | 7.54 us | 7.46 us | 0.99x | 0.99x | 1.23x | 1.21x |
| `str.splitlines.10k` | 1.07 ms | 1.15 ms | 1.07x | 1.09x | 1.32x | 1.44x |
| `str.upper.100` | 82.0 ns | 89.9 ns | 1.10x | 0.99x | 1.31x | 1.30x |
| `str.upper.10k` | 1.44 us | 1.11 us | 0.77x | 0.74x | 0.61x | 0.45x |
| `str.upper.100k` | 10.74 us | 11.29 us | 1.05x | 1.08x | 0.44x | 0.47x |
| `str.lower.100` | 83.7 ns | 90.2 ns | 1.08x | 1.05x | 1.35x | 1.41x |
| `str.lower.10k` | 1.42 us | 1.09 us | 0.76x | 0.72x | 0.67x | 0.48x |
| `str.lower.100k` | 10.70 us | 12.08 us | 1.13x | 1.13x | 0.52x | 0.59x |
| `str.translate.100` | 190.7 ns | 201.1 ns | 1.05x | 0.97x | 0.50x | 0.49x |
| `str.translate.10k` | 8.68 us | 9.95 us | 1.15x | 1.06x | 1.55x | 1.64x |
| `str.cmp.1` | 2.81 ms | 3.36 ms | 1.19x | 1.19x | 1.53x | 1.82x |
| `str.cmp.100` | 33.14 us | 42.73 us | 1.29x | 1.10x | 1.76x | 1.95x |
| `str.hash.1` | 3.95 ms | 4.13 ms | 1.04x | 0.87x | 0.86x | 0.75x |
| `str.hash.10` | 392.50 us | 427.31 us | 1.09x | 1.11x | 0.84x | 0.94x |
| `str.hash.100` | 39.75 us | 40.22 us | 1.01x | 0.97x | 0.95x | 0.92x |
| `str.encode_ascii.100` | 119.8 ns | 89.0 ns | 0.74x | 0.67x | 2.85x | 1.90x |
| `str.encode_ascii.10k` | 1.43 us | 893.2 ns | 0.62x | 0.61x | 6.14x | 3.77x |
| `str.encode_ascii.100k` | 10.49 us | 10.87 us | 1.04x | 0.93x | 5.72x | 5.34x |
| `str.encode_cjk.100` | 140.8 ns | 116.2 ns | 0.83x | 0.78x | 0.78x | 0.61x |
| `str.encode_cjk.10k` | 4.44 us | 2.57 us | 0.58x | 0.51x | 0.36x | 0.18x |
| `str.decode_ascii.100` | 129.6 ns | 113.3 ns | 0.87x | 0.79x | 2.79x | 2.20x |
| `str.decode_ascii.10k` | 1.53 us | 1.07 us | 0.70x | 0.62x | 2.92x | 1.81x |
| `str.decode_ascii.100k` | 11.73 us | 12.06 us | 1.03x | 0.92x | 2.60x | 2.39x |
| `str.decode_cjk.100` | 209.3 ns | 197.5 ns | 0.94x | 0.85x | 1.04x | 0.89x |
| `str.decode_cjk.10k` | 7.78 us | 6.73 us | 0.86x | 0.82x | 0.54x | 0.44x |
| `str.fmt_pct.10k` | 2.59 ms | 2.68 ms | 1.04x | 1.04x | 1.23x | 1.29x |
| `str.fmt_method.10k` | 3.56 ms | 3.86 ms | 1.08x | 1.06x | 1.33x | 1.40x |
| `str.fstring.10k` | 3.34 ms | 3.62 ms | 1.08x | 1.09x | 1.44x | 1.57x |
| `str.fstring_align.10k` | 6.42 ms | 7.03 ms | 1.09x | 1.08x | 1.20x | 1.30x |
| `str.isalpha.100k` | 4.27 ms | 4.57 ms | 1.07x | 0.98x | 1.39x | 1.36x |
| `str.chr_ord.100k` | 3.83 ms | 4.32 ms | 1.13x | 1.10x | 1.10x | 1.21x |
| `str.in_list.10k` | 1.64 ms | 1.75 ms | 1.06x | 0.95x | 1.25x | 1.18x |
| `str.startswith.100k` | 4.19 ms | 4.60 ms | 1.10x | 1.05x | 1.86x | 1.95x |
| `str.strip.100k` | 7.73 ms | 8.17 ms | 1.06x | 0.98x | 2.20x | 2.15x |
| `str.zfill_center.10k` | 2.97 ms | 2.97 ms | 1.00x | 0.97x | 2.18x | 2.12x |

### 正则（12 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `re.search_hit.100` | 2.84 us | 3.03 us | 1.06x | 0.98x | 0.86x | 0.85x |
| `re.search_hit.10k` | 311.96 us | 312.25 us | 1.00x | 0.90x | 0.92x | 0.82x |
| `re.search_miss.100` | 2.13 us | 2.38 us | 1.11x | 1.04x | 0.80x | 0.83x |
| `re.search_miss.10k` | 305.14 us | 312.75 us | 1.02x | 1.01x | 0.87x | 0.88x |
| `re.findall.100` | 2.73 us | 3.03 us | 1.11x | 1.04x | 0.93x | 0.96x |
| `re.findall.10k` | 186.46 us | 189.79 us | 1.02x | 0.90x | 1.01x | 0.91x |
| `re.sub.100` | 2.52 us | 2.89 us | 1.15x | 1.05x | 1.05x | 1.11x |
| `re.sub.10k` | 158.29 us | 172.50 us | 1.09x | 1.11x | 0.81x | 0.90x |
| `re.split.100` | 2.47 us | 2.88 us | 1.17x | 1.00x | 0.89x | 0.90x |
| `re.split.10k` | 146.56 us | 159.14 us | 1.09x | 1.05x | 0.77x | 0.81x |
| `re.compile_cached.10k` | 2.43 ms | 2.59 ms | 1.07x | 0.95x | 1.92x | 1.82x |
| `re.match_log.10k` | 6.07 ms | 6.46 ms | 1.06x | 0.91x | 1.42x | 1.29x |

### bytes（46 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `bytes.join.1` | 38.7 ns | 43.4 ns | 1.12x | 1.07x | 1.83x | 1.95x |
| `bytes.join.100` | 593.4 ns | 601.7 ns | 1.01x | 0.99x | 0.81x | 0.80x |
| `bytes.join.10k` | 121.49 us | 133.91 us | 1.10x | 1.27x | 0.38x | 0.48x |
| `bytes.repeat.100` | 99.5 ns | 103.3 ns | 1.04x | 0.83x | 2.07x | 1.72x |
| `bytes.repeat.10k` | 3.44 us | 2.34 us | 0.68x | 0.63x | 10.3x | 6.49x |
| `bytes.repeat.100k` | 27.26 us | 28.60 us | 1.05x | 0.95x | 8.27x | 7.87x |
| `bytes.slice.1` | 74.1 ns | 59.2 ns | 0.80x | 0.68x | 2.57x | 1.75x |
| `bytes.slice.100` | 92.2 ns | 69.0 ns | 0.75x | 0.73x | 2.25x | 1.64x |
| `bytes.slice.10k` | 1.34 us | 814.8 ns | 0.61x | 0.57x | 5.90x | 3.37x |
| `bytes.index.100k` | 1.82 ms | 1.65 ms | 0.90x | 0.85x | 0.81x | 0.69x |
| `bytes.iter.100` | 1.79 us | 2.12 us | 1.19x | 1.10x | 1.41x | 1.54x |
| `bytes.iter.10k` | 176.46 us | 187.02 us | 1.06x | 1.01x | 1.25x | 1.27x |
| `bytes.iter.100k` | 1.75 ms | 1.99 ms | 1.14x | 1.05x | 1.20x | 1.25x |
| `bytes.sum.100` | 62.0 ns | 63.0 ns | 1.02x | 0.93x | 0.21x | 0.19x |
| `bytes.sum.10k` | 1.26 us | 1.46 us | 1.16x | 1.09x | 0.05x | 0.06x |
| `bytes.sum.100k` | 11.20 us | 12.30 us | 1.10x | 0.97x | 0.05x | 0.05x |
| `bytes.find_last.100` | 45.9 ns | 49.2 ns | 1.07x | 0.96x | 1.06x | 1.02x |
| `bytes.find_last.10k` | 373.7 ns | 392.3 ns | 1.05x | 0.95x | 0.37x | 0.35x |
| `bytes.find_last.100k` | 3.17 us | 3.39 us | 1.07x | 1.03x | 0.35x | 0.36x |
| `bytes.hex.100` | 116.7 ns | 125.3 ns | 1.07x | 1.05x | 1.32x | 1.39x |
| `bytes.hex.10k` | 5.25 us | 5.28 us | 1.01x | 0.96x | 1.02x | 0.97x |
| `bytes.hex.100k` | 46.75 us | 49.04 us | 1.05x | 1.03x | 0.94x | 0.97x |
| `bytes.fromhex.100` | 252.9 ns | 229.5 ns | 0.91x | 0.80x | 1.83x | 1.47x |
| `bytes.fromhex.10k` | 15.88 us | 9.43 us | 0.59x | 0.55x | 1.78x | 0.98x |
| `bytes.fromhex.100k` | 154.90 us | 95.38 us | 0.62x | 0.55x | 1.76x | 0.97x |
| `bytes.split.1` | 94.0 ns | 104.9 ns | 1.12x | 1.03x | 2.34x | 2.42x |
| `bytes.split.100` | 2.10 us | 2.47 us | 1.18x | 1.10x | 1.32x | 1.44x |
| `bytes.split.10k` | 445.97 us | 491.88 us | 1.10x | 1.02x | 2.20x | 2.24x |
| `bytes.replace.100` | 98.4 ns | 108.5 ns | 1.10x | 1.05x | 0.95x | 1.00x |
| `bytes.replace.10k` | 3.14 us | 2.78 us | 0.89x | 0.81x | 0.62x | 0.50x |
| `bytes.replace.100k` | 27.93 us | 29.62 us | 1.06x | 1.06x | 0.53x | 0.56x |
| `bytes.from_list.1` | 54.9 ns | 55.9 ns | 1.02x | 0.91x | 1.16x | 1.06x |
| `bytes.from_list.100` | 177.5 ns | 175.3 ns | 0.99x | 0.91x | 0.53x | 0.48x |
| `bytes.from_list.10k` | 14.33 us | 12.80 us | 0.89x | 0.86x | 0.53x | 0.46x |
| `int.to_bytes.100k` | 8.73 ms | 9.89 ms | 1.13x | 1.08x | 1.94x | 2.09x |
| `int.from_bytes.100k` | 8.42 ms | 9.31 ms | 1.11x | 1.00x | 1.26x | 1.26x |
| `bytearray.append.1` | 163.4 ns | 183.9 ns | 1.13x | 1.07x | 1.32x | 1.41x |
| `bytearray.append.100` | 2.04 us | 2.26 us | 1.11x | 1.07x | 0.96x | 1.03x |
| `bytearray.append.10k` | 176.02 us | 180.65 us | 1.03x | 0.96x | 0.93x | 0.90x |
| `bytearray.extend.100` | 158.4 ns | 179.6 ns | 1.13x | 1.10x | 1.44x | 1.58x |
| `bytearray.extend.10k` | 4.37 us | 5.34 us | 1.22x | 1.15x | 0.79x | 0.91x |
| `bytearray.index.100k` | 1.81 ms | 1.57 ms | 0.87x | 0.84x | 0.78x | 0.65x |
| `bytearray.iter.100` | 1.81 us | 1.94 us | 1.07x | 1.04x | 1.38x | 1.44x |
| `bytearray.iter.10k` | 178.47 us | 192.54 us | 1.08x | 1.01x | 1.22x | 1.23x |
| `memoryview.iter.10k` | 203.05 us | 199.33 us | 0.98x | 0.92x | 1.25x | 1.14x |
| `memoryview.iter.100k` | 2.06 ms | 1.95 ms | 0.95x | 0.84x | 1.24x | 1.04x |

### list（99 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `list.literal10.100k` | 8.96 ms | 12.01 ms | 1.34x | 1.07x | 0.78x | 0.83x |
| `list.from_range.1` | 115.3 ns | 122.2 ns | 1.06x | 0.94x | 1.61x | 1.51x |
| `list.from_range.100` | 278.5 ns | 306.3 ns | 1.10x | 1.03x | 1.03x | 1.06x |
| `list.from_range.10k` | 11.01 us | 12.30 us | 1.12x | 1.05x | 0.15x | 0.15x |
| `list.from_range.100k` | 126.41 us | 142.88 us | 1.13x | 1.15x | 0.14x | 0.16x |
| `list.append.1` | 142.7 ns | 155.9 ns | 1.09x | 1.01x | 1.70x | 1.72x |
| `list.append.100` | 2.24 us | 2.42 us | 1.08x | 1.06x | 1.53x | 1.62x |
| `list.append.10k` | 184.13 us | 194.40 us | 1.06x | 0.95x | 1.04x | 0.99x |
| `list.append.100k` | 2.13 ms | 2.22 ms | 1.04x | 0.97x | 0.95x | 0.92x |
| `list.compr.1` | 104.8 ns | 123.3 ns | 1.18x | 1.06x | 1.47x | 1.56x |
| `list.compr.100` | 1.64 us | 1.88 us | 1.14x | 1.06x | 1.13x | 1.20x |
| `list.compr.10k` | 135.47 us | 163.36 us | 1.21x | 1.10x | 0.58x | 0.64x |
| `list.compr.100k` | 1.66 ms | 1.78 ms | 1.08x | 0.96x | 0.60x | 0.57x |
| `list.compr_cond.100` | 2.53 us | 2.70 us | 1.07x | 0.99x | 0.97x | 0.96x |
| `list.compr_cond.10k` | 220.11 us | 233.58 us | 1.06x | 1.03x | 0.66x | 0.68x |
| `list.extend.100` | 196.2 ns | 299.8 ns | 1.53x | 1.41x | 1.41x | 1.99x |
| `list.extend.10k` | 7.89 us | 16.05 us | 2.03x | 1.83x | 0.62x | 1.12x |
| `list.extend.100k` | 104.80 us | 184.84 us | 1.76x | 1.77x | 0.34x | 0.60x |
| `list.iter.100` | 220.0 ns | 246.7 ns | 1.12x | 1.10x | 0.20x | 0.22x |
| `list.iter.10k` | 17.61 us | 19.39 us | 1.10x | 1.03x | 0.16x | 0.17x |
| `list.iter.100k` | 170.56 us | 197.59 us | 1.16x | 1.09x | 0.11x | 0.12x |
| `list.sum.100` | 73.7 ns | 82.4 ns | 1.12x | 1.06x | 0.25x | 0.27x |
| `list.sum.10k` | 1.93 us | 2.11 us | 1.10x | 1.04x | 0.08x | 0.09x |
| `list.sum.100k` | 17.29 us | 19.67 us | 1.14x | 1.15x | 0.07x | 0.08x |
| `list.index.100` | 1.97 ms | 2.05 ms | 1.04x | 1.00x | 0.71x | 0.71x |
| `list.index.10k` | 2.05 ms | 2.05 ms | 1.00x | 1.00x | 0.62x | 0.62x |
| `list.slice_copy.100` | 212.1 ns | 228.6 ns | 1.08x | 0.99x | 1.60x | 1.58x |
| `list.slice_copy.10k` | 8.18 us | 8.97 us | 1.10x | 1.03x | 0.63x | 0.65x |
| `list.slice_copy.100k` | 96.10 us | 112.58 us | 1.17x | 1.16x | 0.32x | 0.37x |
| `list.slice_step.100` | 205.8 ns | 224.3 ns | 1.09x | 1.01x | 3.00x | 3.04x |
| `list.slice_step.10k` | 7.00 us | 7.12 us | 1.02x | 0.96x | 0.75x | 0.72x |
| `list.slice_step.100k` | 74.81 us | 83.94 us | 1.12x | 1.33x | 0.26x | 0.34x |
| `list.stack.100k` | 3.23 ms | 3.62 ms | 1.12x | 1.08x | 0.89x | 0.96x |
| `list.insert0.1` | 149.0 ns | 159.7 ns | 1.07x | 0.99x | 1.65x | 1.64x |
| `list.insert0.100` | 3.21 us | 3.56 us | 1.11x | 0.97x | 0.98x | 0.95x |
| `list.insert0.1k` | 59.66 us | 65.09 us | 1.09x | 0.97x | 0.56x | 0.54x |
| `list.pop0.1` | 108.8 ns | 115.0 ns | 1.06x | 0.95x | 2.52x | 2.39x |
| `list.pop0.100` | 3.77 us | 4.61 us | 1.22x | 1.15x | 1.43x | 1.65x |
| `list.pop0.1k` | 57.30 us | 64.89 us | 1.13x | 1.02x | 1.15x | 1.17x |
| `list.del0.1` | 172.6 ns | 212.2 ns | 1.23x | 1.12x | 2.29x | 2.57x |
| `list.del0.100` | 3.71 us | 4.21 us | 1.13x | 1.02x | 1.34x | 1.37x |
| `list.del0.1k` | 55.53 us | 64.17 us | 1.16x | 1.05x | 0.45x | 0.48x |
| `list.in_last.1` | 2.87 ms | 3.52 ms | 1.23x | 1.15x | 1.45x | 1.67x |
| `list.in_last.100` | 85.54 us | 94.41 us | 1.10x | 1.06x | 0.18x | 0.19x |
| `list.in_last.10k` | 44.77 us | 49.70 us | 1.11x | 1.03x | 0.09x | 0.09x |
| `list.in_miss.1` | 2.87 ms | 3.16 ms | 1.10x | 1.01x | 1.37x | 1.38x |
| `list.in_miss.100` | 84.95 us | 81.40 us | 0.96x | 0.92x | 0.17x | 0.16x |
| `list.in_miss.10k` | 44.46 us | 53.12 us | 1.19x | 1.08x | 0.09x | 0.10x |
| `list.index_method.100` | 48.43 us | 51.55 us | 1.06x | 1.03x | 0.10x | 0.11x |
| `list.index_method.10k` | 15.26 us | 17.01 us | 1.11x | 1.09x | 0.03x | 0.04x |
| `list.count.100` | 45.37 us | 50.48 us | 1.11x | 1.02x | 0.10x | 0.10x |
| `list.count.10k` | 15.72 us | 17.22 us | 1.10x | 1.07x | 0.04x | 0.04x |
| `list.reverse_slice.100` | 282.2 ns | 328.1 ns | 1.16x | 1.06x | 1.83x | 1.94x |
| `list.reverse_slice.10k` | 14.34 us | 15.34 us | 1.07x | 1.00x | 1.11x | 1.11x |
| `list.reverse_slice.100k` | 143.75 us | 169.24 us | 1.18x | 1.34x | 0.50x | 0.68x |
| `list.reverse.100` | 235.2 ns | 261.9 ns | 1.11x | 1.02x | 1.45x | 1.48x |
| `list.reverse.10k` | 11.15 us | 11.20 us | 1.00x | 0.97x | 0.71x | 0.69x |
| `list.reverse.100k` | 141.46 us | 164.74 us | 1.16x | 1.17x | 0.38x | 0.44x |
| `list.sort_int.1` | 157.7 ns | 211.5 ns | 1.34x | 1.09x | 2.09x | 2.29x |
| `list.sort_int.100` | 5.92 us | 6.13 us | 1.04x | 0.95x | 2.21x | 2.10x |
| `list.sort_int.10k` | 700.20 us | 751.24 us | 1.07x | 0.93x | 0.89x | 0.82x |
| `list.sort_float.100` | 5.26 us | 5.91 us | 1.12x | 1.01x | 2.22x | 2.24x |
| `list.sort_float.10k` | 681.83 us | 733.28 us | 1.08x | 0.98x | 0.92x | 0.90x |
| `list.sort_str.100` | 9.29 us | 9.78 us | 1.05x | 0.92x | 2.36x | 2.18x |
| `list.sort_str.1k` | 95.26 us | 104.73 us | 1.10x | 1.06x | 1.31x | 1.40x |
| `list.sort_presorted.100` | 1.24 us | 1.45 us | 1.17x | 1.12x | 2.96x | 3.33x |
| `list.sort_presorted.10k` | 81.93 us | 96.17 us | 1.17x | 1.15x | 2.48x | 2.85x |
| `list.sort_revsorted.100` | 1.24 us | 1.38 us | 1.12x | 1.08x | 2.49x | 2.69x |
| `list.sort_revsorted.10k` | 85.31 us | 104.98 us | 1.23x | 1.20x | 2.01x | 2.41x |
| `list.sort_key_lambda.100` | 8.06 us | 9.51 us | 1.18x | 1.08x | 1.51x | 1.64x |
| `list.sort_key_lambda.1k` | 69.69 us | 79.60 us | 1.14x | 1.01x | 0.93x | 0.94x |
| `list.sort_key_tuple.100` | 9.03 us | 10.66 us | 1.18x | 1.00x | 1.77x | 1.78x |
| `list.sort_key_tuple.1k` | 72.47 us | 89.84 us | 1.24x | 1.13x | 1.03x | 1.16x |
| `list.sort_key_itemgetter.100` | 14.59 us | 15.52 us | 1.06x | 0.98x | 4.20x | 4.11x |
| `list.sort_key_itemgetter.1k` | 127.47 us | 135.50 us | 1.06x | 1.05x | 2.32x | 2.43x |
| `list.sort_inplace.100` | 5.07 us | 5.69 us | 1.12x | 1.07x | 1.95x | 2.08x |
| `list.sort_inplace.10k` | 640.62 us | 733.58 us | 1.15x | 1.06x | 0.81x | 0.86x |
| `list.min_max.100` | 268.76 us | 255.91 us | 0.95x | 0.86x | 0.29x | 0.25x |
| `list.min_max.10k` | 189.65 us | 205.88 us | 1.09x | 0.95x | 0.23x | 0.22x |
| `list.min_max.100k` | 187.76 us | 219.48 us | 1.17x | 1.03x | 0.21x | 0.22x |
| `list.map_lambda.100` | 5.11 us | 6.24 us | 1.22x | 1.09x | 1.66x | 1.80x |
| `list.map_lambda.10k` | 458.92 us | 540.56 us | 1.18x | 1.12x | 1.47x | 1.64x |
| `list.compr_call.100` | 3.52 us | 4.01 us | 1.14x | 1.00x | 1.38x | 1.37x |
| `list.compr_call.10k` | 318.13 us | 345.36 us | 1.09x | 1.07x | 1.03x | 1.11x |
| `list.filter.100` | 1.32 us | 1.42 us | 1.08x | 1.01x | 1.14x | 1.15x |
| `list.filter.10k` | 111.48 us | 124.98 us | 1.12x | 1.03x | 0.95x | 0.98x |
| `list.filter.100k` | 1.15 ms | 1.30 ms | 1.14x | 1.19x | 0.86x | 1.02x |
| `list.zip.100` | 2.41 us | 2.66 us | 1.10x | 1.09x | 1.36x | 1.48x |
| `list.zip.10k` | 531.52 us | 558.07 us | 1.05x | 0.88x | 1.71x | 1.51x |
| `list.enumerate.100` | 2.53 us | 2.61 us | 1.03x | 0.99x | 1.95x | 1.93x |
| `list.enumerate.10k` | 543.85 us | 601.02 us | 1.11x | 1.05x | 2.06x | 2.17x |
| `list.copy.100` | 149.8 ns | 156.3 ns | 1.04x | 1.03x | 1.02x | 1.04x |
| `list.copy.10k` | 4.69 us | 5.31 us | 1.13x | 1.01x | 0.37x | 0.37x |
| `list.copy.100k` | 72.22 us | 86.67 us | 1.20x | 1.63x | 0.16x | 0.26x |
| `list.mul.100` | 186.3 ns | 193.0 ns | 1.04x | 1.06x | 1.37x | 1.45x |
| `list.mul.10k` | 3.99 us | 3.98 us | 1.00x | 0.96x | 0.94x | 0.90x |
| `list.mul.100k` | 51.56 us | 55.46 us | 1.08x | 1.12x | 0.96x | 1.08x |
| `list.unpack10.100k` | 2.48 ms | 2.72 ms | 1.10x | 1.10x | 0.99x | 1.09x |
| `list.starargs10.100k` | 17.07 ms | 18.38 ms | 1.08x | 1.00x | 1.91x | 1.91x |

### tuple（12 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `tuple.literal5.100k` | 6.65 ms | 7.17 ms | 1.08x | 1.01x | 1.19x | 1.21x |
| `tuple.build.1` | 67.8 ns | 75.9 ns | 1.12x | 1.02x | 2.98x | 3.05x |
| `tuple.build.100` | 148.5 ns | 157.4 ns | 1.06x | 1.06x | 0.98x | 1.04x |
| `tuple.build.10k` | 31.66 us | 33.68 us | 1.06x | 1.00x | 2.44x | 2.44x |
| `tuple.unpack5.100k` | 1.90 ms | 2.25 ms | 1.19x | 1.13x | 0.98x | 1.10x |
| `tuple.index.100k` | 1.36 ms | 1.52 ms | 1.12x | 1.00x | 0.71x | 0.71x |
| `tuple.iter.100` | 220.5 ns | 250.1 ns | 1.13x | 0.96x | 0.22x | 0.21x |
| `tuple.iter.10k` | 17.15 us | 19.18 us | 1.12x | 1.02x | 0.17x | 0.17x |
| `tuple.iter.100k` | 169.43 us | 179.60 us | 1.06x | 1.02x | 0.11x | 0.11x |
| `tuple.sum.100` | 72.3 ns | 77.3 ns | 1.07x | 0.96x | 0.31x | 0.29x |
| `tuple.sum.10k` | 1.91 us | 2.13 us | 1.11x | 1.00x | 0.09x | 0.09x |
| `tuple.sum.100k` | 17.15 us | 18.99 us | 1.11x | 0.95x | 0.07x | 0.07x |

### dict（71 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `dict.literal5.100k` | 16.21 ms | 18.35 ms | 1.13x | 1.11x | 1.70x | 1.88x |
| `dict.build_int.1` | 163.0 ns | 170.0 ns | 1.04x | 0.88x | 2.19x | 1.94x |
| `dict.build_int.100` | 3.78 us | 4.71 us | 1.25x | 1.05x | 1.88x | 1.97x |
| `dict.build_int.10k` | 442.32 us | 509.61 us | 1.15x | 1.32x | 1.24x | 1.64x |
| `dict.build_int.100k` | 5.40 ms | 5.82 ms | 1.08x | 1.13x | 1.01x | 1.14x |
| `dict.build_str.1` | 157.0 ns | 177.9 ns | 1.13x | 1.03x | 3.76x | 3.87x |
| `dict.build_str.100` | 4.43 us | 5.23 us | 1.18x | 1.08x | 2.17x | 2.34x |
| `dict.build_str.10k` | 555.36 us | 613.14 us | 1.10x | 1.33x | 1.39x | 1.84x |
| `dict.build_str.100k` | 6.67 ms | 8.13 ms | 1.22x | 1.19x | 1.03x | 1.22x |
| `dict.get_int.1` | 2.62 ms | 2.74 ms | 1.05x | 0.95x | 0.89x | 0.85x |
| `dict.get_int.100` | 2.97 ms | 3.15 ms | 1.06x | 1.01x | 1.00x | 1.01x |
| `dict.get_int.10k` | 3.11 ms | 3.78 ms | 1.21x | 1.14x | 0.99x | 1.14x |
| `dict.get_str.1` | 2.54 ms | 2.55 ms | 1.00x | 0.99x | 0.87x | 0.86x |
| `dict.get_str.100` | 3.33 ms | 3.72 ms | 1.12x | 1.04x | 1.01x | 1.06x |
| `dict.get_str.10k` | 3.59 ms | 3.63 ms | 1.01x | 0.98x | 0.91x | 0.90x |
| `dict.in_miss.1` | 4.15 ms | 4.59 ms | 1.11x | 1.10x | 1.48x | 1.62x |
| `dict.in_miss.100` | 4.46 ms | 4.99 ms | 1.12x | 1.07x | 1.28x | 1.36x |
| `dict.in_miss.10k` | 4.58 ms | 5.23 ms | 1.14x | 1.05x | 0.93x | 0.98x |
| `dict.get_default.1` | 4.85 ms | 5.02 ms | 1.03x | 1.00x | 1.35x | 1.35x |
| `dict.get_default.100` | 5.18 ms | 5.28 ms | 1.02x | 0.95x | 1.23x | 1.17x |
| `dict.get_default.10k` | 5.47 ms | 6.21 ms | 1.13x | 1.08x | 1.02x | 1.10x |
| `dict.set_overwrite.1` | 2.37 ms | 2.70 ms | 1.14x | 1.06x | 0.87x | 0.92x |
| `dict.set_overwrite.100` | 31.13 us | 31.84 us | 1.02x | 0.97x | 1.18x | 1.15x |
| `dict.set_overwrite.10k` | 490.1 ns | 530.3 ns | 1.08x | 1.02x | 1.25x | 1.27x |
| `dict.del_add.1` | 415.6 ns | 478.1 ns | 1.15x | 1.10x | 2.66x | 2.92x |
| `dict.del_add.100` | 11.42 us | 11.52 us | 1.01x | 0.93x | 2.56x | 2.39x |
| `dict.del_add.10k` | 1.28 ms | 1.40 ms | 1.10x | 1.19x | 1.74x | 2.08x |
| `dict.iter_keys.1` | 46.6 ns | 49.7 ns | 1.07x | 1.02x | 1.16x | 1.18x |
| `dict.iter_keys.100` | 1.11 us | 1.21 us | 1.10x | 1.01x | 0.97x | 0.98x |
| `dict.iter_keys.10k` | 104.81 us | 121.43 us | 1.16x | 1.03x | 0.90x | 0.93x |
| `dict.iter_keys.100k` | 1.05 ms | 1.17 ms | 1.11x | 1.03x | 0.86x | 0.88x |
| `dict.iter_values.100` | 1.23 us | 1.23 us | 1.01x | 1.00x | 0.96x | 0.96x |
| `dict.iter_values.10k` | 114.20 us | 127.56 us | 1.12x | 1.09x | 0.92x | 1.00x |
| `dict.iter_values.100k` | 1.14 ms | 1.27 ms | 1.11x | 1.04x | 0.64x | 0.66x |
| `dict.iter_items.100` | 4.20 us | 4.53 us | 1.08x | 1.06x | 2.53x | 2.68x |
| `dict.iter_items.10k` | 409.52 us | 422.04 us | 1.03x | 0.99x | 2.47x | 2.46x |
| `dict.iter_items.100k` | 4.34 ms | 4.69 ms | 1.08x | 1.06x | 2.01x | 2.14x |
| `dict.items_list.1` | 15.06 ms | 16.32 ms | 1.08x | 1.00x | 1.93x | 1.93x |
| `dict.items_list.100` | 2.52 ms | 2.68 ms | 1.06x | 0.94x | 2.56x | 2.41x |
| `dict.items_list.10k` | 3.49 ms | 3.74 ms | 1.07x | 1.02x | 1.99x | 2.03x |
| `dict.keys_list.1` | 11.41 ms | 13.23 ms | 1.16x | 1.06x | 1.74x | 1.86x |
| `dict.keys_list.100` | 422.35 us | 504.76 us | 1.20x | 1.18x | 1.50x | 1.77x |
| `dict.keys_list.10k` | 312.89 us | 327.71 us | 1.05x | 1.04x | 1.48x | 1.54x |
| `dict.compr.1` | 148.9 ns | 149.7 ns | 1.01x | 0.96x | 1.91x | 1.84x |
| `dict.compr.100` | 3.05 us | 3.55 us | 1.16x | 1.08x | 1.22x | 1.32x |
| `dict.compr.10k` | 393.96 us | 409.88 us | 1.04x | 1.32x | 0.90x | 1.19x |
| `dict.zip.1` | 22.54 ms | 23.14 ms | 1.03x | 0.94x | 1.47x | 1.38x |
| `dict.zip.100` | 1.77 ms | 2.12 ms | 1.20x | 1.11x | 0.81x | 0.89x |
| `dict.zip.10k` | 2.14 ms | 2.43 ms | 1.13x | 1.14x | 0.65x | 0.73x |
| `dict.fromkeys.1` | 20.19 ms | 21.21 ms | 1.05x | 0.93x | 2.03x | 1.89x |
| `dict.fromkeys.100` | 1.10 ms | 1.20 ms | 1.09x | 0.97x | 0.62x | 0.60x |
| `dict.fromkeys.10k` | 1.48 ms | 1.61 ms | 1.08x | 0.85x | 0.58x | 0.49x |
| `dict.copy.1` | 111.8 ns | 105.4 ns | 0.94x | 0.85x | 2.33x | 1.98x |
| `dict.copy.100` | 795.7 ns | 290.4 ns | 0.36x | 0.34x | 3.23x | 1.09x |
| `dict.copy.10k` | 120.49 us | 56.37 us | 0.47x | 0.42x | 5.96x | 2.52x |
| `dict.copy.100k` | 1.49 ms | 546.55 us | 0.37x | 0.38x | 1.19x | 0.45x |
| `dict.update.1` | 12.66 ms | 11.62 ms | 0.92x | 0.88x | 1.96x | 1.72x |
| `dict.update.100` | 801.60 us | 290.75 us | 0.36x | 0.34x | 3.31x | 1.12x |
| `dict.update.10k` | 1.20 ms | 594.53 us | 0.50x | 0.26x | 5.92x | 1.52x |
| `dict.merge_bar.1` | 12.36 ms | 14.13 ms | 1.14x | 1.06x | 2.18x | 2.30x |
| `dict.merge_bar.100` | 2.36 ms | 1.88 ms | 0.80x | 0.74x | 1.44x | 1.06x |
| `dict.merge_bar.10k` | 3.40 ms | 3.04 ms | 0.89x | 0.96x | 0.82x | 0.79x |
| `dict.setdefault.100` | 9.53 us | 10.29 us | 1.08x | 1.03x | 2.28x | 2.36x |
| `dict.setdefault.1k` | 89.60 us | 99.63 us | 1.11x | 1.03x | 2.36x | 2.43x |
| `dict.pop.1` | 16.86 ms | 16.70 ms | 0.99x | 0.90x | 2.25x | 2.03x |
| `dict.pop.100` | 4.76 ms | 4.32 ms | 0.91x | 0.87x | 1.57x | 1.37x |
| `dict.pop.10k` | 5.20 ms | 4.76 ms | 0.92x | 0.87x | 1.47x | 1.28x |
| `dict.nested_access.100k` | 2.50 ms | 3.00 ms | 1.20x | 1.10x | 0.73x | 0.80x |
| `dict.wordcount.100` | 7.69 us | 8.31 us | 1.08x | 1.03x | 2.09x | 2.15x |
| `dict.wordcount.10k` | 631.96 us | 639.59 us | 1.01x | 1.02x | 1.92x | 1.96x |
| `dict.len.100k` | 2.18 ms | 2.26 ms | 1.04x | 0.97x | 1.28x | 1.25x |

### set（36 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `set.literal5.100k` | 18.67 ms | 23.10 ms | 1.24x | 1.22x | 2.10x | 2.56x |
| `set.build.1` | 240.6 ns | 246.2 ns | 1.02x | 0.96x | 2.44x | 2.34x |
| `set.build.100` | 4.23 us | 5.19 us | 1.23x | 1.05x | 2.28x | 2.40x |
| `set.build.10k` | 469.15 us | 498.86 us | 1.06x | 1.01x | 1.34x | 1.35x |
| `set.build.100k` | 5.57 ms | 6.58 ms | 1.18x | 1.12x | 1.40x | 1.57x |
| `set.from_list.100` | 1.32 us | 1.48 us | 1.13x | 1.08x | 1.46x | 1.57x |
| `set.from_list.10k` | 184.01 us | 240.12 us | 1.30x | 1.24x | 0.51x | 0.64x |
| `set.from_list.100k` | 2.13 ms | 2.99 ms | 1.40x | 1.43x | 0.68x | 0.97x |
| `set.in_int.1` | 3.51 ms | 4.48 ms | 1.28x | 1.19x | 1.11x | 1.33x |
| `set.in_int.100` | 3.85 ms | 4.75 ms | 1.23x | 1.20x | 1.21x | 1.46x |
| `set.in_int.10k` | 4.23 ms | 5.16 ms | 1.22x | 1.07x | 1.25x | 1.33x |
| `set.in_miss.1` | 3.41 ms | 3.89 ms | 1.14x | 1.07x | 1.22x | 1.30x |
| `set.in_miss.100` | 3.62 ms | 4.58 ms | 1.26x | 1.13x | 1.30x | 1.46x |
| `set.in_miss.10k` | 3.81 ms | 3.91 ms | 1.03x | 1.02x | 1.26x | 1.29x |
| `set.in_str.100` | 4.08 ms | 4.50 ms | 1.10x | 0.95x | 1.24x | 1.18x |
| `set.in_str.10k` | 4.24 ms | 4.60 ms | 1.09x | 0.98x | 1.16x | 1.13x |
| `set.discard_half.100` | 3.11 ms | 3.25 ms | 1.05x | 1.02x | 1.71x | 1.75x |
| `set.discard_half.10k` | 3.50 ms | 3.69 ms | 1.05x | 1.02x | 1.11x | 1.14x |
| `set.iter.100` | 852.5 ns | 859.4 ns | 1.01x | 0.99x | 0.67x | 0.67x |
| `set.iter.10k` | 82.24 us | 91.54 us | 1.11x | 1.04x | 0.64x | 0.67x |
| `set.iter.100k` | 825.93 us | 856.53 us | 1.04x | 0.99x | 0.48x | 0.47x |
| `set.union.1` | 15.44 ms | 16.92 ms | 1.10x | 1.03x | 2.73x | 2.80x |
| `set.union.100` | 2.61 ms | 2.71 ms | 1.04x | 0.97x | 2.10x | 2.04x |
| `set.union.10k` | 2.90 ms | 3.64 ms | 1.26x | 0.96x | 0.71x | 0.68x |
| `set.intersection.1` | 16.10 ms | 16.25 ms | 1.01x | 0.99x | 2.79x | 2.75x |
| `set.intersection.100` | 1.81 ms | 2.02 ms | 1.12x | 1.05x | 2.18x | 2.29x |
| `set.intersection.10k` | 1.80 ms | 2.08 ms | 1.16x | 1.35x | 0.68x | 0.92x |
| `set.difference.1` | 14.76 ms | 17.46 ms | 1.18x | 1.10x | 3.01x | 3.32x |
| `set.difference.100` | 1.83 ms | 1.91 ms | 1.05x | 0.98x | 2.69x | 2.63x |
| `set.difference.10k` | 1.80 ms | 1.88 ms | 1.05x | 1.09x | 0.76x | 0.83x |
| `set.compr.100` | 3.15 us | 3.58 us | 1.14x | 1.08x | 1.89x | 2.03x |
| `set.compr.10k` | 343.81 us | 368.30 us | 1.07x | 1.02x | 0.90x | 0.91x |
| `set.dedupe.100` | 1.26 ms | 1.53 ms | 1.21x | 1.12x | 1.52x | 1.71x |
| `set.dedupe.10k` | 1.68 ms | 1.80 ms | 1.07x | 0.95x | 1.02x | 0.96x |
| `set.list.100` | 175.26 us | 178.73 us | 1.02x | 0.91x | 0.53x | 0.48x |
| `set.list.10k` | 77.96 us | 91.64 us | 1.18x | 1.15x | 0.36x | 0.41x |

### 迭代器与生成器（61 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `range.for.100` | 164.0 ns | 168.4 ns | 1.03x | 0.93x | 0.16x | 0.15x |
| `range.for.10k` | 9.44 us | 9.71 us | 1.03x | 0.91x | 0.08x | 0.07x |
| `range.for.100k` | 92.80 us | 101.30 us | 1.09x | 0.98x | 0.06x | 0.05x |
| `range.sum.100` | 100.4 ns | 101.5 ns | 1.01x | 0.95x | 0.28x | 0.27x |
| `range.sum.10k` | 204.9 ns | 217.6 ns | 1.06x | 1.02x | 0.00x | 0.00x |
| `range.sum.100k` | 205.9 ns | 215.8 ns | 1.05x | 0.97x | 0.00x | 0.00x |
| `range.index.100k` | 2.53 ms | 2.95 ms | 1.16x | 1.11x | 0.69x | 0.77x |
| `gen.func.100` | 3.24 us | 3.86 us | 1.19x | 1.19x | 2.17x | 2.59x |
| `gen.func.10k` | 252.96 us | 261.38 us | 1.03x | 0.93x | 1.57x | 1.46x |
| `gen.func.100k` | 2.52 ms | 2.89 ms | 1.15x | 1.00x | 1.56x | 1.57x |
| `gen.exp.100` | 3.34 us | 3.66 us | 1.09x | 1.06x | 1.63x | 1.72x |
| `gen.exp.10k` | 263.72 us | 288.35 us | 1.09x | 1.07x | 1.19x | 1.28x |
| `gen.exp.100k` | 3.07 ms | 3.17 ms | 1.03x | 0.94x | 0.89x | 0.84x |
| `gen.yield_from.100` | 8.43 us | 5.41 us | 0.64x | 0.62x | 5.48x | 3.37x |
| `gen.yield_from.10k` | 663.62 us | 404.43 us | 0.61x | 0.56x | 4.01x | 2.26x |
| `gen.yield_from.100k` | 7.41 ms | 4.17 ms | 0.56x | 0.51x | 4.37x | 2.24x |
| `gen.pipeline.100` | 4.69 us | 4.98 us | 1.06x | 0.97x | 1.95x | 1.89x |
| `gen.pipeline.10k` | 334.63 us | 340.36 us | 1.02x | 0.97x | 1.25x | 1.21x |
| `gen.pipeline.100k` | 3.32 ms | 3.59 ms | 1.08x | 1.04x | 1.22x | 1.26x |
| `gen.map_lambda.100` | 4.40 us | 5.37 us | 1.22x | 1.18x | 1.65x | 1.95x |
| `gen.map_lambda.10k` | 417.36 us | 473.82 us | 1.14x | 1.09x | 1.53x | 1.66x |
| `gen.map_lambda.100k` | 4.14 ms | 4.69 ms | 1.13x | 1.06x | 1.43x | 1.53x |
| `gen.filter_lambda.100` | 4.22 us | 5.26 us | 1.25x | 1.18x | 1.55x | 1.84x |
| `gen.filter_lambda.10k` | 397.15 us | 458.33 us | 1.15x | 1.10x | 1.56x | 1.72x |
| `gen.filter_lambda.100k` | 3.95 ms | 4.81 ms | 1.22x | 1.14x | 1.53x | 1.75x |
| `iter.next.100` | 2.45 us | 2.65 us | 1.08x | 0.99x | 1.34x | 1.33x |
| `iter.next.10k` | 233.37 us | 242.22 us | 1.04x | 0.90x | 1.11x | 1.00x |
| `iter.next.100k` | 2.31 ms | 2.70 ms | 1.17x | 1.11x | 0.86x | 0.95x |
| `iter.enumerate.100` | 4.67 us | 4.72 us | 1.01x | 0.88x | 2.59x | 2.29x |
| `iter.enumerate.10k` | 452.28 us | 484.25 us | 1.07x | 0.92x | 2.02x | 1.85x |
| `iter.enumerate.100k` | 4.50 ms | 4.81 ms | 1.07x | 0.97x | 1.52x | 1.47x |
| `iter.zip.100` | 5.27 us | 5.94 us | 1.13x | 1.06x | 2.77x | 2.93x |
| `iter.zip.10k` | 507.14 us | 569.48 us | 1.12x | 1.08x | 2.31x | 2.49x |
| `iter.zip.100k` | 5.36 ms | 6.35 ms | 1.18x | 1.03x | 1.91x | 1.96x |
| `iter.pairwise.100` | 7.79 us | 8.14 us | 1.04x | 0.99x | 3.01x | 2.96x |
| `iter.pairwise.10k` | 719.60 us | 743.25 us | 1.03x | 0.93x | 2.85x | 2.64x |
| `iter.pairwise.100k` | 7.85 ms | 7.57 ms | 0.96x | 0.92x | 2.08x | 1.92x |
| `itertools.chain.100` | 1.58 us | 1.84 us | 1.17x | 1.17x | 1.82x | 2.13x |
| `itertools.chain.10k` | 100.51 us | 118.64 us | 1.18x | 1.11x | 1.37x | 1.52x |
| `itertools.chain.100k` | 994.62 us | 1.07 ms | 1.08x | 1.06x | 1.25x | 1.32x |
| `itertools.accumulate.100` | 2.29 us | 1.23 us | 0.54x | 0.52x | 2.29x | 1.19x |
| `itertools.accumulate.10k` | 212.31 us | 108.02 us | 0.51x | 0.49x | 1.99x | 0.97x |
| `itertools.islice_count.100` | 1.58 us | 1.03 us | 0.65x | 0.61x | 2.98x | 1.82x |
| `itertools.islice_count.10k` | 129.70 us | 73.61 us | 0.57x | 0.53x | 1.81x | 0.96x |
| `itertools.islice_count.100k` | 1.29 ms | 726.77 us | 0.56x | 0.51x | 1.74x | 0.88x |
| `itertools.repeat.100` | 587.9 ns | 697.1 ns | 1.19x | 1.14x | 1.65x | 1.88x |
| `itertools.repeat.10k` | 41.86 us | 48.79 us | 1.17x | 1.15x | 1.75x | 2.01x |
| `itertools.repeat.100k` | 417.63 us | 474.82 us | 1.14x | 1.16x | 1.83x | 2.13x |
| `itertools.permutations.6` | 47.47 us | 53.38 us | 1.12x | 1.10x | 2.23x | 2.45x |
| `itertools.permutations.8` | 2.56 ms | 2.72 ms | 1.06x | 0.90x | 1.98x | 1.79x |
| `itertools.combinations.12` | 30.67 us | 37.29 us | 1.22x | 0.99x | 2.18x | 2.14x |
| `itertools.combinations.20` | 278.73 us | 324.72 us | 1.17x | 1.05x | 2.17x | 2.28x |
| `itertools.product.10` | 59.07 us | 65.73 us | 1.11x | 0.98x | 2.54x | 2.49x |
| `itertools.product.30` | 1.56 ms | 1.75 ms | 1.12x | 1.05x | 2.62x | 2.76x |
| `itertools.groupby.100` | 30.75 us | 33.41 us | 1.09x | 0.96x | 2.55x | 2.44x |
| `itertools.groupby.1k` | 292.71 us | 321.41 us | 1.10x | 0.95x | 2.35x | 2.22x |
| `iter.reversed.100` | 456.8 ns | 552.1 ns | 1.21x | 1.16x | 1.35x | 1.57x |
| `iter.reversed.10k` | 35.31 us | 40.47 us | 1.15x | 1.10x | 1.25x | 1.37x |
| `iter.reversed.100k` | 353.05 us | 421.95 us | 1.20x | 1.02x | 1.22x | 1.24x |
| `iter.starmap.100` | 6.32 us | 5.35 us | 0.85x | 0.77x | 2.20x | 1.69x |
| `iter.starmap.10k` | 599.71 us | 497.65 us | 0.83x | 0.75x | 1.99x | 1.49x |

### 函数调用（19 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `call.noargs.100k` | 3.19 ms | 3.70 ms | 1.16x | 1.09x | 1.59x | 1.73x |
| `call.args3.100k` | 4.24 ms | 4.58 ms | 1.08x | 0.97x | 1.07x | 1.04x |
| `call.kwargs.100k` | 6.31 ms | 6.50 ms | 1.03x | 0.88x | 1.36x | 1.19x |
| `call.default.100k` | 5.15 ms | 6.05 ms | 1.18x | 1.15x | 1.19x | 1.37x |
| `call.varargs.100k` | 7.23 ms | 7.93 ms | 1.10x | 0.96x | 1.64x | 1.58x |
| `call.varkw.100k` | 14.80 ms | 16.21 ms | 1.09x | 0.97x | 1.98x | 1.92x |
| `call.mixed.100k` | 17.51 ms | 19.14 ms | 1.09x | 1.00x | 2.07x | 2.06x |
| `call.lambda_inline.100k` | 6.01 ms | 6.30 ms | 1.05x | 0.98x | 0.93x | 0.91x |
| `call.lambda_precall.100k` | 2.86 ms | 3.07 ms | 1.07x | 1.04x | 0.86x | 0.89x |
| `call.closure.100k` | 3.04 ms | 3.25 ms | 1.07x | 1.01x | 0.89x | 0.90x |
| `call.closure2.100k` | 3.77 ms | 3.94 ms | 1.04x | 1.04x | 0.92x | 0.96x |
| `call.higher_order.100k` | 5.62 ms | 6.63 ms | 1.18x | 1.12x | 1.26x | 1.41x |
| `call.builtin_len.100k` | 2.48 ms | 2.65 ms | 1.07x | 1.06x | 1.43x | 1.53x |
| `call.builtin_isinstance.100k` | 3.81 ms | 4.24 ms | 1.11x | 0.98x | 1.81x | 1.78x |
| `call.from_list.100k` | 3.17 ms | 3.71 ms | 1.17x | 0.99x | 0.79x | 0.79x |
| `call.partial.100k` | 4.48 ms | 5.48 ms | 1.22x | 1.05x | 0.76x | 0.80x |
| `call.lru_cache_hit.100k` | 4.22 ms | 4.91 ms | 1.16x | 1.01x | 1.08x | 1.09x |
| `call.recursion_fib.20` | 537.81 us | 628.80 us | 1.17x | 1.06x | 1.33x | 1.42x |
| `call.recursion_fib.25` | 6.06 ms | 7.13 ms | 1.18x | 1.04x | 1.35x | 1.40x |

### 类与对象（37 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `class.create.100` | 13.58 us | 13.76 us | 1.01x | 0.94x | 2.11x | 1.98x |
| `class.create.10k` | 1.69 ms | 2.03 ms | 1.20x | 1.06x | 2.02x | 2.13x |
| `class.attr_get.100k` | 2.69 ms | 2.90 ms | 1.08x | 1.05x | 1.37x | 1.44x |
| `class.attr_set.100k` | 1.70 ms | 1.81 ms | 1.07x | 0.98x | 1.74x | 1.71x |
| `class.getattr.100k` | 4.55 ms | 5.36 ms | 1.18x | 1.14x | 1.72x | 1.96x |
| `class.setattr.100k` | 4.12 ms | 4.50 ms | 1.09x | 0.97x | 1.52x | 1.47x |
| `class.method_noargs.100k` | 4.14 ms | 4.43 ms | 1.07x | 1.05x | 1.48x | 1.55x |
| `class.method_args.100k` | 3.77 ms | 4.13 ms | 1.10x | 1.05x | 1.08x | 1.14x |
| `class.method_other.100k` | 5.73 ms | 6.03 ms | 1.05x | 1.00x | 1.62x | 1.61x |
| `class.property_get.100k` | 5.34 ms | 5.92 ms | 1.11x | 1.01x | 2.49x | 2.51x |
| `class.property_set.100k` | 7.80 ms | 8.58 ms | 1.10x | 1.04x | 1.96x | 2.04x |
| `class.slots_create.100` | 11.33 us | 12.03 us | 1.06x | 0.92x | 2.06x | 1.89x |
| `class.slots_create.10k` | 1.12 ms | 1.28 ms | 1.15x | 1.00x | 2.00x | 2.00x |
| `class.slots_get.100k` | 1.83 ms | 2.04 ms | 1.12x | 0.98x | 1.30x | 1.27x |
| `class.inherit_create_call.100` | 33.41 us | 39.88 us | 1.19x | 1.05x | 3.19x | 3.34x |
| `class.inherit_create_call.10k` | 3.24 ms | 3.44 ms | 1.06x | 1.01x | 2.85x | 2.87x |
| `class.inherit_super_call.100k` | 20.83 ms | 21.82 ms | 1.05x | 0.94x | 3.68x | 3.45x |
| `class.dunder_add.100k` | 22.58 ms | 25.93 ms | 1.15x | 0.96x | 2.15x | 2.06x |
| `class.dunder_getitem.100k` | 6.02 ms | 6.29 ms | 1.05x | 0.96x | 1.90x | 1.82x |
| `class.dunder_len.100k` | 5.56 ms | 6.05 ms | 1.09x | 1.04x | 1.42x | 1.47x |
| `class.dunder_iter.10k` | 5.06 ms | 6.16 ms | 1.22x | 1.08x | 5.60x | 6.07x |
| `class.dunder_repr.10k` | 2.67 ms | 2.78 ms | 1.04x | 0.97x | 1.98x | 1.92x |
| `class.dunder_str.10k` | 2.81 ms | 2.97 ms | 1.06x | 1.00x | 2.10x | 2.11x |
| `class.dunder_eq.100k` | 10.29 ms | 11.64 ms | 1.13x | 1.02x | 1.80x | 1.83x |
| `class.dunder_call.100k` | 5.49 ms | 5.53 ms | 1.01x | 0.96x | 1.11x | 1.07x |
| `class.dunder_contains.100k` | 7.64 ms | 8.40 ms | 1.10x | 1.04x | 1.59x | 1.65x |
| `class.classmethod.100k` | 9.99 ms | 9.79 ms | 0.98x | 0.85x | 1.96x | 1.68x |
| `class.staticmethod.100k` | 6.22 ms | 7.19 ms | 1.16x | 1.11x | 1.47x | 1.63x |
| `class.isinstance.100k` | 4.00 ms | 4.45 ms | 1.11x | 0.89x | 1.86x | 1.65x |
| `class.dataclass_create.100` | 25.72 us | 30.91 us | 1.20x | 1.09x | 1.60x | 1.74x |
| `class.dataclass_create.10k` | 2.53 ms | 2.71 ms | 1.07x | 0.90x | 1.55x | 1.40x |
| `class.dataclass_get.100k` | 1.82 ms | 1.95 ms | 1.08x | 0.95x | 1.27x | 1.20x |
| `class.namedtuple_create.100` | 66.48 us | 73.92 us | 1.11x | 0.85x | 2.52x | 2.14x |
| `class.namedtuple_create.10k` | 6.61 ms | 6.93 ms | 1.05x | 0.99x | 2.49x | 2.46x |
| `class.namedtuple_get.100k` | 1.84 ms | 1.88 ms | 1.02x | 0.95x | 0.93x | 0.88x |
| `class.bind_and_call.100k` | 4.13 ms | 4.61 ms | 1.11x | 1.13x | 1.48x | 1.67x |
| `class.bound_method.100k` | 3.97 ms | 4.43 ms | 1.11x | 1.03x | 1.46x | 1.50x |

### 变量访问（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `var.local.100k` | 425.18 us | 464.01 us | 1.09x | 1.07x | 0.17x | 0.18x |
| `var.global_read.100k` | 456.59 us | 480.11 us | 1.05x | 0.97x | 0.36x | 0.35x |
| `var.global_write.100k` | 1.34 ms | 1.49 ms | 1.12x | 0.96x | 0.80x | 0.77x |
| `var.module_attr.100k` | 3.24 ms | 4.21 ms | 1.30x | 1.24x | 1.52x | 1.88x |

### 控制流与异常（21 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `flow.while.100k` | 1.34 ms | 1.40 ms | 1.04x | 1.03x | 0.69x | 0.72x |
| `flow.for_pass.100k` | 56.38 us | 107.21 us | 1.90x | 1.77x | 0.10x | 0.18x |
| `flow.if_elif8.100k` | 1.20 ms | 1.33 ms | 1.11x | 1.05x | 0.34x | 0.35x |
| `flow.ternary.100k` | 553.27 us | 607.49 us | 1.10x | 1.03x | 0.29x | 0.30x |
| `flow.short_circuit.100k` | 468.39 us | 501.46 us | 1.07x | 0.96x | 0.24x | 0.23x |
| `flow.chained_cmp.100k` | 2.75 ms | 3.21 ms | 1.17x | 1.12x | 1.18x | 1.33x |
| `flow.break_continue.100k` | 1.66 ms | 1.95 ms | 1.17x | 1.04x | 0.92x | 0.96x |
| `flow.nested_loop.100x1k` | 98.48 us | 107.65 us | 1.09x | 0.97x | 0.10x | 0.10x |
| `exc.try_no_exc.100k` | 1.44 ms | 1.61 ms | 1.12x | 0.99x | 1.17x | 1.15x |
| `exc.try_finally.100k` | 1.42 ms | 1.68 ms | 1.18x | 1.03x | 1.15x | 1.19x |
| `exc.try_else.100k` | 1.68 ms | 1.86 ms | 1.11x | 1.01x | 1.21x | 1.22x |
| `exc.raise_valueerror.10k` | 4.29 ms | 4.64 ms | 1.08x | 0.94x | 5.03x | 4.73x |
| `exc.zero_division.10k` | 2.31 ms | 2.58 ms | 1.11x | 1.01x | 2.22x | 2.25x |
| `exc.keyerror.10k` | 3.66 ms | 3.64 ms | 1.00x | 0.85x | 4.30x | 3.65x |
| `exc.indexerror.10k` | 2.37 ms | 2.58 ms | 1.09x | 0.97x | 2.60x | 2.52x |
| `exc.typeerror.10k` | 4.27 ms | 4.94 ms | 1.16x | 1.04x | 2.19x | 2.27x |
| `exc.raise_custom.10k` | 4.25 ms | 4.51 ms | 1.06x | 0.95x | 3.87x | 3.67x |
| `exc.exc_args.10k` | 4.94 ms | 5.11 ms | 1.03x | 1.00x | 4.98x | 4.99x |
| `exc.with_class.100k` | 8.88 ms | 9.86 ms | 1.11x | 1.01x | 2.00x | 2.02x |
| `exc.with_contextmanager.10k` | 40.06 ms | 11.70 ms | 0.29x | 0.28x | 7.67x | 2.14x |
| `exc.assert.100k` | 1.26 ms | 1.39 ms | 1.10x | 1.03x | 1.27x | 1.30x |

### collections（12 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `deque.push_popleft.100` | 3.88 us | 4.14 us | 1.07x | 1.03x | 1.48x | 1.52x |
| `deque.push_popleft.10k` | 371.59 us | 394.75 us | 1.06x | 1.05x | 1.34x | 1.40x |
| `deque.push_popleft.100k` | 3.75 ms | 4.08 ms | 1.09x | 1.00x | 1.15x | 1.16x |
| `deque.append.100` | 3.21 us | 3.49 us | 1.09x | 1.04x | 2.28x | 2.36x |
| `deque.append.10k` | 278.64 us | 284.65 us | 1.02x | 1.01x | 1.56x | 1.57x |
| `deque.append.100k` | 2.62 ms | 2.74 ms | 1.05x | 1.05x | 1.20x | 1.26x |
| `defaultdict.group.100` | 12.40 us | 13.22 us | 1.07x | 0.91x | 2.97x | 2.70x |
| `defaultdict.group.10k` | 511.33 us | 565.13 us | 1.11x | 1.01x | 1.52x | 1.53x |
| `counter.count.100` | 4.44 us | 5.09 us | 1.14x | 0.93x | 1.74x | 1.62x |
| `counter.count.10k` | 238.13 us | 247.76 us | 1.04x | 0.96x | 1.19x | 1.15x |
| `counter.most_common.100` | 10.84 us | 5.80 us | 0.53x | 0.48x | 1.78x | 0.86x |
| `counter.most_common.10k` | 263.16 us | 252.54 us | 0.96x | 0.92x | 1.22x | 1.13x |

### heapq/bisect（14 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `heapq.push_pop.100` | 8.06 us | 8.67 us | 1.08x | 0.79x | 0.89x | 0.70x |
| `heapq.push_pop.1k` | 125.75 us | 143.31 us | 1.14x | 1.02x | 0.88x | 0.89x |
| `heapq.push_pop.10k` | 1.65 ms | 1.78 ms | 1.08x | 1.05x | 0.86x | 0.90x |
| `heapq.heapify.100` | 870.9 ns | 914.5 ns | 1.05x | 1.02x | 0.81x | 0.83x |
| `heapq.heapify.1k` | 7.16 us | 7.49 us | 1.05x | 0.97x | 0.65x | 0.63x |
| `heapq.heapify.10k` | 126.82 us | 153.66 us | 1.21x | 1.08x | 0.70x | 0.75x |
| `heapq.nlargest10.100` | 13.20 us | 14.85 us | 1.12x | 1.00x | 3.66x | 3.64x |
| `heapq.nlargest10.1k` | 32.15 us | 37.86 us | 1.18x | 1.12x | 2.35x | 2.64x |
| `heapq.nlargest10.10k` | 166.38 us | 188.13 us | 1.13x | 1.09x | 1.67x | 1.82x |
| `bisect.insort.100` | 6.91 us | 7.59 us | 1.10x | 1.03x | 1.41x | 1.46x |
| `bisect.insort.1k` | 141.08 us | 154.99 us | 1.10x | 1.01x | 1.02x | 1.03x |
| `bisect.insort.10k` | 4.88 ms | 5.44 ms | 1.12x | 0.98x | 0.87x | 0.85x |
| `bisect.bisect_left.1k` | 798.28 us | 864.53 us | 1.08x | 0.95x | 0.72x | 0.69x |
| `bisect.bisect_left.10k` | 1.05 ms | 1.18 ms | 1.13x | 1.08x | 0.67x | 0.73x |

### array/struct（15 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `array.build_int.100` | 1.38 us | 1.45 us | 1.05x | 0.96x | 1.08x | 1.03x |
| `array.build_int.10k` | 107.62 us | 129.85 us | 1.21x | 1.08x | 0.97x | 1.05x |
| `array.build_int.100k` | 998.65 us | 1.18 ms | 1.18x | 1.07x | 0.86x | 0.92x |
| `array.build_float.100` | 1.18 us | 1.22 us | 1.03x | 0.97x | 0.94x | 0.90x |
| `array.build_float.10k` | 87.26 us | 98.88 us | 1.13x | 1.05x | 0.81x | 0.85x |
| `array.build_float.100k` | 827.26 us | 926.03 us | 1.12x | 1.16x | 0.65x | 0.75x |
| `array.iter.100` | 3.48 us | 3.89 us | 1.12x | 1.03x | 1.48x | 1.52x |
| `array.iter.10k` | 305.28 us | 321.95 us | 1.05x | 1.02x | 1.27x | 1.30x |
| `array.iter.100k` | 2.97 ms | 3.41 ms | 1.15x | 1.16x | 0.96x | 1.11x |
| `array.index.100k` | 2.39 ms | 2.59 ms | 1.08x | 1.00x | 0.98x | 0.98x |
| `array.store.100` | 2.73 us | 3.43 us | 1.26x | 1.15x | 1.15x | 1.33x |
| `array.store.10k` | 252.56 us | 294.01 us | 1.16x | 1.05x | 1.11x | 1.18x |
| `array.store.100k` | 2.42 ms | 2.81 ms | 1.16x | 1.07x | 0.91x | 0.97x |
| `struct.pack.100k` | 25.87 ms | 26.45 ms | 1.02x | 1.01x | 3.60x | 3.63x |
| `struct.unpack.100k` | 14.96 ms | 16.65 ms | 1.11x | 1.06x | 3.20x | 3.41x |

### datetime（6 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `datetime.strftime.10k` | 14.85 ms | 16.69 ms | 1.12x | 1.04x | 1.26x | 1.31x |
| `datetime.strptime.1k` | 5.64 ms | 5.36 ms | 0.95x | 0.90x | 1.81x | 1.63x |
| `datetime.add_timedelta.100k` | 7.91 ms | 8.91 ms | 1.13x | 0.97x | 1.73x | 1.68x |
| `datetime.diff.100k` | 7.18 ms | 7.62 ms | 1.06x | 0.94x | 1.64x | 1.54x |
| `datetime.fromisoformat.10k` | 846.84 us | 960.17 us | 1.13x | 1.01x | 1.21x | 1.22x |
| `datetime.isoformat.100k` | 28.08 ms | 30.59 ms | 1.09x | 1.01x | 0.91x | 0.91x |

### decimal（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `decimal.add.10k` | 1.16 ms | 1.32 ms | 1.13x | 0.98x | 1.28x | 1.25x |
| `decimal.mul.10k` | 1.28 ms | 1.34 ms | 1.05x | 0.83x | 1.46x | 1.20x |
| `decimal.div.10k` | 4.51 ms | 5.16 ms | 1.14x | 0.95x | 4.08x | 3.87x |
| `fraction.add.1k` | 777.52 us | 938.15 us | 1.21x | 1.03x | 2.91x | 2.99x |

### hashlib（6 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `hashlib.sha256.1k` | 4.66 us | 5.66 us | 1.22x | 1.06x | 5.45x | 5.76x |
| `hashlib.sha256.100k` | 265.60 us | 286.84 us | 1.08x | 0.97x | 5.80x | 5.62x |
| `hashlib.md5.1k` | 3.74 us | 4.42 us | 1.18x | 1.12x | 2.67x | 3.00x |
| `hashlib.md5.100k` | 196.46 us | 196.54 us | 1.00x | 0.82x | 1.96x | 1.60x |
| `hashlib.sha1.1k` | 3.80 us | 4.11 us | 1.08x | 0.97x | 4.60x | 4.46x |
| `hashlib.sha1.100k` | 194.04 us | 202.65 us | 1.04x | 0.96x | 4.77x | 4.60x |

### base64（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `base64.encode.1k` | 629.0 ns | 632.3 ns | 1.01x | 0.98x | 1.11x | 1.09x |
| `base64.encode.100k` | 18.34 us | 20.55 us | 1.12x | 1.09x | 0.54x | 0.59x |
| `base64.decode.1k` | 669.8 ns | 707.0 ns | 1.06x | 0.98x | 0.90x | 0.89x |
| `base64.decode.100k` | 16.96 us | 17.88 us | 1.05x | 0.97x | 0.44x | 0.43x |

### zlib（6 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `zlib.compress.1k` | 5.05 us | 5.60 us | 1.11x | 0.95x | 0.87x | 0.83x |
| `zlib.compress.100k` | 132.34 us | 151.50 us | 1.14x | 1.09x | 1.50x | 1.63x |
| `zlib.decompress.1k` | 2.37 us | 2.40 us | 1.01x | 0.93x | 3.21x | 2.98x |
| `zlib.decompress.100k` | 56.21 us | 66.23 us | 1.18x | 1.00x | 2.98x | 2.97x |
| `zlib.crc32.1k` | 142.4 ns | 154.2 ns | 1.08x | 0.99x | 0.92x | 0.91x |
| `zlib.crc32.100k` | 2.94 us | 3.14 us | 1.07x | 0.96x | 0.50x | 0.48x |

### random（5 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `random.random.100k` | 5.19 ms | 5.66 ms | 1.09x | 0.98x | 1.32x | 1.29x |
| `random.randint.100k` | 5.77 ms | 6.33 ms | 1.10x | 1.04x | 0.48x | 0.50x |
| `random.shuffle.1k` | 314.78 us | 387.13 us | 1.23x | 1.17x | 0.03x | 0.04x |
| `random.shuffle.10k` | 3.11 ms | 3.36 ms | 1.08x | 1.03x | 0.03x | 0.03x |
| `random.choice.10k` | 507.56 us | 542.39 us | 1.07x | 0.97x | 0.39x | 0.38x |

### statistics（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `statistics.mean.1k` | 62.21 us | 66.31 us | 1.07x | 1.01x | 0.03x | 0.03x |
| `statistics.mean.100k` | 5.95 ms | 6.85 ms | 1.15x | 1.02x | 0.03x | 0.03x |
| `statistics.median.1k` | 550.18 us | 612.35 us | 1.11x | 1.01x | 1.63x | 1.64x |
| `statistics.median.100k` | 100.55 ms | 116.00 ms | 1.15x | 1.04x | 0.95x | 0.99x |

### csv/copy/io（17 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `csv.writerows.100` | 58.66 us | 62.86 us | 1.07x | 0.92x | 2.70x | 2.50x |
| `csv.writerows.10k` | 6.80 ms | 7.96 ms | 1.17x | 1.21x | 2.48x | 3.01x |
| `csv.reader.100` | 36.78 us | 42.83 us | 1.16x | 1.08x | 2.37x | 2.55x |
| `csv.reader.10k` | 4.06 ms | 4.46 ms | 1.10x | 1.02x | 2.45x | 2.51x |
| `copy.copy_list.100` | 569.1 ns | 580.0 ns | 1.02x | 0.88x | 3.07x | 2.69x |
| `copy.copy_list.10k` | 9.07 us | 10.51 us | 1.16x | 0.95x | 0.70x | 0.66x |
| `copy.copy_list.100k` | 109.78 us | 140.65 us | 1.28x | 1.16x | 0.41x | 0.47x |
| `copy.deepcopy_list.100` | 228.06 us | 247.07 us | 1.08x | 1.02x | 1.68x | 1.70x |
| `copy.deepcopy_list.10k` | 24.45 ms | 30.21 ms | 1.24x | 1.14x | 1.60x | 1.82x |
| `copy.deepcopy_records.100` | 221.79 us | 250.34 us | 1.13x | 0.97x | 1.90x | 1.85x |
| `copy.deepcopy_records.10k` | 25.02 ms | 25.42 ms | 1.02x | 0.88x | 1.96x | 1.73x |
| `io.stringio_write.100` | 8.02 us | 9.45 us | 1.18x | 1.06x | 2.38x | 2.51x |
| `io.stringio_write.10k` | 938.93 us | 983.60 us | 1.05x | 1.19x | 1.30x | 1.55x |
| `io.bytesio_write.100` | 4.57 us | 4.70 us | 1.03x | 1.01x | 1.12x | 1.13x |
| `io.bytesio_write.10k` | 437.55 us | 445.95 us | 1.02x | 1.29x | 1.25x | 1.61x |
| `io.stringio_iter.100` | 11.40 us | 13.32 us | 1.17x | 1.14x | 0.97x | 1.10x |
| `io.stringio_iter.1k` | 118.05 us | 125.76 us | 1.07x | 0.96x | 1.06x | 1.02x |

### JSON（37 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `json.dumps_ints.100` | 2.85 us | 3.16 us | 1.11x | 0.98x | 0.77x | 0.76x |
| `json.dumps_ints.10k` | 155.82 us | 163.92 us | 1.05x | 1.06x | 0.72x | 0.76x |
| `json.dumps_ints.100k` | 1.66 ms | 1.77 ms | 1.07x | 0.95x | 0.70x | 0.67x |
| `json.loads_ints.100` | 2.24 us | 2.56 us | 1.14x | 1.06x | 0.54x | 0.57x |
| `json.loads_ints.10k` | 163.62 us | 172.15 us | 1.05x | 0.91x | 0.45x | 0.41x |
| `json.loads_ints.100k` | 1.70 ms | 1.74 ms | 1.03x | 1.00x | 0.37x | 0.37x |
| `json.dumps_floats.10k` | 499.29 us | 532.38 us | 1.07x | 1.05x | 0.17x | 0.18x |
| `json.dumps_floats.100k` | 4.92 ms | 5.11 ms | 1.04x | 0.95x | 0.16x | 0.15x |
| `json.loads_floats.10k` | 259.17 us | 284.62 us | 1.10x | 1.02x | 0.14x | 0.15x |
| `json.loads_floats.100k` | 2.79 ms | 2.96 ms | 1.06x | 1.04x | 0.15x | 0.16x |
| `json.dumps_strs.100` | 3.26 us | 3.42 us | 1.05x | 0.95x | 0.93x | 0.88x |
| `json.dumps_strs.10k` | 196.40 us | 218.91 us | 1.11x | 0.94x | 1.08x | 1.02x |
| `json.loads_strs.100` | 3.65 us | 4.45 us | 1.22x | 1.12x | 1.09x | 1.22x |
| `json.loads_strs.10k` | 409.66 us | 417.64 us | 1.02x | 0.94x | 1.77x | 1.67x |
| `json.dumps_records.100` | 29.57 us | 32.76 us | 1.11x | 1.08x | 0.58x | 0.63x |
| `json.dumps_records.10k` | 3.09 ms | 3.39 ms | 1.10x | 1.06x | 0.57x | 0.60x |
| `json.loads_records.100` | 42.06 us | 47.05 us | 1.12x | 0.95x | 0.87x | 0.83x |
| `json.loads_records.10k` | 5.23 ms | 5.18 ms | 0.99x | 0.89x | 0.88x | 0.78x |
| `json.dumps_dict.100` | 4.06 us | 4.89 us | 1.21x | 1.06x | 0.69x | 0.74x |
| `json.dumps_dict.10k` | 274.98 us | 341.29 us | 1.24x | 1.10x | 0.66x | 0.73x |
| `json.dumps_dict.100k` | 3.12 ms | 3.91 ms | 1.25x | 1.16x | 0.56x | 0.65x |
| `json.loads_dict.100` | 7.20 us | 8.67 us | 1.20x | 1.12x | 0.71x | 0.79x |
| `json.loads_dict.10k` | 742.60 us | 839.96 us | 1.13x | 1.05x | 0.59x | 0.62x |
| `json.loads_dict.100k` | 8.51 ms | 8.63 ms | 1.01x | 1.07x | 0.39x | 0.42x |
| `json.dumps_cjk_text.1k` | 4.53 us | 5.39 us | 1.19x | 1.15x | 1.10x | 1.26x |
| `json.dumps_cjk_text.10k` | 37.06 us | 41.13 us | 1.11x | 1.11x | 1.09x | 1.21x |
| `json.loads_cjk_text.1k` | 3.12 us | 3.28 us | 1.05x | 1.02x | 0.33x | 0.34x |
| `json.loads_cjk_text.10k` | 27.17 us | 28.74 us | 1.06x | 0.99x | 0.15x | 0.14x |
| `json.dumps_ascii_text.1k` | 1.92 us | 2.03 us | 1.06x | 0.97x | 1.02x | 0.98x |
| `json.dumps_ascii_text.100k` | 78.37 us | 73.02 us | 0.93x | 0.85x | 0.64x | 0.54x |
| `json.loads_ascii_text.1k` | 800.6 ns | 880.6 ns | 1.10x | 1.06x | 0.62x | 0.66x |
| `json.loads_ascii_text.100k` | 36.61 us | 36.21 us | 0.99x | 0.90x | 0.64x | 0.57x |
| `json.dumps_indent_records.100` | 44.08 us | 46.93 us | 1.06x | 1.06x | 0.81x | 0.86x |
| `json.dumps_indent_records.10k` | 4.72 ms | 5.19 ms | 1.10x | 1.04x | 0.81x | 0.85x |
| `json.dumps_sortkeys_dict.10k` | 1.62 ms | 1.69 ms | 1.04x | 0.98x | 1.44x | 1.42x |
| `json.roundtrip_records.100` | 72.79 us | 74.87 us | 1.03x | 0.98x | 0.73x | 0.72x |
| `json.roundtrip_records.10k` | 8.22 ms | 9.57 ms | 1.16x | 0.97x | 0.73x | 0.71x |

### 序列化（37 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `ser.dumps_ints.10k` | 80.68 us | 89.17 us | 1.11x | 1.03x | 0.84x | 0.87x |
| `ser.dumps_ints.100k` | 796.13 us | 901.96 us | 1.13x | 0.99x | 0.77x | 0.76x |
| `ser.loads_ints.10k` | 62.79 us | 73.88 us | 1.18x | 1.12x | 0.56x | 0.63x |
| `ser.loads_ints.100k` | 677.42 us | 812.12 us | 1.20x | 0.88x | 0.51x | 0.44x |
| `ser.dumps_floats.100k` | 588.04 us | 680.17 us | 1.16x | 1.05x | 0.37x | 0.38x |
| `ser.loads_floats.100k` | 534.47 us | 668.61 us | 1.25x | 0.87x | 0.24x | 0.21x |
| `ser.dumps_strs.10k` | 120.45 us | 140.73 us | 1.17x | 1.33x | 0.23x | 0.30x |
| `ser.loads_strs.10k` | 269.11 us | 286.03 us | 1.06x | 0.99x | 1.12x | 1.11x |
| `ser.dumps_dict.10k` | 212.82 us | 252.04 us | 1.18x | 1.14x | 0.35x | 0.39x |
| `ser.dumps_dict.100k` | 2.33 ms | 2.44 ms | 1.05x | 1.06x | 0.24x | 0.25x |
| `ser.loads_dict.10k` | 602.64 us | 637.01 us | 1.06x | 1.15x | 0.72x | 0.82x |
| `ser.loads_dict.100k` | 6.97 ms | 8.26 ms | 1.18x | 1.17x | 0.58x | 0.67x |
| `ser.dumps_bytes.65k` | 10.07 us | 10.34 us | 1.03x | 0.95x | 6.13x | 5.84x |
| `ser.dumps_bytes.1M` | 69.27 us | 79.70 us | 1.15x | 1.33x | 0.25x | 0.33x |
| `ser.loads_bytes.65k` | 10.29 us | 10.79 us | 1.05x | 0.92x | 6.61x | 6.10x |
| `ser.loads_bytes.1M` | 75.77 us | 86.99 us | 1.15x | 1.01x | 2.19x | 2.21x |
| `ser.dumps_records.1k` | 178.43 us | 182.34 us | 1.02x | 0.93x | 0.67x | 0.62x |
| `ser.dumps_records.10k` | 2.00 ms | 1.95 ms | 0.97x | 1.00x | 0.53x | 0.53x |
| `ser.loads_records.1k` | 421.98 us | 494.59 us | 1.17x | 1.11x | 1.59x | 1.77x |
| `ser.loads_records.10k` | 4.16 ms | 4.69 ms | 1.13x | 1.07x | 1.02x | 1.10x |
| `ser.dumps_tuple.100k` | 804.04 us | 887.40 us | 1.10x | 1.27x | 0.70x | 0.89x |
| `ser.loads_tuple.100k` | 800.37 us | 881.72 us | 1.10x | 1.02x | 0.43x | 0.44x |
| `ser.dumps_bigints.1k` | 33.01 us | 34.04 us | 1.03x | 0.92x | 0.99x | 0.92x |
| `ser.loads_bigints.1k` | 36.15 us | 44.97 us | 1.24x | 1.17x | 1.28x | 1.50x |
| `ser.dumps_smalllists.10k` | 499.53 us | 538.75 us | 1.08x | 0.90x | 0.72x | 0.65x |
| `ser.loads_smalllists.10k` | 819.96 us | 904.24 us | 1.10x | 1.01x | 0.74x | 0.74x |
| `ser.dumps_instances.1k` | 188.04 us | 200.03 us | 1.06x | 0.97x | 0.41x | 0.39x |
| `ser.dumps_instances.10k` | 1.92 ms | 2.16 ms | 1.13x | 1.03x | 0.31x | 0.32x |
| `ser.loads_instances.1k` | 299.12 us | 349.48 us | 1.17x | 1.16x | 1.87x | 2.18x |
| `ser.loads_instances.10k` | 3.15 ms | 3.09 ms | 0.98x | 0.80x | 1.28x | 1.02x |
| `ser.dumps_small` | 462.5 ns | 547.9 ns | 1.18x | 1.09x | 0.69x | 0.76x |
| `ser.loads_small` | 702.1 ns | 696.2 ns | 0.99x | 0.94x | 1.17x | 1.10x |
| `ser.dumps_deep200` | 3.78 us | 4.26 us | 1.13x | 0.97x | 0.65x | 0.63x |
| `ser.loads_deep200` | 8.21 us | 8.53 us | 1.04x | 0.97x | 0.77x | 0.75x |
| `ser.roundtrip_records.1k` | 583.34 us | 632.65 us | 1.08x | 0.91x | 1.08x | 0.98x |
| `ser.roundtrip_records.10k` | 6.29 ms | 6.57 ms | 1.05x | 1.02x | 0.74x | 0.76x |
| `ser.roundtrip_bytes.1M` | 166.45 us | 208.15 us | 1.25x | 0.71x | 0.53x | 0.38x |

### 文件IO（14 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `file.write_text.1k` | 358.87 us | 393.17 us | 1.10x | 0.92x | 1.39x | 1.28x |
| `file.write_text.10k` | 2.11 ms | 1.96 ms | 0.93x | 0.79x | 1.80x | 1.41x |
| `file.read_text.1k` | 152.42 us | 126.50 us | 0.83x | 1.47x | 1.55x | 2.29x |
| `file.read_text.10k` | 1.09 ms | 626.49 us | 0.57x | 0.59x | 1.46x | 0.86x |
| `file.readlines.1k` | 168.08 us | 175.90 us | 1.05x | 0.94x | 1.12x | 1.05x |
| `file.readlines.10k` | 1.24 ms | 1.34 ms | 1.08x | 1.12x | 0.75x | 0.84x |
| `file.write_bin.1k` | 181.27 us | 239.63 us | 1.32x | 1.22x | 0.87x | 1.05x |
| `file.write_bin.10k` | 469.36 us | 499.74 us | 1.06x | 0.95x | 1.02x | 0.96x |
| `file.read_bin.1k` | 53.28 us | 58.41 us | 1.10x | 1.05x | 1.11x | 1.17x |
| `file.read_bin.10k` | 178.98 us | 153.15 us | 0.86x | 0.88x | 1.83x | 1.61x |
| `file.iter_lines.1k` | 159.37 us | 183.32 us | 1.15x | 0.92x | 1.11x | 1.03x |
| `file.iter_lines.10k` | 1.22 ms | 1.34 ms | 1.09x | 1.01x | 0.76x | 0.77x |
| `file.print_to_file.1k` | 731.15 us | 773.06 us | 1.06x | 0.95x | 1.05x | 1.00x |
| `file.print_to_file.10k` | 5.03 ms | 7.26 ms | 1.44x | 1.18x | 0.92x | 1.09x |

### 多线程（43 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `thread.spawn_join.1` | 2.04 ms | 2.12 ms | 1.04x | — | 25.7x | — |
| `thread.spawn_join.10` | 4.92 ms | 4.89 ms | 0.99x | — | 7.17x | — |
| `thread.spawn_join.100` | 61.04 ms | 59.78 ms | 0.98x | — | 8.71x | — |
| `thread.spawn_join_seq.1` | 1.99 ms | 2.18 ms | 1.10x | — | 24.6x | — |
| `thread.spawn_join_seq.10` | 20.79 ms | 21.84 ms | 1.05x | — | 26.9x | — |
| `thread.spawn_join_seq.100` | 209.55 ms | 218.50 ms | 1.04x | — | 26.3x | — |
| `thread.spawn_join_args.1` | 2.07 ms | 2.13 ms | 1.03x | — | 25.6x | — |
| `thread.spawn_join_args.10` | 5.00 ms | 5.02 ms | 1.00x | — | 7.17x | — |
| `thread.spawn_join_args.100` | 62.59 ms | 60.85 ms | 0.97x | — | 8.85x | — |
| `thread.cpu_parallel.1` | 2.54 ms | 2.77 ms | 1.09x | — | 0.53x | — |
| `thread.cpu_parallel.2` | 3.35 ms | 3.28 ms | 0.98x | — | 0.35x | — |
| `thread.cpu_parallel.4` | 4.30 ms | 4.32 ms | 1.01x | — | 0.22x | — |
| `thread.cpu_parallel.8` | 5.70 ms | 5.78 ms | 1.01x | — | 0.15x | — |
| `thread.cpu_pool.1` | 627.57 us | 675.98 us | 1.08x | — | 0.14x | — |
| `thread.cpu_pool.2` | 818.75 us | 886.71 us | 1.08x | — | 0.09x | — |
| `thread.cpu_pool.4` | 1.23 ms | 1.22 ms | 0.99x | — | 0.07x | — |
| `thread.cpu_pool.8` | 1.45 ms | 1.43 ms | 0.99x | — | 0.04x | — |
| `thread.channel_copy.int.1000msgs` | 834.21 us | 869.43 us | 1.04x | — | 0.82x | — |
| `thread.channel_copy.str1k.100msgs` | 182.63 us | 170.28 us | 0.93x | — | 1.20x | — |
| `thread.channel_copy.bytes64k.20msgs` | 377.17 us | 366.73 us | 0.97x | — | 0.53x | — |
| `thread.channel_copy.list10k.20msgs` | 2.45 ms | 2.80 ms | 1.14x | — | 0.52x | — |
| `thread.channel_copy.dict10k.20msgs` | 13.74 ms | 14.39 ms | 1.05x | — | 0.47x | — |
| `thread.channel_copy.recs1k.10msgs` | 5.61 ms | 5.41 ms | 0.96x | — | 0.91x | — |
| `thread.sharedq_enq.1k.1000msgs` | 79.23 us | 91.65 us | 1.16x | — | 0.35x | — |
| `thread.sharedq_deq.1k.1000msgs` | 105.94 us | 132.53 us | 1.25x | — | 1.30x | — |
| `thread.sharedq_bytes.1k.1000msgs` | 519.76 us | 545.52 us | 1.05x | — | 0.60x | — |
| `thread.sharedq_nowait_bytes.1k.1000msgs` | 513.62 us | 563.18 us | 1.10x | — | 1.04x | — |
| `thread.sharedq_enq.65k.20msgs` | 62.17 us | 110.64 us | 1.78x | — | 12.5x | — |
| `thread.sharedq_deq.65k.20msgs` | 72.87 us | 88.17 us | 1.21x | — | 38.9x | — |
| `thread.sharedq_bytes.65k.20msgs` | 364.03 us | 392.61 us | 1.08x | — | 8.70x | — |
| `thread.sharedq_nowait_bytes.65k.20msgs` | 356.91 us | 354.07 us | 0.99x | — | 10.2x | — |
| `thread.sharedq_enq.1M.5msgs` | 427.75 us | 457.21 us | 1.07x | — | 198x | — |
| `thread.sharedq_deq.1M.5msgs` | 224.01 us | 249.18 us | 1.11x | — | 323x | — |
| `thread.sharedq_bytes.1M.5msgs` | 1.34 ms | 1.34 ms | 1.00x | — | 40.6x | — |
| `thread.sharedq_nowait_bytes.1M.5msgs` | 1.05 ms | 1.15 ms | 1.10x | — | 30.3x | — |
| `thread.result_copy.bytes64k` | 2.16 ms | 2.31 ms | 1.07x | — | 15.1x | — |
| `thread.result_copy.list10k` | 2.41 ms | 2.66 ms | 1.11x | — | 4.34x | — |
| `thread.result_copy.recs1k` | 3.36 ms | 3.95 ms | 1.17x | — | 2.44x | — |
| `thread.shared_array_write.1` | 3.56 ms | 4.08 ms | 1.14x | — | 1.52x | — |
| `thread.shared_array_write.4` | 1.80 ms | 1.91 ms | 1.06x | — | 0.73x | — |
| `thread.shared_array_read.1` | 3.02 ms | 3.67 ms | 1.22x | — | 1.65x | — |
| `thread.shared_array_read.4` | 1.53 ms | 1.55 ms | 1.01x | — | 0.79x | — |
| `thread.pingpong.100` | 2.27 ms | 2.34 ms | 1.03x | — | 1.65x | — |

### functools（5 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `functools.reduce.100` | 3.18 us | 3.58 us | 1.13x | — | — | 2.59x |
| `functools.reduce.10k` | 312.63 us | 339.23 us | 1.09x | — | — | 2.38x |
| `functools.reduce.100k` | 3.10 ms | 3.44 ms | 1.11x | — | — | 2.07x |
| `functools.cmp_to_key.100` | 177.75 us | 192.90 us | 1.09x | — | — | 6.21x |
| `functools.cmp_to_key.1k` | 2.66 ms | 2.91 ms | 1.09x | — | — | 6.11x |

### operator（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `operator.add.10k` | 275.80 us | 279.67 us | 1.01x | — | — | 0.86x |
| `operator.add.100k` | 2.75 ms | 3.02 ms | 1.10x | — | — | 0.79x |
| `operator.itemgetter.10k` | 8.31 ms | 9.07 ms | 1.09x | — | — | 14.6x |
| `operator.itemgetter.100k` | 84.68 ms | 92.95 ms | 1.10x | — | — | 15.7x |

### string（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `string.template.1k` | 4.58 ms | 4.84 ms | 1.06x | — | — | 5.46x |
| `string.template.10k` | 45.61 ms | 44.13 ms | 0.97x | — | — | 4.88x |
| `string.capwords.10k` | 11.43 ms | 11.93 ms | 1.04x | — | — | 3.14x |
| `string.capwords.100k` | 113.52 ms | 119.30 ms | 1.05x | — | — | 3.00x |

### textwrap（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `textwrap.wrap.1k` | 408.95 us | 399.73 us | 0.98x | — | — | 3.57x |
| `textwrap.wrap.10k` | 3.86 ms | 3.63 ms | 0.94x | — | — | 3.24x |
| `textwrap.fill.1k` | 405.41 us | 401.94 us | 0.99x | — | — | 3.29x |
| `textwrap.fill.10k` | 3.93 ms | 3.75 ms | 0.95x | — | — | 3.23x |

### difflib（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `difflib.ratio.200` | 81.75 us | 83.64 us | 1.02x | — | — | 2.07x |
| `difflib.ratio.2k` | 662.38 us | 644.25 us | 0.97x | — | — | 1.96x |

### urllib.parse（8 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `urllib.parse.urlparse.10k` | 57.07 ms | 62.20 ms | 1.09x | — | — | 3.67x |
| `urllib.parse.urlparse.100k` | 586.16 ms | 648.55 ms | 1.11x | — | — | 3.69x |
| `urllib.parse.urlencode.10k` | 104.73 ms | 108.38 ms | 1.03x | — | — | 2.98x |
| `urllib.parse.urlencode.100k` | 1062.01 ms | 1145.64 ms | 1.08x | — | — | 3.23x |
| `urllib.parse.quote.10k` | 80.57 ms | 86.13 ms | 1.07x | — | — | 2.76x |
| `urllib.parse.quote.100k` | 820.46 ms | 916.19 ms | 1.12x | — | — | 2.85x |
| `urllib.parse.parse_qs.10k` | 70.34 ms | 78.38 ms | 1.11x | — | — | 2.29x |
| `urllib.parse.parse_qs.100k` | 717.65 ms | 831.98 ms | 1.16x | — | — | 2.33x |

### ipaddress（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `ipaddress.parse.10k` | 43.10 ms | 46.28 ms | 1.07x | — | — | 2.49x |
| `ipaddress.parse.100k` | 443.97 ms | 509.19 ms | 1.15x | — | — | 2.64x |
| `ipaddress.contains.10k` | 1.30 ms | 1.36 ms | 1.05x | — | — | 1.26x |
| `ipaddress.contains.100k` | 12.93 ms | 15.18 ms | 1.17x | — | — | 1.45x |

### fnmatch（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `fnmatch.fnmatchcase.10k` | 9.00 ms | 8.32 ms | 0.92x | — | — | 3.33x |
| `fnmatch.fnmatchcase.100k` | 88.96 ms | 86.41 ms | 0.97x | — | — | 3.31x |

### shlex（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `shlex.split.10k` | 163.70 ms | 182.23 ms | 1.11x | — | — | 2.02x |
| `shlex.split.100k` | 1683.07 ms | 2006.35 ms | 1.19x | — | — | 2.11x |

### configparser（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `configparser.read_string.100` | 1.40 ms | 1.33 ms | 0.95x | — | — | 0.21x |
| `configparser.read_string.1k` | 13.53 ms | 14.63 ms | 1.08x | — | — | 0.23x |
| `configparser.get.10k` | 53.20 ms | 57.39 ms | 1.08x | — | — | 1.09x |
| `configparser.get.100k` | 540.85 ms | 586.13 ms | 1.08x | — | — | 1.01x |

### tomllib（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `tomllib.loads.100` | 7.49 ms | 7.97 ms | 1.06x | — | — | 1.84x |
| `tomllib.loads.1k` | 74.18 ms | 79.99 ms | 1.08x | — | — | 1.80x |

### hmac（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `hmac.sha256.1k` | 15.28 us | 17.63 us | 1.15x | — | — | 6.62x |
| `hmac.sha256.100k` | 276.49 us | 284.84 us | 1.03x | — | — | 5.44x |

### binascii（6 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `binascii.hexlify.1k` | 3.91 us | 4.14 us | 1.06x | — | — | 6.45x |
| `binascii.hexlify.100k` | 311.62 us | 326.18 us | 1.05x | — | — | 6.40x |
| `binascii.unhexlify.1k` | 2.68 us | 2.04 us | 0.76x | — | — | 1.80x |
| `binascii.unhexlify.100k` | 190.16 us | 128.69 us | 0.68x | — | — | 1.29x |
| `binascii.a2b_base64.1k` | 3.06 us | 3.47 us | 1.13x | — | — | 5.88x |
| `binascii.a2b_base64.100k` | 223.13 us | 241.68 us | 1.08x | — | — | 6.28x |

### uuid（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `uuid.uuid5.1k` | 5.52 ms | 5.70 ms | 1.03x | — | — | 3.46x |
| `uuid.uuid5.10k` | 56.15 ms | 53.11 ms | 0.95x | — | — | 3.06x |
| `uuid.parse.10k` | 19.89 ms | 22.43 ms | 1.13x | — | — | 2.56x |
| `uuid.parse.100k` | 200.68 ms | 237.50 ms | 1.18x | — | — | 2.79x |

### gzip（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `gzip.compress.1k` | 6.15 us | 6.87 us | 1.12x | — | — | 1.03x |
| `gzip.compress.100k` | 136.34 us | 156.01 us | 1.14x | — | — | 1.58x |
| `gzip.decompress.1k` | 2.53 us | 3.00 us | 1.19x | — | — | 1.63x |
| `gzip.decompress.100k` | 62.15 us | 73.25 us | 1.18x | — | — | 2.57x |

### pathlib/posixpath（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `pathlib.pure_ops.10k` | 45.56 ms | 46.17 ms | 1.01x | — | — | 1.84x |
| `pathlib.pure_ops.100k` | 460.48 ms | 506.30 ms | 1.10x | — | — | 1.93x |
| `posixpath.normpath.10k` | 17.87 ms | 22.42 ms | 1.25x | — | — | 3.86x |
| `posixpath.normpath.100k` | 180.03 ms | 203.92 ms | 1.13x | — | — | 3.46x |

### pprint（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `pprint.pformat.100` | 1.46 ms | 1.75 ms | 1.20x | — | — | 2.21x |
| `pprint.pformat.1k` | 14.77 ms | 16.35 ms | 1.11x | — | — | 2.00x |

### colorsys（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `colorsys.hsv_rgb.10k` | 6.62 ms | 7.89 ms | 1.19x | — | — | 1.56x |
| `colorsys.hsv_rgb.100k` | 66.09 ms | 81.15 ms | 1.23x | — | — | 1.71x |

### quopri（4 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `quopri.encode.1k` | 286.15 us | 316.26 us | 1.11x | — | — | 59.0x |
| `quopri.encode.100k` | 342.68 ms | 407.56 ms | 1.19x | — | — | 944x |
| `quopri.decode.1k` | 50.02 us | 53.22 us | 1.06x | — | — | 70.5x |
| `quopri.decode.100k` | 4.57 ms | 4.85 ms | 1.06x | — | — | 93.3x |

### email（3 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `email.parseaddr.10k` | 202.58 ms | 210.16 ms | 1.04x | — | — | 3.10x |
| `email.parseaddr.100k` | —（error） | —（error） | — | — | — | — |
| `email.parser.1k` | 27.80 ms | 31.79 ms | 1.14x | — | — | 3.09x |

### html（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `html.escape.10k` | 45.37 ms | 46.52 ms | 1.03x | — | — | 1.88x |
| `html.escape.100k` | 453.21 ms | 513.44 ms | 1.13x | — | — | 2.02x |

### math（8 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `math.gcd.10k` | 842.92 us | 887.96 us | 1.05x | — | — | 1.25x |
| `math.gcd.100k` | 8.38 ms | 9.38 ms | 1.12x | — | — | 1.30x |
| `math.isqrt.10k` | 547.94 us | 546.60 us | 1.00x | — | — | 1.35x |
| `math.isqrt.100k` | 5.33 ms | 6.09 ms | 1.14x | — | — | 1.33x |
| `math.factorial.10k` | 26.12 ms | 30.86 ms | 1.18x | — | — | 10.6x |
| `math.factorial.100k` | 262.11 ms | 314.75 ms | 1.20x | — | — | 9.98x |
| `math.comb.10k` | 1.88 ms | 2.08 ms | 1.11x | — | — | 3.08x |
| `math.comb.100k` | 18.77 ms | 22.03 ms | 1.17x | — | — | 2.75x |

### sqlite3（2 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `sqlite3.memory_crud.100` | 370.38 us | 455.21 us | 1.23x | — | — | 4.05x |
| `sqlite3.memory_crud.1k` | 3.12 ms | 3.46 ms | 1.11x | — | — | 2.47x |

### utf8字符串比较（25 项）

| 用例 | 上次 PyLua | 本次 PyLua | raw 本次/上次 | 归一化 | 上次比值 | 本次比值 |
|---|---:|---:|---:|---:|---:|---:|
| `utf8.index.100k` | 3.58 ms | 4.64 ms | 1.30x | 1.19x | 1.48x | 1.76x |
| `utf8.cjk_len.100k` | 2.22 ms | 2.50 ms | 1.12x | 1.04x | 0.82x | 0.85x |
| `utf8.cjk_index10k.10k` | 6.29 ms | 6.47 ms | 1.03x | 0.92x | 1.32x | 1.21x |
| `utf8.cjk_index_neg.10k` | 6.66 ms | 7.09 ms | 1.06x | 0.94x | 1.33x | 1.25x |
| `utf8.cjk_step.10k` | 239.10 us | 249.39 us | 1.04x | 0.90x | 3.41x | 3.08x |
| `utf8.cjk_reverse.10k` | 1.26 ms | 1.38 ms | 1.10x | 1.03x | 2.73x | 2.80x |
| `utf8.cjk_rfind.100k` | 2.05 ms | 974.88 us | 0.48x | 0.37x | 1.81x | 0.67x |
| `utf8.cjk_in.10k` | 3.99 ms | 4.79 ms | 1.20x | 1.02x | 1.53x | 1.56x |
| `utf8.cjk_count.100k` | 2.94 ms | 3.18 ms | 1.08x | 1.03x | 1.30x | 1.34x |
| `utf8.cjk_replace.10k` | 987.80 us | 607.82 us | 0.62x | 0.55x | 12.2x | 6.68x |
| `utf8.cjk_split.100k` | 58.03 ms | 71.84 ms | 1.24x | 1.07x | 1.23x | 1.32x |
| `utf8.cjk_join.10k` | 5.74 ms | 6.24 ms | 1.09x | 1.03x | 0.54x | 0.56x |
| `utf8.cjk_upper.10k` | 161.97 ms | 34.06 ms | 0.21x | 0.19x | 6.05x | 1.18x |
| `utf8.cjk_lower.10k` | 153.16 ms | 16.16 ms | 0.11x | 0.10x | 6.46x | 0.63x |
| `utf8.cjk_startswith.100k` | 4.21 ms | 4.47 ms | 1.06x | 1.01x | 1.79x | 1.80x |
| `utf8.cjk_iter_ord.10k` | 53.77 ms | 9.48 ms | 0.18x | 0.16x | 2.22x | 0.36x |
| `utf8.cjk_cmp.10k` | 8.68 ms | 6.82 ms | 0.79x | 0.72x | 2.10x | 1.50x |
| `utf8.cjk_hash.100k` | 3.63 ms | 3.82 ms | 1.05x | 1.00x | 1.02x | 1.02x |
| `utf8.cjk_index.100k` | 6.18 ms | 6.03 ms | 0.98x | 0.94x | 1.55x | 1.46x |
| `utf8.cjk_slice.1k` | 444.6 ns | 486.0 ns | 1.09x | 1.09x | 3.90x | 4.25x |
| `utf8.cjk_slice.10k` | 4.17 us | 2.52 us | 0.61x | 0.59x | 10.3x | 6.07x |
| `utf8.cjk_iter.10k` | 517.34 us | 540.10 us | 1.04x | 0.97x | 2.69x | 2.61x |
| `utf8.cjk_iter.100k` | 5.21 ms | 5.87 ms | 1.13x | 1.07x | 2.77x | 2.95x |
| `utf8.cjk_find.10k` | 268.1 ns | 279.5 ns | 1.04x | 0.94x | 0.78x | 0.74x |
| `utf8.cjk_find.100k` | 271.2 ns | 280.6 ns | 1.03x | 0.97x | 0.80x | 0.77x |

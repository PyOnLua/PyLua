# statistics 统计模块使用说明及示例

> 模块名：`statistics`（纯脚本标准库模块 `stdlib/statistics.pyl`）
> 接口基线：CPython 3.15.2 `statistics` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/534_statistics.pyl`、`763_audit_low_misc.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)

---

## 1. 定位与设计

### 1.1 分层与组成

```text
业务代码: import statistics
  ▼
stdlib/statistics.pyl（纯脚本，无原生内核、无 .pil）
  ├─ 异常：StatisticsError(ValueError)
  ├─ 均值族：mean / fmean / geometric_mean / harmonic_mean
  ├─ 中位数/众数：median / median_low / median_high / median_grouped /
  │                mode / multimode
  ├─ 离散度/相关：variance / pvariance / stdev / pstdev /
  │                covariance / correlation
  ├─ 回归：linear_regression（返回 LinearRegression namedtuple）
  └─ 分位数：quantiles
        ▼
math（fsum/log/exp/sqrt/isnan）
collections.namedtuple（LinearRegression）
```

- **纯脚本统计层**：`statistics` 不依赖 C++ 原生模块或外置 `.pil`；全部逻辑在 `stdlib/statistics.pyl` 中，只使用 `math` 的 `fsum`/`log`/`exp`/`sqrt`/`isnan` 和 `collections.namedtuple`。
- **数值实现**：均值、方差、标准差、协方差、相关系数、线性回归与分位数均以 **float 两遍算法**实现（先求均值，再对偏差平方求和；求和使用 `math.fsum`）；未复刻 CPython 3.15 的精确 `Fraction` 内核。整数 `mean` 在总和能被整除时仍返回 `int`（例如 `mean([1, 2, 3]) == 2`），否则返回 float。
- **状态与线程**：模块无可变状态；每个函数将输入转为 list（或 `sorted` 新列表）后计算，不修改调用方传入的容器；每次调用相互独立，无锁，适合并发调用（输入对象本身仍由调用方负责同步）。
- **部署形态**：纯脚本模块，位于 `build/Lib/statistics.py`（或 `.plc`）；无外置 `.pil` 依赖。embed 裁剪时保留 `statistics` 及 `math`/`collections` 依赖即可。

### 1.2 能力边界

- **已支持**：`mean`、`fmean`、`geometric_mean`、`harmonic_mean`、`median`、`median_low`、`median_high`、`median_grouped`、`mode`、`multimode`、`variance`、`pvariance`、`stdev`、`pstdev`、`covariance`、`correlation`、`linear_regression`、`quantiles`、`StatisticsError`。
- **未实现**：`NormalDist`、`kde`、`kde_random`（以及依赖它们的分布/核密度接口）；没有 CPython 内部的精确分数/有理数统计路径。
- **有偏差**：
  - 方差/标准差/协方差/相关/回归等按 float 两遍算法计算，结果为 float；`mean` 对整数仅在整除时返回 int；加权 `fmean` 末位可能差 1 ulp（已知问题记录为 `math.sumprod` 非双精度补偿）；
  - `correlation` 只支持 `method='linear'`，其他 method 抛普通 `ValueError`；
  - `LinearRegression` 是模块属性但**不在 `__all__` 中**，`from statistics import *` 不会导入它；
  - `linear_regression(..., proportional=True)` 直接使用原始平方和作分母，未做 `sxx == 0` 的常量检查；
  - `harmonic_mean([5])` 无权重单元素直接返回原值（保留 `int` 类型），与 CPython 该行为一致；
  - 输入要求为可转换为 float 的实数（或 `mean` 可识别的 `int`）；不保留 `Fraction`/`Decimal` 精度。

---

## 2. 接口

### 2.1 异常、具名元组与导出列表

| 名称 | 说明 |
|---|---|
| `StatisticsError(ValueError)` | 统计函数的输入/样本量/常量输入等错误；可通过 `except ValueError` 捕获 |
| `LinearRegression` | `namedtuple('LinearRegression', ['slope', 'intercept'])`；`linear_regression` 的返回类型；**不在 `__all__` 中** |
| `__all__` | 包含 `StatisticsError` 及全部公开统计函数（不含 `LinearRegression`） |

- 无效 `method`（`correlation`/`quantiles`）抛普通 `ValueError`，不是 `StatisticsError`。
- 空数据、长度不匹配、样本量不足、全常量输入等统计语义错误抛 `StatisticsError`（继承自 `ValueError`）。

### 2.2 均值族

| 接口 | 说明 |
|---|---|
| `mean(data)` | 转 list；空数据抛 `StatisticsError('mean requires at least one data point')`；全部元素为 `int` 时计算 `sum` 与 `divmod(total, n)`：余数为 0 返回商（`int`），否则返回 `total / n`（float）；含非 int 时返回 `math.fsum(vals) / n` |
| `fmean(data, weights=None)` | 浮点均值；`weights is None` 时空数据抛 `StatisticsError('fmean requires at least one data point')`，否则 `fsum(vals) / n`；带权重时要求 `len(data)==len(weights)`（否则 `StatisticsError`），计算 `fsum(v_i*w_i) / fsum(w_i)`，权重和为零抛 `StatisticsError('sum of weights must be non-zero')` |
| `geometric_mean(data)` | 几何均值；空数据抛 `StatisticsError('Must have a non-empty dataset')`；负数抛 `StatisticsError('No negative inputs allowed: ...')`；正数取 `fsum(log(x))` 后 `exp(total / n)`；含 0 且非 inf 情形返回 `0.0`；NaN 传播 |
| `harmonic_mean(data, weights=None)` | 调和均值；空数据抛 `StatisticsError`；负数抛 `StatisticsError('harmonic_mean only defined for positive values')`；含 0 返回 `0.0`；无权重单元素直接返回原值（可保留 `int`）；无权重多元素返回 `n / fsum(1/x)`；带权重要求等长，返回 `fsum(w) / sum(w_i/x_i)`，权重和为零抛 `StatisticsError('sum of weights must be non-zero')` |

- `fmean` 的加权分支不做单独的空数据检查：空数据配空权重会落入 `sum of weights must be non-zero`；`harmonic_mean` 同理，空数据配空权重落入权重和为零错误。
- `weights` 参数在 `fmean`/`harmonic_mean` 中按当前脚本签名可位置或关键字传入；权重可以是任意可转为 float 的数值序列。

### 2.3 中位数与众数

| 接口 | 说明 |
|---|---|
| `median(data)` | `sorted(data)`；空数据抛 `StatisticsError('no median for empty data')`；奇数个返回中间元素，偶数个返回中间两元素之和除以 2（float） |
| `median_low(data)` | 空数据抛 `StatisticsError`；返回排序后第 `(n-1)//2` 个元素（偶数取偏小者） |
| `median_high(data)` | 空数据抛 `StatisticsError`；返回排序后第 `n//2` 个元素（偶数取偏大者） |
| `median_grouped(data, interval=1.0)` | 分组中位数；空数据抛 `StatisticsError`；排序后取 `x = vals[n//2]`，统计小于 `x` 的个数 `cf` 与等于 `x` 的频数 `f`，按 `L + interval * (n/2 - cf) / f`（`L = x - interval/2`）返回 float；`interval` 强制转 float |
| `mode(data)` | 空数据抛 `StatisticsError('no mode for empty data')`；按首次出现顺序统计，出现次数最多者胜出；并列时返回**最先遇到**的值 |
| `multimode(data)` | 空数据返回 `[]`；返回所有并列最高频值，按**首次出现顺序**排列；不抛空数据错误 |

- `median`/`median_low`/`median_high`/`median_grouped` 均不修改输入容器；`sorted` 生成新列表。
- `median_grouped` 的分组公式对 `interval` 做 `float(interval)` 转换，`interval` 的精度与边界行为随 float 语义。

### 2.4 离散度、协方差与相关

| 接口 | 说明 |
|---|---|
| `variance(data, xbar=None)` | 样本方差；空数据抛 `StatisticsError('at least one data point required')`；`n<2` 抛 `StatisticsError('variance requires at least two data points')`；未给 `xbar` 时用 `mean(vals)`，计算 `fsum((x-m)^2) / (n-1)` |
| `pvariance(data, mu=None)` | 总体方差；空数据抛 `StatisticsError`；`n>=1` 时计算 `fsum((x-m)^2) / n`（单元素返回 `0.0`）；`mu` 为可选已知均值 |
| `stdev(data, xbar=None)` | `sqrt(variance(data, xbar))`；样本量不足/空数据按 `variance` 抛 `StatisticsError` |
| `pstdev(data, mu=None)` | `sqrt(pvariance(data, mu))`；空数据抛 `StatisticsError`，单元素返回 `0.0` |
| `covariance(x, y, /)` | 位置参数；长度不等抛 `StatisticsError('covariance requires that both inputs have same number of data points')`；`n<2` 抛 `StatisticsError('covariance requires at least two data points')`；样本协方差 `fsum((x-mx)(y-my)) / (n-1)` |
| `correlation(x, y, /, *, method='linear')` | 位置参数 x/y，`method` 仅关键字；`method != 'linear'` 抛 `ValueError('Unknown method: ...')`；长度不等/`n<2` 抛 `StatisticsError`；任一序列标准差为 0 抛 `StatisticsError('at least one of the inputs is constant')`；返回 Pearson 相关 `covariance(xs, ys) / (stdev(xs) * stdev(ys))` |

- 方差类与协方差/相关均使用 float 两遍算法；`xbar`/`mu` 传入时直接作为均值使用，但仍先校验数据非空。
- `covariance`/`correlation` 的 x、y 为位置参数（`/`），不能写成 `covariance(x=..., y=...)`；`correlation` 的 `method` 为 keyword-only。

### 2.5 线性回归

```python
linear_regression(x, y, /, *, proportional=False)
```

- 位置参数 x/y；长度不等抛 `StatisticsError('linear_regression requires that both inputs have same number of data points')`；`n<2` 抛 `StatisticsError('linear_regression requires at least two data points')`。
- 普通模式（`proportional=False`）：计算 `mx = mean(xs)`、`my = mean(ys)`、`sxy = fsum((x-mx)(y-my))`、`sxx = fsum((x-mx)^2)`；`sxx == 0`（x 全相同）抛 `StatisticsError('x is constant')`；`slope = sxy / sxx`、`intercept = my - slope * mx`。
- 比例模式（`proportional=True`）：计算 `sxy = fsum(x*y)`、`sxx = fsum(x*x)`，`slope = sxy / sxx`、`intercept = 0.0`；**该分支未检查 `sxx == 0`**（x 全零时直接除零）。
- 返回 `LinearRegression(slope, intercept)` 具名元组，可通过 `.slope`/`.intercept` 或解包访问；`LinearRegression` 不在 `__all__` 中，但可作为 `statistics.LinearRegression` 访问。

### 2.6 分位数

```python
quantiles(data, *, n=4, method='exclusive')
```

- `n` 与 `method` 均为 keyword-only；`n < 1` 抛 `StatisticsError('n must be at least 1')`；数据为空抛 `StatisticsError('must have at least one data point')`。
- 排序后按 `method` 计算 `n-1` 个切分点：
  - `method='exclusive'`（默认）：`m = len(vals) + 1`；对 `i = 1..n-1`，`j = i*m // n` 并夹到 `[1, len-1]`，`delta = i*m - j*n`，返回 `(vals[j-1]*(n-delta) + vals[j]*delta) / n`；
  - `method='inclusive'`：`m = len(vals) - 1`；对 `i = 1..n-1`，`j, delta = divmod(i*m, n)`，返回 `(vals[j]*(n-delta) + vals[j+1]*delta) / n`；
  - 其他 `method` 抛普通 `ValueError('Unknown method: ...')`。
- 单元素数据返回 `vals * (n-1)`（即重复该元素 `n-1` 次；`n=1` 时为 `[]`）；`n=1` 且数据非空返回 `[]`；否则返回长度为 `n-1` 的 list（元素为 float 运算结果，单元素分支保留原元素类型）。

---

## 3. 示例

### 3.1 基础统计与回归/分位数

```python
import statistics as s

print(s.mean([1, 2, 3, 4]), s.mean([1, 2, 3]), s.mean([1.5, 2.5]))
print(s.fmean([3.5, 4.0, 5.25]), s.fmean([1, 2, 3, 4]))
print(round(s.fmean([1, 2, 3], weights=[0.5, 0.3, 0.2]), 12))
print(s.geometric_mean([1, 4, 16]), round(s.harmonic_mean([1, 2, 4]), 12))
print(s.median([1, 3, 2]), s.median([1, 2, 3, 4]),
      s.median_low([1, 3, 2]), s.median_high([1, 3, 2]))
print(round(s.median_grouped([1, 2, 2, 3, 4], 1), 12))
print(s.mode([1, 1, 2]), s.multimode([1, 1, 2, 2, 3]))
print(round(s.variance([1, 2, 3, 4]), 12), round(s.pvariance([1, 2, 3, 4]), 12))
print(round(s.stdev([1, 2, 3, 4]), 12), round(s.pstdev([1, 2, 3, 4]), 12))
print(round(s.covariance([1, 2, 3, 4], [2, 4, 6, 8]), 12))
print(round(s.correlation([1, 2, 3, 4], [2, 4, 6, 8]), 12))
lr = s.linear_regression([1, 2, 3], [2, 4, 6])
print(round(lr.slope, 12), round(lr.intercept, 12))
lr2 = s.linear_regression([1, 2, 3], [2, 4, 6], proportional=True)
print(round(lr2.slope, 12), round(lr2.intercept, 12))
print([round(x, 12) for x in s.quantiles([1, 2, 3, 4], n=4)])
print([round(x, 12) for x in s.quantiles([1, 2, 3, 4], n=4, method='inclusive')])
```

实测输出：

```text
2.5 2 2.0
4.25 2.5
1.7
4.0 1.714285714286
2 2.5 2 2
2.25
1 [1, 2]
1.666666666667 1.25
1.290994448736 1.11803398875
3.333333333333
1.0
2.0 0.0
2.0 0.0
[1.25, 2.5, 3.75]
[1.75, 2.5, 3.25]
```

- `mean([1,2,3,4])` 返回 float `2.5`；`mean([1,2,3])` 整除返回 int `2`；`median([1,2,3,4])` 偶数取中位两数平均 `2.5`；`linear_regression(..., proportional=True)` 的 intercept 为 `0.0`。
- `quantiles` 默认 `exclusive`；`method='inclusive'` 改变边界插值公式。

### 3.2 类型、单元素、空众数与异常

```python
import statistics as s

print(type(s.mean([1, 2, 3])).__name__,
      type(s.harmonic_mean([5])).__name__)
print(s.multimode([]), s.quantiles([7], n=4), s.quantiles([1, 2], n=1))
print('LinearRegression' in s.__all__, issubclass(s.StatisticsError, ValueError))

for fn in (
    lambda: s.mean([]),
    lambda: s.variance([1]),
    lambda: s.correlation([1, 2], [2, 4], method='rank'),
):
    try:
        fn()
    except Exception as e:
        print(type(e).__name__)
```

实测输出：

```text
int int
[] [7, 7, 7] []
False True
StatisticsError
StatisticsError
ValueError
```

- 整数均值整除返回 `int`；`harmonic_mean([5])` 无权重单元素保留原 `int`；`multimode([])` 返回 `[]`；单元素 `quantiles` 返回重复 `n-1` 次。
- `LinearRegression` 不在 `__all__`；`StatisticsError` 是 `ValueError` 子类；无效 `method` 是普通 `ValueError`。

### 3.3 常见错误对照

| 调用 | 异常 | 关键信息 |
|---|---|---|
| `mean([])` | `StatisticsError` | `mean requires at least one data point` |
| `fmean([1,2], weights=[1])` | `StatisticsError` | `data and weights must be the same length` |
| `fmean([1], weights=[0])` | `StatisticsError` | `sum of weights must be non-zero` |
| `geometric_mean([-1, 2])` | `StatisticsError` | `No negative inputs allowed: -1` |
| `harmonic_mean([-1, 2])` | `StatisticsError` | `harmonic_mean only defined for positive values` |
| `median([])` / `median_low([])` / `median_high([])` | `StatisticsError` | `no median for empty data` |
| `mode([])` | `StatisticsError` | `no mode for empty data` |
| `variance([1])` | `StatisticsError` | `variance requires at least two data points` |
| `pvariance([])` | `StatisticsError` | `at least one data point required` |
| `covariance([1], [1, 2])` | `StatisticsError` | `covariance requires that both inputs have same number of data points` |
| `covariance([1], [1])` | `StatisticsError` | `covariance requires at least two data points` |
| `correlation([1,2], [2,4], method='rank')` | `ValueError` | `Unknown method: 'rank'` |
| `correlation([1,1], [2,4])` | `StatisticsError` | `at least one of the inputs is constant` |
| `linear_regression([1,1], [2,4])` | `StatisticsError` | `x is constant` |
| `quantiles([])` | `StatisticsError` | `must have at least one data point` |
| `quantiles([1,2], n=0)` | `StatisticsError` | `n must be at least 1` |
| `quantiles([1,2], method='bad')` | `ValueError` | `Unknown method: 'bad'` |

---

## 4. 构建、部署与测试

- **无需编译**：`statistics` 是纯脚本模块，无 `.pil` 依赖；依赖 `math` 与 `collections.namedtuple`。
- **embed 裁剪**：如自定义 embed 清单，保留 `statistics` 及 `math`/`collections` 依赖即可；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\534_statistics.pyl
build\pylua.exe tests\suite\763_audit_low_misc.pyl
```

  `534_statistics.pyl` 覆盖均值/加权均值/几何/调和/中位数/分组中位数/众数/方差/标准差/协方差/相关/线性回归/分位数与主要异常；`763_audit_low_misc.pyl` 覆盖 `harmonic_mean` 单元素保留原值等低优先级回归。

---

## 5. 已知偏差与使用限制

1. **无 `NormalDist`/`kde`/`kde_random`**：分布类、核密度估计与相关接口未实现；需要正态分布计算请使用 `math` 或自行实现。
2. **float 两遍算法**：`variance`/`pvariance`/`stdev`/`pstdev`/`covariance`/`correlation`/`linear_regression`/`quantiles` 均以 float 运算；未复刻 CPython 精确 `Fraction` 内核，极端大整数/高精度输入下与 CPython 可能产生末位差异或溢出行为不同。
3. **`mean` 的整数路径**：仅当所有元素为 `int` 且总和整除样本数时返回 `int`；否则走 float 路径；混合 `int`/`float` 或非 `int` 类型统一按 float 处理，不保留 `Fraction`/`Decimal` 精确值。
4. **加权 `fmean` 末位**：加权和/权重和使用 `math.fsum`，但未使用双精度补偿的 `math.sumprod`，结果末位可能差 1 ulp（见 `docs/已知问题.md`）。
5. **`correlation` 仅 `linear`**：只支持 Pearson 线性相关；`method` 非 `'linear'` 抛普通 `ValueError`；输入任一常量序列抛 `StatisticsError`。
6. **`linear_regression` 细节**：x/y 为位置参数，`proportional` 为 keyword-only；`proportional=True` 时未检查 `sxx == 0`（全零 x 会除零）；`LinearRegression` 不在 `__all__`，`from statistics import *` 不会导入该名称。
7. **`geometric_mean`/`harmonic_mean` 边界**：负数抛 `StatisticsError`；含 0 时通常返回 `0.0`（`geometric_mean` 在对数总和为 inf 时返回 NaN）；`harmonic_mean` 无权重单元素直接返回原值（可保留 `int`），加权模式返回 float。
8. **`median_grouped`**：按脚本公式用排序后中位位置的 `x` 与频数计算，`interval` 强制转 float；返回 float；极端分组边界与 CPython 精确实现可能有末位差异。
9. **`quantiles` 细节**：`n`/`method` 为 keyword-only；单元素返回 `[value]*(n-1)`；`n=1` 返回 `[]`；非空且 `n>=2` 时返回长度 `n-1` 的 list；无效 method 抛普通 `ValueError`；数据元素按 float 插值公式运算。
10. **众数并列**：`mode` 并列返回首次出现的值；`multimode` 按首次出现顺序返回所有并列值；空数据 `multimode` 返回 `[]`，而 `mode` 抛 `StatisticsError`。
11. **空数据与单元素**：`variance`/`stdev` 要求至少 2 个数据点；`pvariance`/`pstdev` 空数据抛错但单元素返回 `0.0`；`covariance`/`correlation`/`linear_regression` 要求至少 2 个等长数据点。
12. **并发**：函数本身无共享状态、可并发调用；输入容器不会被修改，但调用方并发修改同一输入容器或使用非线程安全迭代器时，需自行同步。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [子模块文档索引](README.md)

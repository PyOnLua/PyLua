# math 模块设计与使用说明

> 模块名：`math`（公开原生模块）
> 源码：`src/runtime/stdlib_math.cpp`（与 `_random` 同文件注册）
> 加载：首次 `import math` 时惰性注册

## 1. 定位与设计

`math` 是 C++ 直接实现的实数数学模块，定位是**薄封装 + 明确错误语义**：

- 直接调用平台 `libm`（`sqrt/sin/cos/...`），不经过脚本层循环，适合数值热路径；
- 参数统一按实数转换（`int`/`float`/`bool` 可转 `double`），非实数抛 `TypeError`；
- 域错误抛 `ValueError("math domain error")`，有限输入溢出到 `inf` 抛 `OverflowError("math range error")`（与 CPython 同型）；
- `floor`/`ceil`/`trunc` 返回 `int`，超出 `int64` 时自动升 `BigInt`；`NaN`/`inf` 分别抛 `ValueError`/`OverflowError`；
- `gcd`/`lcm`/`isqrt`/`factorial`/`comb`/`perm` 走整数算法，结果超出 `int64` 时升 `BigInt`（`factorial`/`comb`/`perm` 溢出时可能抛 `OverflowError`，见实现）；
- 模块无每 VM 可变状态，纯函数；常量 `pi/e/tau/inf/nan` 在注册时创建为普通 `float` 值。

## 2. 接口概览

### 2.1 常量

`pi`、`e`、`tau`、`inf`、`nan`。

### 2.2 浮点函数

| 类别 | 函数 |
|---|---|
| 三角/双曲 | `sin` `cos` `tan` `asin` `acos` `atan` `atan2` `sinh` `cosh` `tanh` `asinh` `acosh` `atanh` `degrees` `radians` |
| 指数/对数 | `exp` `exp2` `expm1` `log` `log1p` `log2` `log10` `cbrt` |
| 取整/符号 | `floor` `ceil` `trunc` `fabs` `copysign` `fmod` `remainder` `ldexp` `nextafter` |
| 幂/特殊 | `sqrt` `pow` `hypot` `fma` `gamma` `lgamma` `erf` `erfc` `frexp` `modf` `ulp` |
| 判定/比较 | `isnan` `isinf` `isfinite` `isclose` |
| 聚合 | `fsum` `prod` `sumprod` `dist` |

### 2.3 整数函数

`gcd(*ints)`、`lcm(*ints)`、`isqrt(n)`、`factorial(n)`、`comb(n, k)`、`perm(n, k)`。

说明：

- `floor`/`ceil`/`trunc` 返回 `int`；
- `dist(p, q)` 接收两个点迭代器（可为 list/tuple/生成器），按欧氏距离计算；
- `prod(iterable, *, start=1)` 支持 `start` 关键字；
- `sumprod(p, q)` 对应 Python 3.12+ 的点积聚合；
- `isclose(a, b, *, rel_tol=1e-09, abs_tol=0.0)` 支持关键字参数。

## 3. 使用示例

```python
import math

print(math.sqrt(16), math.floor(2.9), math.ceil(-2.1), math.trunc(2.9))
print(math.gcd(48, 18), math.lcm(4, 6), math.isqrt(17), math.factorial(6))
print(round(math.fsum([0.1, 0.2, 0.3]), 6))
print(math.isclose(0.1 + 0.2, 0.3))
print(math.dist([0, 0], [3, 4]))
print(math.prod([2, 3, 4], start=5))
print(math.isfinite(math.inf), math.isnan(math.nan))

try:
    math.sqrt(-1)
except ValueError as e:
    print('domain:', e)
```

预期输出（浮点格式按运行平台）：

```
4.0 2 -2 2
6 12 4 720
0.6
True
5.0
120
False True
domain: math domain error
```

## 4. 行为细节与限制

- `math.pow` 恒返回 `float`，与内建 `**` 对整数返回整数不同；`0.0 ** 负数`、负底数非整数次幂抛 `ValueError`。
- `math.factorial`/`comb`/`perm` 要求非负整数，负数抛 `ValueError`；超大结果可能受 `OverflowError` 限制，涉及超大整数请优先用内建整数运算或 `BigInt` 路径。
- `math.fsum` 为补偿求和，适合浮点累计误差敏感场景；`sumprod` 不做 Python 层逐项 `sum(a*b for ...)` 的生成器开销。
- 平台 `libm` 的末位舍入、`gamma`/`lgamma` 边界可能随编译器/系统略有差异；跨平台一致性要求高的场景应固定容差。
- `math.inf`/`math.nan` 是普通浮点值，不是单例对象；`nan != nan` 正常成立。
- 本模块无锁、无全局可变状态，可在任意 VM 线程安全调用；不要跨线程传 `Value`，但函数本身无状态。

## 5. 相关模块与文档

- 随机数内核：[_random / random](random.md)
- 标准库总览：[标准库说明](../标准库说明.md)
- 数值标准库：`decimal`、`fractions`、`statistics`（见标准库说明）
- 语言内建数值行为：[语言规范](../语言规范.md)

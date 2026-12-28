# complex / cmath 模块设计与使用说明

> 模块名：`complex`（脚本复数类）+ `cmath`（脚本复数数学函数）；原生底座 `_complex.pil`（外置插件）
> 源码：`stdlib/complex.pyl`、`stdlib/cmath.pyl`、`src/ext/complex/complex_core.cpp`
> 语义基线：CPython 3.15 `Objects/complexobject.c` / `Modules/cmathmodule.c` 接口移植
> 回归用例：`tests/suite/516_complex.pyl`、`tests/suite/517_cmath.pyl`、`tests/suite/776_audit_datetime_cmath_complex.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[numbers/fractions/statistics 说明](../标准库说明.md)、[使用说明](../使用说明.md)

---

## 1. 定位与设计

### 1.1 为什么是 `import complex`

本仓的复数**不是内建类型**，也没有 `1j` 字面量：

- 词法器不识别 `1j`/`2.5j` 字面量（`compile('x = 1j', ...)` 报 `SyntaxError`）；
- 复数类位于脚本模块 `complex` 中，使用前需 `import complex`，类名为 `complex.complex`（下文简称 `C`）；
- 字符串构造可用：`complex.complex('1j')`、`complex.complex('1+2j')` 等。

```python
import complex
C = complex.complex

z = C(1, 2)          # (1+2j)
w = C('3-4j')        # (3-4j)
print(z + w)         # (4-2j)
```

### 1.2 分层架构

```text
业务代码: import complex / import cmath
  ▼
stdlib/complex.pyl                 语言层（脚本）
  │  complex 类：构造/字符串解析/repr/四则/幂/比较/hash/
  │  bool/abs/conjugate/只读 real·imag/__complex__/__float__ 适配
  │  __abs__ / 非小整数 __pow__ 惰性 import _complex
  ▼
stdlib/cmath.pyl                   复数数学函数（脚本）
  │  常量 pi/e/tau/inf/nan/infj/nanj；
  │  exp/log/log10/sqrt/phase/polar/rect/三角/双曲/反函数/
  │  isfinite/isinf/isnan/isclose
  ▼
build/Lib/_complex.pil             双精度复杂核（外置原生插件，ABI v12）
  │  src/ext/complex/complex_core.cpp
  │  导出：abs(re,im)、phase(re,im)、exp(re,im)、log(re,im)、
  │        sqrt(re,im)、pow(a_re,a_im,b_re,b_im)
  ▼
C++ 双精度数学（std::complex / 手工特殊值分支）
```

- **`complex` 语言层**：构造、字符串解析、`repr`/`str`、算术、比较、`hash`、`bool`、`conjugate`、只读 `real`/`imag`、`__complex__`/`__float__` 适配；四则运算、字符串解析、小整数幂均在脚本层完成（不依赖 `.pil`）。
- **`_complex` 原生核**：只提供 `abs`、`phase`、`exp`、`log`、`sqrt`、`pow` 六个双精度原语，供 `complex.__abs__`、`complex.__pow__`（非小整数幂）与 `cmath` 使用。
- **惰性依赖**：`import complex` 本身不要求 `_complex.pil` 存在；调用 `abs(z)`、大指数 `z ** w`、`cmath` 时才会导入 `_complex`。缺少 `_complex.pil` 时纯构造/解析/repr/四则/hash/小整数幂仍可用，`abs`/`pow`/`cmath` 会报 `ImportError`（见 §4）。
- **`cmath`**：移植 CPython `cmathmodule.c` 接口；三角/双曲/反函数由 `exp`/`log`/`sqrt` 组合，并保留 `cmathmodule.c` 的实轴分支切割与 signed-zero 行为（如 `acos(C(2, -0.0))`、`atanh(C(2, -0.0))`、`rect` 特殊值表）。
- **状态与 GC**：`complex` 实例是普通脚本对象（`_re`/`_im` 两个 `float`）；无进程级可变状态；`_complex` 纯函数无状态；每个 VM 独立，实例不跨 `threads` VM 共享。

---

## 2. `complex` 接口

### 2.1 构造

```python
C()                       # 0j
C(3)                      # (3+0j)
C(3.5)                    # (3.5+0j)
C(1, 2)                   # (1+2j)
C('1+2j')                 # (1+2j)
C('(1+2j)')               # (1+2j)
C('1j')                   # 1j
C.from_number(3)          # (3+0j)
```

| 调用形式 | 行为 |
|---|---|
| `C()` | `0j` |
| `C(number)` | `int`/`float` → `(float(number)+0j)`；`complex` 实例 → 复制 |
| `C(string)` | 解析字符串为复数；支持 `<float>`、`<float>j`、`<float><signed-float>j`、`<sign>j`、`j`、`(...)` 括号、首尾空白、`inf`/`infinity`/`nan`、数字下划线（如 `1_000+2_000j`） |
| `C(real, imag)` | 两个实数（`int`/`float`/`Decimal` 等可转数值）分别作为实部/虚部；若其中一个是复数，按 CPython 非规范规则修正（`cre - iim` / `ire + cim`） |
| 对象协议 | 单参：先尝试 `__complex__()`（必须返回 `complex`），再尝试 `__float__()`（必须返回 `int`/`float`，`bool` 不允许），最后尝试 `float(obj)`（支持 `Decimal`、`Fraction` 等） |
| `from_number(number)` | 类方法，等价 `C(number)` |

错误行为：

- 字符串格式错误 → `ValueError("complex() arg is a malformed string")`；
- 第一参为字符串且传了第二参 → `TypeError("complex() can't take second arg if first is a string")`；
- 第二参为字符串 / 实参不是实数 → `TypeError("complex() argument 'real'/'imag' must be a real number, not '...'")`；
- `__complex__` 返回非 `complex`、`__float__` 返回非数值或 `bool` → `TypeError`；
- 第一参类型不支持 → `TypeError("complex() first argument must be a string or a number, not '...'")`。

```python
from decimal import Decimal
from fractions import Fraction

print(C('1_000+2_000j'))            # (1000+2000j)
print(C('1_0.5'))                   # (10.5+0j)
print(C(Decimal('1.5')))            # (1.5+0j)
print(C(Fraction(1, 2)))            # (0.5+0j)
print(C(Decimal('1.5'), Decimal('2.5')))   # (1.5+2.5j)

class F:
    def __float__(self):
        return 2.5

class Cc:
    def __complex__(self):
        return C(3, 4)

print(C(F()))                       # (2.5+0j)
print(C(Cc()))                      # (3+4j)
```

### 2.2 属性、方法与表示

| 成员 | 说明 |
|---|---|
| `real`（只读属性） | 实部 `float`；赋值抛 `AttributeError` |
| `imag`（只读属性） | 虚部 `float`；赋值抛 `AttributeError` |
| `conjugate()` | 返回共轭复数 `C(real, -imag)` |
| `__complex__()` | 返回 `self` |
| `__repr__()` / `__str__()` | CPython 风格复数表示；`+0` 实部且非 `-0.0` 时省略实部（如 `2j`、`0j`）；整值浮点不打印 `.0` |
| `__bool__()` | `real != 0 or imag != 0`；`C(0,0)` 为 `False`，`C(0,1)` 为 `True` |
| `__hash__()` | CPython 公式 `hash(real) + 1000003 * hash(imag)`，64 位回绕，`-1` 归一为 `-2`（见 §4 hash 差异） |
| `__eq__` / `__ne__` | 复数按实部/虚部比较；与 `int`/`float` 比较时要求虚部为 0 且实部相等；其他类型返回 `NotImplemented` |
| `__neg__` / `__pos__` | 一元负/正 |
| `__abs__` | 返回模长 `float`；依赖 `_complex.abs`（溢出抛 `OverflowError`） |
| `__add__` / `__radd__` / `__sub__` / `__rsub__` | 复数与 `complex`/`int`/`float` 加减（含反射） |
| `__mul__` / `__rmul__` / `__truediv__` / `__rtruediv__` | 乘法/除法（含反射）；使用 CPython 的乘法溢出/无穷恢复与 Smith 除法算法 |
| `__pow__` / `__rpow__` | 幂运算（含反射）；小整数指数 `|n| <= 100` 走精确重复乘法（`c_powi`），其余走 `_complex.pow` 极坐标公式 |
| `__format__` | **未实现**（见 §4） |

表示示例（来自 `516_complex.pyl`）：

```python
print(repr(C()))                    # 0j
print(repr(C(3)))                   # (3+0j)
print(repr(C(3.5)))                 # (3.5+0j)
print(repr(C(1, 2)))                # (1+2j)
print(repr(C(-0.0, 2)))             # (-0+2j)
print(repr(C(1, -0.0)))             # (1-0j)
print(repr(C(0, 2)))                # 2j
print(repr(C(float('inf'), float('nan'))))   # (inf+nanj)
print(repr(C('1+2j')), repr(C('1j')), repr(C('(1+2j)')))
# (1+2j) 1j (1+2j)
print(repr(C(' -1.5-2.5j ')))       # (-1.5-2.5j)
print(repr(C('infj')), repr(C('nanj')))      # infj nanj
```

### 2.3 运算与特殊行为

```python
print(repr(C(1, 2) + C(3, 4)), repr(C(1, 2) - C(3, 4)),
      repr(C(1, 2) * C(3, 4)), repr(C(1, 2) / C(3, 4)))
# (4+6j) (-2-2j) (-5+10j) (0.44+0.08j)

print(repr(2 + C(1, 2)), repr(2 - C(1, 2)),
      repr(2 * C(1, 2)), repr(2 / C(1, 2)))
# (3+2j) (1-2j) (2+4j) (0.4-0.8j)

print(repr(-C(1, 2)), repr(+C(1, 2)),
      repr(C(1, 1) ** 2), repr(C(1, 1) ** 3), repr(C(1, 1) ** -1))
# (-1-2j) (1+2j) 2j (-2+2j) (0.5-0.5j)

print(abs(C(3, 4)))                 # 5.0
print(bool(C(0, 0)), bool(C(0, 1))) # False True
print(C(1, 0) == 1, C(1, 2) == C(1, 2), C(1, 2) == 1, C(1, 2) != C(1, 3))
# True True False True
print(hash(C(1, 2)) == hash(C(1, 2)), hash(C(1, 0)) == hash(C(1.0, 0.0)))
# True True
```

错误路径：

```python
C(0, 0) ** -1            # ZeroDivisionError
C(1, 2) / C(0, 0)        # ZeroDivisionError
C(1, 2) < C(3, 4)        # TypeError（复数不支持大小比较）
float(C(1, 2))           # TypeError
int(C(1, 2))             # TypeError
C('bad')                 # ValueError
C('1+2j', 3)             # TypeError
C(1, '2')                # TypeError
C(1, 2).real = 9         # AttributeError（real/imag 只读）
pow(C(1, 2), 2, 3)       # TypeError（本仓引擎先拒绝三参 pow；CPython 为 ValueError）
C(1, 2).__pow__(2, 3)    # ValueError("complex modulo")
```

- `0 ** 0`（复数）返回 `(1+0j)`；`0` 的负实部或非零虚部幂抛 `ZeroDivisionError`。
- 小整数幂（`|n| <= 100`）与 CPython 的乘法序一致；大指数走极坐标公式，结果溢出（无穷）时抛 `OverflowError("complex exponentiation")`。
- 除法使用 Smith 算法并处理无穷/NaN 恢复；`C(1,2)/C(0,0)` 抛 `ZeroDivisionError("division by zero")`。
- 不支持 `pow(z, w, m)` 三参形式（引擎入口直接拒绝，抛 `TypeError`；直接调用 `z.__pow__(w, m)` 抛 `ValueError("complex modulo")`）。
- 实例允许自由赋任意属性（如 `z.tag = 1`）；这是与 CPython 内建 `complex` 的差异之一，业务代码不要依赖该行为。

---

## 3. `cmath` 接口

### 3.1 常量

| 常量 | 值 |
|---|---|
| `pi` | `3.141592653589793` |
| `e` | `2.718281828459045` |
| `tau` | `6.283185307179586` |
| `inf` | `float('inf')` |
| `nan` | `float('nan')` |
| `infj` | `complex(0.0, inf)` |
| `nanj` | `complex(0.0, nan)` |

### 3.2 函数

| 函数 | 说明 |
|---|---|
| `exp(z)` | `e^z`；有限输入结果溢出时抛 `OverflowError("math range error")` |
| `log(z, base=None)` | 自然对数（`base=None`）或以 `base` 为底；`z == 0` 抛 `ValueError("math domain error")`；`base == 1+0j` 抛 `ValueError` |
| `log10(z)` | 以 10 为底对数（`log(z) / ln(10)`） |
| `sqrt(z)` | 复平方根（主值分支） |
| `phase(z)` | 幅角（弧度，`float`） |
| `polar(z)` | 返回 `(abs(z), phase(z))` 二元组；模长溢出抛 `OverflowError` |
| `rect(r, phi)` | 极坐标转复数 `r*(cos(phi)+i*sin(phi))`；含 `inf`/`nan` 特殊值表 |
| `sin` / `cos` / `tan` | 复数三角（由 `exp` 组合） |
| `sinh` / `cosh` / `tanh` | 复数双曲（由 `sin`/`cos` 组合） |
| `acos` / `asin` / `atan` | 复数反三角；实轴 `|x| > 1` 与 signed-zero 分支按 `cmathmodule.c` 语义 |
| `acosh` / `asinh` / `atanh` | 复数反双曲；`atanh` 含特殊值表与域错误 |
| `isfinite(z)` / `isinf(z)` / `isnan(z)` | 有限/无穷/NaN 判断（返回 `bool`） |
| `isclose(a, b, *, rel_tol=1e-09, abs_tol=0.0)` | 复数近似相等；负/NaN 容差抛 `ValueError("tolerances must be non-negative")`；NaN 比较返回 `False`，同号无穷相等返回 `True` |

- 参数可为 `complex` 实例、`int`/`float` 或实现 `__complex__` 的对象；`rect(r, phi)` 的 `r`/`phi` 按实数转换。
- 分支切割与特殊值遵循 CPython `cmathmodule.c` 行为（如 `acos(C(2,-0.0))`、`atanh(C(2,-0.0))` 的虚部符号）。

### 3.3 示例与输出

```python
import complex
import cmath

C = complex.complex

print(repr(cmath.pi), repr(cmath.e), repr(cmath.tau))
# 3.141592653589793 2.718281828459045 6.283185307179586
print(repr(cmath.inf), repr(cmath.nan), repr(cmath.infj), repr(cmath.nanj))
# inf nan infj nanj

print(repr(cmath.exp(C(0, 0))))              # (1+0j)
print(repr(cmath.sqrt(C(4, 0))), repr(cmath.sqrt(C(-1, 0))))
# (2+0j) 1j
print(repr(cmath.log(C(1, 0))))              # 0j
print(cmath.phase(C(0, 1)))                  # 1.5707963267948966
print(cmath.polar(C(3, 4)))                  # (5.0, 0.9272952180016122)（数值近似）

print(repr(cmath.sin(C(0, 0))), repr(cmath.cos(C(0, 0))), repr(cmath.tan(C(0, 0))))
# 0j (1-0j) 0j
print(repr(cmath.sinh(C(0, 0))), repr(cmath.cosh(C(0, 0))), repr(cmath.tanh(C(0, 0))))
# 0j (1+0j) 0j

# 反三角/反双曲（示例为近似值）
print(cmath.acos(C(0.3, 0.4)))
# (1.2901667645030908-0.4051123371780309j)
print(cmath.atanh(C(0.5, 0)))
# (0.5493061443340549+0j)

# 实轴 |x| > 1 与 signed-zero 分支
print(repr(cmath.acos(C(2, 0))), repr(cmath.acos(C(2, -0.0))))
# -1.3169578969248166j 1.3169578969248166j
print(repr(cmath.asin(C(2, 0))), repr(cmath.asin(C(-2, 0))))
# (1.5707963267948966+1.3169578969248166j) (-1.5707963267948966+1.3169578969248166j)
print(repr(cmath.atanh(C(2, 0))), repr(cmath.atanh(C(2, -0.0))))
# (0.5493061443340549+1.5707963267948966j) (0.5493061443340549-1.5707963267948966j)

print(cmath.isfinite(C(1, 2)), cmath.isfinite(C(cmath.inf, 0)),
      cmath.isinf(C(cmath.inf, 0)), cmath.isinf(C(1, 2)),
      cmath.isnan(C(cmath.nan, 0)), cmath.isnan(C(1, 2)))
# True False True False True False
print(cmath.isclose(C(1, 2), C(1, 2.0000000001)),
      cmath.isclose(C(1, 2), C(5, 7)),
      cmath.isclose(C(1, 2), C(1, 2.1), abs_tol=0.2))
# True False True
```

特殊值与错误：

```python
import complex, cmath
C = complex.complex

print(repr(cmath.rect(float('inf'), 0)), repr(cmath.rect(-float('inf'), 0)),
      repr(cmath.rect(float('nan'), 0)), repr(cmath.rect(float('inf'), 1)),
      repr(cmath.rect(0, float('inf'))))
# (inf+0j) (-inf-0j) (nan+0j) (inf+infj) 0j

cmath.log(C(0, 0))             # ValueError("math domain error")
cmath.atan(C(0, 1))            # ValueError("math domain error")
cmath.exp(C(1000, 0))          # OverflowError("math range error")
cmath.cosh(1000)               # OverflowError
cmath.sinh(1000)               # OverflowError
cmath.log(2, 1)                # ValueError("math domain error")
cmath.rect(1, float('inf'))    # ValueError("math domain error")
cmath.isclose(1, 1, rel_tol=-1)  # ValueError("tolerances must be non-negative")

print(cmath.isclose(C(cmath.nan, 0), C(cmath.nan, 0)),
      cmath.isclose(C(cmath.inf, 0), C(cmath.inf, 0)),
      cmath.isclose(C(cmath.inf, 0), C(-cmath.inf, 0)))
# False True False
```

---

## 4. 限制与注意事项

1. **复数不是内建类型，且无 `1j` 字面量**：必须 `import complex` 后使用 `complex.complex(...)`；`x = 1j` 是 `SyntaxError`，字符串形式 `complex.complex('1j')` 可用。
2. **`real`/`imag` 只读**：`z.real = ...` / `z.imag = ...` 抛 `AttributeError`；但实例可自由赋其他任意属性（CPython 内建 `complex` 不允许），业务代码不要依赖该偏差。
3. **无 `__format__`**：不支持格式化说明符（如 `f'{z:.2f}'`）；需要格式化时先手动取 `real`/`imag` 或 `repr(z)`。
4. **不支持大小比较**：`<`/`<=`/`>`/`>=` 抛 `TypeError`；仅支持 `==`/`!=`。
5. **`pow(z, w, m)` 三参偏差**：引擎入口先拒绝三参 `pow` 抛 `TypeError`；CPython 为 `ValueError("complex modulo")`。直接调用 `z.__pow__(w, m)` 会抛 `ValueError("complex modulo")`。
6. **`hash` 数值可能不同**：`complex.__hash__` 按 CPython 公式 `hash(real) + 1000003*hash(imag)` 做 64 位回绕、`-1` 归一为 `-2`，但本仓浮点 `hash` 结果可能与 CPython 数值不同；相等对象的 hash 在仓内保持一致。
7. **无 `float()`/`int()` 转换**：`float(C(1,2))`、`int(C(1,2))` 抛 `TypeError`（复数不能直接转实数）。
8. **`_complex.pil` 依赖**：`import complex` 本身不要求 `_complex.pil`；但 `abs(z)`、大指数 `z ** w`（`|n| > 100` 或非整数/非有限指数）与 `import cmath` 需要 `_complex.pil`。`embed` 单文件构建不含 `_complex.pil` 时，纯构造/解析/repr/四则/hash/小整数幂仍可用，`abs`/`pow`/`cmath` 报 `ImportError`。
9. **`cmath` 域/溢出错误**：`log(0)`、`log(z, 1+0j)`、`atan(1j)`、`atanh` 实轴奇异点、`rect` 非法特殊值等抛 `ValueError`；`exp`/`cosh`/`sinh`/`polar` 有限输入溢出抛 `OverflowError`；`isclose` 负/NaN 容差抛 `ValueError`。
10. **分支切割与 signed-zero**：`acos`/`asin`/`atanh` 等在实轴 `|x| > 1` 与 `±0.0` 上按 CPython `cmathmodule.c` 语义返回不同符号的虚部；浮点边界比较请用 `cmath.isclose` 或容差。
11. **无进程级可变状态**：`_complex` 为纯双精度函数；`complex` 实例为普通脚本对象；对象不可跨 `threads` VM 共享；每 VM 独立 GC。
12. **外置插件/构建**：`_complex.pil` 由 `src/ext/complex/complex_core.cpp` 编译为 `build/Lib/_complex.pil`（ABI v12）；修改后 `PIL=_complex ./build.sh release` 重建；ABI 升级需 `PIL=all`。

---

## 5. 构建与验证

### 5.1 构建

```bash
PIL=_complex ./build.sh release
```

- 原生插件：`build/Lib/_complex.pil`（源码 `src/ext/complex/complex_core.cpp`，ABI v12）；脚本模块：`stdlib/complex.pyl`、`stdlib/cmath.pyl`。
- `_complex` 原生导出：`abs(re, im)`、`phase(re, im)`、`exp(re, im)`、`log(re, im)`、`sqrt(re, im)`、`pow(a_re, a_im, b_re, b_im)`；返回 `float` 或 `[re, im]` 列表（内部原语，业务代码使用 `complex`/`cmath` 即可）。

### 5.2 验证状态与命令

离线用例：

```text
516_complex.pyl                         构造/解析/repr/四则/反射/幂/比较/hash/
                                         abs/conjugate/只读属性/错误路径/1j 语法拒绝
517_cmath.pyl                           常量/exp/log/log10/sqrt/phase/polar/rect/
                                         三角/双曲/反函数/isclose/is* /分支切割与域错误
776_audit_datetime_cmath_complex.pyl    审核回归：字符串下划线/Decimal/Fraction/
                                         __float__/__complex__、cmath 溢出/rect 特殊值/
                                         isclose/acosh、复数转换
```

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\516_complex.pyl
build\pylua.exe tests\suite\517_cmath.pyl
build\pylua.exe tests\suite\776_audit_datetime_cmath_complex.pyl
```

- 本机 2026-12-28 已运行上述用例，均通过。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)（`complex`/`cmath` 与 `numbers`/`fractions`/`statistics` 的数值库定位）
- [已知问题](../已知问题.md)（`complex`/`cmath` 条目：`1j`、三参 `pow`、hash、embed）
- [使用说明](../使用说明.md)（外置 `.pil` 插件与模块总览）
- [子模块索引](README.md)
- 源码：`stdlib/complex.pyl`、`stdlib/cmath.pyl`、`src/ext/complex/complex_core.cpp`
- 用例：`tests/suite/516_complex.pyl`、`tests/suite/517_cmath.pyl`、`tests/suite/776_audit_datetime_cmath_complex.pyl`

# decimal 模块（原生内核 `_decimal` + 脚本前端 `decimal`）设计与使用说明

> 原生内核：`_decimal`，源码 `src/runtime/decimal_mod.cpp`（libmpdec 2.5.1），惰性注册
> 脚本前端：`stdlib/decimal.pyl`
> 相关：[math](math.md)、`fractions`/`statistics`（标准库）

## 1. 定位与设计

`decimal` 采用“**C++ libmpdec 核心 + 脚本异常/格式/门面**”两层：

- **`_decimal` 原生内核**：
  - `Decimal`（`PK_DECIMAL`）与 `Context`（`PK_DECCTX`）原生类型；
  - 运算：加/减/乘/除/整除/取模/幂/开方/比较/量化（`quantize`）/取整/正规化/转字符串等，数值算法走 libmpdec 2.5.1；
  - `Context` 属性：`prec/rounding/Emin/Emax/capitals/clamp/flags/traps` 等；`Context` 方法含 `copy/clear_flags/Etiny/Etop/create_decimal/...`；
  - 模块级 `getcontext/setcontext/localcontext`（`localcontext` 上下文管理器在脚本层）、舍入常量 `ROUND_*`、`MAX_PREC/MAX_EMAX/MIN_EMIN/MIN_ETINY`；
  - 信号/异常：`_use_exceptions(...)` 由脚本前端注册异常类；运算触发信号时按 `traps` 抛对应异常或置 `flags`；
  - `Decimal` 支持精确整数运算；`Decimal op float` 抛 `TypeError`；比较与 `int/float` 精确；`hash` 与等值数值一致；
  - `//` 与 `%` 为 IBM 十进制规范截断语义（`-7 // 2 == -3`、`-7 % 2 == -1`），不是 Python 整数 floor 语义；
  - `as_tuple()` 返回普通三元组（无 `DecimalTuple` 具名元组）；`create_decimal` 字符串语法错抛 `ValueError`（CPython 为 `InvalidOperation`）；`'n'` 格式类型按 `'g'` 处理（无 locale 分组）。
- **`decimal` 脚本前端**：
  - 异常层级：`DecimalException` 及其子类（`Clamped/InvalidOperation/DivisionByZero/Inexact/Rounded/Subnormal/Overflow/Underflow/FloatOperation`）；
  - `DefaultContext`、`BasicContext`、`ExtendedContext`；`localcontext(ctx=None, **kwargs)` 上下文管理器；
  - `__format__` 引擎（脚本层解析 fill/align/sign/#/0/width/,/prec/type，数值渲染调 `_decimal._fmt`）；
  - 门面再导出 `Decimal/Context/getcontext/setcontext/ROUND_*/MAX_*`。
- **状态归属**：当前 context 是每 VM 状态（不是线程全局）；同一 VM 内 `setcontext` 影响后续运算；不同 VM 独立。

## 2. 接口概览

### 2.1 原生内核 `_decimal`

| 接口 | 说明 |
|---|---|
| `Decimal(value='0')` | 从字符串/整数/元组/float 构造（float 需精确转换规则） |
| `Context(prec=..., rounding=..., Emin=..., Emax=..., ...)` | 创建上下文 |
| `getcontext()` / `setcontext(ctx)` | 读取/设置当前 VM 上下文 |
| `ROUND_UP/DOWN/CEILING/FLOOR/HALF_UP/HALF_DOWN/HALF_EVEN/05UP/TRUNC` | 舍入常量 |
| `MAX_PREC/MAX_EMAX/MIN_EMIN/MIN_ETINY` | 范围常量 |
| `_use_exceptions(...)` | 脚本前端注册异常类（内部） |

### 2.2 脚本前端 `decimal`

- 导出上述全部接口；
- `localcontext(ctx=None, **kwargs)`；
- 异常类：`DecimalException`、`Clamped`、`InvalidOperation`、`DivisionByZero`、`Inexact`、`Rounded`、`Subnormal`、`Overflow`、`Underflow`、`FloatOperation`；
- `DefaultContext`、`BasicContext`、`ExtendedContext`；
- `Decimal` 方法/属性：`quantize`、`to_integral_value`、`normalize`、`as_tuple`、`as_integer_ratio`、`is_finite/is_nan/is_infinite/is_signed/is_qnan/is_snan`、`copy_abs/copy_neg/copy_sign`、`compare`、`max/min`、`sqrt`、`exp/ln/log10` 等（按内核实现）。

## 3. 使用示例

```python
import decimal

d = decimal.Decimal('1.50') + decimal.Decimal('2.25')
print(str(d), d == decimal.Decimal('3.75'))
print(str(d * 2))
print(str(decimal.Decimal('10') / decimal.Decimal('4')))

print(str(decimal.Decimal('1.2345').quantize(decimal.Decimal('0.01'))))
print(str(decimal.Decimal('-7') // decimal.Decimal('2')),
      str(decimal.Decimal('-7') % decimal.Decimal('2')))

with decimal.localcontext() as ctx:
    ctx.prec = 5
    print(str(decimal.Decimal(1) / decimal.Decimal(3)))
print(str(decimal.Decimal(1) / decimal.Decimal(3))[:10])

print(decimal.Decimal('0.1') + decimal.Decimal('0.2') == decimal.Decimal('0.3'))

try:
    decimal.Decimal('1.0') + 0.1
except TypeError:
    print('float op rejected')
```

预期输出（除法按当前默认精度 28 位）：

```
3.75 True
7.50
2.5
1.23
-3 -1
0.33333
0.33333333
True
float op rejected
```

## 4. 限制与注意事项

- **与 CPython 的偏差**：
  - `as_tuple()` 返回普通三元组，无 `DecimalTuple` 具名元组；
  - `create_decimal` 字符串语法错抛 `ValueError`（CPython 抛 `InvalidOperation`）；
  - `'n'` 格式类型按 `'g'` 处理，无 locale 数字分组；
  - 个别 libmpdec 版本/平台差异可能影响极端精度/舍入边界，跨平台金融计算应固定 context 并做对拍。
- **float 混合运算**：`Decimal + float` 抛 `TypeError`（不隐式转换）；需要从 float 构造请用 `Decimal(str(x))` 或 `Decimal.from_float`（若提供）。
- **上下文是每 VM 当前状态**：`setcontext`/`localcontext` 修改会影响同一 VM 内其他代码；并发/多任务场景请显式传 `context=` 参数或使用 `localcontext`。
- **`//`/`%` 语义**：IBM 截断语义与 Python 整数不同；负数运算需注意符号。
- **性能**：libmpdec 适合高精度十进制；普通浮点批量计算用 `float`/`math` 更快。
- **异常开关**：`traps` 字典控制信号是否抛异常；默认 `DivisionByZero/Overflow/InvalidOperation` 等为 trap；修改 context 时注意恢复。
- **线程**：context 属于 VM；跨 VM 线程不要共享 `Decimal` 对象（值对象不可跨 VM 传递）。

## 5. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)（`decimal` 偏差清单）
- [math 模块](math.md)
- [语言规范：数值](../语言规范.md)

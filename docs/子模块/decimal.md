# decimal 模块使用说明及示例

> 模块名：`decimal`（脚本前端 `stdlib/decimal.pyl`）+ `_decimal`（内置原生内核 `src/runtime/decimal_mod.cpp`，libmpdec 2.5.1）
> 数值内核：`src/core/decimal.cpp`（值构造、算术、比较、哈希、字符串/整数/浮点转换）
> 语义基线：CPython 3.12 `decimal` 主要接口与 libmpdec 十进制语义
> 回归用例：`tests/suite/323_decimal.pyl`、`354_decimal_missing_args.pyl`、`355_decimal_huge_exponent.pyl`、`721_p2_decimal_nul.pyl`、`774_audit_decimal_native.pyl`、`910_decimal_int_fastpath.pyl`
> 相关：[math](math.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[序列化](../标准库说明.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import decimal
  ▼
stdlib/decimal.pyl                    脚本前端
  │  异常层级（DecimalException 及 9 个信号子类）
  │  localcontext / DefaultContext / BasicContext / ExtendedContext
  │  __format__ 引擎（解析 fill/align/sign/#/0/width/,/.prec/type）
  │  numbers.Number.register(Decimal)
  │  门面再导出 Decimal / Context / getcontext / setcontext / ROUND_* / MAX_*
  ▼
_decimal 内置原生模块                 src/runtime/decimal_mod.cpp（惰性注册）
  │  PK_DECIMAL（Decimal）与 PK_DECCTX（Context）原生类型
  │  算术、比较、量化、取整、科学计数法/工程计数法、格式化原语
  │  getcontext/setcontext/copy_context、信号注册、Context 属性拦截
  ▼
src/core/decimal.cpp                  值与运算核心
  │  Decimal 构造/转换、运算符、比较、哈希、str/repr/int/float/bool
  │  信号检查（flags/traps）与异常抛出
  ▼
third_party/libmpdec 2.5.1            十进制浮点算法库（编进宿主，非 .pil）
```

- **脚本前端 `decimal`**：提供与 CPython 接近的模块形状、异常继承层级、`localcontext`、`__format__` 格式规范解析、预置 Context 与 `numbers.Number` 注册。`import decimal` 会导入 `_decimal`，触发原生模块注册并完成 `_use_exceptions(...)` 注册。
- **原生内核 `_decimal`**：`Decimal` 与 `Context` 都是原生值类型（`PK_DECIMAL` / `PK_DECCTX`）；数值计算直接调用 libmpdec 2.5.1，热路径不经过脚本层。
- **内置而非外置 `.pil`**：libmpdec 2.5.1 编入宿主（与 yyjson/miniz 同口径），没有 `_decimal.pil` 产物，也不存在运行期动态库依赖；部署单文件可执行体不需要额外携带 decimal 插件。
- **状态归属**：当前 decimal 上下文是**每 VM 状态**（`vm.dec_ctx`），不是线程全局；同一 VM 内 `setcontext`/`localcontext` 影响后续运算，不同 VM 独立。`decimal` 模块的 `_spec_cache` 等脚本状态也随 VM 的模块表隔离。
- **对象生命周期**：`Decimal` 对象持有 `mpd_t*`，由 GC 管理（`T_DECIMAL`）；`Context` 持有 `flags`/`traps` 字典及标量字段，由 GC 管理（`T_DECCTX`）。`serialize.dumps/loads` 支持 `Decimal` 值（见 §3.8）。

### 1.2 信号与异常模型

decimal 的异常不是普通 Python 异常分支，而是 **libmpdec 信号（status）+ 每 Context 的 `flags`/`traps` 字典**：

- 每次可能产生信号的运算返回后，内核按 status 逐项检查 9 个信号；
- 若 `flags` 存在，将 `flags[信号类] = True`；
- 若 `traps[信号类]` 为 `True`，抛出对应异常类；否则仅记录 flag 并返回结果（通常为 `NaN`、`Infinity` 或舍入后的值）。

9 个信号类及继承关系：

```text
ArithmeticError
└── DecimalException
    ├── Clamped
    ├── InvalidOperation
    ├── DivisionByZero（同时继承 ZeroDivisionError）
    ├── Inexact
    ├── Rounded
    ├── Subnormal
    ├── Overflow（同时继承 Inexact、Rounded）
    ├── Underflow（同时继承 Inexact、Rounded）
    └── FloatOperation（同时继承 TypeError）
```

- 异常实例的 `args` 为单元素列表形式：`([信号类],)`，例如 `DivisionByZero().args == ([decimal.DivisionByZero],)`。
- 默认 Context：`prec=28`、`rounding=ROUND_HALF_EVEN`、`Emin=-999999`、`Emax=999999`、`capitals=1`、`clamp=0`；`flags` 全为 `False`；`traps` 默认开启 `InvalidOperation`、`DivisionByZero`、`Overflow`，其余（含 `Inexact`、`Rounded`、`FloatOperation` 等）默认不陷阱。
- 修改 `ctx.traps[信号类] = True/False` 即可逐信号控制是否抛异常；`ctx.clear_flags()` 清除已置位 flags，`ctx.clear_traps()` 关闭所有陷阱。
- `FloatOperation` 是脚本层/构造层信号：`Decimal(float)`、`Decimal.from_float(float)`、`Context.create_decimal_from_float(float)` 触发；默认不陷阱，因此不会中断 float 构造，但会置 flag。`Decimal` 与 `float` 的算术运算不触发该信号，而是直接抛 `TypeError`。

### 1.3 数值语义要点

- **精度与舍入**：所有算术结果按当前 Context 的 `prec` 舍入，舍入模式由 `rounding` 决定；`+d`、`-d`、`abs(d)` 也走 Context 舍入。
- **混合运算**：`Decimal` 与 `int` / `Int64` / `BigInt` 可精确混合运算；`Decimal` 与 `float` 的算术运算抛 `TypeError`；比较（`==`/`<`/`>` 等）支持 `int`/`float`，float 会精确展开后比较。
- **构造 float**：`Decimal(0.1)` 按 IEEE-754 二进制值精确展开，而不是按十进制 `0.1`；需要十进制字面量请用字符串 `Decimal('0.1')`。
- **整除与取模**：`//`、`%` 与 `divmod()` 遵循 IBM 十进制规范（向零截断、余数符号随被除数），不是 Python 整数 `floor` 语义：
  - `Decimal('-7') // Decimal('2') == Decimal('-3')`
  - `Decimal('-7') % Decimal('2') == Decimal('-1')`
- **比较与哈希**：数值相等即可比较/作字典键；`Decimal('1.5') == 1.5` 为真，`Decimal('0.1') == 0.1` 为假（float 0.1 的精确值与十进制 0.1 不同）。相等数值的 `hash` 与同值 `int`/`float` 对齐；`Decimal('NaN') == Decimal('NaN')` 为假，qNaN 可哈希（返回整数），sNaN 的 `hash()` 抛 `TypeError`。
- **特殊值**：支持 `Infinity`、`-Infinity`、`NaN`、`-NaN`、`sNaN`（信号 NaN）；字符串解析大小写不敏感，支持前导/尾随 Unicode 空白（内部空白非法）。
- **字符串形态**：`str(d)` 使用 libmpdec 科学计数形态（例如 `str(Decimal('1e7')) == '1E+7'`），`repr(d)` 为 `Decimal('...')`；`to_eng_string()` 为工程计数法（指数按 3 的倍数）。
- **整数/浮点转换**：`int(d)` 向零截断；`float(d)` 转 IEEE double；`round(d)` 使用 `ROUND_HALF_EVEN`（不随当前 Context 的 `rounding` 改变），`round(d, n)` 按 `1E-n` 量化；`bool(d)` 对零为假，对 NaN/Inf 为真。
- **性能**：libmpdec 适合金融/高精度十进制；普通浮点批量计算用 `float`/`math` 更快。`int(Decimal)` 对小系数/常见指数有直接 limb→uint64 快路径（见用例 910）。

---

## 2. 模块接口

### 2.1 模块级名称

| 名称 | 说明 |
|---|---|
| `Decimal` | 十进制值类型；`Decimal(value='0')`（无参为 `0`；不支持关键字参数） |
| `Context` | 上下文类型：精度、舍入、指数范围、flags/traps 与上下文方法 |
| `getcontext()` | 返回当前 VM 的当前 Context（可直接修改其字段） |
| `setcontext(ctx)` | 设置当前 Context；参数必须是 `Context`，否则 `TypeError` |
| `localcontext(ctx=None, **kwargs)` | 返回上下文管理器；进入时临时切换 Context，退出时恢复 |
| `DefaultContext` | 默认 Context 实例（`Context()`：prec=28、HALF_EVEN、默认 traps） |
| `BasicContext` | 简化预置：`Context(prec=9, rounding=ROUND_HALF_UP)` |
| `ExtendedContext` | 简化预置：`Context(prec=9, rounding=ROUND_HALF_EVEN)` |
| `ROUND_UP` / `ROUND_DOWN` / `ROUND_CEILING` / `ROUND_FLOOR` / `ROUND_HALF_UP` / `ROUND_HALF_DOWN` / `ROUND_HALF_EVEN` / `ROUND_05UP` / `ROUND_TRUNC` | 舍入模式字符串常量 |
| `MAX_PREC` / `MAX_EMAX` / `MIN_EMIN` / `MIN_ETINY` | 范围常量：`999999999999999999` / `999999999999999999` / `-999999999999999999` / `-1999999999999999997` |
| `DecimalException` 及 9 个信号子类 | 异常层级，见 §1.2 |
| `HAVE_THREADS` | 兼容常量，脚本层设为 `True`；实际上下文仍是每 VM 状态 |

> 私有模块 `_decimal` 还暴露 `_use_exceptions(...)`、`_set_format_hook(...)`、`_sci(...)`、`_eng(...)`、`_fmt(...)`、`getdefaultcontext()`、`copy_context(ctx)` 等内部接口；业务代码应使用公开的 `decimal`，不要依赖这些下划线名称。

### 2.2 `Decimal` 构造

`Decimal(value)` 支持以下输入；`Decimal()` 无参等价 `Decimal('0')`。构造函数不接受关键字参数，位置参数多于 1 个抛 `TypeError`。

| 输入 | 行为 |
|---|---|
| `Decimal` | 拷贝值（独立 `mpd_t` 副本） |
| `int` / `Int64` / `BigInt` | 精确转换 |
| `float` | 按 IEEE-754 精确二进制值转换（触发 `FloatOperation` 信号，默认不陷阱） |
| `str` | 解析十进制/科学计数/特殊值；剥除首尾 Unicode 空白；内嵌 NUL 抛 `ValueError`；语法错误抛 `ValueError` |
| `tuple` | `(sign, digits, exponent)`：`sign` 为 `0`/`1`；`digits` 为 `0..9` 的整数序列（空序列按 `0`）；`exponent` 为整数，或 `'n'`/`'N'`/`'F'` 表示 qNaN/sNaN/Infinity |
| 其他类型 | `TypeError` |

相关类方法：

- `Decimal.from_float(f)`：按二进制精确展开 float（与 `Decimal(f)` 同值）并触发 `FloatOperation` 信号；也接受 `int`。
- `Context.create_decimal(x)`：按该 Context 构造并舍入（拒绝 float，抛 `TypeError`）；字符串语法错误当前抛 `ValueError`（偏差）。
- `Context.create_decimal_from_float(f)`：精确转换 float 后按 Context 舍入，触发 `FloatOperation` 信号。

### 2.3 `Decimal` 方法

| 类别 | 方法/属性 | 说明 |
|---|---|---|
| 表示/转换 | `as_tuple()` | 返回普通三元组 `(sign, digits_tuple, exponent)`；NaN/Inf 的 exponent 为 `'n'`/`'N'`/`'F'`（无 `DecimalTuple` 具名元组） |
| | `as_integer_ratio()` | 返回最简 `(numerator, denominator)`；NaN/Inf 抛 `ValueError`；指数绝对值过大（> 1,000,000）抛 `OverflowError` |
| | `to_eng_string(context=None)` | 工程计数法字符串 |
| | `adjusted()` / `logb()` | 调整指数 / 指数值 |
| | `number_class(context=None)` | 类型分类字符串（`+Normal`、`-Zero`、`+Infinity`、`NaN` 等） |
| | `copy()` / `copy_abs()` / `copy_negate()` / `copy_sign(other)` | 拷贝/绝对值/取负/按 other 设置符号 |
| | `conjugate()` / `real` / `imag` / `radix()` | 共轭（同值）、实部（自身）、虚部（`0`）、进制（`10`） |
| 算术/量化 | `quantize(exp, rounding=None, context=None)` | 量化到 `exp` 的指数；第二位传 Context 时按 legacy 形式直接作为 context |
| | `normalize(context=None)` | 去除尾随零（规范形） |
| | `to_integral_value(rounding=None, context=None)` | 取整到整数（不产生 Inexact/Rounded 信号） |
| | `to_integral_exact(rounding=None, context=None)` | 取整并产生 Inexact/Rounded 信号 |
| | `to_integral(rounding=None, context=None)` | `to_integral_value` 的别名 |
| | `sqrt(context=None)` / `exp(context=None)` / `ln(context=None)` / `log10(context=None)` | 开方/指数/自然对数/常用对数 |
| | `fma(other, third, context=None)` | 融合乘加 `self * other + third` |
| | `plus(context=None)` / `minus(context=None)` / `apply(context=None)` | 一元加/减（施 Context 舍入）；`apply` 是 `plus` 别名 |
| 比较/极值 | `compare(other, context=None)` | 返回 `-1`/`0`/`1`；qNaN 安静返回 NaN，sNaN 信号 `InvalidOperation`；允许 float |
| | `compare_signal(other, context=None)` | 返回 `-1`/`0`/`1`，NaN 恒信号 |
| | `compare_total(other)` / `compare_total_mag(other)` | 全序比较（含 NaN 与符号） |
| | `max` / `max_mag` / `min` / `min_mag` | 与另一数值比较并取值（接受可选 context） |
| 十进制位操作 | `logical_and` / `logical_or` / `logical_xor` / `logical_invert` | 按 Context 精度的十进制逻辑运算 |
| | `rotate(other, context=None)` / `shift(other, context=None)` / `scaleb(other, context=None)` | 十进制系数循环移位/移位/按 10 的幂缩放 |
| | `remainder_near(other, context=None)` | 最近余数 |
| | `next_minus(context=None)` / `next_plus(context=None)` / `next_toward(other, context=None)` | 相邻可表示值 |
| | `same_quantum(other)` | 两数指数/量子是否相同 |
| 谓词 | `is_canonical()` / `is_finite()` / `is_infinite()` / `is_nan()` / `is_qnan()` / `is_snan()` / `is_signed()` / `is_zero()` / `is_integer()` / `is_subnormal(context=None)` | 状态判断 |
| 类方法 | `from_float(f)` | 从 int/float 精确构造 |

- 多数接受 `context=` 的方法同时支持位置参数形式；`quantize`、`to_integral*` 的 `rounding=` 可覆盖当前 Context 的舍入模式。
- 未在表中出现的 CPython Decimal 方法（如 `is_normal` 等）当前未实现。

### 2.4 `Decimal` 运算符与内置函数

| 表达式/函数 | 说明 |
|---|---|
| `d1 + d2`、`d1 - d2`、`d1 * d2`、`d1 / d2`、`d1 ** d2` | 按当前 Context 舍入；支持与 int/BigInt 混合；与 float 混合抛 `TypeError` |
| `d1 // d2`、`d1 % d2`、`divmod(d1, d2)` | IBM 截断语义（向零、余数符号随被除数） |
| `+d`、`-d`、`abs(d)` | 一元运算，施 Context 舍入 |
| `==`、`!=`、`<`、`<=`、`>`、`>=` | 与 Decimal/int/float 精确比较；NaN 的有序比较触发 `InvalidOperation`（默认陷阱） |
| `str(d)`、`repr(d)` | 科学计数文本 / `Decimal('...')` |
| `int(d)`、`float(d)`、`bool(d)` | 截断取整 / IEEE double / 零值假（NaN/Inf 真） |
| `round(d)`、`round(d, ndigits)` | 使用 `ROUND_HALF_EVEN`；`ndigits` 给定时量化到 `1E-ndigits` |
| `hash(d)` | 与相等数值的 int/float 哈希对齐；qNaN 返回整数；sNaN 抛 `TypeError` |
| `format(d, spec)` / f-string / `%` | 见 §2.7 |

### 2.5 `Context` 接口

**构造：** `Context(prec=None, rounding=None, Emin=None, Emax=None, capitals=None, clamp=None, flags=None, traps=None)`；字段可按位置或关键字传入，`None` 保持默认；`flags`/`traps` 必须是 `dict`，传入时按键复制到新 Context。

**可读写属性：**

| 属性 | 默认 | 校验/说明 |
|---|---|---|
| `prec` | `28` | 精度，范围 `[1, MAX_PREC]`；非整数抛 `TypeError`，越界抛 `ValueError` |
| `rounding` | `ROUND_HALF_EVEN` | 必须是 `ROUND_*` 字符串常量，否则 `ValueError` |
| `Emin` | `-999999` | 范围 `[MIN_EMIN, 0]` |
| `Emax` | `999999` | 范围 `[0, MAX_EMAX]` |
| `capitals` | `1` | `0`/`1`，影响指数/特殊值字母大小写风格 |
| `clamp` | `0` | `0`/`1` |
| `flags` | 9 键全 `False` 的 dict | 键为 9 个信号类；赋值必须是 `dict` |
| `traps` | 默认 `InvalidOperation`/`DivisionByZero`/`Overflow` 为 `True`，其余 `False` | 键为 9 个信号类；赋值必须是 `dict` |

**方法：**

| 类别 | 方法 |
|---|---|
| 算术/量化 | `abs`、`add`、`subtract`、`multiply`、`divide`、`divideint`、`remainder`、`remainder_near`、`divmod`、`power`（可接模数）、`fma`、`sqrt`、`exp`、`ln`、`log10`、`logb`、`plus`、`minus`、`normalize`、`quantize`、`to_integral`、`to_integral_value`、`to_integral_exact`、`ceil`、`floor`、`max`、`max_mag`、`min`、`min_mag`、`logical_and`、`logical_or`、`logical_xor`、`rotate`、`shift`、`scaleb`、`same_quantum`、`next_minus`、`next_plus`、`next_toward` |
| 转换/分类 | `create_decimal`、`create_decimal_from_float`、`to_sci_string`、`to_eng_string`、`number_class` |
| 状态/管理 | `copy`、`clear_flags`、`clear_traps`、`Etiny`、`Etop`、`__enter__`、`__exit__` |

- Context 方法使用**自身**的 `prec/rounding/Emin/Emax/flags/traps`，并把信号记到自身 `flags`/`traps`，不改变当前 Context。
- `Etiny() = Emin - (prec - 1)`；`Etop() = Emax - (prec - 1)`。
- `Context.copy()` 深拷贝标量字段并复制 `flags`/`traps` 字典。
- `with ctx:` 可用：`__enter__` 把 `ctx` 设为当前并返回自身，`__exit__` 恢复进入前的当前 Context（不吞异常）。
- 本仓 Context 未实现 CPython 的全部 Context 方法（例如 `compare`/`compare_signal`/`compare_total`/`compare_total_mag`、`logical_invert` 等；比较与 `logical_invert` 在 `Decimal` 方法上提供）。

### 2.6 `localcontext` 与 `setcontext`

```python
with decimal.localcontext() as ctx:      # 复制当前 Context
    ctx.prec = 5
    ...

with decimal.localcontext(prec=6) as ctx:  # 复制当前 Context 并覆盖字段
    ...

with decimal.localcontext(my_ctx) as ctx:  # 直接使用 my_ctx（不复制）
    ...

with decimal.localcontext(my_ctx, prec=6) as ctx:  # 复制 my_ctx 再覆盖字段
    ...
```

- `localcontext()` 无 `ctx`：复制当前 Context；`ctx` 且无 `kwargs`：直接使用该 Context 对象；传入 `kwargs` 时复制 `ctx`（或当前 Context）再 `setattr`；未知关键字抛 `TypeError`。
- 进入时保存旧 Context，退出时（包括异常路径）恢复旧 Context；返回的新 Context 在 `with` 块内为当前 Context。
- `setcontext(ctx)` 直接替换当前 Context；`getcontext()` 返回当前 Context 对象本身（修改其字段会立即影响后续运算）。

### 2.7 格式化（`format` / f-string / `%`）

`decimal` 前端实现了 `__format__` 引擎（脚本层解析格式规范，数值渲染调用 `_decimal._fmt`）。格式规范文法：

```text
[[fill]align][sign][#][0][width][,][.precision][type]
```

- `fill`/`align`：`fill` 任意单字符 + `align` 为 `<`/`>`/`^`；数值默认右对齐（`>`）；`fill` 与 `align` 同时存在时按指定对齐。
- `sign`：`+`、`-`（默认）、空格；`#` 保留备选形式；`0` 零填充（符号后补零，特值 NaN/Infinity 不补零）；`,` 千分位分组；`.precision` 小数位数。
- `type`：
  - 空类型：按 `str(d)`（科学计数形态）输出；空类型不允许 `,`（抛 `ValueError`）；
  - `e`/`E`、`f`/`F`、`g`/`G`、`%`：由 libmpdec 渲染；`%` 乘以 100 并附加 `%`；
  - `n`：按 `g` 处理（无 locale 分组，偏差见 §5）；
  - 非法类型/非法 spec 抛 `ValueError`。
- 特殊值 `NaN`/`sNaN`/`Infinity` 的精度被忽略，符号与 `%` 保留；零填充对特值退化为空格填充。
- `%` 旧式格式化（`'%.2f %d' % (d1, d2)`）通过 `__float__`/`__int__` 工作：`%f` 先转 float，`%d` 先转 int（向零截断）。

### 2.8 与其他模块的集成

- `numbers.Number.register(Decimal)`：`isinstance(Decimal(1), numbers.Number)` 为 `True`。
- `serialize.dumps/loads` 支持 `Decimal` 值（含 `NaN`/`Infinity`），可跨 VM 传递；见 §3.8。
- `json.dumps(Decimal(...))` 默认抛 `TypeError`（无 `default=` 时不会隐式转字符串），需要时自行提供转换。
- 与 `fractions`/`statistics` 的互操作不在当前实现范围内（`fractions` 无 `Decimal` 构造/`from_decimal`）。

---

## 3. 使用示例

> 以下示例在 `build/pylua.exe` 上运行验证；输出以 `# =>` 标注。

### 3.1 构造、特殊值与表示

```python
from decimal import Decimal as D

print(D(), D('1.50'), D(3), D('  1.5  '), D((1, (1, 2, 3), 2)))
# => 0 1.50 3 1.5 -1.23E+4

print(D('Infinity'), D('-Infinity'), D('NaN'), D('-NaN'), D('sNaN'), D('1e3'))
# => Infinity -Infinity NaN -NaN sNaN 1E+3

print(D(0.1))
# => 0.1000000000000000055511151231257827021181583404541015625
print(D.from_float(0.5), D.from_float(0.1) == D('0.1000000000000000055511151231257827021181583404541015625'))
# => 0.5 True

print(str(D('1e7')), repr(D('1.5')), str(D('-0')), D('1e7').to_eng_string())
# => 1E+7 Decimal('1.5') -0 10E+6
```

- 字符串前后 Unicode 空白会被剥除，内部空白非法；内嵌 NUL 抛 `ValueError`。
- `Decimal(0.1)` 是二进制精确值；需要十进制 `0.1` 请用 `Decimal('0.1')`。

### 3.2 算术、比较与转换

```python
from decimal import Decimal as D

print(D('1.1') + D('2.2'), D('0.1') + D('0.2'), D('1') - D('0.9'))
# => 3.3 0.3 0.1
print(D('1.5') * 2, 3 * D('0.5'), D(2) ** D('10'), D('10') / D('4'))
# => 3.0 1.5 1024 2.5
print(D(10**30) + 1)
# => 1.000000000000000000000000000E+30

print(D('-7') // D('2'), D('-7') % D('2'), divmod(D('7'), D('2')))
# => -3 -1 (Decimal('3'), Decimal('1'))

try:
    D('0.1') + 0.1
except TypeError as e:
    print(e)
# => unsupported operand type(s) for +: 'decimal.Decimal' and 'float'

print(D('1.5') == D('1.50'), D('0.1') == 0.1, D('0.5') == 0.5, D('2') == 2)
# => True False True True
print(D('1.5') < 2, D('1.5') < 1.6, D('2') > D('1.9999'), sorted([D('3'), D('1'), D('2')]))
# => True True True [Decimal('1'), Decimal('2'), Decimal('3')]
print(D('NaN') == D('NaN'), D('NaN') == 1)
# => False False
try:
    D('NaN') < 1
except Exception as e:
    print(type(e).__name__)
# => InvalidOperation

print(int(D('1.5')), int(D('-1.5')), float(D('0.125')), round(D('2.5')), round(D('2.675'), 2))
# => 1 -1 0.125 2 2.68
print(bool(D('0')), bool(D('NaN')), abs(D('-3')), -D('2.5'), +D('1.500'))
# => False True 3 -2.5 1.500

print(hash(D('1.5')) == hash(1.5), hash(D('2')) == hash(2), hash(D('1e30')) == hash(10**30))
# => True True True
print(hash(D('0.125')) == hash(0.125), hash(D('2.50')) == hash(D('2.5')))
# => True True
d = {D('0.5'): 'half', 0.5: 'float'}
print(d[D('0.5')], d[0.5])
# => float float
```

- 默认上下文精度为 28 位，`Decimal(10**30) + 1` 的 `1` 被舍入掉。
- `//`/`%` 是十进制截断语义，不能用整数 `floor` 语义理解负数。
- `round(D('2.5'))` 为 `2`（HALF_EVEN），`round(D('2.675'), 2)` 为 `2.68`。

### 3.3 上下文、`setcontext` 与 `localcontext`

```python
import decimal
from decimal import Decimal as D, Context, ROUND_DOWN, ROUND_HALF_UP, localcontext, getcontext, setcontext

c = getcontext()
print(c.prec, c.rounding, c.Emin, c.Emax, c.capitals, c.clamp)
# => 28 ROUND_HALF_EVEN -999999 999999 1 0
print(c.traps[decimal.InvalidOperation], c.traps[decimal.DivisionByZero],
      c.traps[decimal.Overflow], c.traps[decimal.Inexact])
# => True True True False

c.prec = 5
print(D(1) / D(3))
# => 0.33333
c.prec = 28

c2 = Context(prec=3, rounding=ROUND_DOWN)
print(c2.divide(D(1), D(3)), c2.prec, c2.rounding)
# => 0.333 3 ROUND_DOWN

c3 = Context(prec=10)
print(c3.add(D('1'), D('2')), c3.sqrt(D('2')), c3.power(D('2'), D('10')))
# => 3 1.414213562 1024
print(c3.Etiny(), c3.Etop())
# => -1000008 999990

with localcontext() as lc:
    lc.prec = 4
    print(D(1) / D(7))
# => 0.1429
print(getcontext().prec)
# => 28

with localcontext(prec=6) as lc2:
    print(lc2.prec, D(1) / D(3))
# => 6 0.333333
print(getcontext().prec)
# => 28

old = getcontext()
custom = Context(prec=6, rounding=ROUND_HALF_UP)
setcontext(custom)
print(getcontext() is custom, D(1) / D(3))
# => True 0.333333
setcontext(old)
print(getcontext().prec, getcontext().rounding)
# => 28 ROUND_HALF_EVEN
```

- 修改 `getcontext()` 返回对象会立即影响同一 VM 后续运算；`setcontext` 直接替换当前对象。
- `localcontext()` 退出（包括异常路径）会恢复进入前的 Context；`localcontext(ctx)` 无 `kwargs` 时直接使用 `ctx`，带 `kwargs` 时先复制。
- Context 方法（`c2.divide`、`c3.sqrt` 等）使用 Context 自身参数并把信号记到自身，不改变当前 Context。

### 3.4 信号、陷阱与 flags

```python
import decimal
from decimal import Decimal as D, getcontext

c = getcontext()
try:
    D(1) / D(0)
except decimal.DivisionByZero as e:
    print(isinstance(e, ZeroDivisionError), len(e.args),
          isinstance(e.args[0], list), e.args[0][0] is decimal.DivisionByZero)
# => True 1 True True

print(c.flags[decimal.DivisionByZero])
# => True
c.clear_flags()
print(c.flags[decimal.DivisionByZero])
# => False

c.traps[decimal.Inexact] = True
try:
    D(2) / D(3)
except decimal.Inexact:
    print('inexact trap')
# => inexact trap
c.traps[decimal.Inexact] = False
print(c.traps[decimal.InvalidOperation], c.traps[decimal.Inexact])
# => True False

c.clear_flags()
D(0.1)
print(c.flags[decimal.FloatOperation])
# => True
c.clear_flags()
```

- 异常类继承关系（`DivisionByZero` 同时是 `ZeroDivisionError`，`FloatOperation` 同时是 `TypeError` 等）可用于多态捕获。
- 开启 `Inexact` 陷阱后，不精确的除法（如 `2/3`）会抛 `decimal.Inexact`；关闭后仅置 flag。
- 构造 float 触发 `FloatOperation` 信号（默认不陷阱，仅置 flag）。

### 3.5 常用方法

```python
from decimal import Decimal as D

print(D('2').sqrt(), D('1').exp(), D('10').ln(), D('10').log10())
# => 1.414213562373095048801688724 2.718281828459045235360287471 2.302585092994045684017991455 1
print(D('-1.23e+4').adjusted(), D('-1.23e+4').logb(), D('7').fma(D('6'), D('2')))
# => 4 4 44

print(D('1.414').quantize(D('0.01')), D('2.5').quantize(D('1')), D('3.5').quantize(D('1')))
# => 1.41 2 4
print(D('-1').copy_sign(D('2')), D('-1').copy_abs(), D('1').copy_negate())
# => 1 1 -1

print(D('11').logical_and(D('10')), D('10').logical_or(D('11')),
      D('10').logical_xor(D('11')), D('01').logical_invert())
# => 10 11 1 1111111111111111111111111110

print(D('1.23').normalize(), D('0.01').number_class(), D('0').is_zero(), D('Inf').is_infinite())
# => 1.23 +Normal True True

t = D('-1.23e+4').as_tuple()
print(t[0], t[1], t[2], type(t).__name__)
# => 1 (1, 2, 3) 2 tuple
print(D('1.5').as_integer_ratio(), D('-0.5').as_integer_ratio(), D('2').as_integer_ratio())
# => (3, 2) (-1, 2) (2, 1)

print(D('1').compare(D('2')), D('2').compare_total(D('NaN')),
      D('1').max(D('2')), D('1').min_mag(D('-2')))
# => -1 -1 2 1
print(D('0.1').real, D('0.1').imag, D('0.1').conjugate(), D('0.1').radix())
# => 0.1 0 0.1 10

print(D('1.5').to_integral_value(), D('1.5').to_integral(), D('-1.5').to_integral_exact())
# => 2 2 -2
print(D('32').shift(D('2')), D('32').rotate(D('1')), D('1').scaleb(D('3')), D('7').remainder_near(D('2')))
# => 3200 320 1E+3 -1
print(D('1.23').next_plus(), D('1.23').next_minus(), D('1').next_toward(D('2')))
# => 1.230000000000000000000000001 1.229999999999999999999999999 1.000000000000000000000000001
print(D('1E+2').same_quantum(D('1E+3')), D('1E+2').same_quantum(D('1.00E+3')))
# => False False
```

- `as_tuple()` 返回普通三元组，不是 `DecimalTuple` 具名元组（偏差）。
- `to_integral_value()` 不产生 `Inexact`/`Rounded` 信号；`to_integral_exact()` 会产生；`to_integral()` 是前者别名。
- `same_quantum` 比较的是指数/量子而非数值；`1E+2` 与 `1.00E+3` 量子不同。

### 3.6 格式化

```python
from decimal import Decimal as D

print(format(D('1234.5678'), ',.2f'), format(D('0.125'), '.2%'), format(D('1e+30'), '.6e'))
# => 1,234.57 12.50% 1.000000e+30
print(format(D('-1.5'), '08.2f'), format(D('2.5'), '08.2f'), format(D('-1234.5'), '+012,.2f'))
# => -0001.50 00002.50 -0,001,234.50
print(format(D('1.5'), '.3g'), format(D('1e7')))
# => 1.5 1E+7
print(f'{D("123.45"):>10.1f}|')
# =>      123.4|
print('%.2f %d' % (D('1.5'), D('3.9')))
# => 1.50 3
```

- 空类型按 `str()` 输出，默认右对齐；`08.2f` 零填充在符号之后；`,` 与宽度、零填充组合时按脚本层规则重分组。
- `'n'` 类型按 `'g'` 处理，不做 locale 分组（偏差）。
- `%` 类型把数值乘以 100 并附加 `%`；特殊值 `NaN`/`Infinity` 保留符号与 `%`，忽略精度。

### 3.7 错误与边界

```python
from decimal import Decimal as D, Context

try:
    D('bad')
except Exception as e:
    print(type(e).__name__, e)
# => ValueError Invalid literal for Decimal: 'bad'

try:
    D('12\0x')
except Exception as e:
    print(type(e).__name__)
# => ValueError

try:
    Context(prec=3).create_decimal('bad')
except Exception as e:
    print(type(e).__name__)
# => ValueError

try:
    hash(D('sNaN'))
except Exception as e:
    print(type(e).__name__)
# => TypeError

try:
    int(D('NaN'))
except Exception as e:
    print(type(e).__name__)
# => ValueError

try:
    int(D('Infinity'))
except Exception as e:
    print(type(e).__name__)
# => OverflowError

try:
    float(D('sNaN'))
except Exception as e:
    print(type(e).__name__)
# => ValueError
```

- 字符串语法错误与内嵌 NUL 均抛 `ValueError`；`create_decimal('bad')` 也抛 `ValueError`（CPython 为 `InvalidOperation`，见 §5）。
- `int(NaN)`/`int(sNaN)` 抛 `ValueError`；`int(Infinity)` 抛 `OverflowError`；`float(sNaN)` 抛 `ValueError`。
- 巨大指数：`float(Decimal('1E+100000000000'))` 得到 `inf`/`-inf`/`0.0`；`int(Decimal('1E+100000000000'))` 与 `as_integer_ratio()` 抛 `OverflowError`（可捕获，CPython 为 `MemoryError`）；`hash` 仍返回整数（大指数走规格化哈希）。

### 3.8 `numbers` 与 `serialize` 集成

```python
from decimal import Decimal as D
import numbers
import serialize
import json

print(isinstance(D(1), numbers.Number))
# => True

r = serialize.loads(serialize.dumps({'k': [D('0.1'), D('NaN'), D('-Infinity'), D('1.5e10')]}))
print(r['k'][0] == D('0.1'), r['k'][1].is_nan(), r['k'][2].is_infinite(), r['k'][3] == D('1.5e10'))
# => True True True True

try:
    json.dumps(D('1.5'))
except TypeError:
    print('json TypeError')
# => json TypeError
```

---

## 4. 构建与验证

### 4.1 构建

`decimal` 的原生内核与 libmpdec 编入宿主，不需要生成 `.pil`：

- 源文件：`src/runtime/decimal_mod.cpp`、`src/core/decimal.cpp`、`src/core/decimal_internal.h`；
- 第三方库：`third_party/libmpdec`（libmpdec 2.5.1，vendored，`MANIFEST.sha256` 校验；构建期以 `-DNDEBUG` 编译）；
- `build.sh` 或 CMake 正常构建 `pylua`/`libpylua.a` 即包含 `_decimal`；`_decimal` 在首次 `import _decimal`/`import decimal` 时惰性注册；
- `MIMALLOC` 等分配器选项与 decimal 无关；启用 mimalloc 时 libmpdec 的分配同样经全局分配器（若链接覆盖库）。

### 4.2 回归测试

```bash
build\pylua.exe tests\suite\323_decimal.pyl
build\pylua.exe tests\suite\354_decimal_missing_args.pyl
build\pylua.exe tests\suite\355_decimal_huge_exponent.pyl
build\pylua.exe tests\suite\721_p2_decimal_nul.pyl
build\pylua.exe tests\suite\774_audit_decimal_native.pyl
build\pylua.exe tests\suite\910_decimal_int_fastpath.pyl
```

当前 Windows 构建实跑均通过，输出与各自 `.out` 基线一致。用例覆盖：

| 用例 | 覆盖点 |
|---|---|
| `323_decimal.pyl` | 构造、特殊值、算术/混合、比较、str/repr/round/int/float、哈希、Context、信号/陷阱、异常层级、方法集、format、serialize、json |
| `354_decimal_missing_args.pyl` | 缺参不崩溃、抛 `TypeError`（9 个 Decimal/Context 方法） |
| `355_decimal_huge_exponent.pyl` | 巨大指数下 float/int/hash/as_integer_ratio 的可捕获行为 |
| `721_p2_decimal_nul.pyl` | 元组构造 `'F'`/`'n'`/`'N'` 特值、内嵌 NUL 拒绝 |
| `774_audit_decimal_native.pyl` | sNaN 一元运算、NaN 转 int/float、空白剥除、`numbers.Number`、异常 args 结构 |
| `910_decimal_int_fastpath.pyl` | `int(Decimal)` limb 快路径、截断/边界/NaN/Inf |

快速自检：

```python
import decimal
from decimal import Decimal

print(decimal.getcontext().prec, decimal.getcontext().rounding)
print(Decimal('1.50') + Decimal('2.25'))
with decimal.localcontext() as c:
    c.prec = 5
    print(Decimal(1) / Decimal(3))
```

当前构建输出：

```text
28 ROUND_HALF_EVEN
3.75
0.33333
```

---

## 5. 限制与注意事项

### 5.1 与 CPython 3.12/3.15 的偏差

- `as_tuple()` 返回普通三元组，没有 `DecimalTuple` 具名元组；
- `Context.create_decimal()` 字符串语法错误抛 `ValueError`（CPython 抛 `InvalidOperation`）；
- 格式类型 `'n'` 按 `'g'` 处理，不做 locale 数字分组；
- `type(d).__name__` 为 `'Decimal'`；`Decimal` 的哈希使用本仓 `mix64` 体系（与同值 `int`/`float` 对齐，但具体数值与 CPython 不同）；
- `DefaultContext`/`BasicContext`/`ExtendedContext` 是简化预置：`BasicContext` 仅 `prec=9, ROUND_HALF_UP`，`ExtendedContext` 仅 `prec=9, ROUND_HALF_EVEN`，traps/flags 仍是默认值，未逐项复刻 CPython 预置；
- Context 方法集是子集：未提供 `compare`/`compare_signal`/`compare_total`/`compare_total_mag`、`logical_invert` 等 Context 方法（对应比较与 `logical_invert` 在 `Decimal` 方法上）；Decimal 也未实现全部 CPython 方法（如 `is_normal`）；
- 巨大指数下 `int(Decimal)`/`as_integer_ratio()` 抛 `OverflowError`（CPython 抛 `MemoryError`）；`as_integer_ratio` 在指数绝对值超过 1,000,000 时提前抛 `OverflowError`；
- 异常 `args` 采用 `([信号类],)` 形式（与 CPython 3.12 同型）；
- `Decimal` 构造器不接受关键字参数（`Decimal(value='1')` 抛 `TypeError`）；`Decimal` 是原生值类型，不能脚本继承。

### 5.2 语义注意事项

- **`//`/`%`/`divmod`**：遵循 IBM 十进制截断语义，不是 Python 整数的 floor 语义；负数结果需按业务规则处理。
- **`Decimal` 与 `float`**：算术混合抛 `TypeError`；比较允许 float 并精确展开；构造 float 按二进制精确值（`Decimal(0.1)` 不是 `0.1`），并触发 `FloatOperation` 信号。
- **`round()`**：始终使用 `ROUND_HALF_EVEN`，不受当前 Context 的 `rounding` 影响；`round(d, n)` 使用 `1E-n` 量化。需要其他舍入模式请用 `quantize(..., rounding=ROUND_*)` 或设置 Context。
- **`to_integral_value` 与 `to_integral_exact`**：前者不产生 Inexact/Rounded 信号，后者会产生；需要无信号取整时选前者。
- **上下文是每 VM 状态**：`setcontext`/修改 `getcontext()` 会影响同一 VM 内所有后续运算；并发/多任务场景请使用 `localcontext` 或显式传 `context=`。不同 VM 线程的 Context 相互独立；不要跨 VM 直接共享 `Decimal`/`Context` 对象（值可经 `serialize` 传递）。
- **默认陷阱**：`InvalidOperation`、`DivisionByZero`、`Overflow` 默认抛出；`Inexact`、`Rounded`、`Subnormal`、`Underflow`、`Clamped`、`FloatOperation` 默认仅置 flag。修改 `traps` 后记得恢复，或使用 `localcontext`。
- **`hash` 与 NaN**：`qNaN` 可哈希并返回整数；`sNaN` 的 `hash()` 抛 `TypeError`；`NaN == NaN` 为假，`NaN < x` 默认抛 `InvalidOperation`。
- **JSON/第三方**：`json.dumps(Decimal)` 默认抛 `TypeError`；需要序列化请提供 `default` 或先转字符串。`serialize` 原生支持 Decimal。

### 5.3 性能建议

- 金融/税务/精确小数累计使用 `Decimal` 并固定 Context（`localcontext`）；不要用 `Decimal` 替代所有 `float` 计算。
- 批量整数/浮点数学优先 `int`/`float`/`math`；需要把大量 `Decimal` 转整数时，本仓 `int()` 已有常见范围快路径。
- 高精度运算注意 `prec` 与 `Emax`/`Emin` 设置；过大精度会显著增加 libmpdec 计算成本。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)：`_decimal` 与 `decimal` 的分层与模块清单
- [已知问题](../已知问题.md)：`decimal` 偏差清单
- [math 模块](math.md)：浮点数学函数
- [语言规范](../语言规范.md)：数值类型与运算
- [序列化](../标准库说明.md)：`serialize` 值协议
- 源码：`stdlib/decimal.pyl`、`src/runtime/decimal_mod.cpp`、`src/core/decimal.cpp`、`src/core/decimal_internal.h`、`third_party/libmpdec/`

# bigint 大整数使用说明及示例

> 说明：PyOnLua **没有可 `import` 的 `bigint` 模块**（`import bigint` 会抛 `ImportError`）。任意精度整数是内建 `int` 的透明能力：超出机器整数范围后自动升级为堆上的大整数对象，语法与内建函数不变。本文档说明这套内置大整数子系统（`src/core/bigint.cpp`）的使用、边界与示例。
> 实现：`src/core/bigint.cpp`（2^30 二进制肢、Karatsuba 乘法、Knuth D + 分治除法、十进制 18 位组解析/格式化、位打包）
> 相关：[语言规范](../语言规范.md)、[标准库说明](../标准库说明.md)、[decimal 模块](decimal.md)、[已知问题](../已知问题.md)、[JSON 说明](json.md)、[serialize 说明](serialize_序列化.md)

---

## 1. 定位与设计

### 1.1 三层整数表示

PyOnLua 的 `int` 在运行时按数值大小自动选择三种内部表示，但对脚本完全透明：

```text
脚本可见：所有值 type(x).__name__ == 'int'，isinstance(x, int) == True
  │
  ├─ int48（NaN-boxing 立即数）  范围 [-2^47, 2^47-1]
  │    = [-140737488355328, 140737488355327]；零/常见整数零分配
  ├─ Int64（堆对象 T_INT64）     超出 int48 但落在有符号 64 位范围
  └─ BigInt（堆对象 T_BIGINT）   超出 int64 范围
       len 个 2^30 进制肢（小端 limbs[]）+ 符号 neg；零规范为 len=0, neg=0
```

- **自动升级**：`int48` 溢出 → `Int64`；`Int64` 溢出 → `BigInt`。
- **自动降级（canonical）**：任何运算/解析/转换结果只要重新落入 `int64`（或 `int48`）范围，都会经 `bi_canonical` 回落为 `Int64`/`int48`；因此同一数值只有一种规范表示，`==`、`hash`、字典键、`sys.getsizeof` 行为一致（用例 359 覆盖 `1<<62`、`2**62`、`10**19//2` 等）。
- **无负零**：零值统一为 `0`，`neg=0`、`len=0`；`-0` 在整数域就是 `0`。
- **不可变**：所有整数对象值不可变；`+=` 等是生成新对象并重新绑定变量。

### 1.2 实现结构

```text
字面量 / int() 解析
  │  十进制：按 18 位一组（10^18 乘加，128 位中间量）
  │  其它进制：2..36，按位乘加；base 0 按 0x/0o/0b 前缀推断
  │  校验：前后空白、符号、PEP 515 下划线、前缀、非法字符
  ▼
BigInt（base 2^30 肢，little-endian）
  ├─ 加减：逐肢进位/借位（bi_canonical 回 i64）
  ├─ 乘法：教科书 O(n²)；两操作数肢数均 ≥ 24 时 Karatsuba 分治
  ├─ 除法/取模：Knuth D 算法；大数用分治除法（dc_divmod_rec）
  ├─ 幂：重复平方；大指数先做位数护栏；|底|≤1 特判短路
  ├─ 位移：按 2^30 肢直接移位；右移实现 floor 语义（负数 -⌈|a|/2^n⌉）
  ├─ 位运算 & | ^ ~：转 base 2^32 位肢计算后回转（负数用无限补码恒等式）
  ├─ 十进制输出：按 10^10 分块除基输出；位/十六进制输出：位打包
  └─ to_bytes/from_bytes：2^30 肢 ↔ 大端/小端字节串位打包
```

- **乘法**：小于 24 肢走 O(n²) 教科书乘法；两个操作数都不小于 24 肢时递归 Karatsuba（3 次半乘）。
- **除法**：单/小肢用 Knuth D（内部规范化、qhat 估计与两肢校验）；大数用分治除法，递归拆分高位/低位。
- **位运算**：负数按 Python 无限二补码语义处理（`x & y`、`x | y`、`x ^ y`、`~x = -x-1`）；内部临时转成 32 位位肢计算后回转 2^30 肢。
- **解析/格式化**：十进制输入按 18 位组批量乘加（避免逐位 O(n²) 乘 10）；十进制输出按 10^10 分块；十六进制/八进制/二进制走位打包（O(n)）。
- **内存/GC**：`Int64`/`BigInt` 都是 VM 内 GC 堆对象；大数运算会分配新对象。不同 VM 线程不共享整数对象；跨线程请用 `serialize` 或字符串/字节编码传递。

### 1.3 护栏与转换预算

为防止脚本用超大幂/移位/超长字符串让单线程 VM 长时间假死，内核设置了明确上限：

| 护栏 | 阈值/行为 |
|---|---|
| `BI_MAX_BITS` | `100000000` bit（约 12.5 MB 二进制 / 三千万位十进制） |
| 幂 `base ** exp` | 估算结果位数 `bitlen(|base|) × exp >= 1e8` 时入口抛 `OverflowError('integer power result too large (over 100000000 bits)')`；`base ∈ {0,1,-1}` 直接短路（`1 ** (10**9)` 等秒回） |
| 左移 `a << n` | 估算 `30*len(a) + n >= 1e8` 抛 `OverflowError('shift result too large (over 100000000 bits)')` |
| 乘法 `a * b` | 估算 `30*(len(a)+len(b)) > 1e8` 抛 `ValueError('int exceeds max bit limit')` |
| 转换预算 `BI_CONV_OPS_MAX` | `500000000` 肢操作；十进制/非十进制 `int(str, base)`、位/字节转换超预算抛 `OverflowError('integer conversion too large (work budget exceeded)')` |
| 十进制输出 | `len*len/2 > 5e8` 时抛 `ValueError('int exceeds string conversion limit')` |
| 巨大右移 | `x >> n` 当 `n` 远大于位长时直接短路返回 `0`（正数）或 `-1`（负数），不构造 `2^n` |
| 负移位计数 | 抛 `ValueError('negative shift count')` |

> 这些护栏是 PyOnLua 相对 CPython 的**有意分歧**（CPython 对超大幂/移位没有统一上限，会真算到内存耗尽或长时间卡住）；正常业务数值远低于阈值。

### 1.4 与其它子系统的关系

- **算术/比较/内建**：`+ - * / // % divmod **`、`& | ^ ~ << >>`、`abs`、`min/max/sum/sorted`、`bool`、`hash` 均直接支持大整数；与 `int`/`Int64` 混合自动提升。
- **`float` 混合**：`bigint + float` 结果为 `float`；`/` 恒返回 `float`；比较（`== < > ...`）与 `float` 精确进行（不先粗暴转 float 丢失精度）。`float(bigint)` 超出 double 范围（约 `1.8e308`）抛 `OverflowError`。
- **`Decimal`**：`Decimal` 与整数可精确混合运算；`Decimal(int)` / `Decimal(bigint)` 精确构造（见 [decimal](decimal.md)）。
- **`int()` 转换**：`int(str[, base])` 支持任意精度解析；`int(Decimal)` 向零截断支持大数；`int(float)` 当前只接受有限且约在 `±9.2e18` 内的 float（见 §5 偏差）。
- **`math`**：`math.isqrt` / `math.gcd` / `math.lcm` / `math.factorial` 目前只接受 `int48`/`Int64` 域；传入超 int64 的 `BigInt` 会报错/不支持（如 `math.isqrt(1 << 100)` 抛 `TypeError`）。
- **`serialize` / `json`**：`serialize.dumps/loads` 支持 `BigInt`（按 2^30 肢线格式）；`json.dumps/loads` 支持精确大整数（不经 float 丢失精度）。
- **`range` 长度**：`len(range(...))` 超过 int64 域时返回 `BigInt`（如 `len(range(-(2**62), 2**62)) == 2**63`；CPython 会抛 `OverflowError`，属本仓扩展）。
- **格式化**：`str`/`repr`/`f'{x}'`/`%d` 为十进制；`%x`/`%X`/`%o` 以及 `hex()`/`bin()`/`oct()` 支持大整数。

---

## 2. 接口与行为

### 2.1 字面量与构造

| 写法 | 说明 |
|---|---|
| 十进制字面量 | 任意位数；`1_000_000_000_000_000_000` 支持下划线 |
| `0x...` / `0o...` / `0b...` | 十六进制/八进制/二进制字面量；支持下划线 |
| `int()` | 无参返回 `0` |
| `int(x)` | `x` 为 `int`/`Int64`/`BigInt` 原样（或同值返回）；`Decimal` 向零截断；`float` 向零截断（限 ±9.2e18 内有限值，见 §5）；带 `__int__`/`__index__` 的实例走协议 |
| `int(str)` | 十进制解析；允许前后空白、可选 `+/-`、数字间下划线（PEP 515 合法位置）、前导零 |
| `int(str, base)` | `base` 为 `0` 或 `2..36`；`base=0` 按 `0x`/`0o`/`0b` 前缀推断；`base=16/8/2` 也接受对应前缀（如 `int('0xff', 16)`） |
| 非法字符串 | `ValueError('invalid literal for int() ...')`；显式 `base` 但首参非 `str` 抛 `TypeError`；`base` 越界 `ValueError` |

> 注意：`int('0xff')`（不指定 base）按十进制解析，会抛 `ValueError`；需要前缀推断请写 `int('0xff', 0)` 或 `int('0xff', 16)`。

### 2.2 算术运算

| 运算 | 说明 |
|---|---|
| `a + b`、`a - b`、`a * b` | 任意精度；结果规范降级回 i64/int48（若可容纳） |
| `a / b` | **恒返回 `float`**；除零抛 `ZeroDivisionError`；结果超出 float 范围抛 `OverflowError` |
| `a // b`、`a % b`、`divmod(a, b)` | Python 地板除法/取模语义：`a == (a // b) * b + (a % b)`，余数符号随除数（`0 <= r < |b|`）；除零抛 `ZeroDivisionError` |
| `a ** b`、`pow(a, b)` | `b` 为非负整数时精确幂；`b` 为负整数时返回 `float`（如 `2 ** -2 == 0.25`，`0 ** -1` 抛 `ZeroDivisionError`）；超大结果受 `BI_MAX_BITS` 护栏 |
| `pow(a, b, m)` | 三参模幂（支持大整数；`m` 为模数；`b >= 0`）；用于 RSA/密码学等大数模幂 |
| `-a`、`+a`、`abs(a)` | 一元运算/绝对值 |
| 比较 `== != < <= > >=` | 与 `int`/`Int64`/`BigInt`/`float` 精确比较；与 `Decimal` 也按数值精确比较 |
| `bool(a)` | `0` 为 `False`，其余（含负数、大数）为 `True` |
| `hash(a)` | 相等数值（包括 `int`/`Int64`/`BigInt` 与整值 `float`）哈希一致；具体哈希值使用本仓 `mix64` 体系，与 CPython 不同（见 §5） |

### 2.3 位运算与位移

| 运算 | 说明 |
|---|---|
| `a & b`、`a \| b`、`a ^ b` | 无限二补码位运算；负数按 Python 语义（如 `-1 & x == x`、`-1 \| x == -1`、`-1 ^ x == ~x`） |
| `~a` | 恒等 `-a - 1` |
| `a << n` | 左移；`n < 0` 抛 `ValueError('negative shift count')`；结果估算超 `BI_MAX_BITS` 抛 `OverflowError` |
| `a >> n` | 右移，等价于 `a // (2 ** n)`（**floor 语义**）；负数结果向负无穷取整；`n` 为巨大值时直接短路返回 `0` 或 `-1` |
| 移位计数类型 | 支持 `int`/`Int64`/`BigInt` 计数；巨大负计数抛 `ValueError`，巨大正计数按护栏抛 `OverflowError`（右移巨大正计数短路） |

### 2.4 内置函数与格式化

| 接口 | 说明 |
|---|---|
| `str(x)` / `repr(x)` | 十进制字符串（含负号）；大整数无科学计数 |
| `%d` / `%x` / `%X` / `%o` | 十进制/小写十六进制/大写十六进制/八进制格式化（负数为 `-` 加绝对值表示） |
| `f'{x}'` | 十进制；大整数可嵌入 f-string |
| `hex(x)` / `bin(x)` / `oct(x)` | 带 `0x`/`0b`/`0o` 前缀；负数输出 `-0x...` 形式 |
| `min` / `max` / `sum` / `sorted` | 支持大整数序列与混合整数；`sum` 累加可自动升级 |
| `len(range(...))` | 超 int64 域返回 `BigInt`（扩展行为） |
| `int.bit_length()` | 返回绝对值所需二进制位数；`0.bit_length() == 0`；负数按绝对值计算 |
| `int.to_bytes(length=1, byteorder='big', *, signed=False)` | 整数 → `bytes`（见 §2.5） |
| `int.from_bytes(bytes, byteorder='big', *, signed=False)` | `bytes`/`bytearray`/`memoryview` → 整数（见 §2.5） |

### 2.5 `to_bytes` / `from_bytes`

```python
x.to_bytes(length=1, byteorder='big', *, signed=False) -> bytes
int.from_bytes(bytes, byteorder='big', *, signed=False) -> int
```

- `length` 为输出字节数（默认 `1`），非负整数；`byteorder` 只接受 `'big'` / `'little'`（默认 `'big'`，见 §5 与 CPython 的差异）。
- `signed=False`（默认）：负数抛 `OverflowError("can't convert negative int to unsigned")`；非负数按无符号大端/小端补零到 `length` 字节。
- `signed=True`：按二补码编码/解码；正数最高位为 1 时需要额外一字节（否则 `OverflowError('int too big to convert')`）；负数恰好可表示 `-2^(8*length-1)` 时最高字节 `0x80` 合法，其余最高位为 1 的负数需要更多字节。
- 数值超出 `length` 可表示范围抛 `OverflowError('int too big to convert')`；`length` 为负抛 `ValueError('length cannot be negative')`；`byteorder` 非法抛 `ValueError("byteorder must be either 'little' or 'big'")`。
- `from_bytes` 接受 `bytes`/`bytearray`/`memoryview`（`memoryview` 会先转平铺字节）；空字节串返回 `0`；`signed=True` 时最高位为 1 按负数解码；结果经 canonical 回落 `int48`/`Int64`/`BigInt`。
- `int.from_bytes` 作为类方法也存在于 `bool`；对 `int` 子类返回 `cls(result)`。

### 2.6 转换、比较与跨模块

- **`int(str)` 大数解析**：支持 100k+ 位十进制（用例 470 验证 100000 位）；十进制按 18 位组批量处理；非十进制（base 2..36）按位乘加，超大输入受 `BI_CONV_OPS_MAX` 预算限制（如 200k 位十六进制触发 `OverflowError`，用例 731）。
- **`float(bigint)`**：超出 double 有限范围抛 `OverflowError('int too large to convert to float')`；大整数 `/` 也走浮点近似并检查溢出。
- **`int(float)`**：仅支持有限且 `|d| < 9.2e18` 的 float；NaN/Inf/超范围抛 `OverflowError('cannot convert float to int')`（偏差，见 §5）。
- **`Decimal`**：`Decimal(bigint)` 精确构造；`Decimal + int/bigint` 精确；`int(Decimal)` 支持大数（经 `dec_to_int`）。
- **`serialize`**：`serialize.dumps(bigint)` / `loads` 保留任意精度（`ST_BIGINT` 按 2^30 肢线格式）。
- **`json`**：`json.dumps/loads` 对整数精确输出/解析大数（不受 double 精度影响）。
- **`math`**：`math.isqrt/gcd/lcm/factorial` 当前只支持 int48/Int64 域；大整数请用自写循环/幂模或转用其它算法（见 §5）。

---

## 3. 使用示例

> 以下示例在 `build/pylua.exe` 上运行验证；输出以 `# =>` 标注。

### 3.1 自动升级与规范降级

```python
print(9223372036854775807 + 1)
# => 9223372036854775808
print(-9223372036854775808 - 1)
# => -9223372036854775809

print(type(2 ** 40).__name__, type(2 ** 62).__name__, type(2 ** 63).__name__, type(2 ** 70).__name__)
# => int int int int
print((1 << 62) == 2 ** 62, (1 << 62) == int('4611686018427387904'),
      len({1 << 62: 'a', 4611686018427387904: 'b'}))
# => True True 1
print((2 ** 63 - 2 ** 63 + 12345678901234567890) == 12345678901234567890,
      type(12345678901234567890).__name__)
# => True int
```

- `2**62` 虽由 BigInt 路径计算，但结果落在 int64 域，自动降级为 `Int64`；`type()` 始终显示 `int`。
- 同值大整数只有一种规范表示，因此字典键/哈希一致（`{1 << 62: 'a', 4611686018427387904: 'b'}` 只有一个键）。

### 3.2 算术、整除与模幂

```python
print(2 ** 64, 2 ** 100, (-7) ** 37, 2 ** -2)
# => 18446744073709551616 1267650600228229401496703205376 -18562115921017574302453163671207 0.25
print(pow(2, 10, 1000), pow(2, 1000, 10 ** 40 + 7) == 2464735566908289796406541763898978248081)
# => 24 True

print(123456789012345678901234567890 // 97, 123456789012345678901234567890 % 97)
# => 1272750402189130710322005854 52
print(-123456789012345678901234567890 // 97, -123456789012345678901234567890 % 97)
# => -1272750402189130710322005855 45
print(7 // -2, (2 ** 64) // -3, (2 ** 64) % -3)
# => -4 -6148914691236517206 -2
print(divmod(10 ** 40 + 7, 1234567890123456789012345))
# => (8100000072900000, 819000005581000049500007)

print((2 ** 70) / 97, 2 ** 69 + 0.5)
# => 1.2171047636261972e+19 5.902958103587057e+20
```

- `//`/`%`/`divmod` 是 Python 地板语义；与 `Decimal` 的 IBM 截断语义不同（见 [decimal](decimal.md)）。
- `pow(a, b, m)` 支持大整数模幂；手写快速幂（`r = r * b % n`）也支持大数。

### 3.3 位移与位运算

```python
print(1 << 100, (2 ** 100) >> 7, (-1 << 70) >> 70, -1 >> 100000)
# => 1267650600228229401496703205376 9903520314283042199192993792 -1 -1
print(3 >> (1 << 62), 100 >> (1 << 100), -100 >> (1 << 62))
# => 0 0 -1

print((1 << 100).bit_length(), (0).bit_length(), (-(1 << 100)).bit_length())
# => 101 0 101

print((2 ** 70) & 0xF, -1 & (2 ** 100), -1 | (2 ** 100), ~(2 ** 100))
# => 0 1267650600228229401496703205376 -1 -1267650600228229401496703205377
print((-2 ** 100) & (2 ** 64 + 12345))
# => 0
```

- 右移对负数按 floor 语义：`-1 >> 任意正数 == -1`。
- 右移计数为巨大 BigInt 时直接短路，不构造 `2^n`；左移巨大计数受护栏抛 `OverflowError`，负计数抛 `ValueError`。

### 3.4 字面量、解析与字符串/进制格式化

```python
print(123456789012345678901234567890)
# => 123456789012345678901234567890
print(0xFFFFFFFFFFFFFFFFF, 0o777777777777777777777)
# => 295147905179352825855 9223372036854775807

print(int('1234567890' * 3), int('-99999999999999999999999'))
# => 123456789012345678901234567890 -99999999999999999999999
print(int('0xff', 0), int('0b101', 0), int('1_000_000_000_000_000_000_000'), int('000123'))
# => 255 5 1000000000000000000000 123

x = 2 ** 80
print(str(x), repr(x), '%d' % x, '%x' % x, '%o' % (2 ** 64), f'{x}')
# => 1208925819614629174706176 1208925819614629174706176 1208925819614629174706176 100000000000000000000 2000000000000000000000 1208925819614629174706176
print(hex(x), bin(1 << 10), oct(1 << 12), hex(-(1 << 100)))
# => 0x100000000000000000000 0b10000000000 0o10000 -0x10000000000000000000000000
```

- 十进制解析支持前后空白、符号、PEP 515 下划线与前导零；`int('0xff')` 不带 base 按十进制解析会失败，需 `int('0xff', 0)` 或 `int('0xff', 16)`。
- `%x`/`%X`/`%o`、`hex`/`bin`/`oct` 均为符号 + 绝对值表示（不是二补码）。

### 3.5 `to_bytes` / `from_bytes`

```python
print((2 ** 64).to_bytes(9, 'big').hex(), (2 ** 64).to_bytes(9, 'little').hex())
# => 010000000000000000 000000000000000001
print((-1).to_bytes(1, 'big', signed=True).hex(), (-128).to_bytes(1, 'big', signed=True).hex())
# => ff 80
print((5).to_bytes().hex(), int.from_bytes(b'\x01\x00'))
# => 05 256

print(int.from_bytes(b'\x01' + b'\x00' * 8, 'big'),
      int.from_bytes(b'\x00' * 8 + b'\x01', 'little'),
      int.from_bytes(b'\xff', 'big', signed=True))
# => 18446744073709551616 18446744073709551616 -1
```

错误路径：

```python
for label, fn in (
    ('neg-unsigned', lambda: (-1).to_bytes(2, 'big')),
    ('too-small', lambda: (256).to_bytes(1, 'big')),
    ('signed-high', lambda: (128).to_bytes(1, 'big', signed=True)),
    ('neg-len', lambda: (1).to_bytes(-1, 'big')),
    ('bad-order', lambda: (1).to_bytes(1, 'middle')),
):
    try:
        fn()
        print(label, 'ok')
    except Exception as e:
        print(label, type(e).__name__)
# => neg-unsigned OverflowError
# => too-small OverflowError
# => signed-high OverflowError
# => neg-len ValueError
# => bad-order ValueError
```

- 本仓 `to_bytes` 默认 `length=1`、`from_bytes` 默认 `byteorder='big'`（CPython 通常要求显式传 `byteorder`，见 §5）。
- 负数的 `signed=True` 编码是二补码；正数 `signed=True` 需要为符号位留出最高位。

### 3.6 比较、哈希、内置函数与跨模块

```python
print(2 ** 70 == 2 ** 70.0, 2 ** 70 > 1e20, 2 ** 70 < 1e22, 1e21 > 2 ** 69)
# => True True True True
d = {2 ** 100: 'big', 42: 'small'}
print(d[2 ** 100], d[42], 2 ** 100 in d, 2 ** 99 in d)
# => big small True False

print(abs(-2 ** 70), min(2 ** 70, 2 ** 69), max(-2 ** 70, -2 ** 71))
# => 1180591620717411303424 590295810358705651712 -1180591620717411303424
print(sum([2 ** 70, 2 ** 70, 1]))
# => 2361183241434822606849
print(sorted([2 ** 80, 5, 2 ** 90, -2 ** 80, 1]))
# => [-1208925819614629174706176, 1, 5, 1208925819614629174706176, 1237940039285380274899124224]

print(isinstance(2 ** 100, int), int(2 ** 100) == 2 ** 100, float(2 ** 70) == 1180591620717411303424.0)
# => True True True
print(hash(1 << 63) == hash(float(1 << 63)), hash(2 ** 100) == hash(float(2 ** 100)))
# => True True

import serialize
print(serialize.loads(serialize.dumps((1 << 100) + 7), {}) == (1 << 100) + 7)
# => True
import json
print(json.loads(json.dumps(2 ** 100)) == 2 ** 100)
# => True
```

- 与 float 比较按精确值进行；`2**69 + 0.5` 这类混合算术结果转 float。
- 相等数值的哈希一致（含整值 float），可混用作字典键；具体 hash 数值不是 CPython 的值。
- `serialize`/`json` 均保留大整数精度。

### 3.7 护栏与异常

```python
for label, fn in (
    ('neg-shift', lambda: 1 << -1),
    ('pow-guard', lambda: 3 ** (10 ** 8)),
    ('shift-guard', lambda: 1 << (10 ** 8)),
    ('pow-huge-exp', lambda: 1 << (1 << 100)),
    ('pow-1', lambda: 1 ** (10 ** 9)),
    ('pow-neg1', lambda: (-1) ** (10 ** 9 + 1)),
):
    try:
        r = fn()
        print(label, r)
    except Exception as e:
        print(label, type(e).__name__)
# => neg-shift ValueError
# => pow-guard OverflowError
# => shift-guard OverflowError
# => pow-huge-exp OverflowError
# => pow-1 1
# => pow-neg1 -1

try:
    int(1e30)
except Exception as e:
    print('int(1e30)', type(e).__name__)
# => int(1e30) OverflowError
print(int(-1.9))
# => -1
try:
    float(10 ** 400)
except Exception as e:
    print('float(10**400)', type(e).__name__)
# => float(10**400) OverflowError

import math
try:
    math.isqrt(1 << 100)
except Exception as e:
    print('isqrt-big', type(e).__name__)
# => isqrt-big TypeError
print(math.isqrt(1 << 62), math.gcd(1 << 62, 1 << 61))
# => 2147483648 2305843009213693952
```

- 幂/左移结果估算达到 `1e8` bit 时入口即抛 `OverflowError`；`|base| <= 1` 的幂不拦。
- `int(float)` 当前仅支持有限且约 `±9.2e18` 内的 float；超出、NaN、Inf 抛 `OverflowError`。
- `float(bigint)` 超出 double 范围抛 `OverflowError`。
- `math.isqrt/gcd/lcm/factorial` 只支持 int48/Int64 域；BigInt 入参不支持（上例 `math.isqrt(1 << 100)` 抛 `TypeError`）。

### 3.8 大数算法链示例

```python
def fact(n):
    r = 1
    for i in range(2, n + 1):
        r = r * i
    return r

print(fact(30))
# => 265252859812191058636308480000000
print(fact(25) // fact(20))
# => 6375600

def fib(n):
    a, b = 0, 1
    for _ in range(n):
        a, b = b, a + b
    return a

print(fib(300))
# => 222232244629420445529739893461909967206666939096499764990979600

print(len(range(-(2 ** 62), 2 ** 62)) == 2 ** 63)
# => True
```

- 阶乘/斐波那契/组合数等可自然使用大整数；注意 `math.factorial` 等原生 math 接口的 BigInt 限制（§5）。
- `len(range(...))` 超过 int64 时返回 BigInt，属本仓扩展。

---

## 4. 构建与验证

### 4.1 构建

大整数内核编入宿主，不需要 `.pil`：

- 源文件：`src/core/bigint.cpp`；
- 依赖 `src/pyl.h` 的 `BigInt`/`Int64`/NaN-boxing 值表示；正常构建 `pylua`/`libpylua.a` 即包含；
- 与 `MIMALLOC` 等分配器选项无关；大整数对象随 VM 的 GC 管理。

### 4.2 回归测试

```bash
build\pylua.exe tests\suite\175_bigint.pyl
build\pylua.exe tests\suite\220_bigbits.pyl
build\pylua.exe tests\suite\248_bigpow_guard.pyl
build\pylua.exe tests\suite\359_bigint_canonical_i64.pyl
build\pylua.exe tests\suite\360_shift_bigint_count.pyl
build\pylua.exe tests\suite\470_bigint_parse.pyl
build\pylua.exe tests\suite\731_bigint_conv_budget.pyl
build\pylua.exe tests\suite\932_bigint_binary_limbs.pyl
build\pylua.exe tests\suite\400_numovf_big.pyl
```

当前 Windows 构建实跑均通过，输出与各自 `.out` 基线一致：

| 用例 | 覆盖点 |
|---|---|
| `175_bigint.pyl` | i64 溢出晋升、canonical 降级、乘除/地板语义、幂、位移、解析、格式化、比较/哈希、内建、算法链、match 大字面量 |
| `220_bigbits.pyl` | `& \| ^ ~` 位运算（正负数/混合）、`%x`/`%X`/`%o`、位移 |
| `248_bigpow_guard.pyl` | 超大幂/左移护栏、巨大右移短路、`|base|<=1` 幂特判 |
| `359_bigint_canonical_i64.pyl` | `[10^18, 2^63)` 经 BigInt 路径后规范化回 int 表示、哈希/字典键一致 |
| `360_shift_bigint_count.pyl` | `int << BigInt` / `int >> BigInt` 操作数顺序、巨大计数、负计数、越界 |
| `470_bigint_parse.pyl` | 十进制 18 位组解析、长度边界、前导零/下划线/符号、10 万位大数、跨 i64/int48 域 |
| `731_bigint_conv_budget.pyl` | 进制/位转换工作量预算：正常大数可用，超长串快速报 `OverflowError` |
| `932_bigint_binary_limbs.pyl` | 2^30 肢边界、`bit_length`、位移、跨肢 bitwise、Knuth/D&C 除法、`to_bytes`/`from_bytes`、hash(float 整值)、序列化、canonical i64 边界 |
| `400_numovf_big.pyl` | `len(range(...))` 超 i64 域返回 BigInt（扩展行为） |

快速自检：

```python
x = 2 ** 100
print(x, x.bit_length(), x % 97)
print((2 ** 64).to_bytes(9, 'big').hex())
print(pow(2, 1000, 10 ** 40 + 7))
```

当前构建输出：

```text
1267650600228229401496703205376 101 16
010000000000000000
2464735566908289796406541763898978248081
```

---

## 5. 限制与注意事项

### 5.1 与 CPython 的偏差

- **不存在 `bigint` 模块**：`import bigint` 抛 `ImportError`；大整数就是内建 `int`，不需要也不能单独导入。
- **幂/左移/乘法/转换护栏**：结果位数估算达到 `1e8` bit 的幂/左移抛 `OverflowError`，超大乘法抛 `ValueError`；`int(str, base)`/位/字节转换有 `5e8` 肢操作预算，超限抛 `OverflowError`；十进制输出另有 `len²/2` 限制抛 `ValueError`。CPython 没有这些统一上限（可能长时间计算/内存耗尽）。
- **`int(float)` 范围**：当前只支持有限且约 `|d| < 9.2e18` 的 float；`int(1e30)`、NaN、Inf 抛 `OverflowError`。CPython 支持任意有限 float 转大整数（`int(1e30)` 会得到大整数）。
- **`math` 大数支持有限**：`math.isqrt/gcd/lcm/factorial` 只接受 int48/Int64 域；传入 BigInt 不支持/报错（如 `math.isqrt(1 << 100)` 抛 `TypeError`）。大数阶乘/GCD/开方需脚本实现或拆解。
- **`to_bytes`/`from_bytes` 默认参数**：本仓 `to_bytes` 默认 `length=1, byteorder='big'`，`from_bytes` 默认 `byteorder='big'`；CPython 通常要求显式传 `byteorder`（缺失会 `TypeError`）。
- **哈希值**：相等数值哈希一致（含整值 float），但具体数值使用本仓 `mix64` 体系，与 CPython 的整数恒等哈希不同（见[已知问题](../已知问题.md)）。
- **`len(range(...))`**：超过 `ssize_t` 时返回 BigInt（CPython 抛 `OverflowError`）。
- **`int(str)` 无 4300 位默认上限**：本仓不模拟 CPython 的 `sys.set_int_max_str_digits` 默认限制，而用 `BI_CONV_OPS_MAX` 工作量预算（100k 位十进制可用；200k 位十六进制可能超预算报错）。
- **`hex`/`bin`/`oct`**：当前已提供并支持大整数；负数输出为符号 + 绝对值（`-0x...`），与 CPython 一致。

### 5.2 使用注意事项

- **整数与 float 混合**：`bigint + float` 会转 float 并可能丢失精度；需要精确计算请避免与 float 混合，使用整数或 `Decimal`。
- **`/` 与 `//`**：`/` 恒返回 float（大数可能转成近似值甚至 `OverflowError`）；需要精确商/余数用 `//`、`%`、`divmod`。
- **负数位移/位运算**：`>>` 是 floor 语义，`~x = -x-1`，`-1` 为无限个 1 位；写哈希/掩码代码时注意负数无限补码语义。
- **大数解析与输出成本**：十进制解析/输出是超线性操作，超大字符串可能触发预算/护栏；批量处理大整数时优先使用 `to_bytes`/`from_bytes` 或十六进制/二进制（位打包路径更快）。
- **序列化/跨线程**：`BigInt` 是 VM 内 GC 对象，不要跨 VM 直接传递；跨线程用 `serialize` 字节或字符串；`serialize`/`json` 均支持大整数。
- **性能**：小整数落 `int48` 零分配；`Int64`/`BigInt` 在堆上分配。高频大数乘除建议控制位宽，避免无谓的 `10**n` 重算；模幂优先 `pow(a, b, m)`。
- **线程安全**：整数对象不可变，运算函数无跨 VM 可变状态；每 VM 独立堆/GC，多 VM 线程并发运算互不影响（不共享对象的前提下）。

---

## 6. 相关文档

- [语言规范](../语言规范.md)：整数/浮点/数值运算语义
- [标准库说明](../标准库说明.md)：`json`/`serialize`/`math` 对大整数的支持
- [decimal 模块](decimal.md)：`Decimal` 与整数的精确混合
- [JSON 模块](json.md)：精确大整数 JSON 编解码
- [serialize 序列化](serialize_序列化.md)：`BigInt` 线格式与跨 VM 传递
- [已知问题](../已知问题.md)：整数哈希与护栏说明
- 源码：`src/core/bigint.cpp`、`src/pyl.h`（`Int64`/`BigInt`/NaN-boxing 值表示）

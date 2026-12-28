# base64 模块设计与使用说明

> 模块名：`base64`（脚本前端 `stdlib/base64.pyl`）+ `_base64.pil`（构建产出的原生内核，源码 `src/ext/base64/base64_core.cpp`）
> 算法范围：RFC 4648 Base64 / Base32 / Base32hex / Base16、RFC 1924 Base85、Ascii85（含 Adobe 框）、整缓冲编码与旧式文件接口
> 回归用例：`tests/suite/326_base64.pyl`（CPython 3.12 对拍 + RFC 4648 §10 向量）、`tests/suite/911_base64_decode_fastpath.pyl`（AVX2 解码快路径）
> 相关：[binascii](binascii.md)、[标准库说明](../标准库说明.md)、[嵌入指南](../嵌入指南.md)、[已知问题](../已知问题.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import base64
  ▼
stdlib/base64.pyl                 脚本前端（公共 API / 参数适配 / 选项 / 旧式文件接口）
  │  b64/b32/b32hex/b16/b85/a85 编码解码、
  │  altchars/validate/map01/casefold/foldspaces/wrapcol/pad/adobe/ignorechars、
  │  encodebytes/decodebytes、encode/decode
  ▼
build/Lib/_base64.pil             原生内核（C++ 插件，构建产物，ABI v12）
  │  src/ext/base64/base64_core.cpp
  │  10 个仅位置参数原语：
  │  b64_encode/b64_decode、b32_encode/b32_decode、b16_encode/b16_decode、
  │  b85_encode/b85_decode、a85_encode/a85_decode
  │  （b32hex 由前端复用 b32_encode/b32_decode 并传入 b32hex 字母表）
  ▼
定长输出缓冲直写 / x86-64 AVX2 b64 解码快路径（其余标量实现）
```

- **脚本前端**：负责公共 API 形状、输入类型归一、参数校验（`altchars`/`map01` 长度等）、选项组装、`b64decode` 的 `altchars` 告警、`encodebytes` 分块/换行、旧式文件接口。
- **原生内核**：只做高频编解码原语，避免逐字符 `push`/拼接；输出长度先按公式或有效字符计数算准，定长缓冲直写，再一次性构造 `bytes` 返回。
- **输入读取**：原生层通过 `bytes_data` 零拷贝读取 `bytes`/`bytearray`/`memoryview`；子类实例由前端先归一为 `bytes`；小可选参数读取后立即拷贝，不跨 API 调用保留借用指针。
- **输出缓冲**：编码/解码结果 ≤ 64 KiB 使用栈内联缓冲，超过则走一次堆临时缓冲；结果经 `new_bytes` 一次性拷入返回 `bytes`。
- **AVX2 解码快路径**：x86-64 下 `b64_decode` 对标准字母表、4 对齐、严格/宽松模式的合法输入走单遍 AVX2；遇到非法字符或不满足条件时回退全量校验路径，保持与标量路径一致的错误行为与文案。
- **错误类型**：所有编码/解码失败统一抛 `ValueError`（CPython 中 `binascii.Error` 本身是 `ValueError` 子类，因此 `except ValueError` 在两边都成立）；`altchars`/`map01` 长度错误也抛 `ValueError`（CPython 为裸 `assert`，本仓显式校验）。
- **无进程级可变状态**：`_base64` 无每 VM 之外的可变状态；不同 VM 线程可并发调用；结果 `bytes` 属于调用 VM。

### 1.2 加载与分发

- `import base64` 加载 `stdlib/base64.pyl`；前端 `import _base64` 时从 `<exe>/Lib` 加载 `_base64.pil`（通常为 `build/Lib/_base64.pil`）。
- `_base64.pil` 是**外置构建产物**（`.pil` 永不内嵌进单文件可执行体）；若只拷贝可执行文件而未带 `Lib/_base64.pil`，`import base64` 会失败。部署时请随包携带 `Lib/` 目录（参见[嵌入指南](../嵌入指南.md)）。
- `base64` 本身为纯脚本 + 原生内核的混合层；不依赖 OpenSSL 等外部库。

---

## 2. 接口

### 2.1 接口总览

| 类别 | 接口 |
|---|---|
| Base64 | `b64encode(s, altchars=None)` / `b64decode(s, altchars=None, validate=False)`、`standard_b64encode/decode`、`urlsafe_b64encode/decode` |
| Base32 | `b32encode(s)` / `b32decode(s, casefold=False, map01=None)`、`b32hexencode(s)` / `b32hexdecode(s, casefold=False)` |
| Base16 | `b16encode(s)` / `b16decode(s, casefold=False)` |
| Base85 | `b85encode(s)` / `b85decode(b)` |
| Ascii85 | `a85encode(b, foldspaces=False, wrapcol=0, pad=False, adobe=False)` / `a85decode(b, foldspaces=False, adobe=False, ignorechars=b' \t\n\r\v')` |
| 整缓冲 | `encodebytes(s)` / `decodebytes(s)` |
| 旧式文件接口 | `encode(input, output=None)` / `decode(input, output=None)` |

### 2.2 输入输出类型规则

- **编码侧**（`b64encode`、`b32encode`、`b32hexencode`、`b16encode`、`b85encode`、`a85encode`、`encodebytes`）：只接受 `bytes-like`（`bytes`/`bytearray`/`memoryview`）；传 `str`、`int` 等抛 `TypeError`（`a bytes-like object is required, not '<type>'`）。返回恒为 `bytes`。
- **解码侧**（`b64decode`、`b32decode`、`b32hexdecode`、`b16decode`、`b85decode`、`a85decode`、`decodebytes`）：`b64decode` 等解码函数接受 `bytes-like` 或**纯 ASCII `str`**（内部 `.encode('ascii')`）；非 ASCII `str` 抛 `ValueError('string argument should contain only ASCII characters')`；其他类型抛 `TypeError`。
- `decodebytes(s)` 走编码侧同款 `bytes-like` 检查，**不接受 `str`**（与 CPython 一致，传 `str` 抛 `TypeError`）。
- `altchars`、`map01` 接受 `bytes-like` 或纯 ASCII `str`（同样按 ASCII 编码）；`altchars` 长度必须为 2，`map01` 长度必须为 1，否则抛 `ValueError`。
- 空输入：各编码函数返回 `b''`；各解码函数对空输入返回 `b''`（`encodebytes(b'')` 返回 `b''`）。

### 2.3 Base64（RFC 4648 §4）

| 接口 | 说明 |
|---|---|
| `b64encode(s, altchars=None)` | 标准 Base64 编码；`altchars` 为 2 字节时用其替换 `+` 与 `/` |
| `b64decode(s, altchars=None, validate=False)` | Base64 解码；`altchars` 指定替代字母表；`validate=True` 严格校验非字母表字符与填充结构 |
| `standard_b64encode(s)` | 等价 `b64encode(s)` |
| `standard_b64decode(s)` | 等价 `b64decode(s)` |
| `urlsafe_b64encode(s)` | 等价 `b64encode(s, b'-_')`（URL 安全字母表，`+`→`-`、`/`→`_`） |
| `urlsafe_b64decode(s)` | 等价 `b64decode(s, b'-_')` |

- **`validate=False`（默认宽松模式）**：
  - 跳过输入中的非字母表字符（换行、空格、`*` 等），再校验填充与 quad 结构；
  - 填充后剩余数据按 CPython legacy 语义忽略；
  - 结构错误（如 1 字符余数、2 字符无填充、非法填充位置）仍抛 `ValueError`。
- **`validate=True`（严格模式）**：
  - 拒绝任何非字母表字符（包括空白/换行）；
  - 拒绝前导填充、错误填充、填充后的尾部数据等。
- **`altchars`**：
  - 编码时 `+`/`/` 替换为 `altchars[0]`/`altchars[1]`；
  - 解码时 `altchars` 中两个字符映射回 `+`/`/`；输入中若仍出现标准 `+`/`/`，仍按标准表解码，但会按 CPython 3.15 语义告警：
    - `validate=False` → `FutureWarning`；
    - `validate=True` → `DeprecationWarning`；
    - 告警针对输入中出现的第一个这类字符，`urlsafe_b64decode` 同样适用（因为内部使用 `altchars=b'-_'`）。
  - 生产代码如不希望出现告警，应先规范化输入（把输入中的 `+`/`/` 转为对应 altchars 或确认不会出现）。
- `b64decode` 对 `str` 输入按 ASCII 编码后解码，输出恒为 `bytes`。

### 2.4 Base32 / Base32hex（RFC 4648 §6 / §7）

| 接口 | 说明 |
|---|---|
| `b32encode(s)` | 标准 Base32（字母表 `ABCDEFGHIJKLMNOPQRSTUVWXYZ234567`），按 8 字符块补 `=` |
| `b32decode(s, casefold=False, map01=None)` | Base32 解码；`casefold=True` 接受小写；`map01` 指定 `'1'` 的映射字符（`'0'` 固定映射为 `'O'`） |
| `b32hexencode(s)` | Base32hex（字母表 `0123456789ABCDEFGHIJKLMNOPQRSTUV`） |
| `b32hexdecode(s, casefold=False)` | Base32hex 解码；`casefold=True` 接受小写 |

- 解码要求输入按 8 字符组对齐（去掉填充后有效字符数满足 `padchars ∈ {0,1,3,4,6}`）；长度不是 8 的倍数、非法填充组合、非法字符均抛 `ValueError`。
- `casefold=True` 把输入小写字母折叠为大写后查表；`b32encode` 输出恒为大写。
- `map01` 用于兼容部分系统用 `0/1` 代替 `O/I` 的编码：`'0'` 映射为 `'O'`，`'1'` 映射为 `map01` 指定字符（例如 `map01=b'I'`）；未提供 `map01` 时输入 `'0'`/`'1'` 非法。`map01` 长度必须为 1。

### 2.5 Base16（RFC 4648 §8）

| 接口 | 说明 |
|---|---|
| `b16encode(s)` | 十六进制编码，输出**恒为大写**（`0-9A-F`） |
| `b16decode(s, casefold=False)` | 十六进制解码；默认仅接受大写；`casefold=True` 接受小写字母 |

- 输入长度必须为偶数，否则抛 `ValueError`；非十六进制字符抛 `ValueError`；空输入返回 `b''`。

### 2.6 Base85（RFC 1924）

| 接口 | 说明 |
|---|---|
| `b85encode(s)` | RFC 1924 Base85 编码（无额外选项） |
| `b85decode(b)` | Base85 解码；非法字符/长度结构错误抛 `ValueError` |

- 与 Ascii85 不同：Base85 使用 RFC 1924 字母表，不做 `z`/`y` 折叠、不支持 Adobe 框/换行选项；输出/输入为 `bytes`。

### 2.7 Ascii85（Adobe / btoa 风格）

```python
a85encode(b, foldspaces=False, wrapcol=0, pad=False, adobe=False)
a85decode(b, foldspaces=False, adobe=False, ignorechars=b' \t\n\r\v')
```

| 参数 | 说明 |
|---|---|
| `foldspaces` | 编码：4 个空格（`b'    '`）折叠为 `y`；解码：接受 `y` 展开为 4 空格 |
| `wrapcol` | 编码：大于 0 时按列宽插入 `\n` 换行；`adobe=True` 时最小列宽按 2 处理，并在末尾 `~>` 放不下时追加空行 |
| `pad` | 编码：先把输入补零到 4 字节倍数再编码（解码方会得到补零后的数据） |
| `adobe` | 编码：输出加 `<~` 前缀与 `~>` 后缀；解码：要求以 `~>` 结尾（可选 `<~` 前缀）并剥离 |
| `ignorechars` | 解码：忽略这些字符（默认 `b' \t\n\r\v'`，即空白）；传 `None` 会因迭代 `None` 抛 `TypeError`（与 CPython 同型） |

- 编码中 4 个全零字节折叠为单个 `z`；解码时 `z` 必须代表完整 4 字节块（不能嵌在 5 字符组中间），`z` 与 `y` 折叠仅分别在默认/`foldspaces=True` 下有效。
- `adobe=True` 时编码输出 `<~...~>`；解码要求末尾 `~>`，缺失或空输入（`b''`）抛 `ValueError`。
- `a85decode` 默认忽略换行与空白，因此 `wrapcol` 产生的换行可直接被默认解码；非法字符（如 `~`）抛 `ValueError`。

### 2.8 `encodebytes` / `decodebytes` 与旧式文件接口

| 接口 | 说明 |
|---|---|
| `encodebytes(s)` | 按每 57 字节分块做 Base64，每块 76 字符，块间以 `\n` 分隔，**非空输出以 `\n` 结尾**；空输入返回 `b''` |
| `decodebytes(s)` | 解码 `encodebytes` 格式；宽松模式（忽略换行/空白），仅接受 `bytes-like`（不接受 `str`） |
| `encode(input, output=None)` | 旧式接口：读取 `input.read()` 全部数据，把 `encodebytes` 结果写入 `output.write(...)`；`output=None` 时默认 `sys.stdout` |
| `decode(input, output=None)` | 旧式接口：读取 `input.read()` 全部数据，解码后写入 `output.write(...)`；`output=None` 时默认 `sys.stdout` |

- 旧式文件接口在 CPython 3.12 也已简化为整读整写；本仓同样一次性处理全部输入，不做流式分块写入。
- `input`/`output` 需提供 `read()`/`write()`（二进制流，例如 `io.BytesIO`）；默认 `sys.stdout` 为兼容保留，实际使用建议显式传入二进制流。

---

## 3. 使用示例

以下示例均在 `build/pylua.exe` 上实跑验证（对应 `tests/suite/326_base64.pyl` 的断言向量）。

### 3.1 Base64 基础与 URL-safe

```python
import base64

print(base64.b64encode(b'foobar'))
# b'Zm9vYmFy'
print(base64.b64decode(b'Zm9vYmFy'))
# b'foobar'

raw = bytes(bytearray([0xFB, 0xFF, 0xBE, 0x01]))
print(base64.b64encode(raw))
# b'+/++AQ=='
print(base64.urlsafe_b64encode(raw))
# b'-_--AQ=='
print(base64.urlsafe_b64decode(base64.urlsafe_b64encode(raw)) == raw)
# True

# 自定义 altchars（把 + / 换成 ! *）
print(base64.b64encode(raw, b'!*'))
# b'!*!!AQ=='
print(base64.b64decode(b'!*!!AQ==', b'!*') == raw)
# True
```

### 3.2 `validate` 与宽松模式

```python
import base64

# 宽松模式：跳过非字母表字符/换行/垃圾
print(base64.b64decode(b'Zm9v*YmFy*'))        # b'foobar'
print(base64.b64decode(b'Zm9v\nYmFy\n'))      # b'foobar'
print(base64.b64decode(b'Zm=9vYQ=='))         # b'fooa'（宽松跳过中间的 '='）
print(base64.b64decode(b'Zm9vYQ==Zm9v'))      # b'fooa'（填充收尾后剩余忽略）
print(base64.b64decode(b'Zm9vYQ==', validate=True))   # b'fooa'

# 严格模式拒绝非字母表字符与非法填充/尾部数据
for bad in (
    lambda: base64.b64decode(b'Z'),                    # 余 1 字符
    lambda: base64.b64decode(b'Zg'),                   # 2 字符无填充
    lambda: base64.b64decode(b'Zm9v*', validate=True), # strict 垃圾
    lambda: base64.b64decode(b'=Zm9v', validate=True), # strict 前导填充
    lambda: base64.b64decode(b'Zm9vYQ==Zm9v', validate=True),  # strict 尾部数据
):
    try:
        bad()
        print('FAIL')
    except ValueError:
        print('rejected')      # 共 5 次
```

- 宽松模式不是“任意损坏都能解”：余数字符或填充结构错误（如 `b'Z'`、`b'Zg'`）仍抛 `ValueError`。
- `validate=True` 适合校验来自不可信来源的 Base64 数据。

### 3.3 Base32 / Base32hex / Base16

```python
import base64

print(base64.b32encode(b'foobar'))
# b'MZXW6YTBOI======'
print(base64.b32hexencode(b'foobar'))
# b'CPNMUOJ1E8======'
print(base64.b16encode(b'foobar'))
# b'666F6F626172'

print(base64.b32decode(b'mzxw6===', casefold=True))
# b'foo'
print(base64.b32decode(b'MZ1Q====', map01=b'I') == base64.b32decode(b'MZIQ===='))
# True（'1' → map01 指定的 'I'；'0' 固定映射为 'O'）

print(base64.b16decode(b'666F'))                  # b'fo'
print(base64.b16decode('666f', casefold=True))    # b'fo'

try:
    base64.b16decode(b'666f')          # 小写但未 casefold
except ValueError:
    print('lowercase rejected')

try:
    base64.b32decode(b'MZ')            # 非 8 字符组对齐
except ValueError:
    print('bad base32 length rejected')
```

### 3.4 Base85 与 Ascii85

```python
import base64

print(base64.b85encode(b'hello world'))
# b'Xk~0{Zy<MXa%^M'
print(base64.b85decode(b'Xk~0{Zy<MXa%^M'))
# b'hello world'

print(base64.a85encode(b'hello world'))
# b'BOu!rD]j7BEbo7'
print(base64.a85decode(b'BOu!rD]j7BEbo7'))
# b'hello world'

# z 折叠（4 个全零字节）、y 折叠（foldspaces）
print(base64.a85encode(b'\0\0\0\0'))                    # b'z'
print(base64.a85decode(b'z'))                           # b'\x00\x00\x00\x00'
print(base64.a85encode(b'    ', foldspaces=True))       # b'y'
print(base64.a85decode(b'y', foldspaces=True))          # b'    '

# Adobe 框
e = base64.a85encode(b'hello world', adobe=True)
print(e)                                                # b'<~BOu!rD]j7BEbo7~>'
print(base64.a85decode(e, adobe=True) == b'hello world')  # True

# 换行（wrapcol）
print(base64.a85encode(b'zap', wrapcol=4))              # b'H=:a'（长度恰为 4，无换行）

# pad=True：先补零到 4 字节倍数，解码得到补零后的数据
print(base64.a85decode(base64.a85encode(b'zap', pad=True)) == b'zap\0')
# True

try:
    base64.a85decode(b'BOu!rD', adobe=True)   # 缺 ~> 结尾
except ValueError:
    print('missing ~> rejected')
```

### 3.5 `encodebytes` / `decodebytes` 与文件接口

```python
import io
import base64

print(base64.encodebytes(b'hello world'))
# b'aGVsbG8gd29ybGQ=\n'
print(base64.decodebytes(b'aGVsbG8gd29ybGQ=\n'))
# b'hello world'

data = b'foobar' * 20
eb = base64.encodebytes(data)
print(eb.endswith(b'\n'), base64.decodebytes(eb) == data)
# True True

src = io.BytesIO(data)
dst = io.BytesIO()
base64.encode(src, dst)
print(dst.getvalue() == eb)        # True

src2 = io.BytesIO(eb)
dst2 = io.BytesIO()
base64.decode(src2, dst2)
print(dst2.getvalue() == data)     # True
```

- `encodebytes` 每 57 字节切块、每行 76 字符；`decodebytes` 忽略换行/空白，可直接解码多行文本。
- `encode`/`decode` 读取整个输入流并写入输出流；适合旧代码迁移，新代码可直接使用 `encodebytes`/`decodebytes`。

### 3.6 输入类型与错误类型

```python
import base64

# 编码接受 bytes-like；解码接受 bytes-like 或纯 ASCII str
print(base64.b64decode('Zm9vYQ=='))          # b'fooa'
print(base64.b64encode(bytearray(b'foo')))   # b'Zm9v'
print(base64.b32decode(bytearray(b'MZXW6===')))  # b'foo'

for fn in (
    lambda: base64.b64encode('foo'),                 # 编码侧不接受 str
    lambda: base64.b64decode(123),                   # 类型错误
    lambda: base64.b64decode('Zm9vYQ' + chr(8364)),  # 非 ASCII str
    lambda: base64.b64decode(b'Zm9v', altchars=b'!'),    # altchars 长度不为 2
    lambda: base64.b32decode(b'MZXW6===', map01=b'II'),  # map01 长度不为 1
):
    try:
        fn()
        print('FAIL')
    except (TypeError, ValueError) as e:
        print(type(e).__name__)
```

- 错误类型区分：类型不符抛 `TypeError`；非 ASCII `str`、长度/字母表/填充/选项长度错误抛 `ValueError`。
- `altchars`/`map01` 长度错误在本仓为 `ValueError`（CPython 中为 `assert`，不要依赖 `AssertionError`）。

---

## 4. 限制与注意事项

1. **依赖 `_base64.pil`**：`base64` 前端导入时加载 `build/Lib/_base64.pil`（或部署目录 `Lib/_base64.pil`）；只拷贝可执行文件而未带 `Lib/` 时 `import base64` 失败。`embed` 单文件形态不内嵌 `.pil`，需按部署方式携带插件文件。
2. **错误统一为 `ValueError`**：没有单独的 `base64.Error`；CPython 的 `binascii.Error` 是 `ValueError` 子类，本仓直接抛 `ValueError`，捕获 `ValueError` 两边通用。`binascii` 模块（纯脚本）会复用本模块并包装成 `binascii.Error`。
3. **输入类型限制**：编码只收 `bytes-like`；解码收 `bytes-like` 或纯 ASCII `str`；非 ASCII `str` 抛 `ValueError`；`decodebytes` 不接受 `str`。
4. **`validate` 语义**：`b64decode(validate=False)` 宽松跳过非字母表字符但保留填充结构校验；`validate=True` 严格拒绝任何非字母表字符（包括空白/换行）、非法填充与尾部数据。
5. **`altchars` 告警**：`b64decode(altchars=...)`（含 `urlsafe_b64decode`）遇到输入中的标准 `+`/`/` 会按 CPython 3.15 语义发 `FutureWarning`（`validate=False`）或 `DeprecationWarning`（`validate=True`）；未来版本可能改为错误。若需要无告警，先规范化输入。
6. **`altchars`/`map01` 长度校验**：本仓抛 `ValueError`（`altchars must be a 2-byte string` / `map01 must be a 1-byte string`），与 CPython 的 `AssertionError` 不同；不要依赖 `assert` 行为。
7. **Base32 对齐与 `map01`**：`b32decode`/`b32hexdecode` 要求 8 字符组对齐（`padchars ∈ {0,1,3,4,6}`）；`b32decode` 的 `map01` 只影响 `'1'`（映射为 `map01`），`'0'` 固定映射为 `'O'`；`b32encode`/`b32hexencode` 输出恒为大写。
8. **Base16 大小写**：`b16encode` 输出大写；`b16decode` 默认仅收大写，小写需 `casefold=True`；奇长/非十六进制抛 `ValueError`。
9. **Base85 与 Ascii85 差异**：`b85*` 是 RFC 1924（无选项）；`a85*` 是 Adobe/btoa Ascii85（支持 `z`/`y` 折叠、`wrapcol`、`pad`、`adobe`、`ignorechars`）。`a85decode` 默认忽略空白；传 `ignorechars=None` 抛 `TypeError`；`adobe=True` 必须带 `~>` 结尾。
10. **Ascii85 `pad` 行为**：`a85encode(..., pad=True)` 先把输入补零到 4 字节倍数再编码，解码会得到补零后的数据；调用方若需恢复原长度应自行记录/裁剪。
11. **无流式/增量接口**：所有编解码一次性处理整个 `bytes-like` 输入并返回 `bytes`；没有 `encode_chunk`/流式 `update`；大文件请分块调用或使用上层流式方案（每次分块需自行处理边界/填充）。
12. **旧式文件接口**：`encode`/`decode` 整读整写（非流式）；`output=None` 默认 `sys.stdout`，实际建议显式传二进制流（如 `io.BytesIO`）。
13. **性能**：大块 Base64 解码在 x86-64 标准字母表下走 AVX2 单遍快路径；非标准字母表（`altchars`）、非对齐或非法输入回退标量/全量校验路径；小块调用有固定开销，批量小对象建议合并后一次编码。
14. **线程模型**：`_base64` 无每 VM 之外的可变状态；不同 VM 线程可并发调用；输入/输出 `bytes` 属于调用 VM，不跨 VM 共享对象。

---

## 5. 构建与验证

### 5.1 构建

- 原生内核由 `build.sh` 编译 `src/ext/base64/base64_core.cpp` 生成 `build/Lib/_base64.pil`；脚本前端为 `stdlib/base64.pyl`。
- 修改 `src/ext/base64/` 或 ABI 头后重建：

```bash
PIL=_base64 ./build.sh release
```

- ABI 升级时旧 `.pil` 会在加载期被拒绝；ABI v12 起必须用 `PIL=all` 重建全部 `.pil` 与插件。

### 5.2 验证状态与命令

离线用例：

- `tests/suite/326_base64.pyl`：RFC 4648 §10 官方向量（b64/b32/b32hex/b16 × 7 档）、长度 0–33 全族 roundtrip（含 b64/b32/b32hex/b16/b85/a85/Adobe/foldspaces/pad）、urlsafe/altchars/validate 两态、b32 casefold/map01/对齐校验、b16 大小写、b85/a85 选项与错误、str/bytearray 输入、空输入、`encodebytes`/`decodebytes` 与旧式文件接口。
- `tests/suite/911_base64_decode_fastpath.pyl`：标准字母表各长度（含 0/1/2 padding）、`validate` 两态、非法字符回退、altchars、>32 字节 AVX2 分块与 `b64decode(None)` 类型错误回归。

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\326_base64.pyl
build\pylua.exe tests\suite\911_base64_decode_fastpath.pyl
```

- 本机 2026-12-28 已运行上述用例，均通过。

---

## 6. 相关文档

- [binascii 模块](binascii.md)（hex/QP/UU/CRC 与 base64 复用关系）
- [标准库说明](../标准库说明.md)（`_base64` 内核与 `base64` 前端在标准库三层架构中的位置）
- [嵌入指南](../嵌入指南.md)（`.pil` 插件随包分发）
- [已知问题](../已知问题.md)（`base64`/`binascii` 条目）
- [子模块索引](README.md)
- 源码：`stdlib/base64.pyl`、`src/ext/base64/base64_core.cpp`
- 用例：`tests/suite/326_base64.pyl`、`tests/suite/911_base64_decode_fastpath.pyl`

# codecs 字符编码模块使用说明及示例

> 模块名：`codecs`（脚本前端 `stdlib/codecs.pyl`）
> 编码底座：`src/core/codec.cpp`（内置宿主核心，无 `_codecs` 原生模块；`str.encode` / `bytes.decode` / `bytearray.decode` 直接调用）
> 码表：`src/core/codec_tables.inc`（GBK / Big5 / Shift-JIS / GB18030 内置表）
> 回归用例：`tests/suite/249_codecs.pyl`、`350_codec_bsearch_underflow.pyl`、`284_unicodecase.pyl`（Unicode 大小写相关）；C++ 白盒 `build/tests.exe codec_tables`
> 相关：[str 字符串系统](../str字符串系统设计和使用说明.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[base64](base64.md)、[binascii](binascii.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码
  ├─ str.encode(encoding='utf-8', errors='strict')
  ├─ bytes.decode(encoding='utf-8', errors='strict') / bytearray.decode(...)
  └─ import codecs: codecs.encode / codecs.decode / codecs.lookup / codecs.open
        ▼
stdlib/codecs.pyl                  脚本门面（形状对齐 CPython codecs 子集）
  │  encode / decode 参数适配与透传规则
  │  CodecInfo（name/_name/encode/decode 最小形状）
  │  lookup（编码名校验 + CodecInfo 构造）
  │  open（文本模式强制 encoding，二进制模式透传）
  ▼
src/core/codec.cpp                 内置编码引擎（C++，编译进宿主）
  │  编码名归一：小写 + '_'→'-'；别名表；Windows 代码页表
  │  错误处理：strict / ignore / replace / xmlcharrefreplace /
  │            surrogateescape→replace / surrogatepass、backslashreplace→ignore
  │  手写 UTF-8 / UTF-16 / UTF-32 / ASCII / Latin-1
  │  内置码表 GBK / Big5 / Shift-JIS / GB18030（GB18030 恒走内置表）
  │  Windows：WideCharToMultiByte / MultiByteToWideChar（按代码页）
  │  POSIX：iconv（失败回退内置表；仅 GBK/Big5/SJIS 有表）
  ▼
str（内部 UTF-8）↔ bytes / bytearray / memoryview
```

- **`codecs` 是纯脚本门面**：不实现编码算法，只把 `str.encode` / `bytes.decode` 包装成 CPython 风格的模块接口，并提供 `CodecInfo`、`lookup`、`codecs.open` 的最小形状。
- **编码核心在内置 C++ 层**：`src/core/codec.cpp` 编入宿主，不是 `.pil` 插件，也不存在运行期动态库依赖；`codec_tables.inc` 内置多字节码表。
- **`str` 内部就是 UTF-8**：`str.encode('utf-8')` 是零转码直出（`bytes` 构造）；纯 ASCII 字符串有 ASCII 标志位，ASCII/Latin-1 编解码和 UTF-8 校验带 SIMD 快路径。
- **状态与线程**：码表为只读常量；编码/解码不依赖每 VM 可变状态；多 VM 线程可并发调用。`codecs.open` 返回的是 VM 的普通文件对象，其文件句柄仍遵循 VM/线程模型。
- **错误类型**：编码失败抛 `UnicodeEncodeError`，解码失败抛 `UnicodeDecodeError`（二者继承 `UnicodeError`，最终继承 `ValueError`）；未知编码抛 `LookupError`；参数类型错误抛 `TypeError`；非连续 `memoryview` 解码抛 `BufferError`；非法 `errors` 值抛 `ValueError`。
- **与 `base64`/`binascii` 的分工**：`codecs` 处理字符集编码（UTF/ASCII/Latin-1/中文日文等）；Base64/Hex/QP/UU 等字节表示转换在 `base64` / `binascii`。

### 1.2 支持的编码

编码名先做归一化：转小写、`_` 替换为 `-`；名称内嵌 NUL 视为未知编码。

**内置固定编码：**

| 编码 | 别名/说明 |
|---|---|
| UTF-8 | `utf-8`、`utf8`（归一化后 `UTF_8` 也命中）；无 BOM |
| UTF-16 | `utf-16`、`utf16`；编码固定 **LE + BOM**；解码识别 BOM，无 BOM 按 **LE** |
| UTF-16LE / UTF-16BE | `utf-16-le`/`utf-16le`、`utf-16-be`/`utf-16be`；不写 BOM；解码不剥离 BOM（视作 U+FEFF） |
| UTF-32 | `utf-32`、`utf32`；编码固定 **LE + BOM**；解码识别 BOM，无 BOM 按 **LE** |
| UTF-32LE / UTF-32BE | `utf-32-le`/`utf-32le`、`utf-32-be`/`utf-32be`；不写 BOM |
| ASCII | `ascii`、`us-ascii`；仅 0x00–0x7F |
| Latin-1 | `latin-1`、`latin1`、`iso-8859-1`、`iso8859-1`；0x00–0xFF 一一映射 |
| GBK | `gbk`、`cp936`、`936`、`windows-936` |
| Big5 | `big5` |
| Shift-JIS | `shift-jis`、`sjis`、`shiftjis` |
| GB18030 | `gb18030`；含四字节增补平面（与 CPython 同源内置表，恒走内置表） |

**受限映射（兼容名）：**

- `raw-unicode-escape`、`unicode-escape` 当前映射为 Latin-1（0x00–0xFF 与 Latin-1 同；非 Latin-1 的 `\uXXXX` 转义展开未实现）；
- `idna` 当前映射为 ASCII（ASCII 主机名恒等；非 ASCII punycode 编解码未实现）。

**平台透传编码：**

- **Windows**：未命中别名表时查代码页表并调用 `WideCharToMultiByte`/`MultiByteToWideChar`，支持 `cp1250`–`cp1258`、`windows-1252`/`windows-1251`、`iso-8859-2/5/7/15/8/9`、`koi8-r`/`koi8-u`、`euc-kr`、`euc-jp`、`iso-2022-jp`、`cp950`/`cp949`/`cp932` 等；不在表中的名称抛 `LookupError`。
- **POSIX**：未命中别名表时交给 `iconv`（按系统 iconv 支持范围）；`iconv` 失败且不是内置表编码时抛 `LookupError`。GBK/Big5/Shift-JIS 在 POSIX 上优先 iconv，失败回退内置表；GB18030 恒走内置表。

### 1.3 错误处理模式

`encoding` / `errors` 必须是 `str`；`errors` 默认 `strict`，非法值抛 `ValueError('bad errors value ...')`。

| `errors` | 编码侧（str → bytes） | 解码侧（bytes → str） |
|---|---|---|
| `strict`（默认） | 不可编码字符抛 `UnicodeEncodeError` | 非法字节序列抛 `UnicodeDecodeError` |
| `ignore` | 跳过不可编码字符 | 跳过非法字节/序列（按错误单元前进） |
| `replace` | 用 `?` 替代不可编码字符 | 用 `U+FFFD`（UTF-8 `efbfbd`）替代非法序列 |
| `xmlcharrefreplace` | 不可编码码点写成 `&#NNN;`（如 `中` → `&#20013;`） | 等同 `ignore`（不生成字符引用） |
| `surrogateescape` | 近似为 `replace`（本仓 str 不能携带孤立代理） | 近似为 `replace` |
| `surrogatepass` / `backslashreplace` | 近似为 `ignore` | 近似为 `ignore` |

- 错误消息为简版文本：`'<enc>' codec can't encode character (position N)` / `'<enc>' codec can't decode byte (position N)`。
- `str.encode` 默认 `encoding='utf-8'`、`errors='strict'`；`bytes.decode` / `bytearray.decode` 同理。
- `UnicodeEncodeError` / `UnicodeDecodeError` 继承 `UnicodeError` → `ValueError`，可用 `except ValueError` 统一捕获。

### 1.4 BOM 与字节序

- `utf-16` 编码：总是写 `ff fe`（LE BOM）后跟 UTF-16LE 数据；`utf-16-le`/`utf-16-be` 不写 BOM。
- `utf-16` 解码：开头为 `ff fe` → LE 并剥除 BOM；开头为 `fe ff` → BE 并剥除 BOM；**无 BOM 时按 LE**（所以 `b'\x00A\x00B'.decode('utf-16')` 会按 LE 解释，得到 `䄀䈀` 而不是 `AB`；需要 BE 请显式用 `utf-16-be`）。
- `utf-32` 编码：总是写 `ff fe 00 00`（LE BOM）+ UTF-32LE；`utf-32-le`/`utf-32-be` 不写 BOM。
- `utf-32` 解码：识别 `ff fe 00 00` / `00 00 fe ff` BOM；无 BOM 按 LE。
- UTF-8 无 BOM；GBK/Big5/Shift-JIS/GB18030 无 BOM。
- 带 `-le`/`-be` 后缀的解码不剥离 BOM（按普通字符 U+FEFF 处理），与 CPython 口径一致。

---

## 2. 接口

### 2.1 `str.encode` / `bytes.decode` / `bytearray.decode`

```python
str.encode(encoding='utf-8', errors='strict') -> bytes
bytes.decode(encoding='utf-8', errors='strict') -> str
bytearray.decode(encoding='utf-8', errors='strict') -> str
```

- `encoding`、`errors` 支持位置参数和关键字参数（`encoding=`、`errors=`）；非 `str` 抛 `TypeError`。
- `str.encode` 的 UTF-8 快速路径直接返回 `bytes`（纯 ASCII 源会保留 ASCII 标志位）；其他编码走 `pyl_codec_encode`。
- `bytes.decode` 的 UTF-8 默认路径：纯 ASCII 快路径 → SIMD UTF-8 校验快路径 → 非法时按 `errors` 走慢路径。
- `bytearray.decode` 与 `bytes.decode` 共用实现；`memoryview` 没有 `.decode` 方法，可用 `codecs.decode(mv, ...)`（要求 C 连续）。

### 2.2 `codecs` 模块函数

| 接口 | 行为 |
|---|---|
| `encode(obj, encoding='utf-8', errors='strict')` | `obj` 为 `str` 时调用 `obj.encode(encoding, errors)` 返回 `bytes`；为 `bytes`/`bytearray` 时返回 `bytes(obj)`（**透传，不校验 encoding/errors**）；`memoryview` 或其他类型抛 `TypeError` |
| `decode(obj, encoding='utf-8', errors='strict')` | `obj` 为 `bytes`/`bytearray` 时解码为 `str`；为 `memoryview` 时要求 `c_contiguous`（否则 `BufferError('memoryview: underlying buffer is not C-contiguous')`），先转 `bytes` 再解码；为 `str` 时原样返回（**透传，不校验 encoding/errors**）；其他类型抛 `TypeError` |
| `lookup(encoding)` | 要求 `encoding` 为 `str`（否则 `TypeError`）；用 `''.encode(encoding)` 校验编码名，未知名抛 `LookupError`；返回 `CodecInfo(encoding)`（保留传入名称） |
| `open(file, mode='r', encoding=None, errors='strict', buffering=None)` | 见 §2.5 |

> 偏差提示：CPython 的 `codecs.encode` 只接受 `str`（`bytes` 会 `TypeError`），本仓允许 `bytes`/`bytearray` 透传；`codecs.decode` 也允许 `str` 透传。这是本仓既有兼容行为。

### 2.3 `CodecInfo`

`lookup(encoding)` 返回 `CodecInfo` 实例，提供无状态编解码器的最小形状：

| 成员 | 说明 |
|---|---|
| `name` | 传入的编码名（原样保留，不做归一化） |
| `_name` | 与 `name` 相同的兼容别名 |
| `encode(obj, errors='strict')` | 返回 `(bytes, len(obj))`；字节/字符消耗计数为 `len(obj)` |
| `decode(obj, errors='strict')` | 返回 `(str, len(obj))`；消耗计数为 `len(obj)` |

- 没有 `incrementalencoder` / `incrementaldecoder` / `streamreader` / `streamwriter` 属性；不提供 `codecs.register` / `register_error` 自定义注册机制。
- `CodecInfo.encode/decode` 内部调用模块级 `encode`/`decode`，因此同样遵守 `bytes`/`str` 透传规则。

### 2.4 编码名查找规则

1. 输入名称必须为 `str`；名称中含 NUL 直接视为未知编码（`LookupError`）。
2. 归一化：ASCII 大写转小写，`_` 转 `-`。
3. 查内置别名表（§1.2）；命中即使用对应内置实现。
4. 未命中时：
   - Windows：查代码页表 → 平台 API；未列出则 `LookupError`；
   - POSIX：尝试 `iconv`；失败则 `LookupError`。
5. `codecs.lookup(name)` 通过 `''.encode(name)` 做同样的有效性校验；`name` 非 `str` 时在 `lookup` 先抛 `TypeError`。

### 2.5 `codecs.open`

```python
codecs.open(file, mode='r', encoding=None, errors='strict', buffering=None)
```

- `mode` 含 `'b'`（二进制模式）：直接返回内建 `open(file, mode)` 的原始文件对象；`encoding`/`errors`/`buffering` 不参与（与 CPython 行为一致，二进制模式返回原始流）。
- 文本模式：
  - `encoding is None` → `TypeError("codecs.open() requires an encoding")`；
  - 否则委托内建 `open(file, mode, encoding=encoding, errors=errors)`；
  - `buffering` 参数被接受但不转发（偏差，见 §5）。
- 返回对象是 VM 的普通文件对象；读写文本时经 `str.encode`/`bytes.decode` 使用指定编码与错误处理。

---

## 3. 使用示例

> 以下示例在 `build/pylua.exe` 上运行验证；`hex()` 输出用于展示字节内容。

### 3.1 `codecs.encode` / `codecs.decode` 基本用法

```python
import codecs

print(codecs.encode('中文'))
# => b'\xe4\xb8\xad\xe6\x96\x87'
print(codecs.encode('中文', 'gbk').hex())
# => d6d0cec4

print(codecs.encode(b'ab'), type(codecs.encode(bytearray(b'ab'))).__name__)
# => b'ab' bytes

try:
    codecs.encode(memoryview(b'ab'))
except Exception as e:
    print(type(e).__name__)
# => TypeError

print(codecs.decode(b'\xe4\xb8\xad\xe6\x96\x87'))
# => 中文
print(codecs.decode('abc'))
# => abc

print(codecs.decode(memoryview(b'ab')))
# => ab

mv = memoryview(b'abcd')[::2]
try:
    codecs.decode(mv)
except Exception as e:
    print(type(e).__name__, e)
# => BufferError memoryview: underlying buffer is not C-contiguous

try:
    codecs.encode(1)
except Exception as e:
    print(type(e).__name__)
# => TypeError
try:
    codecs.decode(1)
except Exception as e:
    print(type(e).__name__)
# => TypeError
```

- `codecs.encode` 对 `str` 做真正编码；对 `bytes`/`bytearray` 只做透传返回 `bytes`，不校验编码名/错误处理器。
- `codecs.decode` 对 `str` 直接原样返回；`memoryview` 必须 C 连续。

### 3.2 常用编码与别名

```python
print('中'.encode('utf-8').hex(), '中'.encode('utf_8').hex())
# => e4b8ad e4b8ad
print('AB'.encode('ascii').hex())
# => 4142
print('é'.encode('latin-1').hex(), 'é'.encode('iso-8859-1').hex())
# => e9 e9

print('中文'.encode('gbk').hex(), bytes.fromhex('d6d0cec4').decode('gbk'))
# => d6d0cec4 中文
print('中文'.encode('big5').hex(), '中文'.encode('big5').decode('big5'))
# => a4a4a4e5 中文
print('あいう漢字'.encode('shift-jis').hex(),
      'あいう漢字'.encode('shift_jis').decode('sjis'))
# => 82a082a282a48abf8e9a あいう漢字
print('中文'.encode('gb18030').hex(), '\U0001F600'.encode('gb18030').hex(),
      bytes.fromhex('9439fc36').decode('gb18030') == '\U0001F600')
# => d6d0cec4 9439fc36 True
print('中'.encode('cp936').hex())
# => d6d0cec4
```

- 编码名大小写不敏感，`_` 与 `-` 等价：`utf_8`/`UTF_8` → `utf-8`，`shift_jis` → `shift-jis`。
- GB18030 支持增补平面四字节序列（如 `😀` → `9439fc36`）。
- GBK/Big5/Shift-JIS 在 Windows 走系统代码页，在 POSIX 走 iconv 并以内置表兜底；边缘扩展字符可能随平台略有差异。

### 3.3 UTF-16 / UTF-32 与 BOM

```python
print('AB'.encode('utf-16').hex())
# => fffe41004200
print('AB'.encode('utf-16-le').hex(), 'AB'.encode('utf-16-be').hex())
# => 41004200 00410042
print(b'\xff\xfeA\x00B\x00'.decode('utf-16'))
# => AB
print(b'\x00A\x00B'.decode('utf-16-be'))
# => AB
print(b'\x00A\x00B'.decode('utf-16'))
# => 䄀䈀

print('中'.encode('utf-16-le').hex())
# => 2d4e
print('\U0001F600'.encode('utf-16-le').hex())
# => 3dd800de
print('AB中'.encode('utf-32').hex())
# => fffe000041000000420000002d4e0000
print((b'\x00\x00\xfe\xff' + 'AB'.encode('utf-32-be')).decode('utf-32'))
# => AB
```

- `utf-16`/`utf-32` 编码固定写 LE BOM；`utf-16-le`/`utf-16-be` 等不写 BOM。
- 无 BOM 的 `utf-16` 输入按 LE 解释；需要指定大端请用 `utf-16-be`。

### 3.4 错误处理

```python
for errs in ('strict', 'ignore', 'replace', 'xmlcharrefreplace',
             'surrogateescape', 'surrogatepass', 'backslashreplace'):
    try:
        r = '中'.encode('ascii', errs)
        print('enc', errs, r)
    except Exception as e:
        print('enc', errs, type(e).__name__)
    try:
        r = b'\xffA'.decode('ascii', errs)
        print('dec', errs, r)
    except Exception as e:
        print('dec', errs, type(e).__name__)
# => enc strict UnicodeEncodeError
# => dec strict UnicodeDecodeError
# => enc ignore b''
# => dec ignore A
# => enc replace b'?'
# => dec replace �A
# => enc xmlcharrefreplace b'&#20013;'
# => dec xmlcharrefreplace A
# => enc surrogateescape b'?'
# => dec surrogateescape �A
# => enc surrogatepass b''
# => dec surrogatepass A
# => enc backslashreplace b''
# => dec backslashreplace A

print('中A'.encode('ascii', 'xmlcharrefreplace'))
# => b'&#20013;A'
print(b'\xff\xd6\xd0'.decode('gbk', 'replace').encode('utf-8').hex())
# => efbfbde4b8ad
print(b'\xff\xd6\xd0'.decode('gbk', 'ignore'))
# => 中
```

错误与异常：

```python
try:
    '中'.encode('ascii')
except Exception as e:
    print(type(e).__name__, e)
# => UnicodeEncodeError 'ascii' codec can't encode character (position 0)

try:
    b'\xff'.decode('utf-8')
except Exception as e:
    print(type(e).__name__, e)
# => UnicodeDecodeError 'utf-8' codec can't decode byte (position 0)

try:
    'x'.encode('ascii', 'bad-errors')
except Exception as e:
    print(type(e).__name__)
# => ValueError

for enc in ('no-such-codec', 'gbk\0x'):
    try:
        'x'.encode(enc)
    except Exception as e:
        print(repr(enc), type(e).__name__)
# => 'no-such-codec' LookupError
# => 'gbk\x00x' LookupError
```

- `surrogateescape` 近似 `replace`；`surrogatepass`/`backslashreplace` 近似 `ignore`（本仓 str 不能携带孤立代理，也没有反斜杠转义编码通道）。
- 解码侧 `xmlcharrefreplace` 等同 `ignore`。
- 编码名内嵌 NUL 不会被截断匹配，直接按未知编码抛 `LookupError`。

### 3.5 `lookup` 与 `CodecInfo`

```python
import codecs

info = codecs.lookup('utf-8')
print(info.name, info._name)
# => utf-8 utf-8
print(info.encode('中'))
# => (b'\xe4\xb8\xad', 1)
print(info.decode(b'\xe4\xb8\xad'))
# => ('中', 3)
print(info.encode('A', 'strict'), info.decode(b'A', 'strict'))
# => (b'A', 1) ('A', 1)

try:
    codecs.lookup('no-such-codec')
except Exception as e:
    print(type(e).__name__)
# => LookupError
try:
    codecs.lookup(1)
except Exception as e:
    print(type(e).__name__)
# => TypeError
```

- `CodecInfo.encode` 的第二个返回值是消耗的字符数（`len(str)`），`decode` 的第二个返回值是消耗的字节数（`len(bytes)`）；这是 CPython 无状态 codec 的元组协议。

### 3.6 `codecs.open`

```python
import codecs
import os

path = 'build/tmp/_codecs_demo.txt'
if not os.path.exists('build/tmp'):
    os.mkdir('build/tmp')
f = codecs.open(path, 'w', encoding='utf-8')
f.write('中文\n')
f.close()

f = codecs.open(path, 'r', encoding='utf-8')
print(f.readline().strip())
f.close()
# => 中文

try:
    codecs.open(path, 'r')
except Exception as e:
    print(type(e).__name__)
# => TypeError

f = codecs.open(path, 'rb')
print(type(f).__name__)
f.close()
# => file
os.remove(path)
```

- 文本模式必须显式提供 `encoding`；二进制模式直接返回原始文件对象并忽略 `encoding`/`errors`。
- `buffering` 参数当前仅接收、不转发到底层 `open`。

---

## 4. 构建与验证

### 4.1 构建

`codecs` 的编码引擎编入宿主，不需要 `.pil`：

- 源文件：`src/core/codec.cpp`、`src/core/codec_tables.inc`（内置码表）、`stdlib/codecs.pyl`（脚本门面）；
- 正常构建 `pylua` / `libpylua.a` 即包含；`codecs` 在 `build/Lib/codecs.pyl` 或内嵌标准库中可用；
- Windows 平台透传依赖系统代码页 API（`WideCharToMultiByte`/`MultiByteToWideChar`）；POSIX 平台透传依赖系统 `iconv`；
- 与 `MIMALLOC` 等分配器选项无关。

### 4.2 回归测试

```bash
build\pylua.exe tests\suite\249_codecs.pyl
build\pylua.exe tests\suite\350_codec_bsearch_underflow.pyl
build\pylua.exe tests\suite\284_unicodecase.pyl
build\tests.exe codec_tables
```

当前 Windows 构建实跑均通过：

| 用例 | 覆盖点 |
|---|---|
| `249_codecs.pyl` | UTF-8/UTF-16/UTF-32/ASCII/Latin-1/GBK/Big5/Shift-JIS/GB18030 编解码、BOM、错误处理、未知编码 `LookupError` |
| `350_codec_bsearch_underflow.pyl` | GB18030 内置表 U+0080–U+00A4 边界、四字节增补平面、replace/ignore |
| `284_unicodecase.pyl` | Unicode 大小写/判定（相邻字符串语义回归） |
| C++ `codec_tables` | 白盒强制走 `codec_tables.inc` 校验 GBK/Big5/Shift-JIS/GB18030 双向锚点 |

快速自检：

```python
import codecs

print(codecs.encode('中文', 'gbk').hex())
print(codecs.decode(b'\xe4\xb8\xad\xe6\x96\x87'))
print('😀'.encode('gb18030').hex())
print('AB'.encode('utf-16').hex())
```

当前构建输出：

```text
d6d0cec4
中文
9439fc36
fffe41004200
```

---

## 5. 限制与注意事项

### 5.1 与 CPython 的偏差

- **`codecs` 是子集**：只提供 `encode`/`decode`/`CodecInfo`/`lookup`/`open`；没有完整 codec registry、`register`/`register_error`、`incrementalencoder`/`incrementaldecoder`、`StreamReader`/`StreamWriter`、`EncodedFile`、`iterencode`/`iterdecode`、`decode`/`encode` 的 `errors` 自定义处理器回调等。
- **`codecs.encode` / `decode` 透传**：`codecs.encode(bytes/bytearray)` 返回 `bytes`，`codecs.decode(str)` 原样返回；透传分支不校验 `encoding`/`errors`（CPython `codecs.encode` 只收 `str`）。
- **`CodecInfo` 最小形状**：只有 `name`/`_name`/`encode`/`decode`，返回 `(结果, len(obj))`；没有流式/增量编码器属性；`lookup` 返回的 `name` 保留调用方原始字符串。
- **`codecs.open`**：`buffering` 接收但不转发；文本模式必须显式 `encoding`；二进制模式直接返回原始 `file` 并忽略 `encoding`/`errors`。
- **`memoryview`**：`codecs.encode(memoryview)` 抛 `TypeError`（错误文案与 CPython 略异）；`codecs.decode(memoryview)` 要求 C 连续，否则 `BufferError`。
- **错误消息**：`UnicodeEncodeError`/`UnicodeDecodeError` 使用简版消息 `'<enc>' codec can't encode character (position N)` / `can't decode byte (position N)`；不保证 CPython 的 `encoding/object/start/end/reason` 等细粒度属性。
- **兼容名受限**：`raw-unicode-escape`/`unicode-escape` 目前等同 Latin-1（非 Latin-1 的 `\uXXXX` 转义展开未实现）；`idna` 等同 ASCII（非 ASCII punycode 未实现）。
- **代理相关错误处理**：`surrogateescape` 近似 `replace`；`surrogatepass`/`backslashreplace` 近似 `ignore`；本仓 `str` 不能携带孤立代理。
- **平台差异**：GBK/Big5/Shift-JIS 在 Windows 走系统代码页，在 POSIX 走 iconv/内置表；边缘扩展区字符（如 Shift-JIS NEC 扩展、Big5 HKSCS 边缘）可能随平台不同；GB18030 恒走内置表以保持跨平台一致。Windows 未列入代码页表的名称直接 `LookupError`；POSIX 未知名称取决于系统 iconv。
- **BOM 行为**：`utf-16`/`utf-32` 编码固定 LE + BOM（不随宿主端序）；无 BOM 解码默认 LE；带 `-le`/`-be` 后缀解码不剥离 BOM。
- **超大输出**：编码/解码结果过大时可能抛 `OverflowError('string too large' / 'bytes too large')`。

### 5.2 使用建议

- 跨平台数据交换优先 UTF-8（无 BOM、字节稳定）；需要固定端序时显式使用 `utf-16-le`/`utf-16-be`/`utf-32-le`/`utf-32-be`，不要依赖 `utf-16` 的无 BOM 默认端序。
- 读取外部不可信字节时显式选择 `errors='strict'`（默认）或按业务选择 `replace`/`ignore`；不要依赖 `surrogateescape` 保留原始字节。
- 处理文件文本编码优先使用 `open(..., encoding=..., errors=...)` 或 `codecs.open(...)`；`codecs.open` 的文本模式必须给 `encoding`。
- 需要 Base64/Hex/压缩等字节变换时使用 `base64`/`binascii`/`zlib`，不要用字符编码代替。
- 多线程/多 VM 下编码函数无共享可变状态，可并发调用；`codecs.open` 返回的文件对象遵循 VM/线程使用约束。

---

## 6. 相关文档

- [str 字符串系统设计和使用说明](../str字符串系统设计和使用说明.md)：内部 UTF-8、ASCII 优化、码点长度槽、侧表
- [标准库说明](../标准库说明.md)：`codecs` 在标准库分层中的位置与相邻模块
- [已知问题](../已知问题.md)：`codecs`/`memoryview` 相关偏差
- [base64](base64.md)、[binascii](binascii.md)：字节编码与转换
- [io 模块](io.md)：文本/二进制文件流与编码参数
- 源码：`stdlib/codecs.pyl`、`src/core/codec.cpp`、`src/core/codec_tables.inc`

# base64 模块（原生内核 `_base64` + 脚本前端 `base64`）设计与使用说明

> 原生内核：`_base64`（外置 `.pil`：`src/ext/base64/base64_core.cpp`，构建为 `build/Lib/_base64.pil`）
> 脚本前端：`stdlib/base64.pyl`
> 相关：[binascii](binascii.md)、[标准库说明](../标准库说明.md)

## 1. 定位与设计

`base64` 采用“**外置 C++ 编解码内核 + 脚本参数适配**”：

- **`_base64` 内核**（2026-12-22 从内置 `runtime/base64_mod.cpp` 迁出为 `.pil` 插件，函数名与实参形状不变）：
  - 10 个仅位置参数原语：`b64_encode/b64_decode`、`b32_encode/b32_decode`、`b32hex_encode/b32hex_decode`、`b16_encode/b16_decode`、`b85_encode/b85_decode`、`a85_encode/a85_decode`；
  - 输出长度先算准（编码按输入长度闭式给出，解码先统计有效字符），定长缓冲直写，不再逐字符 `push`/`string` 再整块拷贝；
  - 64 KiB 以内输出落栈内联缓冲，超出走一次堆临时缓冲，结果经 `new_bytes` 一次拷入；
  - 入参通过 `bytes_data` 零拷贝读取（兼容 `bytearray`/`memoryview`）；小可选参数读后即拷贝进栈数组，不跨 API 调用持有借用指针；
  - x86-64 下 `b64_decode` 有 AVX2 单遍快路径（标准字母表、4 对齐、严格/宽松模式校验，失败回退全量校验以保持错误文案）；其他后端标量实现；
  - 错误统一为 `ValueError`（CPython `binascii.Error` 本身是 `ValueError` 子类）；`altchars`/`map01` 长度校验用 `ValueError`（CPython 为裸 `assert`）。
- **`base64` 脚本前端**：
  - 公共 API：`b64encode/b64decode`、`standard_b64encode/decode`、`urlsafe_b64encode/decode`、`b32encode/decode`、`b32hexencode/decode`、`b16encode/decode`、`b85encode/decode`、`a85encode/decode`、`encodebytes/decodebytes`、`encode/decode`（文件接口）；
  - 参数适配：`altchars` 长度 2 校验、`validate`、`map01`、`casefold`、`foldspaces`/`wrapcol`/`pad`/`adobe`/`ignorechars`；
  - 编码侧只收 `bytes-like`（`bytes`/`bytearray`/`memoryview`，子类先归一为 `bytes`）；解码侧收 `bytes-like` 或纯 ASCII `str`；
  - `b64decode(altchars=...)` 对输入中原有的 `+`/`/` 按标准表解码并按 CPython 3.15 语义告警（`validate=False` → `FutureWarning`，`True` → `DeprecationWarning`）；
  - `b32` 解码要求 8 字符组对齐（`padchars ∈ {0,1,3,4,6}`）；`b16` 输出恒大写；`a85` 支持 `z` 全零折叠、`y`/`foldspaces`、`<~ ~>` Adobe 框、`wrapcol` 换行；
  - `encodebytes` 每 57 字节分块、76 字符换行（不含换行）；`decodebytes` 忽略换行/空白。
- **加载依赖**：`import base64` 触发脚本前端，前端 `import _base64` 时加载 `build/Lib/_base64.pil`；构建未产出 `.pil` 时导入失败（见[构建说明](../嵌入指南.md)）。

## 2. 接口概览

| 类别 | 接口 |
|---|---|
| Base64 | `b64encode(s, altchars=None)` / `b64decode(s, altchars=None, validate=False)`、`standard_b64encode/decode`、`urlsafe_b64encode/decode` |
| Base32 | `b32encode/decode(s, casefold=False, map01=None)`、`b32hexencode/decode` |
| Base16 | `b16encode/decode(s, casefold=False)` |
| Base85 | `b85encode/decode(b)` |
| Ascii85 | `a85encode(b, foldspaces=False, wrapcol=0, pad=False, adobe=False)` / `a85decode(b, foldspaces=False, adobe=False, ignorechars=...)` |
| 文件/块 | `encodebytes(s)` / `decodebytes(s)`、`encode(input, output=None)` / `decode(input, output=None)` |

## 3. 使用示例

```python
import base64

raw = b'hello world'
enc = base64.b64encode(raw)
print(enc)
print(base64.b64decode(enc) == raw)

print(base64.urlsafe_b64encode(b'\xfb\xff'))
print(base64.b64decode(base64.urlsafe_b64encode(b'\xfb\xff'), altchars=b'-_') == b'\xfb\xff')

print(base64.b32encode(b'hi'))
print(base64.b16encode(b'hi'))

print(base64.b85encode(raw))
print(base64.a85encode(raw))
print(base64.a85decode(base64.a85encode(raw)) == raw)

blob = base64.encodebytes(raw)
print(b'\n' in blob, base64.decodebytes(blob) == raw)

try:
    base64.b64decode('***', validate=True)
except ValueError:
    print('invalid base64 rejected')
```

预期输出（编码串按 RFC 标准）：

```
aGVsbG8gd29ybGQ=
True
b'-_8='
True
NBUQ====
6869
Xk~0{Zy<MXa%^M
BOu!rD]j7BEbo7
True
True True
invalid base64 rejected
```

## 4. 限制与注意事项

- **依赖 `.pil`**：`_base64.pil` 是构建产物；若只拷贝可执行文件而未带 `build/Lib/_base64.pil`，`import base64` 会失败。请按[嵌入指南](../嵌入指南.md)随发布包携带 `Lib/`。
- **错误类型**：统一 `ValueError`（含 `binascii.Error` 兼容场景）；`altchars`/`map01` 长度错误也是 `ValueError`，不要依赖 `AssertionError`。
- **输入类型**：编码只收 `bytes-like`；解码收 `bytes-like` 或纯 ASCII `str`；非 ASCII `str` 抛 `ValueError`（"string argument should contain only ASCII characters"）。
- **`validate`**：`b64decode(..., validate=True)` 拒绝非字母表字符与错误填充；`False` 宽松跳过垃圾字符（但填充结构仍校验）。
- **`altchars` 告警**：输入中出现标准 `+`/`/` 时，按 CPython 3.15 语义发 `FutureWarning`/`DeprecationWarning`；生产代码若需严格避免，先规范输入或过滤告警。
- **`b85`/`a85`**：`a85decode` 的 `ignorechars` 默认忽略空白；传 `None` 会按 CPython 语义抛 `TypeError`（对 `None` 迭代）。
- **性能**：大块 Base64 走定长直写 + AVX2（x86-64）；小块有固定开销，批量小对象建议合并后再编码。
- **线程**：`_base64` 无每 VM 之外的可变状态；不同 VM 线程可并发调用；结果 `bytes` 属于调用 VM。

## 5. 相关文档

- [binascii 模块](binascii.md)
- [标准库说明](../标准库说明.md)
- [嵌入指南](../嵌入指南.md)（`.pil` 随包分发）
- [已知问题](../已知问题.md)

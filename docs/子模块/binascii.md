# binascii 模块（原生内核 `_binascii` + 脚本前端 `binascii`）设计与使用说明

> 原生内核：`_binascii`，源码 `src/runtime/binascii_mod.cpp`，惰性注册
> 脚本前端：`stdlib/binascii.pyl`
> 相关：[base64](base64.md)、[zlib](zlib.md)

## 1. 定位与设计

`binascii` 采用“**原生热路径 + 脚本完整门面**”：

- **`_binascii` 原生内核**：
  - `hexlify(data, sep=None, bytes_per_sep=1)`：单次扫描 + 静态表，支持分隔符（`sep` 为 1 字节 `bytes`/`str`，`bytes_per_sep` 正负控制分组方向）；大小写输出小写十六进制；
  - `unhexlify(data)`：单次扫描解析十六进制（大小写均可），奇数长度/非法字符抛 `ValueError`；
  - `b2a_qp(data, quotetabs=False, istext=True, header=False)` / `a2b_qp(data, header=False)`：quoted-printable 编解码，语义对齐 CPython `binascii`（行尾/换行处理、`=XX` 转义）；
  - 输入通过 `bytes`/`bytearray` 缓冲视图读取，输出一次 `bytes` 分配。
- **脚本前端 `binascii.pyl`**：
  - `Error(ValueError)`、`Incomplete(Error)`；
  - `hexlify/b2a_hex`、`unhexlify/a2b_hex`（奇数长度/非法字符转 `Error`）；
  - `a2b_base64(data, strict_mode=False)` / `b2a_base64(data, *, newline=True, wrapcol=0)`：复用 `_base64` 内核（见 [base64](base64.md)），`wrapcol` 折行；
  - `a2b_qp/b2a_qp`：转出/包装原生；
  - `a2b_uu/b2a_uu`：纯脚本 UU 编解码；
  - `crc32(data, crc=0)`：转发 `zlib.crc32`；`crc_hqx(data, crc)`：脚本实现（16 位 CRC-CCITT 风格，按 CPython 语义）；
  - 输入类型：编码侧只收 `bytes`/`bytearray`（不接受任意 buffer/`memoryview`）；解码侧收 `bytes`/`bytearray` 或纯 ASCII `str`。
- **与 CPython 偏差**：只收 `bytes`/`bytearray`（不接 `memoryview` 等任意 buffer）；`a2b_base64` 的 `strict_mode` 参数为项目扩展/兼容；`b2a_qp` 行尾细节按实现；错误类型统一 `binascii.Error`/`ValueError`。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `hexlify(data, sep=None, bytes_per_sep=1)` / `b2a_hex` | 字节转十六进制字符串（`bytes`） |
| `unhexlify(data)` / `a2b_hex` | 十六进制字符串转 `bytes` |
| `a2b_base64(data, strict_mode=False)` | Base64 解码（复用 `_base64`） |
| `b2a_base64(data, *, newline=True, wrapcol=0)` | Base64 编码；`newline` 末尾加 `\n`；`wrapcol` 折行 |
| `a2b_qp(data, header=False)` / `b2a_qp(data, quotetabs=False, istext=True, header=False)` | Quoted-printable 编解码 |
| `a2b_uu(data)` / `b2a_uu(data)` | UU 编解码 |
| `crc32(data, crc=0)` | CRC32（转发 `zlib`） |
| `crc_hqx(data, crc)` | 16 位 CRC（脚本实现） |
| `Error` / `Incomplete` | 异常类 |

## 3. 使用示例

```python
import binascii

print(binascii.hexlify(b'\x01\xff'))
print(binascii.unhexlify('01ff'))
print(binascii.hexlify(b'\x01\x02\x03\x04', sep=b':', bytes_per_sep=1))

enc = binascii.b2a_base64(b'hi')
print(enc)
print(binascii.a2b_base64(enc))

print(hex(binascii.crc32(b'123456789')))
print(len(binascii.b2a_qp(b'a b')) > 0)

uu = binascii.b2a_uu(b'hello')
print(binascii.a2b_uu(uu) == b'hello')

try:
    binascii.unhexlify('abc')
except binascii.Error:
    print('odd hex rejected')
```

预期输出：

```
b'01ff'
b'\x01\xff'
b'01:02:03:04'
b'aGk=\n'
b'hi'
0xcbf43926
True
True
odd hex rejected
```

## 4. 限制与注意事项

- **输入类型严格**：编码只收 `bytes`/`bytearray`；解码收 `bytes`/`bytearray` 或纯 ASCII `str`；`memoryview` 不支持，请先 `bytes(mv)`。
- **`b2a_base64` 默认带换行**：`newline=True` 时结果末尾有 `\n`；需要纯 base64 请 `newline=False` 或 `.strip()`。
- **`wrapcol`**：小于 4 按 4 处理，并按 4 的倍数向下取整；折行使用 `\n`。
- **`unhexlify` 错误**：奇数长度抛 `binascii.Error`（脚本前端捕获底层 `ValueError` 转抛）；非法字符也抛 `Error`。
- **`b2a_qp`/`a2b_qp`**：参数语义与 CPython 对齐但有边界差异（`istext`/`header`/行尾处理）；二进制大块优先用 base64 而非 QP。
- **`crc_hqx`**：纯脚本实现，性能低于原生 `crc32`；仅用于兼容旧协议。
- **`a2b_uu/b2a_uu`**：脚本实现，遵循传统 UU 编码；大文件性能有限。
- **线程**：无每 VM 之外的可变状态；结果 `bytes` 属于调用 VM。

## 5. 相关文档

- [base64 模块](base64.md)
- [zlib 模块](zlib.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

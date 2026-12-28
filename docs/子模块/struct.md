# struct 模块（原生内核 `_struct` + 脚本前端 `struct`）设计与使用说明

> 原生内核：`_struct`，源码 `src/runtime/perf_kernels.cpp`，惰性注册
> 脚本前端：`stdlib/struct.pyl`
> 相关：[array](array.md)、[binascii](binascii.md)、[serialize](serialize.md)

## 1. 定位与设计

`struct` 采用“**原生格式解析/打包 + 脚本异常与对象包装**”：

- **`_struct` 原生内核**：
  - `calcsize(format)`：计算格式字节大小；
  - `pack(format, *values)`：按格式打包返回 `bytes`；
  - `unpack(format, buffer)`：解包完整 buffer（长度必须精确匹配）；
  - `unpack_from(format, buffer, offset=0)`：从偏移解包（不要求消耗整个 buffer）；
  - 支持格式字符：`x c b B ? h H i I l L q Q n N e f d s p P`（`x` 填充、`c` 单字节、`?` bool、`s` 定长 bytes、`p` Pascal 字符串、`P` 指针、`n/N` `ssize_t/size_t`、`e` 半精度浮点）；
  - 重复计数（如 `4i`、`2f`）、字节序/对齐前缀 `@ = < > !`；native 对齐与尺寸按 64 位平台（Windows `l=4`，LP64 `l=8`）；`n/N/P` 仅 native 模式；
  - 输入只接受 `bytes`/`bytearray`（不接任意 buffer/`memoryview`）；格式错误/参数不足/长度不匹配抛 `ValueError`（前端转 `struct.error`）。
- **`struct` 脚本前端**：
  - `error(Exception)`；将原生 `ValueError` 包装为 `error`；
  - `calcsize/pack/unpack/unpack_from` 包装；
  - `Struct(format)` 类：`format/size`，方法 `pack/unpack/pack_into/unpack_from/iter_unpack`；
  - `pack_into(buffer, offset, *values)`：要求 `bytearray` 可写缓冲，检查范围后写入；
  - `iter_unpack(buffer)`：按元素大小循环解包，buffer 长度须为元素大小整数倍；
  - 导出 `__all__`（`calcsize/pack/pack_into/unpack/unpack_from/iter_unpack/Struct/error`），但模块级 `pack_into`/`iter_unpack` 是否导出以实际为准（`Struct` 方法完整提供）。

## 2. 接口

| 接口 | 说明 |
|---|---|
| `struct.calcsize(fmt)` | 格式大小 |
| `struct.pack(fmt, *values)` | 打包为 `bytes` |
| `struct.unpack(fmt, buffer)` | 解包完整 buffer，返回元组 |
| `struct.unpack_from(fmt, buffer, offset=0)` | 从偏移解包 |
| `struct.Struct(fmt)` | 预解析格式对象（`format`/`size`/`pack`/`unpack`/`pack_into`/`unpack_from`/`iter_unpack`） |
| `struct.error` | 异常类 |

## 3. 使用示例

```python
import struct

b = struct.pack('<IH', 258, 7)
print(b, struct.unpack('<IH', b))
print(struct.calcsize('<IH'))

print(struct.pack('>h', -2))
print(struct.unpack('>h', struct.pack('>h', -2)))

f = struct.pack('2f', 1.5, 2.5)
print(struct.unpack('2f', f))

print(struct.unpack('2s', b'ab'))
print(struct.unpack('4s', b'abcd'))

s = struct.Struct('<i')
buf = bytearray(4)
s.pack_into(buf, 0, 123)
print(s.unpack_from(buf, 0))

print(list(struct.Struct('<H').iter_unpack(b'\x01\x00\x02\x00')))

try:
    struct.unpack('<H', b'\x01')
except struct.error:
    print('size mismatch')
```

预期输出：

```
b'\x02\x01\x00\x00\x07\x00' (258, 7)
6
b'\xff\xfe'
(-2,)
(1.5, 2.5)
(b'ab',)
(b'abcd',)
(123,)
[(1,), (2,)]
size mismatch
```

## 4. 限制与注意事项

- **buffer 类型**：只接受 `bytes`/`bytearray`；`memoryview` 需先转 `bytes`/`bytearray`；`pack_into` 只接受 `bytearray`。
- **native 宽度**：`@`/`=` 等 native 模式下 `l/L` 按平台 `sizeof(long)`（Windows 4、LP64 8）；跨平台协议请显式使用 `<`/`>`/`!` 与固定宽度类型（`i/I/q/Q`）。
- **`n/N/P`**：仅 native 模式；跨平台数据不要使用。
- **`s`/`p`**：`s` 定长字节串（不足补零、超出截断）；`p` Pascal 串首字节为长度（最多 255）；空/超长行为按 CPython。
- **错误类型**：原生抛 `ValueError`，前端转 `struct.error`；格式语法错误、参数个数/类型不匹配、buffer 长度不符均抛 `error`。
- **对齐**：`@` 使用 native 对齐（填充字节），`=` 标准大小无对齐，`< > !` 指定字节序且无对齐；计算偏移时用 `calcsize` 核对。
- **`iter_unpack`**：仅 `Struct` 方法；`size == 0` 或 buffer 长度非整数倍抛 `error`。
- **线程**：无全局状态；格式解析每次调用独立（`Struct` 对象可复用，但属于当前 VM，不可跨线程共享）。

## 5. 相关文档

- [array 模块](array.md)
- [binascii 模块](binascii.md)
- [serialize 模块](serialize.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

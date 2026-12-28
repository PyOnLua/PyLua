# zlib 模块设计与使用说明

> 模块名：`zlib`（公开原生模块，惰性注册）
> 源码：`src/runtime/zlib_mod.cpp`（miniz 3.1.2）
> 相关：`gzip`/`zipfile`（脚本层，基于 `zlib`）

## 1. 定位与设计

`zlib` 是 C++ 原生压缩模块，基于内置 **miniz 3.1.2**，提供一次性压缩/解压与校验和：

- **无流式对象**：不提供 `compressobj`/`decompressobj`；`compress`/`decompress` 一次性处理整个 `bytes-like` 输入并返回 `bytes`。
- **窗口位支持**：`wbits` 对齐 CPython 语义：
  - `9..15`：zlib 容器；
  - `-15..-9`：raw deflate（miniz 固定按 15 窗口处理，9..14 窗口流可用 15 解）；
  - `25..31`：gzip 容器（`compress` 支持 gzip 写出；`decompress` 支持 gzip 多成员并校验 CRC32/ISIZE）；
  - `41..47`：自动识别 zlib/gzip（仅 `decompress`；raw 不在自动集合）。
- **输出上限**：单次解压输出上限 `256 MiB`（`Z_OUT_MAX`），防解压炸弹；多成员 gzip 共享同一外层预算，避免峰值叠加到 2×。
- **校验和**：`crc32(data, value=0)` 与 `adler32(data, value=1)` 数值与 CPython 恒等；x86-64 GCC/Clang 下 CRC32 走 PCLMULQDQ 4 路折叠（`PYL_CRC32_PCLMUL`），其余走 slice-by-8。
- **错误**：`zlib.error` 继承 `Exception`，压缩/解压失败、非法 `wbits`、截断/损坏数据抛其实例。
- **GC**：解压循环不产生 GC 对象；返回结果一次性 `pyl_new_bytes` 分配；异常路径释放 `mz_stream` 与临时缓冲。
- `ZLIB_VERSION` 如实上报 `"3.1.2"`（miniz 版本，不是官方 zlib 版本串）。

## 2. 接口

| 接口 | 说明 |
|---|---|
| `compress(data, level=-1, wbits=15)` | 压缩 `bytes-like`；`level` 范围 `-1..9`；返回 `bytes` |
| `decompress(data, wbits=15)` | 解压；支持 zlib/raw/gzip/自动；返回 `bytes` |
| `crc32(data, value=0)` | IEEE CRC32；`value` 可传前一次结果做增量 |
| `adler32(data, value=1)` | Adler-32；`value` 可传前一次结果做增量 |
| `ZLIB_VERSION` | `"3.1.2"` |
| `error` | 异常类 |

`data` 接受 `bytes`/`bytearray`/`memoryview`（通过 `pyl_buffer_view`，C 连续视图；已释放视图抛 `ValueError`）。

## 3. 使用示例

```python
import zlib

raw = b'hello hello hello hello hello'
c = zlib.compress(raw, 6)
print(type(c).__name__, len(c) < len(raw))
print(zlib.decompress(c) == raw)

print(hex(zlib.crc32(b'123456789')))
print(hex(zlib.adler32(b'123456789')))

# gzip 容器（wbits=31）
gz = zlib.compress(raw, 6, 31)
print(gz[0:2] == b'\x1f\x8b', zlib.decompress(gz, 31) == raw)
print(zlib.decompress(gz, 47) == raw)  # 自动识别

# raw deflate（wbits=-15）
rw = zlib.compress(raw, 6, -15)
print(zlib.decompress(rw, -15) == raw)

try:
    zlib.decompress(b'not compressed')
except zlib.error as e:
    print('zlib error:', type(e).__name__)
```

预期输出（压缩长度随 miniz 版本固定，仅判断真假）：

```
bytes True
True
0xcbf43926
0x91e01de
True True
True
True
zlib error: error
```

## 4. 限制与注意事项

- **无流式 API**：不支持 `compressobj/decompressobj`、`flush`、字典、预设窗口等；大文件/流式协议请用脚本层 `gzip`/`zipfile` 或分块多次调用（注意每次独立压缩会产生独立帧）。
- **miniz 不是官方 zlib**：`ZLIB_VERSION` 报 `3.1.2`；压缩字节流在合法 zlib 语义内，但压缩率/具体字节不保证与官方 zlib 逐字节一致。
- **窗口限制**：`wbits` 9..14 压缩时 miniz 固定 15 窗口（输出仍可被标准 zlib 以更大窗口解压）；`decompress` 对 9..14 会归一为 15；raw 9..14 归一为 -15。
- **解压上限**：单次输出超过 256 MiB 抛 `zlib.error`；多成员 gzip 共享预算。需要更大输出请分块或使用外部流式库。
- **截断/损坏**：严格校验流结束与 gzip 尾部 CRC/ISIZE；截断数据抛 `zlib.error`。
- **`crc32`/`adler32` 返回值**：为非负 32 位整数（`int`），与 CPython 一致；`value` 只取低 32 位。
- **线程安全**：无每 VM 之外的可变状态；`crc32` 静态表只读初始化（C++11 线程安全静态初始化）。

## 5. 相关文档

- [标准库说明](../标准库说明.md)（`gzip`/`zipfile` 基于 `zlib`）
- [性能对比：simd 文档](../simd向量库性能优化使用说明与示例.md)（CRC32 硬件路径说明）
- [已知问题](../已知问题.md)

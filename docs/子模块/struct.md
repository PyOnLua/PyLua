# struct 模块（原生内核 `_struct` + 脚本前端 `struct`）使用说明及示例

> 原生内核：`_struct`，实现位于 `src/runtime/perf_kernels.cpp`，经 `rt_lazy_register_native_module` 惰性注册
> 脚本前端：`stdlib/struct.pyl`
> 接口基线：CPython 3.15.2 `struct` 常用接口子集；口径为**主要接口兼容**，偏差见 §6
> 回归用例：`tests/suite/520_struct.pyl`、`699_stdlib_p1_fixes.pyl`、`888_perf_kernels.pyl`、`896_lazy_native_imports.pyl`、`909_struct_cache_fastpath.pyl`
> 相关：[array](array.md)、[binascii](binascii.md)、[serialize](serialize_序列化.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)

---

## 1. 定位与设计

### 1.1 分层与组成

```text
业务代码: import struct
  ▼
stdlib/struct.pyl（脚本前端）
  ├─ error(Exception) / Struct 类
  ├─ calcsize / pack / unpack / unpack_from 包装（ValueError → struct.error）
  ├─ pack_into / iter_unpack（脚本实现，基于 Struct）
  └─ __all__ = calcsize, pack, pack_into, unpack, unpack_from,
                iter_unpack, Struct, error
        ▼
_struct（原生内核，惰性注册，perf_kernels.cpp）
  ├─ calcsize(format)
  ├─ pack(format, *values)
  ├─ unpack(format, buffer)
  ├─ unpack_from(format, buffer, offset=0)
  ├─ 格式解析缓存：线程局部 16 槽直接映射（按格式内容命中）
  └─ 格式解析/字节序/对齐/数值与 s/p/c/?/x/e/f/d 打包解包
```

- **两层分工**：`_struct` 负责格式解析、字节序/对齐、数值范围校验与 pack/unpack 热路径；`stdlib/struct.pyl` 负责 `error`、`Struct` 对象、`pack_into`、`iter_unpack` 和异常转换。脚本前端通过 `import _struct` 使用内核。
- **惰性注册**：`_struct` 与 `_bisect`、`_heapq` 同在 `rt_register_perf_kernels` 中注册，由 `rt_lazy_register_native_module` 在首次 `import struct` 时触发，不进入启动期 eager 注册表。
- **格式缓存**：`_struct` 的 `calcsize/pack/unpack/unpack_from` 均使用 `st_parse_cached`：
  - 缓存为 **thread_local** 的 16 槽直接映射表（`ST_FMT_CACHE_N = 16`），以格式字符串的哈希、长度和内容匹配；命中时复用已解析的 `StFmt`，避免重复解析和 `StItem` 数组分配；
  - 缓存条目只保存格式字符串、哈希与解析结果（偏移/大小/值个数），**不持有任何 GC/VM 指针**；
  - 被替换的旧解析对象进入 `g_st_retired` 延后释放，避免 pack/unpack 期间用户回调重入时仍持有旧指针；超过 64 项时丢弃最早 32 项；
  - 缓存是线程局部且按内容寻址，同一线程内多个 VM 共享同一格式解析结果；不同线程互不共享。
  - `Struct` 只保存 `format` 字符串与 `size`，其方法最终调用模块级包装函数，因此同样使用上述缓存；没有为每个 `Struct` 单独持久化解析对象。
- **状态与线程**：脚本层无可变全局状态；原生层除线程局部格式缓存外无共享状态。`Struct` 是普通脚本对象，可在同一 VM 内复用，但不能跨线程共享（本仓每线程独立 VM）。缓存命中只读解析结果，不涉及 GC 根。
- **部署形态**：无需外置 `.pil`；常规构建自带 `_struct` 原生内核与 `struct` 脚本模块。embed 裁剪时保留 `struct` 脚本及 `_struct` 内核即可。

### 1.2 能力边界

- **已支持**：`calcsize`、`pack`、`pack_into`、`unpack`、`unpack_from`、`iter_unpack`、`Struct`、`error`；格式字符 `x c b B ? h H i I l L q Q n N e f d s p P`；重复计数、空格/制表符、字节序/对齐前缀 `@ = < > !`；native 对齐、半精度 `e`、Pascal 字符串 `p`、定长字节串 `s`、`?` 真值、`x` 填充。
- **未实现/限制**：不接受 `memoryview` 或其他任意 buffer 协议（只接受 `bytes`/`bytearray`）；`n/N/P` 仅 native 模式；无 `struct.Struct.__repr__`/CPython 内部 `_clearcache` 等非公开接口；`p` 宽度超过 256 时长度字节按 uint8 截断（见 §6）。
- **与 `docs/已知问题.md` 旧条目的说明**：已知问题文件中 `struct` 条目写为“纯脚本/模块级函数每次解析格式（无格式缓存）”，这是旧描述；当前源码已是 `_struct` 原生内核 + `struct` 脚本前端，并带线程局部格式缓存（`909_struct_cache_fastpath.pyl` 覆盖）。本文以当前源码与实际行为为准。

---

## 2. 格式说明

### 2.1 格式前缀与字节序/对齐

格式字符串开头可选的字节序/对齐前缀：

| 前缀 | 字节序 | 尺寸 | 对齐 | 说明 |
|---|---|---|---|---|
| `@`（或缺省） | 本机字节序 | native | native 对齐 | 默认模式；`l/L` 按平台 `sizeof(long)`，`n/N/P` 允许 |
| `=` | 本机字节序 | standard | 无对齐 | 标准固定尺寸（`l/L` 为 4），`n/N/P` 不允许 |
| `<` | little-endian | standard | 无对齐 | 跨平台小端协议常用 |
| `>` | big-endian | standard | 无对齐 | 跨平台大端协议常用 |
| `!` | big-endian | standard | 无对齐 | 网络字节序（等价 `>`） |

- native 模式（`@`/缺省）下，每个标量项按自身单元大小做自然对齐（`st_align(off, unit)`）；`s/p/x` 按宽度直接前进、不额外对齐；末尾没有额外补齐到最大对齐的 padding。例如 `@ci` 为 8（`c` 在 0，`i` 对齐到 4，占 4..7），`@ic` 为 5。
- 非 native 模式（`=`/`<`/`>`/`!`）不做项间对齐，按 standard 尺寸连续排布。
- 格式中的空格和制表符会被跳过；其他非法字符抛 `struct.error('bad struct format')`（原生为 `ValueError`，前端包装）。
- 解析上限：格式总大小不超过 `0x3FFFFFFF`（约 1 GiB），项数不超过 `1<<20`（1,048,576）；超出抛 `struct.error`（`struct format size overflow`/`struct format too many items`）。

### 2.2 格式字符与尺寸

| 字符 | 含义 | 尺寸（字节） | 备注 |
|---|---|---|---|
| `x` | 填充字节 | 1（可带计数） | 不消耗/不产出值；pack 写 0，unpack 跳过 |
| `c` | 单字节字符 | 1 | pack 收长度 1 的 `bytes`/`bytearray`；unpack 返回长度 1 的 `bytes` |
| `b`/`B` | signed/unsigned char | 1 | 整数范围检查 |
| `?` | bool | 1 | pack 取真值（支持 `__bool__`）；unpack 非 0 为 `True` |
| `h`/`H` | signed/unsigned short | 2 | |
| `i`/`I` | signed/unsigned int | 4 | |
| `l`/`L` | signed/unsigned long | native：Windows 4、LP64 8；standard：4 | `@` 与 `=` 不同 |
| `q`/`Q` | signed/unsigned long long | 8 | `Q` 大于 `INT64_MAX` 时 unpack 仍返回正确整数（内部 BigInt 表示） |
| `n`/`N` | `ssize_t`/`size_t` | 8（64 位平台） | 仅 native 模式；`=`/`<`/`>`/`!` 下解析报错 |
| `P` | 指针（无符号） | 8（64 位平台） | 仅 native 模式 |
| `e` | IEEE 754 半精度 float | 2 | 手写 IEEE 转换；支持 NaN/inf/次正规数；溢出抛 `OverflowError` |
| `f` | 单精度 float | 4 | 有限数转 float 溢出为 inf 时抛 `OverflowError` |
| `d` | 双精度 float | 8 | |
| `s` | 定长字节串 | N（默认 1） | pack 不足补 0、超出截断；unpack 返回 N 字节（含尾部 NUL） |
| `p` | Pascal 字节串 | N（默认 1） | 首字节长度，最多 N-1 字节数据；N=1 只能存空串；`0p` 特殊见下 |

- 计数写在字符前：`4i`、`2f`、`16s`、`3x` 等；计数为 0 允许（如 `0p`/`0s`/`0i`）。`s`/`p`/`x` 的计数是**总宽度**，标量字符的计数是重复次数。
- `0p`/`0s` 的宽度为 0：`pack('>0p', b'') == b''`，`unpack('>0p', b'') == (b'',)`（`699_stdlib_p1_fixes.pyl` 覆盖）；`0s` 类似，仍要求传入一个值。
- `s`/`p` 仅接受 `bytes`/`bytearray`（不接受 `str`、`memoryview`）；`c` 仅接受长度 1 的 `bytes`/`bytearray`。
- `p` 的宽度 N 有效数据上限为 `N-1` 且首字节只有 8 位：**当 N > 256 且输入长度 > 255 时，首字节按 `(uint8_t)` 截断**（当前实现未额外夹到 255）；建议 `p` 宽度不超过 256（见 §6）。
- `e` 打包超过半精度最大有限值（约 65504）抛 `OverflowError('float too large to pack with e format')`；`f` 打包有限 double 但转 float 后溢出为 inf 抛 `OverflowError('float too large to pack with f format')`；NaN/±inf 正常编码。
- 整数打包接受普通整数及不超过 3 个 30 位 limb 的 BigInt（超限或超出目标位宽抛 `struct.error('argument out of range')`）；非整数抛 `struct.error('required argument is not an integer')`。
- 浮点打包要求实数（`int`/`float` 可转 double）；非实数抛 `TypeError('must be real number, not ...')`（不包装为 `struct.error`）。

---

## 3. 接口

### 3.1 模块级函数

| 接口 | 说明 |
|---|---|
| `calcsize(format)` | 解析格式并返回总字节数（`int`）；格式错误抛 `struct.error`；`format` 非 `str` 抛 `TypeError` |
| `pack(format, *values)` | 按格式打包，返回值个数必须等于格式值项数（`x` 不计）；返回 `bytes`；参数个数/范围/格式错误抛 `struct.error`；输出先整体清零，`x` 保持 0 |
| `unpack(format, buffer)` | 解包完整 buffer；buffer 必须恰好为 `calcsize(format)` 字节，否则抛 `struct.error`；返回 `tuple`；buffer 只接受 `bytes`/`bytearray`，否则 `TypeError` |
| `unpack_from(format, buffer, offset=0)` | 从 `offset` 开始解包 `calcsize(format)` 字节，不要求消耗整个 buffer；`offset` 为负或越界抛 `struct.error`，`offset` 非整数抛 `TypeError`；返回 `tuple` |
| `pack_into(format, buffer, offset, *values)` | 脚本实现：等价于 `Struct(format).pack_into(buffer, offset, *values)`；`buffer` 必须为可写 `bytearray`（否则 `TypeError`），范围越界抛 `struct.error`；返回 `None` |
| `iter_unpack(format, buffer)` | 脚本实现：等价于 `Struct(format).iter_unpack(buffer)`；按元素大小循环解包并返回生成器；buffer 类型/零元素大小/长度非整数倍在调用时即检查并抛错 |
| `error` | `class error(Exception)`；**直接继承 `Exception`，不是 `ValueError` 子类**；包装原生 `ValueError` |
| `Struct` | 预解析格式对象，见 §3.2 |

### 3.2 `Struct` 类

```python
s = struct.Struct(format)
```

| 成员 | 说明 |
|---|---|
| `s.format` | 构造时传入的格式字符串（原样保存） |
| `s.size` | 构造时 `calcsize(format)` 得到的字节数；构造即校验格式，非法格式抛 `struct.error` |
| `s.pack(*values)` | 等价于 `pack(self.format, *values)`，返回 `bytes` |
| `s.unpack(buffer)` | 等价于 `unpack(self.format, buffer)`，返回 `tuple` |
| `s.pack_into(buffer, offset, *values)` | `buffer` 必须是 `bytearray`；先 `pack` 再检查 `offset < 0` 或 `offset + len(data) > len(buffer)`，越界抛 `struct.error('pack_into requires a buffer of at least ... bytes')`；成功写入并返回 `None` |
| `s.unpack_from(buffer, offset=0)` | 等价于 `unpack_from(self.format, buffer, offset)` |
| `s.iter_unpack(buffer)` | `buffer` 必须是 `bytes`/`bytearray`（否则 `TypeError`）；`self.size == 0` 抛 `struct.error('cannot iter_unpack with zero size')`；`len(buffer) % self.size != 0` 抛 `struct.error('buffer size must be a multiple of element size')`；检查通过后返回生成器，逐元素产出 `tuple`；空 buffer 产出空序列 |

- `Struct` 是普通脚本类，无 `__slots__`；`format`/`size` 为实例属性，可被脚本读取；其 `pack/unpack` 等仍调用模块级函数，因此共享 `_struct` 的线程局部格式缓存。
- `iter_unpack` 的返回对象是生成器：类型/长度/零大小检查在调用 `iter_unpack()` 时同步执行，不推迟到首次迭代；迭代过程中若底层 `_struct.unpack_from` 抛 `ValueError`，包装为 `struct.error`。
- `Struct` 不提供 CPython 的 `__repr__` 等非必要细节；`pack_into` 对 `bytes`、`memoryview` 等非 `bytearray` 直接 `TypeError`。

### 3.3 异常转换边界

| 场景 | 最终异常 |
|---|---|
| 格式非法（如 `<z`、`=n`）、格式大小/项数溢出 | `struct.error`（原生 `ValueError` 包装） |
| pack 参数个数不符、整数越界、非整数、`s`/`p`/`c` 参数类型/长度不符 | `struct.error`（原生 `ValueError` 包装） |
| unpack buffer 长度不符、offset 为负/越界 | `struct.error`（原生 `ValueError` 包装） |
| `pack_into` 范围越界、`iter_unpack` 零大小/长度非整数倍 | `struct.error`（脚本抛） |
| 格式不是 `str`（如 `calcsize(1)`） | `TypeError`（原生 `EXC_TYPE`，前端未包装） |
| unpack/pack_into/iter_unpack buffer 不是 `bytes`/`bytearray`（含 `memoryview`） | `TypeError` |
| `unpack_from` 的 offset 不是整数 | `TypeError` |
| `pack` 浮点参数不是实数 | `TypeError('must be real number, ...')` |
| `f`/`e` 浮点溢出 | `OverflowError`（原生 `EXC_OVERFLOW`，前端未包装） |

- 脚本前端只捕获 `ValueError` 并转为 `struct.error`；`TypeError` 与 `OverflowError` 原样传播。使用 `except struct.error` 时不要假设能捕获所有参数错误。
- `struct.error` 的消息直接取自原生异常文本；例如 `unpack requires a buffer of 4 bytes`、`pack expected 2 items for packing (got 1)`、`argument out of range`。

---

## 4. 示例

### 4.1 打包、解包与格式计算

```python
import struct

b = struct.pack('<IH', 258, 7)
print(b, struct.unpack('<IH', b))
print(struct.calcsize('<IH'), struct.calcsize('@ci'))
print(struct.pack('>h', -2), struct.unpack('>h', struct.pack('>h', -2)))
print(struct.pack('<2f', 1.5, 2.5),
      struct.unpack('<2f', struct.pack('<2f', 1.5, 2.5)))
print(struct.pack('<4s', b'ab').hex(), struct.unpack('<4s', b'ab\x00\x00'))
print(struct.pack('<5p', b'abc').hex(),
      struct.unpack('<5p', struct.pack('<5p', b'abc')))
print(struct.pack('<p', b'abc').hex(), struct.unpack('<p', b'\x00'))
print(struct.pack('<2x?', True).hex(),
      struct.unpack('<2x?', b'\x00\x00\x01'))
print(struct.pack('<Q', 2**64 - 1).hex(),
      struct.unpack('<Q', struct.pack('<Q', 2**64 - 1))[0])
```

实测输出：

```text
b'\x02\x01\x00\x00\x07\x00' (258, 7)
6 8
b'\xff\xfe' (-2,)
b'\x00\x00\xc0?\x00\x00 @' (1.5, 2.5)
61620000 (b'ab\x00\x00',)
0361626300 (b'abc',)
00 (b'',)
000001 (True,)
ffffffffffffffff 18446744073709551615
```

- `<IH` 为 little-endian、standard 尺寸、无对齐；`@ci` 为 native 对齐：`c` 在 0，`i` 对齐到 4，共 8 字节。
- `s` 定长不足补 0；`p` 首字节为长度，`<p` 宽度 1 只能存空串（输出 `00`），`<5p` 可存 3 字节 `abc` 并补 0。
- `?` 的 `True` 编码为 `01`；`x` 占位写 0；`<Q` 的 `2**64-1` 解包为正确大整数。

### 4.2 `Struct`、`pack_into` 与 `iter_unpack`

```python
import struct

s = struct.Struct('<i')
buf = bytearray(4)
print(s.format, s.size)
print(s.pack(123).hex(), s.unpack(s.pack(123)))
print(s.pack_into(buf, 0, 123), buf.hex(), s.unpack_from(buf, 0))
print(list(struct.Struct('<H').iter_unpack(b'\x01\x00\x02\x00')))
print(list(struct.iter_unpack('<H', b'')))
```

实测输出：

```text
<i 4
7b000000 (123,)
None 7b000000 (123,)
[(1,), (2,)]
[]
```

- `Struct('<i').pack_into` 写入 `bytearray` 并返回 `None`；`unpack_from` 从偏移读回；`iter_unpack` 按元素大小 `2` 连续解包，空 buffer 返回空序列。
- 模块级 `struct.pack_into` 与 `struct.iter_unpack` 均存在，分别等价于临时 `Struct(format)` 的对应方法。

### 4.3 错误类型区分

```python
import struct

for name, fn in (
    ('pack-short-args', lambda: struct.pack('<2i', 1)),
    ('pack-range', lambda: struct.pack('<b', 300)),
    ('pack-float-overflow', lambda: struct.pack('<f', 1e300)),
    ('pack-float-str', lambda: struct.pack('<f', 'x')),
    ('unpack-memview', lambda: struct.unpack('<i', memoryview(b'1234'))),
    ('unpack-offset-neg', lambda: struct.unpack_from('<i', b'1234', -1)),
    ('calc-non-str', lambda: struct.calcsize(1)),
    ('pack-into-bytes', lambda: struct.pack_into('<i', b'1234', 0, 1)),
    ('iter-odd', lambda: struct.iter_unpack('<H', b'abc')),
    ('iter-zero', lambda: struct.iter_unpack('', b'')),
):
    try:
        fn()
    except Exception as e:
        print(name, type(e).__name__, isinstance(e, struct.error))
```

实测输出：

```text
pack-short-args error True
pack-range error True
pack-float-overflow OverflowError False
pack-float-str TypeError False
unpack-memview TypeError False
unpack-offset-neg error True
calc-non-str TypeError False
pack-into-bytes TypeError False
iter-odd error True
iter-zero error True
```

- 参数个数、整数范围、buffer 长度、offset 越界、iter_unpack 长度问题均转为 `struct.error`；非 `str` 格式、非 bytes/bytearray buffer、浮点参数类型错误为 `TypeError`；`f`/`e` 溢出为 `OverflowError`。
- `struct.error` 的类名显示为 `error`，直接继承 `Exception`（不是 `ValueError`）。

### 4.4 常见错误对照

| 调用 | 异常 | 关键信息 |
|---|---|---|
| `struct.calcsize('<z')` | `struct.error` | `bad struct format` |
| `struct.calcsize('=n')` | `struct.error` | `bad struct format`（`n/N/P` 仅 native） |
| `struct.pack('<2i', 1)` | `struct.error` | `pack expected 2 items for packing (got 1)` |
| `struct.pack('<b', 300)` | `struct.error` | `argument out of range` |
| `struct.pack('<i', '1')` | `struct.error` | `required argument is not an integer` |
| `struct.pack('<s', 'a')` | `struct.error` | `argument for 's' must be a bytes-like object` |
| `struct.pack('<c', b'ab')` | `struct.error` | `char format requires a bytes object of length 1` |
| `struct.unpack('<i', b'abc')` | `struct.error` | `unpack requires a buffer of 4 bytes` |
| `struct.unpack('<i', b'12345')` | `struct.error` | `unpack requires a buffer of 4 bytes`（完整解包不允许多余字节） |
| `struct.unpack_from('<i', b'1234', -1)` | `struct.error` | `offset must be non-negative` |
| `struct.unpack_from('<i', b'1234', 2)` | `struct.error` | `unpack requires a buffer of 4 bytes` |
| `struct.pack_into('<i', b'1234', 0, 1)` | `TypeError` | `pack_into requires a writable buffer` |
| `struct.pack_into('<i', bytearray(2), 0, 1)` | `struct.error` | `pack_into requires a buffer of at least 4 bytes` |
| `struct.iter_unpack('<H', b'abc')` | `struct.error` | `buffer size must be a multiple of element size` |
| `struct.iter_unpack('', b'')` | `struct.error` | `cannot iter_unpack with zero size` |
| `struct.pack('<f', 'x')` | `TypeError` | `must be real number, not 'str'` |
| `struct.pack('<f', 1e300)` | `OverflowError` | `float too large to pack with f format` |
| `struct.pack('<e', 70000)` | `OverflowError` | `float too large to pack with e format` |

---

## 5. 构建、部署与测试

- **无需外置 `.pil`**：`_struct` 是宿主内置原生内核（惰性注册），`struct` 是纯脚本前端；依赖仅 `_struct`。
- **embed 裁剪**：保留 `struct` 脚本模块及 `_struct` 原生内核即可；常规构建随宿主自带。
- **回归测试**：

```bat
build\pylua.exe tests\suite\520_struct.pyl
build\pylua.exe tests\suite\699_stdlib_p1_fixes.pyl
build\pylua.exe tests\suite\888_perf_kernels.pyl
build\pylua.exe tests\suite\896_lazy_native_imports.pyl
build\pylua.exe tests\suite\909_struct_cache_fastpath.pyl
```

  覆盖：native 对齐/尺寸、`@ = < > !`、整数/浮点/半精度 `e`、`s`/`p`/`c`/`?`/`x`、`pack_into`/`unpack_from`/`iter_unpack`、`f`/`e` 溢出、`unpack` 多余字节、`0p`、惰性原生导入、16 槽格式缓存替换与大格式快路径等。

---

## 6. 已知偏差与使用限制

1. **buffer 类型限制**：`unpack`/`unpack_from`/`iter_unpack` 只接受 `bytes`/`bytearray`；`memoryview`、`array` 等不接入，需先转换；`pack_into` 只接受可写 `bytearray`（`bytes`/`memoryview` 均 `TypeError`）。`pack` 的 `s`/`p`/`c` 也只接受 `bytes`/`bytearray`，不接受 `str`。
2. **native 平台尺寸**：`@`/缺省下 `l/L` 按 `sizeof(long)`（Windows 4，LP64 8）；`n/N/P` 仅 native 模式且 64 位平台为 8 字节；跨平台协议请显式使用 `<`/`>`/`!` 与固定宽度类型（`i/I/q/Q`）。`=` 使用 standard 尺寸（`l/L=4`）且无对齐。
3. **对齐细节**：`@` 只对每个标量项做自然对齐，`s/p/x` 不额外对齐，末尾不做整体对齐补齐；不要假设结构体总大小是最大成员对齐的倍数。使用 `calcsize` 核对偏移。
4. **`p` 宽度边界**：`p` 的首字节长度只有 8 位；当宽度 N > 256 且输入超过 255 字节时，当前实现把 `cp` 直接转成 `uint8_t`（截断），unpack 按截断后的长度读取。建议 `p` 宽度不超过 256；需要更长字节串请用 `s` 或自定义长度前缀。
5. **`0p`/`0s`/零大小**：`0p`/`0s` 宽度为 0，仍计入一个值项（pack 需传一个值，输出 0 字节；unpack 返回 `(b'',)`）；空格式/`0x`/`0i` 等 `size==0` 的 `Struct` 不能用于 `iter_unpack`（抛 `struct.error('cannot iter_unpack with zero size')`），但可用于 `pack`/`unpack`（空 buffer）。
6. **异常类型**：`struct.error` 只包装原生 `ValueError`（以及脚本 `pack_into`/`iter_unpack` 的校验错误）；`TypeError`（非 str 格式、非 bytes/bytearray buffer、offset 非整数、浮点参数非实数）和 `OverflowError`（`f`/`e` 溢出）不会转换为 `struct.error`，调用方需分别捕获。
7. **`struct.error` 继承**：`struct.error` 直接继承 `Exception`，不是 `ValueError` 子类；不要用 `except ValueError` 捕获 `struct.error`。
8. **浮点半精度 `e`**：为手写 IEEE 754 binary16 转换（含 NaN/±inf/次正规数/舍入），不是调用系统 `_Float16`；`e` 最大值约 65504，超出抛 `OverflowError`；`f` 有限 double 溢出为 inf 也抛 `OverflowError`；NaN/±inf 正常编码。
9. **整数范围与 BigInt**：整数打包按目标类型位宽严格校验；BigInt 输入最多 3 个 30 位 limb，超出或位宽不符抛 `struct.error('argument out of range')`；`Q`/`N`/`P` 等无符号 64 位解包超过 `INT64_MAX` 时内部用 BigInt 表示，脚本层仍表现为整数。
10. **`unpack` 与 `unpack_from` 长度语义**：`unpack` 要求 buffer 长度**精确等于** `calcsize(format)`（多字节也报错）；`unpack_from` 只要求 `offset >= 0` 且 `offset + size <= len(buffer)`，允许 buffer 有多余字节；offset 错误统一报 `unpack requires a buffer of N bytes`（N 为格式大小，不是剩余长度）。
11. **`iter_unpack`**：模块级函数与 `Struct.iter_unpack` 都可用；类型/零大小/非整数倍检查在调用时同步执行，之后返回生成器；空 buffer 合法且产出空序列；`Struct` 是脚本类，其 `format`/`size` 为普通属性。
12. **格式缓存**：线程局部 16 槽直接映射，按格式内容命中；缓存只保存解析结果、不持有 GC 指针；替换旧对象延后释放；`Struct` 不单独持久化解析结果，仍走该缓存。不同线程各有独立缓存，不会跨线程共享解析对象。
13. **并发**：`struct` 模块本身无共享可变状态；`Struct` 对象可在同一 VM 内复用；本仓每线程独立 VM，不能跨线程直接共享 `Struct` 或 buffer；原生格式缓存是线程局部的，线程间无锁竞争。

---

## 7. 相关文档

- [array 模块](array.md)
- [binascii 模块](binascii.md)
- [serialize 模块](serialize_序列化.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [子模块文档索引](README.md)

# ctypes 模块设计与使用说明

> 模块名：`ctypes`（脚本前端 `stdlib/ctypes.pyl`）+ `_ctypes.pil`（外置原生插件，基于 **libffi 3.4.8**）
> 源码：`stdlib/ctypes.pyl`、`src/ext/ctypes/ctypes_core.cpp`、`third_party/libffi/`（vendored 3.4.8，`MANIFEST.sha256` 锁定）
> 回归用例：`tests/suite/317_ctypes.pyl`、`478_ctypes_subclass_layout.pyl`、`628_ctypes_layout.pyl`、`778_audit_ctypes.pyl`、`793_audit_ctypes_valid.pyl`、`504_memview_array_and_ctypes_union.pyl`、`693_ctypes_nested_cb.pyl`、`378_ctypes_clo_drop.pyl`、`399_ctypes_none.pyl`、`500_ctypes_pathlib_zip_utf8.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)、[子模块索引](README.md)

---

## 1. 定位与设计

### 1.1 功能定位

`ctypes` 提供在 PyOnLua 脚本中调用 **C 动态库（DLL / `.so` / `.dylib`）** 的能力：

- 定义 C 标量类型（`c_int`、`c_double`、`c_char_p`、`c_wchar_p` 等）与定宽别名；
- 定义/实例化 C 结构体 `Structure`、联合体 `Union`、定长数组 `type * n`、指针 `POINTER(t)` / `pointer(obj)` / `byref(obj)` / `cast(obj, typ)`；
- 通过 `CDLL` 加载动态库、按符号名取函数指针，配置 `argtypes` / `restype` / `errcheck` 后调用；
- 使用 `CFUNCTYPE` 创建 C 回调函数指针（如 `qsort` 比较器）；
- 提供 `sizeof` / `alignmentof` / `addressof` / `string_at` / `wstring_at` / `memmove` / `memset` / `create_string_buffer` / `create_unicode_buffer` 等内存与缓冲工具。

**边界**：本模块是“C 动态库绑定”，不是 CPython C-API 兼容层——不能加载依赖 CPython 运行时符号的 `.pyd`/CPython C 扩展；只通过 libffi 调用普通 C ABI 函数。

### 1.2 分层架构

```text
业务代码: import ctypes
  ▼
stdlib/ctypes.pyl                   脚本形状层（全部对外 API）
  │  c_* 标量类族/别名、_Array（type * n）、_Pointer/POINTER/pointer/byref/cast、
  │  Structure/Union 懒布局 + 字段 property 注入 + 位域、
  │  CDLL/WinDLL/PyDLL + _FuncPtr（argtypes/restype/errcheck）、
  │  CFUNCTYPE 回调闭包、sizeof/alignmentof/addressof/string_at/wstring_at/
  │  memmove/memset/create_string_buffer/create_unicode_buffer
  ▼
build/Lib/_ctypes.pil               原生底座（C++ 胶水 + vendored libffi 3.4.8，ABI v12）
  │  src/ext/ctypes/ctypes_core.cpp
  │  libffi 类型构造（ffi_type/struct/array）、ffi_call、
  │  closure/trampoline（回调）、内存盒（make_buffer/make_bytes_box/make_wstr_box）、
  │  字段读写（getfield/setfield/getfields_many/setfields_many）、
  │  库加载/符号查找（load_library/find_symbol）、memmove/memset/read_cstr/read_wstr、
  │  long_size()/wchar_size()
  ▼
libffi 3.4.8（third_party/libffi/，剪枝集）+ 系统动态加载器
```

- **脚本层承载全部 API 形状**：类型对象、布局计算、参数转换/检查、指针语义、回调分发、错误类型都在 `ctypes.pyl`。
- **原生层只做底层原语**：libffi 类型/调用、闭包蹦床、C 堆内存盒、字段读写、库句柄/符号解析、内存读写。
- **GC 模型**：每个 ctypes 实例持有 `_box`（keepalive 锚，通常是一个原生内存盒）与 `_addr`（整数地址）；数据面在原生 C 内存中，脚本对象只持有地址与保活引用。指针/视图对象通过 `_box`/`_keep` 保证所指对象存活。
- **进程级注册表**：库句柄表、VM → 模块表在原生层加锁（`399_ctypes_none.pyl` 覆盖多 VM 并发 import/调用）；除此之外无进程级可变状态。
- **平台 ABI 宽度**：
  - `c_long`/`c_ulong` 按原生 `sizeof(long)` 分派：Windows（LLP64）4 字节，POSIX（LP64）8 字节；
  - `c_wchar`/`c_wchar_p` 按原生 `sizeof(wchar_t)`：Windows 2 字节（UTF-16 码元，非 BMP 用代理对），POSIX 4 字节（UTF-32）；
  - `c_size_t`/`c_ssize_t` 在当前 64 位目标上为 8 字节；指针宽度 8 字节；
  - 指针地址受 **48 位地址域**约束（见 §4）。
- **线程模型**：ctypes 对象属于创建它的 VM，**不可跨 `threads` VM 共享**；`CFUNCTYPE` 回调只在当前 VM 线程内同步触发，不支持外来线程回调（见 §4）。

---

## 2. 接口

### 2.1 标量类型

| 类型 | 宽度 | `value` 语义 |
|---|---|---|
| `c_bool` | 1 | 写入 `bool(v)` → 0/1；读出 `bool` |
| `c_byte` / `c_int8` | 1 | 有符号 8 位整数；按宽度截断（如 `c_int8(300).value == 44`） |
| `c_ubyte` / `c_uint8` | 1 | 无符号 8 位整数 |
| `c_char` | 1 | 写入 1 字节 `bytes`/`bytearray` 或 0–255 整数；读出 1 字节 `bytes` |
| `c_short` / `c_int16` | 2 | 有符号 16 位整数 |
| `c_ushort` / `c_uint16` | 2 | 无符号 16 位整数 |
| `c_int` / `c_int32` | 4 | 有符号 32 位整数 |
| `c_uint` / `c_uint32` | 4 | 无符号 32 位整数 |
| `c_long` / `c_ulong` | 4（Win）/ 8（POSIX） | 按平台 `long` 宽度 |
| `c_longlong` / `c_int64` | 8 | 有符号 64 位整数 |
| `c_ulonglong` / `c_uint64` | 8 | 无符号 64 位整数（支持 > `INT64_MAX`，`u64` 全域往返） |
| `c_size_t` | 8（64 位） | 无符号 64 位 |
| `c_ssize_t` | 8（64 位） | 有符号 64 位 |
| `c_float` | 4 | 单精度浮点（写入接受 `int`/`float`，返回 Python `float`） |
| `c_double` | 8 | 双精度浮点 |
| `c_void_p` | 8 | `None` ↔ NULL；`int` 地址；读出 `None`（0）或 `int` |
| `c_char_p` | 8 | `bytes`/`bytearray`（拷贝并保活）或 `None`/`int` 地址；读出 `bytes` 或 `None` |
| `c_wchar` | 2（Win）/ 4（POSIX） | 单个 `str` 字符或码元 `int`；读出 `str`（异常码元保守返回 `int`） |
| `c_wchar_p` | 8 | `str`（UTF-16/32 转码并保活）或 `None`/`int` 地址；读出 `str` 或 `None` |

- 所有标量类型可无参构造（值为 0 / `b'\x00'` / `None`）或传初始值：`c_int()`、`c_int(5)`、`c_double(1.5)`、`c_void_p(None)`。
- 标量校验（`793_audit_ctypes_valid.pyl`）：
  - 整数类型只接受 `int`/`bool`（`c_int(True).value == 1`），`float`/`str`/`None` 抛 `TypeError`；
  - `c_float`/`c_double` 只接受 `int`/`float`，`str`/`None` 抛 `TypeError`；
  - `c_char` 只接受 1 字节 `bytes`/`bytearray` 或 0–255 整数（`b'ab'`、`'a'`、`None` 抛 `TypeError`）；
  - `c_wchar` 只接受单字符 `str` 或整数，`None` 抛 `TypeError`；
  - 整数赋值按类型宽度截断（`c_uint(-1).value == 4294967295`、`c_ubyte(256).value == 0`、`c_int8(300).value == 44`），不是溢出报错。
- 模块常量：`DEFAULT_MODE=0`、`RTLD_GLOBAL=0x100`、`RTLD_LOCAL=0`、`FUNCFLAG_CDECL=0`、`FUNCFLAG_STDCALL=0`（保留兼容）。
- 异常：`ctypes.ArgumentError(Exception)`；原生层参数编组错误/直接调用插件时的参数错误会升级为该异常（脚本层前置检查通常先抛 `TypeError`）。

### 2.2 `Structure` 与 `Union`

```python
class S16(ctypes.Structure):
    _fields_ = [("a", ctypes.c_int), ("b", ctypes.c_int64)]

s = S16(7, 100)
s2 = S16(a=7, b=100)
print(ctypes.sizeof(S16), ctypes.alignmentof(S16))
```

- `_fields_` 为字段列表：`(name, type)` 或位域 `(name, integer_type, bitwidth)`。
- **懒布局**：首次实例化、`sizeof()`、`alignmentof()`、作为字段/参数/返回值引用时才计算布局并注入字段 property；**类级字段描述符在首次布局前不可访问**（`S16.a` 可能 `AttributeError`，实例化后可用）。
- **字段类型**：标量类型、`POINTER(t)`、`c_char_p`/`c_wchar_p`、其他 `Structure`/`Union`、数组类型（`type * n`）；自然对齐（**不支持 `_pack_`**）。
- **初始化**：
  - 位置实参按 `_fields_` 展开顺序（含基类字段）初始化；过多实参抛 `TypeError`；
  - 关键字实参按字段名初始化；未知字段或与位置实参重复抛 `TypeError`；
  - 未给字段零初始化（C 内存由原生层清零）。
- **继承**：
  - 子类 `_fields_` **只列新增字段**（追加语义）；不要重新声明基类字段（会被当成重复追加）；
  - 布局沿 `__mro__` 先算基类再追加子类字段（子类先于基类被 `sizeof` 也正确）；
  - 子类成员排在基类补齐后的尺寸上（与 CPython 一致）；字段类型是未布局的子类时也会正确取自身布局。
- **位域**：
  - 语法 `("name", c_type, width)`；`c_type` 必须是整数标量类型（有/无符号 1/2/4/8 字节）；浮点/指针等抛 `TypeError`；
  - `width` 必须是整数且 `1 <= width <= 类型位数`；`0` 或超宽抛 `ValueError`；`bool` 宽度抛 `TypeError`；
  - 有符号位域按位宽补符号（如 `c_int` 24 位存 `-1000` 读出 `-1000`），无符号按位宽取无符号值；多字段紧凑打包进底层存储单元。
- **`Union`**：
  - 所有成员重叠在偏移 0；大小按最大成员对齐后的尺寸；
  - 子类 `_fields_` 追加成员（含基类成员，全部重叠）；
  - 初始化：最多一个位置实参（落在首成员，基类成员在前）或关键字实参；**多个位置实参抛 `TypeError("too many initializers ...")`**（CPython 接受多位置实参，这是已知偏差）；
  - 空 `Union`（无 `_fields_`）`sizeof == 0`。
- `Structure`/`Union` 可作为函数 `argtypes`/`restype` 按值传递（libffi 按值编组），也可通过 `POINTER(T)`/`pointer()` 按引用传递。
- 布局示例（`317_ctypes.pyl` / `478_ctypes_subclass_layout.pyl`）：
  - `S1/S2/S4/S8/S8b/S16/S16b/S32` 的 `sizeof` 分别为 `1 2 4 8 8 16 16 32`；
  - `BITS = [("a", c_uint, 3), ("b", c_uint, 5), ("c", c_int, 24)]`：`sizeof == 4`，`BITS(3,17,-1000)` 读出 `3 17 -1000`（经 C 函数回传）；
  - 子类 `D(A)`/`E(D)` 的 `sizeof` 为 `24`/`32`；`NoNew(A)`（不声明新字段）为 `16`；嵌套 `NEST`/`Outer` 分别为 `40`/`40`；`U8`（union `uint64`/`double`）`sizeof == 8`。

### 2.3 数组类型 `type * n`

```python
IntArr = ctypes.c_int * 4          # 返回数组类型（同类同参数缓存复用同一类型对象）
a = IntArr(1, 2, 3, 4)
b = IntArr([5, 6, 7, 8])
print(len(a), ctypes.sizeof(a), list(a))
a[0] = 10
print(a[0], a[-1])
```

- `elem * n` 创建数组类型；同一 `(elem, n)` 返回同一类型对象（`(c_int * 3) is (c_int * 3)` 为 `True`）。
- `n` 必须 `>= 0` 且不超过 `1 << 20`；负数抛 `ValueError("Array length must be >= 0, ...")`；零长数组合法（`len == 0`、`sizeof == 0`、迭代为空，写入元素抛 `IndexError`）。
- 初始化：
  - 无参：零初始化；
  - 多个位置参数或单个 list/tuple：逐元素转换写入；元素过多抛 `IndexError`；
  - 单个 `bytes`/`bytearray`：按原始字节写入缓冲（不超过数组字节大小，否则 `ValueError("bytes too long")`）；
  - 单个 `int`/`float`：写入首元素。
- 索引/切片：整数索引支持负索引；越界抛 `IndexError`；迭代返回转换后的元素值。
- 数组字段赋值：可赋同类型数组、同长度 list/tuple（逐元素转换）；长度不符 `ValueError`；**`c_char` 数组字段不能直接赋 `bytes`**（会抛 `TypeError`；需逐元素赋值或在构造数组时传 `bytes`）。
- 数组作为函数实参时会 decay 为指向首元素的指针（CPython 同型）；也可显式 `pointer(arr)` / `byref(arr)` / `cast`。

### 2.4 指针、`byref` 与 `cast`

```python
x = c_int(7)
p = pointer(x)                 # POINTER(c_int) 实例，指向 x
print(p.contents.value)        # 7
print(p[0])                    # 7
p.contents.value = 9
print(x.value)                 # 9

q = POINTER(c_int)()           # NULL 指针
print(bool(q), q.value)        # False None
try:
    q.contents
except ValueError:
    print('NULL access rejected')
```

- `POINTER(t)`：创建/缓存指针类型（`POINTER(c_int) is POINTER(c_int)`）；`.value` 为整数地址或 `None`（NULL）；`.contents` 返回指向对象的视图（NULL 时 `ValueError("NULL pointer access")`）；`p[i]` / `p[i] = v` 按元素类型解引用；`bool(p)` 表示非 NULL。
- `pointer(obj)`：为 ctypes 实例创建指针（保留 keepalive）；`byref(obj)`：轻量引用（用于 `argtypes` 指针参数/输出参数，不提供 `.contents` 属性）；`cast(obj, typ)`：在指针/地址/数组/结构之间转换视图（目标必须是 ctypes 类型；源必须是 pointer-like；结构/数组视图共享底层地址并保活源对象）。
- 指针赋值：`p.value = None`（NULL）、`int` 地址、`_CData` 实例（指向其地址并保活）、`byref`/`POINTER` 实例。
- 结构体/联合体的 `POINTER(T)` 字段读出为指针视图对象（`LP_T`），`c_void_p` 字段读出 `None`/`int`，`c_char_p` 字段读出 `bytes`/`None`，`c_wchar_p` 字段读出 `str`/`None`；向 `c_char_p`/`c_wchar_p` 字段赋 `bytes`/`str` 时会复制到保活盒，字段存活期间有效。
- 函数参数中指针语义归一：`byref` → 目标地址；`CFUNCTYPE` 实例 → 蹦床代码地址；`POINTER` 实例 → 存址；数组/结构 → 首地址 decay；`c_char_p`/`c_wchar_p`/`c_void_p` 实例 → 其存储的指针值；`None`/`int` 按地址/NULL 传递。
- 指针/原始地址生命周期由调用方保证；模块用 `_box`/`_keep` 尽力保活被引用对象，但 `cast`/裸 `int` 地址不会自动管理外部 C 内存。
- **回调中的指针实参**：`CFUNCTYPE` 回调收到指针参数时传 **整数地址**（`None`/int，不自动包成指针实例）；需要用 `_ctypes.getfield(addr, 0, kind)` 或 `cast` 读取目标。回调返回 `c_char_p`/`c_wchar_p` 仅支持 `None`/`int`（需调用方自持缓冲，见 §4）。

### 2.5 `CDLL` 与函数指针

```python
lib = ctypes.CDLL("build/Lib/ctypes_demo.dll")   # 实际项目传目标库路径/库名
f = lib.add_i32                                   # 也可 lib['add_i32']
f.argtypes = [ctypes.c_int, ctypes.c_int]
f.restype = ctypes.c_int
print(f(-5, 12))                                  # 7
```

- `CDLL(name)`：加载动态库（路径或库名），惰性按属性/下标查符号并缓存 `_FuncPtr`；未知符号抛异常；`WinDLL`、`PyDLL` 为兼容类（x64 调用约定扁平化，行为同 `CDLL`）。
- `_FuncPtr` 属性：
  - `argtypes`：固定参数类型序列（可赋 list/tuple/None）；设置后调用时按声明类型转换/检查；
  - `restype`：返回类型（默认 `c_int`；可设为 `None` 表示 `void`、标量、结构体、指针等）；
  - `errcheck`：可选回调 `errcheck(result, func, args)`，在返回值转换后调用，可转换/检查结果或抛异常（`778_audit_ctypes.pyl`）。
- 调用规则：
  - 固定参数数量不足抛 `TypeError("this function takes at least N arguments ...")`；多余实参按变参自动编组；
  - 整数实参按声明整数类型宽度截断（`c_int8` 参数 `300` 截为 `44`，不抛错）；
  - 按值结构体/联合体实参必须是声明类型（布局 `taddr` 一致），否则抛 `TypeError`；`None` 等非实例抛 `TypeError`；
  - 指针参数接受 `None`/`int`/`POINTER`/`byref`/数组/结构/`bytes`/`str`（`bytes`/`str` 自动转指针指向临时拷贝）；
  - `c_char_p` 参数接受 `bytes`/`bytearray`/`str`（UTF-8）/`int`/`None`/指针；
  - `c_wchar_p` 参数接受 `str`/`int`/`None`/指针（插件侧 UTF-16/32 转码）；
  - 无 `argtypes` 的变参自动按实参类型编组：`None` → 指针 NULL；`bool` → `i32`；`int` → `i64`；`float` → `f64`；`bytes`/`bytearray` → `char*`；`str` → `wchar_t*`；ctypes 实例按其布局/标量类型；其他类型抛 `TypeError`；
  - 返回转换：`None` 返回 `None`；结构体返回视图实例（含保活盒）；`POINTER` 返回指针实例；`c_void_p` 的 0 转为 `None`；标量按 `_conv_out` 转换（如 `c_char` → 1 字节 `bytes`，`c_bool` → `bool`，`c_char_p` → `bytes`/`None`，`c_wchar_p` → `str`/`None`）。
- 错误类型：
  - 脚本层前置检查失败多为 `TypeError`（如按值结构体类型不匹配、参数数量不足、无法自动编组的类型）；
  - 原生 libffi 编组/调用参数错误抛 `ctypes.ArgumentError`（如声明为 `c_double` 却传字符串、直接调用插件入口传 `None` 结构体）；
  - `errcheck` 中抛出的异常原样传播。
- **未提供** `get_errno`/`set_errno`/`use_errno` 等 errno 接口；`CDLL` 只有加载/符号查找/调用功能（见 §4）。

### 2.6 `CFUNCTYPE` 回调

```python
CMP = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int, ctypes.c_int)
cb = CMP(lambda a, b: a * 10 + b)
tri = lib.call_tri
tri.argtypes = [ctypes.c_int, ctypes.c_int, CMP]
tri.restype = ctypes.c_int
print(tri(6, 7, cb))              # 201
```

- `CFUNCTYPE(restype, *argtypes)` 返回回调类型类；实例化 `CB(fn)` 生成 libffi 闭包/蹦床，实例 `_addr` 即函数指针地址，可直接作为 C 函数实参。
- `WINFUNCTYPE` 为 `CFUNCTYPE` 别名（x64 调用约定扁平化）。
- 回调在 **当前 VM 线程内同步触发**（由 C 函数在 `ffi_call` 中调用蹦床）；回调实参转换：
  - 标量 → `_conv_out`；
  - 结构体 → 视图实例（`[box, addr]`）；
  - 指针/`c_void_p` → `None`（0）或整数地址；
- 回调返回值转换：标量按声明类型；结构体必须是声明类型实例（布局不匹配抛 `TypeError`）；`c_wchar` 返回单字符 `str` 或整数码元；`c_char_p`/`c_wchar_p` 仅支持 `None`/`int`（不自动复制 Python `bytes`/`str` 到 C 内存，需调用方自持缓冲）。
- **回调内异常**：`CFUNCTYPE` 分发层捕获 `BaseException`，打印 traceback 到 `sys.stderr`，并按 0/NULL 返回，保证不穿过 C 帧（`317_ctypes.pyl` 的 `cb-exc: 0`）。
- **保活**：回调实例持有闭包盒与 `fn`（`_keep`）；闭包实例存活期间蹦床有效；支持嵌套 C 调用中的回调再调用其他 C 函数（`693_ctypes_nested_cb.pyl`）；`378_ctypes_clo_drop.pyl` 覆盖回调执行期间闭包被 GC 的防护。
- **不支持外来线程回调**：回调只能在创建它的 VM 线程由 `ffi_call` 同步触发；从其他 OS 线程/VM 调用该函数指针不受支持（见 §4）。

### 2.7 内存与缓冲工具

| 接口 | 说明 |
|---|---|
| `sizeof(t)` | 类型或实例的大小（字节）；`Structure`/`Union`/数组按布局；普通标量按宽度 |
| `alignmentof(t)` | 类型或实例的自然对齐（字节） |
| `addressof(inst)` | 返回 ctypes 实例的整数地址 |
| `string_at(addr, size=-1)` | 读取 C 字符串/字节：`size<0` 读到 NUL（不含 NUL）；否则读 `size` 字节；`addr` 可为指针/数组/结构/整数 |
| `wstring_at(addr, max=-1)` | 读取宽字符串（UTF-16/32，按 `c_wchar` 平台宽度）；`max<0` 读到 NUL；返回 `str` |
| `memmove(dst, src, n)` | 复制 `n` 字节；`dst`/`src` 为指针类对象或整数地址；返回 `dst` |
| `memset(dst, b, n)` | 用字节值 `b` 填充 `n` 字节；返回 `dst` |
| `create_string_buffer(init, size=None)` | 创建 `c_char` 数组缓冲；`bytes`/`bytearray` 形态默认 `len(init)+1`（含 NUL），超长抛 `ValueError`；`int` 形态以 `init` 为长度并忽略 `size`（`len`/`sizeof` 均为该长度）；零长度合法 |
| `create_unicode_buffer(init, size=None)` | 创建 `c_wchar` 数组缓冲；`str` 形态默认长度按码元数 +1（Windows UTF-16 代理对按 2 个码元），超长 `ValueError`；`int` 形态忽略 `size`；`None` 抛 `TypeError` |

- 缓冲区底层由原生内存盒分配并零初始化；`create_string_buffer(b'abc')` 长度为 4（`b'abc\x00'`），`create_string_buffer(5)` 长度为 5；`create_unicode_buffer('héllo', 32)` 长度为 32 个 `c_wchar`。
- `addressof` 对实例返回其数据地址；对指针/数组/结构视图同样返回视图指向地址；`string_at`/`wstring_at` 读取时不做边界检查，调用方需确保地址有效/长度正确。

---

## 3. 使用示例

以下示例输出对应 `tests/suite/317_ctypes.pyl` 等离线用例（`build/Lib/ctypes_demo.dll` 为构建产出的测试辅助库；实际项目替换为真实 C 动态库）。

### 3.1 调用 C 函数与 `argtypes`/`restype`/`errcheck`

```python
import ctypes

DEMO = ctypes.CDLL("build/Lib/ctypes_demo.dll")

f = DEMO.add_i32
f.argtypes = [ctypes.c_int, ctypes.c_int]
f.restype = ctypes.c_int
print(f(-5, 12))                      # 7

fd = DEMO.add_f64
fd.argtypes = [ctypes.c_double, ctypes.c_double]
fd.restype = ctypes.c_double
print(fd(1.25, 0.5))                  # 3.0

fu = DEMO.u64mask
fu.argtypes = [ctypes.c_uint64]
fu.restype = ctypes.c_uint64
print(fu(18446744073709551615))       # 1085102592571150095

# 整数按声明宽度截断
fc = DEMO.i8clamp
fc.argtypes = [ctypes.c_int8]
fc.restype = ctypes.c_int8
print(fc(127), fc(-128), fc(300))     # 127 -128 44

# errcheck：对返回值做后处理
f.errcheck = lambda res, func, args: res * 2
print(f(3, 4))                        # 14
```

Windows 下可直接调用系统 CRT（POSIX 下换成对应 libc 库名/路径）：

```python
import ctypes

msvcrt = ctypes.CDLL("msvcrt.dll")
strlen = msvcrt.strlen
strlen.argtypes = [ctypes.c_char_p]
strlen.restype = ctypes.c_size_t
print(strlen(b"hello ctypes"))        # 12

atoi = msvcrt.atoi
atoi.argtypes = [ctypes.c_char_p]
atoi.restype = ctypes.c_int
print(atoi(b"-4242"))                 # -4242

class DIV_T(ctypes.Structure):
    _fields_ = [("quot", ctypes.c_int), ("rem", ctypes.c_int)]

div = msvcrt.div
div.argtypes = [ctypes.c_int, ctypes.c_int]
div.restype = DIV_T
d = div(-17, 5)
print(d.quot, d.rem)                  # -3 -2
```

### 3.2 结构体、嵌套、位域与联合体

```python
import ctypes

class S16(ctypes.Structure):
    _fields_ = [("a", ctypes.c_int), ("b", ctypes.c_int64)]

print(ctypes.sizeof(S16), ctypes.alignmentof(S16))   # 16 8
print(ctypes.sizeof(ctypes.c_int), ctypes.sizeof(ctypes.c_int8))  # 4 1

class NEST(ctypes.Structure):
    _fields_ = [("inner", S16), ("tail", ctypes.c_int)]

class BITS(ctypes.Structure):
    _fields_ = [("a", ctypes.c_uint, 3), ("b", ctypes.c_uint, 5), ("c", ctypes.c_int, 24)]

print(ctypes.sizeof(NEST), ctypes.sizeof(BITS))      # 24 4

class U8(ctypes.Union):
    _fields_ = [("u", ctypes.c_uint64), ("d", ctypes.c_double)]

u = U8()
u.d = 21.5
print(ctypes.sizeof(U8), u.d)         # 8 21.5
```

通过 C 函数按值往返（`ctypes_demo.dll`）：

```python
class S16B(ctypes.Structure):
    _fields_ = [("a", ctypes.c_int), ("b", ctypes.c_int), ("c", ctypes.c_double)]

g = DEMO.s16b_echo
g.argtypes = [S16B]
g.restype = S16B
r = g(S16B(10, 20, 1.25))
print(r.a, r.b, r.c)                  # 12 17 1.75（C 端修改后返回）
```

- 结构体按值实参必须传声明的结构体类型实例（布局匹配），否则抛 `TypeError`（`628_ctypes_layout.pyl`）；`None` 等非实例抛 `TypeError`。
- 位域字段读写由 property 完成：`b.a = 5; b.b = 20`；非法位宽（0、超过类型位数）抛 `ValueError`，浮点类型位域抛 `TypeError`（`778_audit_ctypes.pyl`）。
- 子类 `_fields_` 只写新增字段：`class D(A): _fields_ = [("c", c_char)]`；`sizeof(D)` 含基类字段（`478_ctypes_subclass_layout.pyl`）。

### 3.3 数组、指针、`byref` 与 `cast`

```python
import ctypes

IntArr = ctypes.c_int * 6
ia = IntArr(1, 2, 3, 4, 5, 6)
print(len(ia), ctypes.sizeof(ia), list(ia))   # 6 24 [1, 2, 3, 4, 5, 6]

fold = DEMO.fold
CMP = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int, ctypes.c_int)
fold.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.c_int, CMP]
fold.restype = ctypes.c_int
print(fold(ctypes.pointer(ia), 6, CMP(lambda a, b: a + b)))   # 21

# byref + string_at / memmove
dst = ctypes.create_string_buffer(8)
mc = ctypes.CDLL("msvcrt.dll").memcpy
mc.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
mc.restype = ctypes.c_void_p
mc(ctypes.byref(dst), b"ctypes!", 8)
print(ctypes.string_at(ctypes.addressof(dst), 7))   # b'ctypes!'

# cast
x = ctypes.c_int(7)
p = ctypes.pointer(x)
vp = ctypes.cast(p, ctypes.c_void_p)
print(vp.value == ctypes.addressof(x))               # True
```

- `POINTER(c_int)` 类型缓存复用（`POINTER(c_int) is POINTER(c_int)`）；`pointer(x)` 保留 `x` 存活；`byref(x)` 传地址；`cast` 在指针/地址视图间转换。
- 指针字段读取示例：

```python
class Holder(ctypes.Structure):
    _fields_ = [("p", ctypes.POINTER(ctypes.c_int)),
                ("vp", ctypes.c_void_p),
                ("s", ctypes.c_char_p),
                ("ws", ctypes.c_wchar_p)]

x = ctypes.c_int(7)
h = Holder()
h.p = ctypes.pointer(x)
h.vp = None
h.s = b"hi"
h.ws = "世界"
print(type(h.p).__name__, h.p.contents.value)   # LP_c_int 7
print(h.vp, h.s, h.ws)                          # None b'hi' 世界
```

### 3.4 回调：`CFUNCTYPE`

```python
import ctypes

CMP = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int, ctypes.c_int)
tri = DEMO.call_tri
tri.argtypes = [ctypes.c_int, ctypes.c_int, CMP]
tri.restype = ctypes.c_int
print(tri(6, 7, CMP(lambda a, b: a * 10 + b)))    # 201

# 回调内异常：打印 traceback 到 stderr，返回 0（不穿透 C 帧）
def boom(a, b):
    raise ValueError("boom")

print(tri(1, 2, CMP(boom)))                        # 0

# qsort 比较器：指针实参为整数地址，需用底层 getfield 读取
import _ctypes as _ct
msvcrt = ctypes.CDLL("msvcrt.dll")
qs = msvcrt.qsort
qs.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t,
               ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)]
qs.restype = None

def asc(pa, pb):
    return _ct.getfield(pa, 0, 5) - _ct.getfield(pb, 0, 5)   # kind 5 = i32

arr = (ctypes.c_int * 5)(5, 2, 9, 1, 7)
qs(arr._addr, 5, 4, ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)(asc))
print([v for v in arr])                            # [1, 2, 5, 7, 9]
```

- 回调参数中的指针/`c_void_p` 以 `None` 或整数地址传入；用 `_ctypes.getfield(addr, offset, kind)` 或 `cast` 读取。`kind` 码：`VOID=0 I8=1 U8=2 I16=3 U16=4 I32=5 U32=6 I64=7 U64=8 F32=9 F64=10 PTR=11 CP=12 WCHAR=13 WCP=14`。
- 回调函数执行期间闭包实例必须存活（`CMP(...)` 作为实参时由调用帧保活；`378_ctypes_clo_drop.pyl` 验证闭包被 GC 防护）。
- 嵌套回调（回调中再调用其他 C 函数）支持不同签名（`693_ctypes_nested_cb.pyl`）。

### 3.5 字符串缓冲与宽字符

```python
import ctypes

b = ctypes.create_string_buffer(8)
print(len(b), ctypes.sizeof(b))                    # 8 8
ctypes.memset(b, 65, 3)
print(ctypes.string_at(ctypes.addressof(b), 4))    # b'AAA\x00'

b2 = ctypes.create_string_buffer(b"abc")
print(len(b2), list(b2))                           # 4 [b'a', b'b', b'c', b'\x00']（含结尾 NUL）

u = ctypes.create_unicode_buffer("héllo wörld", 32)
print(len(u), ctypes.sizeof(u) == 32 * ctypes.sizeof(ctypes.c_wchar))
# 32 True
print(ctypes.wstring_at(ctypes.addressof(u)))      # héllo wörld

cw = ctypes.c_wchar("Z")
print(cw.value)                                    # Z
cw.value = 97
print(cw.value)                                    # a

wp = ctypes.c_wchar_p("你好")
print(wp.value)                                    # 你好
wp.value = "世→界"
print(wp.value)                                    # 世→界
```

- `create_string_buffer(8)` 零初始化；`create_string_buffer(b'abc')` 默认长度 `len+1`（含 NUL）；`create_string_buffer(b'abcdef', 3)` 抛 `ValueError`；负长度抛 `ValueError`。
- `create_unicode_buffer(4, 9)` 长度为 4（int 形态忽略 `size`）；`create_unicode_buffer(None)` 抛 `TypeError`；Windows UTF-16 下非 BMP 字符占 2 个码元，`wstring_at` 按代理对解码往返（`317_ctypes.pyl` 的 `surrogate ok: True`）。
- `wstring_at` 返回 `str`，`string_at` 返回 `bytes`；`c_char_p`/`c_wchar_p` 赋值会复制并保活（字段/实例存活期间指针有效）。

---

## 4. 限制与注意事项

1. **不是 CPython C-API 兼容层**：只能通过 libffi 调用普通 C ABI 动态库，不能加载 CPython 扩展模块（`.pyd`）或依赖 CPython 运行时符号的库。
2. **外置插件依赖**：`ctypes` 依赖外置 `build/Lib/_ctypes.pil`（libffi 3.4.8 vendored）；`embed` 单文件构建不包含 `_ctypes.pil`，此时 `import ctypes` 失败（`embed-kit` 分发包会把 `_ctypes.pil` 放入 `stdlib/`，需随包携带）。
3. **缺少 API**：不提供 `from_buffer`、`from_buffer_copy`、`from_address`；不支持 `_pack_` 对齐打包（仅自然对齐）；无 `get_errno`/`set_errno`/`use_errno`；无 `cdll`/`windll`/`oledll` 等便捷加载器（用 `CDLL`/`WinDLL`/`PyDLL`）。
4. **`Structure` 懒布局**：首次实例化/`sizeof`/作为字段或参数引用前不计算布局，类级字段描述符在布局前不可访问；子类 `_fields_` 只列新增字段（重复声明基类字段会重复追加）；字段类型/布局按 `__mro__` 正确解析基类。
5. **`Union` 多位置实参偏差**：`Union(1, 2)` 抛 `TypeError("too many initializers ...")`（CPython 接受）；请用单个位置实参或关键字初始化。
6. **`c_char` 数组字段不能直接赋 `bytes`**：字段赋值仅支持同类型数组或同长度 list/tuple；`bytes` 可在构造数组类型实例时传入（`Arr(b'...')`）或逐元素赋值。
7. **位域限制**：仅整数标量类型可作为位域基类型；位宽必须为 `1..类型位数` 的整数（`0`/超宽 `ValueError`，浮点基类型 `TypeError`）；不支持 `_pack_`。
8. **外来线程回调不支持**：`CFUNCTYPE` 回调只能由当前 VM 线程的 `ffi_call` 同步触发；不能把回调函数指针交给会从其他 OS 线程调用的 C 库/线程。回调内异常打印 traceback 到 `stderr` 并返回 0/NULL。
9. **回调指针语义**：回调的指针/`c_void_p` 实参是 `None` 或整数地址（不自动包装为指针实例），需用 `_ctypes.getfield`/`cast` 访问；回调返回 `c_char_p`/`c_wchar_p` 仅支持 `None`/`int`，不自动把 Python `bytes`/`str` 复制到 C 内存，需调用方自持缓冲。
10. **指针地址域**：指针受 **48 位地址域**约束；不要传入超过 48 位的地址/整数，`cast`/裸整数地址不会管理外部内存生命周期，调用方需确保地址有效。
11. **错误类型**：脚本层类型/数量/按值结构体不匹配多为 `TypeError`；原生 libffi 参数编组错误为 `ctypes.ArgumentError`（直接调用插件入口或 `c_double` 传字符串等）；标量整数赋值按宽度截断（`c_int8(300).value == 44`）而非报错；`errcheck` 异常原样传播。
12. **无 errno 支持**：不提供 `get_errno`/`set_errno`，C 函数失败后需通过返回值/出参/`ctypes` 之外的错误码自行判断。
13. **线程/VM 模型**：ctypes 对象属于单个 VM，不可跨 `threads` VM 共享；库句柄/VM 模块表有原生锁保护多 VM 并发 import/调用，但对象本身的并发访问由调用方同步。
14. **平台与后端**：vendored libffi 剪枝集仅包含 x86_64 后端（`build.sh` 对非 x86_64 目标报错）；`c_long`/`c_wchar` 宽度按平台真值；Windows 上 `c_wchar` 为 UTF-16 码元，POSIX 为 UTF-32。

---

## 5. 构建与验证

### 5.1 构建

- 原生插件：`build/Lib/_ctypes.pil`（C++ 胶水 `src/ext/ctypes/ctypes_core.cpp` + vendored libffi 3.4.8 对象，ABI v12）；脚本前端：`stdlib/ctypes.pyl`。
- 修改 `src/ext/ctypes/`、`third_party/libffi/` 或 ABI 头后重建：

```bash
PIL=_ctypes ./build.sh release
```

- `build.sh` 编译前按 `third_party/libffi/MANIFEST.sha256` 校验；仅支持 x86_64 libffi 后端；ABI 升级时需 `PIL=all` 重建全部 `.pil`。
- 测试辅助库 `build/Lib/ctypes_demo.dll` 由构建产出，仅用于回归用例（`317`/`399`/`628`/`778`/`793` 等），不是模块运行依赖。

### 5.2 验证状态与命令

离线用例：

```text
317_ctypes.pyl                  标量/结构体全尺寸按值/嵌套/位域/union/u64/msvcrt 实调/
                                CFUNCTYPE 回调/qsort/变参/wchar 族
478_ctypes_subclass_layout.pyl  子类布局（先于基类布局、嵌套子类、union 子类、填充）
628_ctypes_layout.pyl           按值结构体实参/回调返回布局校验
778_audit_ctypes.pyl            类型缓存、c_void_p NULL、位域校验、errcheck
793_audit_ctypes_valid.pyl      标量/数组校验、零长数组、buffer 形态
504_memview_array_and_ctypes_union.pyl  memoryview(array) 与 Union 布局
693_ctypes_nested_cb.pyl        回调内嵌套 C 调用（cif 缓存）
378_ctypes_clo_drop.pyl         回调执行期闭包 GC 防护
399_ctypes_none.pyl             结构体 None 防护、两趟编组清理、多 VM 注册表锁
500_ctypes_pathlib_zip_utf8.pyl 结构体 char_p/wchar_p 字段、指针数组元素、闭包回收
```

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\317_ctypes.pyl
build\pylua.exe tests\suite\478_ctypes_subclass_layout.pyl
build\pylua.exe tests\suite\628_ctypes_layout.pyl
build\pylua.exe tests\suite\778_audit_ctypes.pyl
build\pylua.exe tests\suite\793_audit_ctypes_valid.pyl
build\pylua.exe tests\suite\504_memview_array_and_ctypes_union.pyl
build\pylua.exe tests\suite\693_ctypes_nested_cb.pyl
build\pylua.exe tests\suite\378_ctypes_clo_drop.pyl
build\pylua.exe tests\suite\399_ctypes_none.pyl
build\pylua.exe tests\suite\500_ctypes_pathlib_zip_utf8.pyl
```

- 本机 2026-12-28 已运行上述用例，均通过（`378`/`399` 等依赖 `msvcrt`/`ctypes_demo.dll` 的项在 Windows 环境通过）。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)（`ctypes`/`_ctypes.pil` 在标准库三层架构中的位置）
- [已知问题](../已知问题.md)（`ctypes` 条目：缺失 API、懒布局、回调/指针边界、embed）
- [嵌入指南](../嵌入指南.md)（`_ctypes.pil` 随包分发）
- [使用说明](../使用说明.md)（外置 `.pil` 插件与模块总览）
- [子模块索引](README.md)
- 源码：`stdlib/ctypes.pyl`、`src/ext/ctypes/ctypes_core.cpp`、`third_party/libffi/README.md`
- 用例：`tests/suite/317_ctypes.pyl`、`478_ctypes_subclass_layout.pyl`、`628_ctypes_layout.pyl`、`778_audit_ctypes.pyl`、`793_audit_ctypes_valid.pyl`、`504_memview_array_and_ctypes_union.pyl`、`693_ctypes_nested_cb.pyl`、`378_ctypes_clo_drop.pyl`、`399_ctypes_none.pyl`、`500_ctypes_pathlib_zip_utf8.pyl`

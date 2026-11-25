---
name: pyonlua-ctypes-round
description: ctypes 全量交付（2026-11-23）：外置 _ctypes.pil(libffi 3.4.8)+ctypes.pyl
  前端；ABI v2 三槽；suite 317/236 全绿；🔴八条硬坑（dlmalloc 死锁/rvalue 8B/cif 悬垂/u64
  负值/位域单元/类体作用域等）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e3844094-8292-4ffb-89da-080add2d2d2a
---

# ctypes 引入轮 —— ✅ 2026-11-23 全量交付勿重复

裁定：**外置 `_ctypes.pil` + `stdlib/ctypes.pyl` 脚本前端**；外来线程回调放弃（CFUNCTYPE 仅 VM 线程内）；libffi **3.4.8**（用户指定；third_party/libffi 里另有用户预存 3.8.1 MSVC zip 与空 window/ 目录——非构建输入勿动）。

## 交付清单

- **ABI v2**（表尾 3 槽 =33）：`raise_value`（抛脚本异常对象）/`new_int_u64`/`as_int_u64`（u64↔bigint 对偶）；`PYL_ABI_VERSION=2`，两处门放宽 **plugin ≤ host**。宿主件：`bi_from_u64`/`bi_as_u64`（bigint.cpp）、`dunder_arith` 补 **T_TYPE 分支**（`c_int*n` 类对象操作符）、`pyl_import_embedded`（import 七步落空后内嵌懒载回退）、embed `LAZY=["threads","ctypes"]`。
- **libffi 3.4.8 vendored**：third_party/libffi（README 记实证 + MANIFEST.sha256 门禁进 build.sh）；ffi.h/fficonfig.h = configure 生成头（mingw x86_64）。
- **`_ctypes.pil`**（src/ext/ctypes/ctypes_core.c）：load_library/find_symbol/make_buffer/make_struct（**libffi 布局复核防线**）/getfield/setfield/read·write_bytes/memset·memmove_addr/call_function（变参 ffi_prep_cif_var，win64 实测可用）/make_bytes_box/read_cstr/make_closure。
- **`stdlib/ctypes.pyl`**：c_* 全族+定宽别名/c_char_p/Structure·Union（懒布局+子类追加+位域）/数组（`t*n`）/POINTER·pointer·byref·cast/CDLL·WinDLL/_FuncPtr（默认 restype=c_int）/CFUNCTYPE（qsort/fold/异常零返回全通）/ArgumentError 回挂。
- **测试**：tests/ctypes_demo.c（全尺寸按值 1..32B/位域/union/嵌套/回调/变参）→ build/Lib/ctypes_demo.dll；**suite 317**；门禁：全清重建+check+suite 236 全绿+ext 门禁+embed 档裸目录懒载验证。
- **补丁（2026-11-24）**：`c_long` POSIX 分派闭合——插件加 `long_size()`（=本机 C `sizeof(long)` 真值，插件随平台编译即真），ctypes.pyl 据此选 K_I64（LP64=8）/K_I32（LLP64=4），替代原硬编码 4；317 加跨平台恒真断言；suite 236 复验全绿。
- **补丁（2026-11-24 二）**：**c_wchar 族补齐**——插件加 `wchar_size()` 真值 + 内嵌 UTF-8↔UTF-16/32 转码器（K_WCHAR=13/K_WCP=14 贯通 get/setfield、call_function 实参·返回、蹦床实参）；脚本侧 `c_wchar/c_wchar_p/wstring_at/create_unicode_buffer` + auto-arg str→wchar_p（CPython3 语义）+ `_to_raw_ret` 单字符 ord。🔴顺手修两潜伏 bug：**数组实例→char_p/wchar_p 实参缺 decay**（曾把数组前 8 字节当指针读）；**CFUNCTYPE 实例经 _ptr_semantics 被当标量指针解引用蹦床码**（修法：`_CallablePtr` 标记基类短路返回 `_addr`）。代理对（😀）往返、wcmix 混排布局、suite 236+check 复验全绿。
- **文档五件**：插件开发（v2 记录）/嵌入指南 §7（.pil 分发+门语义）/标准库说明（第四层"外置 .pil 层"+§3.0）/已知问题（ctypes 偏差表）/技术方案 D9（裁定补记）。

## 🔴 硬坑（复用必读）

1. **dlmalloc.c 禁独立编译**：USE_DL_PREFIX 宏在 closures.c 的 `#include "dlmalloc.c"` 前奏——独立 TU 导出无前缀 malloc/calloc → DLL 的 DllMain 绑到它 → `jmp calloc` 自递归 → **LoadLibrary 死锁**（EXE 不踩 DLL 必踩）。
2. **libffi rvalue ≥8B**：<8B 返回类型缓冲须 ≥`sizeof(ffi_arg)`——整数寄存器整写 8 字节越界踩相邻局部。
3. **cif.arg_types 生命周期**：闭包的 cif 长存 → at 数组必须入 CtClo 盒（栈数组 = 二次调用读垃圾崩）。
4. **as_int_u64 负值 ok=0**：回调有符号整数回写走 `as_int` 后位型转换（qsort compar 负值实证）。
5. **位域**：存储单元按**尺寸**共享（跨符号，C 语义）；组合值可超有符号域 → 存储 kind 取无符号变体，符号补齐在 getter 层（`(v>>b)&m` 后按宽补符号）。
6. **类体 = 硬作用域边界**：类体方法/默认参均**不闭包**外层函数局部——捕获走"工厂函数造 init + type() 组装"或嵌套函数默认参（本仓默认参绑定法教训的类体变体）。**列表推导也不闭包外层局部**——一律显式循环。
7. **布局缓存属主判据**：`_layout_` 存类属性（getattr 的 mro 语义兼任基类发现+缓存）——缓存命中必须 `lay["cls"] is cls`，否则继承的基类布局被误当自身（子类字段全丢）。类无 `__dict__`/`__bases__`。
8. **`_Array(value,_addr,_box)` ctor 位置实参映射坑**：多元素初始化 `(7,8,9)` 会灌进 `_addr` → 野指针崩——容器类 ctor 一律 `*args` 形态。
9. 习得：`new_float` 单参（无 vm）；`T_TYPE getattr` 走 mro（type_find_attr）；位域单元 kind=无符号；`_spec_of` 须先触发惰性布局（restype 引用即定形）；K_PTR 实参收 bytes/None（CPython void* bytes 自动转换）。

## 分发形态澄清（2026-11-24 答疑定谳，勿再误记"pil 不能进 plz"）

**`_ctypes.pil` 可以放 .plz**——`.pil-in-.plz` 是现行受支持通道（import 第⑦轮：`pyl_zip_locate` 定位 → `pyl_zip_extract` 解包到 PYLUAPLZCACHE（缺省 `%TEMP%/pylua_plz`）→ 按真实完整路径 LoadLibraryW/dlopen，加载器不挑扩展名）。"永为外置"仅指 **embed/`--plc-only` 单二进制形态**装不进二进制 .pil（内嵌表只收 .pyl/.plc）。分发矩阵三形态：`Lib/` 平放（缺省）/ embed-kit 随包 / `.plz` 归档内（自动解包装载）。两注意：①归档内**依赖 DLL 不参与 Windows 加载器解析**（_ctypes.pil 仅依赖 KERNEL32/msvcrt 无此问题；有旁侧依赖的目标库打进同 .plz 不会被自动解析）；②解包缓存目录须可写（移动端只读区须指 PYLUAPLZCACHE 到可写区）。

## 🔴 勘误（2026-11-24 对照 CPython 时发现，文档待改）

**`from_buffer` / `from_buffer_copy` / `from_address` 三件实际均未实现**（stdlib/ctypes.pyl 里根本没有这些函数），但 docs/已知问题.md ctypes 节写了"from_buffer 仅接 bytes（拷贝语义）；bytearray 走 from_buffer_copy 同型"——**记了未实现的行为**。下次触碰 ctypes/文档时须更正该行；from_buffer 共享形态落地时见下 memoryview 窄通道裁定。

## CPython 功能对照快照（2026-11-24 答疑定谳）

- **等价面（实测对拍）**：CDLL/WinDLL、argtypes/restype（缺省 c_int 同 CPython）、变参（win64）、c_* 全族+定宽别名、Structure/Union（追加/位置初始化/嵌套/位域含符号）、数组 decay、POINTER/byref/cast、struct 按值传参/返回全尺寸 1..32B、CFUNCTYPE 回调、u64 全域、工具函数族、bytes 自动转 void*/char*。
- **偏差面**：外来线程回调不支持；回调异常静默（CPython 打 traceback）；指针字段/回调指针实参=裸 int；`_fields_` 懒布局；**c_long 恒 4 字节（POSIX LP64=8 未适配）**；外置 .pil 分发。

**c_long"恒 4 字节"定谳（2026-11-24 答疑）**：kind 协议是定长原语集，v1 把 `c_long`/`c_ulong` 钉死映射 K_I32/K_U32（4B）。C 的 `long` 本身平台依赖（Win LLP64=4 / Linux·macOS x64 LP64=8），CPython 的 c_long 跟随宿主 sizeof(long)。当前 Windows 目标上钉死值**恰好正确零偏差**；POSIX 轮次才会显形——且因布局复核防线会当场抛 "layout mismatch"（**显性报错非静默错位**）。后补形态：按平台选 `c_long → K_I64`（LP64）/`K_I32`（LLP64），**最稳是插件侧报 `sizeof(long)` 真值**，勿脚本侧猜平台。
- **缺失面清单**：from_buffer/from_buffer_copy/from_address；`ctypes.util.find_library`；**`ctypes.wintypes`**（DWORD/HANDLE/RECT 常用别名族）；c_wchar 族/wstring_at；`_pack_`；`errcheck` 钩子；`_as_parameter_` 协议；`ctypes.resize`；`byref(obj, offset)`；`pythonapi` 对象；`RTLD_GLOBAL` 装载模式；memoryview 互操作。**日常 Win32 API 互操作的主要摩擦 = 缺 wintypes 别名与宽字符族**（wintypes 可纯脚本层廉价补）。

## 后续待办（未裁定勿自行实施）

c_wchar 族；`_pack_`；外来线程回调异步投递（channel 同款）；**from_buffer 共享形态（走窄通道，见下 memoryview 裁定——不再以全量 memoryview 为前置）**；指针字段/回调实包包指针实例（现为 int 地址，文档已记偏差）。

**c_wchar 族 v1 砍除理由（2026-11-24 答疑定谳，纯范围裁剪非架构阻碍）**：①`wchar_t` 尺寸平台二义（Win=2B UTF-16 码元 / POSIX=4B UTF-32）——kind 协议是定长原语集，c_wchar 使尺寸/数组步长/struct 布局随平台分叉，而布局复核防线刚钉死单一自然对齐规则；②str 内部恒 UTF-8，c_char_p 一步 bytes 直拷即可，c_wchar_p 需 str↔UTF-16/UTF-32 双向转换整层（restype/字段/数组四端面 + 非 BMP 代理对在两编码下语义不同）；③宿主侧路径转换（LoadLibraryW 的 UTF-8→UTF-16）已自带旁路大半需求。后补形态 = 加 K_WCHAR/K_WCHARP 两个 kind + 两端转换，自包含增量。

**Win32 互操作摩擦定谳（2026-11-24 答疑）：主摩擦 = wintypes（便利层）+ 宽字符族（硬摩擦）**
- **wintypes = 便利层摩擦（不阻塞）**：CPython 的 `ctypes.wintypes` 是**纯 Python 别名层**（BYTE/WORD/DWORD/HANDLE/HWND/RECT/MSG…），基本可直接移植成 `stdlib/wintypes.pyl`（约 1 小时级）；痛不在能力（DWORD=c_ulong 手写可），在抄 Win32 头文件写 struct 时多一层人工翻译 = 抄错源（结构体错一位按值传参全歪）。
- **宽字符族 = 硬摩擦**：Win32 带串 API 双入口（A=ANSI/char\*，W=wchar_t\*=UTF-16），内核 W-first、部分 API 仅 W（长路径/Unicode 文件名/COM 全 W）。无 c_wchar_p 只剩两条烂路：A 系+ANSI 编码（代码页绑架、非本地码页字符丢失）或手工 `encode("utf-16-le")+"\x00\x00"` 当 c_char_p（终止符/代理对/长度全裸细节），且 W 系**返回值**（GetWindowTextW 等）读回 UTF-16→str 通道同样缺失。
- **其它缺口为何不算主摩擦**：from_buffer/from_address 属共享内存高级形态日常低频；errcheck 低频；find_library 在 Windows 本就返回系统名（手写 "user32" 即可）。
- **后补排序建议（未裁定）**：先 `stdlib/wintypes.pyl`（近零成本消翻译层），再 c_wchar 族（打通 W 系正道）——两者一补 Win32 互操作与 CPython 常规用法基本对齐。

**memoryview 实施价值裁定（2026-11-24 呈报定谳：当下意义不大，全量暂缓）**：
- **收益侧**：唯一具体挂钩 = ctypes `from_buffer` 共享语义，但**不需要全量 memoryview**——更窄的「ByteArray 导出钉住」（exported 标志 + resize 抛 `BufferError`（CPython 同款契约）+ ctypes.from_buffer 直取数据地址，十几个引擎行）即可闭合。零拷贝解析/IO 主战场（大 blob 解析、recv_into/readinto）的**消费端不存在**（无 array/struct 模块、socket/io 无 `*_into` 族、无 numpy）；bytes 切片拷贝与 CPython bytes 行为一致。兼容面：用 memoryview 的第三方代码几乎总伴随 struct/array——孤立补 memoryview 搬不动那类代码。
- **成本侧**：新 TypeTag + mark/trav 全套（视图持导出对象引用）= trav_check/审计又一轮负担；ByteArray realloc 悬挂必须先有导出守卫（即窄机制本身）；cast 格式族/tolist/多维/release 面宽且多无消费端。
- **结论**：全量 memoryview **暂缓**——等 struct/array/`*_into` 等消费端成批出现时与 buffer 协议层一起设计；窄通道「ByteArray 导出钉住 + from_buffer 共享」**值得做**（用户发起则按此出方案）；cast/多维不立项。

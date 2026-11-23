# libffi 3.4.8（vendored，ctypes 底座）

ctypes 二进制接口底座（`_ctypes.pil` 插件链入）。剪枝入库，仅保留 x86_64 双 ABI
（Windows win64 + POSIX unix64）所需最小集。

## 来源与锁定

- 上游：libffi **3.4.8** 官方 release tarball
  `https://github.com/libffi/libffi/releases/download/v3.4.8/libffi-3.4.8.tar.gz`
- tarball SHA256：`bc9842a18898bfacb0ed1252c4febcc7e78fa139fd27fdc7a3e30d9d9356119b`
- 本目录文件完整性：`MANIFEST.sha256`（build.sh 构建期 `sha256sum -c` 强制校验）

## 目录构成

| 路径 | 说明 |
|---|---|
| `include/ffi.h`、`include/fficonfig.h` | **configure 生成头**（x86_64-w64-mingw32 本机跑 `../libffi-3.4.8/configure --disable-shared` 产物；非手写） |
| `include/ffi_common.h`、`ffi_cfi.h`、`tramp.h` | 上游原样 |
| `src/{prep_cif,types,closures,dlmalloc,tramp}.c` | 上游原样（closures.c 同目录 `#include "dlmalloc.c"`——两文件须并置） |
| `src/x86/{ffiw64.c, win64.S}` | Windows x64 编译集（ffi64.c 在 win 下**不编**——其引用的 FFI_UNIX64 仅存在于非 Windows 的 ffitarget.h 分支） |
| `src/x86/{ffi64.c, unix64.S}` | POSIX x86-64 追加编译集（win64/unix64 两 ABI 的选择由 ffitarget.h 按 `_WIN64` 自动分派） |
| `src/x86/{ffitarget.h, internal.h, internal64.h, asmnames.h}` | 上游原样（头依赖） |
| `LICENSE` | MIT |

## 零改动纪律

上游文件未做任何修改（与 yyjson/miniz 同纪律：钩子/适配一律在消费侧
`src/ext/ctypes/` 完成，禁直写本目录）。唯一例外是两个 configure 生成头——它们
本身就是 configure 的产物而非上游手写文件。

## 移植到其它工具链/平台

`ffi.h`/`fficonfig.h` 为 mingw x86_64 生成版。其它目标（如 MSVC、arm64）须重新
生成：解包上游 tarball → 目标机上 `configure` → 拷出 `include/ffi.h` +
`fficonfig.h` 覆盖本目录同名文件 → 更新 `MANIFEST.sha256`。桌面 Linux
x86-64 预期可直接复用本套生成头（SIZEOF/HAVE 宏取值一致），未验证（POSIX 验证
为仓库存量待办）。

## 实证记录（2026-11-23，本机 mingw x86_64）

- 编译集通过全绿冒烟：int/double/u64 返回、16B struct 按值返回（win64 隐藏指针
  路径）、ffi_closure 回调。
- 🔴 **rvalue 契约坑**：小于 8 字节的返回类型，rvalue 缓冲必须 ≥
  `sizeof(ffi_arg)`（8B）——整数寄存器整写 8 字节，窄缓冲会越界踩相邻局部
  （冒烟程序实证踩零了相邻 int）。消费侧编组层一律 8 字节暂存后窄化。
- 🔴 **dlmalloc.c 禁止独立编译**：USE_DL_PREFIX/USE_LOCKS 等宏定义在 closures.c
  的 `#include "dlmalloc.c"` 前奏里——独立 TU 编出的 dlmalloc 导出**未加前缀**的
  malloc/calloc/free/realloc，链进 DLL 后 CRT 启动（DllMain）调 calloc 绑到它，
  溢出检查路径尾合并成 `jmp calloc` 自递归 → LoadLibrary 死锁（EXE 形态不踩、
  DLL 形态必踩）。构建集只编 closures.c，dlmalloc 仅作其 include 消费。

## 历史注记

曾短暂存有用户预放的 libffi-3.8.1 MSVC 预编译 zip 与空 window/ 目录（非构建输入，
且 `*.zip` 在 .gitignore）——2026-11-24 已从工作区移除，本目录现为纯 vendored 源集。

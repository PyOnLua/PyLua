# CMake 编译第三方库说明

> 文件：仓库根 `CMakeLists.txt`（`cmake_minimum_required(VERSION 3.20)`，`project(pylua CXX C ASM)`，C++20）
> 范围：CMake 如何把 `third_party/` 的 vendored 第三方库编成静态库或 `.pil` 插件，以及如何配置/构建这些目标
> 相关：[build.sh 编译环境依赖、命令参数和使用说明](build.sh编译环境依赖、命令参数和使用说明.md)、[mimalloc 使用说明](子模块/mimalloc使用说明.md)、[embed 全内置打包使用说明](embed全内置打包使用说明.md)、[嵌入指南](嵌入指南.md)、[插件开发](插件开发.md)、[已知问题](已知问题.md)

---

## 1. 定位与适用场景

`build.sh` 是仓库的正式发布/门禁构建入口；`CMakeLists.txt` 提供一套等价的 CMake 工程描述，便于：

- 在 IDE/CMake 生态中配置工程；
- 单独构建 vendored 第三方静态库（`yyjson`、`miniz`、`libmpdec`、可选 `mimalloc_override`）；
- 单独构建依赖第三方 C 源的 `.pil` 插件（`_ctypes`、`_hashlib`、`pyexpat`、`_aes_gcm_siv`、`_redis`）；
- 生成核心库/可执行体/示例/`embed-kit` 的 CMake 目标。

**CMake 不是 `build.sh` 的完全替代品**：它不自动内嵌脚本标准库（无 `embed`/`PYLUA_EMBED_STDLIB` 支持）、没有 `PIL` 增量、`check` 静态门禁与部分构建细节；两者差异见 §6。第三方库源码与版本均来自 `third_party/`（离线、vendored），CMake 不会联网下载。

### 1.1 已验证环境

本文的 CMake 配置/目标构建已在以下环境实测：

```text
Windows + llvm-mingw Clang 23.1.8 + MinGW Makefiles + CMake 4.0.3
cmake -S . -B <build> -G "MinGW Makefiles" \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_ASM_COMPILER=clang
```

实测构建通过的目标：

- 第三方静态库：`yyjson`、`miniz`、`libmpdec`；
- 可选分配器：`mimalloc_override`（`-DPYL_USE_MIMALLOC=ON`）；
- 依赖第三方 C 源/系统库的插件：`_ctypes`、`_hashlib`、`pyexpat`、`_aes_gcm_siv`、`_redis`，以及 `_socket`、`_ssl`、`_sqlite3`、`_mariadb`、`_mysqlclient`、`_psycopg`、`_complex`、`_csv`。

未实测：完整 `all` 构建（`pylua`/`pylua_shared`/示例/`embed_kit` 全链路）、POSIX 生成器、MSVC 生成器（项目整体 MSVC 不支持，见 §6）。

---

## 2. 环境要求与基本命令

### 2.1 环境要求

| 项目 | 要求/说明 |
|---|---|
| CMake | `>= 3.20`（实测 4.0.3） |
| 生成器 | Windows：`MinGW Makefiles`（需 `mingw32-make`）或 Ninja；POSIX：Unix Makefiles/Ninja |
| 编译器 | GCC 12+ 或 Clang 15+（C++20）；`project(... CXX C ASM)` 要求可用的 C、C++、ASM 编译器（Clang/GCC 均带 ASM 前端） |
| 平台 | Windows MinGW-w64 已验证；POSIX 按 `WIN32` 分支处理；MSVC 分支存在但项目整体不兼容 MSVC，不作为支持目标 |
| 架构 | `_ctypes` 的 vendored libffi 仅 x86_64；非 x86_64 配置时 `CMakeLists.txt` 直接 `FATAL_ERROR`（`_ctypes` 目标在非 MSVC 下总会创建） |
| 依赖 | 全部 vendored 在 `third_party/`；CMake 只对部分库做 SHA256 校验（见 §4/§6），不联网、不调用 Python |

### 2.2 基本配置/构建命令

```bash
# 配置（Windows MinGW Makefiles 示例）
cmake -S . -B build-cmake -G "MinGW Makefiles" \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_ASM_COMPILER=clang

# 只构建第三方静态库
cmake --build build-cmake --target yyjson miniz libmpdec -j 4

# 只构建依赖第三方 C 源的 .pil 插件
cmake --build build-cmake --target _ctypes _hashlib pyexpat _aes_gcm_siv _redis -j 4

# 全部默认目标（含核心/可执行/示例/全部插件/embed_kit）
cmake --build build-cmake -j 4

# 开启可选 mimalloc 覆盖库
cmake -S . -B build-cmake-mim -G "MinGW Makefiles" \
      -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_ASM_COMPILER=clang \
      -DPYL_USE_MIMALLOC=ON
cmake --build build-cmake-mim --target mimalloc_override -j 4
```

- 配置阶段会执行 `file(SHA256 ...)` 校验（见 §4），校验失败立即 `FATAL_ERROR`。
- 构建目录可任意指定；`stdlib_lib` 会把 `stdlib/` 复制到 `<build>/Lib/`，插件/可执行体依赖该目标。
- `-j 4` 按本机核数调整。

---

## 3. CMake 目标总览

### 3.1 第三方库目标

| 目标 | 类型 | 源集 | 产物（MinGW/Linux 典型名） | 说明 |
|---|---|---|---|---|
| `yyjson` | STATIC | `third_party/yyjson/yyjson.c` | `libyyjson.a` | JSON 内核；配置期校验 `.c`/`.h` SHA256 |
| `miniz` | STATIC | `third_party/miniz/miniz.c` | `libminiz.a` | zlib/gzip/zip/`.plz`；配置期校验 `.c`/`.h` SHA256 |
| `libmpdec` | STATIC | `third_party/libmpdec/*.c`（GLOB） | `liblibmpdec.a` | decimal 底座；C99、`CONFIG_64`、x86_64 加 `ASM`；CMake 不校验 MANIFEST |
| `mimalloc_override` | STATIC（仅 `PYL_USE_MIMALLOC=ON`） | `third_party/mimalloc/src/static.c`（LANGUAGE C）+ `src/ext/mimalloc_override.cpp` | `libmimalloc_override.a` | 可选全进程分配器覆盖；配置期校验 `static.c`/`mimalloc.h` |
| `pylua_core` | STATIC | `src/*.cpp`（递归，排除 `src/ext/` 与 `mimalloc_override.cpp`） | `libpylua.a`（`OUTPUT_NAME pylua`） | 内核静态库；PUBLIC 链接 `yyjson`/`miniz`/`libmpdec` |
| `pylua_mm` | STATIC | `src/mm/*.cpp` + `src/simd/*.cpp` | `libpylua_mm.a` | 供 `mm_smoke` 独立链接的内存子系统 |
| `pylua_shared` | SHARED | 同 `pylua_core` 源集 | MinGW：`libpylua.dll` + `libpylua.dll.a`；POSIX：`libpylua.so`（`OUTPUT_NAME pylua`） | 动态库；链接第三方静态库；可选 mimalloc |
| `pylua` | EXECUTABLE | `cli/pylua_main.cpp` | `pylua` / `pylua.exe` | CLI；依赖 `stdlib_lib` |
| `pyluac` | EXECUTABLE | `cli/pyluac_main.cpp` | `pyluac` / `pyluac.exe` | 编译器/反汇编工具 |
| `pyltests` | EXECUTABLE | `tests/test_all.cpp` | `pyltests` / `pyltests.exe` | C++ 内核测试（**注意目标/产物名为 `pyltests`，不是 `tests`**） |
| `mm_smoke` | EXECUTABLE | `tests/mm_smoke.cpp` | `mm_smoke` / `mm_smoke.exe` | 链接 `pylua_mm` 的冒烟程序 |
| `stdlib_lib` | CUSTOM（ALL） | — | `<build>/Lib/` | 复制 `stdlib/` 到构建目录 `Lib/` |
| `embed_kit` | CUSTOM（ALL） | — | `<build>/embed-kit/` | 打包头/静态库/动态库/`stdlib`/`_ctypes.pil`/README |

### 3.2 插件目标（MODULE，输出 `.pil`）

| 目标 | 输出 | 第三方/额外依赖 | 说明 |
|---|---|---|---|
| `_ctypes` | `Lib/_ctypes.pil` | `third_party/libffi`（C 源 + `win64.S`/`unix64.S`） | 仅 `NOT MSVC` 且 x86_64；CMake 不校验 libffi MANIFEST |
| `_hashlib` | `Lib/_hashlib.pil` | `third_party/hashlib/{md5,sha1,sha256,sha512}.c` | POSIX 链接 `dl`；CMake 不校验 MANIFEST |
| `pyexpat` | `Lib/pyexpat.pil` | `third_party/expat/{xcs,xmlparse,xmlrole,xmltok}.c` | `XML_STATIC`；CMake 不校验 MANIFEST |
| `_aes_gcm_siv` | `Lib/_aes_gcm_siv.pil` | `third_party/aes-gcm-siv/src/**/*.c` | `USE_ROM_TABLES`；x86_64 加 `USE_INTRINSICS`；ARM64 非 MinGW 加 `USE_NEON`+`-march=armv8-a+crypto`；CMake 不校验 MANIFEST |
| `_redis` | `Lib/_redis.pil` | `third_party/hiredis/{alloc,async,hiredis,net,read,sds,sockcompat}.c` | 不单编 `dict.c`（`async.c` 内嵌）；Windows `ws2_32`，POSIX `pthread`；CMake 不校验 MANIFEST |
| `_socket` | `Lib/_socket.pil` | 系统 socket | Windows `ws2_32` |
| `_ssl` | `Lib/_ssl.pil` | 运行期动态加载 OpenSSL 3.x | Windows `ws2_32 crypt32`；POSIX `dl`；CMake **不复制** OpenSSL DLL |
| `_sqlite3` | `Lib/_sqlite3.pil` | 运行期动态加载系统 SQLite | Windows POST_BUILD 复制 `tools/sqlite3-win/<arch>/sqlite3.dll`（若存在） |
| `_mariadb` | `Lib/_mariadb.pil` | 运行期动态加载 `libmariadb` | Windows POST_BUILD 复制 `tools/mariadb-win/<arch>/libmariadb.dll` 与 `plugin/`（若存在） |
| `_mysqlclient` | `Lib/_mysqlclient.pil` | 与 `_mariadb` 共用 `libmariadb.dll`/`plugin/` | 不单独触发 DLL 复制；只构建它时需先/同时构建 `_mariadb` 或自行复制 |
| `_psycopg` | `Lib/_psycopg.pil` | 运行期动态加载 `libpq` | Windows POST_BUILD 复制 `tools/postgresql-win/<arch>/libpq.dll`、`libintl-8.dll`、`libiconv-2.dll`（若存在） |
| `_complex` | `Lib/_complex.pil` | POSIX `m` | complex/cmath 底座 |
| `_csv` | `Lib/_csv.pil` | — | CSV 底座 |
| `testext` | `<build>/testext.pil` | — | C 测试插件 |
| `testcxx` | `<build>/testcxx.pil` | — | C++ 测试插件（非 MSVC `-fno-exceptions -fno-rtti`） |
| `badlayout` | `<build>/badlayout.pil` | — | ABI 负例（`pyl_abi_version=999`） |

> 除 `testext`/`testcxx`/`badlayout` 输出在构建根目录外，标准库插件输出在 `<build>/Lib/`；所有插件目标均 `add_dependencies(... stdlib_lib)`。

---

## 4. 第三方库逐个说明

### 4.1 `yyjson 0.13.0`

```cmake
set(YY_DIR ${CMAKE_SOURCE_DIR}/third_party/yyjson)
file(SHA256 ${YY_DIR}/yyjson.c YY_GOT_C)
file(SHA256 ${YY_DIR}/yyjson.h YY_GOT_H)
# 与固定 SHA256 比对，不匹配 FATAL_ERROR
add_library(yyjson STATIC ${YY_DIR}/yyjson.c)
target_include_directories(yyjson PUBLIC ${YY_DIR})
set_target_properties(yyjson PROPERTIES POSITION_INDEPENDENT_CODE ON)
```

- 配置期校验 `yyjson.c`（`d2d58ef0…`）与 `yyjson.h`（`ef803cda…`）；与 `build.sh` 同哈希。
- 只编一个 C 文件；`PUBLIC` include 目录供 `pylua_core`/`pylua_shared` 消费；`PIC ON` 保证可进动态库。
- 不定义额外宏；编译选项由 CMake 默认 C 编译器配置决定。

### 4.2 `miniz 3.1.2`

```cmake
add_library(miniz STATIC third_party/miniz/miniz.c)
target_include_directories(miniz PUBLIC third_party/miniz)
set_target_properties(miniz PROPERTIES POSITION_INDEPENDENT_CODE ON)
```

- 配置期校验 `miniz.c`/`miniz.h` 固定 SHA256；与 `build.sh` 同哈希。
- 单 C 文件；`PUBLIC` include；`PIC ON`；供 zlib/gzip/zip/`.plz` 使用。

### 4.3 `libmpdec 2.5.1`

```cmake
set(MPD_DIR ${CMAKE_SOURCE_DIR}/third_party/libmpdec)
file(GLOB MPD_SRC ${MPD_DIR}/*.c)
add_library(libmpdec STATIC ${MPD_SRC})
target_include_directories(libmpdec PRIVATE ${MPD_DIR})
set_target_properties(libmpdec PROPERTIES POSITION_INDEPENDENT_CODE ON)
# MSVC: /DNDEBUG；非 MSVC: -std=c99 -DNDEBUG
target_compile_definitions(libmpdec PRIVATE CONFIG_64)
# 非 MSVC 且 x86_64/AMD64: target_compile_definitions(libmpdec PRIVATE ASM)
```

- `GLOB` 在**配置期**展开（无 `CONFIGURE_DEPENDS`）；新增/删除 `third_party/libmpdec/*.c` 后需重新运行 `cmake -S . -B ...`。
- `PRIVATE` include 是有意为之：`libmpdec/io.h` 与 CRT `<io.h>` 同名，目录不得进入全局 include 路径；消费方 `src/core/decimal*` 经相对路径包含 `mpdecimal.h`。
- `CONFIG_64` 在 CMake 中始终定义（包括 32 位目标；与 `build.sh` 按架构选择不同）；`ASM` 仅在非 MSVC 的 x86_64/AMD64 定义。
- CMake **没有**校验 `third_party/libmpdec/MANIFEST.sha256`（`build.sh` 会校验）；需要完整性校验时请用 `build.sh` 或自行补充 CMake 校验。

### 4.4 `libffi 3.4.8` → `_ctypes.pil`

```cmake
if(NOT MSVC)
  # 仅 x86_64/AMD64，否则 FATAL_ERROR
  set(FFI_SRC
    third_party/libffi/src/{prep_cif,types,closures,tramp}.c)
  if(WIN32)
    list(APPEND FFI_SRC .../src/x86/ffiw64.c .../src/x86/win64.S)
  else()
    list(APPEND FFI_SRC .../src/x86/ffi64.c .../src/x86/unix64.S)
  endif()
  add_library(_ctypes MODULE src/ext/ctypes/ctypes_core.cpp ${FFI_SRC})
  pyl_ext_cxx(_ctypes)
  target_include_directories(_ctypes PRIVATE
    src third_party/libffi/include third_party/libffi/src third_party/libffi/src/x86)
  # 输出 <build>/Lib/_ctypes.pil；依赖 stdlib_lib
endif()
```

- **不编译 `dlmalloc.c`**：`closures.c` 以 `#include "dlmalloc.c"` 头文件式消费，单独编译会导出未加前缀的 malloc/calloc 并导致 DLL 加载死锁（详见 `third_party/libffi/README.md`）。
- `ffiw64.c + win64.S` 用于 Windows x64，`ffi64.c + unix64.S` 用于 POSIX x64；Windows 汇编由 `project(... ASM)` 的 ASM 编译器处理。
- `pyl_ext_cxx(_ctypes)` 只给 C++ 编译单元加 `-fexceptions -fno-rtti`；同目标内 libffi 的 C/ASM 源不受影响。
- `MSVC` 下不创建 `_ctypes` 目标；非 x86_64 在配置期 `FATAL_ERROR`。
- CMake **不校验** `third_party/libffi/MANIFEST.sha256`（`build.sh` 校验）。

### 4.5 `hashlib` → `_hashlib.pil`

```cmake
add_library(_hashlib MODULE
  src/ext/hashlib/hashlib_core.cpp
  third_party/hashlib/{md5,sha1,sha256,sha512}.c)
pyl_ext_cxx(_hashlib)
target_include_directories(_hashlib PRIVATE src third_party/hashlib)
if(NOT WIN32)
  target_link_libraries(_hashlib PRIVATE dl)
endif()
```

- 算法 C 源保持 C 编译；插件核 `hashlib_core.cpp` 按 C++ 编译（`pyl_ext_cxx`）。
- 输出 `Lib/_hashlib.pil`；POSIX 需 `dl`（运行期可能动态探测 OpenSSL）；CMake 不校验 `third_party/hashlib/MANIFEST.sha256`。

### 4.6 `expat` → `pyexpat.pil`

```cmake
add_library(pyexpat MODULE
  src/ext/expat/expat_core.cpp
  third_party/expat/{xcs,xmlparse,xmlrole,xmltok}.c)
pyl_ext_cxx(pyexpat)
target_include_directories(pyexpat PRIVATE src third_party/expat)
target_compile_definitions(pyexpat PRIVATE XML_STATIC)
```

- 源集与 CPython 3.15.2 `Modules/expat` / `pyexpat.vcxproj` 一致（4 个 C 文件）；`XML_STATIC` 必填。
- 输出 `Lib/pyexpat.pil`；CMake 不校验 `third_party/expat/MANIFEST.sha256`。

### 4.7 `aes-gcm-siv 1.6.0` → `_aes_gcm_siv.pil`

```cmake
file(GLOB AES_SRC
  third_party/aes-gcm-siv/src/*.c
  third_party/aes-gcm-siv/src/generic/*.c
  third_party/aes-gcm-siv/src/x86_64/*.c
  third_party/aes-gcm-siv/src/arm64/*.c)
add_library(_aes_gcm_siv MODULE src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp ${AES_SRC})
pyl_ext_cxx(_aes_gcm_siv)
target_include_directories(_aes_gcm_siv PRIVATE
  src third_party/aes-gcm-siv/include third_party/aes-gcm-siv/src
  third_party/aes-gcm-siv/src/generic third_party/aes-gcm-siv/src/x86_64
  third_party/aes-gcm-siv/src/arm64)
target_compile_definitions(_aes_gcm_siv PRIVATE USE_ROM_TABLES)
if(x86_64/AMD64 AND NOT MSVC)
  target_compile_definitions(_aes_gcm_siv PRIVATE USE_INTRINSICS)
elseif(aarch64/arm64 AND NOT MSVC)
  if(NOT MINGW)
    target_compile_definitions(_aes_gcm_siv PRIVATE USE_INTRINSICS USE_NEON)
    target_compile_options(_aes_gcm_siv PRIVATE -march=armv8-a+crypto)
  endif()
endif()
```

- 所有后端源文件都加入目标，由宏选择实现；`USE_ROM_TABLES` 消除可写 AES 表（进程共享安全）。
- x86_64 加 `USE_INTRINSICS`；ARM64 仅非 MinGW 加 `USE_INTRINSICS + USE_NEON` 与 `-march=armv8-a+crypto`（Windows/ARM64 上游无运行时检测实现，走 generic）。
- `GLOB` 为配置期展开；CMake 不校验 `third_party/aes-gcm-siv/MANIFEST.sha256`。
- 注意：CMake 未显式给该目标加 `-std=gnu11`（`build.sh` 加了）；当前编译器默认标准下构建通过，若遇到旧编译器请补充 C 标准选项。

### 4.8 `hiredis 1.5.1` → `_redis.pil`

```cmake
add_library(_redis MODULE
  src/ext/redis/redis_core.cpp
  src/ext/redis/redis_conn.cpp
  src/ext/redis/redis_async.cpp
  src/ext/redis/redis_reply.cpp
  src/ext/redis/redis_tls.cpp
  third_party/hiredis/{alloc,async,hiredis,net,read,sds,sockcompat}.c)
pyl_ext_cxx(_redis)
target_include_directories(_redis PRIVATE src third_party/hiredis)
if(WIN32)
  target_link_libraries(_redis PRIVATE ws2_32)
else()
  target_link_libraries(_redis PRIVATE pthread)
endif()
```

- `async.c` 内部 `#include "dict.c"`，因此 `dict.c` 不单列；TLS 由 `redis_tls.cpp` 运行期动态加载 OpenSSL，不链接 OpenSSL。
- 输出 `Lib/_redis.pil`；CMake 不校验 `third_party/hiredis/MANIFEST.sha256`。
- 注意：CMake 未显式加 `-std=gnu11`（`build.sh` 加了）；当前编译器默认标准下构建通过。

### 4.9 `mimalloc 3.7.2` → 可选 `mimalloc_override`

```cmake
option(PYL_USE_MIMALLOC "Link vendored mimalloc 3.7.2 as whole-process allocator override" OFF)
if(PYL_USE_MIMALLOC)
  # 配置期校验 third_party/mimalloc/src/static.c 与 include/mimalloc.h 的 SHA256
  add_library(mimalloc_override STATIC
    third_party/mimalloc/src/static.c          # LANGUAGE C
    src/ext/mimalloc_override.cpp)
  target_include_directories(mimalloc_override PUBLIC third_party/mimalloc/include)
  target_compile_definitions(mimalloc_override PUBLIC PYL_USE_MIMALLOC=1)
  target_compile_definitions(mimalloc_override PRIVATE NDEBUG)
  set_target_properties(mimalloc_override PROPERTIES POSITION_INDEPENDENT_CODE ON)
  if(NOT MSVC)
    target_compile_options(mimalloc_override PRIVATE -w)
  endif()
endif()
```

- CMake 中 **`PYL_USE_MIMALLOC` 默认 OFF**；与 `build.sh` 的 `release` 默认 `MIMALLOC=1` 不同。
- `pyl_mimalloc_force_include(tgt)`：启用时给 `pylua_core`、`pylua`、`pyluac`、`pyltests`、`pylua_shared`、各示例加 mimalloc include 目录与 `-include src/ext/mimalloc_force_include.h`（仅非 MSVC）。
- `yyjson`/`miniz`/`libmpdec` 启用时加 `-I third_party/mimalloc/include -include src/ext/mimalloc_force_include_c.h`（仅非 MSVC；避免宏改写结构体成员名）。
- `mimalloc_override` 链接到 `pylua`、`pyluac`、`pyltests`、`pylua_shared` 与示例；**`pylua_core`（静态库）本身不链接它**，`embed_kit` 也不复制 `libmimalloc_override.a`（与 `build.sh` 的 `embed-kit/lib/libmimalloc.a` 不同）。
- 目标产物名：`libmimalloc_override.a`（CMake 目标名），而 `build.sh` 产物是 `build/libmimalloc.a`。
- 完整行为/CRT 回落边界见 [mimalloc 使用说明](子模块/mimalloc使用说明.md)。

---

## 5. 其他第三方相关目标与链接关系

- **`pylua_core`**：`PUBLIC` 链接 `yyjson`、`miniz`、`libmpdec`；POSIX `Threads::Threads`；Windows `ws2_32`；`OUTPUT_NAME pylua` → `libpylua.a`。
- **`pylua_shared`**：`PRIVATE` 链接 `yyjson`、`miniz`、`libmpdec`；POSIX `Threads::Threads`；Windows `ws2_32`；`OUTPUT_NAME pylua` → MinGW 实际产物 `libpylua.dll` + `libpylua.dll.a`，POSIX `libpylua.so`；`PIC ON`。
- **`pylua`/`pyluac`/`pyltests`**：链接 `pylua_core`；可选 `mimalloc_override`；`add_dependencies(... stdlib_lib)`。
- **示例**：`embed_demo`、`stlconv_demo`、`trycall_demo`、`asyncio_embed_demo`、`asyncio_host_demo`、`vmcycle_demo`、`apiguard_demo`；链接 `pylua_core`（可选 mimalloc）；CMake 只编译，不自动运行示例门禁。
- **`mm_smoke`**：链接 `pylua_mm`；CMake 不自动运行。
- **`stdlib_lib`**：`copy_directory stdlib → <build>/Lib`；所有插件目标依赖它。
- **`embed_kit`**：复制 `src/pyl.h`、`src/host/pylua_api.h`、`src/host/pylua_ext.h`、`pylua_core`/`pylua_shared` 产物、`stdlib/`、`_ctypes.pil`（若目标存在）、Windows 导入库与 README 到 `<build>/embed-kit/`；不复制 OpenSSL/SQLite/MariaDB/PostgreSQL DLL，也不复制 mimalloc 库。

---

## 6. CMake 与 build.sh 的差异（重要）

| 项目 | CMakeLists.txt | build.sh |
|---|---|---|
| 默认构建入口 | `cmake -S . -B ...` + `cmake --build` | `./build.sh` |
| `release` 默认 mimalloc | `PYL_USE_MIMALLOC` 默认 **OFF** | `release` 默认 **ON**（`MIMALLOC=0` 关闭） |
| 内嵌标准库 `embed` | **不支持**（无 `PYLUA_EMBED_STDLIB`/`embed_stdlib.py`） | `./build.sh <mode> embed` |
| `.pil` 增量/PIL | 无（所有插件目标按 CMake 构建规则） | `PIL` 存在即跳过 / `PIL=all` / 点名 |
| 测试可执行体名 | `pyltests` | `build/tests`（`.exe`） |
| 动态库文件名（MinGW） | `libpylua.dll`（CMake 默认 `lib` 前缀）+ `libpylua.dll.a` | `pylua.dll` + `libpylua.dll.a` |
| `mm` 冒烟 | `mm_smoke` 目标（不自动运行） | `./build.sh mm` 编译并运行 |
| 静态门禁 `check` | 无 | `./build.sh check`（8 项 Python 门禁） |
| 第三方完整性校验 | 仅 `yyjson`/`miniz`/`mimalloc` 配置期 SHA256 | `yyjson`/`miniz` 哈希 + `libmpdec`/`libffi`/`hashlib`/`expat`/`aes-gcm-siv`/`hiredis`/`mimalloc` 的 `MANIFEST.sha256` |
| `libmpdec` 配置 | `CONFIG_64` 始终定义；`ASM` 仅 x86_64 非 MSVC | 按架构 `CONFIG_64`/`CONFIG_32` + `ASM` |
| `libffi` `_ctypes` | `NOT MSVC` 且 x86_64 才创建；无 MANIFEST 校验 | `PIL` 目标；校验 MANIFEST；x86_64 限制 |
| `aes-gcm-siv`/`hiredis` C 标准 | 未显式 `-std=gnu11` | `-std=gnu11` |
| `embed-kit` | 不复制 `mimalloc` 库；不复制 OpenSSL DLL | `MIMALLOC=1` 时带 `libmimalloc.a`；复制 OpenSSL/SQLite/MariaDB/PostgreSQL 运行库（存在时） |
| 运行库复制 | `_sqlite3`/`_mariadb`/`_psycopg` 有 POST_BUILD 复制；`_ssl` **不复制** OpenSSL DLL；`_mysqlclient` 依赖 `_mariadb` 的复制 | 复制 OpenSSL/SQLite/MariaDB/PostgreSQL 运行库（存在时） |
| `ctypes_demo` 测试靶 | 无该目标 | 每次构建生成 `build/Lib/ctypes_demo.dll|so` |
| `pylua` 运行前依赖 | `pylua` 依赖 `stdlib_lib`；示例不自动依赖/运行 | 完整构建含示例编译运行门禁 |
| 示例/测试运行 | CMake 只构建，不自动运行 | 示例编译后运行并要求输出 `OK` |
| CMake 配置要求 | 需要 ASM 编译器（`project(... ASM)`） | 不需要 CMake |
| MSVC | 存在部分 MSVC 分支，但项目整体不支持 MSVC | 不支持 |

> 若需要完整发布/门禁/embed 行为，请使用 `build.sh`；若只需用 CMake 单独构建 vendored 静态库或插件目标，可按 §2/§3 命令操作。

---

## 7. 新增第三方库的 CMake 接入模板

在 `CMakeLists.txt` 中新增一个 vendored 库时，建议按以下顺序：

```cmake
# 1) 目录与完整性校验（至少对关键源文件做 file(SHA256) 或校验 MANIFEST）
set(FOO_DIR ${CMAKE_SOURCE_DIR}/third_party/foo)
file(SHA256 ${FOO_DIR}/foo.c FOO_SHA)
if(NOT FOO_SHA STREQUAL "<expected-sha256>")
  message(FATAL_ERROR "foo source checksum mismatch (${FOO_DIR})")
endif()

# 2) 静态库（C 库）或插件内 C 源
add_library(foo STATIC ${FOO_DIR}/foo.c)
target_include_directories(foo PUBLIC ${FOO_DIR})       # 或 PRIVATE（避免头名冲突）
set_target_properties(foo PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(MSVC)
  target_compile_options(foo PRIVATE /DNDEBUG)
else()
  target_compile_options(foo PRIVATE -std=c11 -DNDEBUG)
endif()

# 3) 若作为独立插件源集：
add_library(_foo MODULE src/ext/foo/foo_core.cpp ${FOO_DIR}/foo.c)
pyl_ext_cxx(_foo)                                        # 仅 C++ TU 加 -fexceptions -fno-rtti
target_include_directories(_foo PRIVATE src ${FOO_DIR})
set_target_properties(_foo PROPERTIES PREFIX "" SUFFIX ".pil"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib
  RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Lib)
add_dependencies(_foo stdlib_lib)

# 4) 若给核心/共享库使用：
target_link_libraries(pylua_core PUBLIC foo)
target_link_libraries(pylua_shared PRIVATE foo)
```

注意事项：

- **不要把 `third_party/libmpdec` 加入全局 include 路径**（内部 `io.h` 与 CRT 冲突）；新库如有类似头名冲突，用 `PRIVATE` include。
- `pyl_ext_cxx` 只作用于 C++ 编译单元；同目标内的 C 源保持 C 编译。
- 插件目标输出统一设置 `PREFIX ""`、`SUFFIX ".pil"`、`LIBRARY_OUTPUT_DIRECTORY/RUNTIME_OUTPUT_DIRECTORY = ${CMAKE_BINARY_DIR}/Lib`；并 `add_dependencies(... stdlib_lib)`。
- 用 `GLOB` 收集源文件时（如 `libmpdec`/`aes-gcm-siv`）注意默认只在配置期展开；新增/删除文件后重新运行 CMake，或改用显式源列表/`CONFIGURE_DEPENDS`。
- 若库需要 mimalloc 强制 include，参考 `pyl_mimalloc_force_include()` 与 `yyjson/miniz/libmpdec` 的 C 适配头用法（仅 `NOT MSVC`）。
- 保持 `third_party/` 上游源码零改动；适配代码放在 `src/ext/` 或仓内适配 TU。

---

## 8. 相关文档与源码

- [build.sh 编译环境依赖、命令参数和使用说明](build.sh编译环境依赖、命令参数和使用说明.md)：正式构建入口、`PIL`/`MIMALLOC`/`embed` 行为
- [mimalloc 使用说明](子模块/mimalloc使用说明.md)：`mimalloc_override` 适配、CRT 回落与宿主链接
- [embed 全内置打包使用说明](embed全内置打包使用说明.md)：`embed` 内嵌标准库（CMake 不自动支持）
- [嵌入指南](嵌入指南.md)：`embed-kit` 与宿主 API
- [插件开发](插件开发.md)：`.pil` ABI 与插件编译
- [已知问题](已知问题.md)：平台/工具链边界
- 第三方说明：`third_party/{yyjson,miniz,libmpdec,libffi,hashlib,expat,aes-gcm-siv,hiredis,mimalloc}/README.md`
- 源码：`CMakeLists.txt`、`build.sh`、`tools/embed_stdlib.py`

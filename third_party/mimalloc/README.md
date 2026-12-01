# mimalloc 3.7.2（vendored，可选全进程分配器）

mimalloc（Microsoft Research 的通用分配器）**可选项**：`MIMALLOC=1` 构建时编成独立静态库
`build/libmimalloc.a`，链接后**整个模块**的 `malloc/calloc/realloc/free/strdup` 与
C++ `operator new/delete`（含 aligned / nothrow / sized 版本）全部走 mimalloc。
默认构建不编译、不链接。

## 来源与锁定

- 上游：mimalloc **v3.7.2**（`MI_MALLOC_VERSION 30702`）官方 release source tarball
  `https://github.com/microsoft/mimalloc/releases/download/v3.7.2/mimalloc-v3.7.2-source.tar.gz`
- tarball SHA256：`8be39ceb19198426d24cb9acaa42a79059c6e2d61098836e83e331bf99b3d696`
- 本目录文件完整性：`MANIFEST.sha256`（`build.sh` 在 `MIMALLOC=1` 时构建期
  `sha256sum -c` 强制校验；CMake 侧另锁 `src/static.c` 与 `include/mimalloc.h`）
- 解包提交：`d152301e379fd5040408a9a1f60b4b0db9811ab4`（release 资产内目录名）

## 目录构成

| 路径 | 说明 |
|---|---|
| `include/` | 上游原样（`mimalloc.h` 及 `mimalloc/` 内部头） |
| `src/` | 上游原样（`static.c` 为单 TU 聚合入口，其余为其 `#include` 的分层实现） |
| `LICENSE` | MIT |
| `MANIFEST.sha256` | 本目录 99 个上游文件 + `LICENSE` 的 SHA256（本 README 与清单自身不在列） |

## 零改动纪律

上游文件未做任何修改（与 yyjson/miniz/libffi 同纪律）。构建适配只存在于
`src/ext/mimalloc_override.cpp`（仓内文件），本目录仅作只读源集。

## 构建形态（为什么不用上游 MI_MALLOC_OVERRIDE）

    gcc -O2 -std=c11 -Ithird_party/mimalloc/include -c third_party/mimalloc/src/static.c -o build/mimalloc_impl.o
    g++ -O2 -std=c++20 -Ithird_party/mimalloc/include -c src/ext/mimalloc_override.cpp -o build/mimalloc_override.o
    ar rcs build/libmimalloc.a build/mimalloc_impl.o build/mimalloc_override.o

上游静态覆盖以 `#if defined(MI_MALLOC_OVERRIDE) && !defined(_DLL)` 门控，而 MinGW 的
`_mingw.h` 恒定义 `_DLL`（其 CRT 即 msvcrt.dll），静态覆盖在 MinGW 上不可用。更关键的是
Windows CRT 是 DLL：`_getcwd(NULL)` / `_fullpath(NULL)` 等 CRT 内部函数返回 CRT 私有堆内存，
调用方却经全局 `free` 释放（如 libstdc++ 的 `fs::current_path`）；把外来指针交给 `mi_free`
会踩页表断言/崩溃。

因此由适配 TU 自持导出面：

- **分配**：`malloc/calloc/realloc/strdup/operator new/delete` 一律走 `mi_*`。
- **释放**：`free/realloc` 先按 `mi_is_in_heap_region` 判定归属；**外来指针回落到 CRT**
  的 `free/realloc`（`GetProcAddress` 取函数实址，绕过本 TU 同名导出防递归）。

这样仓内与静态 libstdc++ 的分配全部走 mimalloc；只有 CRT 自己产出的内存仍由 CRT 回收。
该库**不并入** `libpylua.a`：是否引入由链接方决定，`libpylua.a` 本身对 mimalloc 零依赖。

## 启用方式

```bash
MIMALLOC=1 ./build.sh release                          # 本仓二进制/库/示例全部链接覆盖库
cmake -S . -B build-cmake -DPYL_USE_MIMALLOC=ON        # CMake 形态（默认 OFF）
```

- `build/libmimalloc.a`：外部依赖库产物；静态链接时追加在对象/`libpylua.a` 之后即可。
- `build/embed-kit/lib/libmimalloc.a`：MIMALLOC=1 时随包，供宿主自行链接。
- 动态库 `pylua.dll` 在 MIMALLOC=1 时内含覆盖（仅作用于 DLL 内部；宿主全量覆盖请用静态链接）。

## 生效边界

1. **静态链接的模块**：可执行、`libpylua.a` 拉入的对象、静态 `libstdc++` 全部走 mimalloc
   （`std::string`/`std::vector`/`std::filesystem` 等同步覆盖）。
2. **CRT 私有堆**：CRT 内部产出的内存（`_getcwd(NULL)`/`_fullpath(NULL)`/`_strdup` 等）
   经全局 `free` 时回落 CRT 回收，不跨堆；判定与回落见适配 TU。
3. **系统 DLL**：msvcrt/ws2_32 等 DLL 仍用自己的堆，其内部申请/释放成对；本模块不介入。
4. **插件 `.pil`**：独立编译的 DLL，不继承覆盖；与核心交换的缓冲经 pyl API 管理。
5. **性能取舍**：每次 `free` 先做一次页表区域判定（`mi_is_in_heap_region`），外来指针
   才走 `GetProcAddress` 惰性取的 CRT 入口。

## 实证记录（2026-12-01，本机 MinGW x86_64 / GCC 15.2）

- 覆盖探针：`malloc`、`new[]`、`std::vector`（1 MiB）、`std::string`（1 MiB）、`strdup`
  返回指针全部满足 `mi_is_in_heap_region`；`std::filesystem::current_path` 的 CRT 临时缓冲
  经回落释放不崩；`tmpfile/fgets/printf` 等 CRT 内部路径正常。
- 仓内 `MIMALLOC=1` 全量构建 + C++ 单测 + 脚本套件通过（用例
  `tests/test_all.cpp:allocator_backend` 断言 malloc/new/STL/strdup/VM 初栈同源 + 回落路径）。
- POSIX 未验证（仓库存量 POSIX 待办同口径）；glibc 的 malloc 可被符号插入，回落路径正常不触发。

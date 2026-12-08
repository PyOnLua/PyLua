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

## 构建形态（上游 override 头 + 必要符号适配）

    # 上游单 TU 实现
    gcc -O2 -std=c11 -Ithird_party/mimalloc/include -c third_party/mimalloc/src/static.c -o build/mimalloc_impl.o
    # 符号适配 TU（静态 libstdc++/第三方静态库的 malloc/free/new/delete）
    g++ -O2 -std=c++20 -Ithird_party/mimalloc/include -c src/ext/mimalloc_override.cpp -o build/mimalloc_override.o
    ar rcs build/libmimalloc.a build/mimalloc_impl.o build/mimalloc_override.o
    # 仓内可重编译源码：强制 include 上游 mimalloc-override.h（先标准头、后宏）
    g++ ... -include src/ext/mimalloc_force_include.h ...

上游 `alloc-override.c` 的静态符号覆盖以 `#if defined(MI_MALLOC_OVERRIDE) && !defined(_DLL)`
门控，MinGW 恒定义 `_DLL`，因此不能作为静态符号覆盖使用。当前形态：

- **仓内核心源码/可执行/示例**：编译期 `-include src/ext/mimalloc_force_include.h`，引入上游
  `mimalloc-override.h` 处理 `_aligned_*/_msize/reallocarray` 等扩展名；标准五个标识符
  （`malloc/calloc/realloc/free/strdup`）保留给适配 TU——仓内代码可能释放 CRT 私有堆
  指针，且第三方头/结构体存在同名成员（yyjson 的 `alc.malloc` 等），不能盲目宏改写。
- **内置 C 库 yyjson/miniz/libmpdec**：与可执行同链，编译期 `-include
  src/ext/mimalloc_force_include_c.h`；标准五个标识符同样交给适配 TU，分配仍走 mimalloc。
- **静态 libstdc++/第三方静态库**：未重编译，仍调用全局 `malloc/free/...`；适配 TU 用 `mi_*`
  提供这些符号，外来 CRT 指针回落到 CRT 的 `free/realloc`（`GetProcAddress` 取实址防递归）。
- **插件 `.pil`**：不链接 mimalloc、不加强制 include，继续使用自身 CRT。
- 该库**不并入** `libpylua.a`：是否引入由链接方决定。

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

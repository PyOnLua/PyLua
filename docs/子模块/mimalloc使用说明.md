# mimalloc 使用说明

> 组件：vendored **mimalloc 3.7.2** 全进程分配器覆盖库（非 Python 模块，无脚本层 API）
> 上游源码：`third_party/mimalloc/`（上游 v3.7.2 原样，MIT）
> 仓内适配：`src/ext/mimalloc_override.cpp`、`src/ext/mimalloc_force_include.h`、`src/ext/mimalloc_force_include_c.h`
> 构建产物：`build/libmimalloc.a`（`MIMALLOC=1` 时）；`build/embed-kit/lib/libmimalloc.a`（随包）
> 回归用例：`tests/test_all.cpp` 的 `allocator_backend`
> 相关：[GC内存管理机制](../GC内存管理机制.md) §2.1、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[`third_party/mimalloc/README.md`](../../third_party/mimalloc/README.md)

---

## 1. 定位与设计

### 1.1 为什么是“外部静态库 + 全量覆盖”

mimalloc 是 Microsoft Research 的通用内存分配器，特点是线程本地堆、低碎片、低延迟和可观测性。在 PyOnLua 中它不是“只替换 VM 的 GC 分配器”，而是**可选的全进程分配器覆盖**：

- 编成**独立静态库** `build/libmimalloc.a`，不并入 `libpylua.a`；
- 链接该库的可执行文件/动态库/示例中，`malloc/calloc/realloc/free/strdup` 与 C++ `operator new/delete`（含 aligned/nothrow/sized 版本）全部转到 mimalloc；
- `libpylua.a` 本身对 mimalloc **零依赖**：不链接 `libmimalloc.a` 时仍使用系统 CRT/系统堆；
- 是否启用由构建方决定，PyOnLua 的 `release` 档默认启用，其它档默认关闭（见 §2）。

这样设计的原因：

1. **分配器是宿主级策略**：脚本 VM、GC 对象、容器载荷、`std::string`/`std::vector`、内置 C 库（yyjson/miniz/libmpdec）以及宿主静态链接代码若混用两套堆，容易出现跨堆释放；全量覆盖保持同源。
2. **不能依赖上游的静态覆盖实现**：上游 `alloc-override.c` 的静态符号覆盖以 `#if defined(MI_MALLOC_OVERRIDE) && !defined(_DLL)` 门控，MinGW 的 `_mingw.h` 恒定义 `_DLL`，直接使用会编译出“没有任何 malloc/free 导出”的库。因此仓内采用“上游单 TU 实现 + 仓内适配 TU + 编译期强制 include 头”的组合。
3. **Windows 存在 CRT 私有堆指针**：`_getcwd(NULL)`、`_fullpath(NULL)`、`_strdup` 等由 CRT 内部返回的内存，可能被静态 libstdc++ 通过全局 `free` 释放；直接交给 `mi_free` 会跨堆损坏。适配层必须做归属判定并回落 CRT。
4. **不能盲目宏改写标准五个标识符**：第三方头/结构体中存在名为 `malloc/free/realloc` 的成员（例如 yyjson 的 `alc.malloc`），函数式宏会误改写这些成员名；同时 `free/realloc` 需要保留外来指针回落逻辑。

### 1.2 分层结构

```text
仓内核心源码 / CLI / tests / examples
  │  编译期 -include src/ext/mimalloc_force_include.h
  │  （先标准头，再上游 mimalloc-override.h；撤销标准五个宏，
  │    保留 _aligned_*/_msize 等扩展名改写）
  ▼
内置 C 库 yyjson / miniz / libmpdec
  │  编译期 -include src/ext/mimalloc_force_include_c.h
  │  （同法撤销标准五个宏，扩展名由上游头处理）
  ▼
静态 libstdc++ / 未重编译第三方静态库
  │  仍调用全局 malloc/calloc/realloc/free/strdup 符号
  ▼
build/libmimalloc.a
  ├─ mimalloc_impl.o     third_party/mimalloc/src/static.c（C11, -DNDEBUG）
  │                     上游 mi_* 实现；不定义 MI_MALLOC_OVERRIDE
  └─ mimalloc_override.o src/ext/mimalloc_override.cpp（C++20）
                        导出全局 C 分配符号 + C++ operator new/delete
                        外来指针回落 CRT/libc
  ▼
mimalloc 3.7.2 线程本地堆
  │  非 mimalloc 区域指针（CRT 私有堆 / 系统库）
  ▼
Windows CRT（msvcrt / ucrtbase）或 glibc（__libc_free / __libc_realloc）
```

- **上游实现层**：`third_party/mimalloc/src/static.c` 是上游的单 TU 聚合入口，编译为 `mimalloc_impl.o`；使用 `-DNDEBUG` 构建普通形态（上游 debug 版在短命多线程负载下可能触发 `after process done … reused thread id` 断言）。
- **编译期改写层**：`mimalloc_force_include.h` / `mimalloc_force_include_c.h` 引入上游 `mimalloc-override.h`，负责 `_aligned_malloc/_aligned_free/_msize/reallocarray` 等扩展名；标准 `malloc/calloc/realloc/free/strdup` 宏被撤销，统一交给链接期适配 TU。
- **符号适配层**：`mimalloc_override.cpp` 导出全局符号并实现跨堆回落；同时提供 C++ 全局 `operator new/delete` 全部常用重载。
- **插件边界**：`.pil` 插件是独立编译的 DLL/共享库，**不**强制 include mimalloc 头、**不**链接 `libmimalloc.a`，继续使用自身 CRT；与核心交换的缓冲经 pyl API 管理。

### 1.3 上游来源与校验

| 项目 | 值 |
|---|---|
| 上游版本 | mimalloc **v3.7.2**（`MI_MALLOC_VERSION 30702`） |
| 官方源码包 | `https://github.com/microsoft/mimalloc/releases/download/v3.7.2/mimalloc-v3.7.2-source.tar.gz` |
| tarball SHA256 | `8be39ceb19198426d24cb9acaa42a79059c6e2d61098836e83e331bf99b3d696` |
| 解包提交 | `d152301e379fd5040408a9a1f60b4b0db9811ab4` |
| 许可证 | MIT（`third_party/mimalloc/LICENSE`） |
| 目录内容 | `include/`、`src/`、`LICENSE` 原样；`MANIFEST.sha256` 完整性清单；仓内 `README.md` |

**零改动纪律**：上游文件未做任何修改；构建适配只在仓内 `src/ext/mimalloc_override.cpp` 与两个强制 include 头中。

**构建期校验**：

- `build.sh` 在 `MIMALLOC=1` 时执行 `sha256sum -c MANIFEST.sha256 --quiet`，任一文件不匹配直接 `FATAL: mimalloc vendored tree checksum mismatch` 退出；
- CMake 的 `PYL_USE_MIMALLOC=ON` 分支额外校验 `src/static.c` 与 `include/mimalloc.h` 两个关键文件的 SHA256。

### 1.4 适配层关键行为

#### 1.4.1 为什么保留标准五个符号给适配 TU

- `free`/`realloc` 需要判断指针是否在 mimalloc 堆内；若在 CRT 私有堆，必须回落 CRT，否则跨堆释放会崩溃或损坏堆。
- `malloc`/`calloc`/`strdup` 与第三方结构体成员同名，宏改写会破坏成员访问。
- 适配 TU 的 `malloc/calloc/strdup` 直接调用 `mi_malloc/mi_calloc/mi_strdup`，所以标准符号的语义仍然是 mimalloc。

#### 1.4.2 跨堆回落

`free_any(void *p)` 是所有 C `free` 与 C++ `operator delete` 的共同入口：

1. `p == nullptr` 直接返回；
2. `mi_is_in_heap_region(p)` 为真 → `mi_free(p)`（对齐释放走 `mi_free_aligned`）；
3. 否则回落外来 CRT/libc：
   - **Windows**：`crt_alloc()` 惰性按编译期 CRT 型号顺序在已加载模块中查找 `free`/`realloc` 实址（`GetProcAddress` 绕过本 TU 同名导出，避免递归）。MinGW 默认非 UCRT 链优先 `msvcrt.dll`/`msvcrtd.dll`，MSVC Debug 优先 `ucrtbased.dll`，其余优先 `ucrtbase.dll`；
   - **POSIX/glibc**：`__libc_free` / `__libc_realloc`；
   - **其它 POSIX**：没有安全回落入口时宁可泄漏也不交给 `mi_free`，避免跨堆崩溃。

其它外来指针相关入口：

- `realloc(p, n)`：`p == nullptr` 走 `mi_malloc`；mimalloc 指针走 `mi_realloc`；外来指针回落 CRT/glibc `realloc`；
- POSIX 扩展符号（非 Windows）：`posix_memalign`、`aligned_alloc`、`memalign`、`valloc`、`pvalloc`、`reallocarray`、`malloc_usable_size`、`cfree`；
- `reallocarray` 先做 `count * size` 溢出检查（溢出置 `errno = ENOMEM` 并返回 `nullptr`），再转调本 TU 的 `realloc` 以复用外来指针回落；
- `malloc_usable_size` 仅对 mimalloc 指针调用 `mi_malloc_usable_size`，外来指针安全返回 `0`。

#### 1.4.3 C++ `operator new/delete`

适配 TU **没有**直接 include 上游 `mimalloc-new-delete.h`：其 `operator new` 调 C 版 `mi_new`，在 C 编译的 `static.c` 中 OOM 会 `abort()`，不符合 C++ `new` 契约。仓内自写全部常用重载：

- `operator new/new[]`（普通、`nothrow`、`align_val_t`、`align_val_t + nothrow`）；
- `operator delete/delete[]`（普通、`sized`、`nothrow`、`align_val_t`、`sized + align_val_t`、`align_val_t + nothrow`）。

分配逻辑先调用 `mi_malloc` / `mi_malloc_aligned`（请求 0 字节时按 1 字节处理），失败时循环调用 `std::get_new_handler()`；没有 handler 时抛 `std::bad_alloc`，`nothrow` 版本捕获后返回 `nullptr`。删除路径统一走 `free_any` 或对齐版 `mi_free_aligned` + 外来回落。

---

## 2. 启用与构建

### 2.1 `build.sh` 开关与默认策略

`MIMALLOC` 只接受 `0` 或 `1`；未显式设置时按构建档位取默认：

| 命令 | 默认 `MIMALLOC` | 说明 |
|---|---:|---|
| `./build.sh` | `1` | 无参等价 `release` |
| `./build.sh release` | `1` | 发布构建默认启用 mimalloc |
| `./build.sh release embed` | `1` | `MODE=release` 同样默认启用 |
| `MIMALLOC=0 ./build.sh release` | `0` | 显式关闭 |
| `./build.sh debug` | `0` | 调试构建默认系统堆 |
| `./build.sh apicheck` / `trace` / `check` / `mm` / `mm-apicheck` | `0` | 其它档位默认关闭 |
| `MIMALLOC=1 ./build.sh debug` | `1` | 任意档位可显式开启 |

非法值（如 `MIMALLOC=2`）直接打印用法并退出。启用时构建头会带 `mimalloc 3.7.2`：

```text
== PyLua build (release, clang++; yyjson 0.13.0, miniz 3.1.2, mimalloc 3.7.2) ==
```

构建步骤（`build.sh` 的 mimalloc 段）：

```bash
# 校验 vendored 树完整性
(cd third_party/mimalloc && sha256sum -c MANIFEST.sha256 --quiet)

# 上游单 TU 实现（C11；普通形态，不带 MI_MALLOC_OVERRIDE）
$CC -O2 -fPIC -std=c11 -DNDEBUG -Ithird_party/mimalloc/include \
    -c third_party/mimalloc/src/static.c -o build/mimalloc_impl.o

# 仓内适配 TU（C++20）
$CXX -O2 -fPIC -std=c++20 -Ithird_party/mimalloc/include \
     -c src/ext/mimalloc_override.cpp -o build/mimalloc_override.o

# 独立静态库（不并入 libpylua.a）
$AR rcs build/libmimalloc.a build/mimalloc_impl.o build/mimalloc_override.o
```

链接与产物：

- `build/pylua`、`build/pyluac`、`build/tests` 追加 `build/libmimalloc.a`；
- `build/pylua.dll` / `build/libpylua.so` 在 `MIMALLOC=1` 时也链接 `libmimalloc.a`（覆盖只作用于该动态库内部）；
- 嵌入示例 `build/*_demo` 在 `MIMALLOC=1` 时追加 `build/libmimalloc.a`；
- `build/libpylua.a` **不包含** `libmimalloc.a`；`build/embed-kit/lib/libmimalloc.a` 仅在 `MIMALLOC=1` 时随包复制；
- `src/ext/mimalloc_override.cpp` 会从核心对象集合中排除（`build.sh` 的 `find ... ! -name mimalloc_override.cpp`；CMake 的 `list(REMOVE_ITEM ...)`），避免被编进 `pylua_core`。

### 2.2 CMake

CMake 侧提供独立选项，**默认 OFF**：

```bash
cmake -S . -B build-cmake -DPYL_USE_MIMALLOC=ON
```

- 选项：`option(PYL_USE_MIMALLOC "Link vendored mimalloc 3.7.2 as whole-process allocator override" OFF)`；
- 目标：`mimalloc_override`（STATIC，包含 `third_party/mimalloc/src/static.c` 与 `src/ext/mimalloc_override.cpp`），设置 `POSITION_INDEPENDENT_CODE ON`、`NDEBUG`、`PYL_USE_MIMALLOC=1`；
- `pylua_core`、`pylua_shared`、`pylua`、`pyluac`、`pyltests` 与嵌入示例通过 `pyl_mimalloc_force_include()` 获得 include 路径与 `-include src/ext/mimalloc_force_include.h`；`yyjson`/`miniz`/`libmpdec` 使用 `mimalloc_force_include_c.h`；
- 只有 `PYL_USE_MIMALLOC=ON` 时这些目标才链接 `mimalloc_override`；
- 强制 include 的 `-include` 仅在非 MSVC 分支启用（仓库整体暂不支持 MSVC）。

注意：`build.sh` 的 `release` 默认启用，而 CMake 默认 OFF；两者需显式对齐（需要 mimalloc 时加 `-DPYL_USE_MIMALLOC=ON`）。

### 2.3 宿主嵌入与静态链接

`build/libpylua.a` 本身不依赖 mimalloc；宿主是否启用由链接命令决定：

- **静态链接启用**：把 `libmimalloc.a` 追加在 `libpylua.a` 之后即可（同时会覆盖宿主自身与静态 libstdc++ 的全局分配）：

```bash
clang++ -std=c++20 my_app.cpp -Iinclude lib/libpylua.a lib/libmimalloc.a \
        -lws2_32 -static-libgcc -static-libstdc++
```

  （POSIX 去掉 `-lws2_32` 与 `-static-*`。）

- **不链接**：保持系统 CRT 堆，行为与未启用 mimalloc 的普通构建一致；
- **动态库 `pylua.dll` / `libpylua.so`**：`MIMALLOC=1` 时覆盖只作用于 DLL/SO 内部；宿主进程若也要全量覆盖，请改用静态链接（不要同时混用“已内含覆盖的动态库”和“宿主再静态链接一份 mimalloc”，否则可能形成两套 mimalloc 实例/两套堆边界）；
- **自定义 VM 分配器**：宿主通过 `vm_create(alloc_fn, ud)` 传入的分配器仍然优先；只有缺省分配路径（以及 GC 对象/容器载荷走 `vm.alloc_fn` 的路径）才会落到全局 mimalloc。

`embed-kit` 在 `MIMALLOC=1` 构建时自带 `lib/libmimalloc.a` 并在 `README.md` 的静态链接示例中追加它；不链接时 `libpylua.a` 仍走系统 CRT 堆。

---

## 3. 运行时行为与边界

### 3.1 覆盖范围

**被覆盖：**

1. 可执行文件 `pylua` / `pyluac` / `tests` 与其静态链接的核心对象；
2. `libpylua.a` 中拉入的对象（由宿主链接 `libmimalloc.a` 时）；
3. 静态链接的 libstdc++（MinGW 的 `-static-libstdc++`）与未重编译的第三方静态库的全局分配符号；
4. 内置 C 库 `yyjson` / `miniz` / `libmpdec`（与核心同链，经 `mimalloc_force_include_c.h`）；
5. VM 缺省分配器：GC 对象与容器载荷通过 `vm.alloc_fn`（缺省 `realloc/free`）分配，启用后即 mimalloc；`std::string` / `std::vector` / `std::filesystem` 等也同源；
6. `strdup`（zip 等路径依赖同源释放）。

**不被覆盖：**

1. 系统 DLL/共享库（`msvcrt`、`ws2_32`、`libstdc++` 动态库等）内部堆：其内部申请/释放自洽，不介入；
2. 插件 `.pil`：独立 DLL，不继承覆盖，仍用自身 CRT；
3. 宿主通过 `vm_create(alloc_fn, ud)` 显式指定的分配器：优先于全局 mimalloc；
4. 外来 CRT 私有堆内存：由适配层判定后回落 CRT，不转为 mimalloc 管理。

### 3.2 性能与观测

- 每次 `free`/`delete` 先做一次 `mi_is_in_heap_region(p)` 区域判定；仅外来指针才走惰性 CRT 入口查找。正常 mimalloc 指针路径没有额外的跨库调用。
- 上游 mimalloc 的运行时环境变量仍然生效。当前仓内没有脚本层 API 或 `gc.stats` 字段暴露 mimalloc 统计；最直接的观测方式是在进程退出时打印统计：

```bash
set "MIMALLOC_SHOW_STATS=1"
build\pylua.exe -c "print(1)"
```

输出会在程序结果之后打印 mimalloc 的 `blocks / pages / arenas / process` 统计表（数值随运行变化）；例如统计中可见 `allocated`、`freed`、`peak`、`current`、`arenas`、`threads`、`peak rss` 等字段。

需要确认覆盖库已生效或查看当前选项时，可使用 `MIMALLOC_VERBOSE=1`：

```bash
set "MIMALLOC_VERBOSE=1"
build\pylua.exe -c "print(1)"
```

启动时会打印 `mimalloc: process init: ...`、版本 `v3.7.2` 与全部 option 当前值，退出时附带统计。其它上游 `MIMALLOC_*` 选项（如 `MIMALLOC_PURGE_DELAY` 等）按 vendored 3.7.2 的 `src/util/options.c` 定义生效，仓内不做额外包装。

### 3.3 线程与 OOM

- **线程模型**：mimalloc 自身支持多线程，PyOnLua 每个 OS 线程持有独立 VM；启用覆盖后各线程的分配走 mimalloc 的线程本地堆，不改变 PyOnLua 的“每线程独立 VM、不共享堆”模型。
- **OOM**：
  - C 分配入口（`malloc/calloc/realloc` 等）遵循 C 语义返回 `NULL`；
  - C++ `operator new` 遵循 `std::get_new_handler()` / `std::bad_alloc` 契约（不会因 `mi_new` 的 C 版 OOM 行为直接 `abort()`）；
  - 引擎侧分配失败仍按既有 GC/VM 路径转为 `MemoryError` 或 fail-stop（详见[GC内存管理机制](../GC内存管理机制.md) §2.1）。
- **调试版**：仓内构建始终以 `-DNDEBUG` 编译上游 `static.c`；不要把上游 debug 断言版直接替换进生产构建。

---

## 4. 构建、验证与排错

### 4.1 常用构建与回归命令

```bash
# 默认发布构建（release 默认 MIMALLOC=1）
./build.sh release

# 关闭 mimalloc 对照
MIMALLOC=0 ./build.sh release

# 其它档位显式开启
MIMALLOC=1 ./build.sh debug

# 验证分配器覆盖（当前 release 构建）
build\tests.exe allocator_backend
```

`allocator_backend` 用例（`tests/test_all.cpp`）在链接 mimalloc 时断言：

- `malloc`、`new[]`、`std::vector`（1 MiB）、`std::string`（1 MiB）、`strdup` 返回的指针均满足 `mi_is_in_heap_region`；
- `vm_create()` 初栈：OS 预留栈（`os_reserved`）或 mimalloc 区域；回退分配路径（`stack_os=0`）必须落在 mimalloc；
- `std::filesystem::current_path` 的 CRT 临时缓冲经全局 `free` 回落释放不崩溃。

当前 Windows 构建实测：

```text
[t] allocator_backend...
[alloc] enter
[alloc] done
== tests: 8 passed, 0 failed, 0 skipped ==
```

未链接 mimalloc 的构建仍运行同名用例，只打印 `[alloc] default build (no override)`。

### 4.2 排错清单

| 现象 | 可能原因 | 处理 |
|---|---|---|
| 构建头没有 `mimalloc 3.7.2` | 当前档位默认关闭，或显式 `MIMALLOC=0` | `MIMALLOC=1 ./build.sh ...`，或使用 `release` |
| 链接时报 `malloc/free` 重复定义 | 把 `libmimalloc.a` 链接进了本身已内含覆盖的动态库/目标，或把 `mimalloc_override.cpp` 误编进核心 | 静态链接时只追加一次 `libmimalloc.a`；检查 `src/ext/mimalloc_override.cpp` 的排除规则 |
| `MIMALLOC=1` 构建启动即失败 | vendored 树校验失败 | 不要修改 `third_party/mimalloc` 下文件；重新获取对应版本源码 |
| Windows 下外来指针释放崩溃 | CRT 混用（进程同时加载 `msvcrt.dll` 与 `ucrtbase.dll`）或编译期 CRT 型号不匹配 | 见 §5；统一工具链/CRT，避免混用两套 CRT 堆 |
| 插件 `.pil` 分配/释放异常 | 插件不继承 mimalloc 覆盖，跨模块交换裸指针 | 插件继续用自身 CRT；跨边界缓冲走 pyl API 管理 |
| 自定义分配器未生效 | 宿主显式 `vm_create(alloc_fn, ud)`，或链接了 `libmimalloc.a` 但宿主代码未走全局符号 | 自定义分配器优先于全局 mimalloc；确认宿主链接顺序与是否真的链接了覆盖库 |
| `std::aligned_alloc` 编译异常 | 上游 `mimalloc-override.h` 宏改写了 C++ 标准库声明 | 仓内强制 include 头已在 C++ TU 中 `#undef aligned_alloc`；自定义构建请复用 `mimalloc_force_include.h` |

---

## 5. 限制与已知问题

1. **上游静态覆盖在 MinGW 不可用**：`alloc-override.c` 以 `!defined(_DLL)` 门控，MinGW 恒定义 `_DLL`；仓内用适配 TU + 强制 include 头解决，不要改用上游 `MI_MALLOC_OVERRIDE` 直接编 `static.c`。
2. **Windows 多 CRT 混用**：进程若同时加载 `msvcrt.dll` 与 `ucrtbase.dll`，单 CRT 缓存不足以可靠判断外来指针归属；`crt_alloc` 按编译期 CRT 型号顺序取首个模块，跨 CRT 释放仍可能损坏堆。这是 Windows 链接/CRT 策略边界，已记入[已知问题](../已知问题.md)。
3. **POSIX 回落分支未在本机实际编译运行**：当前主要验证环境为 Windows/MinGW；glibc 外来指针回落走 `__libc_free`/`__libc_realloc`，非 glibc 平台没有安全回落入口时选择泄漏而非跨堆释放。部署到 POSIX 前应重新构建并验证。
4. **系统共享库与插件边界**：系统 DLL/共享库内部堆自洽；`.pil` 插件独立编译、不继承覆盖，与核心交换的缓冲需经 pyl API 管理。
5. **`libpylua.a` 不内嵌 mimalloc**：`MIMALLOC=1` 构建出的 `libpylua.a` 与普通构建的静态库相同；宿主需自行追加 `libmimalloc.a`（embed-kit 随包提供）。动态库 `pylua.dll`/`libpylua.so` 的覆盖只作用于库内部。
6. **CMake 默认 OFF**：与 `build.sh` 的 `release` 默认 ON 不一致；使用 CMake 时需显式 `-DPYL_USE_MIMALLOC=ON`。CMake 只校验 `static.c` 与 `mimalloc.h` 的 SHA256，不执行完整 `MANIFEST.sha256` 校验。
7. **没有脚本 API/统计接口**：mimalloc 是构建期链接选项，不是可 `import` 的 Python 模块；`gc.stats()` 不包含 mimalloc 统计。需要观测时使用上游环境变量（如 `MIMALLOC_SHOW_STATS=1`）或在宿主 C++ 侧直接调用 mimalloc API。
8. **`MIMALLOC` 开关是构建期的**：切换后必须重新构建并重新链接；不能仅靠运行时环境变量在系统堆与 mimalloc 之间切换。
9. **线程局部堆与调试版**：上游 debug 版在短命多线程负载下可能断言，仓内固定 `-DNDEBUG` 编译；不要自行去掉。
10. **第三方静态库/对象若自带旧分配器实现**：只有调用全局 `malloc/free/new/delete` 符号的代码才会被覆盖；直接使用自有分配器的库不受影响。

---

## 6. 相关文档与源码

- [GC内存管理机制](../GC内存管理机制.md) §1.5/§2.1：GC 分配器后端、`vm.alloc_fn` 与同源覆盖关系
- [已知问题](../已知问题.md)：mimalloc 回落边界条目
- [嵌入指南](../嵌入指南.md)：`libpylua.a` / `pylua.dll` 与 embed-kit 分发
- [`third_party/mimalloc/README.md`](../../third_party/mimalloc/README.md)：vendored 来源、构建形态、生效边界与实证记录
- 源码：`third_party/mimalloc/`、`src/ext/mimalloc_override.cpp`、`src/ext/mimalloc_force_include.h`、`src/ext/mimalloc_force_include_c.h`
- 构建：`build.sh` 的 mimalloc 段、`CMakeLists.txt` 的 `PYL_USE_MIMALLOC`
- 回归：`tests/test_all.cpp` 的 `test_allocator_backend`

# build.sh 编译环境依赖、命令参数和使用说明

> 脚本：仓库根目录 `build.sh`（Bash 脚本，`set -e` / `set -o pipefail`）
> 职责：构建 `pylua` / `pyluac` / `tests`、`libpylua.a` / `pylua.dll`（POSIX `libpylua.so`）、`embed-kit`、标准库 `.pil` 插件与嵌入示例门禁
> 相关：[使用说明](使用说明.md)、[embed 全内置打包使用说明](embed全内置打包使用说明.md)、[mimalloc 使用说明](子模块/mimalloc使用说明.md)、[嵌入指南](嵌入指南.md)、[插件开发](插件开发.md)、[已知问题](已知问题.md)

---

## 1. 快速概览

```bash
./build.sh                           # 默认 release（-O2；默认文件装载 stdlib；release 默认启用 mimalloc）
./build.sh debug                     # 调试构建（-O0 -g -DPYLUA_DEBUG）
./build.sh release embed             # 发布构建 + 内嵌脚本标准库
PIL=all ./build.sh release           # 强制重建全部 .pil 插件
MIMALLOC=0 ./build.sh release        # 关闭 mimalloc
./build.sh check                     # 静态门禁（不编译）
./build.sh mm                        # 下一代内存子系统 M0 冒烟（只编 src/mm + mm_smoke）
```

`build.sh` 是**仓库内唯一的正式构建入口**（CMake 为并行构建描述，功能不等价；`build.sh` 不依赖 CMake/make）。脚本开头会 `cd "$(dirname "$0")"`，因此可以在任意目录调用，但**所有相对路径都以仓库根为基准**（`stdlib/`、`third_party/`、`tools/`、`src/` 等）。

---

## 2. 编译环境与依赖

### 2.1 操作系统与 Shell

| 项目 | 要求/说明 |
|---|---|
| Shell | Bash（Windows 使用 Git Bash / MSYS2；脚本使用 `set -e`、`pipefail`、`$(...)`、数组/函数等 Bash 语法） |
| 平台 | Windows MinGW-w64（已验证 `llvm-mingw` UCRT Clang）与 Linux/macOS（POSIX 分支） |
| 核心编译器 | 支持 C++20 的 GCC 12+ 或 Clang 15+；**MSVC 不支持内核/CLI/库构建**（仅第三方插件可用 `cl`，不属于 `build.sh` 路径） |
| 架构 | x86_64 为主要验证目标；libmpdec 支持 x86_64/aarch64/riscv64/ppc64 宏；`_ctypes.pil` 的 vendored libffi 仅含 x86_64 后端，非 x86_64 干净构建 `_ctypes.pil` 会报 `FATAL: vendored third_party/libffi only includes x86_64 backend` |
| 基础命令 | `find`、`sha256sum`、`grep`、`sort`、`cut`、`tr`、`cp`、`mv`、`rm`、`mkdir`、`basename`、`dirname` 等 POSIX 工具（Git Bash/MSYS 自带）；Windows 上 `cygpath` 可选（存在时用于转换 `LLVM_MINGW_HOME`） |

### 2.2 编译器/归档器

| 环境变量/工具 | 默认 | 说明 |
|---|---|---|
| `CXX` | `clang++` | C++ 编译器（核心、CLI、测试、插件 C++ 核、示例） |
| `CC` | `clang` | C 编译器（vendored C 库、C 插件源、部分第三方对象） |
| `AR` | `llvm-ar`（找不到则回退 `ar`） | 静态库归档器（`libpylua.a`、`libmimalloc.a`） |
| `LLVM_MINGW_HOME` | `/d/Tools/llvm-mingw-20261215-ucrt-x86_64` | 若 `PATH` 中找不到 `clang++` 且 `$LLVM_MINGW_HOME/bin` 存在，脚本自动把其 `bin` 前置到 `PATH`；有 `cygpath` 时先转换路径 |
| `PATH` | 环境 PATH | 编译器、Python、POSIX 工具的实际查找位置；也可直接 `CXX=/path/to/g++ CC=/path/to/gcc AR=ar ./build.sh release` |

- 当 `CXX` 为 Clang 时（`$CXX --version` 含 `clang`），脚本会**清除** `C_INCLUDE_PATH`、`CPLUS_INCLUDE_PATH`、`CPATH`、`LIBRARY_PATH`，避免 Clang 误收外部头/库路径；GCC 不会清除。
- `build.sh` **不读取外部 `CXXFLAGS` / `CFLAGS`**：编译选项由脚本按 `MODE` 统一生成（如需定制请改脚本或通过 `CXX`/`CC` 指定工具链）。

### 2.3 Python 与脚本工具依赖

| 用途 | 要求 | 说明 |
|---|---|---|
| `embed` 构建 | Python 3（默认命令 `python`，可用 `PY` 覆盖） | 运行 `tools/embed_stdlib.py gen` 生成 `src/runtime/prelude_src.inc`；**普通构建不需要 Python** |
| `check` 静态门禁 | Python 3（脚本中直接调用 `python`，**不使用 `PY`**） | 运行 `tools/trav_check.py`、`pin_check.py`、`reentry_ptr_check.py`、`safepoint_check.py`、`check_ptr_hygiene.py`、`r16_r17_controls.py`、`r26_barrier_controls.py`；`check` 最后一项还需要已构建的 `build/pylua(.exe)` |
| 其它模式 | 无 | `release`/`debug`/`apicheck`/`trace`/`mm`/`mm-apicheck` 不依赖 Python |

### 2.4 内置/第三方依赖（vendored，离线构建）

构建不联网下载依赖；`third_party/` 下源码随仓库检入，构建期校验：

| 依赖 | 用途 | 校验方式 |
|---|---|---|
| `yyjson 0.13.0` | JSON 内核 `_json` | `yyjson.c` / `yyjson.h` 固定 SHA256 比对 |
| `miniz 3.1.2` | zlib / gzip / zip / `.plz` | `miniz.c` / `miniz.h` 固定 SHA256 比对 |
| `libmpdec 2.5.1` | `decimal` / `_decimal` | `MANIFEST.sha256`（`sha256sum -c`） |
| `libffi 3.4.8` | `_ctypes.pil` | `MANIFEST.sha256`；仅含 x86_64 后端 |
| `hashlib`（MD5/SHA1/SHA224/SHA256/SHA384/SHA512） | `_hashlib.pil` 内置算法 | `MANIFEST.sha256` |
| `expat`（CPython 3.15.2 源） | `pyexpat.pil` | `MANIFEST.sha256` |
| `aes-gcm-siv 1.6.0` | `_aes_gcm_siv.pil` | `MANIFEST.sha256` |
| `hiredis 1.5.1` | `_redis.pil` | `MANIFEST.sha256` |
| `mimalloc 3.7.2` | 可选全进程分配器（`MIMALLOC=1`） | `MANIFEST.sha256`（仅启用时校验/构建） |

校验失败会打印 `FATAL: ... checksum mismatch` 并以非 0 退出；不要修改 `third_party/` 下的上游文件（适配代码只在 `src/ext/mimalloc_override.cpp` 等仓内文件）。

### 2.5 平台库与运行库

- **Windows/MinGW**：链接 `-lws2_32`；`_ssl.pil` 额外 `-lcrypt32`；可执行/插件使用 `-static-libgcc -static-libstdc++`（可执行另加 `-Wl,--stack,4194304`）；定义 `_WIN32_WINNT=0x0602`；动态库 `pylua.dll` 自含 CRT。
- **POSIX**：链接 `-lpthread`；`_hashlib`/`_ssl`/`_sqlite3`/`_psycopg`/`_mariadb`/`_mysqlclient` 等按需 `-ldl`/`-lpthread`；`_complex` 用 `-lm`。
- **可选运行库复制（存在才复制，缺失不阻止构建）**：
  - OpenSSL：`tools/openssl-win-3.5/<x64|arm64>/bin/libssl-3-*.dll`、`libcrypto-3-*.dll` → `build/Lib/`；
  - SQLite：`tools/sqlite3-win/<x64|arm64>/sqlite3.dll` → `build/Lib/`；
  - MariaDB：`tools/mariadb-win/<x64|arm64>/libmariadb.dll` 与 `plugin/` → `build/Lib/`；
  - PostgreSQL：`tools/postgresql-win/<x64|arm64>/libpq.dll`、`libintl-8.dll`、`libiconv-2.dll` → `build/Lib/`。
  - 这些目录不入库；Windows 下缺少对应 DLL 时 `.pil` 仍可编译，但运行期动态加载会失败；POSIX 使用系统安装的 OpenSSL/libsqlite3/libmariadb/libpq。

---

## 3. 命令语法与参数

```text
./build.sh [release|debug|apicheck|trace|check|mm|mm-apicheck] [embed]
```

| 位置 | 参数 | 说明 |
|---|---|---|
| `$1` | `MODE` | 构建档位，缺省 `release`；只接受 `release`、`debug`、`apicheck`、`trace`、`check`、`mm`、`mm-apicheck`；非法值打印 usage 并退出 |
| `$2` | `EMBED` | 仅接受空或 `embed`；`embed` = 内嵌脚本标准库；其它值报 usage |
| `$3` | — | 不允许额外参数（报 usage） |

**注意**：`embed` 是**第二参数**，不能写成 `./build.sh embed`（会被当成非法 `MODE`）；必须写 `./build.sh release embed` / `./build.sh debug embed` 等。

### 3.1 构建档位（`MODE`）

| 档位 | 编译选项（核心） | 行为/产物 |
|---|---|---|
| `release`（默认） | `-O2` | 完整构建；**默认 `MIMALLOC=1`** |
| `debug` | `-O0 -g -DPYLUA_DEBUG` | 调试构建；默认 `MIMALLOC=0` |
| `apicheck` | `-O1 -g -DPYLUA_APICHECK` | 栈协议/GC 不变式断言档 |
| `trace` | `-O1 -g -DPYLUA_APICHECK -DPYL_VM_TRACE` | 法证临时档（勿提交）；默认 `MIMALLOC=0` |
| `check` | 不编译 | 运行静态门禁（见 §5.1），退出码 0/1；需要 Python 与已构建的 `build/pylua(.exe)` |
| `mm` | `-O1 -g`（仅 `src/mm` + `src/simd`） | 只编 `tests/mm_smoke.cpp` → `build/mm_smoke.exe` 并运行；不构建 `pylua_core`/插件 |
| `mm-apicheck` | `-O1 -g -DPYLUA_APICHECK`（仅 `src/mm` + `src/simd`） | 同上，额外开启 APICHECK |

> `check`、`mm`、`mm-apicheck` 在脚本前段直接 `exit`，不会进入完整构建/embed 步骤；`embed` 参数在这些档位不生效（仍会先做参数/`MIMALLOC`/`PIL` 合法性校验）。

### 3.2 通用编译选项

脚本内部生成的 C++ 核心选项（不可通过外部 `CXXFLAGS` 覆盖）：

```text
-std=c++20 -fexceptions -DPYLUA_CPP_THROW=1 -fno-rtti
-Wall -Wextra -Wno-unused-parameter -Wno-unused-function
$OPT
```

- GCC 额外加 `-Wno-maybe-uninitialized -Wno-clobbered`（Clang 不加）。
- 插件 C++ 核使用 `-std=c++20 -fexceptions -fno-rtti -fPIC -Isrc $OPT`（`PIL_CXXFLAGS`）；Windows 加 `-D_WIN32_WINNT=0x0602 -static-libgcc -static-libstdc++`。
- 核心/CLI/测试/示例对象以 `-fPIC` 编译，兼顾静态库与动态库；`src/ext/` 下的插件源码不进入 `libpylua.a`，单独编译为 `.pil`。
- vendored C 库：yyjson/miniz `$CC $OPT -fPIC`；libmpdec `-std=c99 -DNDEBUG` + `CONFIG_64`/`ASM` 架构宏；hashlib/expat/aes-gcm-siv/hiredis 按各自 README 的 C 源集与宏编译后链接进对应 `.pil`。

---

## 4. 环境变量

| 变量 | 默认/取值 | 作用域 | 说明 |
|---|---|---|---|
| `CXX` | `clang++` | 全构建 | C++ 编译器命令/路径 |
| `CC` | `clang` | 全构建 | C 编译器命令/路径 |
| `AR` | `llvm-ar`（缺失回退 `ar`） | 全构建 | 归档器；`libpylua.a`/`libmimalloc.a` |
| `LLVM_MINGW_HOME` | `/d/Tools/llvm-mingw-20261215-ucrt-x86_64` | 全构建 | `PATH` 无 `clang++` 时自动把 `$LLVM_MINGW_HOME/bin` 前置 |
| `MIMALLOC` | `release` 默认 `1`；其它档位默认 `0`；只接受 `0`/`1` | 完整构建 | 是否构建/链接 mimalloc 3.7.2 全进程覆盖库；`MIMALLOC=0 ./build.sh release` 关闭，`MIMALLOC=1 ./build.sh debug` 开启；非法值报 usage |
| `PIL` | 空（增量：已存在即跳过）；`all`/`1`（全部强制）；`a,b`（点名强制） | 完整构建 | 控制外置 `.pil` 重建策略（见 §4.1）；`PIL` 名称须在 `PIL_KNOWN` 内，逗号分隔、无空格；非法/未知名 fail-fast |
| `PY` | `python` | 仅 `embed` 构建 | 运行 `tools/embed_stdlib.py gen` 的解释器；`check` 模式不使用 `PY`（直接调 `python`） |
| `EMBED_GEN_FLAGS` | 空 | 仅 `embed` 构建 | 追加传给 `tools/embed_stdlib.py gen` 的参数（典型：`--plc-only`）；按 shell 分词传入 |

**注意**：

- `build.sh` 内部会覆盖 `CXXFLAGS`/`CORE_CXXFLAGS`/`PIL_CXXFLAGS`，外部 `CXXFLAGS`/`CFLAGS` 不生效。
- 当编译器是 Clang 时，脚本会 `unset C_INCLUDE_PATH CPLUS_INCLUDE_PATH CPATH LIBRARY_PATH`。
- `PATH` 决定 `python`/`sha256sum`/`grep` 等工具与编译器的实际查找；Windows 上请使用 Git Bash（不要用 cmd 直接执行 `.sh`）。

### 4.1 `PIL` 增量策略

外置 `.pil` 目标清单（`PIL_KNOWN`）：

```text
_base64 _csv _socket _ctypes _complex _hashlib _ssl _sqlite3
_mariadb _mysqlclient _psycopg pyexpat _aes_gcm_siv _redis
testext testcxx badlayout
```

| `PIL` 值 | 行为 |
|---|---|
| 未设置/空 | 目标文件存在则跳过并打印 `== skip: ... ==`；缺失则生成 |
| `all` 或 `1` | 全部目标强制重新生成 |
| `_ctypes,testext` 等 | 点名的目标强制重新生成；未点名但缺失的仍生成；未点名且已存在的跳过；未知名立即 `FAIL: PIL='xxx' 不是已知 .pil 目标` |

- **跳过不比较时间戳**：改了 `src/ext/`、ABI 头（`src/pyl.h`/`src/host/pylua_ext.h`）或 `third_party/` 算法底座后，必须 `PIL=all` 或点名重建，否则继续用旧 `.pil`。
- `build/Lib/*.pil` 在每次构建重建 `build/Lib` 前会先移动到 `build/pil-cache/`，重建后放回，使“已存在即跳过”跨构建生效；`build/testext.pil`/`build/testcxx.pil`/`build/badlayout.pil` 位于 `build/` 根目录，不经过 `pil-cache`。
- `PIL` 不影响 `build/Lib/ctypes_demo.dll|so`（每次构建都会重新编译该测试靶）。

---

## 5. 各模式说明

### 5.1 `check` 静态门禁（不编译）

`./build.sh check` 依次运行：

1. `python tools/trav_check.py` — 代码/注释/规范类检查；
2. `python -X utf8 tools/pin_check.py --diff` — 根槽/局部值纪律（`keep` 硬门禁；PinGuard 源值重入后使用检查 diff 新增行）；
3. `python -X utf8 tools/reentry_ptr_check.py` — 重入后裸 GC 指针检查；
4. `python -X utf8 tools/safepoint_check.py` — `gc_check`/`gc_safepoint` 白名单；
5. `python tools/check_ptr_hygiene.py` — 释放后置空/alloc_fn 指针卫生；
6. `python -X utf8 tools/r16_r17_controls.py` — R16/R17 对照门禁；
7. `python -X utf8 tools/r26_barrier_controls.py` — R26 屏障对照门禁；
8. `getenv` 中文编码门禁：使用已有的 `build/pylua` 或 `build/pylua.exe` 执行 `-c` 脚本，验证 `PYLUA_CHK_CN='路径值测试'` 经 ACP→UTF-8 转码后与 `chr(...)` 期望一致。

特点：

- **不重新编译**；只运行 Python 工具与已有可执行体的运行期检查；任一失败立即退出 1。
- 需要 `python` 在 `PATH`（不是 `PY` 变量）；最后一项需要先完成过一次完整构建，否则 `FAIL: getenv 门禁缺少可执行 build/pylua(.exe)`。
- 即使 `MODE=check`，脚本仍先校验 `MODE`/`EMBED`/`MIMALLOC`/`PIL` 的合法性（例如非法 `PIL` 名会先报错）。

### 5.2 `mm` / `mm-apicheck`

只编译并运行下一代内存子系统冒烟：

```text
tests/mm_smoke.cpp + src/mm/*.cpp + src/simd/*.cpp
→ build/mm_smoke.exe（Windows/POSIX 均使用该文件名）
```

- `MM_OPT = -O1 -g`；`mm-apicheck` 追加 `-DPYLUA_APICHECK`；
- POSIX 额外链接 `-lpthread`；
- 不编译 `pylua_core`、不生成 `.pil`、不链接 mimalloc（即使 `MIMALLOC=1` 也在该分支前已退出）；
- 运行 `./build/mm_smoke.exe`，成功后打印 `== OK: mm smoke (<mode>) ==` 并退出 0；失败由 `set -e` 终止。

### 5.3 完整构建（`release`/`debug`/`apicheck`/`trace`）

完整构建按以下顺序执行（`set -e` 失败即停）：

1. **校验与准备**：参数、`MIMALLOC`、`PIL` 校验；`OPT` 档位选项；`check`/`mm` 分支提前退出。
2. **embed/清理**：
   - `embed`：`"${PY:-python}" tools/embed_stdlib.py gen $EMBED_GEN_FLAGS` 生成 `src/runtime/prelude_src.inc`；`CXXFLAGS += -DPYLUA_EMBED_STDLIB`；
   - 非 embed：若存在 `src/runtime/prelude_src.inc` 删除并提示；`find stdlib -name '*.plc' -delete` 清理全部脚本 `.plc`。
3. **目录与标准库准备**：`mkdir -p build build/tmp`；清空重建 `build/obj`；把 `build/Lib/*.pil` 暂存到 `build/pil-cache/`，重建 `build/Lib` 并复制 `stdlib/.`，再放回 `.pil` 缓存。
4. **vendored 依赖**：校验/编译 `yyjson`、`miniz`、`libmpdec`；若 `MIMALLOC=1`，校验/编译 mimalloc 并生成 `build/libmimalloc.a`。
5. **平台参数**：检测 `$CC -dumpmachine`，Windows 设置 `NET_LIBS=-lws2_32`、静态 CRT、4 MiB 栈、`_WIN32_WINNT`；POSIX 加 `-lpthread`。
6. **核心对象**：`SRC=$(find src -name '*.cpp' ! -path 'src/ext/*' | sort)` 逐个编译到 `build/obj/*.o`（含 `src/mm`，排除插件源）。
7. **`.pil` 插件**：按 `PIL` 策略依次构建 `build/Lib/_socket.pil`、`_ctypes.pil`、`_complex.pil`、`_base64.pil`、`_csv.pil`、`_hashlib.pil`、`_ssl.pil`、`_sqlite3.pil`、`_mariadb.pil`、`_mysqlclient.pil`、`_psycopg.pil`、`pyexpat.pil`、`_aes_gcm_siv.pil`、`_redis.pil`；按存在情况复制 OpenSSL/SQLite/MariaDB/PostgreSQL 运行库到 `build/Lib/`；编译 `build/Lib/ctypes_demo.dll|so`。
8. **可执行体**：链接 `build/pylua`、`build/pyluac`、`build/tests`（Windows 自动带 `.exe`）；链接 `build/libpylua.a`、`build/pylua.dll`（POSIX `build/libpylua.so`；Windows 另产 `build/libpylua.dll.a`）。
9. **脚本预编译 `.plc`**：用刚构建的 `pyluac` 把 `build/Lib/{_prelude,threads,serialize,collections,itertools,functools,asyncio}.pyl` 预编译为邻位 `.plc`（存在 `.pyl` 时）。
10. **`embed-kit`**：重建 `build/embed-kit/`：`include/{pyl.h,host/pylua_api.h,host/pylua_ext.h}`、`lib/libpylua.a`、`lib/pylua.dll`（或 `libpylua.so`）、Windows `libpylua.dll.a`、可选 `lib/libmimalloc.a`（`MIMALLOC=1`）、`stdlib/` 复制与 `_ctypes.pil`、`README.md`。
11. **嵌入示例门禁**：编译并运行 `examples/` 下 `embed_demo`、`stlconv_demo`、`trycall_demo`、`asyncio_embed_demo`、`asyncio_host_demo`、`vmcycle_demo`、`apiguard_demo`，输出须含 `OK`，否则构建失败。
12. **测试插件**：按 `PIL` 构建 `build/testext.pil`（C）、`build/testcxx.pil`（C++）、`build/badlayout.pil`（ABI 负例）。
13. **完成摘要**：打印 `== OK: pylua/pyluac/tests/testext.pil + ... + libpylua.a + <DYLIB> + embed-kit ==`。

### 5.4 `embed` 模式

`./build.sh <mode> embed`：

- 自动调用 `tools/embed_stdlib.py gen $EMBED_GEN_FLAGS` 生成 `src/runtime/prelude_src.inc`；
- 在核心编译选项加入 `-DPYLUA_EMBED_STDLIB`；
- 构建产物（`pylua`/`pyluac`/`tests`/`libpylua.a`/`pylua.dll`/`embed-kit`）带内嵌脚本标准库；外置 `.pil` 仍不内嵌；
- 非 embed 构建会删除 `.inc` 与 `stdlib/**/*.plc`；切换规则、纯字节码 `--plc-only`、名单登记与部署验证详见 [embed 全内置打包使用说明](embed全内置打包使用说明.md)。

### 5.5 `MIMALLOC` 模式

- `release` 默认 `MIMALLOC=1`；`debug`/`apicheck`/`trace`/`check`/`mm`/`mm-apicheck` 默认 `0`；
- `MIMALLOC=1` 时编译 `third_party/mimalloc/src/static.c`（`-DNDEBUG`）与 `src/ext/mimalloc_override.cpp` 为 `build/libmimalloc.a`，并链接到 `pylua`/`pyluac`/`tests`/`pylua.dll`/示例；**不并入 `libpylua.a`**，`embed-kit` 随包提供 `libmimalloc.a`；
- 对仓内核心/内置 C 库（yyjson/miniz/libmpdec）使用 `-include mimalloc_force_include*.h`；`.pil` 插件不链接 mimalloc；
- 详情、CRT 回落与边界见 [mimalloc 使用说明](子模块/mimalloc使用说明.md)。

---

## 6. 常用命令示例

```bash
# 1) 日常发布构建（release 默认启用 mimalloc；默认文件装载 stdlib）
./build.sh
./build.sh release

# 2) 调试 / 断言档
./build.sh debug
./build.sh apicheck
./build.sh trace                       # 临时法证档，勿提交

# 3) 静态门禁（需已有 build/pylua(.exe) 与 python）
./build.sh check

# 4) 内存子系统冒烟
./build.sh mm
./build.sh mm-apicheck

# 5) 外置 .pil 重建
PIL=all ./build.sh release             # 全部强制重建
PIL=_ctypes,testext ./build.sh release # 只点名重建（其余已存在则跳过）
PIL=1 ./build.sh release               # 等价于 all

# 6) 分配器开关
MIMALLOC=0 ./build.sh release          # 关闭 mimalloc
MIMALLOC=1 ./build.sh debug            # 其它档显式开启

# 7) 内嵌脚本标准库
./build.sh release embed
PY=python3 ./build.sh release embed
EMBED_GEN_FLAGS=--plc-only ./build.sh release embed   # 需先准备新鲜 .plc

# 8) 指定工具链
CXX=g++ CC=gcc AR=ar ./build.sh release
LLVM_MINGW_HOME=/d/Tools/llvm-mingw-20261215-ucrt-x86_64 ./build.sh release

# 9) 组合
PIL=all MIMALLOC=0 ./build.sh release
PIL=all ./build.sh release embed
```

**运行测试**（构建完成后）：

```bash
./build/pylua --test-suite tests/suite      # 脚本一致性套件
./build/tests                               # C++ 内核单元测试
./build/tests codec_tables                  # 指定白盒用例（示例）
```

---

## 7. 产物与目录说明

| 路径 | 说明 |
|---|---|
| `build/pylua`（Windows `build/pylua.exe`） | CLI 解释器/REPL/测试驱动 |
| `build/pyluac`（`.exe`） | 编译 `.plc`、反汇编、`-o` 输出 |
| `build/tests`（`.exe`） | C++ 内核单元测试 |
| `build/libpylua.a` | 静态库（不含 mimalloc；含 yyjson/miniz/libmpdec 对象） |
| `build/pylua.dll` / `build/libpylua.so`（Windows 另有 `build/libpylua.dll.a`） | 动态库 |
| `build/embed-kit/` | C++ 宿主嵌入包：`include/` + `lib/` + `stdlib/` + `_ctypes.pil` + `README.md` |
| `build/Lib/` | 运行期标准库副本（`stdlib/` 复制）与全部外置 `.pil`/运行库 DLL |
| `build/pil-cache/` | `build/Lib/*.pil` 跨构建暂存缓存 |
| `build/obj/` | 核心对象目录（每次构建清空重建） |
| `build/obj_mpdec/`、`obj_ffi/`、`obj_hashlib/`、`obj_expat/`、`obj_aes/`、`obj_hiredis/` | vendored 第三方 C 对象目录 |
| `build/testext.pil`、`build/testcxx.pil`、`build/badlayout.pil` | 测试插件（`PIL` 控制） |
| `build/embed_demo` 等 | 嵌入示例门禁产物 |
| `build/mm_smoke.exe` | `mm`/`mm-apicheck` 冒烟可执行体 |
| `src/runtime/prelude_src.inc` | 仅 embed 构建生成的临时内嵌表（不检入；普通构建删除） |

---

## 8. 故障排查

| 现象 | 原因/处理 |
|---|---|
| `usage: ./build.sh ...` | `MODE` 非法、`EMBED` 非空且不是 `embed`、或传了第三个参数；`embed` 必须作为第二参数（`./build.sh release embed`） |
| `usage: MIMALLOC=0|1 ...` | `MIMALLOC` 不是 `0`/`1` |
| `FAIL: PIL='xxx' 不是已知 .pil 目标` | `PIL` 拼写错误/含空格；使用 `PIL_KNOWN` 中的名字，逗号分隔、无空格 |
| `FATAL: ... checksum mismatch` | `third_party/` 文件被修改/损坏；恢复对应 vendored 文件，勿改动上游源码 |
| `FATAL: vendored third_party/libffi only includes x86_64 backend` | 非 x86_64 干净构建 `_ctypes.pil` 不支持；使用 x86_64 工具链或已有跳过缓存 |
| `clang++: command not found` | 未安装/未在 PATH；设置 `CXX`/`CC` 或 `LLVM_MINGW_HOME` |
| `python: command not found` | `embed` 或 `check` 需要 Python 3；`embed` 可用 `PY=/path/python`，`check` 需让 `python` 在 PATH |
| `check` 报 `getenv 门禁缺少可执行 build/pylua(.exe)` | 先完成一次完整构建再跑 `./build.sh check` |
| `embed` 报 `PYLUA_EMBED_STDLIB defined but src/runtime/prelude_src.inc is missing` | 宏已定义但 `.inc` 缺失；使用 `./build.sh release embed` 或先手工 `python tools/embed_stdlib.py gen` |
| `embed` 报 `--plc-only 但 ... .plc 缺失或陈旧` | 用 `./build/pyluac -o <x>.plc <x>.pyl` 生成新鲜 `.plc`（注意 `-o` 精确路径），再重建 |
| `embed` 报 `stdlib/ 存在未登记模块` / `PACKAGES 登记的包目录不存在` | 更新 `tools/embed_stdlib.py` 的 `LAZY`/`PACKAGES` 名单 |
| 改了 `src/ext/` 或 ABI 头但行为未变 | 默认 `.pil` 已存在即跳过；使用 `PIL=all` 或点名 `PIL=...` 重建 |
| 运行时报缺少 `_sqlite3.pil`/`sqlite3.dll` 等 | `.pil` 在 `build/Lib/`；Windows 还需按架构把 `tools/sqlite3-win/.../sqlite3.dll` 等运行库复制到 `build/Lib/`（构建时存在才会自动复制） |
| 嵌入示例门禁 `FAIL: example ...` | 某个 `examples/*.cpp` 编译/运行失败或输出不含 `OK`；按输出修复 |
| `mm` 失败 | 仅 `src/mm`/`src/simd`/`tests/mm_smoke.cpp` 编译或冒烟失败；检查对应源码/编译选项 |
| `release` 构建意外链接 mimalloc | `release` 默认 `MIMALLOC=1`；用 `MIMALLOC=0 ./build.sh release` 关闭；构建头会显示 `mimalloc 3.7.2` |
| `check` 中某个工具失败 | 按该工具输出修复；`check` 不编译，修复后需重新构建再跑 `check`（getenv 门禁用已有可执行体） |

---

## 9. 限制与注意事项

- **平台限制**：`build.sh` 面向 Bash + GCC/Clang 工具链；不支持 MSVC 作为核心编译器，也不支持 cmd.exe 直接执行。Windows 请用 Git Bash/MSYS；POSIX 分支已按 `$CC -dumpmachine` 分支处理，但主要验证环境为 Windows/MinGW（`llvm-mingw`）。
- **无外部下载**：构建完全离线依赖 `third_party/`；校验失败即失败，不会自动联网补依赖。
- **`PIL` 跳过不看时间戳**：这是有意策略（减少手册式构建耗时），但容易在改动插件源码/ABI 后误用旧 `.pil`；改动后必须 `PIL=all` 或点名。
- **构建清理范围**：普通构建会删除 `src/runtime/prelude_src.inc` 与 `stdlib/**/*.plc`；`build/obj` 每次清空；`build/Lib` 每次重建（仅 `.pil` 经 `build/pil-cache` 保留）。不要依赖 `stdlib/` 下手写的 `.plc` 跨普通构建存活。
- **`embed` 与 `check`/`mm`**：`check`/`mm` 在前段提前退出，`embed` 参数对它们不生效；`check` 使用 `python` 而非 `PY`。
- **运行库工具目录**：`tools/openssl-win-3.5`、`tools/sqlite3-win`、`tools/mariadb-win`、`tools/postgresql-win` 不在仓库内（或按环境提供）；缺失时对应 `.pil` 仍会构建，但运行期动态加载需要自行部署 DLL/系统库。
- **`build/Lib` 与 `embed`**：embed 构建仍会生成 `build/Lib`；直接运行 `build/pylua` 时普通模块优先命中文件，纯内嵌验证需把可执行体放到无 `Lib/` 的目录（详见 [embed 全内置打包使用说明](embed全内置打包使用说明.md)）。
- **ABI 变更**：修改 `src/pyl.h` / `src/host/pylua_ext.h` 或插件源码后必须重建所有受影响的 `.pil`（`PIL=all`），否则旧插件可能在运行期报 ABI mismatch 或行为异常。
- **`trace` 档**：`-DPYL_VM_TRACE` 为法证临时诊断开关，不要作为发布/提交默认配置。
- **`CXXFLAGS` 不可外部覆盖**：需要特殊编译参数时请修改 `build.sh` 的 `OPT`/`CXXFLAGS`/`PIL_CXXFLAGS` 或通过 `CXX`/`CC` 选择工具链；不要把额外 `CXXFLAGS` 当作受支持接口。

---

## 10. 相关文档

- [使用说明](使用说明.md)：构建档位、产物、外置 `.pil` 增量与日常运行
- [embed 全内置打包使用说明](embed全内置打包使用说明.md)：`embed` 内嵌表、`--plc-only`、名单登记与部署验证
- [mimalloc 使用说明](子模块/mimalloc使用说明.md)：`MIMALLOC` 全进程分配器覆盖与宿主链接
- [嵌入指南](嵌入指南.md)：`embed-kit`、宿主 `Engine` API 与部署
- [插件开发](插件开发.md)：ABI v12、`.pil` 插件编译/加载
- [setuptools](子模块/setuptools.md)：脚本化的 `.pil` 编译工具
- [已知问题](已知问题.md)：平台/工具链边界与偏差
- 脚本/工具：`build.sh`、`tools/embed_stdlib.py`、`tools/trav_check.py`、`tools/pin_check.py`、`tools/reentry_ptr_check.py`、`tools/safepoint_check.py`、`tools/check_ptr_hygiene.py`、`tools/r16_r17_controls.py`、`tools/r26_barrier_controls.py`

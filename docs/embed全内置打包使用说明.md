# embed 全内置打包使用说明

> 功能：把 `stdlib/` 脚本标准库编译/嵌入进 `pylua` 可执行体与 `libpylua.a` / `pylua.dll`（`PYLUA_EMBED_STDLIB` 构建）
> 入口：`./build.sh release embed`（推荐）；底层生成器 `tools/embed_stdlib.py gen`
> 产物：`src/runtime/prelude_src.inc`（生成物、不检入仓库）+ 带内嵌表的二进制
> 相关：[嵌入指南](嵌入指南.md)、[使用说明](使用说明.md)、[setuptools](子模块/setuptools.md)、[loadlib](子模块/loadlib.md)、[插件开发](插件开发.md)、[标准库说明](标准库说明.md)、[已知问题](已知问题.md)

---

## 1. 定位与概念

### 1.1 什么是 embed 全内置打包

PyOnLua 的脚本标准库默认以**文件形态**部署：`stdlib/*.pyl` 构建时复制到 `build/Lib/`，运行期由 `import` 从 `sys.path`（`<exe>/Lib`、`PYLUAPATH`、脚本目录等）查找装载。

**embed 全内置打包**（下文简称 `embed` 构建）是可选形态：把 `stdlib/` 下的脚本模块（源码 `.pyl` 或预编译字节码 `.plc`）生成到 `src/runtime/prelude_src.inc`，在定义 `PYLUA_EMBED_STDLIB` 后编入宿主二进制。运行时这些模块不再需要磁盘上的 `.pyl`/`.plc` 文件。

它**只内嵌脚本标准库**，不包括：

- 外置原生插件 `.pil`（`_ctypes.pil`、`_base64.pil`、`_csv.pil`、`_socket.pil`、`_fibersocket.pil`、`_ssl.pil`、`_complex.pil`、`_hashlib.pil`、`_aes_gcm_siv.pil`、`pyexpat.pil`、`_sqlite3.pil`、`_gdbm.pil`、`_dbm.pil`、`_mariadb.pil`、`_mysqlclient.pil`、`_psycopg.pil`、`_redis.pil` 等）；
- 这些插件依赖的第三方动态库（`sqlite3.dll`、`libmariadb.dll`、`libpq.dll`、OpenSSL `libssl/libcrypto` 等）；
- 运行期数据文件、locale 资源、用户脚本与用户数据；
- 未登记进内嵌名单的脚本模块/包（当前 `email`/`html`/`http`/`urllib`/`xml` 等不在内嵌表，见 §2.4）。

**与 `embed-kit` 的区别**：

- `embed-kit` 是**第三方 C++ 宿主嵌入包**（`build/embed-kit/`：`include/` + `lib/` + `stdlib/`），每次构建都会生成；普通构建下它是“库 + 外置 stdlib 文件”，embed 构建下其 `lib/libpylua.a`/`lib/pylua.dll` 本身带内嵌表。
- `embed` 是**构建形态开关**（`build.sh` 的第二参数），决定标准库是否编进二进制；两者可以同时存在（`./build.sh release embed` 同时产出内嵌二进制和 `embed-kit`）。

### 1.2 架构与数据流

```text
stdlib/（脚本标准库源头）
  │  顶层模块 .pyl + PACKAGES 包目录（db/dbm/debugger/redis）
  ▼
tools/embed_stdlib.py gen [--plc-only]
  │  遍历 PRELUDE + LAZY + PACKAGES
  │  每项选 .plc（若新鲜 mtime >= .pyl）或 .pyl 源码
  │  生成 src/runtime/prelude_src.inc：
  │    SRC  → static const char EMB_<NAME>_SRC[] = R"PYL(...)PYL";
  │    PLC  → static const unsigned char EMB_<NAME>_PLC[] = {...};
  │    EMB_TABLE[] = {name, kind, is_pkg, src, len, plc, plen}
  │    pyl_embedded_std(name, ...) 线性查找
  ▼
build.sh release embed
  │  自动执行 gen（传 $EMBED_GEN_FLAGS）
  │  CXXFLAGS += -DPYLUA_EMBED_STDLIB
  ▼
src/runtime/prelude.cpp
  │  #ifdef PYLUA_EMBED_STDLIB
  │    #if __has_include("prelude_src.inc") → #include
  │    #else → #error "…missing…run python tools/embed_stdlib.py gen"
  │  #else → 恒 miss（纯文件装载）
  ▼
内嵌解析链
  ├─ 预置/特殊：_prelude、threads 先查内嵌表（PLC → SRC），未命中再探文件
  ├─ 普通 import：先按七步文件探测（.pyl/.plc/.pil 等），全落空后回退内嵌表
  └─ 内嵌 PLC 反序列化失败：降级内嵌 SRC / 文件；纯 PLC 无可读字节码时失败
```

- **双层守卫**：`.inc` 文件存在本身不生效；必须同时定义 `PYLUA_EMBED_STDLIB`（`build.sh` 的 embed 分支会加 `-DPYLUA_EMBED_STDLIB`），`prelude.cpp` 才 `#include "prelude_src.inc"`。反之，定义宏但 `.inc` 缺失会触发 `#error`。
- **`.inc` 不检入仓库**（`.gitignore`）；每次 `embed` 构建重新生成，禁止手改。
- **生成物形态**：默认优先使用**新鲜** `.plc`（`mtime(.plc) >= mtime(.pyl)`），否则回退 `.pyl` 源码；`--plc-only` 要求所有内嵌项都有新鲜 `.plc`，否则构建失败（不混入明文源码）。
- **包条目**：`db`/`dbm`/`debugger`/`redis` 目录下的 `__init__.pyl` 记为包（`is_pkg=1`），子模块按点分名登记（如 `db.dbapi`、`db.drivers.sqlite3`、`dbm.dumb`、`dbm.sqlite3`）。

### 1.3 运行期解析优先级

| 场景 | 查找顺序 | 说明 |
|---|---|---|
| `_prelude`、`threads`（`resolve_std_proto`） | 内嵌 PLC → 内嵌 SRC → 文件探测 | 预置/特殊模块优先用内嵌表；内嵌 PLC 坏则降级 SRC/文件 |
| 普通 `import`（`import.cpp`） | 七步文件探测（`.pyl`/`.py`/`.plc`/`.pil`）→ 内嵌回退 `pyl_import_embedded` | **文件形态恒优先**；只有文件全部找不到时才用内嵌表 |
| `pyl_import_embedded` | 内嵌 PLC（失败降级 SRC）→ 无源码则失败 | 支持点分名递归父包；包 `__path__` 为 `<embedded>/<pkg>` 标记 |

关键推论：

1. **构建目录里的 `build/Lib/` 会遮蔽内嵌表**：`./build.sh release embed` 仍会把 `stdlib/` 复制到 `build/Lib/`；直接运行 `build/pylua.exe` 时，普通模块会先命中 `build/Lib/*.pyl`，看不到内嵌表。要验证“纯内嵌”，请把 `pylua.exe` 复制到没有 `Lib/` 的空目录再运行（见 §4）。
2. **部署“单文件”时不要携带 `.pyl`/`.plc`**：只带 `pylua.exe`（及按需的 `Lib/*.pil` 与第三方 DLL）即可使用内嵌脚本标准库；若把 `stdlib` 的 `.pyl`/`.plc` 放到 `<exe>/Lib`，它们会优先于内嵌版本。
3. **`__file__` 缺失**：内嵌模块没有磁盘文件，不设置 `__file__`；内嵌包 `__path__` 为 `<embedded>/<pkg>` 字符串标记，用于包识别/相对导入，不能作为真实目录枚举。
4. **外置 `.pil` 仍走文件**：`.pil` 不会被内嵌；`import _sqlite3`、`import ctypes` 等仍需对应 `Lib/*.pil` 与运行库；`loadlib` 也仍需真实路径。

---

## 2. 构建与生成

### 2.1 推荐方式：`./build.sh <mode> embed`

```bash
# 推荐：发布构建 + 内嵌脚本标准库（默认 SRC/新鲜 PLC 混合）
./build.sh release embed

# 指定 Python 解释器（build.sh 默认使用 python）
PY=python3 ./build.sh release embed

# 纯字节码无明文源码形态（须先准备好所有内嵌模块的新鲜 .plc，见 §2.3）
EMBED_GEN_FLAGS=--plc-only ./build.sh release embed

# 关闭 mimalloc（release 默认 MIMALLOC=1；embed 不改变该默认）
MIMALLOC=0 ./build.sh release embed
```

要点：

- `embed` 是 **`build.sh` 的第二个参数**，必须写在构建档位之后：`./build.sh release embed`；`./build.sh embed` 会把 `embed` 当成非法档位报 usage。
- 支持的构建档位：`release`、`debug`、`apicheck`、`trace`、`check`、`mm`、`mm-apicheck`；通常使用 `release embed` 或 `debug embed`。
- embed 分支执行顺序（`build.sh`）：
  1. `"${PY:-python}" tools/embed_stdlib.py gen $EMBED_GEN_FLAGS`；
  2. `CXXFLAGS="$CXXFLAGS -DPYLUA_EMBED_STDLIB"`；
  3. 之后正常编译核心、CLI、测试、插件、库与 `embed-kit`。
- `gen` 失败（缺模块、陈旧 `.plc`、未登记模块等）会立即中止构建（`set -e`）。
- embed 构建仍会生成 `build/Lib/`（含 `.pyl`/`.plc` 副本与 `.pil` 插件）以及 `build/embed-kit/`；`embed-kit/lib/libpylua.a`/`pylua.dll` 带内嵌表，但 `embed-kit/stdlib/` 仍会随包复制（可按需不部署或只保留外置 `.pil`）。
- 普通构建（不带 `embed`）会**删除** `src/runtime/prelude_src.inc`，并递归删除 `stdlib/**/*.plc`（见 §2.5）；构建输出会提示已删除 `.inc`。

### 2.2 手工生成与 CMake/自定义构建

```bash
# 只生成 .inc（不自动加 -DPYLUA_EMBED_STDLIB）
python tools/embed_stdlib.py gen

# 纯字节码模式手工生成
python tools/embed_stdlib.py gen --plc-only
```

- `gen` 输出固定写入 `src/runtime/prelude_src.inc`；使用脚本所在仓库根定位 `stdlib/`，可在任意 CWD 调用。
- 手工/CMake 构建若要用内嵌表，需在编译 `prelude.cpp`（或全局 C++ 编译选项）定义 `-DPYLUA_EMBED_STDLIB`，并保证 `.inc` 已生成。例如 CMake 可加 `add_compile_definitions(PYLUA_EMBED_STDLIB)` 或 `target_compile_definitions(pylua_core PRIVATE PYLUA_EMBED_STDLIB)`，但**CMakeLists.txt 当前不自动调用 `embed_stdlib.py`，也没有内嵌标准库开关**；使用 CMake 时需自行编排生成步骤。
- `tools/embed_stdlib.py extract` 是历史迁移工具（从旧 `prelude.cpp` blob 提取到 `stdlib/*.pyl`），正常开发/构建不需要运行。
- `gen` 的 `--plc-only` 要求每个待内嵌模块/包的 `.plc` 存在且 `mtime(.plc) >= mtime(.pyl)`；否则 `FATAL: --plc-only 但 ... .plc 缺失或陈旧...`。
- 默认模式（不带 `--plc-only`）：若 `.plc` 新鲜则用 PLC，否则打印 `note: ... .plc 陈旧（mtime < .pyl）→ 回退 SRC` 并嵌入 `.pyl` 源码；没有 `.plc` 直接嵌源码。

### 2.3 纯字节码（`--plc-only`）工作流

`--plc-only` 适合“不把 `.pyl` 明文源码放进二进制”的发布形态。需要先准备新鲜 `.plc`：

```bash
# 1) 先用普通构建产出可用的 pyluac（注意：普通构建会清掉 stdlib 下旧 .plc）
./build.sh release

# 2) 逐模块编译 .plc（输出路径必须写成 .plc；pyluac 的 -o 是精确输出路径）
find stdlib -name '*.pyl' | while read f; do
  ./build/pyluac -o "${f%.pyl}.plc" "$f"
done

# 3) 纯字节码内嵌构建
EMBED_GEN_FLAGS=--plc-only ./build.sh release embed
```

- `pyluac -o <out> <src>` 的 `-o` 是**精确路径**：必须显式写 `.plc` 后缀（不要写 `-o stdlib/io.pyl`，那会覆盖源文件）；默认输出为加密 `.plc`（当前 v29），可用 `--plain` 输出明文调试字节码、`--strip` 去源名/行号。
- `embed_stdlib.py` 只按 `.pyl` 的邻位同名 `.plc` 选择（`stdlib/io.pyl` ↔ `stdlib/io.plc`）；包内同样按相对路径配对（如 `stdlib/db/dbapi.pyl` ↔ `stdlib/db/dbapi.plc`）。
- 必须在普通构建完成后运行循环——普通构建会 `find stdlib -name '*.plc' -delete`；若先编 `.plc` 再普通构建，`.plc` 会被删掉。
- 运行 `pyluac` 的版本/格式必须与当前宿主匹配；陈旧或损坏的 `.plc` 在默认模式会回退 SRC，在 `--plc-only` 模式会构建期报错；纯 PLC 内嵌时若运行期反序列化失败且无 SRC，模块装载失败并打印 `embedded std '<name>': bytecode unreadable, no source fallback`。
- 对 `--plc-only`，`pyluac` 本身来自步骤 1 的普通构建；随后 embed 构建重编核心/可执行，但不删除 `stdlib/**/*.plc`。

### 2.4 内嵌名单与登记纪律

`tools/embed_stdlib.py` 中维护三组名单：

- `PRELUDE = "_prelude"`：异常类层级（非模块），bootstrap 阶段装载；
- `LAZY`：懒加载顶层脚本模块清单（首次 `import` 时解析，embed 下经内嵌回退）；
- `PACKAGES`：递归内嵌的包目录（当前 `db`、`dbm`、`debugger`、`redis`）。

生成规则/纪律：

- `stdlib/` 顶层出现未登记在 `ALL_NAMES`（`PRELUDE + LAZY`）的 `.pyl` 时，`gen` 报 `FATAL: stdlib/ 存在未登记模块 [...]`；新增顶层模块必须加入 `LAZY`。
- `PACKAGES` 中登记的目录不存在时 `gen` 报 `FATAL: PACKAGES 登记的包目录不存在`；新增包需加入 `PACKAGES` 并确保有 `__init__.pyl`。
- 未登记的包目录**不会自动内嵌**；当前 `email`、`html`、`http`、`urllib`、`xml` 不在 `PACKAGES` 中（保持既有“包不入内嵌表”行为），embed 构建下这些包仍需外置文件或自行加入 `PACKAGES`。
- 当前 `PACKAGES` 中的 `db` 包含 `db.dbapi`/`db.drivers.*` 等，`dbm` 包含 `dbm.dumb`/`dbm.sqlite3`/`dbm.gnu`/`dbm.ndbm`（后两者仍需外置 `_gdbm.pil`/`_dbm.pil` 与系统 gdbm 库），`debugger` 包含 `debugger.bdb/pdb`，`redis` 同理；顶层 `dbapi`/`sqlite3`/`mariadb`/`psycopg`/`MySQLdb`/`bdb`/`pdb` 等 shim 在 `LAZY` 中（`MySQLdb` 已为单文件模块，不再作为包目录内嵌）。
- `gen` 输出 `gen OK: src/runtime/prelude_src.inc（SRC×N + PLC×M，共 K 条）`；条目由 `EMB_TABLE[]` 静态表线性查找，`pyl_embedded_std` 返回 `kind`（0=未命中/1=SRC/2=PLC）、`is_pkg` 与数据指针/长度。

### 2.5 普通构建与 embed 切换的清理行为

`build.sh` 的非 embed 分支会执行：

```bash
rm -f src/runtime/prelude_src.inc
find stdlib -name '*.plc' -delete
```

- **普通构建不带 `embed`**：删除遗留 `.inc`（防止陈旧内嵌表被误编入），并递归删除 `stdlib/` 下所有 `.plc`（包括包目录；`.plc` 均在 `.gitignore` 中，删除安全）。
- **embed 构建**：不删除 `.plc`，由 `gen` 按新鲜度选择；每次重新生成 `.inc`。
- 因此：从 embed 切回普通构建后，`src/runtime/prelude_src.inc` 不存在且 `stdlib` 无 `.plc`；从普通切回 embed 时需重新准备 `.plc`（若用 `--plc-only`）或让 `gen` 直接嵌源码。
- 全量重建/清理时也可以手工先删 `stdlib/**/*.plc` 与 `src/runtime/prelude_src.inc`，但不要只删 `.inc` 而保留 embed 宏（会触发 `#error`）。

---

## 3. 运行期行为与接口

### 3.1 内嵌模块的装载与元信息

- **普通模块**：`import json`/`import os`/`import datetime` 等在文件探测全部未命中后，调用 `pyl_import_embedded`；命中内嵌表则反序列化 `.plc` 或编译 `.pyl`，创建模块、注册 `sys.modules`、执行模块体（与文件模块同一条执行路径，生成器/闭包/装饰器均可用）。
- **包**：`import db` / `import db.drivers.sqlite3` 递归确保父包；包条目 `__path__ = "<embedded>/<pkg>"`（如 `db` → `<embedded>/db`），仅作包识别/相对导入标记；子模块由内嵌表按点分名装载，不做目录枚举。
- **`__file__`**：内嵌模块不设置 `__file__`（与 CPython 冻结模块同型）；`os.path.dirname(__file__)`、`inspect.getsource`、依赖真实文件的资源定位对内嵌模块不可用（需改为显式数据/外部路径）。
- **`__path__` 与 `pkgutil`**：内嵌包 `__path__` 是标记字符串，不是磁盘目录；`pkgutil.iter_modules`/`walk_packages` 不会列出内嵌包内模块。
- **错误回滚**：内嵌模块执行失败时回滚 `sys.modules` 及父包属性（与文件模块一致）；坏内嵌 PLC 先降级 SRC/文件；纯 PLC 无源码可退则装载失败。
- **`threads`**：`pyl_run_threads_module` 经 `resolve_std_proto`（内嵌优先）加载 `threads` 脚本后注入 native 绑定；embed 构建无需磁盘 `threads.pyl`。
- **`_prelude`**：bootstrap 阶段 `resolve_std_proto` 内嵌优先；若内嵌/文件均无，stderr 提示 `stdlib not found on sys.path ... or build embedded` 并以裸 VM 继续（异常类不可用）。

### 3.2 与外部 `Lib/`、`sys.path`、`embed-kit` 的关系

- **文件优先（普通模块）**：`import.cpp` 先按 `sys.path` 七步探测文件，只有全部未命中才查内嵌表；因此 `<exe>/Lib/*.pyl` 或 `PYLUAPATH` 下的同名文件会覆盖内嵌版本。这允许外部覆盖/补丁，也意味着“纯内嵌”部署必须**不携带**这些 `.pyl`/`.plc`。
- **预置/特殊模块优先内嵌**：`_prelude`、`threads` 由 `resolve_std_proto` 先查内嵌表，再探文件；不受普通文件优先规则影响。
- **外置 `.pil`**：内嵌表不含 `.pil`；`import _sqlite3`/`_gdbm`/`_dbm`/`ctypes`/`hashlib`/`ssl`/`socket`/`redis` 等仍按文件探测/`Lib/` 加载插件，并把对应动态库放在系统搜索路径或 `Lib/`。缺 `.pil` 时前端模块可能导入失败或在使用时失败（按模块实现）。
- **`sys.path`/`PYLUAPATH`**：仍可指向外部目录以加载未内嵌的模块（如 `email`/`html`/`http`/`urllib`/`xml`）或外置 `.pil`；`pyl_add_path` + `pyl_load_stdlib` 的宿主补装逻辑仍有效（幂等）。
- **`embed-kit` 宿主**：embed 构建下 `embed-kit/lib/libpylua.a` 与 `lib/pylua.dll` 内含内嵌表；宿主可不部署 `stdlib/` 的 `.pyl`/`.plc`，但仍需按需部署外置 `.pil` 与第三方 DLL；`embed-kit/stdlib/` 仍随包提供文件（供非内嵌/覆盖/未内嵌包使用），不要把其 `.pyl` 放到 `<exe>/Lib` 除非希望覆盖内嵌版本。
- **`pylua` CLI**：`build/pylua` 在 embed 构建下带内嵌表；`pylua -c`/REPL/脚本运行均可使用内嵌模块。`pyluac`/`tests` 链接同一核心对象，也带内嵌表（但 `pyluac` 主要用于编译，不依赖脚本标准库）。

### 3.3 内嵌表与数据形态

- `prelude_src.inc` 中每个条目：
  - SRC：`static const char EMB_<NAME>_SRC[] = R"PYL(...)PYL";`（原文内联，二进制中可见源码文本）；
  - PLC：`static const unsigned char EMB_<NAME>_PLC[] = { ... };`（字节数组，当前加密 v29）；
  - `EMB_TABLE[]` 记录 `name`、`kind`、`is_pkg`、源码指针/长度、字节码指针/长度。
- 名字到 C 标识符：`c_ident(name) = "EMB_" + name.upper().replace(".", "__")`（前导下划线保留，点分名双下划线避免与顶层名撞符号）。
- 查找为线性 `strcmp`；表在编译期静态生成，运行期无文件 IO、无额外锁。

---

## 4. 使用与验证示例

### 4.1 构建内嵌版并验证“纯内嵌”

```bash
# 仓库根目录（Git Bash）
./build.sh release embed
```

验证要点：

```bash
# 把可执行体复制到没有 Lib/ 的临时目录（避免 build/Lib 遮蔽内嵌表）
mkdir -p build/tmp/embed_check
cp build/pylua.exe build/tmp/embed_check/    # POSIX: cp build/pylua build/tmp/embed_check/
cd build/tmp/embed_check
../../pylua.exe -c "import os, json, db; print(hasattr(os, '__file__'), db.__path__, json.loads(json.dumps({'a': 1})))"
```

在纯内嵌目录中预期：

```text
False <embedded>/db {'a': 1}
```

- `os` 没有 `__file__`（内嵌模块无磁盘路径）；`db` 是内嵌包，`__path__` 为 `<embedded>/db`；`json` 从内嵌表装载。
- 同一可执行体在带 `build/Lib` 的构建目录直接运行时，`os` 会命中 `build/Lib/os.pyl`，`hasattr(os, '__file__')` 为 `True`——这是“文件优先”的正常结果，不是内嵌失效。
- 外置插件仍不在内嵌表：在没有 `Lib/` 的目录执行 `import _sqlite3` 或 `import ctypes` 会因缺 `.pil` 失败；需要时把对应 `.pil`（及 `sqlite3.dll` 等）放入 `<exe>/Lib` 或搜索路径。
- 未内嵌包 `email`/`html`/`http`/`urllib`/`xml`：纯内嵌目录下 `import email` 会失败；若需使用，把 `stdlib/email` 等放入 `<exe>/Lib`（或加入 `PACKAGES` 重建）。

### 4.2 纯字节码内嵌（`--plc-only`）

```bash
# 先普通构建得到 pyluac，并编译所有 stdlib .pyl → 邻位 .plc
./build.sh release
find stdlib -name '*.pyl' | while read f; do
  ./build/pyluac -o "${f%.pyl}.plc" "$f"
done

# 纯字节码内嵌
EMBED_GEN_FLAGS=--plc-only ./build.sh release embed
```

- 成功时构建头/生成阶段输出 `gen OK: ...（SRC×0 + PLC×N，共 N 条）`（全部为 PLC）。
- 若某模块缺 `.plc` 或 `.plc` 比 `.pyl` 旧，`gen` 在编译前失败并给出缺失路径；补跑 `pyluac -o` 后重试。
- 纯 PLC 形态二进制不包含 `.pyl` 明文源码；如需进一步去掉源名/行号，可在步骤 2 给 `pyluac` 加 `--strip`（`pyluac -o out.plc --strip src.pyl`）。
- 若某 `.plc` 与当前宿主字节码版本不兼容，默认模式会回退 SRC（若内嵌了 SRC），纯 PLC 模式则运行期报 `bytecode unreadable, no source fallback`；切换构建/字节码版本后应重编 `.plc`。

### 4.3 切回普通（文件装载）构建

```bash
./build.sh release
```

- `build.sh` 会删除 `src/runtime/prelude_src.inc`，并清理 `stdlib/**/*.plc`；输出带 `note: 非 embed 构建：已删除 ...`。
- 之后 `build/pylua.exe` 恢复纯文件装载：从 `build/Lib` 读取 `.pyl`/`.plc`；`os` 等模块重新拥有 `__file__`。
- 不要在普通构建后保留旧 `.inc`；`prelude.cpp` 的 `#ifdef PYLUA_EMBED_STDLIB` + `__has_include` 双层守卫也会保证 `.inc` 单独存在不生效，但 `build.sh` 仍主动删除以保持工作区干净。

### 4.4 宿主（`embed-kit`）使用

```bash
./build.sh release embed
# 宿主静态链接 embed-kit/lib/libpylua.a（已含内嵌表）
```

- 宿主用 `pylua::Engine` 或 `vm_create` 启动后，内嵌模块可直接 `import`；无需把 `embed-kit/stdlib/*.pyl` 放到宿主可执行旁。
- 需要外置 `.pil`（如 `_ctypes.pil`）或未内嵌包时，按[嵌入指南](嵌入指南.md)把 `Lib/` 或自定义目录加入 `sys.path`，并调用 `pyl_load_stdlib(vm)`（幂等）补装。
- `embed-kit/lib/pylua.dll`（或 `libpylua.so`）同样带内嵌表，但覆盖范围仅限该动态库内部；宿主全量 mimalloc 覆盖等其它选项与普通构建一致（见[嵌入指南](嵌入指南.md)、[mimalloc 使用说明](子模块/mimalloc使用说明.md)）。

### 4.5 快速排查

| 现象 | 原因/处理 |
|---|---|
| 编译报 `PYLUA_EMBED_STDLIB defined but src/runtime/prelude_src.inc is missing` | 定义了宏但没有生成 `.inc`：先跑 `python tools/embed_stdlib.py gen`，或用 `./build.sh release embed` |
| 构建报 `FATAL: stdlib/ 存在未登记模块` | 新增顶层 `.pyl` 未加入 `tools/embed_stdlib.py` 的 `LAZY`；登记后重建 |
| 构建报 `FATAL: --plc-only 但 ... .plc 缺失或陈旧` | 先用 `./build/pyluac -o <同名>.plc <源>.pyl` 生成新鲜 `.plc`（注意 `-o` 要写 `.plc`） |
| 构建报 `FATAL: PACKAGES 登记的包目录不存在` | `tools/embed_stdlib.py` 的 `PACKAGES` 指向不存在目录；修正名单/补齐包 |
| 内嵌版在 `build/` 下运行仍有 `__file__` | `build/Lib/*.pyl` 先于内嵌表命中；把 exe 复制到无 `Lib/` 目录验证，或部署时移除 `.pyl`/`.plc` |
| `import email` 在纯内嵌目录失败 | `email`/`html`/`http`/`urllib`/`xml` 当前不在 `PACKAGES`；外置部署或加入 `PACKAGES` 重建 |
| `import _sqlite3`/`ctypes` 失败 | 外置 `.pil` 不内嵌；部署 `Lib/_sqlite3.pil`/`_ctypes.pil` 及依赖 DLL |
| `--plc-only` 运行期 `bytecode unreadable` | `.plc` 版本不匹配/损坏；重编 `.plc`（`pyluac -o ...`）并重建 |
| 普通构建后 `.plc` 消失 | 设计如此：非 embed 构建递归删除 `stdlib/**/*.plc`；需要时重新生成 |

---

## 5. 限制与注意事项

### 5.1 能力边界

- **仅脚本标准库**：不内嵌 `.pil` 插件、第三方动态库、数据文件、locale 资源、用户脚本；单文件部署仍需按需携带外置 `.pil`/DLL。
- **不内嵌未登记模块/包**：`LAZY`/`PACKAGES` 是显式白名单；当前 `email`/`html`/`http`/`urllib`/`xml` 不在 `PACKAGES`，需要外部文件或自行登记重建。
- **`__file__` 缺失**：内嵌模块不能依赖 `__file__` 定位资源/源码；内嵌包 `__path__` 为 `<embedded>/<pkg>` 标记，不是真实目录，`pkgutil` 不能枚举其子模块。
- **文件优先**：普通模块的 `import` 先探测磁盘文件，再回退内嵌表；部署“纯内嵌”必须移除/不携带同名 `.pyl`/`.plc`（但可保留外置 `.pil`）。`_prelude`/`threads` 例外为内嵌优先。
- **`build/Lib` 仍存在**：embed 构建产物目录里仍有 `build/Lib`（供外置插件/对照/覆盖），不要误以为 `build/pylua.exe` 一定走内嵌；复制到空目录验证。
- **CMake 不自动 embed**：`CMakeLists.txt` 没有 `embed_stdlib.py` 调用或内嵌标准库选项；需要手工 `gen` 并定义 `PYLUA_EMBED_STDLIB`。`embed-kit` 目标只负责打包 `stdlib/` 文件与库。
- **`.inc` 不检入**：每次 embed 构建重新生成；不要手改/提交 `src/runtime/prelude_src.inc`（已在 `.gitignore`）。
- **生成期依赖 Python**：embed 构建需要 Python 3 运行 `tools/embed_stdlib.py`（`PY` 可指定解释器）；普通构建不需要 Python。

### 5.2 源码形态与 `.plc`

- **默认模式可能嵌入明文源码**：未提供新鲜 `.plc` 时 `gen` 回退 `.pyl` SRC，二进制中可见源码字符串；需要隐藏源码请用 `--plc-only` 并预编译所有内嵌项。
- **`.plc` 新鲜度**：仅按 `mtime(.plc) >= mtime(.pyl)`；内容变化但时间戳未更新（如 checkout/恢复旧时间）可能误判；建议全量重编 `.plc`。
- **`.plc` 版本**：`pyluac` 产物为当前 `.plc` 版本（v29 加密/明文调试）；宿主升级字节码格式后需重编 `.plc`；默认模式坏 PLC 可回退 SRC，纯 PLC 无源码可退。
- **`--plc-only` 全量要求**：任一内嵌模块缺新鲜 `.plc` 都使构建失败，不会部分混合；包内每个 `.pyl`（含 `__init__.pyl`）都需要对应 `.plc`。
- **`pyluac -o` 是精确路径**：必须输出 `.plc` 后缀；不要覆盖 `.pyl` 源文件；`--plain` 会嵌入明文字节码（无源码文本但可反序列化/反汇编），生产建议默认加密或 `--strip`。
- **普通构建清理**：不带 `embed` 的构建会删除所有 `stdlib/**/*.plc`；需要纯 PLC 时应在普通构建之后重新生成，再做 embed 构建。

### 5.3 维护与发布建议

- 新增/改名脚本模块或包时：同步更新 `tools/embed_stdlib.py` 的 `LAZY`/`PACKAGES`，否则 `gen` 会报错（顶层未登记）或包静默不内嵌（未入 `PACKAGES`）。
- 修改 `stdlib/*.pyl` 后必须重新执行 embed 构建（`./build.sh release embed`）；若用 `--plc-only` 还要先重编对应 `.plc`。
- 发布前在无 `Lib/` 的干净目录验证核心模块（如 `os`/`json`/`db`/`threads`/`asyncio`）可导入，外置 `.pil` 按清单部署；不要把开发目录 `build/Lib` 的 `.pyl`/`.plc` 一起打进“单文件”包。
- 外置插件部署与 ABI 要求见[插件开发](插件开发.md)、[loadlib](子模块/loadlib.md)；构建插件可用[setuptools](子模块/setuptools.md)。
- 安全：内嵌表来自仓库 `stdlib/` 与生成期 Python 脚本；确保构建环境可信；`embed` 不改变宿主插件受信模型。

---

## 6. 相关文档

- [嵌入指南](嵌入指南.md)：`embed-kit`、静态/动态库、宿主 `Engine` API、路径与部署
- [使用说明](使用说明.md)：构建档位、产物、外置 `.pil` 增量与常见命令
- [标准库说明](标准库说明.md)：脚本标准库三层架构与模块清单
- [setuptools 模块](子模块/setuptools.md)：把 C 源编译为 `.pil`
- [loadlib 内建函数](子模块/loadlib.md)：`.pil` 显式加载与 `import` 集成
- [插件开发指南](插件开发.md)：ABI v13、插件入口与句柄纪律
- [已知问题](已知问题.md)：`__file__`、外置 `.pil` 与 embed 边界说明
- 源码/工具：`tools/embed_stdlib.py`、`src/runtime/prelude.cpp`、`src/runtime/import.cpp`、`build.sh`、`CMakeLists.txt`

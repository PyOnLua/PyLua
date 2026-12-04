# stdlib 分层重组（含文档口径修订）

## Context

上一版计划已确认方向：`dbapi`/`sqlite3` 迁入 `db/`（`dbapi/` + `drivers/`），`bdb`/`pdb` 迁入 `debugger/`，顶层保留 thin shim，并扩展 embed 支持包。你要求把文档调整按刚才确认的 §3.3 口径落具体——本版把文档改动写成可直接执行的条目，代码迁移仍按原方案。

## 一、代码迁移（沿用上一版，摘要）

- `git mv`：`stdlib/dbapi.pyl` → `stdlib/db/dbapi/__init__.pyl`；`stdlib/sqlite3.pyl` → `stdlib/db/drivers/sqlite3.pyl`；`stdlib/bdb.pyl` → `stdlib/debugger/bdb.pyl`；`stdlib/pdb.pyl` → `stdlib/debugger/pdb.pyl`。
- 新建 `stdlib/db/__init__.pyl`、`stdlib/db/drivers/__init__.pyl`、`stdlib/debugger/__init__.pyl`（仅 docstring）。
- 顶层新建 4 个 shim（`from <包> import *`）：`dbapi.pyl`、`sqlite3.pyl`、`bdb.pyl`、`pdb.pyl`。
- 包内导入：`sqlite3.pyl` 的 `import dbapi` → `from db import dbapi`；`pdb.pyl` 的 `import bdb` → `from debugger import bdb`。
- `src/ext/sqlite3/sqlite_core.c`：`raise_cls`/`raise_fmt` 的 `"sqlite3"` → `"db.dbapi"`；`type_name` 仍保留 `"sqlite3.Cursor"`/`"sqlite3.Connection"`。
- 内嵌支持：`tools/embed_stdlib.py` 增加 `PACKAGES=["db","debugger"]`、点分名与 `is_pkg`；`prelude.cpp` 的 `exec_std_module` 支持 `__path__`/父包挂接，`pyl_import_embedded` 支持点分名与父链递归；`import.cpp` 去掉内嵌回退的“无点”限制并把父名改为 length-safe 字符串。
- `build.sh`：非 embed 的 `.plc` 清理改递归；embed-kit 改 `cp -r stdlib/.`。

## 二、文档调整（按刚才确认的 §3.3 口径）

### 1. `docs/已知问题.md` §3.3

**(a) 数据库条目标题**
`dbapi / sqlite3（外置 _sqlite3.pil，2026-12-04 DB-API 轮）`
→
`db.dbapi / db.drivers.sqlite3（顶层 dbapi/sqlite3 为兼容 shim；外置 _sqlite3.pil，2026-12-04 DB-API 轮）`

**(b) 在数据库条目内新增两条**

- **shim 元数据**：顶层 `dbapi`/`sqlite3`/`bdb`/`pdb` 只做 `from <包路径> import *` 转发；类对象同一（如 `sqlite3.Connection is db.drivers.sqlite3.Connection`），异常捕获与 `isinstance` 不变。但类在定义处固定 `__module__`，转发后仍是包名：`dbapi.Error.__module__ == 'db.dbapi'`、`sqlite3.Connection.__module__ == 'db.drivers.sqlite3'`、`pdb.Pdb.__module__ == 'debugger.pdb'`、`bdb.Bdb.__module__ == 'debugger.bdb'`，`repr(Class)` 同；原生连接/游标对象由 `.pil` 的 type_name 决定，`__module__` 仍为 `sqlite3`，与脚本类不一致。
- **直接使用 `_sqlite3`**：原生层按 `db.dbapi` 查找异常类；只 `import _sqlite3` 而不加载驱动/公共层时，SQL 失败回落为 `RuntimeError`，不再有 `IntegrityError`/`OperationalError`/`ProgrammingError` 等类型。`_sqlite3` 仅供 `sqlite3` 驱动内部使用，业务代码应 `import sqlite3`（或 `db.drivers.sqlite3`/`db.dbapi`）。

**(c) 更新“分布”子条**
改为：`db`、`debugger` 包已登记进 `tools/embed_stdlib.py` 的 `PACKAGES`（可选内嵌构建随顶层模块一起内嵌）；`email`/`html`/`http`/`urllib`/`xml` 仍不入内嵌表。单文件 embed 构建不含 `_sqlite3.pil`；Windows 还需 `sqlite3.dll`（`build.sh`/CMake 从 `tools/sqlite3-win/<arch>/` 复制到 `build/Lib`，该目录不入库）。

**(d) 调试条目（第 119 行）追加**
在“见 `docs/调试支持.md`”后补：`实现位于 debugger/ 包（stdlib/debugger/bdb.pyl、pdb.pyl），顶层 bdb/pdb 为兼容 shim；类 __module__ 为 debugger.bdb/debugger.pdb。`

### 2. `docs/调试支持.md`

- §1 架构表“组成/位置”：`stdlib/bdb.pyl`、`stdlib/pdb.pyl` → `stdlib/debugger/bdb.pyl`、`stdlib/debugger/pdb.pyl`；`cmd`/`codeop` 保持顶层。
- §5 首条：`stdlib/cmd.pyl`、`stdlib/codeop.pyl` 不变；`stdlib/bdb.pyl`、`stdlib/pdb.pyl` → `stdlib/debugger/...`，并注明顶层 shim。
- 全文不改变命令集/行为描述，只改路径与“实现位于包内”的表述。

### 3. `docs/DB-API设计.md`

- 状态行交付物路径改为 `stdlib/db/dbapi/__init__.pyl`、`stdlib/db/drivers/sqlite3.pyl`。
- §2.2“为什么是顶层单文件而不是包目录”整段改写为：采用包布局 + 顶层 shim；embed 通过 `PACKAGES` 纳入 `db`（`sqlite3` 仍依赖外置 `_sqlite3.pil`）。
- §3 标题 `公共层 stdlib/dbapi.pyl` → `db/dbapi/__init__.pyl`；§4 标题 → `db/drivers/sqlite3.pyl`。
- §5/§7 错误协议：`raise_exception` 的模块名由 `sqlite3` 改为 `db.dbapi`，并说明裸 `_sqlite3` 的 RuntimeError 回落。
- §8 实施步骤、§10 风险的路径与“包目录不进入 embed”表述同步（改为“包已可内嵌，`.pil` 仍外置”）。

### 4. `docs/标准库说明.md`

- §1 层表：混合层/脚本层成员中 `dbapi`/`sqlite3` 标注为 `db` 包；调试模块标注为 `debugger` 包。
- §2：内嵌说明补“顶层名单 + `PACKAGES`（db、debugger）；email/html/http/urllib/xml 暂不登记”。
- §3.2 新增“调试器”行：`bdb`、`pdb`（`debugger/` 包；顶层 shim；命令/裁剪见调试支持文档）；“数据库”行改为 `db.dbapi`、`db.drivers.sqlite3`（pil 前端；顶层 shim）。
- §5 维护约定：新增扩展包须登记 `tools/embed_stdlib.py` 的 `PACKAGES`；新增顶层模块仍登记 `LAZY`。
- 模块计数按实际目录更新（不再写死 85/86）。

### 5. 其余文档

- `docs/调试体系实施计划.md` §3.5/§3.6：新增文件路径改为 `stdlib/debugger/bdb.pyl`、`pdb.pyl`，并加“实施后位置”注记。
- `docs/Python兼容路线图.md` §1：脚本层描述改为“顶层模块 + 包目录（email/html/http/urllib/xml、db/debugger）”。
- `技术方案.md` 源码结构表：补 `stdlib/db/`、`stdlib/debugger/` 两行。
- `docs/使用说明.md`：如 §6 速查列出 `sqlite3`/`pdb`，补“实现路径迁移、导入名不变”。
- `docs/ABI-v5扩展计划.md`：修正“dbapi.pyl / sqlite3.pyl 仍未实现”的陈旧表述。
- 全局搜索旧路径 `stdlib/dbapi.pyl`、`stdlib/sqlite3.pyl`、`stdlib/bdb.pyl`、`stdlib/pdb.pyl`，仅保留“顶层 shim”语境。

## 三、测试与验证

- 新增 `tests/suite/593_pkg_layout.pyl` + 录制 `.out`：`dbapi`/`sqlite3`/`bdb`/`pdb` shim 与包内类同一；`db.drivers` 父属性可用。
- 现有 578/585/588–592 不改，作兼容回归。
- 命令：
  - `bash build.sh release` → `./build/tests` → `./build/pylua --test-suite tests/suite` → `PYLUA_GC_STRESS=1 ...` → `bash build.sh check`
  - 普通构建身份检查：`./build/pylua -c "import dbapi, db.dbapi, pdb, debugger.pdb, sqlite3, db.drivers.sqlite3; print(...)"`
  - embed 真内嵌：`bash build.sh release embed`，临时 `mv build/Lib build/Lib.files` 后跑 `import dbapi, db.dbapi, pdb, debugger.pdb`，再恢复。
- 文档侧：按上面“全局搜索旧路径”复核无遗漏。

## 四、风险

1. shim 星号转发不复制 `_` 名且不解释 `__all__`；已核对四个模块公共面全为非下划线，但后续新增公共面需保持该约定。
2. 原生错误模块名改 `db.dbapi` 后，裸 `_sqlite3` 错误类型退化（已在已知问题写明）。
3. 内嵌包是新增 C++ 路径（父链/`__path__`/点分名），以“移走 build/Lib”做门禁；`.pil` 仍外置。
4. 旧 `.plc` 缓存：非 embed 构建改递归清理，避免包内陈旧字节码。

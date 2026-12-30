# DB-API 2.0 公共层与 SQLite 驱动设计

> 状态：**已实施（2026-12-04）**。本文定义分层、接口与验收口径；落地产物为
> `stdlib/db/dbapi/__init__.pyl` / `stdlib/db/dbapi/ext.pyl` / `stdlib/db/dbapi/ext_conn.pyl` /
> `stdlib/db/drivers/sqlite3.pyl` / `src/ext/sqlite3/sqlite_core.c`
> （产物 `build/Lib/_sqlite3.pil`），用例 588–592 + 593（包布局）+ 594/595（扩展接口）。
> 顶层 `stdlib/dbapi.pyl` / `stdlib/sqlite3.pyl` 为兼容 shim（`import dbapi` / `import sqlite3` 不变）。
> 实施中的细节偏差在各节内以「实施备注」标出。
> 前置依赖已落地：插件 ABI v5 能力（2026-12-04），当前 ABI 为 v13 / 96 槽（[插件开发](插件开发.md) §2）。
> **本文只覆盖公共层 + SQLite 驱动。第二个驱动 MariaDB（对齐 PyPI 包 `mariadb` 的接口）另见
> [MariaDB数据库驱动使用说明及示例.md](子模块/MariaDB数据库驱动使用说明及示例.md)**；**PostgreSQL 驱动（对齐 psycopg 3 接口，含异步与进阶功能）
> 另见 [PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md](子模块/PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md)**——两者都只复用 `db.dbapi` 的异常身份，不继承公共基类。
> 本轮后端决策：**运行期动态加载系统 SQLite**（Windows `winsqlite3.dll` / `sqlite3.dll`，POSIX `libsqlite3.so.0`），不 vendor SQLite 源码。
> 对齐基线：**CPython 3.15.2**（2026-12-04 由 3.12.8 上调；口径为主要接口兼容、不要求行为逐项一致，差异见[已知问题](已知问题.md) §3.3）。

---

## 1. 背景与目标

业务代码不应为 SQLite、MySQL、PostgreSQL、ODBC 分别维护一套 Connection/Cursor/异常/事务调用方式。先建立公共抽象层，统一：

- `Connection` / `Cursor` 生命周期；
- `execute` / `executemany` / `fetch*`；
- 事务提交与回滚；
- DB-API 异常层级；
- 参数绑定与结果形状。

但不把数据库差异强行抹平：各驱动声明自己的 `paramstyle`、事务扩展、自增/upsert/JSON/RETURNING 能力；公共层只承诺 PEP 249 的公共行为。

本轮交付边界：

- **公共层**：纯 `.pyl`，定义异常、类型对象、`ConnectionBase`、`CursorBase` 与参数风格辅助；
- **SQLite 驱动**：`_sqlite3.pil` 提供原生连接/语句句柄，`sqlite3.pyl` 提供 DB-API 前端；
- **不做**：ODBC 实现、C++ 虚基类对象模型、SQL 方言统一、回调类扩展（MariaDB 驱动已另行落地，见 [MariaDB数据库驱动使用说明及示例.md](子模块/MariaDB数据库驱动使用说明及示例.md)；PostgreSQL 驱动见 [PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md](子模块/PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md)）。

---

## 2. PyOnLua 约束与架构适配

### 2.1 `.pil` ABI 约束

插件 ABI 当前为 **v13 / 96 槽**（`src/host/pylua_ext.h`；`pyl_value` 为句柄、句柄本身即根，见 [插件开发.md](插件开发.md) §2）：

- 能构造 `int/float/str/bytes/list/dict/tuple/set/frozenset/module/function/T_PLUGIN`；
- 能按 `module.cls` 实例化并抛出已存在的脚本异常类（`new_exception` / `raise_exception`），失败按类型化异常传播；
- 插件对象拥有真类型身份（`type()`/`isinstance`/`issubclass`/类属性，可被 `class Sub(PluginType)` 继承；子类实例为普通脚本实例）与 `mark/iter/next/len/getitem/contains/call/repr` 钩子；
- 置 `PYL_OBJ_ALLOW_ATTRS` 后插件对象可挂脚本属性（`__dict__`/`del`）；`self` 持脚本值需提供 `mark` 钩子并在写入后 `barrier`；
- **仍不支持**：`setitem`/`delitem`/`hash`/`eq`/比较钩子、原生句柄代理子类、从 C 造类；
- 旧 v1–v4 插件的 `[value, error]` 列表错误协议原样冻结（v5 只约束新代码）。

因此不照搬“C++ 里定义 `DBConnection`/`DBCursor` 虚基类”的方案（跨 `.pil` DLL 的 C++ vtable 不稳定、驱动需独立升级）。DB-API 的类与异常仍在 `dbapi.pyl` / `sqlite3.pyl` 定义，C 侧只提供值、原生对象与按名抛错。

### 2.2 采用的分层

```text
业务代码
  │  import sqlite3（顶层 shim，兼容 CPython 模块名）
  ▼
stdlib/db/drivers/sqlite3.pyl   纯脚本 SQLite 驱动前端
  │  connect、Connection、Cursor、Row、错误映射、事务
  ▼
stdlib/db/dbapi/__init__.pyl    纯脚本公共层
  │  异常、类型、ConnectionBase、CursorBase、参数辅助
  ▼
_sqlite3.pil                    外置原生低层（不 embed）
     动态加载 sqlite3_*；连接/语句句柄、bind/step/column、错误码
```

**为什么采用包布局 + 顶层 shim：**

- 数据库/调试等成组的项目扩展按包组织（`db/dbapi/`、`db/drivers/`），实现与顶层导入名分离；
- `import dbapi` / `import sqlite3` 继续可用：顶层 shim 只做 `from db.dbapi import *` /
  `from db.drivers.sqlite3 import *`，类对象同一、异常捕获不变（`__module__` 见已知问题）；
- `tools/embed_stdlib.py` 的 `PACKAGES` 支持包目录内嵌（`db`、`debugger`），不再要求顶层单文件；
  `_sqlite3.pil` 仍外置，这是既有 `.pil` 分发约束。

后续驱动的两种落法（实施备注，2026-12-04）：

- 接口语义与公共基类一致的驱动，放 `db/drivers/<name>.pyl`，`from db import dbapi` 复用
  `ConnectionBase`/`CursorBase`（SQLite 如此）；
- 需要对齐某个既有 CPython 驱动接口的，自带类、只复用 `db.dbapi` 的异常身份——公共基类的
  `execute()` 返回 self、`__exit__` 正常时提交，而 MariaDB Connector/Python 是 `execute()`
  返回 None、`with connect()` 退出即关闭，硬套会带来错误的默认行为（见
  [MariaDB数据库驱动使用说明及示例.md](子模块/MariaDB数据库驱动使用说明及示例.md) §8.4）；psycopg 3 同理（`execute()` 返回游标、`with connect()`
  退出即关闭、异常类同时继承 `db.dbapi` 与 `psycopg.errors`，见 [PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md](子模块/PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md)）。

需要 CPython/生态模块名时再加顶层 shim。

---

## 3. 公共层 `stdlib/db/dbapi/__init__.pyl`

### 3.1 模块级属性

| 属性 | 值/说明 |
|---|---|
| `apilevel` | `"2.0"` |
| `threadsafety` | `1`：模块可共享，连接不跨线程 |
| `paramstyle` | **由驱动声明**，公共层不强行设值；`sqlite3.paramstyle == "qmark"` |
| `DEFAULT_PARAMSTYLE` | `"qmark"`（供驱动参考） |

### 3.2 异常层级

```python
class Warning(Exception): pass
class Error(Exception): pass
class InterfaceError(Error): pass
class DatabaseError(Error): pass
class DataError(DatabaseError): pass
class OperationalError(DatabaseError): pass
class IntegrityError(DatabaseError): pass
class InternalError(DatabaseError): pass
class ProgrammingError(DatabaseError): pass
class NotSupportedError(DatabaseError): pass
```

`sqlite3` 模块与 `Connection` 对象都暴露同一组异常类对象（同一性相等）。

### 3.3 PEP 249 类型对象

公共层定义 `STRING`、`BINARY`、`NUMBER`、`DATETIME`、`ROWID` 类型对象，并导出 `Date/Time/Timestamp/DateFromTicks/TimeFromTicks/TimestampFromTicks/Binary` 构造器。SQLite 驱动按 CPython 行为提供 `Date/Time/Timestamp` 与 `Binary`（`memoryview`）；五个全大写类型对象是公共层补充，不承诺 CPython 也有。

### 3.4 `ConnectionBase`

```python
class ConnectionBase:
    Warning = Warning
    Error = Error
    # ... 其余异常类属性

    def cursor(self, factory=None): ...
    def commit(self): ...
    def rollback(self): ...
    def transaction(self): ...        # PyOnLua 扩展：返回 TransactionBase；默认 NotSupportedError
    def close(self): ...
    @property
    def closed(self): ...
    @property
    def in_transaction(self): ...
    def execute(self, sql, params=None): ...
    def executemany(self, sql, seq_of_params): ...
    def __enter__(self): ...
    def __exit__(self, exc_type, exc, tb): ...
```

公共层只实现状态检查、上下文管理和快捷方式；`cursor/commit/rollback/close` 由驱动覆写。
`transaction()` 是 PyOnLua 扩展钩子（非 PEP 249），驱动可返回 `dbapi.ext.TransactionBase` 形状的事务对象。

### 3.5 `CursorBase`

```python
class CursorBase:
    arraysize = 1
    description = None
    rowcount = -1
    lastrowid = None

    def execute(self, sql, params=None): ...
    def executemany(self, sql, seq_of_params): ...
    def fetchone(self): ...
    def fetchmany(self, size=None): ...
    def fetchall(self): ...
    def close(self): ...
    def setinputsizes(self, sizes): pass
    def setoutputsize(self, size, column=None): pass
    def __iter__(self): return self
    def __next__(self): ...
```

约定：

- 驱动实现 `_execute(sql, params)`、`_fetchmany(n)`、`_close()`、`_reset()`；
- 公共层负责 `fetchone/fetchmany/fetchall` 的统一形状、`arraysize` 默认值、`StopIteration`；
- 行默认是 tuple；存在 `row_factory` 时由驱动/公共层调用 `row_factory(cursor, row)`；
- `description` 为 7 元组；SQLite 只填第 0 项列名，其余 `None`（CPython 同）。

### 3.6 参数风格

公共层提供常量与校验：

```python
QMark = "qmark"
Numeric = "numeric"
Named = "named"
Format = "format"
PyFormat = "pyformat"
```

不在公共层把 `?` 改写为 `%s` 或 `%(name)s`。驱动声明 `paramstyle`，并自行处理 SQL 占位符。SQLite 驱动支持：

- `?` 位置参数 + 序列；
- `?NNN` 编号；
- `:name` / `@name` / `$name` + dict；
- 不支持 `%s` / `%(name)s` 字符串插值。

### 3.7 扩展接口 `db/dbapi/ext.pyl`（非 PEP 249）

扩展接口与 PEP 249 公共层同包但独立文件：**只依赖 `db.dbapi` 的异常类，不 import 任何驱动**；抽象方法默认抛 `NotSupportedError`，驱动按需覆写，不改变默认行为。

访问方式：`from db.dbapi.ext import RowBase`，或 `import dbapi` 后 `dbapi.ext.RowBase`（顶层 `dbapi` 是模块 shim，不支持 `import dbapi.ext`）。

| 对象 | 接口/语义 |
|---|---|
| `RowBase` | `keys()`、`__len__`、`__iter__`、`__getitem__`、`as_tuple()`；前四项默认 `NotSupportedError`。不定义 `__eq__/__hash__`，不覆盖驱动的 tuple 值语义 |
| `check_row(obj)` | `RowBase` 实例或鸭子检测（`keys` + 下标 + 可迭代 + `len`） |
| `TransactionBase` | `active`、`commit()`、`rollback()`、`savepoint(name=None)`；`__enter__/__exit__`（正常 commit、异常 rollback；已不 active 时跳过） |
| `SavepointBase` | `name`、`release()`、`rollback()`；`__enter__/__exit__`（正常 release、异常 rollback） |
| `ConnectionPoolBase` | `acquire(timeout=None)`、`release(conn)`、`close()`、`closed`；`__enter__` 取连接、`__exit__` 归还 |
| `Column` / `DescriptionBase` / `describe()` | 列元数据视图；`Column.as_tuple()` 生成 7 元组；`describe(cursor.description)` 得到 `DescriptionBase`（`names/as_tuples/by_name`）。不改 `Cursor.description` |
| `AdapterBase` / `ConverterBase` / `TypeRegistry` | 适配/转换抽象与注册表；按精确 `type(value)` 与 `type_code` 查表，未命中返回原值 |
| `ErrorInfo` / `error_info(exc)` | 结构化错误信息（`code/name/sqlstate/message/detail`）；从异常读取 `sqlite_errorcode/sqlite_errorname` 等属性 |
| `IsolationLevel` / `check_isolation()` | 跨驱动隔离级别常量（`AUTOCOMMIT/DEFAULT/READ_*/REPEATABLE_READ/SERIALIZABLE`）与校验 |
| `DriverInfo` / `ServerInfo` | 驱动/服务端版本与 `capabilities`，`supports(feature)` 探测 |
| `PreparedStatementBase` | `prepare(sql)`、`execute(params=None)`、`close()`、`closed` |
| `AsyncConnectionBase` / `AsyncCursorBase` | await 版 `cursor/commit/rollback/close/execute/executemany/fetch*`；`__aenter__/__aexit__`、`__aiter__/__anext__`。当前无异步驱动落地，仅形状预留 |

SQLite 驱动接线（本轮仅两项）：

- `sqlite3.Row` 继承 `RowBase`（`isinstance(row, dbapi.ext.RowBase)` 成立），其余行语义不变；
- 新增 `sqlite3.Transaction(TransactionBase)` 与 `Connection.transaction()`：包装连接当前的隐式事务，`with con.transaction():` 正常提交、异常回滚；**不支持嵌套**，保存点留待后续。

### 3.8 连接管理扩展 `db/dbapi/ext_conn.pyl`（非 PEP 249）

供连接池、连接建立、重连场景复用；只依赖 `db.dbapi` 异常与 `time`，不改变驱动默认行为。访问方式：`from db.dbapi.ext_conn import Timeout, RetryPolicy` 或 `dbapi.ext_conn.*`。

| 对象 | 接口/语义 |
|---|---|
| `Timeout(seconds=None)` | `None` 不限时；构造即 `start()`。`start()` 重设 deadline；`remaining()`（不限时 `None`）；`expired()`；`check()` 超时抛 `TimeoutError`；`__enter__`、`__float__` |
| `RetryPolicy(max_attempts=3, delay=0.0, backoff=1.0, max_delay=None, retry_on=None)` | 默认重试 `OperationalError/InterfaceError`；`should_retry(exc, attempt)`、`delay_for(attempt)`（指数退避 + 上限）、`sleep(attempt)`、`run(fn, *args, **kwds)`（耗尽/不可重试时重抛） |

`Timeout` 与 `RetryPolicy` 相互独立：`RetryPolicy.run()` 不内置超时，需要时由调用方组合 `Timeout` 或连接池超时。

---

## 4. SQLite 前端 `stdlib/db/drivers/sqlite3.pyl`

### 4.1 模块面

```python
apilevel = "2.0"
threadsafety = 1
paramstyle = "qmark"
sqlite_version = ...
sqlite_version_info = (...)
connect(database, *, timeout=5.0, detect_types=0,
        isolation_level="", check_same_thread=True,
        factory=None, cached_statements=128,
        uri=False, autocommit=LEGACY_TRANSACTION_CONTROL) -> Connection
```

异常、`Date/Time/Timestamp`、`Binary`、`Row`、`Transaction` 从公共层/SQLite 前端导出。

SQLite 专有常量（至少）：

- `PARSE_DECLTYPES = 1`、`PARSE_COLNAMES = 2`（P1 实现）；
- `LEGACY_TRANSACTION_CONTROL = -1`；
- `SQLITE_OK/ROW/DONE`、常用 `SQLITE_*` 错误码（P1/P2）；
- `sqlite_version`、`sqlite_version_info`。

### 4.2 `Connection`

持有 `_db`（`_sqlite3.pil` 连接对象），脚本状态：

- `isolation_level`：默认 `""`（legacy）；`None` 为 autocommit；
- `row_factory`、`text_factory`；
- `in_transaction`：`not _db.autocommit()`；
- `total_changes`、`isolation_level`。

行为：

- `cursor()` 创建 `Cursor`；
- `commit()`/`rollback()`：有事务时执行 `COMMIT`/`ROLLBACK`，无事务时 no-op；
- `close()`：关闭连接；不隐式提交；由 `sqlite3_close_v2` 回滚未决事务；
- `execute/executemany/executescript` 快捷方式；
- `__enter__` 返回自身，`__exit__` 正常提交、异常回滚。

**实施备注（相对 CPython 3.15.2）**：未提供 `autocommit` 可读写属性（CPython 3.12+ 有；本仓只在 `connect(autocommit=...)` 生效，读 `conn.autocommit` 报 `AttributeError`）；`cursor(factory)` 的本仓约定是 `factory(Cursor) -> 类`，CPython 为 `factory(connection) -> 游标实例`，故 `conn.cursor(MyCursor)` 在本仓不可用。

### 4.3 `Cursor`

持有当前语句状态与 `_db`；实现：

- `execute(sql, params=None)`：重置旧语句，准备 SQL，参数绑定，按需 BEGIN，执行/保留结果；
- `executemany(sql, seq_of_params)`：只允许 DML；逐项绑定执行，累加 `rowcount`；
- `fetchone/fetchmany/fetchall`：从原生 statement 逐行/批量取；
- `description`：7 元组列表；
- `rowcount`：DML 为 `sqlite3_changes()`，SELECT/DDL 为 `-1`；
- `lastrowid`：`sqlite3_last_insert_rowid()`；
- `close()`：finalize 语句，之后操作抛 `ProgrammingError`；
- 迭代器：`iter(cursor) is cursor`，`__next__` 调 `fetchone()`。

### 4.4 `Row`

按 CPython 行为实现：

- 同时保存 tuple 与 description；
- 支持整数下标、字符串列名（大小写不敏感）、切片；
- `keys()`、`__len__`、`__iter__`、`__eq__`、`__hash__`；
- `row_factory(cursor, row)` 的默认值为 `None`（返回 tuple）。

**实施备注（相对 CPython 3.15.2）**：`keys()` 返回转为小写后的列名（CPython 保留原始大小写）；`__eq__/__hash__` 只比较值元组（CPython 连同 description 的列名一起比较）。

### 4.5 参数绑定

脚本层把参数规范化后交给原生：

- 序列（仅 tuple/list）→ 逐值规范化后的 list，按位置绑定；
- `dict`（含子类）→ 逐值规范化后的 dict 原样传给原生，原生按 `sqlite3_bind_parameter_name` 查键；
- `None` 显式传入 → `ProgrammingError("parameters are of unsupported type")`；
- 绑定值类型：`None/int/float/str/bytes`（含 `bool→int`、`bytearray/memoryview` 转 bytes）；
- 超出 int64 抛 `OverflowError`；
- 参数数量/命名不匹配由原生返回错误，脚本转 `ProgrammingError`。

**实施备注（相对 CPython 3.15.2）**：非 list/tuple 的序列（如 `range`、自定义序列）本仓报 `parameters are of unsupported type`（CPython 接受任意序列）；命名占位符配序列参数本仓按位置绑定（CPython 3.14 起抛 `ProgrammingError`）。

---

## 5. 原生层 `_sqlite3.pil`

### 5.1 动态加载

`src/ext/sqlite3/sqlite_core.c` 只包含 `host/pylua_ext.h` 与系统头，不依赖 SQLite 头文件；手写最小函数表：

```c
typedef struct SqliteApi {
  int (*open_v2)(const char*, void**, int, const char*);
  int (*close_v2)(void*);
  int (*prepare_v2)(void*, const char*, int, void**, const char**);
  int (*step)(void*);
  int (*finalize)(void*);
  int (*reset)(void*);
  int (*clear_bindings)(void*);
  int (*bind_parameter_count)(void*);
  const char* (*bind_parameter_name)(void*, int);
  int (*bind_null)(void*, int);
  int (*bind_int64)(void*, int, long long);
  int (*bind_double)(void*, int, double);
  int (*bind_text)(void*, int, const char*, int, void(*)(void*));
  int (*bind_blob)(void*, int, const void*, int, void(*)(void*));
  int (*column_count)(void*);
  const char* (*column_name)(void*, int);
  int (*column_type)(void*, int);
  long long (*column_int64)(void*, int);
  double (*column_double)(void*, int);
  const unsigned char* (*column_text)(void*, int);
  const void* (*column_blob)(void*, int);
  int (*column_bytes)(void*, int);
  int (*errcode)(void*);
  int (*extended_errcode)(void*);
  const char* (*errmsg)(void*);
  const char* (*errstr)(int);
  int (*changes)(void*);
  long long (*last_insert_rowid)(void*);
  int (*get_autocommit)(void*);
  int (*total_changes)(void*);
  int (*busy_timeout)(void*, int);
  int (*stmt_readonly)(void*);
  const char* (*libversion)(void);
  /* P1/P2 可追加：column_decltype、backup_*、blob_*、serialize/deserialize 等 */
} SqliteApi;
```

加载顺序：

- Windows：`sqlite3.dll`（`.pil`/exe 同目录）→ `winsqlite3.dll`（System32）；
- POSIX：`libsqlite3.so.0` → `libsqlite3.so` → `libsqlite3.dylib`；
- 进程级加载一次，加锁；失败时 `_sqlite3` 仍可导入，`connect()` 抛 `InterfaceError`，便于单独使用 `dbapi` 公共层。

参考先例：`_ssl.pil` 的 `LoadLibraryExW/GetProcAddress`、`dlopen/dlsym` 与函数表模式。

### 5.2 导出与对象

```c
pyl_value pyl_module__sqlite3(const pyl_ApiV1* api, pyl_vm* vm, ...);
```

模块导出：

- `available`（int）；
- `libversion`（str）；
- `load_error()`（str，加载失败原因；成功为空串）；
- `connect(path, timeout, uri)` -> 连接插件对象（失败抛异常）。
  **实施备注**：比设计多一个 `uri` 参数（非 0 时 `open_v2` 置 `SQLITE_OPEN_URI`，
  供 `sqlite3.connect(..., uri=True)` 使用）。

连接插件对象方法：

- `cursor()` -> cursor 插件对象；
- `close()`；
- `exec(sql)`：用于 BEGIN/COMMIT/ROLLBACK/DDL/executescript（可含多条语句）；
- `autocommit()` -> int；
- `total_changes()` -> int；
- `last_insert_rowid()` -> int；
- `errorcode()` / `errorname()`：最近一次失败的扩展码与名称（**实施追加**，供
  连接/游标的 `sqlite_errorcode`/`sqlite_errorname` 属性）。

游标插件对象方法：

- `execute(sql, params, begin_mode, dml_only)` -> meta `(is_dml, ncols)`；
  **实施备注**：`dml_only` 为 legacy 事务语义——非 0 时只在 DML 语句上执行
  `begin_mode`（PEP 249 模式传 0，任何语句前都 BEGIN）；
- `executemany(sql, seq, begin_mode)` -> 累计 changes（非 DML 直接
  `ProgrammingError`；序参由脚本物化为 list/tuple）；
- `fetchone()` -> `row | None`；
- `fetchmany(n)` -> `rows`（空则 `[]`）；
- `fetchall()` -> `rows`；
- `description()` -> names list；
- `rowcount()` -> int；
- `lastrowid()` -> int；
- `reset()`/`close()`。

**错误协议（v5，异常优先）**：所有可失败方法直接抛出脚本层已定义的异常实例——`OperationalError` / `IntegrityError` / `ProgrammingError` / `DatabaseError` 等，由 `raise_exception(vm, "db.dbapi", "OperationalError", msg)` 抛出（消息带主/扩展错误码）。异常类定义在 `db.dbapi`（顶层 `dbapi`/`sqlite3` 是转发 shim），驱动一定先导入该模块；**裸 `import _sqlite3` 时查找失败回落 `RuntimeError`**，`_sqlite3` 仅供驱动内部使用。不再返回 `[value, error]` 元组，脚本前端也不再逐项解包映射错误码。

**值语义保持**：`fetchone()` 无行返回 `None`、`fetchmany()` 空返回 `[]`、`in_transaction` 返回 bool、"没有数据 / 稍后重试"不进入异常通道；非阻塞 I/O 的 `EAGAIN`/`EWOULDBLOCK`/select 超时属正常分支。

### 5.3 绑定与列

- 位置参数：`params` 为 list，按 `sqlite3_bind_parameter_count` 顺序绑定；
- 命名参数：脚本传 `[[name, value], ...]`；原生对每个参数调用 `sqlite3_bind_parameter_name`，去掉 `:`/`@`/`$` 前缀后查找；
- 文本/BLOB 使用 `SQLITE_TRANSIENT`（`(sqlite3_destructor_type)-1`），由 SQLite 拷贝；
- 列值：`SQLITE_NULL→None`、`INTEGER→int`、`FLOAT→float`、`TEXT→str`（按 `column_bytes` 长度，支持内嵌 NUL）、`BLOB→bytes`；
- `description` 只取列名；7 元组由脚本构造。

### 5.4 事务与 rowcount

- prepare 后由原生返回 `is_dml`（按 CPython 首关键字 `INSERT/UPDATE/DELETE/REPLACE` 判定）；
- 脚本在 `sqlite3_get_autocommit()` 为真且 `isolation_level is not None` 时，把 `BEGIN <level>` 作为 `begin_mode` 传入；
- `commit/rollback` 由脚本先查 `autocommit`，有事务才发 SQL；
- `rowcount`：DML 用 `sqlite3_changes()`；SELECT/DDL 为 `-1`；
- `close()` 不隐式提交；`sqlite3_close_v2` 负责最终回滚。

### 5.5 生命周期

- 游标 `free` 只调用 `sqlite3_finalize`；
- 连接 `free` 调用 `sqlite3_close_v2`；
- 不在 `free` 中调用 VM/API；
- 连接对象与游标对象不跨 VM 传递；多 VM 各自独立连接；
- 连接关闭后游标操作返回 `SQLITE_MISUSE`/错误，脚本转 `ProgrammingError`。

---

## 6. 接口分层（P0/P1/P2）

| 层级 | 内容 |
|---|---|
| **P0** | `apilevel/threadsafety/paramstyle`；`connect`；Connection `cursor/commit/rollback/close` + 异常属性；Cursor `execute/executemany/fetchone/fetchmany/fetchall/description/rowcount/arraysize/close/iter`；异常层级；qmark + named；`None/int/float/str/bytes`；legacy 事务；基本错误映射 |
| **P1** | `Row`/`row_factory`、`lastrowid`、`total_changes`、`in_transaction`、`Connection.execute/executemany/executescript`、连接上下文管理器、`isolation_level`/`autocommit`、`executemany` 生成器、`sqlite_errorcode/sqlite_errorname`、`text_factory` |
| **P2/SQLite 专有** | `backup`、UDF/聚合/窗口、`blobopen`、`serialize/deserialize`、`setlimit/getconfig`、authorizer/trace/progress、`load_extension`、`complete_statement`、SQLite 错误码常量全集 |
| **不承诺** | `format/pyformat` 插值、`callproc`、`nextset`、`scroll`、`Decimal` 自动适配、跨数据库 SQL 方言统一 |

**兼容口径（2026-12-04）**：以 CPython 3.15.2 为语义基线，只要求**主要接口兼容**——模块可导入、常用 API 存在且签名一致、按 CPython 写法可调用；不要求行为逐项一致。已对齐：`connect`（含 `autocommit=`/`factory=`/`uri=`）、`Connection` 的 `cursor/commit/rollback/close/execute/executemany/executescript` 与上下文管理器、`isolation_level/in_transaction/total_changes/row_factory/text_factory`、`Cursor` 的 `execute/executemany/executescript/fetchone/fetchmany/fetchall/close/setinputsizes/setoutputsize` 与迭代、`Row`、异常层级与 `sqlite_errorcode/sqlite_errorname`。未对齐的接口缺口（`Connection.autocommit` 属性、`cursor(factory)` 约定、P2 面）与行为差异逐条见[已知问题](已知问题.md) §3.3。

---

## 7. 错误映射

主错误码 → 异常：

| 主码 | 异常 |
|---|---|
| `SQLITE_INTERNAL/NOTFOUND` | `InternalError` |
| `SQLITE_NOMEM` | `MemoryError` |
| `SQLITE_ERROR/PERM/ABORT/BUSY/LOCKED/READONLY/INTERRUPT/IOERR/FULL/CANTOPEN/PROTOCOL/EMPTY/SCHEMA` | `OperationalError` |
| `SQLITE_CORRUPT` | `DatabaseError` |
| `SQLITE_TOOBIG` | `DataError` |
| `SQLITE_CONSTRAINT/MISMATCH` | `IntegrityError` |
| `SQLITE_MISUSE/RANGE` | `InterfaceError` |
| 其他 | `DatabaseError` |

驱动自身错误（关闭连接/游标、参数数量/命名不匹配、多语句、不支持类型、只读语句 `executemany`）→ `ProgrammingError`。SQL 语法错误是 `OperationalError`（CPython 同）。

**实施备注（相对 CPython 3.15.2）**：代码兜底为 `OperationalError`（`sqlite_core.c` `exc_class_for` 的 `default` 分支），即上表“其他”一行（`SQLITE_NOLFS/AUTH/FORMAT/NOTADB/NOTICE/WARNING` 等未列明主码）本仓实际抛 `OperationalError`，CPython 与上表为 `DatabaseError`；`sqlite_errorname` 只覆盖主码与约束扩展码，其余为 `SQLITE_UNKNOWN_ERROR`（CPython 覆盖全部扩展码，未知为 `unknown`）。见[已知问题](已知问题.md) §3.3。

`sqlite_errorcode` 使用扩展码，`sqlite_errorname` 查表；P1 实现。

---

## 8. 实施步骤

1. **`stdlib/db/dbapi/__init__.pyl`**：异常、类型对象、`ConnectionBase`、`CursorBase`、参数风格常量；登记 `tools/embed_stdlib.py` 的 `PACKAGES`（`db` 包），顶层 `stdlib/dbapi.pyl` 留 shim。
2. **`src/ext/sqlite3/sqlite_core.c`**：动态加载函数表、连接/游标插件对象、**异常优先错误协议**（`raise_exception("db.dbapi", "...Error", msg)`）；`build.sh` 增加 `_sqlite3.pil` 编译块，`CMakeLists.txt` 增加 MODULE 目标；产物 `build/Lib/_sqlite3.pil`。
3. **`stdlib/db/drivers/sqlite3.pyl`**：`connect`、`Connection`/`Cursor`/`Row`、异常类定义与原生抛错对齐、事务、参数规范化（`from db import dbapi`）；登记 `PACKAGES`，顶层 `stdlib/sqlite3.pyl` 留 shim。
4. **测试**（ABI v5 轮已占用 584–587；DB-API 用例顺延）：
   - `tests/suite/dbapi_compliance.py`（无 `.out`，helper；用 `.py` 后缀以便同一
     脚本在 CPython 下也能导入——套件 runner 只扫描 `.pyl`，不会当成用例）；
   - `588_dbapi_core.pyl`：模块属性、异常层级、类型对象、基类状态；
   - `589_sqlite3_basic.pyl`：`:memory:` CRUD、fetchone/fetchmany/fetchall、description、rowcount、lastrowid、close；
   - `590_sqlite3_params_tx.pyl`：qmark/named、executemany、类型往返、legacy BEGIN/commit/rollback、close 不提交、上下文管理器；
   - `591_sqlite3_errors.pyl`：语法/约束/关闭/绑定错误映射（直接断言抛出的异常类型）；
   - `592_sqlite3_extras.pyl`（实施追加）：PyOnLua 独有扩展面（连接级
     `sqlite_errorcode`/`sqlite_errorname`、`executescript`、快捷方式、
     `factory`/`uri`、`Binary`/`Row` 语义），不与 CPython 对拍；
   - `593_pkg_layout.pyl`（包布局追加）：`db`/`debugger` 包与顶层 shim 的类同一性、
     父包属性、`__module__` 取值。
     589–591 的确定性输出录制于 CPython 3.12.8，2026-12-04 用 CPython 3.15.2 复核：
     590/591 逐字节一致；589 除 `fetchmany 0`/`fetchmany neg` 两行外一致（CPython 3.15
     起 `fetchmany(0)` 返回 `[]`、负值抛 `ValueError`，本仓保留 3.12 语义，见
     [已知问题](已知问题.md) §3.3）。SQLite 版本差异只体现在 `sqlite_version`，
     用例不打印版本号。
5. **文档与构建同步**：`docs/标准库说明.md`、`docs/已知问题.md`、`docs/Python兼容路线图.md`；注明动态后端、平台差异、无 embed `.pil`、P0/P1 边界。
6. **提交边界**（实际执行）：按功能拆 4 个提交——公共层+前端脚本、原生低层+构建接线、
   用例与对拍基线、文档同步；只 stage DB 相关文件。

---

## 9. 验证

- 构建：`C:\Tools\Git\bin\bash.exe -lc "./build.sh release"`（2026-12-04 通过，产物
  `build/Lib/_sqlite3.pil` + Windows `build/Lib/sqlite3.dll`）；
- suite：`build/pylua.exe --test-suite tests/suite`（2026-12-04 基线 403 passed / 0 failed，含 588–593；当前总数见最新门禁记录）；
- C++：`build/tests.exe`（2026-12-04 基线 34001 passed / 0 failed）；
- `build.sh check`：trav_check / 指针卫生 / R16-R17 对照全过；
- 动态库回退：移走 `sqlite3.dll` 后从 `System32\winsqlite3.dll` 加载成功；
- 生命周期压力：1500 轮连接/游标 churn、200 游标挂同一连接、500 次约束错误、
  连接对象先于游标回收——无崩溃/无悬垂（原生 Conn 引用计数）；
- 可选 `MIMALLOC=1` 同套回归。

---

## 10. 风险与边界

- `winsqlite3.dll` 是 Windows 系统组件，版本/编译选项随 OS 变化；本轮不保证与 CPython 自带 SQLite 完全同版。后续可在不改 DB-API 层的前提下增加 vendored SQLite 后端。
- `db`、`debugger` 包已登记 `tools/embed_stdlib.py` 的 `PACKAGES`，可随内嵌构建装载；`_sqlite3.pil` 仍必须外置（单文件 embed 不含 `.pil`）。`email`/`html`/`http`/`urllib`/`xml` 暂不入内嵌表。
- 标量 UDF（`create_function`，含 `narg=-1`/`deterministic`）与 `register_converter`/`PARSE_DECLTYPES`/`PARSE_COLNAMES` 已实现（2026-12-14）；聚合函数、窗口函数、collation、trace/authorizer/progress 等其余回调类扩展仍未做，避免 VM 重入与根管理复杂度的其余部分。
- 不承诺跨数据库的 SQL 方言、事务隔离级别、自增/upsert/JSON/RETURNING 行为一致。
- 实施当时工作区有父任务未提交的 `logging.pyl`/`unittest.pyl` 与 573/574 测试，DB 实施与提交已按隔离原则处理（历史备注）。

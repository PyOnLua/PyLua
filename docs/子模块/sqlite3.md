# sqlite3 模块使用说明及示例

> 模块名：`sqlite3`（脚本前端 `stdlib/db/drivers/sqlite3.pyl`，顶层 `stdlib/sqlite3.pyl` 为兼容 shim）+ `_sqlite3.pil`（外置原生插件，源码 `src/ext/sqlite3/sqlite_core.cpp`）
> 接口基线：PEP 249（DB-API 2.0）+ CPython 3.15.2 `sqlite3` 常用接口子集；口径为**主要接口兼容**，偏差见 §6
> 后端：运行期动态加载系统 SQLite（不 vendor、不链接 SQLite 导入库），版本随系统变化
> 回归用例：`tests/suite/589_sqlite3_basic.pyl`、`590_sqlite3_params_tx.pyl`、`591_sqlite3_errors.pyl`、`592_sqlite3_extras.pyl`、`638_sqlite_close.pyl`、`648_sqlite_bind_script.pyl`、`688_sqlite_bind_name.pyl`、`691_sqlite_audit08.pyl`、`722_sqlite_connect_errmsg.pyl`、`735_sqlite_orm_extras.pyl`、`739_sqlite_udf_converters.pyl`、`748_sqlite_reentry_guard.pyl`
> 相关：[db.dbapi 公共层](../标准库说明.md)、[已知问题](../已知问题.md)、[MySQL/MariaDB/PostgreSQL/Redis 驱动文档](../标准库说明.md)、[嵌入指南](../嵌入指南.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import sqlite3
  ▼
stdlib/sqlite3.pyl                   兼容 shim（仅 from db.drivers.sqlite3 import *）
  ▼
stdlib/db/drivers/sqlite3.pyl        脚本驱动前端
  │  connect/Connection/Cursor/Row/Transaction
  │  参数规范化、占位符参数绑定、类型适配/转换、事务控制、UDF 注册
  ▼
stdlib/db/dbapi/__init__.pyl         PEP 249 公共层
  │  异常层级、DB-API 类型对象、ConnectionBase/CursorBase、ext 扩展基类
  ▼
build/Lib/_sqlite3.pil               外置原生插件（C++，ABI v12）
  │  src/ext/sqlite3/sqlite_core.cpp
  │  句柄 + 原语：open/prepare/step/bind/column/fetch/close、
  │  create_function、errorcode/errorname、libversion 等
  ▼
运行期动态加载的系统 SQLite 动态库
```

- **脚本前端**：提供与 CPython `sqlite3` 接近的模块形状（`connect`、`Connection`、`Cursor`、`Row`、异常、常量、类型构造器、转换器/适配器、`complete_statement`、`Binary`、`create_function` 包装），并承担参数归一、事务模式切换、游标生命周期管理等逻辑。
- **公共层 `db.dbapi`**：定义 PEP 249 异常层级与 `ConnectionBase`/`CursorBase`。驱动把异常类原样再导出，因此 `sqlite3.IntegrityError is db.dbapi.IntegrityError` 为 `True`，与其他数据库驱动捕获同一套异常类型。
- **原生插件 `_sqlite3.pil`**：只做 SQLite C API 的薄封装，不依赖 `sqlite3.h` 编译期头文件；所有 SQLite 符号在首次使用时按函数名从动态库解析。
- **系统 SQLite 动态加载**：
  - Windows：优先加载 `_sqlite3.pil` 所在目录（即 `Lib/`）或可执行文件同目录下的 `sqlite3.dll`，再回退 `System32\winsqlite3.dll`；
  - POSIX：`libsqlite3.so.0` → `libsqlite3.so` → macOS `libsqlite3.dylib`；
  - 动态库在进程内常驻，不卸载；SQLite 版本由 `sqlite3.sqlite_version` / `sqlite_version_info` 反映。
- **缺失 SQLite 库时**：`import sqlite3` 仍可成功（`sqlite_version` 为空串、`sqlite_version_info` 为空元组），调用 `connect()` 才抛 `sqlite3.InterfaceError`。部署时需确保系统有 SQLite 动态库，Windows 构建还会把 `tools/sqlite3-win/<arch>/sqlite3.dll` 复制到 `build/Lib/`。
- **无跨 VM 全局可变状态**：连接、游标、转换器/适配器表、UDF 都归属当前 VM；不同 VM 线程各自导入并使用本模块。连接对象本身不跨线程共享（单 VM 线程模型，见 §6）。

### 1.2 生命周期与根

- 原生连接句柄由插件对象与各游标共享所有权（`shared_ptr<Conn>`）；最后一个引用归零时调用 `sqlite3_close_v2` 延迟关闭。
- `Connection.close()` 会先关闭连接持有的全部游标，再关闭原生连接；底层延迟关闭的语义保证语句释放后文件句柄/锁才真正回收，因此**推荐显式 `close()`**（或 `with` 语句，但 `with` 只管事务不关闭连接）。
- 游标 `close()` 幂等；未显式关闭的游标在 GC 回收时通过 `__del__` 关闭并从连接游标表摘除，长连接反复 `conn.execute()` 不会无限累积原生游标。
- 连接关闭后，其游标和连接自身的 `execute/cursor/commit/rollback/in_transaction/total_changes` 等操作抛 `ProgrammingError`（`Cannot operate on a closed database.` / `Cannot operate on a closed cursor.`）。
- `_sqlite3` 插件原生层按 `db.dbapi` 模块名查找异常类；只 `import _sqlite3` 而不加载 `sqlite3`/`db.dbapi` 时，SQL 错误会回落为 `RuntimeError`。业务代码应始终 `import sqlite3`（或 `db.drivers.sqlite3`）。

---

## 2. 模块接口

### 2.1 模块元信息与常量

| 名称 | 值/说明 |
|---|---|
| `apilevel` | `'2.0'` |
| `threadsafety` | `1`（模块可跨线程共享，连接对象不跨线程；单 VM 线程模型） |
| `paramstyle` | `'qmark'`（仅支持 qmark 与命名占位符，不做 `%s` 插值） |
| `sqlite_version` | 系统 SQLite 版本字符串，如 `'3.54.1'`；库缺失时为 `''` |
| `sqlite_version_info` | 版本整数元组，如 `(3, 54, 1)` |
| `PARSE_DECLTYPES` | `1`，按建表声明类型启用转换器 |
| `PARSE_COLNAMES` | `2`，按列名别名 `[type]` 启用转换器 |
| `LEGACY_TRANSACTION_CONTROL` | `-1`，默认事务控制模式 |
| `SQLITE_OK` … `SQLITE_NOTADB` | `0` … `26` 的 SQLite 主错误码常量 |
| `SQLITE_ROW` / `SQLITE_DONE` | `100` / `101` |
| `Date` / `Time` / `Timestamp` | `datetime.date` / `datetime.time` / `datetime.datetime` 别名 |
| `DateFromTicks` / `TimeFromTicks` / `TimestampFromTicks` | 按本地时间从 ticks 构造日期/时间 |
| `STRING` / `BINARY` / `NUMBER` / `DATETIME` / `ROWID` | PEP 249 类型对象（`description` 中类型码恒为 `None`） |
| `Binary(data)` | 返回 `memoryview(bytes(data))`（CPython `sqlite3.Binary` 形状） |

### 2.2 异常层级

```text
Exception
└── Warning
Error
├── InterfaceError
└── DatabaseError
    ├── DataError
    ├── OperationalError
    ├── IntegrityError
    ├── InternalError
    ├── ProgrammingError
    └── NotSupportedError
```

- 所有异常类来自 `db.dbapi`，与其它驱动共用同一对象；捕获 `sqlite3.Error` / `sqlite3.DatabaseError` 等按标准层级工作。
- SQL 错误由原生层按 SQLite 主错误码映射：语法错误、无表/无列等 → `OperationalError`；约束冲突 → `IntegrityError`；驱动侧参数/状态错误 → `ProgrammingError`；缺 SQLite 动态库 → `InterfaceError`。
- 异常实例带 `sqlite_errorcode` 与 `sqlite_errorname` 属性（例如 `2067` / `'SQLITE_CONSTRAINT_UNIQUE'`）；连接与游标也额外暴露同名只读属性（见 §3）。
- `Connection` 实例/子类上还挂了异常类别名（`con.Error`、`con.IntegrityError` 等，继承自 `db.dbapi.ConnectionBase`），兼容 PEP 249 扩展写法。

### 2.3 模块级函数

| 函数 | 说明 |
|---|---|
| `connect(database, *, timeout=5.0, detect_types=0, isolation_level='', check_same_thread=True, factory=None, cached_statements=128, uri=False, autocommit=LEGACY_TRANSACTION_CONTROL)` | 打开连接。`database` 必须为 `str`（`':memory:'`、文件路径或 `uri=True` 时的 URI）。`timeout` 以秒为单位设置 SQLite busy timeout。`factory` 为连接类/可调用对象，缺省 `Connection`。`check_same_thread` 与 `cached_statements` 收参但不生效（见 §6）。 |
| `register_converter(typename, converter)` | 注册类型转换器；`typename` 为 `str`，键按小写匹配；`converter` 必须可调用，接收 `bytes`。 |
| `register_adapter(type_, adapter)` | 注册参数适配器；按**精确类型**匹配，`adapter(value)` 的返回值再进入参数规范化。默认已为 `datetime.date/time/datetime` 注册 ISO 适配器。 |
| `complete_statement(sql)` | 判断 SQL 是否构成完整语句（以分号结束，识别字符串/注释/引号）。`sql` 非 `str` 抛 `TypeError`。 |
| `enable_callback_tracebacks(flag)` | 仅保存布尔标志以对齐接口；当前 UDF 异常统一转为 `OperationalError`，不打印回调回溯。 |

### 2.4 `connect()` 参数与事务模式

| 参数 | 默认 | 行为 |
|---|---|---|
| `database` | 必填 | 仅 `str`；非 `str` 抛 `TypeError('database must be str')`。`':memory:'` 为进程内临时库。 |
| `timeout` | `5.0` | 传给原生连接并设置 SQLite `busy_timeout`（秒 → 毫秒，钳制到 `int32` 上限）。 |
| `detect_types` | `0` | 位掩码：`PARSE_DECLTYPES` / `PARSE_COLNAMES`，控制查询结果是否按声明类型或列别名 `[type]` 查转换器。 |
| `isolation_level` | `''` | `None`、`''`、`'DEFERRED'`、`'IMMEDIATE'`、`'EXCLUSIVE'`（大小写不敏感，规范化为大写）；非法值抛 `ValueError`。 |
| `check_same_thread` | `True` | 收参不生效（单 VM 线程模型）。 |
| `factory` | `None` | 连接工厂：传入 `Connection` 子类或返回连接对象的可调用对象，以 `factory(database, ...)` 形式调用。 |
| `cached_statements` | `128` | 收参不生效；当前每条 `execute` 后 finalize 语句。 |
| `uri` | `False` | `True` 时把 `database` 按 SQLite URI 解析（如 `file::memory:?cache=shared`）。 |
| `autocommit` | `LEGACY_TRANSACTION_CONTROL` | 三态：`True` 自动提交；`False` PEP 249 模式（连接即 `BEGIN`，`commit`/`rollback` 后立即重开事务）；`LEGACY_TRANSACTION_CONTROL` 由 `isolation_level` 控制 DML 前隐式 `BEGIN`。非法值抛 `ValueError`。 |

**事务模式要点：**

- **legacy 默认**：`isolation_level=''` 时，DML 语句前由驱动自动执行 `BEGIN`；DDL 不开启事务；`commit()`/`rollback()` 结束当前事务。`isolation_level=None` 时不自动 `BEGIN`；`'DEFERRED'`/`'IMMEDIATE'`/`'EXCLUSIVE'` 分别以对应 `BEGIN` 形式开启。
- **`autocommit=True`**：不自动开启事务；`commit()`/`rollback()` 为 no-op；`in_transaction` 反映 SQLite 原生自动提交状态（通常为 `False`）。
- **`autocommit=False`**：构造时立即 `BEGIN`，每次 `commit()`/`rollback()` 后立即重新 `BEGIN`，所以 `in_transaction` 在连接打开期间通常保持 `True`（除非显式结束事务后尚未重开，驱动会自动重开）。
- **属性切换**：`con.autocommit = True` 时若存在未决事务会先 `COMMIT`；切到 `False` 时立即 `BEGIN`；切到 `LEGACY_TRANSACTION_CONTROL` 不改变当前事务。
- **上下文管理器**：`with connect(...) as con:` 正常退出调用 `commit()`，异常退出调用 `rollback()`，返回 `False` 不吞异常；**不会自动关闭连接**。

### 2.5 参数占位符与绑定规则

支持两类占位符：

- **qmark**：`?` 与 `?NNN`（位置参数）；
- **命名**：`:name`、`@name`、`$name`（字典参数，或按实现位置绑定，见 §6）。

参数容器只接受 `None`、`list`、`tuple`、`dict`（或 `dict` 子类）：

```python
cur.execute("insert into t(a, b) values (?, ?)", (1, "x"))
cur.execute("insert into t(a, b) values (?, ?)", [1, "x"])
cur.execute("insert into t(a, b) values (:a, :b)", {"a": 1, "b": "x"})
cur.execute("select 1")                 # params 省略或 None
```

- `None` 表示无参数；对带占位符的语句会报绑定数量不匹配。
- 位置参数必须为 `list`/`tuple`；命名参数必须为 `dict`。用 `dict` 绑 qmark 会抛 `ProgrammingError('Binding 1 has no name, but you supplied a dictionary (which has only names).')`；用 `list`/`tuple` 绑命名占位符按位置绑定（偏差，见 §6）。
- 其他类型（如 `int`、`str`）抛 `ProgrammingError('parameters are of unsupported type')`。
- 绑定数量/名称不匹配抛 `ProgrammingError`，典型文案：
  - `Incorrect number of bindings supplied. The current statement uses 2, and there are 1 supplied.`
  - `You did not supply a value for binding parameter :x.`
- 一条 `execute` 只允许一条语句；多条语句抛 `ProgrammingError('You can only execute one statement at a time.')`，批量脚本用 `executescript()`。

### 2.6 Python 类型与 SQLite 类型映射

**参数侧（Python → SQLite）：**

| Python 值 | 绑定结果 |
|---|---|
| `None` | `NULL` |
| `bool` | `INTEGER`（`0`/`1`） |
| `int` | `INTEGER`（64 位有符号；超出范围抛 `OverflowError`） |
| `float` | `REAL` |
| `str` | `TEXT`（UTF-8） |
| `bytes` / `bytearray` / `memoryview` | `BLOB` |
| 已注册 adapter 的精确类型 | adapter 返回值继续按上表规范化 |
| `datetime.date/time/datetime` | 默认 adapter 转 ISO 文本（日期/时间用 `isoformat()`，日期时间用 `isoformat(' ')`） |
| 其他类型 | `ProgrammingError('Error binding parameter N: type \'...\' is not supported')` |

**结果侧（SQLite → Python，未启用转换器时）：**

| SQLite 存储类 | Python 值 |
|---|---|
| `NULL` | `None` |
| `INTEGER` | `int` |
| `REAL` | `float` |
| `TEXT` | `str`；`text_factory` 设为 `bytes` 时返回 `bytes`，设为可调用对象时以 UTF-8 字节串调用 |
| `BLOB` | `bytes` |

### 2.7 类型适配器与转换器

- **适配器**：`register_adapter(type_, adapter)` 按精确类型查表（不做继承匹配）；`adapter(value)` 的返回值再按参数类型规则处理。默认适配 `datetime.date`、`datetime.time`、`datetime.datetime`。
- **转换器**：`register_converter(typename, converter)` 键小写匹配；查询时：
  - `PARSE_DECLTYPES`：按建表声明类型的基础名（截到空白或 `(` 前并小写）查找转换器；
  - `PARSE_COLNAMES`：解析列别名中形如 `"col [typename]"` 的类型名，并从 `description` 的列名中剥离 `[typename]`；
  - 匹配到转换器且列值非 `NULL` 时，先把值转成 `bytes`（`TEXT` 用 UTF-8 原文，数值用其文本表示如 `b'12'`），再调用 `converter(bytes)`；`NULL` 不回调；
  - 未匹配到转换器的列仍按 `text_factory` 处理。
- 转换器异常会向上传播；`fetchmany`/`fetchall` 在启用转换器时逐行读取，转换器抛异常时只消费当前行，剩余行仍可继续读取。

### 2.8 `Connection` 接口

| 成员 | 说明 |
|---|---|
| `cursor(factory=None)` | 创建游标并登记到连接；`factory` 存在时调用 `factory(connection)`，使用其返回的游标对象。连接已关闭抛 `ProgrammingError`。 |
| `execute(sql, params=None)` | 创建游标并执行 SQL，返回该 `Cursor`。 |
| `executemany(sql, seq_of_params)` | 创建游标并批量执行 DML，返回该 `Cursor`。 |
| `executescript(sql)` | 创建游标并执行多条 SQL 脚本，返回该 `Cursor`。 |
| `commit()` / `rollback()` | 提交/回滚当前事务；连接关闭抛 `ProgrammingError`；`autocommit=True` 时 no-op。 |
| `transaction()` | PyOnLua 扩展：返回 `Transaction` 对象，包装连接当前隐式事务；不提供嵌套/保存点。 |
| `close()` | 关闭所有游标再关闭原生连接；幂等；**不提交**未决事务（由 SQLite 关闭时回滚）。 |
| `create_function(name, narg, func, *, deterministic=False)` | 注册标量 UDF。`narg` 为参数个数，`-1` 表示可变参数；`deterministic=True` 向 SQLite 声明确定性。 |
| `isolation_level` | 读写属性；赋值会按新隔离级别重算后续隐式 `BEGIN` SQL。 |
| `autocommit` | 读写属性；三态值见 §2.4；赋值校验非法值并处理事务切换。 |
| `in_transaction` | 只读布尔属性：当前原生连接是否处于事务中。 |
| `total_changes` | 只读整数：连接打开以来累计修改行数。 |
| `sqlite_errorcode` / `sqlite_errorname` | 只读：最近一次错误的扩展错误码/名称（无错误时为 `0` / `'SQLITE_OK'`）。 |
| `closed` | 只读布尔：连接是否已关闭（基类属性）。 |
| `detect_types` / `row_factory` / `text_factory` | 普通属性；`row_factory` 默认 `None`，`text_factory` 默认 `str`。 |

**UDF 约定：**

- 支持固定参数个数与 `narg=-1` 可变参数；`func` 接收 SQLite 值（`None`/`int`/`float`/`str`/`bytes`）。
- 返回值支持 `None`、`int`、`float`、`str`、`bytes` 等 SQLite 可绑定类型。
- `func` 抛异常时，SQLite 侧得到 `OperationalError('user-defined function raised exception')`；`enable_callback_tracebacks` 仅保存标志，不改变该行为。
- 同名 UDF 可重复注册覆盖。

### 2.9 `Cursor` 接口与属性

| 成员/属性 | 说明 |
|---|---|
| `execute(sql, params=None)` | 执行单条语句，返回 `self`。`sql` 非 `str` 抛 `TypeError`。 |
| `executemany(sql, seq_of_params)` | 对 DML 批量绑定执行；参数序列在脚本层先物化为 list（支持生成器）；返回 `self`；非 DML 语句抛 `ProgrammingError`。 |
| `executescript(sql)` | 执行多条 SQL 脚本；会先提交当前未决事务并清空旧结果集；`rowcount = -1`；返回 `self`。 |
| `fetchone()` | 取一行，无行返回 `None`；返回前应用 `row_factory`。 |
| `fetchmany(size=None)` | 取 `size` 行；`size` 缺省用 `arraysize`；`size <= 0` 返回剩余全部行（偏差，见 §6）。 |
| `fetchall()` | 取剩余全部行，返回 `list`。 |
| `__iter__` / `__next__` | 逐行迭代直到 `StopIteration`。 |
| `close()` | 关闭游标并置关闭状态；幂等；重复执行/读取抛 `ProgrammingError`。 |
| `setinputsizes(sizes)` / `setoutputsize(size, column=None)` | no-op，返回 `None`。 |
| `description` | 查询结果列描述；无结果或非查询为 `None`；有结果时为 **7 元组列表** `[(name, None, None, None, None, None, None), ...]`（偏差，见 §6）。 |
| `rowcount` | 最近一次 DML 的影响行数；查询/DDL/脚本通常为 `-1`；`executemany` 为执行次数。 |
| `lastrowid` | 最近一次插入的 rowid（无插入时为 `None` 或整数）；`executemany` 后会刷新为最后一次结果（偏差）。 |
| `arraysize` | `fetchmany` 默认行数，默认 `1`。 |
| `row_factory` | 每行包装工厂；默认继承连接的 `row_factory`；可赋为 `sqlite3.Row` 或 `callable(cursor, row) -> object`。 |
| `connection` | 所属连接对象。 |
| `sqlite_errorcode` / `sqlite_errorname` | 只读：游标最近错误码/名称（游标侧名称取自连接）。 |

### 2.10 `Row` 与 `Transaction`

**`Row`（`row_factory=sqlite3.Row`）**

- 包装一行元组并保存列名；`keys()` 返回列名 `list`；支持整数下标、切片和字符串键（**大小写不敏感**查找，如 `row['AbC']` 与 `row['abc']` 等价）。
- 未知字符串键抛 `IndexError('No item with that key')`。
- `len(row)`、`iter(row)` 按行值工作；`row == tuple` 为 `False`（仅与 `Row` 比值），`hash(row)` 为行值元组的哈希。
- 列名重复时，字符串查找取第一个匹配列；`keys()` 仍按结果列顺序列出全部名称。

**`Transaction`（`con.transaction()`）**

- 包装连接当前隐式事务，继承 `db.dbapi.ext.TransactionBase` 形状；`active` 表示对象尚未结束且连接处于事务中。
- `commit()` / `rollback()` 调用连接的对应方法并结束包装对象；对已结束对象再次调用抛 `ProgrammingError('transaction is already closed')`。
- 不支持嵌套/保存点；嵌套语义留给后续 `SavepointBase` 实现。

---

## 3. 使用示例

> 以下示例均在 `build/pylua.exe` 上运行验证；输出中 `# =>` 为注释标注的期望结果。

### 3.1 基本 CRUD、描述与游标状态

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()
print(repr(con.isolation_level), con.in_transaction, con.total_changes)
# => '' False 0

cur.execute("create table items(id integer primary key, name text, score real, data blob)")
print("ddl", cur.rowcount, cur.description, con.in_transaction)
# => ddl -1 None False

cur.execute("insert into items(name, score, data) values (?, ?, ?)", ("a", 1.5, b"\x00\xff"))
print("insert", cur.rowcount, cur.lastrowid)
# => insert 1 1

cur.execute("insert into items(name, score, data) values (?, ?, ?)", ("b", 2.5, None))
cur.execute("insert into items(name, score, data) values (?, ?, ?)", ("c", None, None))
con.commit()

cur.execute("select id, name, score, data from items order by id")
print("select", cur.rowcount, len(cur.description), cur.description[0])
# => select -1 4 ('id', None, None, None, None, None, None)
print(cur.fetchall())
# => [(1, 'a', 1.5, b'\x00\xff'), (2, 'b', 2.5, None), (3, 'c', None, None)]
print(cur.fetchall(), cur.fetchone())
# => [] None

con.close()
```

- DDL 不开启事务，`rowcount` 为 `-1`、`description` 为 `None`。
- 查询的 `rowcount` 为 `-1`，需要行数应使用 `select count(*)`。
- `description` 是 7 元组列表，仅第 0 项列名有效。

### 3.2 占位符与批量执行

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()
cur.execute("create table t(id integer primary key, name text)")

cur.execute("insert into t(name) values (?)", ("a",))
cur.execute("insert into t(name) values (:name)", {"name": "b"})
cur.execute("insert into t(name) values (@name)", {"name": "c"})
cur.execute("insert into t(name) values ($name)", {"name": "d"})
cur.execute("insert into t(name) values (?1)", ("e",))

print(cur.execute("select name from t order by id").fetchall())
# => [('a',), ('b',), ('c',), ('d',), ('e',)]

cur.executemany("insert into t(name) values (?)", ((x,) for x in ("f", "g")))
print(cur.rowcount, con.total_changes)
# => 2 7

cur.executemany("insert into t(name) values (?)", [])
print(cur.rowcount)
# => 0

try:
    cur.executemany("select * from t", [()])
except sqlite3.ProgrammingError as e:
    print(type(e).__name__, e)
# => ProgrammingError executemany() can only execute DML statements.
```

### 3.3 类型往返与绑定错误

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()
cur.execute("create table t(a, b, c, d, e)")

cur.execute(
    "insert into t values (?, ?, ?, ?, ?)",
    (None, True, 9223372036854775807, b"\x00\x01\xfe", bytearray(b"ba")),
)
cur.execute("insert into t values (?, ?, ?, ?, ?)", (1, 0, -9223372036854775808, memoryview(b"mv"), 2.5))
cur.execute("select a, b, c, d, e from t order by rowid")
print(cur.fetchone())
# => (None, 1, 9223372036854775807, b'\x00\x01\xfe', b'ba')
print(cur.fetchone())
# => (1, 0, -9223372036854775808, b'mv', 2.5)

try:
    cur.execute("insert into t values (?, ?, ?, ?, ?)", (1, 2, 9223372036854775808, b"", 0))
except OverflowError as e:
    print(type(e).__name__, e)
# => OverflowError Python int too large to convert to SQLite INTEGER

try:
    cur.execute("insert into t values (?, ?, ?, ?, ?)", ([], 0, 0, b"", 0))
except sqlite3.ProgrammingError as e:
    print(type(e).__name__, e)
# => ProgrammingError Error binding parameter 1: type 'list' is not supported

try:
    cur.execute("select ? + ?", (1,))
except sqlite3.ProgrammingError as e:
    print(type(e).__name__, e)
# => ProgrammingError Incorrect number of bindings supplied. The current statement uses 2, and there are 1 supplied.
```

### 3.4 事务、`isolation_level` 与 `with`

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()
cur.execute("create table t(a integer primary key, b text)")

cur.execute("insert into t(b) values (?)", ("x",))
print("insert in_tx", con.in_transaction)
# => insert in_tx True
con.rollback()
print("after rollback", con.in_transaction, cur.execute("select count(*) from t").fetchone())
# => after rollback False (0,)

cur.execute("insert into t(b) values (?)", ("y",))
con.commit()
print("after commit", con.in_transaction, cur.execute("select count(*) from t").fetchone())
# => after commit False (1,)

with sqlite3.connect(":memory:") as c2:
    c2.execute("create table u(x)")
    c2.execute("insert into u values (1)")
print("with exit committed", c2.in_transaction, c2.execute("select count(*) from u").fetchone())
# => with exit committed False (1,)

con.close()
```

`isolation_level` 与 `autocommit` 组合：

```python
import sqlite3

con = sqlite3.connect(":memory:", autocommit=True)
cur = con.cursor()
cur.execute("create table a(x)")
cur.execute("insert into a values (1)")
print("autocommit true", con.in_transaction, repr(con.isolation_level))
# => autocommit true False ''
con.rollback()                      # 自动提交模式下为 no-op
print(cur.execute("select count(*) from a").fetchone())
# => (1,)
con.close()

con2 = sqlite3.connect(":memory:", autocommit=False)
print("autocommit false", con2.in_transaction)
# => autocommit false True
con2.execute("create table b(x)")
con2.execute("insert into b values (1)")
con2.commit()
print("after commit still in tx", con2.in_transaction)
# => after commit still in tx True
con2.close()

con3 = sqlite3.connect(":memory:", isolation_level="IMMEDIATE")
print(con3.isolation_level)
# => IMMEDIATE
con3.close()

try:
    sqlite3.connect(":memory:", isolation_level="BAD")
except ValueError as e:
    print(type(e).__name__, e)
# => ValueError isolation_level string must be '', 'DEFERRED', 'IMMEDIATE', or 'EXCLUSIVE'
```

`Transaction` 包装：

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()
cur.execute("create table t(x)")
cur.execute("insert into t values (1)")

tx = con.transaction()
print(tx.active)                    # => True
tx.commit()
print(tx.active)                    # => False
try:
    tx.commit()
except sqlite3.ProgrammingError as e:
    print(type(e).__name__, e)
    # => ProgrammingError transaction is already closed
con.close()
```

### 3.5 `row_factory`、`Row` 与 `text_factory`

```python
import sqlite3

con = sqlite3.connect(":memory:")
con.row_factory = sqlite3.Row
row = con.execute("select 'abc' as code, 5 as qty").fetchone()
print(row.keys(), row["code"], row["CODE"], row[0], len(row))
# => ['code', 'qty'] abc abc abc 2
print(row[0:2], type(row[0:2]).__name__)
# => ('abc', 5) tuple
row2 = con.execute("select 'abc' as code, 5 as qty").fetchone()
print(row == ("abc", 5), row == row2, hash(row) == hash(row2))
# => False True True

try:
    row["missing"]
except IndexError as e:
    print(type(e).__name__, e)
# => IndexError No item with that key

con.row_factory = None
print(con.execute("select 'abc', 5").fetchone())
# => ('abc', 5)

con2 = sqlite3.connect(":memory:")
con2.text_factory = bytes
print(con2.execute("select 'abc'").fetchone())
# => (b'abc',)

con3 = sqlite3.connect(":memory:")
con3.text_factory = lambda b: b.upper()
print(con3.execute("select 'abc'").fetchone())
# => (b'ABC',)

con.close()
con2.close()
con3.close()
```

- `Row.keys()` 返回列名列表；字符串键查找大小写不敏感。
- `Row` 与普通元组不相等；相等 `Row` 的 `hash()` 一致（`Row.__hash__` 为值元组哈希，但与 `hash(tuple)` 的数值不保证相同）。
- `text_factory` 只作用于 SQLite `TEXT` 值；`bytes` 会让文本列返回 `bytes`，可调用对象接收 UTF-8 字节串。

### 3.6 适配器、转换器与 `detect_types`

```python
import datetime
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()
cur.execute("create table t(d text, dt text, x text)")

d = datetime.date(2026, 12, 14)
dt = datetime.datetime(2026, 12, 14, 10, 30, 0)
cur.execute("insert into t values (?, ?, ?)", (d, dt, "v"))
print(cur.execute("select d, dt, x from t").fetchone())
# => ('2026-12-14', '2026-12-14 10:30:00', 'v')


class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y


sqlite3.register_adapter(Point, lambda p: "%d,%d" % (p.x, p.y))
cur.execute("insert into t values (?, ?, ?)", (Point(1, 2), "b", "c"))
print(cur.execute("select d from t where d = ?", ("1,2",)).fetchone())
# => ('1,2',)
con.close()

# PARSE_DECLTYPES：声明类型 decimal 触发转换器；NULL 不回调
sqlite3.register_converter("decimal", lambda b: ("DEC", b))
c2 = sqlite3.connect(":memory:", detect_types=sqlite3.PARSE_DECLTYPES)
cur2 = c2.cursor()
cur2.execute("create table u(v decimal(10,2), s decimal, n decimal)")
cur2.execute("insert into u values (?, ?, ?)", (12, "hello", None))
cur2.execute("select v, s, n from u")
print(cur2.description)
# => [('v', None, None, None, None, None, None), ('s', None, None, None, None, None, None), ('n', None, None, None, None, None, None)]
print(cur2.fetchone())
# => (('DEC', b'12'), ('DEC', b'hello'), None)
c2.close()

# PARSE_COLNAMES：列别名 [decimal] 触发转换器，并从 description 列名中剥离
c3 = sqlite3.connect(":memory:", detect_types=sqlite3.PARSE_COLNAMES)
cur3 = c3.cursor()
cur3.execute('select 5 as "v [decimal]", 7 as plain')
print(cur3.description)
# => [('v', None, None, None, None, None, None), ('plain', None, None, None, None, None, None)]
print(cur3.fetchone())
# => (('DEC', b'5'), 7)
c3.close()
```

- `register_adapter` 按精确类型查表；`register_converter` 键为小写，查询时按声明类型基础名或列别名类型查找。
- 转换器收到的值统一为 `bytes`：`TEXT` 用 UTF-8 原文，数值用其文本表示；`NULL` 不调用转换器。
- `detect_types` 可在连接级设置，两种标志可同时使用（`PARSE_DECLTYPES | PARSE_COLNAMES`）。

### 3.7 标量 UDF（`create_function`）

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()

con.create_function("add2", 1, lambda x: x + 2)
print(cur.execute("select add2(40)").fetchone())
# => (42,)

con.create_function("cat3", -1, lambda *a: "-".join([str(x) for x in a]))
print(cur.execute("select cat3('a', 1, 2.5)").fetchone())
# => ('a-1-2.5',)

con.create_function("dbl", 1, lambda x: x * 2, deterministic=True)
print(cur.execute("select dbl(21)").fetchone())
# => (42,)

con.create_function("ret_none", 0, lambda: None)
con.create_function("ret_b", 0, lambda: b"ab")
con.create_function("ret_f", 0, lambda: 1.5)
print(cur.execute("select ret_none() is null, typeof(ret_b()), ret_f()").fetchone())
# => (1, 'blob', 1.5)


def boom(x):
    raise ValueError("x")


con.create_function("boom", 1, boom)
try:
    cur.execute("select boom(1)").fetchall()
except sqlite3.OperationalError as e:
    print(type(e).__name__, e)
# => OperationalError user-defined function raised exception

con.create_function("add2", 1, lambda x: x + 100)
print(cur.execute("select add2(1)").fetchone())
# => (101,)

con.close()
```

- `narg=-1` 表示可变参数；`deterministic=True` 声明确定性；同名函数重新注册会覆盖旧实现。
- UDF 返回值支持 `None`、`int`、`float`、`str`、`bytes`；异常统一转成 `OperationalError`。

### 3.8 错误层级与错误码

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.cursor()
cur.execute("create table t(a integer primary key, b text unique, c integer check (c > 0))")

try:
    cur.execute("selec 1")
except sqlite3.OperationalError as e:
    print(type(e).__name__, e)
    # => OperationalError near "selec": syntax error
    print(e.sqlite_errorcode, e.sqlite_errorname)
    # => 1 SQLITE_ERROR

try:
    cur.execute("insert into t values (1, 'x', 1)")
    cur.execute("insert into t values (2, 'x', 1)")
except sqlite3.IntegrityError as e:
    print(type(e).__name__, e)
    # => IntegrityError UNIQUE constraint failed: t.b
    print(e.sqlite_errorcode, e.sqlite_errorname)
    # => 2067 SQLITE_CONSTRAINT_UNIQUE

print(con.sqlite_errorcode, con.sqlite_errorname)
# => 2067 SQLITE_CONSTRAINT_UNIQUE
print(cur.sqlite_errorcode, cur.sqlite_errorname)
# => 2067 SQLITE_CONSTRAINT_UNIQUE

try:
    cur.execute("select * from nope")
except sqlite3.Error as e:
    print(isinstance(e, sqlite3.DatabaseError), type(e).__name__)
    # => True OperationalError

cur.close()
try:
    cur.execute("select 1")
except sqlite3.ProgrammingError as e:
    print(type(e).__name__, e)
    # => ProgrammingError Cannot operate on a closed cursor.
con.close()
```

- 错误后连接仍可继续使用；只有关闭后的连接/游标才拒绝操作。
- 异常、连接、游标均暴露 `sqlite_errorcode` / `sqlite_errorname`；未发生错误时为 `0` / `'SQLITE_OK'`。

### 3.9 脚本执行、连接快捷方式与 `complete_statement`

```python
import sqlite3

con = sqlite3.connect(":memory:")
cur = con.executescript(
    "create table t(x); insert into t values (1); insert into t values (2);"
)
print(cur.rowcount, con.execute("select count(*) from t").fetchone())
# => -1 (2,)

cur2 = con.execute("insert into t values (?)", (3,))
print(type(cur2).__name__, cur2.rowcount)
# => Cursor 1

cur3 = con.executemany("insert into t values (?)", [(4,), (5,)])
print(type(cur3).__name__, cur3.rowcount, con.total_changes)
# => Cursor 2 5

print(sqlite3.complete_statement("select 1;"), sqlite3.complete_statement("select 1"))
# => True False
print(sqlite3.complete_statement("select ';';"), sqlite3.complete_statement("-- c;\nselect 1;"))
# => True True

con.close()
```

- `Connection.execute/executemany/executescript` 都是“创建游标并执行”的快捷方式，返回 `Cursor`。
- `executescript` 会提交当前未决事务、清空旧结果集，`rowcount` 为 `-1`。

### 3.10 URI、`Binary` 与工厂

```python
import sqlite3

con = sqlite3.connect("file::memory:?cache=shared", uri=True)
print(con.execute("select 1").fetchone())
# => (1,)
con.close()

b = sqlite3.Binary(b"ab")
print(type(b).__name__, b.tobytes(), isinstance(b, memoryview))
# => memoryview b'ab' True


class MyCursor(sqlite3.Cursor):
    def tag(self):
        return "mycursor"


class MyConnection(sqlite3.Connection):
    def tag(self):
        return "myconn"


def cursor_factory(conn):
    return MyCursor(conn)


con2 = sqlite3.connect(":memory:", factory=MyConnection)
print(type(con2).__name__, con2.tag())
# => MyConnection myconn
cur = con2.cursor(cursor_factory)
print(type(cur).__name__, cur.tag(), isinstance(cur, sqlite3.Cursor))
# => MyCursor mycursor True
print(cur.execute("select 1").fetchone())
# => (1,)
con2.close()
```

- `uri=True` 时 `database` 按 SQLite URI 解析；路径不存在/不可打开时 `connect()` 抛 `OperationalError`。
- `connect(factory=...)` 的 `factory` 是连接类/可调用对象；`conn.cursor(factory)` 调用 `factory(connection)` 并返回其返回的游标对象（与 CPython `conn.cursor(MyCursor)` 写法不同，见 §6）。

---

## 4. 构建与验证

### 4.1 构建 `_sqlite3.pil`

`_sqlite3.pil` 是外置 `.pil` 插件，不编入宿主可执行体：

```bash
# Git Bash（仓库根目录）
./build.sh            # 全量构建，产出 build/Lib/_sqlite3.pil
PIL=_sqlite3 ./build.sh   # 只强制重建 _sqlite3.pil（按 build.sh 的 PIL 增量机制）
```

- 源文件：`src/ext/sqlite3/sqlite_core.cpp`；CMake 目标：`_sqlite3`（输出 `Lib/_sqlite3.pil`）。
- 不链接 SQLite：Windows 下 `build.sh`/CMake 从 `tools/sqlite3-win/<arch>/sqlite3.dll` 复制到 `build/Lib/`（该目录不入库）；若未提供 DLL，运行期回退 `System32\winsqlite3.dll`。
- POSIX 需要系统已安装 `libsqlite3`（`libsqlite3.so.0`/`.so` 或 macOS `.dylib`）。
- 单文件 `embed` 构建**不含** `_sqlite3.pil`；部署时需随包携带 `Lib/_sqlite3.pil`（Windows 还需 `sqlite3.dll`）。

### 4.2 运行回归用例

```bash
build\pylua.exe tests\suite\589_sqlite3_basic.pyl
build\pylua.exe tests\suite\590_sqlite3_params_tx.pyl
build\pylua.exe tests\suite\591_sqlite3_errors.pyl
build\pylua.exe tests\suite\592_sqlite3_extras.pyl
build\pylua.exe tests\suite\638_sqlite_close.pyl
build\pylua.exe tests\suite\648_sqlite_bind_script.pyl
build\pylua.exe tests\suite\688_sqlite_bind_name.pyl
build\pylua.exe tests\suite\691_sqlite_audit08.pyl
build\pylua.exe tests\suite\722_sqlite_connect_errmsg.pyl
build\pylua.exe tests\suite\735_sqlite_orm_extras.pyl
build\pylua.exe tests\suite\739_sqlite_udf_converters.pyl
build\pylua.exe tests\suite\748_sqlite_reentry_guard.pyl
```

快速自检：

```python
import sqlite3

print(sqlite3.apilevel, sqlite3.paramstyle, sqlite3.threadsafety)
print(sqlite3.sqlite_version, sqlite3.sqlite_version_info)
con = sqlite3.connect(":memory:")
print(con.execute("select 1 + 1").fetchone())
con.close()
```

当前 Windows 构建实测输出（版本随系统 SQLite 变化）：

```text
2.0 qmark 1
3.54.1 (3, 54, 1)
(2,)
```

---

## 5. 限制与注意事项

### 5.1 部署与动态库

- **系统 SQLite 动态库是运行期依赖**：不 vendored、不链接导入库，版本随系统变化，不保证与 CPython 自带 SQLite 同版。需要固定版本时应自行部署对应 `sqlite3.dll` / `libsqlite3.so` 并放在 `_sqlite3.pil` 同目录（Windows 优先）。
- 缺库时 `import sqlite3` 成功但 `connect()` 抛 `InterfaceError`；此时 `sqlite_version` 为空串、`sqlite_version_info` 为空元组。
- 单文件 `embed` 构建不含 `_sqlite3.pil`，外置插件需随 `Lib/` 分发。

### 5.2 线程模型

- `threadsafety = 1`：模块对象可在多 VM 线程中各自导入使用，但**连接/游标对象不得跨线程共享**（单 VM 线程模型）。
- `check_same_thread` 与 `cached_statements` 仅收参不生效：单 VM 线程下无需线程亲和检查；当前每条 `execute` 后 finalize 语句，不缓存 prepared statement。
- 不同 VM 线程的 SQLite 连接互不共享；跨线程传递数据请用序列化字节或 `thread_shared` 原生区域（见[多线程使用说明与示例](../多线程使用说明与示例.md)）。

### 5.3 参数与 SQL 方言

- 占位符仅支持 qmark（`?`/`?NNN`）与命名（`:name`/`@name`/`$name`）；不支持 `%s`/`%(name)s` 字符串插值。
- 参数容器只接受 `list`/`tuple`/`dict`（`dict` 子类也可），不接受任意序列/生成器作为单条参数；`executemany` 的外层序列在脚本层先物化为 list，支持生成器但大序列占内存（CPython 流式处理）。
- 命名占位符配 `list`/`tuple` 时按位置绑定（CPython 3.14+ 抛 `ProgrammingError`）；`?NNN` 配序列两边一致。
- 一条 `execute` 只执行一条语句；多语句脚本用 `executescript`。
- 不承诺跨数据库 SQL 方言、隔离级别、upsert、JSON、RETURNING 等写法统一；SQLite 特性以系统 SQLite 版本为准。

### 5.4 结果形状与游标行为

- `description` 是 **7 元组列表**（CPython 为元组）；仅第 0 项列名有效，类型码等其余项恒为 `None`。
- `Row.keys()` 返回 `list`；列名保留 SQLite 返回的原始大小写，字符串键查找大小写不敏感；重复列名时取首个匹配列。
- `Row.__eq__` 仅与 `Row` 比较（与 `tuple` 比较为 `False`）；`Row.__hash__` 为值元组哈希（数值与 CPython 可能不同）。
- `fetchmany(0)` / `fetchmany(<0)` 返回剩余全部行（CPython 3.15 起 `0` 返回 `[]`、负值抛 `ValueError`）；`arraysize` 负值不报错。
- `executemany()` 后 `lastrowid` 会被刷新为最后一次结果（CPython 保持不变）。
- `executescript()` 在 `autocommit=False` 下也会先提交未决事务再重开（CPython 仅 legacy 模式提交，PEP 249 模式下脚本在未决事务内执行）。
- `isolation_level` 传非 `str` 或非法字符串抛 `ValueError`（CPython 非 `str` 抛 `TypeError`）。
- `del conn.row_factory` / `del conn.text_factory` / `del cur.row_factory` 不报错（CPython 3.15 抛 `AttributeError`）。

### 5.5 扩展与未实现接口

- 连接与游标都暴露 `sqlite_errorcode` / `sqlite_errorname`（CPython 仅在异常对象上）；异常实例也带这两个属性。
- `sqlite_errorname` 只覆盖主错误码与常用约束扩展码，其余返回 `'SQLITE_UNKNOWN_ERROR'`；未列明的主码兜底为 `OperationalError`（CPython 部分为 `DatabaseError`）。
- `enable_callback_tracebacks(flag)` 仅保存标志；UDF 异常统一为 `OperationalError('user-defined function raised exception')`，不打印回调回溯。
- `db.dbapi.ext` 扩展接口（`RowBase`/`TransactionBase`/`SavepointBase` 等）已提供，但 SQLite 驱动只接线 `Row` 与 `Connection.transaction()`；事务对象不支持嵌套/保存点；异步基类仅形状预留。
- **未实现（P2 边界）**：`backup`、聚合/窗口函数（`create_aggregate`/`create_window_function`）、`create_collation`、`blobopen`/`Blob`、`serialize`/`deserialize`、`setlimit`/`getlimit`、`getconfig`/`setconfig`、`interrupt`、authorizer/trace/progress 回调、`load_extension`、`iterdump`、`PrepareProtocol`、`SQLITE_KEYWORDS` 与其余 `SQLITE_*` 常量（authorizer 动作码、`SQLITE_LIMIT_*`、`SQLITE_DBCONFIG_*`、扩展错误码等）。
- 绑定错误中脚本实例/插件对象的类型名可能退化为 `object`（引擎不向插件暴露内建值的 `__class__`）。

### 5.6 工厂与元信息偏差

- `conn.cursor(factory)` 实际行为是调用 `factory(connection)` 并返回其返回的游标对象（例如 `def cursor_factory(conn): return MyCursor(conn)`）；**不支持** CPython 风格直接传游标子类 `conn.cursor(MyCursor)`（会因构造签名不匹配报错）。
- `connect(factory=...)` 的 `factory` 是连接类/可调用对象，以 `factory(database, ...)` 形式调用。
- `sqlite3.Connection is db.drivers.sqlite3.Connection`，类 `__module__` 为 `db.drivers.sqlite3`；原生连接/游标对象 `__module__` 为 `sqlite3`，与脚本类不一致。
- 直接 `import _sqlite3` 而不加载 `sqlite3`/`db.dbapi` 时，SQL 失败回落为 `RuntimeError`；业务代码应始终使用 `import sqlite3`。

---

## 6. 与 CPython 3.15.2 的已知差异摘要

> 口径：主要接口兼容，不要求逐项一致；完整清单见 [已知问题](../已知问题.md) 的 `db.dbapi` / `db.drivers.sqlite3` 条目。

| 项目 | 本仓行为 | CPython 3.15.2 |
|---|---|---|
| 参数风格 | 仅 qmark + 命名占位符 | 支持 qmark/命名及更多兼容写法 |
| `executemany` 参数 | 脚本层先物化 list | 流式消费 |
| `check_same_thread` / `cached_statements` | 收参不生效 | 生效 |
| `description` | 7 元组 `list`，仅列名有效 | 7 元组 `tuple` |
| `Row.keys()` | `list`，保留列名大小写 | `list`（保留大小写） |
| `Row.__eq__` | 仅与 `Row` 比较，比值 | 同 |
| `Row.__hash__` | 值元组哈希；相等 `Row` 哈希一致 | 值元组哈希 |
| `fetchmany(0)` / 负值 | 返回剩余全部行 | `0` 返回 `[]`，负值抛 `ValueError` |
| `executemany` 后 `lastrowid` | 刷新为最后一次结果 | 保持不变 |
| `executescript` + `autocommit=False` | 先 COMMIT 再执行 | 在未决事务内执行 |
| `isolation_level` 非 `str` | `ValueError` | `TypeError` |
| `conn.cursor(factory)` | `factory(connection) -> 游标实例` | `conn.cursor(MyCursor)` |
| 错误码属性位置 | 异常、连接、游标均有 | 仅异常对象 |
| `threadsafety` | `1` | `3` |
| `_sqlite3` 直用 | SQL 错误回落 `RuntimeError` | 不适用（C 扩展内部） |
| 未实现接口 | 见 §5.5 | 完整实现 |

---

## 7. 相关文档

- [已知问题](../已知问题.md)：`db.dbapi` / `db.drivers.sqlite3` 完整偏差清单与部署说明
- [标准库说明](../标准库说明.md)：三层模块架构与模块清单
- [多线程使用说明与示例](../多线程使用说明与示例.md)：单 VM 线程模型、跨线程共享约束
- [嵌入指南](../嵌入指南.md)：`Lib/` 分发与外置 `.pil` 部署
- [MariaDB 驱动](../MariaDB数据库驱动使用说明及示例.md)、[MySQLclient 驱动](../mysqlclient数据库驱动使用说明及示例.md)、[PostgreSQL（psycopg3 兼容）驱动](../PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md)、[Redis 驱动](../Redis数据库驱动使用说明及示例.md)
- 源码：`stdlib/sqlite3.pyl`、`stdlib/db/drivers/sqlite3.pyl`、`stdlib/db/dbapi/__init__.pyl`、`src/ext/sqlite3/sqlite_core.cpp`

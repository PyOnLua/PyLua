# mysqlclient（MySQLdb）数据库驱动使用说明及示例

> 模块名：`MySQLdb`（顶层兼容转发包，实现在 `db.drivers.mysqlclient`）
> 原生底座：`_mysqlclient.pil`（外置插件）+ 运行期动态加载的 **MariaDB Connector/C**（`libmariadb`）
> 接口基线：**mysqlclient 2.3.2 / MySQLdb API**（PEP-249 DB-API 2.0 风格）
> 口径：主要接口兼容——模块/类/方法/属性名称与调用形状、返回值结构、异常类型一致；错误文案与细节行为不逐字对齐。
> 设计文档：[mysqlclient迁移评估.md](OLD/mysqlclient迁移评估.md)（历史设计稿）；差异清单：[已知问题.md](已知问题.md) §3.3；同类驱动：[MariaDB数据库驱动使用说明及示例.md](MariaDB数据库驱动使用说明及示例.md)。
> 回归用例：离线 `tests/suite/879_mysqlclient_offline.pyl`；联机 `tests/db/610–613`（需 `PYLUA_TEST_MYSQL`，尚未在真实服务器录制基线）。

---

## 1. 快速开始

```python
import MySQLdb

conn = MySQLdb.connect(
    host='127.0.0.1',
    port=3306,
    user='app',
    password='secret',
    database='testdb',
    charset='utf8mb4',
    connect_timeout=5,
)
try:
    cur = conn.cursor()
    cur.execute(
        "CREATE TABLE IF NOT EXISTS items ("
        "id INT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(64), qty INT)"
    )

    cur.execute(
        "INSERT INTO items (name, qty) VALUES (%s, %s)",
        ('apple', 3),
    )
    print('inserted id:', cur.lastrowid, 'rowcount:', cur.rowcount)
    conn.commit()

    cur.execute(
        "SELECT id, name, qty FROM items WHERE qty >= %s ORDER BY id",
        (1,),
    )
    for row in cur.fetchall():
        print(row)

    cur.close()
finally:
    conn.close()
```

要点：

- 默认 `autocommit=False`：`INSERT` / `UPDATE` / `DELETE` 后需要显式 `conn.commit()`，否则连接关闭时未提交的修改会回滚；也可以 `conn.rollback()` 主动回滚。
- `paramstyle` 为 `format`：序列参数使用 `%s`，映射参数使用 `%(name)s`，字面百分号写作 `%%`。不支持 MariaDB 驱动的 `?` / `qmark` 风格。
- `cur.execute(...)` 返回受影响行数（`SELECT` 通常为结果行数，具体由服务端/库决定）；结果集通过 `fetchone()` / `fetchmany()` / `fetchall()` / 迭代游标获取，不能链式调用 `execute(...).fetchall()`。
- `with MySQLdb.connect(...) as conn:` 退出时**只关闭连接，不自动提交**（与 mysqlclient 上游一致，和 `sqlite3` 的 `with` 语义不同）。`with conn.cursor() as cur:` 退出时只关闭游标。
- 连接失败、认证失败、SQL 错误等按 MySQL 错误码映射为 `MySQLdb.Error` 子类（见 §6）。
- 默认返回文本列解码为 `str`（`use_unicode=True`），二进制列返回 `bytes`；日期时间列转为 `datetime` / `date` / `timedelta`，精确小数转为 `Decimal`（见 §5）。

---

## 2. 架构与导入路径

### 2.1 分层结构

```text
业务代码: import MySQLdb
  ▼
stdlib/MySQLdb/                        顶层转发包（保留 upstream 导入路径）
  __init__.pyl / _mysql.pyl / _exceptions.pyl / times.pyl / converters.pyl /
  connections.pyl / cursors.pyl / release.pyl / constants/{__init__,CLIENT,CR,ER,FIELD_TYPE,FLAG}.pyl
  → 各文件从 db.drivers.mysqlclient.X 转发
  ▼
stdlib/db/drivers/mysqlclient/         脚本层实现（与 db/drivers/mariadb 同构）
  Connection（继承 _mysql.connection）、Cursor/DictCursor/SSCursor/SSDictCursor、
  converters、times、constants、_exceptions、_compat
  ▼
build/Lib/_mysqlclient.pil             原生核（外置插件，C++ 编译）
  mysqlclient_core.cpp / mysqlclient_conn.cpp / mysqlclient_result.cpp
  ▼
libmariadb.dll + plugin/               运行库（与 _mariadb 共用复制段）
```

- `stdlib/MySQLdb/` 是转发包，文件和子模块路径与 upstream 对齐：`import MySQLdb`、`from MySQLdb.cursors import DictCursor`、`from MySQLdb.constants import FIELD_TYPE` 等均可直接使用。
- 顶层转发包与 `db.drivers.mysqlclient` 共享同一份类与异常对象；例如 `MySQLdb.Error is MySQLdb._exceptions.Error`、`MySQLdb.connections.Connection is db.drivers.mysqlclient.connections.Connection`。
- 类的 `__module__` 为 `db.drivers.mysqlclient.*`（例如 `Connection` 的模块是 `db.drivers.mysqlclient.connections`）；异常类的 `__module__` 为 `MySQLdb`。`MySQLdb._mysql` 与 `db.drivers.mysqlclient._mysql` 是两个不同的模块对象，但共享同一实现和类。
- 脚本层负责接口形状、参数转换、converter 选择、行形状（tuple/dict/`table.name`）与 `describe` 7 元组；原生层只负责连接/结果句柄、查询、原始 `bytes | None` 行与字段元数据。
- `_mysql.connection` 在本仓是**脚本类**（内部持 `_mysqlclient.pil` 原生句柄），`MySQLdb.connections.Connection` 按 upstream 继承它；这与 upstream 的 CPython C 扩展 `_mysql` 实现方式不同，但对调用方接口一致。

### 2.2 推荐导入方式

```python
import MySQLdb
from MySQLdb.constants import CLIENT, CR, ER, FIELD_TYPE, FLAG
from MySQLdb.cursors import Cursor, DictCursor, SSCursor, SSDictCursor
from MySQLdb import _mysql
```

直接 `import db.drivers.mysqlclient` 也可用，但保留 `MySQLdb` 导入路径更利于从 CPython/mysqlclient 代码迁移。

---

## 3. 连接与连接参数

### 3.1 工厂函数与连接类

```python
conn = MySQLdb.connect(**kwargs)       # 推荐
conn = MySQLdb.Connect(**kwargs)       # 同 connect
conn = MySQLdb.Connection(**kwargs)    # 注意：这是工厂函数别名，不是类对象
```

- `MySQLdb.connect is MySQLdb.Connect` 且 `MySQLdb.Connection is MySQLdb.connect`（三者都指向 `Connect` 工厂函数）。
- 实际返回的实例类是 `MySQLdb.connections.Connection`，它继承 `MySQLdb._mysql.connection`。
- `MySQLdb.connections.Connection.default_cursor = MySQLdb.cursors.Cursor`，可通过 `cursorclass=` 或 `conn.cursor(cursorclass=...)` 指定其他游标类。
- `MySQLdb.connect` 没有 URI 解析：不像本仓 MariaDB 驱动，传入 `mysql://...` 字符串不会被解析成连接参数；请使用关键字参数（测试辅助模块 `tests/db/mysqlclient_compliance.pyl` 自己解析 `PYLUA_TEST_MYSQL`）。

### 3.2 常用连接参数

`MySQLdb.connect()` 的参数与 mysqlclient 2.3.2 / `_mysql.connection` 对齐；推荐全部使用关键字参数。

| 参数 | 说明 |
|---|---|
| `host` / `port` | 服务器主机与 TCP 端口（默认 3306） |
| `user` / `password` | 用户名与口令；`passwd` 是 `password` 的兼容别名 |
| `database` / `db` | 默认数据库；`db` 是 `database` 的兼容别名 |
| `unix_socket` | Unix socket 路径（设置且未给 `host` 时，`Connection` 会把 `host` 补成 `'localhost'`） |
| `charset` / `collation` | 连接字符集与排序规则；未给 `charset` 时使用服务端当前字符集，再按连接配置 `set_character_set()` |
| `use_unicode` | 默认 `True`：文本列按连接编码解码为 `str`；`False` 时文本列保留 `bytes`（数值等非文本列仍按类型转换） |
| `conv` | 自定义 converter 字典，缺省 `MySQLdb.converters.conversions`（连接内部会复制，列表值逐项浅拷贝） |
| `cursorclass` | 默认游标类，缺省 `MySQLdb.cursors.Cursor` |
| `connect_timeout` | 连接超时秒数 |
| `read_timeout` / `write_timeout` | 读/写超时秒数 |
| `compress` | 是否启用压缩协议（`True` 时开启） |
| `named_pipe` | Windows 命名管道连接开关 |
| `init_command` | 连接建立后执行一次的初始化 SQL |
| `read_default_file` / `read_default_group` | 读取 my.cnf 风格默认文件及组名（映射到 `default_file` / `default_group` 选项） |
| `sql_mode` | 连接建立后设置会话 `sql_mode` |
| `autocommit` | 默认 `False`；`True` 开启自动提交；`None` 不显式设置，沿用服务端默认值 |
| `client_flag` | 客户端能力位；`Connection` 总会 OR 上 `CLIENT.MULTI_RESULTS`，并默认再 OR 上 `CLIENT.MULTI_STATEMENTS` |
| `multi_statements` | 默认 `True`；设为 `False` 时不自动开启多语句 |
| `executemany_fallback` | `'loop'`（默认，逐条执行）或 `'multi'`（把安全 DML 批量拼成多语句）；其他值抛 `ValueError` |
| `ssl` | `True` / `False` 或字典（`ca`、`capath`、`cert`、`key`、`cipher` 映射到 `ssl_*` 选项） |
| `ssl_mode` | `DISABLED` / `PREFERRED` / `REQUIRED` / `VERIFY_CA` / `VERIFY_IDENTITY`（近似映射，见 §9） |
| `auth_plugin` | 默认认证插件（映射到 `auth_plugin` 选项） |
| `server_public_key_path` | `caching_sha2_password` 等使用的 RSA 公钥文件路径（映射到 `server_public_key`） |
| `local_infile` | 是否允许 `LOAD DATA LOCAL INFILE`（映射到 `local_infile` 选项） |
| `binary_prefix` | 为原始字节参数加 `_binary` 前缀（默认关闭） |
| `local_infile_dir` | **不支持**：传入非 `None` 直接抛 `NotSupportedError`（MariaDB Connector/C 无此选项） |

参数校验在联网前完成：

```python
import MySQLdb

MySQLdb.connect(port='x')                  # TypeError：port 必须是整数
MySQLdb.connect(bogus=1)                   # TypeError：未知关键字
MySQLdb.connect(local_infile_dir='x')      # NotSupportedError
MySQLdb.connect(ssl_mode='BAD')            # NotSupportedError
MySQLdb.connect(executemany_fallback='x')  # ValueError
```

`MySQLdb.connect(host='127.0.0.1', port=1, user='u', password='p', connect_timeout=1)` 这类连不上的调用会抛 `MySQLdb.OperationalError`，其 `args` 为 `(errno, msg)` 二元组（例如 errno `2002`/`2003` 取决于具体失败原因）。

### 3.3 连接属性与常用方法

连接对象（`MySQLdb.connections.Connection` / `_mysql.connection`）常用属性：

| 属性 | 说明 |
|---|---|
| `open` / `closed` | 连接是否打开 / 已关闭（只读） |
| `server_capabilities` | 服务端能力位（由 Connector/C 查询） |
| `client_flag` | 本次连接使用的客户端能力位 |
| `port` | 实际连接的端口 |
| `host` / `user` / `database` / `db` | 连接参数（`database` 与 `db` 同值） |
| `encoding` | 当前连接编码，由 `set_character_set()` 维护（如 `utf8`、`cp1252`） |
| `converter` | 可写字典：列类型码 → converter / converter 规则 |
| `encoders` | 非整数键（Python 类型）→ SQL 字面量编码函数 |
| `messages` | 连接消息列表（初始化时为空列表） |

常用方法：

| 方法 | 说明 |
|---|---|
| `cursor(cursorclass=None)` | 创建游标；缺省使用 `self.cursorclass`（默认 `Cursor`） |
| `commit()` / `rollback()` | 提交 / 回滚当前事务 |
| `autocommit(on)` / `get_autocommit()` | 设置 / 读取自动提交状态 |
| `begin()` | 显式发送 `BEGIN`（默认 `autocommit=False` 时通常不需要） |
| `set_character_set(charset, collation=None)` | 切换连接字符集；传 `collation` 时额外发送 `SET NAMES ... COLLATE ...` |
| `set_sql_mode(sql_mode)` | 设置会话 `sql_mode` |
| `show_warnings()` | 执行 `SHOW WARNINGS`，返回 `(Level, Code, Message)` 行序列 |
| `ping([reconnect])` | 向服务端发送 ping；参数透传到底层 |
| `select_db(db)` / `change_user(user, passwd, db)` | 切换默认库 / 切换用户 |
| `query(sql)` / `store_result()` / `use_result()` | 底层查询与结果集接口（一般用游标即可） |
| `affected_rows()` / `insert_id()` / `warning_count()` | 最近一次操作的受影响行数 / 自增值 / 警告数 |
| `errno()` / `error()` / `sqlstate()` / `info()` | 最近一次错误的错误码、文案、SQLSTATE 与信息串 |
| `get_server_info()` / `get_host_info()` / `get_proto_info()` | 服务端版本 / 主机信息 / 协议版本 |
| `character_set_name()` / `get_character_set_info()` | 当前字符集名称 / 详细信息 |
| `thread_id()` / `stat()` / `kill(pid)` / `shutdown()` / `dump_debug_info()` | 底层会话与运维方法 |
| `set_server_option(option)` | 设置服务端选项 |
| `escape(o, d=None)` / `escape_string(s)` / `string_literal(o)` / `literal(o)` | SQL 转义与字面量构造（见 §5.3） |
| `close()` | 关闭连接；之后调用查询方法会抛 `OperationalError` |
| `fileno()` | 底层 socket 描述符（若平台/库支持） |

### 3.4 上下文管理器语义

```python
with MySQLdb.connect(**params) as conn:
    with conn.cursor() as cur:
        cur.execute("UPDATE items SET qty = qty + 1 WHERE id = %s", (1,))
    # 退出 cursor 上下文：关闭游标（不提交事务）
# 退出 conn 上下文：关闭连接（不自动 commit，也不自动 rollback）
```

- `Connection.__exit__` 无条件调用 `close()`；需要提交时在 `with` 块内显式 `conn.commit()`。
- `Cursor.__exit__` 调用 `close()`，关闭游标并丢弃/清理当前结果。

---

## 4. 游标与查询

### 4.1 游标类

| 类 | 结果存放位置 | 行形状 | 说明 |
|---|---|---|---|
| `Cursor` | 客户端（`mysql_store_result`） | tuple | 默认游标；查询后结果整体缓冲到客户端，支持 `scroll()` |
| `DictCursor` | 客户端（`mysql_store_result`） | dict | 列名作键；重名列使用 `table.name` 区分 |
| `SSCursor` | 服务端（`mysql_use_result`） | tuple | 逐行从服务端读取，适合大结果集；取尽/关闭前不能在同一连接上发起新查询 |
| `SSDictCursor` | 服务端（`mysql_use_result`） | dict | 非缓冲的字典行版本 |

```python
cur = conn.cursor()                              # 默认 Cursor
dcur = conn.cursor(MySQLdb.cursors.DictCursor)   # 单次指定字典游标
# 或在连接上设置默认游标类：
conn = MySQLdb.connect(**params, cursorclass=MySQLdb.cursors.DictCursor)
```

`Connection` 也导出 `default_cursor = Cursor` 与 `executemany_fallback = 'loop'`；自定义连接子类可覆盖这两个类属性。

### 4.2 游标状态属性

| 属性 | 说明 |
|---|---|
| `description` | 最近一次查询的 DB-API 7 元组序列；无结果集时为 `None` |
| `description_flags` | 每列的 `FIELD_TYPE`/`FLAG` 标志元组（非标准扩展） |
| `rowcount` | 最近一次操作的受影响/结果行数；未执行时为 `0` |
| `lastrowid` | 最近一次 `INSERT` 的自增值；无则为 `None` |
| `warning_count` | 最近一次操作/取行后的警告数 |
| `rownumber` | 当前取行位置（从 0 开始；未执行/关闭后为 `None`） |
| `arraysize` | `fetchmany()` 的默认取行数，初始为 `1` |
| `connection` | 所属连接；游标关闭后为 `None` |

`description` 每项为：

```text
(name, type_code, display_size, internal_size, precision, scale, null_ok)
```

其中 `null_ok` 为 `0` 表示 `NOT NULL` 列，`1` 表示可为 `NULL`（与 upstream 一致）；`type_code` 是 `FIELD_TYPE.*` 类型码。

### 4.3 `execute()`、`mogrify()` 与参数绑定

```python
cur.execute(
    "SELECT id, name FROM items WHERE qty >= %s AND name LIKE %s ORDER BY id",
    (1, 'a%'),
)

cur.execute(
    "INSERT INTO items (name, qty) VALUES (%(name)s, %(qty)s)",
    {'name': 'pear', 'qty': 5},
)

print(cur.mogrify("SELECT %s, %s", (1, "a'b")))
# SELECT 1, 'a\'b'
```

- 序列参数使用 `%s`，映射参数使用 `%(name)s`；`args=None` 时原样执行 SQL。
- `mogrify(query, args=None)` 返回绑定后的 SQL **字符串**（按连接编码解码），不实际执行；常用于调试或日志。
- 参数值按 `Connection.literal()` 规则转成 SQL 字面量后再做 `bytes` 格式化；占位符数量/形状不匹配会由 `_mogrify` 转成 `ProgrammingError`。
- `execute()` 返回受影响行数（`SELECT` 通常为结果行数）；查询后可通过 `cur.description` / `cur.rowcount` / `cur.lastrowid` 读取状态。
- 支持 `str` 或 `bytes`/`bytearray` SQL；`str` 会先按连接编码编码为字节。

### 4.4 取行与游标迭代

```python
cur.execute("SELECT id, name FROM items ORDER BY id")

row = cur.fetchone()          # tuple/dict，或 None（已无更多行）
rows = cur.fetchmany(10)      # 最多 10 行；缺省用 cur.arraysize
rest = cur.fetchall()         # 剩余全部行
```

- `Cursor` / `DictCursor` 在查询时把结果全部缓冲到客户端；`fetchone()` 返回一行或 `None`，`fetchmany(size=None)` / `fetchall()` 返回元组（元素为 tuple 或 dict）。
- 游标可迭代：

```python
cur.execute("SELECT id, name FROM items ORDER BY id")
for row in cur:
    print(row)
```

- 迭代内部调用 `fetchone()`，取尽后抛 `StopIteration`；迭代结束后 `cur.rownumber == len(rows)`。
- `SSCursor` / `SSDictCursor` 逐行向服务端取行；**必须取尽结果并关闭游标（或丢弃结果）后**，才能在同一连接上执行下一条查询。取尽前发起新查询可能得到 `Commands out of sync` 类错误。
- `scroll(value, mode='relative')` 仅客户端缓冲游标（`Cursor` / `DictCursor`）支持：`mode='relative'` 相对当前位置偏移，`mode='absolute'` 绝对定位；越界抛 `IndexError`，未知模式抛 `ProgrammingError`。`SSCursor` / `SSDictCursor` 不提供 `scroll()`。

### 4.5 `executemany()` 与批量写入

```python
cur.executemany(
    "INSERT INTO items (name, qty) VALUES (%s, %s)",
    [('a', 1), ('b', 2), ('c', 3)],
)
```

- 对匹配 `INSERT ... VALUES (...)` / `REPLACE ... VALUES (...)` 形状的语句，驱动会合并成多行 `INSERT`，按 `max_stmt_length`（默认 64 KiB）分批执行，并返回受影响行数。
- 其他语句默认按 `executemany_fallback='loop'` 逐条执行；连接/游标设置 `executemany_fallback='multi'` 且开启 `multi_statements` 时，安全的 DML（`INSERT`/`REPLACE`/`UPDATE`/`DELETE`，不含 `;`、不含 `RETURNING`）会按 `\n;\n` 拼成多语句批量执行，批大小受 `max_multi_stmt_length`（默认 16000 字节）和 `max_multi_stmt_count`（默认 200 条）限制。
- 空的 `args` 直接返回 `None`。
- 批量多语句失败时，若错误属于协议/网络类（客户端错误码、包过大、连接被杀等），驱动会关闭连接以避免留下未读结果；普通服务端 SQL 错误按 `MySQLdb.Error` 抛出。

### 4.6 多结果集与 `nextset()`

连接默认开启 `multi_statements=True`，因此可以直接执行多语句：

```python
cur.execute("SELECT 1; SELECT 2")
print(cur.fetchone()[0])   # 1
print(cur.nextset())       # 1：切到下一个结果集
print(cur.fetchone()[0])   # 2
print(cur.nextset())       # None：没有更多结果集
```

- `nextset()` 返回 `1` 表示已切换到下一个结果集，`None` 表示没有更多结果集。
- 切换前驱动会先消费当前结果集的剩余行，避免协议错位。

### 4.7 `callproc()` 调用存储过程

```python
cur.callproc('pylua_mysqlclient_613_p', (41,))
print(cur.fetchone()[0])   # 例如 42（过程内 SELECT a + 1 AS x）
```

- `callproc(procname, args=())` 返回原始 `args`；参数会先写入会话变量 `@\`_procname_n\``，再执行 `CALL \`procname\`(...)`。
- 存储过程若产生 `OUT` / `INOUT` 参数，需在取完结果后自行查询：

```python
cur.execute("SELECT @`_myproc_0`, @`_myproc_1`")
```

- 存储过程调用本身会产生一个额外的空结果集，需用 `nextset()` 推进/消费，否则可能影响后续查询。

### 4.8 游标关闭与错误

- `cur.close()` 关闭游标；之后 `cur.execute(...)` 等操作抛 `ProgrammingError('cursor closed')`。
- 未执行查询就调用 `fetchone()` / `fetchmany()` / `fetchall()` / `scroll()` 会抛 `ProgrammingError('execute() first')`。
- 游标关闭或连接关闭后，`cur.connection` 为 `None`。

---

## 5. 类型映射与参数转换

### 5.1 数据库值 → Python 值

默认 `conversions` 表（`MySQLdb.converters.conversions`）：

| 数据库列类型（`FIELD_TYPE`） | 默认 Python 类型 | 转换函数 |
|---|---|---|
| `TINY` / `SHORT` / `LONG` / `LONGLONG` / `INT24` / `YEAR` | `int` | `int`（内部按 ASCII 解码） |
| `FLOAT` / `DOUBLE` | `float` | `float` |
| `DECIMAL` / `NEWDECIMAL` | `decimal.Decimal` | `Decimal` |
| `TIMESTAMP` / `DATETIME` | `datetime.datetime`（短格式可能为 `datetime.date`） | `DateTime_or_None` |
| `TIME` | `datetime.timedelta` | `TimeDelta_or_None` |
| `DATE` | `datetime.date` | `Date_or_None` |
| `TINY_BLOB` / `MEDIUM_BLOB` / `LONG_BLOB` / `BLOB` | `bytes`（`use_unicode=True` 时按 `BINARY` 标志决定 `bytes`/`str`） | `_bytes_or_str` |
| `STRING` / `VAR_STRING` / `VARCHAR` | `str`（`use_unicode=True` 时；否则 `bytes`） | `_bytes_or_str` |
| `JSON` | `str`（`use_unicode=True` 时） | `str` |

补充规则：

- 默认 `use_unicode=True` 时，`Connection` 会把 `STRING` / `VAR_STRING` / `VARCHAR` / 各 `*BLOB` 类型的 converter 换成 `_bytes_or_str`：列带 `BINARY` 标志（或字符集号为 63）返回 `bytes`，否则按连接编码解码为 `str`；`JSON` 强制 `str`。
- `use_unicode=False` 时文本列保持 `bytes`，数值/日期/小数等类型仍正常转换。
- 连接编码由字符集名映射：`utf8mb4` / `utf8mb3` → `utf8`，`latin1` → `cp1252`，`koi8r` → `koi8_r`，`koi8u` → `koi8_u`，其余使用字符集名本身。
- `NULL` 一律返回 `None`。
- `TIME` 列可包含负值或超过 24 小时，返回的 `timedelta` 保留相应符号/天数。

示例（离线可直接验证转换函数）：

```python
import decimal
import datetime
from MySQLdb.converters import (
    Bool2Str, Float2Str, None2NULL, Decimal2Literal,
    DateTime_or_None, TimeDelta_or_None,
)

print(Bool2Str(True, None))                         # b'1'
print(Float2Str(1.5, None))                         # 1.5e0
print(None2NULL(None, None))                        # b'NULL'
print(Decimal2Literal(decimal.Decimal('1.50'), None))  # 1.50
print(DateTime_or_None('2024-01-02 03:04:05.123456'))
# 2024-01-02 03:04:05.123456
print(DateTime_or_None('2024-01-02'))
# 2024-01-02（datetime.date）
print(TimeDelta_or_None('-01:02:03.5'))
# -1 day, 22:57:56.500000
```

`Float2Str` 对 `inf` / `-inf` / `nan` 会抛 `ProgrammingError`；`Date_or_None` / `DateTime_or_None` / `TimeDelta_or_None` 解析失败返回 `None`。

### 5.2 Python 参数 → SQL 字面量

`Connection.literal(o)` 与默认 `encoders` / `conversions` 的规则：

| Python 值 | 生成的字面量 |
|---|---|
| `int` | 十进制字符串（`b'123'` 形式，无引号） |
| `float` | `repr(o)`，若不含指数则补 `e0`（如 `1.5` → `1.5e0`）；`inf`/`nan` 抛 `ProgrammingError` |
| `bool` | `b'1'` / `b'0'` |
| `None` | `b'NULL'` |
| `str` | 按连接编码编码、转义并加单引号 |
| `bytes` / `bytearray` | 转义并加单引号；`binary_prefix=True` 时加 `_binary` 前缀 |
| `decimal.Decimal` | `format(o, 'f')`（无引号） |
| `datetime.date` / `datetime.datetime` / `datetime.timedelta` | 按 MySQL 日期/时间字面量格式化并加引号 |
| `tuple` / `list` | `(...)` 逗号分隔，逐项 `literal()` |
| `set` / `frozenset` | 字符串元素用 `','.join` 后作为单个字符串字面量 |

`MySQLdb.Binary(x)` 返回 `bytes(x)`（可用于标记原始字节参数；配合 `binary_prefix=True` 生成 `_binary'...'`）。

### 5.3 转义与字面量工具

```python
from MySQLdb import _mysql

print(_mysql.string_literal(b"a'b"))    # b"'a\\'b'"
print(_mysql.string_literal(123))       # b"'123'"
print(_mysql.escape_string(b"a'b"))     # b"a\\'b"
print(_mysql.escape(b'x', {bytes: lambda o, d: b'B'}))  # b'B'
print(_mysql.escape(7, {}))             # b"'7'"
```

- `_mysql.string_literal(o)` 返回带单引号的 `bytes` 字面量；`str` 按 UTF-8（或连接编码，取决于是否有连接）编码后转义。
- `_mysql.escape_string(s)` 只做转义、不加引号；接受 `str` / `bytes` / `bytearray`。
- 模块级 `_mysql.escape(o, d)` 必须传入映射 `d`（缺省 `d=None` 会抛 `TypeError`）；连接级 `conn.escape(o)` 单参使用 `conn.converter`，`conn.escape(o, d)` 使用传入映射。
- `conn.literal(o)` 是连接级字面量构造入口，内部用于参数绑定。

### 5.4 自定义 converter

```python
import MySQLdb
from MySQLdb.constants import FIELD_TYPE
from MySQLdb.converters import conversions

conv = conversions.copy()
conv[FIELD_TYPE.VAR_STRING] = str       # 例如强制某类列按 str 解码
conn = MySQLdb.connect(**params, conv=conv)
```

- `conv` 的键可以是 `FIELD_TYPE.*` 整数（数据库 → Python）或 Python 类型（Python → SQL 字面量）。
- 值可以是单个 callable，也可以是 `((mask, conv), ...)` 序列（用于按列 flags 选择，如 `_bytes_or_str = ((FLAG.BINARY, bytes), (None, str))`）：驱动先计算有效 flags（`charsetnr == 63` 时置 `BINARY_FLAG`，否则清除），取第一个 `mask & flags` 非零的规则；`mask` 不是整数时视为缺省分支。
- `Connection` 初始化时会复制 `conv`，不会修改调用方传入的字典本身；`conn.converter` 可在连接建立后修改（影响后续结果集的 converter 选择）。

### 5.5 `times` 模块

```python
import datetime
from MySQLdb.times import (
    Date, Time, Timestamp, DateFromTicks, TimeFromTicks, TimestampFromTicks,
    format_TIMESTAMP, format_TIMEDELTA,
)

print(format_TIMESTAMP(Timestamp(2024, 1, 2)))
# 2024-01-02 00:00:00
print(format_TIMESTAMP(Timestamp(2024, 1, 2, 3, 4, 5, 6)))
# 2024-01-02 03:04:05.000006
print(format_TIMEDELTA(datetime.timedelta(hours=1, minutes=2, seconds=3, microseconds=4)))
# 0 1:2:3.000004
print(Date(2024, 1, 2))          # 2024-01-02
print(DateFromTicks(0))          # 1970-01-01（本地时区为 UTC 时；随本地时区变化）
```

- `Date` / `Time` / `Timestamp` 分别是 `datetime.date` / `datetime.time` / `datetime.datetime` 的别名；`DateTimeType` 为 `datetime.datetime`，`DateTimeDeltaType` 为 `datetime.timedelta`。
- `DateFromTicks` / `TimeFromTicks` / `TimestampFromTicks` 按本地时区把 Unix 时间戳转为日期/时间/日期时间。
- `format_TIMESTAMP(d)` 输出 `YYYY-MM-DD HH:MM:SS[.ffffff]`；`format_TIMEDELTA(v)` 输出 `[-]D HH:MM:SS[.ffffff]`（负值符号放在最前，天数取绝对值格式）。
- 解析辅助函数 `DateTime_or_None`、`Date_or_None`、`Time_or_None`、`TimeDelta_or_None` 用于结果转换，解析失败返回 `None`。

### 5.6 结果元数据与底层 `result`

`MySQLdb.cursors.Cursor.description` / `description_flags` 来自底层 `_mysql.result`：

```python
r = conn.store_result()          # 或 conn.use_result()；无结果集时返回 None
if r is not None:
    print(r.describe())          # 7 元组序列
    print(r.field_flags())       # 每列 flags
    rows = r.fetch_row(0, 0)     # maxrows=0 取全；how=0 tuple
```

- `_mysql.result(connection, use=0, converter={})`：`use=0` 走 `mysql_store_result`（客户端缓冲），`use=1` 走 `mysql_use_result`（服务端逐行）；构造时按连接 converter 与列 flags 计算每列转换函数。
- `fetch_row(maxrows=1, how=0)`：
  - `how=0`：每行 `tuple`；
  - `how=1`：每行 `dict`，列名作键，重名列使用 `table.name`；
  - `how=2`：每行 `dict`，始终使用 `table.name`（表名为空时用列名）。
  - `maxrows=0` 表示取完剩余所有行；返回 `tuple` of rows（每行按 `how` 组装）。`how` 越界抛 `ValueError`。
- `describe()` 返回 `(name, type_code, max_length, length, length, decimals, null_ok)` 的 7 元组序列，其中 `null_ok = 0 if flags & NOT_NULL_FLAG else 1`。
- 属性 `converter` 是逐列 converter 元组（只读）；`has_next` 表示是否还有后续结果集。
- 方法 `num_fields()`、`num_rows()`、`data_seek(n)`、`discard()` 对应底层结果集操作。

---

## 6. 事务与错误处理

### 6.1 事务与自动提交

```python
conn = MySQLdb.connect(**params)        # 默认 autocommit=False
cur = conn.cursor()

cur.execute("INSERT INTO items (name, qty) VALUES (%s, %s)", ('x', 1))
conn.rollback()                         # 撤销未提交修改

cur.execute("INSERT INTO items (name, qty) VALUES (%s, %s)", ('x', 1))
conn.commit()                           # 提交

print(conn.get_autocommit())            # False

conn.autocommit(True)                   # 后续语句立即生效
print(conn.get_autocommit())            # True
conn.autocommit(False)                  # 恢复手动事务
```

- `Connection.autocommit(on)` 仅在状态变化时下发；`get_autocommit()` 返回当前自动提交状态。
- 连接建立时若 `autocommit=None`，不会显式设置自动提交（沿用服务端默认）；默认值为 `False`。
- `with conn:` 不会自动提交或回滚，只负责 `close()`；需要事务保护时显式 `try/except` 中 `commit()` / `rollback()`。

### 6.2 异常层级

```text
BaseException
└── Exception
    └── MySQLdb.MySQLError
        ├── MySQLdb.Warning（同时继承内建 Warning）
        └── MySQLdb.Error
            ├── MySQLdb.InterfaceError
            └── MySQLdb.DatabaseError
                ├── MySQLdb.DataError
                ├── MySQLdb.OperationalError
                ├── MySQLdb.IntegrityError
                ├── MySQLdb.InternalError
                ├── MySQLdb.ProgrammingError
                └── MySQLdb.NotSupportedError
```

- 异常类定义在 `MySQLdb._exceptions`，顶层 `MySQLdb` 与 `MySQLdb._mysql` 都导出同一组对象；`MySQLdb.Error is MySQLdb._exceptions.Error`。
- 异常实例的 `args` 为 `(errno, msg)` 二元组，`errno` 是整数、`msg` 是字符串；**不额外提供** `errno` / `sqlstate` 属性（与 upstream 形状一致）。需要 SQLSTATE 时可调用连接方法 `conn.sqlstate()` / `conn.errno()` / `conn.error()`。
- 错误文案来自 libmariadb，具体措辞随库版本变化，不保证与 upstream 逐字一致。

典型捕获：

```python
try:
    cur.execute("INSERT INTO items (id, name) VALUES (%s, %s)", (1, 'dup'))
except MySQLdb.IntegrityError as e:
    errno, msg = e.args
    print(errno, msg)      # 例如 1062 Duplicate entry ...
except MySQLdb.Error as e:
    print('mysql error:', e.args)
```

### 6.3 错误码 → 异常类映射

按 upstream `_mysql_Exception` 码表映射（不是 MariaDB 驱动的错误表）：

| 条件 / errno | 异常类 |
|---|---|
| `errno == 0` | `InterfaceError` |
| `2014`（`CR_COMMANDS_OUT_OF_SYNC`）、`1007`、`1149`、`1064`、`1146`、`1102`、`1103`、`1110`、`1111`、`1112`、`1113`、`1179` | `ProgrammingError` |
| `1265`、`1263`、`1264`、`1230`、`1171`、`1406`、`1441` | `DataError` |
| `1062`、`1169`、`1216`、`1452`、`1217`、`1451`、`1215`、`1364`、`1048` | `IntegrityError` |
| `1196`（`ER_WARNING_NOT_COMPLETE_ROLLBACK`，按 MariaDB 头取值）、`1235`、`1289`、`1286` | `NotSupportedError` |
| 其它 `< 1000` | `InternalError` |
| 其它 `>= 1000`（含 2000 段客户端错误，如 `2002`/`2003`/`2006`） | `OperationalError` |

- 连接已关闭时不再调用 `mysql_errno`，直接抛 `OperationalError(2006, "MySQL server has gone away")`。
- 连接/认证失败通常为 `OperationalError`（客户端错误码 2002/2003 等）；SQL 语法错误、表不存在等为 `ProgrammingError`；重复键/外键约束等为 `IntegrityError`；数据截断/范围错误等为 `DataError`。
- 发生普通服务端错误后连接通常仍可继续使用；协议错位、网络中断或部分多语句批量错误可能使驱动关闭连接。

### 6.4 运行库缺失与可用性检查

本驱动把 MariaDB Connector/C 作为运行期动态库加载，**不随源码 vendoring**。若部署环境缺少 `libmariadb`：

```python
import MySQLdb          # 导入仍可成功（脚本层/包可用）
import _mysqlclient

print(_mysqlclient.available())    # 0
print(_mysqlclient.load_error())   # 缺库/缺符号说明

try:
    MySQLdb.connect(host='127.0.0.1', user='u', password='p')
except MySQLdb.OperationalError as e:
    print(e.args[0])               # 2002（MariaDB Connector/C library not found）
```

- 与 upstream mysqlclient 不同：upstream 在 `import MySQLdb` 时就因 C 扩展加载失败抛 `ImportError`；本驱动在 `_mysqlclient.pil` 已部署、但 `libmariadb` 缺失时让导入成功，在 `connect()` 时抛 `OperationalError(2002, ...)`，便于脚本层做降级/诊断。
- `_mysqlclient.available()` 返回 `1` 表示动态库与必需符号均已就绪，`0` 表示不可用；`_mysqlclient.client_info()` 返回 Connector/C 版本信息字符串（可用时）；`_mysqlclient.load_error()` 返回加载错误说明。

---

## 7. 底层 `_mysql` 与 `_mysqlclient`

### 7.1 `_mysql` 模块

`MySQLdb._mysql` 对齐 upstream 的低层接口，同时导出 `MySQLdb` 使用的异常类和版本信息：

```python
from MySQLdb import _mysql

print(_mysql.__version__, _mysql.version_info)   # 2.3.2 (2, 3, 2, 'final', 0)
print(_mysql.get_client_info())                  # Connector/C 版本字符串

raw = _mysql.connect(host='127.0.0.1', user='u', password='p', database='testdb')
try:
    raw.query("SELECT 1")
    res = raw.store_result()
    print(res.fetch_row(0, 0))                   # ((b'1',),)（未传 conv 时为原始 bytes）
finally:
    raw.close()
```

- 模块函数：`connect(*args, **kwargs)`、`escape(o, d)`、`escape_string(s)`、`string_literal(o)`、`debug(s)`、`get_client_info()`。
- 直接用 `_mysql.connect()` 时默认 `converter` 为空，`fetch_row()` 返回原始 `bytes`；需要类型转换时优先使用 `MySQLdb.connect()`，或显式传入 `conv=MySQLdb.converters.conversions`。
- `class connection`：脚本基类，方法覆盖连接状态、查询/结果、会话命令、转义等（见 §3.3 与 §4）；属性 `converter`、`open`、`closed`、`server_capabilities`、`client_flag`、`port`；`repr` 形如 `<_mysql.connection open to 'host' at 0x...>`。
- `class result`：结果集包装，见 §5.6。
- `_mysql.connection` 直接使用时不会像 `MySQLdb.Connection` 那样设置默认 `use_unicode` converter、`encoding`、`_server_version`、`executemany_fallback` 等；业务代码应优先使用 `MySQLdb.connect()`。
- 注意：`MySQLdb._mysql` 与 `db.drivers.mysqlclient._mysql` 是两个模块对象，但 re-export 同一组类/函数。

### 7.2 `_mysqlclient` 原生模块

`_mysqlclient` 是外置 `.pil` 插件，属于内部原生层，不是 upstream API；一般业务代码不需要直接使用。它暴露：

| 成员 | 说明 |
|---|---|
| `available()` | 动态库与必需符号是否可用（`1`/`0`） |
| `load_error()` | 加载失败原因字符串 |
| `client_info()` | Connector/C 版本字符串（可用时） |
| `library_init()` | 显式初始化 Connector/C 库（通常由模块加载自动完成） |
| `debug(s)` | 调试输出 |
| `escape_string(data)` | 无连接版字符串转义，返回 `bytes` |
| `connect(opts)` | 底层连接构造，接收 `[[选项名, 值], ...]` 列表，返回原生连接句柄对象 |

原生层只给原始 `bytes | None` 与字段元数据；converter 选择、行形状与 `describe` 都在脚本层完成。

### 7.3 常量与 `DBAPISet`

常量位于 `MySQLdb.constants` 的五个子模块（均从 `db.drivers.mysqlclient.constants` 转发）：

```python
from MySQLdb.constants import CLIENT, CR, ER, FIELD_TYPE, FLAG

print(CLIENT.MULTI_STATEMENTS, CLIENT.MULTI_RESULTS)   # 65536 131072
print(FIELD_TYPE.LONG, FIELD_TYPE.VAR_STRING, FIELD_TYPE.NEWDECIMAL)
# 3 253 246
print(FLAG.NOT_NULL, FLAG.PRI_KEY, FLAG.BINARY)        # 1 2 128
print(ER.DUP_ENTRY, ER.NO_SUCH_TABLE)                  # 1062 1146
print(CR.SERVER_LOST, CR.COMMANDS_OUT_OF_SYNC)         # 2013 2014
```

`MySQLdb` 顶层导出 DB-API 类型集合对象：

```python
print(MySQLdb.STRING == FIELD_TYPE.VAR_STRING)  # True
print(FIELD_TYPE.VAR_STRING == MySQLdb.STRING)  # True
print(MySQLdb.NUMBER == 3, 5 in MySQLdb.NUMBER) # True True
print(MySQLdb.DATETIME is MySQLdb.TIMESTAMP)    # True
print(MySQLdb.DATE == FIELD_TYPE.DATE)          # True
```

- `STRING`、`BINARY`、`NUMBER`、`DATE`、`TIME`、`TIMESTAMP`、`DATETIME`（`TIMESTAMP` 别名）、`ROWID` 均为 `DBAPISet` 实例。
- 本仓 `frozenset` 不可继承，`DBAPISet` 采用组合实现：支持 `==` / `!=` / `in` / 迭代 / `len()` / `difference()` / `__hash__()`；但 `isinstance(MySQLdb.STRING, frozenset)` 为 `False`，且引擎内置 `hash(MySQLdb.STRING)` 走对象身份哈希（`MySQLdb.STRING.__hash__()` 方法返回 frozenset 的哈希）。不要把 `DBAPISet` 当普通 `frozenset` 用作字典键。

---

## 8. 运行库、构建与验证

### 8.1 运行库分发

- 原生插件：`build/Lib/_mysqlclient.pil`（C++ 编译，ABI v12）。
- 运行库：`libmariadb.dll`（Windows；Linux/macOS 对应 `libmariadb.so.3` / `libmariadb.3.dylib`）与 `plugin/` 目录；与 `_mariadb.pil` 共用同一份复制段，来源为 `tools/mariadb-win/<arch>/`（仓库不直接入库二进制）。
- 加载顺序（Windows）：`_mysqlclient.pil` 同目录 → 可执行文件同目录 → 系统搜索序；插件目录默认指向库文件所在目录，也可通过底层 `plugin_dir` 选项覆盖。
- `MySQLdb` 已登记 `tools/embed_stdlib.py` 的 `PACKAGES`（包内文件内嵌）；`db/drivers/mysqlclient/` 在 `db` 包内自动收录。`_mysqlclient.pil`、`libmariadb.dll`、`plugin/` 保持外置。

### 8.2 构建注意

- 增量构建 `.pil` 默认跳过未变目标；修改原生源码或升级 ABI 后使用 `PIL=_mysqlclient`（只重建本插件）或 `PIL=all`（全部 `.pil`）。
- ABI 升级时旧 `.pil` 会在加载期被拒绝；ABI v12 起必须重建全部 `.pil` 与插件。
- C++ ABI 静态校验文件：`tests/ext/mysqlclient_abi_check.c`、`tests/ext/mysqlclient_abi_proto.c`（开发机手工编译，不进构建）。

### 8.3 验证状态与命令

- 离线用例 `tests/suite/879_mysqlclient_offline.pyl` 已入库并全绿，覆盖：导入与 `_mysql.version_info` 校验、异常层级、常量、`DBAPISet`、`converters`、`times`、`_compat`、`_mysql.result` 的 converter 选择/行形状/`describe`/`field_flags`、假连接游标层（mogrify/executemany/multi 回退/callproc/scroll/SSCursor）、连接参数校验、缺库或连不上时的异常类型。
- 离线直接运行（Windows cmd）：

```bat
build\pylua.exe tests\suite\879_mysqlclient_offline.pyl
```

- 联机用例 `tests/db/610_mysqlclient_basic.pyl`、`611_mysqlclient_types.pyl`、`612_mysqlclient_tx_errors.pyl`、`613_mysqlclient_cursors_multi.pyl` 已入库，使用 `tests/db/mysqlclient_compliance.pyl` 解析环境变量 `PYLUA_TEST_MYSQL`（URI 形式 `mysql://user:password@host:port/database`），只建 `TEMPORARY` 表避免污染目标库。**这些联机用例尚未在真实 MySQL/MariaDB 服务器上执行并录制 `.out` 基线**；需要真实服务器时：

```bat
set "PYLUA_TEST_MYSQL=mysql://user:password@127.0.0.1:3306/testdb"
build\pylua.exe --test-suite tests\db
```

- 本地无服务器时可先用离线用例与 `_mysqlclient.available()` 检查运行库部署。

---

## 9. 限制与已知偏差

1. **缺库行为不同**：`import MySQLdb` 成功，`connect()` 抛 `OperationalError(2002, "MariaDB Connector/C library not found")`；upstream 是 import 期 `ImportError`。
2. **`_get_native_connection()` 不支持**：调用抛 `NotSupportedError`（不提供 CPython C 扩展 ABI / PyCapsule / XTA 兼容）。
3. **`local_infile_dir` 不支持**：传非 `None` 抛 `NotSupportedError`；MariaDB Connector/C 没有该选项。
4. **`ssl_mode` 为近似映射**：MariaDB Connector/C 没有 `MYSQL_OPT_SSL_MODE`，驱动把 `DISABLED` / `PREFERRED` / `REQUIRED` / `VERIFY_CA` / `VERIFY_IDENTITY` 映射到 `ssl` 与 `ssl_verify_cert`；其中 `VERIFY_CA` 与 `VERIFY_IDENTITY` 在当前实现中相同（均为 `ssl=1` + `ssl_verify_cert=1`）；传入非空 `ssl` 字典会强制 SSL；`ssl=False` 关闭 SSL；`ssl_mode` 覆盖 `ssl` 的默认模式。
5. **错误映射与形状**：按 upstream `_mysql_Exception` 表映射；`args = (errno, msg)`，不额外加 `errno`/`sqlstate` 属性；`ER_WARNING_NOT_COMPLETE_ROLLBACK` 按 MariaDB 头取 `1196`；错误文案取自 libmariadb，不逐字对齐；连接已关闭时直接报 `OperationalError(2006, ...)`。
6. **单 VM 无连接锁**：连接对象不是线程安全句柄；`threadsafety = 1`（模块可共享，连接不可跨线程并发共享）。长查询/大结果集读取会阻塞当前 VM 线程；异步接口（Phase 2）**尚未实施**，上游 mysqlclient 本身也没有 async API。
7. **语言缺口规避（路线 B，内核零改动）**：本仓未实现 `bytes %`、`bytes/bytearray.strip` 族、`bytearray.clear()`、`frozenset` 继承，驱动内部用 `_compat.bytes_format` / `bytes_rstrip`、`del sql[:]` 与 `DBAPISet` 组合类替代；由此：
   - `isinstance(MySQLdb.STRING, frozenset)` 为 `False`；
   - 内置 `hash(DBAPISet 实例)` 走对象身份哈希（`__hash__()` 方法返回 frozenset 哈希）；
   - `re.Pattern.pattern` 在本仓是方法而非属性，游标正则改用源码字符串常量分别编译 str/bytes 版本；
   - `int(bytes)` 不支持，int converter 用 `decode('ascii')` 后 `int()`。
8. **接口/模块身份细节**：`MySQLdb._mysql` 与 `db.drivers.mysqlclient._mysql` 是不同模块对象但共享实现；类 `__module__` 为 `db.drivers.mysqlclient.*`，异常类 `__module__` 为 `MySQLdb`。
9. **文本协议**：不支持预处理语句（prepared statement）；`_mysql` 仅使用文本协议与 `mysql_real_query` 类接口。
10. **无连接池**：驱动不提供连接池 API（mysqlclient 上游亦无连接池）；需要池化时由应用层自行管理，或参考本仓其他驱动/`thread_shared` 方案。
11. **无 URI 连接串**：`MySQLdb.connect('mysql://...')` 不会被解析，请使用关键字参数；`tests/db/mysqlclient_compliance.pyl` 中的 URI 解析只是测试辅助逻辑。
12. **联机基线未录制**：`tests/db/610–613` 已写好但尚未在真实服务器执行；本机验证以离线用例与原生库可用性检查为准。

---

## 10. 参考与相关文档

- [mysqlclient迁移评估.md](OLD/mysqlclient迁移评估.md)（历史设计稿：架构、ABI、错误表、测试计划）
- [已知问题.md](已知问题.md) §3.3（差异与验证状态）
- [MariaDB数据库驱动使用说明及示例.md](MariaDB数据库驱动使用说明及示例.md)（共享 libmariadb、对比同步/异步与 URI 用法）
- [DB-API设计.md](DB-API设计.md)（公共 DB-API 约定）
- [子模块/README.md](子模块/README.md)（内置模块文档索引）
- 源码：`stdlib/MySQLdb/`、`stdlib/db/drivers/mysqlclient/`、`src/ext/mysqlclient/`
- 用例：`tests/suite/879_mysqlclient_offline.pyl`、`tests/db/610–613_mysqlclient_*.pyl`、`tests/db/mysqlclient_compliance.pyl`

# MariaDB 数据库驱动使用说明及示例

> 模块名：`mariadb`（顶层兼容 shim，转发到 `db.drivers.mariadb`）
> 原生底座：`_mariadb.pil`（外置插件）+ 运行期动态加载的 **MariaDB Connector/C**（`libmariadb`）
> 接口基线：**MariaDB Connector/Python 1.1.16 同步接口 + 2.0 新增项**（URI、`asyncConnect`、`AsyncConnection`/`AsyncCursor`、`create_pool`/`create_async_pool`）
> 口径：主要接口兼容（模块/类/方法/属性名称与调用形状、返回值结构、异常类型一致；错误文案与细节行为不逐字对齐）。
> 差异清单：[已知问题.md](../已知问题.md) §3.3；公共 DB-API 层：[DB-API设计.md](../DB-API设计.md)；架构与实现说明见 §8.4–§8.5。
> 回归用例：离线 `tests/suite/596_mariadb_offline.pyl`；联机 `tests/db/597–601`（需 `PYLUA_TEST_MARIADB`）。

---

## 1. 快速开始

```python
import mariadb

conn = mariadb.connect(
    host='127.0.0.1',
    port=3306,
    user='app',
    password='secret',
    database='testdb',
)
try:
    cur = conn.cursor()
    cur.execute(
        "CREATE TABLE IF NOT EXISTS items ("
        "id INT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(64), qty INT)"
    )

    cur.execute("INSERT INTO items (name, qty) VALUES (?, ?)", ("apple", 3))
    print("inserted id:", cur.lastrowid, "rowcount:", cur.rowcount)
    conn.commit()

    cur.execute("SELECT id, name, qty FROM items WHERE qty >= ? ORDER BY id", (1,))
    for row in cur.fetchall():
        print(row)

    cur.close()
finally:
    conn.close()
```

要点：

- 默认 `autocommit=False`：`INSERT`/`UPDATE`/`DELETE` 后需显式 `conn.commit()`（或 `rollback()`）；`with mariadb.connect(...) as conn:` 退出时**只关闭连接，不自动提交**（与 `mariadb` 上游一致，和 `sqlite3` 的 `with` 语义不同）。
- `cur.execute(...)` 返回 `None`，结果通过 `fetchone()` / `fetchmany()` / `fetchall()` / 迭代游标获取，不能链式 `execute(...).fetchall()`。
- 默认参数风格为 `qmark`（`?`）；同一语句也可使用 `%s`/`%d` 或 `%(name)s`，但**同一条语句不能混用**不同风格。
- 连接失败、认证失败、SQL 错误等按错误码映射为 `mariadb.Error` 子类（见 §5）。

---

## 2. 连接与连接参数

### 2.1 `connect()` 签名

```python
conn = mariadb.connect(*args, connectionclass=None, **kwargs)
```

- `connectionclass`：自定义 `Connection` 子类（缺省 `mariadb.Connection`）。
- 位置实参按上游 `dsn_keys` 顺序对应关键字，但首项是 `dsn`，所以**普通位置实参实际上不可用**（传入即报错）；可用的位置实参形式只有 **URI 连接串**（见 §2.3）。
- 未知关键字在联网前抛 `TypeError`；`dsn=` 抛 `ProgrammingError`；`_INT_KEYWORDS` 中的参数必须是 `int`（如 `port`/`*_timeout`/`ssl` 等）。

### 2.2 常用连接参数

| 参数 | 说明 |
|---|---|
| `host` / `port` | TCP 主机与端口（默认 3306） |
| `user` / `username` | 用户名（别名） |
| `password` / `passwd` | 口令（别名） |
| `database` / `db` | 默认数据库（别名） |
| `unix_socket` | Unix socket 路径（设置后通常不再走 TCP） |
| `autocommit` | 是否自动提交，默认 `False` |
| `charset` / `collation` | 字符集/排序规则，缺省 `utf8mb4` / `utf8mb4_general_ci` |
| `connect_timeout` / `read_timeout` / `write_timeout` | 连接/读/写超时（秒） |
| `reconnect` / `auto_reconnect` | 断线自动重连开关（1.1 参数，2.0 移除但本实现保留） |
| `local_infile` | 是否允许 `LOAD DATA LOCAL INFILE`（需服务端配合） |
| `compress` | 是否启用压缩协议 |
| `init_command` | 连接建立后执行的初始化 SQL |
| `default_file` / `default_group` | 读取 my.cnf 风格默认文件与组 |
| `plugin_dir` | 认证插件目录 |
| `ssl` / `ssl_*` | TLS：`ssl=True` 或 `ssl={...}` 字典（映射 `ca`/`cert`/`capath`/`key`/`cipher` 到 `ssl_*` 并置 `ssl=True`）；另有 `ssl_verify_cert`、`tls_version`、`ssl_crl` 等 |
| `client_flag` / `read_only` / `max_allowed_packet` | 能力位与连接级选项 |
| `converter` | 字段类型码 → 单参函数的字典，对非 NULL 取值做后处理（部分支持） |
| `use_ssl`（2.0） | 映射到 `ssl` |
| `socket_timeout` / `query_timeout`（2.0） | 映射到读/写超时 |
| `binary` / `dictionary` / `named_tuple` | 连接级游标缺省（2.0 新增；`cursor()` 未显式指定时继承） |
| `pool_name` / `pool_size` / `pool_reset_connection` / `pool_validation_interval` | 1.1 连接池参数；带 `pool_name` 的 `connect()` 会复用或创建连接池（见 §6） |

参数别名与校验在连接前完成；`status_callback` 会被收下并忽略（不支持 C 回调进 VM）。

### 2.3 URI 连接串

首个位置实参为 `mariadb://` 或 `mysql://` 连接串时解析为关键字参数，**显式关键字优先于 URI**：

```python
conn = mariadb.connect(
    'mariadb://app:secret@127.0.0.1:3306/testdb?autocommit=true',
    connect_timeout=5,
)
```

支持形式：

```text
mariadb://[user[:password]@][host][:port][/database][?key=value&key2=value2]
mysql://...
```

- 用户名/口令做百分号解码（如 `p%40ss` → `p@ss`）；
- 查询串支持布尔/整数/浮点等字面量解析（如 `autocommit=true`、`port=3308`、`x=1.5`）；
- URI 依赖 `urllib.parse`（按需导入；内嵌构建若未带 `urllib`，使用 URI 需自行提供该模块）。

### 2.4 连接对象常用方法/属性

| 方法 | 说明 |
|---|---|
| `cursor(cursorclass=None, **kwargs)` | 创建游标；缺省 `mariadb.Cursor` |
| `commit()` / `rollback()` | 提交/回滚当前事务（TPC 活跃时禁止） |
| `begin()` | 显式开始事务（`BEGIN`） |
| `close()` | 关闭连接；归池连接则归还连接池 |
| `ping()` / `reconnect()` / `reset()` | 探活/重连/重置会话；`reconnect`/`reset`/`change_user` 会使已有预编译语句失效 |
| `select_db(name)` / `database` 属性 | 切换默认数据库（`USE`，标识符反引号转义） |
| `change_user(user, password=None, database=None)` | 切换用户/口令/数据库 |
| `kill(id)` / `show_warnings()` | 杀连接/取上一条语句告警行 |
| `escape_string(value)` | 按连接字符集转义字面量（`str` 进 `str` 出） |
| `dump_debug_info()` | 输出调试信息到服务端日志 |
| `tpc_begin(xid)` / `tpc_prepare()` / `tpc_commit([xid])` / `tpc_rollback([xid])` / `tpc_recover()` | XA/TPC 两阶段提交（见 §5.3） |

| 属性 | 说明 |
|---|---|
| `database` / `user` | 当前默认库 / 用户名 |
| `character_set` / `character_set_name` / `collation` | 客户端字符集/排序规则 |
| `server_version` / `server_version_info` / `get_server_version()` | 服务器版本数值/元组 |
| `server_info` / `server_name` / `server_port` / `unix_socket` | 服务器信息 |
| `client_capabilities` / `server_capabilities` / `extended_server_capabilities` | 能力位 |
| `server_status` | 服务器状态位（`constants.STATUS`） |
| `tls_cipher` / `tls_version` | TLS 密码套件/协议版本；未加密为 `None` |
| `autocommit` | 当前自动提交状态（可赋值） |
| `auto_reconnect` | 自动重连开关（可赋值） |
| `socket` | 底层 `socket` 包装（重连后按新 fd 重建） |
| `open` | 探活结果（会发一次 `ping`） |
| `connection_id` / `thread_id` | 服务器端连接 id |
| `warnings` | 上一条语句告警数 |
| `dsn` | 创建连接时的参数字典副本 |
| `Warning` / `Error` / 各异常类 / `PoolError` / `xid` | 类上异常别名与 XA 事务 ID 构造器 |

### 2.5 `with` 语义

```python
with mariadb.connect(host='127.0.0.1', user='app', password='secret',
                     database='testdb') as conn:
    with conn.cursor() as cur:
        cur.execute("SELECT 1")
        print(cur.fetchone())
```

- 连接 `__exit__` 调用 `close()`，**不自动 commit**；需要持久化的事务请在块内显式 `conn.commit()`。
- 游标 `__exit__` 调用 `close()`，丢弃未读完的结果集。

---

## 3. 游标与查询

### 3.1 创建游标与选项

```python
cur = conn.cursor()                    # 元组行、缓冲游标、文本/二进制按命令自动选择
cur = conn.cursor(dictionary=True)     # 行形状为 dict
cur = conn.cursor(named_tuple=True)    # 行形状为命名元组（mariadb.Row）
cur = conn.cursor(buffered=False)      # 非缓冲：逐行向服务器取
cur = conn.cursor(prepared=True)       # 复用预编译语句（首次之后忽略语句文本）
cur = conn.cursor(binary=True)         # 强制二进制协议
```

支持的游标关键字：

| 参数 | 默认 | 说明 |
|---|---|---|
| `buffered` | `True` | `True` 一次取完结果到列表；`False` 逐行取（不可 `scroll`，用尽/关闭前不能发下一条命令） |
| `dictionary` | `False` | 行形状为 `dict`（键为列名） |
| `named_tuple` | `False` | 行形状为 `mariadb.Row` 命名元组；非法/下划线开头/关键字/重复列名改写为 `column_<列号>` |
| `prepared` | `False` | 预编译游标：首次 `execute` 后复用同一预编译语句，后续忽略语句文本 |
| `binary` | `False` | 强制使用二进制（预编译）协议 |
| `cursor_type` | `0` | 1.1 游标类型；`mariadb.constants.CURSOR.READ_ONLY` 使游标只读并走二进制协议 |

- 连接级 `binary`/`dictionary`/`named_tuple` 缺省会被 `conn.cursor()` 继承，可在 `cursor()` 中覆盖。
- `dictionary=True` 与 `named_tuple=True` 请二选一；同时传入时后者分支不会消费 `dictionary` 关键字，最终抛 `TypeError`。
- `cursor()` 不接受未知关键字（`TypeError`）。

### 3.2 `execute()` 与参数占位符

```python
cur.execute("SELECT * FROM items WHERE name = ?", ("apple",))
```

- 返回 `None`；结果经 `fetch*` 取。
- 占位符风格：
  - `?`（`paramstyle='qmark'`，推荐）；
  - `%s` / `%d`：按位置参数（tuple/list）替换；
  - `%(name)s`：按字典参数（`dict`）替换；
  - 同一语句内不同风格不能混用（`ProgrammingError: Mixing different parameter styles is not supported`）。
- 语句解析器识别 `' " \`` 字面量与 `/* */`（含 `/*!NNNNN`、`/*M!NNNNN` 版本注释）、`#`、`-- ` 注释；字面量与注释原样保留，不把其中的 `?`/`%s` 当占位符。
- 参数个数/键名不匹配、空语句、非法参数容器在客户端报 `ProgrammingError`。
- 协议选择（与上游一致）：
  - `INSERT`/`UPDATE`/`REPLACE`/`DELETE`/`DO`/`CALL` 默认走二进制（预编译语句）；
  - 其他命令默认走文本；
  - 参数含 `bytes`/`bytearray`/`date`（含 `datetime`）或 `binary=True` 时强制二进制；
  - 无参数时走文本（`CALL` 与 `CURSOR.READ_ONLY` 除外）；
  - 含 `INDICATOR.DEFAULT` 参数的行改走文本协议写 `DEFAULT` 字面量。

示例：三种参数风格

```python
cur.execute("SELECT ? + ?", (2, 3))                       # qmark
cur.execute("SELECT %s + %s", (2, 3))                     # format
cur.execute("SELECT %(a)s + %(b)s", {'a': 2, 'b': 3})     # pyformat
```

### 3.3 `executemany()`、`callproc()`、`nextset()`

```python
cur.executemany("INSERT INTO items (name, qty) VALUES (?, ?)",
                [("pear", 5), ("banana", 2), ("orange", 7)])
conn.commit()

cur.callproc("sp_add_item", ("grape", 4))
print(cur.fetchall())        # 存储过程结果集
print(cur.sp_outparams)      # 当前结果是否为输出参数集
```

- `executemany(statement, parameters)`：
  - 不走 MariaDB 批量协议，而是用预编译语句逐行执行（同一语句只向服务器预编译一次）；
  - `parameters` 为空抛 `ProgrammingError`；
  - 支持 `INDICATOR` 模拟：`NULL` → NULL；`DEFAULT` → 该行走文本协议写 `DEFAULT`；`IGNORE` → 沿用上一行同位置的值；`IGNORE_ROW` → 跳过该行。`IGNORE`/`IGNORE_ROW` 仅 `executemany()` 支持，`execute()` 中抛 `ProgrammingError`。
- `callproc(sp, data=())`：执行 `CALL sp(?, ...)`；结果/输出参数通过 `fetch*` 获取，`sp_outparams` 指示当前结果集是否为输出参数集。
- `nextset()`：跳到下一个结果集（丢弃当前剩余行）；没有更多结果集返回 `None`，有则返回 `True`。

### 3.4 取行与游标状态

| 方法/属性 | 说明 |
|---|---|
| `fetchone()` | 下一行；无更多行返回 `None` |
| `fetchmany(size=0)` | 最多 `size` 行；`size` 为 0/`None` 时用 `arraysize`（默认 1） |
| `fetchall()` | 余下全部行（`list`） |
| `for row in cur` | 迭代取行（生成器实现，行为与上游一致） |
| `next()` | `fetchone()` 的别名（1.1 接口） |
| `arraysize` | `fetchmany` 默认行数，默认 1 |
| `scroll(value, mode='relative')` | 仅缓冲游标：`relative`/`absolute` 移动位置；越界/非法模式抛 `ProgrammingError` |
| `rowcount` | `SELECT`：结果行数（非缓冲为已取行数）；DML：影响行数；未执行过为 `-1` |
| `rownumber` | 已取行数/当前位置；无结果集为 `None`（`scroll` 后随之更新） |
| `lastrowid` | `AUTO_INCREMENT` 生成的 id；无则 `None` |
| `field_count` | 当前结果列数 |
| `affected_rows` | 已弃用；有结果集时为 0，否则影响行数（建议用 `rowcount`） |
| `description` | 每列 11 项：`(名, 类型码, 显示宽度, 内部长度, 精度, 小数位, 可空, 标志, 表, 原始列名, 原始表名)` |
| `metadata` | 13 个键 → 各列元组的字典（catalog/schema/field/type/flags 等） |
| `warnings` | 上一条语句的告警数 |
| `sp_outparams` | 当前结果是否为存储过程输出参数集 |
| `closed` / `connection` | 游标是否关闭 / 所属连接 |
| `statement` | 最近解析后的语句文本（`prepared=True` 时后续 execute 复用它） |

### 3.5 行形状示例

```python
# 元组（默认）
cur = conn.cursor()
cur.execute("SELECT id, name, qty FROM items ORDER BY id")
print(cur.fetchall())                     # [(1, 'apple', 3), ...]

# 字典
cur = conn.cursor(dictionary=True)
cur.execute("SELECT id, name, qty FROM items ORDER BY id")
row = cur.fetchone()
print(row['name'], row['qty'])

# 命名元组
cur = conn.cursor(named_tuple=True)
cur.execute("SELECT id, name, qty FROM items ORDER BY id")
row = cur.fetchone()
print(row.id, row.name, row.qty)
```

### 3.6 缓冲/非缓冲与预编译

- **缓冲游标（默认）**：执行后把全部行一次取到客户端列表；`fetch*`/`scroll`/`rownumber` 基于列表，适合小结果集与需要随机滚动。
- **非缓冲游标**：`buffered=False`，逐行向服务器取；在结果集消费完或 `close()` 前，同一连接不能发下一条命令；`scroll` 不可用。
- **预编译游标**：`prepared=True`，首次 `execute` 后复用预编译语句；后续 `execute` 忽略传入语句文本（换语句请新建游标或先关闭）；`close()` 释放预编译语句。
- **二进制协议**：`INSERT/UPDATE/REPLACE/DELETE/DO/CALL` 或含 `bytes`/`date` 参数或 `binary=True` 时自动使用预编译语句；其余走文本协议。

---

## 4. 类型映射与参数

### 4.1 数据库值 → Python

| 数据库类型 | Python 值 |
|---|---|
| `TINYINT`/`SMALLINT`/`INT`/`BIGINT` 等整数（含 UNSIGNED） | `int` |
| `FLOAT` / `DOUBLE` | `float` |
| `DECIMAL` / `NEWDECIMAL` | `decimal.Decimal` |
| `DATE` | `datetime.date` |
| `DATETIME` / `TIMESTAMP` | `datetime.datetime` |
| `TIME` | `datetime.timedelta` |
| `CHAR`/`VARCHAR`/`TEXT` 等（字符集非 binary） | `str` |
| 字符集 63（binary）的列、`BLOB`/`VARBINARY` 等 | `bytes` |
| `NULL` | `None` |
| 零值日期（`0000-00-00` 等）/越界日期时间 | `None` |

### 4.2 Python 参数 → 数据库

| Python 值 | 绑定形式 |
|---|---|
| `None` | `NULL` |
| `bool` / `int` | 整数（`LONGLONG`；超出范围抛 `OverflowError`） |
| `float` | `DOUBLE` |
| `str` | 字符串（按连接字符集） |
| `bytes` / `bytearray` / `memoryview` | `BLOB`（`bytearray`/`memoryview` 归一为 `bytes`） |
| `datetime.date` / `datetime.datetime` / `datetime.time` | 日期/日期时间/时间参数（`normalize_param` 转标签元组） |
| `datetime.timedelta` | 时间间隔参数 |
| `decimal.Decimal` | 十进制文本（NaN/Infinity/sNaN 抛 `NotSupportedError`） |
| 其他对象 | `TypeError` |

说明：

- 文本协议下 `timedelta` 按 `[-]H:MM:SS[.ffffff]` 输出（与上游 `str(timedelta)` 不同，便于服务器解析）。
- `Decimal`/`float` 的 NaN/Inf 在参数检查阶段被拒绝（`NotSupportedError`）。
- 连接 `converter` 可按字段类型码注册后处理函数（对非 NULL 值调用）。

### 4.3 列信息与 `fieldinfo`

```python
cur.execute("SELECT id, name, qty FROM items")
desc = cur.description
print(desc[0])                    # 11 项列描述
fi = mariadb.fieldinfo()
print(fi.type(desc[0]))           # 'LONG' / 'VARCHAR' / ...
print(fi.flag(desc[0]))           # 'NOT_NULL | PRIMARY_KEY | AUTO_INCREMENT | ...'
print(cur.metadata)               # 13 键元数据字典
```

- `mariadb.fieldinfo()` 提供 `type(description)` 与 `flag(description)`；
- `mariadb.field_types` / `mariadb.field_flags` 是类型码/标志位到名称的映射表；
- `constants` 子包提供 `CLIENT`、`CURSOR`、`FIELD_TYPE`、`FIELD_FLAG`、`INDICATOR`、`STATUS`、`ERR`、`CAPABILITY`、`INFO`、`TPC_STATE` 等常量（同名同值）。

---

## 5. 事务与错误处理

### 5.1 事务

```python
conn.autocommit = False       # 默认即 False；显式关闭自动提交
try:
    cur = conn.cursor()
    cur.execute("UPDATE accounts SET balance = balance - ? WHERE id = ?", (100, 1))
    cur.execute("UPDATE accounts SET balance = balance + ? WHERE id = ?", (100, 2))
    conn.commit()
except mariadb.Error:
    conn.rollback()
    raise
```

- `autocommit` 默认 `False`；可在连接参数或连接后属性设置。
- `commit()`/`rollback()` 在 XA/TPC 事务活跃时抛 `ProgrammingError`。
- DDL 的隐式提交行为由 MariaDB/MySQL 服务器决定，不在驱动层模拟。
- `with mariadb.connect(...)` 退出只关闭连接；未提交事务由服务器按连接断开规则回滚，不能把 `with` 当自动提交。

### 5.2 异常层级与错误属性

异常类复用 `db.dbapi`（PEP 249 层级）：

```text
Warning
Error
 ├─ InterfaceError
 ├─ DatabaseError
 │   ├─ DataError
 │   ├─ OperationalError
 │   ├─ IntegrityError
 │   ├─ InternalError
 │   ├─ ProgrammingError
 │   └─ NotSupportedError
 └─ PoolError（本驱动连接池扩展）
```

- `mariadb.Error is db.dbapi.Error`；各异常类按 MariaDB 错误码表选择（见下表）；
- 异常实例带 `errno`、`sqlstate`、`msg`，`args == (errno, msg)`；
- **偏差**：本仓 `issubclass(mariadb.InterfaceError, mariadb.DatabaseError)` 为 `False`（上游为 `True`）；依赖该祖先关系的 `except` 写法需注意，见[已知问题](../已知问题.md) §3.3。

| 错误码 | 异常类 |
|---|---|
| `CR_SERVER_LOST` / `CR_SERVER_GONE_ERROR` / `CR_SERVER_HANDSHAKE_ERR` / `CR_IPSOCK_ERROR` / `CR_COMMANDS_OUT_OF_SYNC` | `InterfaceError` |
| 1406 1441 1230 1171 1264 1265 | `DataError` |
| 1065 1179 1007 1110 1111 1082 1741 1146 1449 1064 1149 1113 1112 1102 1103 1049 1054 | `ProgrammingError` |
| 1215 1062 1169 1364 1216 1452 1217 1451 1400 1401 1048 1690 4025 1826 | `IntegrityError` |
| 其余 ≥ 1000（含 2002/2003 等客户端连接错误） | `OperationalError` |
| < 1000 | `InternalError` |

示例：

```python
try:
    cur.execute("INSERT INTO items (id, name) VALUES (?, ?)", (1, "dup"))
except mariadb.IntegrityError as e:
    print(e.errno, e.sqlstate, e.msg, e.args)
except mariadb.OperationalError as e:
    print("server/connection error:", e.errno, e.msg)
```

### 5.3 XA / TPC 两阶段提交

```python
xid = mariadb.Connection.xid(0, 'gtrid', 'bqual')
conn.tpc_begin(xid)
try:
    cur.execute("INSERT INTO items (name, qty) VALUES (?, ?)", ("xa-item", 1))
    conn.tpc_prepare()
    conn.tpc_commit()
except mariadb.Error:
    conn.tpc_rollback()
    raise
```

- `Connection.xid(format_id, transaction_id, branch_qualifier)`：`format_id` 为 `int`（0 视为 1），两个 ID 为 `str` 且不超过 64 字符；含引号/反斜杠/分号/NUL/换行的 ID 被拒绝（防 XA 语句注入）。
- `tpc_begin` / `tpc_prepare` / `tpc_commit([xid])` / `tpc_rollback([xid])` / `tpc_recover()`；
- `tpc_recover()` 返回待决 TPC 事务的 xid 列表；XA 行为在假连接上验证，真实服务器联调见验证状态。

---

## 6. 连接池

### 6.1 1.1 `ConnectionPool`

```python
pool = mariadb.ConnectionPool(
    pool_name='app_pool',
    pool_size=5,
    pool_reset_connection=True,
    pool_validation_interval=500,   # 毫秒
    host='127.0.0.1', port=3306, user='app', password='secret', database='testdb',
)

# 直接从池取连接（也可用 mariadb.connect(pool_name='app_pool', **相同连接参数)）
conn = pool.get_connection()
try:
    cur = conn.cursor()
    cur.execute("SELECT 1")
    print(cur.fetchone())
finally:
    conn.close()      # 归池（不是真正关闭）

pool.close()          # 关闭池及其全部连接
```

- `pool_name` 必填且全局唯一；`pool_size` 范围 `1..64`（缺省 5）；建池时**预先连满** `pool_size` 个连接；
- `mariadb.connect(pool_name='...', **连接参数)`：池不存在则按传入连接参数创建；已存在则校验连接参数一致（不一致抛 `PoolError`）并借出连接；复用时需传入与建池一致的连接参数（池参数除外），或直接用 `pool.get_connection()`；
- `conn.close()` 在池连接上执行**归还**：`pool_reset_connection=True` 时先 `reset()`，否则若仍在事务中则 `rollback()`；
- 空闲超过 `pool_validation_interval` 毫秒的连接在借出前先 `ping()`，失效则替换新连接；
- 池满时 `get_connection()` 直接抛 `PoolError`（本 VM 单线程，没有等待者）；
- 池对象提供 `pool_name`、`pool_size`、`max_size`、`connection_count`、`pool_reset_connection`、`get_connection()`、`add_connection()`、`set_config()`、`close()`；注册表为 `mariadb._CONNECTION_POOLS`（`_POOLS` 别名）。

### 6.2 2.0 `create_pool()` / `SyncConnectionPool`

```python
pool = mariadb.create_pool(
    min_size=2, max_size=10,
    max_idle_time=600.0, max_lifetime=3600.0,
    validation_interval=30.0, acquire_timeout=30.0,
    enable_health_check=True, reset_connection=False, ping_threshold=0.25,
    host='127.0.0.1', port=3306, user='app', password='secret', database='testdb',
)

with pool.get_connection() as conn:
    cur = conn.cursor()
    cur.execute("SELECT 1")
    print(cur.fetchone())

conn = pool.acquire()
try:
    conn.cursor().execute("SELECT 1")
finally:
    pool.release(conn)

pool.close()
```

- 池参数与连接参数分离；`min_size` 缺省等于 `max_size`（默认 10）；连接按需建立，`open()` 可预建到 `min_size`；
- `with pool.get_connection() as conn:` 退出即 `release()`；也可 `acquire()`/`release()` 手动管理；
- `release()`：`reset_connection=True` 时 `reset()`，否则若仍在事务中 `rollback()`；已关闭/失效连接丢弃并在下次取用时补新；
- 空闲超过 `max_lifetime` 丢弃；空闲超过 `ping_threshold` 取用前 `ping`；`enable_health_check`/`max_idle_time`/`validation_interval`/`acquire_timeout` 当前只保存配置，不做后台健康检查与等待计时；
- 池满 `acquire()` 抛 `PoolError`；池关闭后操作抛 `PoolError('Pool is closed')`；
- `pool.config`、`pool.size` 可观测；`PoolConfig` 也可单独构造后传给 `SyncConnectionPool(connection_factory=..., config=...)`。

### 6.3 异步连接池

`create_async_pool(...)` 返回 `AsyncConnectionPool`（`SyncConnectionPool` 的异步门面）：

```python
pool = await mariadb.create_async_pool(
    min_size=1, max_size=2,
    host='127.0.0.1', port=3306, user='app', password='secret', database='testdb',
)
async with await pool.get_connection() as conn:
    cur = conn.cursor()
    await cur.execute("SELECT 1")
    print(await cur.fetchone())
await pool.close()
```

- `await pool.open()` / `await pool.acquire()` / `await pool.release(conn)` / `await pool.close()`；
- 与同步池共享同一套逻辑；I/O 期间不释放事件循环（见 §7）。

---

## 7. 异步门面（2.0）

```python
import asyncio
import mariadb

async def main():
    conn = await mariadb.asyncConnect(
        host='127.0.0.1', port=3306,
        user='app', password='secret', database='testdb',
    )
    try:
        cur = conn.cursor()          # 返回 AsyncCursor
        await cur.execute("SELECT 1")
        print(await cur.fetchone())

        async with conn.cursor() as acur:
            await acur.execute("SELECT ? + ?", (2, 3))
            print(await acur.fetchone())
    finally:
        await conn.close()

asyncio.run(main())
```

- `await mariadb.asyncConnect(...)` / `await mariadb.AsyncConnection.connect(...)` 返回 `AsyncConnection`（`Connection` 子类）；
- `conn.cursor()` 返回 `AsyncCursor`；`execute`/`executemany`/`callproc`/`fetchone`/`fetchmany`/`fetchall`/`scroll`/`close` 为协程方法；支持 `async with` 与 `async for`；
- `create_async_pool` / `AsyncConnectionPool` 见 §6.3；
- **重要限制**：当前异步门面内部直接调用同步实现，`await` 期间**不释放事件循环**；同一事件循环中的其他任务不会在数据库 I/O 上交错。真正的非阻塞卸载尚未实现；需要并发时可用多线程/`executor` 或在独立 VM 线程中连接。
- `asyncConnect` 不支持 `pool_name`（传了抛 `ProgrammingError`）；`AsyncConnection.connect` 是返回协程的 classmethod（`await` 结果与上游一致）。

---

## 8. 运行库、架构、构建与验证

### 8.1 运行库分发

- `import mariadb` 在**缺少 `libmariadb` 时仍成功**；`connect()` 才抛 `InterfaceError`（可通过 `mariadb.client_version_info`/`mariadb.client_version`/`mariadb.mariadbapi_version` 观察实际加载版本）。
- Windows：`build/Lib/libmariadb.dll` + 认证插件目录 `build/Lib/plugin/`（由 `build.sh`/CMake 从 `tools/mariadb-win/<arch>/` 复制，该目录不入库）；`.pil` 与 DLL 同目录。
- macOS：`libmariadb.3.dylib`；POSIX：`libmariadb.so.3`。
- `_mariadb.pil` 是外置插件（`build/Lib/_mariadb.pil`），不编进宿主；单文件 `embed` 构建不含该 `.pil`。

### 8.2 版本标识

- `mariadb.__version__ == '1.1.16'`、`__version_info__ == (1, 1, 16)`：对齐的上游 API 版本；
- `mariadb.mariadbapi_version` / `client_version_info` / `client_version`：运行期实际加载的 Connector/C 版本（本机当前为 `3.4.11` / `(3, 4, 11)` / `34011`；缺库时为 `None`）；
- `mariadb.__impl__ == 'pyonlua'`（上游为 `c`/`binary`/`python`）。

### 8.3 验证状态

- 离线回归 `tests/suite/596_mariadb_offline.pyl`：模块导入、接口清单、常量、`DbApiType`、URI 解析、非法连接参数，以及用假连接覆盖游标层的参数校验、文本替换、协议选择、缓冲/非缓冲、行形状、`scroll`、`executemany`、两种连接池与异步门面。
- 联机回归 `tests/db/597–601`：需环境变量 `PYLUA_TEST_MARIADB`（URI 形式），运行 `pylua --test-suite tests/db`；当前**尚未在真实服务器上执行/录制基线**（见[已知问题](../已知问题.md) §3.3）。
- ABI 校验：更换 Connector/C 大版本后重跑 `tests/ext/mariadb_abi_check.c`、`mariadb_abi_proto.c`（开发机 GCC，命令见文件头）。

### 8.4 架构、分层与实现说明

- **目标与分层**：兼容目标是 PyPI 包 `mariadb`（官方 Connector/Python），便于把 CPython 上的 MariaDB/MySQL 代码原样移植到 PyOnLua；沿用 [DB-API 设计](../DB-API设计.md) 的分层——原生插件只提供“句柄 + 原语”、运行期动态加载 `libmariadb`，协议/认证/TLS/类型编解码交给 Connector/C，接口形状放在 `.pyl` 脚本层；不修改内核 C++、不需要提升 ABI 版本。
- **不继承公共基类**：`mariadb` 自带 `Connection`/`Cursor` 类，只复用 `db.dbapi` 的异常身份，不继承 `ConnectionBase`/`CursorBase`——公共基类的 `execute()` 返回 self、`__exit__` 正常时提交，而 `mariadb` 是 `execute()` 返回 `None`、`with connect()` 退出即关闭；硬套会改变默认行为。
- **文件布局（与上游 `mariadb/` 包同构）**：

```text
stdlib/mariadb.pyl                        顶层兼容 shim（from db.drivers.mariadb import *）
stdlib/db/drivers/mariadb/
  __init__.pyl        connect / asyncConnect / create_pool / create_async_pool、URI、版本
  _base.pyl           异常别名（= db.dbapi）、PoolError、版本标识、空锁
  _sql.pyl            语句解析（占位符/注释/字面量）、参数归一、字面量替换、URI 解析
  connections.pyl     Connection / AsyncConnection / xid / XA(TPC)
  cursors.pyl         Cursor / AsyncCursor
  connectionpool.pyl  1.1 ConnectionPool；2.0 PoolConfig / SyncConnectionPool / AsyncConnectionPool
  constants/          CLIENT CAPABILITY CURSOR FIELD_TYPE FIELD_FLAG INDICATOR STATUS ERR
                      EXT_FIELD_TYPE INFO TPC_STATE（同名同值）
  dbapi20.pyl         DbApiType 与 PEP 249 类型对象/构造器
  field.pyl           field_types / field_flags / fieldinfo
  ▼
build/Lib/_mariadb.pil                    外置原生低层（不 embed；src/ext/mariadb/）
  mariadb_abi.h       手写最小 Connector/C 3.4 ABI（不含 mysql.h，构建期无需 SDK）
  mariadb_core.c      动态库加载、模块函数、connect()、错误映射、待决结果清理
  mariadb_conn.c      连接对象；mariadb_result.c 文本协议结果；mariadb_stmt.c 预编译语句
  mariadb_conv.c      取值转换、description/metadata、行组装
  ▼
libmariadb（Windows: .pil 同目录 libmariadb.dll；macOS: libmariadb.3.dylib；POSIX: libmariadb.so.3）
```

- **原生层接口与对象**：`_mariadb` 模块函数为 `available()`/`libversion()`/`load_error()`/`connect(opts)`/`set_types(date, datetime, timedelta, Decimal)`（后者登记四个构造类，取值时经 `pcall` 构造脚本对象）；`connect(opts)` 接收脚本层归一后的 `[名称, 值]` 列表，未知名称抛 `ProgrammingError`。三个私有插件对象：`_mariadb.connection`（连接方法/只读属性）、`_mariadb.result`（文本协议结果：`fetch_row/fetch_rows/field_count/affected_rows/description/metadata/more_results/next_result/close` 等）、`_mariadb.stmt`（二进制协议预编译语句：`execute(params)` 及同型取值/状态方法 + `param_count/errno/sqlstate/error/cursor`）；行形状码 0=元组、1=字典、2=命名元组（命名元组类由脚本层创建后传入）。
- **ABI 核对**：`mariadb_abi.h` 按官方公共头手写用到的结构体（`MYSQL_BIND`/`MYSQL_FIELD`/`MYSQL_TIME`）、枚举与函数指针表 `MariadbApi`，与“不含 sqlite3.h”同法；开发机校验程序（不进构建，更换 Connector/C 大版本后重跑）：`tests/ext/mariadb_abi_check.c` 对结构体 `sizeof`/`offsetof` 与关键常量做静态断言，`tests/ext/mariadb_abi_proto.c` 用 `__builtin_types_compatible_p` 逐项比对函数指针类型（曾抓到 `mysql_more_results`/`mysql_stmt_more_results` 返回 `my_bool` 而非 `int` 的错误）。错误码常量表可用 `python -I tools/gen_mariadb_err.py tools/mariadb-win/x64/include` 再生成。
- **生命周期/GC 与协议细节**：连接、结果、语句各持连接引用计数，`free` 钩子只释放 C 资源、不触碰 VM；同连接发新命令前先清待决结果（非缓冲文本结果读尽、语句结果逐个 `stmt_free_result`），否则服务器会报 `CR_COMMANDS_OUT_OF_SYNC`；`close`/`reset`/`change_user`/重连会使全部预编译语句失效（`ma_invalidate_stmts`）；会触发脚本异常的路径走 `pcall_native` 守护（`madb_guard`），先释放 C 资源再抛错。文本协议按 `?` 位置替换字面量（`None→NULL`、`Number→str()`、`bytes` 做 latin1 解码后转义、`timedelta→[-]H:MM:SS[.ffffff]`、其余转义后加引号）；二进制协议用 `MADB_BIND_DUMMY` 只记录 NULL/长度，再按需 `mysql_stmt_fetch_column` 重取该列，避免为每列预估缓冲。
- **构建备注**：`./build.sh release` 产出 `Lib/_mariadb.pil` 并复制 DLL 与认证插件；`CMakeLists.txt` 有同构 `_mariadb` 目标。`tests/ext/mariadb_abi_*.c` 的编译命令见各文件头。

### 8.5 1.1 与 2.0 兼容取舍

| 项 | 本实现取舍 |
|---|---|
| 游标参数 | 保留 1.1 的 `cursor_type`/`prepared`/`binary`/`buffered`/`dictionary`/`named_tuple`（2.0 移除 `cursor_type`/`prepared`，本实现仍保留） |
| `reconnect` / `auto_reconnect` | 保留 1.1 的连接参数与属性（2.0 移除） |
| `Cursor.next()`、`statement` | 保留（2.0 移除） |
| 类名 | `Connection` = `SyncConnection`、`Cursor` = `SyncCursor`（2.0 名字同时可用） |
| TLS 缺省 | 保留 1.1 行为（不强制校验证书） |
| 版本标识 | `__version__`/`__version_info__` 报告对齐的 API 版本 `1.1.16`；`mariadbapi_version`/`client_version_info`/`client_version` 是运行期实际加载的 Connector/C 版本；`__impl__ == 'pyonlua'` 标明实现来源 |
| 不做项 | 不做 MariaDB 批量协议（`executemany` 用预编译语句循环）、`status_callback`（收下忽略）、真正异步 I/O（异步为可等待门面）、对端证书解析 |

---

## 9. 限制与已知偏差

1. **验证状态**：联机用例 597–601 尚未在真实 MariaDB/MySQL 服务器上执行并录制 `.out` 基线；原生层取值/参数映射与协议交互目前主要依赖开发期手工冒烟与离线假连接覆盖。
2. **异常层级**：`InterfaceError` 不继承 `DatabaseError`（复用 `db.dbapi` 层级）；依赖 `except DatabaseError` 捕获接口错误的代码需显式同时捕获 `InterfaceError`。
3. **异步不真正异步**：`asyncConnect`/`AsyncConnection`/`AsyncCursor`/`create_async_pool` 是同步实现的可等待门面，I/O 期间阻塞事件循环；没有后台 I/O 线程/真正非阻塞协议。
4. **`executemany` 不走批量协议**：逐行预编译执行（同一语句只预编译一次），性能不如 MariaDB 批量协议；`INDICATOR` 仅 `executemany` 支持（`execute` 中 `IGNORE`/`IGNORE_ROW` 抛 `ProgrammingError`）。
5. **连接池限制**：单 VM 单线程，池不跨线程共享，锁为空实现；池满直接抛 `PoolError`，2.0 的 `acquire_timeout` 只保存不计时；`enable_health_check`/`max_idle_time`/`validation_interval` 不做后台健康检查与空闲回收（仅取用前按 `ping_threshold`/`max_lifetime` 处理）。
6. **不生效/未实现**：`status_callback` 收下即忽略；`tls_peer_cert_info`、`_tls_verify_status` 恒 `None`（不解析对端证书）；连接级 `native_object` 仅收下不生效；`converter` 为部分支持；`local_infile`/`compress` 等需服务端配置配合。
7. **位置实参**：除 URI 连接串外，普通位置实参与上游一致不可用（首参为 `dsn`，传入即报错）；请使用关键字或 URI。
8. **元数据与形状差异**：`DbApiType` 组合实现而非 `frozenset` 子类（`isinstance(mariadb.BINARY, frozenset)` 为 False）；`Cursor.__iter__` 返回生成器；`AsyncConnection.connect` 为返回协程的 classmethod；`mariadb.Connection.__module__` 为 `db.drivers.mariadb.connections`、`Cursor` 为 `...cursors`、异常为 `db.dbapi`。
9. **取值/文案差异**：文本协议 `timedelta` 写作 `[-]H:MM:SS[.ffffff]`；`metadata` 的 `length`/`max_length` 按字面含义填（与上游 1.1.16 写反不同）；`ext_type_or_format` 恒 `NONE`；`CAPABILITY.CAN_HANDLE_EXPIRED_PASSWORDS` 取 `1 << 22`；`conn.dsn` 返回创建参数副本（上游 1.1.16 恒 `None`）；`rownumber` 在 `scroll()` 后更新。
10. **TLS**：保留 1.1 行为（不强制校验证书），可用 `ssl_verify_cert`/`ssl_ca`/`ssl_cert`/`ssl_key` 等配置；对端证书详情不解析（`tls_peer_cert_info` 为 `None`）。
11. **分发与内嵌**：`mariadb` 已登记 `LAZY`，包内文件随 `db` 包内嵌；URI 依赖 `urllib.parse`，内嵌构建若未带 `urllib` 需自备；`_mariadb.pil`、`libmariadb.dll` 与 `plugin/` 必须随 `Lib/` 外置分发。
12. **`DbApiType` 与类型常量**：`mariadb.STRING`/`BINARY`/`NUMBER`/`DATE`/`TIME`/`DATETIME`/`TIMESTAMP`/`ROWID` 等支持 `==`/`in`/迭代/`len`/哈希，但不是 `frozenset` 子类。

---

## 10. 参考

- 架构、分层、ABI 与实现说明：本文 §8.4–§8.5
- [已知问题.md](../已知问题.md) §3.3：MariaDB 驱动的详细偏差与验证状态
- [DB-API设计.md](../DB-API设计.md)：公共 `db.dbapi` 层与驱动分层
- 源码：`stdlib/mariadb.pyl`、`stdlib/db/drivers/mariadb/`、`src/ext/mariadb/`
- 用例：`tests/suite/596_mariadb_offline.pyl`、`tests/suite/754_audit_p0_mariadb_http.pyl`、`tests/db/597–601`
- ABI 核对：`tests/ext/mariadb_abi_check.c`、`tests/ext/mariadb_abi_proto.c`；错误码再生成：`python -I tools/gen_mariadb_err.py tools/mariadb-win/x64/include`

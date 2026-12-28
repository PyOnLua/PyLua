# PostgreSQL 数据库驱动（psycopg 3 兼容）使用说明及示例

> 模块名：`psycopg`（顶层兼容 shim，实现在 `db.drivers.psycopg`）
> 原生底座：`_psycopg.pil`（外置插件）+ 运行期动态加载的 **libpq**
> 接口基线：**psycopg 3.3.9**（同步核心、异步核心、pipeline、服务端游标、COPY、类型适配）
> 口径：主要接口兼容——模块/类/方法/属性名称与调用形状、返回值结构、异常类型一致；错误文案与细节行为不逐字对齐。
> 差异清单：[已知问题.md](../已知问题.md) §3.3；公共 DB-API 层：[DB-API设计.md](../DB-API设计.md)；原生层/脚本包装实现说明见 §10.4。
> 回归用例：离线 `tests/suite/603_psycopg_offline.pyl`、`604_psycopg_pq.pyl`；联机 `tests/db/605–609`（需 `PYLUA_TEST_POSTGRES`，尚未在真实服务器录制基线）。

---

## 1. 快速开始

### 1.1 同步连接

```python
import psycopg

conn = psycopg.connect(
    "postgresql://app:secret@127.0.0.1:5432/testdb",
    autocommit=False,
    prepare_threshold=5,
)
try:
    with conn.cursor() as cur:
        cur.execute(
            "create table if not exists items ("
            "id serial primary key, name text not null, qty int)"
        )
        cur.execute(
            "insert into items (name, qty) values (%s, %s)",
            ("apple", 3),
        )
        print("rowcount:", cur.rowcount, "status:", cur.statusmessage)
        conn.commit()

        cur.execute(
            "select id, name, qty from items where qty >= %s order by id",
            (1,),
        )
        for row in cur.fetchall():
            print(row)
finally:
    conn.close()
```

### 1.2 异步连接

```python
import asyncio
import psycopg


async def main():
    conn = await psycopg.AsyncConnection.connect(
        "postgresql://app:secret@127.0.0.1:5432/testdb",
        autocommit=False,
    )
    try:
        async with conn.transaction():
            async with conn.cursor() as cur:
                await cur.execute(
                    "insert into items (name, qty) values (%s, %s)",
                    ("pear", 5),
                )
                await cur.execute("select id, name, qty from items order by id")
                async for row in cur:
                    print(row)
    finally:
        await conn.close()


asyncio.run(main())
```

### 1.3 关键约定

- `paramstyle` 为 `pyformat`：默认占位符为 `%s`（位置参数）与 `%(name)s`（映射参数）；`%t` 强制文本参数、`%b` 强制二进制参数；字面百分号写作 `%%`。
- `cur.execute(...)` 返回游标本身（可链式 `cur.execute(...).fetchone()`），结果通过 `fetchone()` / `fetchmany()` / `fetchall()` / 迭代游标读取。
- 默认 `autocommit=False`：执行查询时自动开启事务（`BEGIN`），`commit()` / `rollback()` 结束事务；也可以 `with conn.transaction():` 使用事务上下文。
- **`with psycopg.connect(...) as conn:` 在正常退出时自动 `commit()`，异常退出时自动 `rollback()`，然后关闭连接**（与 `sqlite3` / mysqlclient 驱动的 `with` 语义不同；mysqlclient 的 `with conn` 只关闭连接）。
- `with conn.cursor() as cur:` 退出时只关闭游标；事务由连接或 `conn.transaction()` 控制。
- 异步连接属性 `autocommit` / `isolation_level` / `read_only` / `deferrable` 为**只读**，必须 `await conn.set_autocommit(...)` 等方法修改；同步连接可直接赋值或调用 `set_*()`。
- 连接失败、SQL 错误等映射为 `psycopg.Error` 及其子类（按 SQLSTATE 细分，见 §7）；`except psycopg.Error` 与 `except db.dbapi.*` 都可接住。
- 缺少 `libpq` 运行库时，`import psycopg` 仍成功；`connect()` 等操作才抛 `OperationalError`（见 §10）。

---

## 2. 架构与导入路径

### 2.1 分层结构

```text
业务代码: import psycopg / from psycopg.types.json import Jsonb
  ▼
stdlib/psycopg.pyl                    顶层兼容 shim：公开面 + psycopg.* 子模块别名
  │  sys.modules["psycopg.<name>"] = db.drivers.psycopg.<name>
  ▼
stdlib/db/drivers/psycopg/            纯脚本驱动（包）
  │  pq/             上游 psycopg.pq 的脚本包装（枚举、Conninfo/Escaping、命名元组、错误清洗）
  │  errors.pyl      异常层级 + Diagnostic + 254 个 SQLSTATE 类（_errors_gen.pyl 生成）
  │  adapt/_transformer/_adapters_map/adapt.pyl + types/*   类型适配系统
  │  sql/_queries/_enums/_oids/_struct/_encodings/...       查询与编解码底座
  │  generators/waiting                                      生成器协议与同步/异步等待
  │  _connection_base/connection/connection_async            连接状态机
  │  _cursor_base/cursor/cursor_async/_server_cursor*        游标
  │  _copy_base/_copy/_copy_async/copy.pyl                   COPY 子系统
  │  _pipeline_base/_pipeline/_pipeline_async.pyl            pipeline 子系统
  │  client_cursor/raw_cursor/transaction/_tpc/_preparing/... 其余组件
  ▼
src/ext/psycopg/*.cpp → build/Lib/_psycopg.pil   原生层（动态加载 libpq，不链接导入库）
```

- 顶层 `psycopg` 只转发公开面并把 `psycopg.*` 子模块登记到 `sys.modules`：`psycopg.sql is db.drivers.psycopg.sql`、`psycopg.types.json.Jsonb is db.drivers.psycopg.types.json.Jsonb`，类身份不分裂。
- 本仓导入机制在 `pyl_import_module` 先查 `sys.modules`、再查“父模块属性即子模块”；仅靠 `from db.drivers.psycopg import *` 不会复制模块对象与下划线名，因此 shim 显式导入并登记所有子模块（含 `pq.*`、`types.*` 与内部 `_*` 模块）到 `sys.modules`，保证嵌套导入路径与上游一致。
- 类定义处的 `__module__` 固定为 `db.drivers.psycopg.*`；顶层 `psycopg` 是兼容 shim。
- `psycopg.__all__` 与上游一致（53 项），并额外提供 `psycopg.sql`、`psycopg.errors`、`psycopg.rows`、`psycopg.types`、`psycopg.pq`、`psycopg.adapters`、`psycopg.postgres`、`psycopg.dbapi20`、`psycopg.conninfo` 等子模块属性。
- `psycopg.pq.__impl__ == "pil"`（上游可能是 `c`/`binary`/`python`）。

### 2.2 推荐导入方式

```python
import psycopg
from psycopg import sql, errors, rows, pq, adapt
from psycopg import Connection, AsyncConnection, Cursor, AsyncCursor
from psycopg.types.json import Json, Jsonb
from psycopg.types.range import Range, Int4Range
from psycopg.types.multirange import Multirange, Int4Multirange
```

`import psycopg.sql`、`from psycopg.types.json import Jsonb` 等嵌套导入路径与上游一致。

---

## 3. 连接与连接串

### 3.1 连接入口与签名

```python
conn = psycopg.connect(conninfo="", *, autocommit=False, prepare_threshold=5,
                       context=None, row_factory=None, cursor_factory=None, **kwargs)
```

- `psycopg.connect` 等价于 `psycopg.Connection.connect`，返回 `psycopg.Connection`。
- 异步入口：`conn = await psycopg.AsyncConnection.connect(...)`（`connect` 是 `async classmethod`，返回协程，必须 `await`）。
- `conninfo` 可以是空串、关键字形式 DSN 或 PostgreSQL URI：

```python
psycopg.connect("host=127.0.0.1 port=5432 dbname=testdb user=app password=secret")
psycopg.connect("postgresql://app:secret@127.0.0.1:5432/testdb?connect_timeout=5")
psycopg.connect(host="127.0.0.1", port=5432, dbname="testdb",
                user="app", password="secret", connect_timeout=5)
```

- 连接参数（`host`、`port`、`dbname`、`user`、`password`、`sslmode`、`options`、`application_name`、`connect_timeout` 等）遵循 libpq conninfo；未知/非法参数在连接前报错。
- 支持多 host 连接串（`host=a,b`）与 `conninfo_attempts` 逐个尝试；多个尝试都失败时抛出包含各次失败说明的异常。
- `connect_timeout` 由 `timeout_from_conninfo` 归一：缺省/`<=0` 取 130 秒，`0 < value < 2` 提升到 2 秒，支持小数值取整。
- `autocommit` 默认 `False`；`prepare_threshold` 默认 `5`（连续执行达到阈值后自动准备语句；`None` 禁用自动准备，`0` 表示首次执行即准备）；`prepare_threshold` 也可在连接建立后通过属性修改。
- `context` 可传连接/游标等适配上下文，用于复制其 `adapters` 映射到新连接；`row_factory` 设置默认行工厂；`cursor_factory` 设置默认游标类。
- `prepared_max` 默认 `100`，超过时淘汰最旧的预编译语句（`None` 表示不设上限）。

### 3.2 连接串工具（`psycopg.conninfo`）

```python
from psycopg import conninfo

print(conninfo.make_conninfo(host="localhost", port=5432,
                             dbname="testdb", user="app", password="s p"))
# host=localhost port=5432 dbname=testdb user=app password='s p'

params = conninfo.conninfo_to_dict(
    "host=localhost port=5432 dbname=testdb", user="app")
print(params["host"], params["port"], params["user"])   # localhost 5432 app

print(conninfo.timeout_from_conninfo({"connect_timeout": "5"}))   # 5
print(conninfo.timeout_from_conninfo({"connect_timeout": "0"}))   # 130
print(conninfo.timeout_from_conninfo({"connect_timeout": "1"}))   # 2
```

- `make_conninfo(conninfo="", **kwargs)`：合并已有连接串与关键字参数（关键字覆盖），返回合法连接串；含空格/引号/反斜杠的值会按 libpq 规则转义。
- `conninfo_to_dict(conninfo="", **kwargs)`：解析为字典（值为字符串；关键字覆盖同名项）。
- `timeout_from_conninfo(params)`：读取 `connect_timeout` 并归一为秒数；非法值抛 `ProgrammingError`。
- `pq.Conninfo.parse(bytes)`、`pq.Conninfo.get_defaults()` 可查看 libpq 原始解析结果与默认选项（`ConninfoOption` 命名元组序列）。
- 异步多 host 尝试由 `conninfo_attempts_async` 负责；本仓 asyncio 没有 `loop.getaddrinfo`，其 DNS 解析使用同步 `socket.getaddrinfo`。

### 3.3 连接属性与常用方法

同步 `Connection` / 异步 `AsyncConnection` 共享 `BaseConnection` 状态机：

| 属性/方法 | 说明 |
|---|---|
| `closed` / `broken` | 连接是否已关闭 / 是否因中断而断开（非显式 `close()`） |
| `autocommit` | 自动提交状态；同步可赋值，异步只读（用 `await set_autocommit()`） |
| `isolation_level` | 隔离级别；`None` 或 `IsolationLevel` 枚举；同步可赋值，异步用 `await set_isolation_level()` |
| `read_only` / `deferrable` | 只读 / 可延迟事务属性；同步可赋值，异步用 `await set_read_only()` / `await set_deferrable()` |
| `prepare_threshold` / `prepared_max` | 预编译语句阈值 / 上限（可读写属性） |
| `row_factory` / `cursor_factory` / `server_cursor_factory` | 默认行工厂 / 普通游标类 / 服务端游标类 |
| `info` | `ConnectionInfo` 对象（见 §3.4） |
| `adapters` | 该连接的 `AdaptersMap`（写时复制，见 §6.5） |
| `pgconn` | 底层 `psycopg.pq.PGconn` 对象 |
| `fileno()` | 底层 socket 描述符 |
| `cursor(name="", *, binary=False, row_factory=None, scrollable=None, withhold=False)` | 创建游标；`name` 非空返回服务端游标（`ServerCursor`） |
| `execute(query, params=None, *, prepare=None, binary=False)` | 创建游标并执行，返回游标 |
| `commit()` / `rollback()` | 提交 / 回滚当前事务 |
| `autocommit` / `set_autocommit(value)` | 设置自动提交；只能在空闲（IDLE）状态修改 |
| `set_isolation_level(value)` / `set_read_only(value)` / `set_deferrable(value)` | 显式设置事务属性（异步必须用 `await` 版本） |
| `transaction(savepoint_name=None, force_rollback=False)` | 事务上下文管理器（同步 `with`，异步 `async with`） |
| `pipeline()` | pipeline 上下文管理器（同步 `with`，异步 `async with`） |
| `notifies(timeout=None, stop_after=None)` | 通知迭代器（同步 `for`，异步 `async for`） |
| `add_notice_handler(cb)` / `remove_notice_handler(cb)` | 服务端 NOTICE 回调（参数为 `Diagnostic`） |
| `add_notify_handler(cb)` / `remove_notify_handler(cb)` | LISTEN/NOTIFY 回调（参数为 `Notify`） |
| `cancel()` / `cancel_safe(timeout=30.0)` | 取消当前操作（同步立即取消 / 非阻塞安全取消） |
| `wait(gen, interval=0.1, timeout=None)` | 驱动内部等待生成器协议的方法（高级用法） |
| `tpc_begin(xid)` / `tpc_prepare()` / `tpc_commit([xid])` / `tpc_rollback([xid])` / `tpc_recover()` | 两阶段提交（见 §7.4） |
| `xid(format_id, gtrid, bqual)` | 构造 `Xid` |
| `close()` | 关闭连接（异步为 `await conn.close()`） |
| `__enter__/__exit__` / `__aenter__/__aexit__` | 连接上下文：正常退出提交、异常退出回滚，最后关闭 |

连接对象在 `with` / `async with` 中的行为：

```python
with psycopg.connect(**params) as conn:
    conn.execute("insert into items (name, qty) values (%s, %s)", ("x", 1))
# 正常退出：commit() 后 close()

try:
    with psycopg.connect(**params) as conn:
        conn.execute("insert into items (name, qty) values (%s, %s)", ("y", 1))
        raise RuntimeError("boom")
except RuntimeError:
    pass
# 异常退出：rollback() 后 close()
```

### 3.4 `conn.info`（`ConnectionInfo`）

| 属性/方法 | 说明 |
|---|---|
| `vendor` | 固定为 `"PostgreSQL"`（本实现口径） |
| `host` / `hostaddr` / `port` / `dbname` / `user` / `password` / `options` | 连接参数（字符串；`port` 为整数） |
| `dsn` | 由当前连接参数生成的连接串（`make_conninfo`） |
| `get_parameters()` | 非默认连接参数字典（不含 password） |
| `status` | `pq.ConnStatus`（`OK`/`BAD` 等） |
| `transaction_status` | `pq.TransactionStatus`（`IDLE`/`INTRANS`/`INERROR`/`ACTIVE`/`UNKNOWN`） |
| `pipeline_status` | `pq.PipelineStatus`（`OFF`/`ON`/`ABORTED`） |
| `server_version` | 服务端版本整数（如 `160000`） |
| `full_protocol_version` | 完整协议版本（libpq 支持时；否则 `protocol_version * 10000`） |
| `backend_pid` | 后端进程号 |
| `error_message` | 最近一次连接错误信息 |
| `timezone` | 连接时区 tzinfo；本仓无 `zoneinfo`，固定返回 UTC |
| `encoding` | 当前客户端编码（如 `"utf-8"`） |
| `parameter_status(name)` | 查询服务端 `ParameterStatus`（如 `"client_encoding"`） |

### 3.5 连接与异步的差异

- 同步 `Connection.connect` 是普通 classmethod，直接返回连接；异步 `AsyncConnection.connect` 返回协程，必须 `await`。
- 异步连接的 `autocommit` / `isolation_level` / `read_only` / `deferrable` 属性**只读**，赋值抛 `AttributeError`，需用 `await set_*()` 方法。
- 异步连接的事务/pipeline 上下文管理器与异步游标迭代器均用显式类实现（`__aenter__`/`__aexit__`/`__aiter__`/`__anext__`），支持 `async with` / `async for`；详见 §9。

---

## 4. 游标与查询

### 4.1 游标类

| 类 | 说明 |
|---|---|
| `Cursor` | 默认游标；结果缓冲在客户端；支持 `execute`/`executemany`/`fetch*`/`stream`/`copy` |
| `ServerCursor` | 服务端游标（`conn.cursor(name="...")`）；使用 `DECLARE`/`FETCH`/`MOVE`/`CLOSE` |
| `ClientCursor` | 客户端参数插值游标（`%s`/`%(name)s` 在客户端转义合并，`mogrify()` 可用） |
| `RawCursor` | 原始查询游标：SQL 原样发送，占位符为 PostgreSQL `$1`/`$2` |
| `RawServerCursor` | 服务端原始查询游标 |
| `AsyncCursor` / `AsyncServerCursor` / `AsyncClientCursor` / `AsyncRawCursor` / `AsyncRawServerCursor` | 对应的异步版本 |

```python
cur = conn.cursor()                                    # Cursor
dcur = conn.cursor(row_factory=rows.dict_row)          # 字典行
scur = conn.cursor(name="my_cursor", scrollable=True)  # ServerCursor
ccur = psycopg.ClientCursor(conn)                      # 客户端绑定
rcur = psycopg.RawCursor(conn)                         # 原始 $1 占位符
```

- `Connection.execute(...)` 内部创建默认游标并执行；`conn.cursor()` 的默认类由 `cursor_factory` 决定。
- `cursor(name="...")` 返回服务端游标，详见 §8.1。
- 异步连接 `conn.cursor(...)` 返回 `AsyncCursor` 或 `AsyncServerCursor`。

### 4.2 `execute()` 与参数绑定

```python
cur.execute(
    "select id, name from items where qty >= %s and name like %s order by id",
    (1, "a%"),
)

cur.execute(
    "insert into items (name, qty) values (%(name)s, %(qty)s)",
    {"name": "pear", "qty": 5},
)

cur.execute(b"select 11 as x")                 # bytes SQL 也支持
cur.execute(sql.SQL("select {} as x").format(42))  # sql.Composable
```

- 位置参数使用 `%s`，映射参数使用 `%(name)s`；重复使用同一命名占位符会复用同一个参数位置（`select %(x)s, %(x)s`）。
- `%t` 强制文本格式参数，`%b` 强制二进制格式参数，`%s` 自动选择；同一语句可混合使用（如 `select %t, %b, %s`）。
- `params` 为序列或映射；`str`/`bytes` 直接作为 `params` 会抛 `TypeError`（必须用 `(value,)` 包装单参数）。
- 占位符数量/名称与参数不匹配会抛 `ProgrammingError` 或 `TypeError`（如缺少参数、多余参数、映射/序列形状不匹配）。
- `execute(query, params=None, *, prepare=None, binary=None)`：
  - `prepare=True` 强制准备该语句；`prepare=False` 禁止准备；`None` 按 `prepare_threshold` 自动决定。
  - `binary=True` 要求二进制结果；`None` 使用游标当前 `format`（`pq.Format.TEXT` 或 `BINARY`）。
- `execute()` 返回游标自身（`cur.execute(...) is cur`）；无参数且非二进制时走简单查询协议，可执行多条以分号分隔的语句。
- 执行后常用属性：`rowcount`（结果行数/受影响行数，未知为 `-1`）、`statusmessage`（如 `INSERT 0 1`）、`rownumber`（已取行位置）、`description`（列描述列表或 `None`）、`pgresult`（底层结果）。

### 4.3 取行、迭代与结果切换

```python
cur.execute("select g from generate_series(1, 5) as g")

print(cur.rowcount, cur.rownumber)   # 5 0
print(cur.fetchone())                # (1,)
print(cur.fetchmany(2))              # [(2,), (3,)]
print(cur.fetchall())                # [(4,), (5,)]
print(cur.fetchone())                # None
print(cur.rownumber)                 # 5
```

- `fetchone()`：下一行或 `None`；`fetchmany(size=0)`：缺省用 `cur.arraysize`（默认 1）；`fetchall()`：剩余全部行；返回列表（行工厂决定行形状）。
- 游标可迭代：`for row in cur:` 内部调用 `fetchone()`，取尽后停止。
- `scroll(value, mode="relative")`：`relative` 相对当前位置、`absolute` 绝对定位；越界抛 `IndexError`，未知模式抛 `ValueError`。仅客户端缓冲游标可用；服务端游标使用自己的 `scroll()`（见 §8.1）。
- 游标 `close()` 后 `closed` 为 `True`，再执行/取行抛 `InterfaceError`；`with cur:` 退出时关闭。
- 无结果集时调用 `fetch*` 抛 `ProgrammingError("no result available")` 或 `ProgrammingError("the last operation didn't produce records...")`。

多结果集（简单协议下执行多条语句）：

```python
cur.execute("select 1; select 2")
print(cur.fetchone())      # (1,)
print(cur.nextset())       # True（有下一个结果集）
print(cur.fetchone())      # (2,)
print(cur.nextset())       # None（没有更多结果集）
```

- `nextset()` 返回 `True` 表示切换到下一结果集，`None` 表示没有更多。
- `cur.results()` 迭代所有结果集（逐个返回游标）；`cur.set_result(index)` 切换到指定结果集（支持负索引，返回 `self`）。

### 4.4 `stream()` 流式取行

```python
for row in cur.stream("select g from generate_series(1, 5) as g"):
    print(row)
```

- 同步 `Cursor.stream(query, params=None, *, binary=None, size=1)` 是生成器，逐行从服务端读取结果；`size=1` 使用单行模式，`size>1` 使用分块模式（需要 libpq 支持，见 §11）。
- `stream()` 不能在 pipeline 模式中使用（抛 `ProgrammingError`）。
- 提前退出生成器时，驱动会尝试取消查询并消费已收到的结果，尽量让连接恢复到可用状态。
- 异步 `AsyncCursor.stream(...)` 为执行后逐行返回的异步迭代器；当前只支持 `size=1`，`size>1` 抛 `NotSupportedError`（见 §9、§11）。

### 4.5 `executemany()`

```python
cur.executemany(
    "insert into items (name, qty) values (%s, %s)",
    [("a", 1), ("b", 2), ("c", 3)],
)
print(cur.rowcount)   # 3（未传 returning 时的累计受影响行数）
```

- `cur.executemany(query, params_seq, *, returning=False)`：
  - `returning=False`（默认）：批量执行并累计 `rowcount`；
  - `returning=True`：保留每组结果集，配合 `nextset()` / `results()` 读取（适合 `INSERT ... RETURNING`）；
  - 空 `params_seq` 不执行任何语句。
- 如果 libpq 支持 pipeline，`executemany` 自动使用 pipeline 提高吞吐（内部 `_no_lock` pipeline）；不支持时走 no-pipeline 分支。异步版本同样使用 `AsyncPipeline.is_supported()` 分支。
- `executemany` 返回值通常为 `None`，通过 `cur.rowcount` / 结果集读取结果。

### 4.6 `description` 与 `Column`

`cur.description` 是 `Column` 对象列表（无结果集时为 `None`）。每个 `Column` 可当作 7 元组索引/迭代，也提供属性：

```python
cur.execute("select id, name from items")
for col in cur.description:
    print(col.name, col.type_code, col.type_display,
          col.display_size, col.internal_size,
          col.precision, col.scale, col.null_ok)
```

`Column` 的 7 元组顺序为 `(name, type_code, display_size, internal_size, precision, scale, null_ok)`；`null_ok` 在本实现中恒为 `None`。`type_display` 形如 `int4`、`numeric(10,2)`、`varchar(5)`；`type_code` 是 PostgreSQL OID。

### 4.7 行工厂（`psycopg.rows`）

```python
import psycopg
from psycopg import rows

cur = conn.cursor(row_factory=rows.dict_row)
cur.execute("select 1 as a, 'x' as b")
print(cur.fetchone())          # {'a': 1, 'b': 'x'}

cur = conn.cursor(row_factory=rows.namedtuple_row)
cur.execute("select 1 as a, 'x' as b")
r = cur.fetchone()             # Row(a=1, b='x')
print(r.a, r.b)

cur = conn.cursor(row_factory=rows.scalar_row)
cur.execute("select 7")
print(cur.fetchone())          # 7

cur = conn.cursor(row_factory=rows.args_row(lambda a, b: a + b))
cur.execute("select 2, 3")
print(cur.fetchone())          # 5

cur = conn.cursor(row_factory=rows.kwargs_row(lambda **kw: sorted(kw.items())))
cur.execute("select 1 as z, 2 as y")
print(cur.fetchone())          # [('y', 2), ('z', 1)]
```

内置行工厂：

| 工厂 | 行形状 |
|---|---|
| `tuple_row` | 默认，普通 `tuple` |
| `dict_row` | 列名 → 值的 `dict` |
| `namedtuple_row` | `namedtuple`（类型名 `Row`，字段名按 Python 标识符清洗） |
| `class_row(cls)` | 用 `cls(**列字典)` 构造实例 |
| `args_row(func)` | `func(*列值)` |
| `kwargs_row(func)` | `func(**列字典)` |
| `scalar_row` | 第一列的值（无列时抛 `ProgrammingError`） |

- 行工厂可通过 `psycopg.connect(row_factory=...)`、`conn.cursor(row_factory=...)` 或 `cur.row_factory = ...` 设置；也可直接设置 `conn.row_factory`。
- 无结果集时调用需要列信息的行工厂会得到 `InterfaceError("the cursor doesn't have a result")`。

---

## 5. SQL 组合（`psycopg.sql`）

动态拼接表名、列名等标识符时，使用 `psycopg.sql` 提供的组合对象，避免手写字符串拼接：

```python
from psycopg import sql

stmt = sql.SQL("select {} from {} where id = {}").format(
    sql.Identifier("name"),
    sql.Identifier("items"),
    sql.Literal(42),
)
print(stmt.as_string())
# select "name" from "items" where id = 42

cur.execute(
    sql.SQL("select {} from {} where id = %s").format(
        sql.Identifier("name"), sql.Identifier("items")
    ),
    (42,),
)
```

常用对象与函数：

| 对象/函数 | 说明 |
|---|---|
| `sql.SQL(str)` | 一段原样 SQL 片段（支持 `{}` / `{name}` 占位符格式化） |
| `sql.Identifier(*parts)` | SQL 标识符；按组件转义并用 `.` 连接（`Identifier("s", "t")` → `"s"."t"`） |
| `sql.Literal(value)` | SQL 字面量；按连接编码/类型适配转义（无连接上下文时按默认规则近似） |
| `sql.Placeholder(name="", format=PyFormat.AUTO)` | 参数占位符，`as_string()` 生成 `%s` / `%(name)s` / `%t` / `%b` |
| `sql.NULL` / `sql.DEFAULT` | 预定义 `SQL("NULL")` / `SQL("DEFAULT")` |
| `sql.Composed` / `sql.Composable` | 组合对象基类与组合序列；支持 `+`、`*`、`join()`、`format()` |
| `sql.quote(obj)` / `sql.as_string(obj)` / `sql.as_bytes(obj)` | 转为字面量/字符串/字节串 |

示例（离线可直接验证）：

```python
from psycopg import sql

print(sql.SQL("select {} from {}").format(
    sql.Identifier("t"), sql.Literal(1)).as_string())
# select "t" from 1

print(sql.Identifier("a b").as_string())       # "a b"
print(sql.Identifier('a"b').as_string())       # "a""b"
print(sql.Literal("a'b").as_string())          # 'a''b'
print(sql.Literal(b"a'b").as_string())         #  E'a''b'::bytea
print(sql.Placeholder("name").as_string())     # %(name)s
print(sql.quote(1), sql.quote("x'y"))          # 1 'x''y'

print((sql.Identifier("x") * 3).as_string())   # "x""x""x"
print(sql.SQL(",").join([sql.Identifier("a"), sql.Identifier("b")]).as_string())
# "a","b"
print(sql.SQL("{}").format(sql.SQL("1")).as_bytes())   # b'1'
```

注意事项：

- `SQL.format()` 只支持 `{}` / `{0}` / `{name}` 形式；不支持格式说明符（如 `{:d}` 抛 `ValueError`）和转换符（如 `{!r}` 抛 `ValueError`）。
- 不能在同一模板中混用自动编号与手动编号（抛 `ValueError`）。
- `sql.Identifier()` 不能为空；组件必须是 `str`；`sql.SQL()` 的值必须是 `str`。
- `as_string()` 适合日志/调试；实际执行时 `cur.execute()` 会结合连接编码与转义上下文处理 `Composable`。
- `ClientCursor.mogrify(query, params)` 返回客户端绑定后的 SQL 字符串，见 §8.4。

---

## 6. 类型适配与参数转换

### 6.1 默认类型映射

驱动在 `postgres.register_default_types` / `register_default_adapters` 中注册了 PostgreSQL 常用类型：

| PostgreSQL 类型 | Python 类型/说明 |
|---|---|
| `bool` | `bool` |
| `int2` / `int4` / `int8` / `oid` 等整数 | `int` |
| `float4` / `float8` | `float` |
| `numeric` / `decimal` | `decimal.Decimal`（支持 `NaN`、`Infinity`、`-Infinity`） |
| `text` / `varchar` / `bpchar` / `name` / 未知类型 | `str`（`SQL_ASCII` 编码保留 `bytes`） |
| `bytea` | `bytes` |
| `uuid` | `uuid.UUID` |
| `json` / `jsonb` | Python 对象（默认 `json.loads` 结果：`dict`/`list`/标量） |
| `date` | `datetime.date` |
| `time` / `timetz` | `datetime.time`（带/不带时区） |
| `timestamp` / `timestamptz` | `datetime.datetime`（`timestamptz` 带 tzinfo） |
| `interval` | `datetime.timedelta`（文本协议）；二进制 interval 见 §11 |
| `inet` / `cidr` | `ipaddress` 的地址/接口/网络对象（延迟导入 `ipaddress`） |
| 数组（如 `int4[]`、`text[][]`） | `list`（支持空数组、`NULL` 元素、嵌套数组） |
| `range`（如 `int4range`、`int8range`、`daterange` 等） | `Range` / 具体子类（`Int4Range` 等） |
| `multirange`（PG 14+） | `Multirange` / 具体子类（`Int4Multirange` 等） |
| `record` | `tuple` |
| 枚举/复合类型/hstore | 需显式注册适配器（见 §6.4） |

- 参数绑定由 `Transformer` 按 Python 类型选择 dumper；结果加载按列 OID 选择 loader。文本格式（`TEXT`）与二进制格式（`BINARY`）都支持常用类型。
- 对 `timestamptz`：本仓无 `zoneinfo`，文本格式按字面偏移解码，二进制按 UTC；`ConnectionInfo.timezone` 返回 UTC。
- 本仓不支持 `int(bytes)`/`float(bytes)` 等，驱动内部已按本仓方言实现数值/日期二进制加载（结果 repr 对齐 CPython 3.15）。

### 6.2 文本与二进制参数/结果

```python
# 默认文本格式
cur.execute("select %s::int4, %s::text", (42, "héllo"))
print(cur.fetchone())   # (42, 'héllo')

# 二进制参数：%b 强制单个参数走二进制；binary=True 要求整个结果集走二进制
with conn.cursor(binary=True) as bcur:
    bcur.execute("select %b::int4, %b::numeric", (7, Decimal("12.34")))
    print(bcur.fetchone())   # (7, Decimal('12.34'))

# 单次 execute 指定结果格式
cur.execute("select %s::int4 as x", (5,), binary=True)
print(cur.fetchone())        # (5,)
```

- 占位符 `%t` / `%b` / `%s` 分别强制文本/二进制/自动参数格式；`execute(..., binary=True)` 要求二进制结果（等价于 `cursor(binary=True)` 或 `cur.format = pq.Format.BINARY`）。
- 二进制协议支持 bool、整数、numeric/Decimal（含 NaN/Inf）、float、text、bytea、uuid、jsonb、date/time/timestamp/timestamptz/interval、数组、range/multirange、composite 等（见 `tests/db/606`、`608`）。
- `Decimal` 的 `NaN`、`Infinity`、`-Infinity` 可往返（`Decimal("NaN").is_nan()` 等）。
- 数组支持 `[]`、`[None]`、`[1, None, 3]`、二维数组以及含逗号/引号/反斜杠/空串的文本元素。

### 6.3 JSON、包装类型与 DB-API 构造器

```python
from psycopg.types.json import Json, Jsonb

cur.execute(
    "select %s::json, %s::jsonb",
    (Json({"a": 1}), Jsonb({"b": [1, 2]})),
)
print(cur.fetchone())   # ({'a': 1}, {'b': [1, 2]})
```

- `Json(obj)` 以 `json` 类型转储；`Jsonb(obj)` 以 `jsonb` 类型转储；参数值也可以是普通 dict/list（按 JSON 类型适配规则处理）。
- 自定义 JSON 编解码：

```python
import json
from psycopg.types.json import set_json_dumps, set_json_loads

# 全局设置（省略 context）
set_json_dumps(lambda obj: json.dumps(obj, ensure_ascii=False))
set_json_loads(lambda data: json.loads(data))

# 仅作用于某个连接/游标（context 传连接或游标）
set_json_dumps(lambda obj: json.dumps(obj, separators=(",", ":")), conn)
set_json_loads(lambda data: json.loads(data), conn)
```

- `psycopg.Binary(obj)`：DB-API 的二进制包装对象，`repr` 形如 `Binary(b'ab')`；默认适配器会把它按 `bytea` 转储。
- `psycopg._wrappers` 提供强制按特定 PostgreSQL 数值类型转储的包装：`Int2`、`Int4`、`Int8`、`IntNumeric`、`Float4`、`Float8`、`Oid`；`repr(Int2(3))` 为 `Int2(3)`。
- DB-API 构造器与类型对象：`psycopg.Date`、`Time`、`Timestamp`、`DateFromTicks`、`TimeFromTicks`、`TimestampFromTicks`、`Binary`；`psycopg.BINARY`、`DATETIME`、`NUMBER`、`ROWID`、`STRING`（`DBAPITypeObject`，与 OID 比较/成员判断）。`TimestampFromTicks(0)` 使用 UTC epoch，返回 `1970-01-01 00:00:00+00:00`。

### 6.4 扩展类型注册（enum / composite / hstore / range / multirange）

```python
from psycopg.types import TypeInfo
from psycopg.types.enum import EnumInfo, register_enum
from psycopg.types.composite import CompositeInfo, register_composite
from psycopg.types.hstore import register_hstore
from psycopg.types.range import RangeInfo, register_range
from psycopg.types.multirange import MultirangeInfo, register_multirange

# 查询类型元数据；不存在返回 None（异步连接需 await）
info = TypeInfo.fetch(conn, "int4")
print(info.name, info.oid, info.array_oid, info.regtype, info.delimiter)
# int4 23 1007 integer ,

# 枚举类型：先由服务端 CREATE TYPE，再注册
einfo = EnumInfo.fetch(conn, "mood")
register_enum(einfo, conn)          # 自动生成 enum 类
Mood = einfo.enum
cur.execute("select %s::mood", (Mood.ok,))

# 或指定自己的 Enum 类/映射
# register_enum(einfo, conn, enum=MyMood, mapping={MyMood.A: "a_label"})

# 复合类型：factory 为类时默认用 cls(**字段字典) 构造；
# 非 Sequence 类需要提供 make_sequence(obj, info) -> 序列
class Pair:
    def __init__(self, a, b):
        self.a = a
        self.b = b

cinfo = CompositeInfo.fetch(conn, "pair")
register_composite(cinfo, conn, factory=Pair,
                   make_sequence=lambda obj, info: (obj.a, obj.b))

# hstore：需服务端已 CREATE EXTENSION hstore
register_hstore(TypeInfo.fetch(conn, "hstore"), conn)

# 自定义范围/多范围（内置 int4range 等已默认注册）
rinfo = RangeInfo.fetch(conn, "my_range")
register_range(rinfo, conn)
mrinfo = MultirangeInfo.fetch(conn, "my_multirange")
register_multirange(mrinfo, conn)
```

- 以上 `register_*` 的 `context` 参数传连接/游标时只注册到该连接/游标的适配器映射；省略时注册到全局 `psycopg.postgres.adapters`。推荐按连接注册，避免跨连接污染。
- `TypeInfo.fetch(conn, name)` 同步返回 `TypeInfo` 或 `None`；`AsyncConnection` 返回 awaitable，需 `await TypeInfo.fetch(aconn, name)`。
- 内置范围/多范围类型（`int4range`、`int8range`、`numrange`、`daterange`、`tsrange`、`tstzrange` 及其 multirange）在驱动导入时已注册，可直接使用。
- `hstore` 需服务端安装扩展；`enum`/`composite` 需先在数据库创建对应类型，再 `fetch` + `register_*`。
- 本仓 `enum` 类内 `classmethod` 会被当成枚举成员；驱动内部 `PyFormat` 使用 `staticmethod`（迁移自定义代码时注意）。

### 6.5 范围、多范围与 record

```python
from psycopg.types.range import Range, Int4Range
from psycopg.types.multirange import Multirange, Int4Multirange

r = Int4Range(1, 5, "[)")
print(repr(r), str(r), r.lower, r.upper, r.bounds, r.isempty, 3 in r, 5 in r)
# Int4Range(1, 5, '[)') [1, 5) 1 5 [) False True False

print(Range(empty=True).isempty, str(Range(empty=True)))   # True empty
print(r == Int4Range(1, 5, "[)"), r < Int4Range(2, 5, "[)"))  # True True

mr = Int4Multirange([Int4Range(1, 5), Int4Range(10, 20)])
print(repr(mr), str(mr), len(mr), list(mr))
# Int4Multirange([Int4Range(1, 5, '[)'), Int4Range(10, 20, '[)')]) {[1, 5), [10, 20)} 2 [...]
```

- `Range(lower=None, upper=None, bounds="[)", empty=False)`：`bounds` 仅接受 `[)`、`(]`、`()`、`[]`；空范围 `Range(empty=True)`。属性：`lower`、`upper`、`bounds`、`isempty`、`lower_inf`、`upper_inf`、`lower_inc`、`upper_inc`；支持成员判断、比较、哈希。
- `Multirange(items=())`：`Range` 序列，支持 `len`/迭代/索引/切片/比较/增删；`Int4Multirange`、`Int8Multirange`、`NumericMultirange`、`DateMultirange`、`TimestampMultirange`、`TimestamptzMultirange` 为具体子类。
- `record` 类型默认加载为 `tuple`（文本/二进制均支持）；`psycopg.types.composite` 的 `TupleDumper` 负责把 Python `tuple` 作为 record 转储。

### 6.6 适配器系统（`adapt` / `AdaptersMap`）

- `psycopg.adapters`：全局 `AdaptersMap`，包含默认类型与适配器。
- `conn.adapters`：连接级 `AdaptersMap`（写时复制）；`cur.adapters`：游标级映射。修改连接/游标适配器不会影响全局默认值。
- `AdaptersMap` 主要方法：
  - `register_dumper(cls, dumper)`：为 Python 类型（或 `None` 表示按 OID）注册 `Dumper` 子类；
  - `register_loader(oid_or_name, loader)`：为 OID 或类型名注册 `Loader` 子类；
  - `get_dumper(cls, format)` / `get_dumper_by_oid(oid, format)` / `get_loader(oid, format)`；
  - `types`：`TypesRegistry`，可按名称/OID 查询 `TypeInfo`（如 `conn.adapters.types["int4"].oid == 23`、`.array_oid == 1007`）。
- 自定义适配器骨架：

```python
from psycopg.adapt import Dumper, Loader
from psycopg import pq

class UpperDumper(Dumper):
    oid = 25                     # text；也可写 0 并在 SQL 中显式 cast
    format = pq.Format.TEXT
    def dump(self, obj):
        return obj.upper().encode("utf-8")

class MyLoader(Loader):
    format = pq.Format.TEXT
    def load(self, data):
        return bytes(data).decode("utf-8")

conn.adapters.register_dumper(str, UpperDumper)   # 示例：仅影响该连接
# conn.adapters.register_loader(oid, MyLoader)
```

- `Dumper` 默认 `quote()` 会按连接转义；`Loader.load()` 接收 `bytes`/`memoryview`，返回 Python 对象。
- `psycopg.adapt.Transformer` 是每连接/游标的值转换器，提供 `dump_sequence`/`load_row`/`load_rows`/`load_sequence`/`as_literal` 等低层接口；普通业务代码无需直接操作。

---

## 7. 事务、TPC 与错误处理

### 7.1 事务与自动提交

```python
conn = psycopg.connect(**params)       # 默认 autocommit=False

conn.execute("insert into items (name, qty) values (%s, %s)", ("x", 1))
conn.rollback()                        # 撤销未提交修改

conn.execute("insert into items (name, qty) values (%s, %s)", ("x", 1))
conn.commit()                          # 提交

print(conn.info.transaction_status)    # TransactionStatus.IDLE

conn.autocommit = True                 # 后续语句立即生效（需在空闲状态）
conn.execute("insert into items (name, qty) values (%s, %s)", ("y", 2))
conn.autocommit = False
```

- `autocommit=False` 时，首次执行语句自动发送 `BEGIN`，之后 `info.transaction_status` 为 `INTRANS`；`commit()` / `rollback()` 发送 `COMMIT` / `ROLLBACK` 并回到 `IDLE`。
- 事务内发生 SQL 错误时，状态变为 `INERROR`，必须 `rollback()` 才能继续执行新语句（PostgreSQL 事务语义）。
- `autocommit=True` 时每条语句独立提交；`with conn:` 在自动提交模式下仍会尝试 `commit()`（无事务时为空操作）。
- 只能在空闲状态修改 `autocommit` / `isolation_level` / `read_only` / `deferrable`；在事务中修改抛 `ProgrammingError`。
- `IsolationLevel` 枚举值：`READ_UNCOMMITTED`、`READ_COMMITTED`、`REPEATABLE_READ`、`SERIALIZABLE`。

### 7.2 事务上下文管理器

```python
with conn.transaction():
    conn.execute("insert into items (name, qty) values (%s, %s)", ("a", 1))
# 正常退出提交；异常退出回滚
```

- `with conn.transaction() as tx:` 返回 `Transaction` 对象；外层事务自动 `BEGIN` / `COMMIT`，异常时 `ROLLBACK` 并重新抛出异常。
- 嵌套 `conn.transaction()` 自动使用保存点（默认名称 `_pg3_1` 等）；内层异常被捕获后只回滚到保存点，外层继续。
- `with conn.transaction(force_rollback=True):` 即使正常退出也回滚。
- 显式回滚：

```python
with conn.transaction() as tx:
    conn.execute("insert into items (name, qty) values (%s, %s)", ("b", 1))
    raise psycopg.Rollback(tx)   # 触发回滚，Rollback 异常被上下文吞掉
```

- 在 `conn.transaction()` 块内禁止直接调用 `conn.commit()` / `conn.rollback()`（抛 `ProgrammingError`）；应通过上下文退出或 `Rollback` 控制。
- `tx.status` 为 `Transaction.Status` 枚举：`NOT_STARTED`、`ACTIVE`、`COMMITTED`、`FAILED`、`ROLLED_BACK_EXPLICITLY`、`ROLLED_BACK_WITH_ERROR`。
- 异步写法：

```python
async with conn.transaction() as tx:
    await conn.execute("insert into items (name, qty) values (%s, %s)", ("c", 1))
```

### 7.3 事务属性

```python
conn.isolation_level = psycopg.IsolationLevel.SERIALIZABLE
conn.read_only = True
conn.deferrable = True
# 下一条语句开始时发送：
# BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY DEFERRABLE

conn.read_only = False
conn.deferrable = False
conn.isolation_level = psycopg.IsolationLevel.READ_COMMITTED
```

- 属性为 `None` 时使用服务端默认；修改后在下一次自动 `BEGIN` 时生效。
- 异步连接必须 `await conn.set_isolation_level(...)`、`await conn.set_read_only(...)`、`await conn.set_deferrable(...)`。

### 7.4 两阶段提交（TPC）

```python
xid = conn.xid(42, "gtrid", "bqual")   # 或 Xid(42, "gtrid", "bqual")
conn.tpc_begin(xid)
conn.execute("insert into items (name, qty) values (%s, %s)", ("tpc", 1))
conn.tpc_prepare()
conn.tpc_commit()                      # 或 conn.tpc_rollback()
```

- `Xid(format_id, gtrid, bqual)` 表示分布式事务标识；`Xid.from_parts(...)`、`Xid.from_string(...)`、`str(xid)`、哈希/比较均支持。
- `conn.tpc_begin(xid)` 要求连接空闲且非 autocommit；`tpc_prepare()` 发送 `PREPARE TRANSACTION`；`tpc_commit(xid=None)` / `tpc_rollback(xid=None)` 完成或回滚；`tpc_recover()` 查询 `pg_prepared_xacts` 返回 `Xid` 列表。
- TPC 与普通 `commit()` / `rollback()` / `cancel()` 不能混用（抛 `ProgrammingError`）。
- 异步连接提供 `await tpc_begin/prepare/commit/rollback/recover` 版本。

### 7.5 异常层级与 SQLSTATE

```text
psycopg.Error
├── psycopg.InterfaceError
└── psycopg.DatabaseError
    ├── psycopg.DataError
    ├── psycopg.OperationalError
    │   ├── ConnectionTimeout
    │   ├── CancellationTimeout
    │   └── PipelineAborted
    ├── psycopg.IntegrityError
    ├── psycopg.InternalError
    ├── psycopg.ProgrammingError
    └── psycopg.NotSupportedError
psycopg.Warning
```

- 基础异常类同时继承 `db.dbapi` 对应类（如 `IntegrityError` 继承 `db.dbapi.IntegrityError` 与 `DatabaseError`），因此 `except psycopg.Error` 与 `except db.dbapi.Error` 均可接住；`psycopg.Warning` 继承 `db.dbapi.Warning`。
- `psycopg.errors` 还包含 **254 个 SQLSTATE 具体异常类**（由 `tools/gen_psycopg_tables.py` 生成到 `_errors_gen.pyl`），例如 `errors.UniqueViolation`（23505）、`errors.DivisionByZero`（22012）、`errors.UndefinedTable`（42P01）等。
- `errors.lookup("23505")` 或 `errors.lookup("UNIQUE_VIOLATION")` 返回对应异常类（未知抛 `KeyError`）；`errors.get_base_exception("23505")` 返回 SQLSTATE 前缀对应的基础类（未知返回 `DatabaseError`）；`errors.error_from_result(pgresult)` 按结果构造异常。
- `Error` 实例属性：
  - `args`：错误消息文本；
  - `sqlstate`：SQLSTATE 码（如 `"23505"`）；
  - `diag`：`Diagnostic` 对象；
  - `pgresult`：失败查询对应的 `PGresult`（无则为 `None`）；
  - `pgconn`：连接失败时的连接快照（`FinishedPGconn` 或 `None`）。
- `Diagnostic` 常用属性：`severity`、`severity_nonlocalized`、`sqlstate`、`message_primary`、`message_detail`、`message_hint`、`statement_position`、`internal_position`、`internal_query`、`context`、`schema_name`、`table_name`、`column_name`、`datatype_name`、`constraint_name`、`source_file`、`source_line`、`source_function`。
- 连接已关闭时 `FinishedPGconn` 保存连接信息，对它的操作抛 `OperationalError("the connection is closed")`。

示例：

```python
try:
    cur.execute("insert into items (id, name) values (%s, %s)", (1, "dup"))
except psycopg.errors.UniqueViolation as ex:
    print(ex.sqlstate)                      # 23505
    print(ex.diag.severity)                 # ERROR
    print(ex.diag.message_primary)          # duplicate key value violates unique constraint ...
    print(ex.diag.constraint_name)
    print(isinstance(ex, psycopg.IntegrityError))   # True
    print(isinstance(ex, psycopg.Error))            # True
    conn.rollback()                         # 事务进入 INERROR 后需要回滚恢复
```

- 除零错误通常是 `errors.DivisionByZero`（SQLSTATE `22012`，属于 `DataError`）；语法错误通常是 `ProgrammingError`（`42601`）；唯一约束冲突是 `IntegrityError`/`UniqueViolation`（`23505`）；表不存在是 `UndefinedTable`（`42P01`）。
- 异步代码同样使用 `try/except psycopg.errors.*`；捕获后需要 `await conn.rollback()` 恢复。

### 7.6 NOTICE 与 LISTEN/NOTIFY

```python
# NOTICE 回调
def on_notice(diag):
    print("NOTICE:", diag.severity, diag.message_primary)

conn.add_notice_handler(on_notice)
conn.execute("do $$ begin raise notice 'hello notice'; end $$")
conn.remove_notice_handler(on_notice)

# LISTEN/NOTIFY：建议 LISTEN 连接使用 autocommit=True
listener = psycopg.connect(URI, autocommit=True)
listener.execute("listen my_channel").close()

sender = psycopg.connect(URI, autocommit=True)
sender.execute("notify my_channel, 'payload-1'").close()

for n in listener.notifies(timeout=5, stop_after=1):
    print(n.channel, n.payload, n.pid)      # Notify(channel, payload, pid)
```

- `Notify` 是命名元组 `(channel, payload, pid)`；`notifies(timeout=None, stop_after=None)` 支持超时和收到指定条数后停止。
- 也可以 `conn.add_notify_handler(callback)` 注册回调；回调参数为 `Notify`。同一连接上同时使用 `notifies()` 与 notify handler 会产生警告，建议只选一种。
- 异步版本：`async for n in conn.notifies(timeout=5, stop_after=1): ...`。
- 若使用 `notifies()` 迭代器，连接应先执行 `LISTEN`（通常 `autocommit=True`，避免 LISTEN 停留在未提交事务中）。

---

## 8. 进阶：服务端游标、Pipeline、COPY、Client/Raw 游标

### 8.1 服务端游标（`ServerCursor`）

```python
with conn.transaction():
    with conn.cursor(name="my_scroll", scrollable=True) as sc:
        sc.execute("select id, name from items order by id")
        print(sc.name, sc.scrollable, sc.withhold, sc.itersize)
        print(sc.fetchone())
        print(sc.fetchmany(2))
        print(sc.fetchall())
        sc.scroll(-1)
        print(sc.fetchone())
```

- `conn.cursor(name="...", scrollable=None, withhold=False)` 返回 `ServerCursor`；`execute()` 内部 `DECLARE` 游标并 `DESCRIBE`，`fetch*()` 通过 `FETCH` 取行，`scroll()` 通过 `MOVE` 移动。
- 服务端游标必须在事务中使用（`with conn.transaction():` 或已开启事务）；`withhold=True` 允许游标在创建事务提交后继续使用。
- `itersize` 默认 `100`，迭代游标时按页 `FETCH FORWARD itersize`。
- 服务端游标不支持 `executemany()`（抛 `NotSupportedError`），不支持 pipeline 模式（抛 `NotSupportedError`）。
- `close()` 发送 `CLOSE`；`with` 退出自动关闭。
- `RawServerCursor(conn, name)` 使用原始 `$n` 占位符；异步版本为 `AsyncServerCursor`。

### 8.2 Pipeline 模式

```python
with conn.pipeline() as p:
    c1 = conn.cursor()
    c2 = conn.cursor()
    c1.execute("select %s::int4 as a", (11,))
    c2.execute("select %s::int4 as a", (22,))
    p.sync()                       # 发送并接收所有排队结果
    print(c1.fetchone(), c2.fetchone())
# 退出 pipeline：恢复 OFF 状态
```

- `with conn.pipeline() as p:` 进入 pipeline 模式；`cur.execute()` 在 pipeline 中排队，直到 `p.sync()`（或 pipeline 退出）才同步结果。
- `p.status` 为 `pq.PipelineStatus`（`ON`/`ABORTED`/`OFF`）；`conn.pgconn.pipeline_status` 可查看底层状态。
- `psycopg.Pipeline.is_supported()` / `psycopg.AsyncPipeline.is_supported()` 检查当前 libpq 是否支持 pipeline（需要 libpq >= 14）。
- pipeline 支持嵌套；`executemany()` 在支持 pipeline 时会自动使用内部 pipeline 加速。
- 在 pipeline 模式中不能使用 `stream()`（抛 `ProgrammingError`）和服务端游标（抛 `NotSupportedError`）；`COPY` 可与 pipeline 组合但需按驱动状态机使用。
- 异步版本：

```python
async with conn.pipeline() as p:
    c1 = conn.cursor()
    c2 = conn.cursor()
    await c1.execute("select %s::int4 as a", (11,))
    await c2.execute("select %s::int4 as a", (22,))
    await p.sync()
    print(await c1.fetchone(), await c2.fetchone())
```

### 8.3 COPY 协议

```python
with conn.transaction():
    cur = conn.cursor()
    cur.execute("create temp table items_copy (a int, b text)")

    # COPY FROM：写行
    with cur.copy("copy items_copy (a, b) from stdin") as cp:
        cp.write_row((1, "x"))
        cp.write_row((2, "a\tb"))
        cp.write_row((3, None))

    # COPY TO：解析行
    with cur.copy("copy (select a, b from items_copy order by a) to stdout") as cp:
        cp.set_types(["int4", "text"])
        for row in cp.rows():
            print(row)          # (1, 'x'), (2, 'a\tb'), (3, None)

    # COPY TO：按原始块读取
    with cur.copy("copy (select a, b from items_copy order by a) to stdout") as cp:
        blocks = [bytes(block) for block in cp]

    # 二进制 COPY
    with cur.copy("copy items_copy (a, b) from stdin (format binary)") as cp:
        cp.set_types(["int4", "text"])
        cp.write_row((10, "bin"))
        cp.write_row((11, None))
    with cur.copy("copy items_copy (a, b) to stdout (format binary)") as cp:
        cp.set_types(["int4", "text"])
        print(list(cp.rows()))
```

- `cur.copy(statement, params=None, *, writer=None)` 是上下文管理器；进入时执行 `COPY ... FROM STDIN` 或 `COPY ... TO STDOUT`。
- `Copy` 方法：
  - `write(buffer)`：写入原始块（按当前 formatter 处理）；
  - `write_row(row)`：写入一行（文本转义 `\t`/`\N`/反斜杠，或二进制格式）；
  - `read()`：读取原始数据块（`memoryview`）；`for block in cp:` 迭代原始块；
  - `read_row()`：解析并返回一行；`rows()` 迭代解析后的行；
  - `set_types(types)`：设置列类型（OID 整数或 PostgreSQL 类型名，如 `23` / `"int4"`、`25` / `"text"`）；
  - `finish(exc)`：结束 COPY；上下文退出自动调用。
- `COPY ... FROM STDIN` 需要在事务中使用；`COPY TO STDOUT` 在结果读取完毕后 `cursor.rowcount` 更新为行数。
- `COPY` 文本/二进制格式均由纯脚本 formatter 实现（未接 C 加速 `format_row_*`/`parse_row_*`）；`FileWriter(file)` 可作为 `writer=` 把 COPY TO 数据写到文件对象；`QueuedLibpqWriter` / `AsyncQueuedLibpqWriter` 退化为 `LibpqWriter` / `AsyncLibpqWriter` 别名（无线程队列）。
- 异步 COPY：

```python
async with aconn.transaction():
    acur = aconn.cursor()
    await acur.execute("create temp table items_copy (a int, b text)")
    async with acur.copy("copy items_copy (a, b) from stdin") as cp:
        await cp.write_row((1, "x"))
        await cp.write_row((2, None))
    async with acur.copy("copy (select a, b from items_copy) to stdout") as cp:
        cp.set_types(["int4", "text"])
        got = []
        async for row in cp.rows():
            got.append(row)
```

### 8.4 ClientCursor 与 RawCursor

```python
# 客户端绑定：在客户端把参数转义后合并进 SQL
cc = psycopg.ClientCursor(conn)
cc.execute("select %s::int4 as a, %s::text as b", (5, "it's"))
print(cc.fetchone())                       # (5, "it's")
print(cc.mogrify("select %s, %s", (6, "x'y")))
# select 6, 'x''y'

# 原始查询：SQL 原样发送，使用 PostgreSQL $n 占位符
rc = psycopg.RawCursor(conn)
rc.execute("select $1::int4 as a", (7,))
print(rc.fetchone())                       # (7,)

with conn.transaction():
    with psycopg.RawServerCursor(conn, "raw_sc") as rsc:
        rsc.execute("select 9 as v")
        print(rsc.fetchone())              # (9,)
```

- `ClientCursor` 在客户端完成 `%s`/`%(name)s` 参数插值，适合需要查看绑定后 SQL（`mogrify()`）或使用不支持服务端绑定的场景；不支持二进制结果（`binary=True` 抛 `NotSupportedError`）。
- `RawCursor`/`RawServerCursor` 不做占位符改写，SQL 中的 `$1`/`$2` 原样传给 PostgreSQL，参数仍通过扩展协议绑定。
- 异步版本：`AsyncClientCursor`、`AsyncRawCursor`、`AsyncRawServerCursor`，方法需 `await`；`mogrify()` 为同步方法。

---

## 9. 异步编程架构与用法

### 9.1 实现架构

- libpq 的非阻塞调用封装为同步生成器：需要等待时 `yield Wait.R / Wait.W / Wait.RW`（或连接阶段的 `(fileno, wait_state)` 二元组）；等待方处理后就绪事件，再用 `gen.send(ready)` 送回 `Ready` 掩码或 `0`（间隔/超时到期）。
- 同步等待 `waiting.wait` 使用 `select.select` 按当前 `Wait` 掩码等待 fd，每轮重算读/写集，间隔到期向生成器发送 `0`，超时抛 `errors._WaitTimeout`；`OSError` 归一为 `OperationalError("connection socket closed")`；`Connection.wait(gen, interval=_WAIT_INTERVAL, timeout=None)` 传入 `pgconn.socket`，`wait_conn` 捕获 `KeyboardInterrupt`/`SystemExit` 时若连接 `ACTIVE` 尝试取消查询并消费结果。
- 异步等待 `waiting.wait_async` 使用 `asyncio.get_running_loop()`：
  - `loop.add_reader(fileno, wakeup, READY_R)` / `loop.add_writer(...)` 登记就绪回调；
  - `loop.call_later(t, timedout)` 做间隔/超时定时器；
  - `await loop.create_future()` 挂起，`finally` 中移除 reader/writer 并取消定时器。
- 写就绪快路径：状态含 `WAIT_W` 时先用零超时 `select` 探测，可写则直接 `gen.send(READY_W)`，避免 pipeline/COPY 每轮命令都走事件循环往返；忙等待超过 `MAX_BUSY_TIME=0.005` 后用 running-loop 未来让出一次（`_yield_loop`，**不调用 `asyncio.sleep(0)`**）。
- 每个异步连接持有 `ALock`（异步锁）串行化同一连接上的操作（基于 `get_running_loop()` + 等待 future，取消时处理所有权交接）；同步连接在本仓单线程协作模型下的 `Lock` 为空实现。
- 异步上下文管理器/异步迭代器用显式 `__aenter__/__aexit__/__aiter__/__anext__` 类实现（`AsyncConnection.transaction()`、`pipeline()`、`notifies()`、`AsyncCursor.results()`、`stream()`、`copy()`），避免异步生成器提前退出的清理不确定性。
- 本仓生成器耗尽时 `gen.send()` 直接返回 return 值而不抛 `StopIteration`；驱动等待层按返回值判定完成并先返回结果再检查超时。
- 异步 DNS（`conninfo_attempts_async`）使用同步 `socket.getaddrinfo`（本仓 asyncio 无 `loop.getaddrinfo`）；异步 `cancel_safe` 在 libpq < 17 时直接调用同步 `cancel()`（无 `asyncio.to_thread`）。

### 9.2 异步连接与游标

```python
import asyncio
import psycopg
from psycopg import rows


async def main():
    conn = await psycopg.AsyncConnection.connect(
        "postgresql://app:secret@127.0.0.1:5432/testdb",
        autocommit=False,
    )
    try:
        cur = conn.cursor()
        r = await cur.execute("select %s::int4 as a, %s::text as b", (42, "hi"))
        print(r is cur, await cur.fetchone())   # True (42, 'hi')

        await cur.execute("select g from generate_series(1, 3) as g")
        got = []
        async for row in cur:
            got.append(row)
        print(got)

        async with conn.cursor(row_factory=rows.dict_row) as dc:
            await dc.execute("select %s::int4 as a", (5,))
            print(await dc.fetchone())          # {'a': 5}

        async with conn.transaction():
            await conn.execute("insert into items (name, qty) values (%s, %s)", ("a", 1))
            # 正常退出自动提交；异常退出自动回滚
    finally:
        await conn.close()


asyncio.run(main())
```

异步方法对应关系：

| 同步 | 异步 |
|---|---|
| `psycopg.connect(...)` | `await psycopg.AsyncConnection.connect(...)` |
| `with conn:` | `async with conn:`（正常退出提交、异常退出回滚、关闭） |
| `conn.execute(...)` | `await conn.execute(...)` |
| `conn.cursor()` | `conn.cursor()`（返回 `AsyncCursor`） |
| `cur.execute(...)` | `await cur.execute(...)` |
| `cur.executemany(...)` | `await cur.executemany(...)` |
| `cur.fetchone/fetchmany/fetchall()` | `await cur.fetchone/fetchmany/fetchall()` |
| `for row in cur:` | `async for row in cur:` |
| `with cur:` | `async with cur:` |
| `with conn.transaction():` | `async with conn.transaction():` |
| `with conn.pipeline() as p:` + `p.sync()` | `async with conn.pipeline() as p:` + `await p.sync()` |
| `with cur.copy(...) as cp:` | `async with cur.copy(...) as cp:` |
| `cp.write_row(...)` / `for row in cp.rows()` | `await cp.write_row(...)` / `async for row in cp.rows()` |
| `for n in conn.notifies(...)` | `async for n in conn.notifies(...)` |
| `conn.commit()` / `rollback()` / `close()` | `await conn.commit()` / `rollback()` / `close()` |
| `conn.autocommit = True` | `await conn.set_autocommit(True)`（属性只读） |
| `cur.stream(...)` | `async for row in cur.stream(...)`（`size` 仅支持 1） |

### 9.3 异步并发与连接使用原则

```python
async def main():
    c1 = await psycopg.AsyncConnection.connect(URI, autocommit=True)
    c2 = await psycopg.AsyncConnection.connect(URI, autocommit=True)

    async def q(conn, value):
        cur = conn.cursor()
        await cur.execute("select %s::int4 as v", (value,))
        return (await cur.fetchone())[0]

    print(await asyncio.gather(q(c1, 1), q(c2, 2), q(c1, 3), q(c2, 4)))
    await c1.close()
    await c2.close()
```

- 同一异步连接上的操作由 `ALock` 串行化；并发任务可以共享一个连接（排队执行），但多个连接并行才能获得真正的数据库并发。
- 异步连接属性赋值只读：`conn.autocommit = True` 抛 `AttributeError`，应使用 `await conn.set_autocommit(True)`；`isolation_level`/`read_only`/`deferrable` 同理。
- `AsyncCursor.stream()` 是执行后逐行返回的异步迭代器，当前 `size` 仅支持 `1`（`size > 1` 抛 `NotSupportedError`）；同步 `Cursor.stream()` 支持 `size=1` 单行模式和 `size>1` 分块模式。
- `AsyncConnection` 的 `transaction()`/`pipeline()`/`notifies()` 返回显式异步上下文/迭代器对象；不要用 `async with` 包 `conn.cursor()` 以外的同步上下文管理器。
- `AsyncConnection.notifies(timeout=..., stop_after=...)` 返回异步迭代器，用法：

```python
async for n in listener.notifies(timeout=5, stop_after=1):
    print(n.channel, n.payload, n.pid)
```

---

## 10. 运行库、构建与验证

### 10.1 运行库与加载

- 原生插件：`build/Lib/_psycopg.pil`（C++ 编译，ABI v12）。
- 运行库：动态加载 libpq（Windows `libpq.dll`，macOS `libpq.dylib`/`libpq.5.dylib`，POSIX `libpq.so.5`/`libpq.so`）；**不链接 libpq 导入库**。
- Windows 部署需要 `libpq.dll` 及其依赖 `libintl-8.dll`、`libiconv-2.dll`（由构建脚本从 `tools/postgresql-win/<arch>/` 复制到 `build/Lib/`）；libpq 的 OpenSSL 依赖复用 `_ssl` 步骤复制的 `tools/openssl-win-3.5` 同名 DLL。`tools/postgresql-win/` 目录不入库。
- 缺库行为：`import psycopg` 仍成功；`connect()`/转义等操作抛 `OperationalError`（消息含 `_psycopg.load_error()` 的库路径）。`_psycopg.available() == 0`、`_psycopg.libversion() == 0`、`pq.version() == 0`。
- `embed` 构建把 `psycopg` shim 与 `db/drivers/psycopg` 脚本内嵌进二进制（`tools/embed_stdlib.py` 的 `LAZY` 已登记 `"psycopg"`，包内文件随 `db` 包自动内嵌）；移走 `build/Lib` 后 `import psycopg`、`import psycopg.sql`、`from psycopg.types.json import Jsonb` 仍成功；`libpq` 仍保持外置。
- `_psycopg` 导出模块函数 `available/libversion/load_error/connect/connect_start/ping/conninfo_get_defaults/conninfo_parse/escape_*/unescape_bytea` 与插件类型 `PGconn`/`PGresult`/`PGcancel`/`PGcancelConn`；`psycopg.pq` 在其上补齐脚本包装。

### 10.2 构建与维护

- 修改 `src/ext/psycopg/` 或 ABI 头后重建插件：

```bash
PIL=_psycopg ./build.sh release
```

- 修改 SQLSTATE 码表后重新生成 `_errors_gen.pyl`：

```bash
python tools/gen_psycopg_tables.py
```

- 新增 `psycopg` 子模块时，需要同步：
  1. `stdlib/psycopg.pyl` 的导入/别名列表；
  2. `tests/suite/603_psycopg_offline.pyl` 的子模块清单与离线断言；
  3. 如有公开导出，更新 `psycopg.__all__`（当前 53 项）。
- ABI 升级时旧 `.pil` 会在加载期被拒绝；ABI v12 起必须用 `PIL=all` 重建全部 `.pil` 与插件。

### 10.3 验证状态与命令

- 离线用例：
  - `tests/suite/603_psycopg_offline.pyl`：脚本层全量（导入与别名身份、`__all__` 53 项、枚举/errors/sql/rows/Column、文本/二进制适配往返、查询占位符转换、Xid/typemod/编码/conninfo/PrepareManager、假连接同步/异步连接/游标/事务、range/multirange/composite/enum/hstore、ClientCursor.mogrify、COPY 文本/二进制行格式）。
  - `tests/suite/604_psycopg_pq.pyl`：原生 pq 层（需 `libpq` 运行库，测试连接错误/转义/取消/结果清理/非阻塞等）。
- 离线运行（Windows cmd）：

```bat
build\pylua.exe tests\suite\603_psycopg_offline.pyl
build\pylua.exe tests\suite\604_psycopg_pq.pyl
```

- 联机用例 `tests/db/605_psycopg_basic.pyl`、`606_psycopg_types.pyl`、`607_psycopg_tx_errors.pyl`、`608_psycopg_cursors_copy.pyl`、`609_psycopg_async.pyl` 已入库，使用 `tests/db/psycopg_compliance.py` 解析环境变量 `PYLUA_TEST_POSTGRES`（URI 形式 `postgresql://user:password@host:port/dbname`），只建 `TEMP` 表。**尚未在真实 PostgreSQL 服务器上执行并录制 `.out` 基线**；需要真实服务器时：

```bat
set "PYLUA_TEST_POSTGRES=postgresql://user:password@127.0.0.1:5432/testdb"
build\pylua.exe --test-suite tests\db
```

- 本机无服务器时，可用离线用例与 `pq.version()` / `_psycopg.available()` 检查运行库部署。
- 历史构建验证（2026-12-23）：`./build.sh release`、suite 694/0/21、`build/tests.exe` 36460/0/26、`./build.sh check` PASS、`EXT GATE OK`；`release embed` 与缺 `libpq.dll` 验证见 §10.1。

### 10.4 原生层与脚本包装实现

- **原生插件文件**：`src/ext/psycopg/{psycopg_core,psycopg_conn,psycopg_result,psycopg_cancel}.cpp` + `psycopg_internal.h`/`libpq_abi.h`，按 ABI v12 以 `-std=c++20 -fexceptions -fno-rtti` 编译，`PIL=_psycopg` 可单独重建；不链接 libpq 导入库，按候选名动态加载。`PGnotice` 是内部诊断快照对象；`PGconn`/`PGresult`/`PGcancel`/`PGcancelConn` 为公开插件类型（契约对齐上游 `pq/abc.py`）。
- **`pq/__init__.pyl` 脚本包装补充**：在插件类型上挂 `PGconn.connect`/`connect_start`/`ping` classmethod、`PGconn.info` 属性（经原生 `info_raw` 别名取 `ConninfoOption` 列表）、`get_copy_data`（返回 `memoryview`，经 `get_copy_data_raw` 调原生实现）、`notifies`（返回 `PGnotify` 命名元组）、`get_error_message` 清洗；`PGresult`/`PGcancelConn.get_error_message` 同理。
- **异常分发**：`psycopg_core.cpp` 的 `raise_named` 优先通过 `new_exception` 实例化 `db.drivers.psycopg.errors.<类名>` 再 `raise_value`（该模块已加载时）；未加载（裸用 `_psycopg`）或创建失败时回落 `db.dbapi.<类名>`，因此 `except psycopg.errors.X` 与 `except db.dbapi.X` 均可接住。
- **所有权与回调纪律**：原生对象由 `PgConnPtr`/`PgResPtr`/`PgCancelPtr`/`PgCancelConnPtr`/`PgMemPtr`/`MallocPtr`/`PgNoticeOwner` 等 RAII 包装持有；裸指针只出现在 C ABI 参数、libpq 出参与插件对象 `self` 视图，不新增拥有型裸指针。通知/警告回调在 libpq 调用返回后由 VM 投递，回调期只做快照拷贝（不触 VM）。
- **脚本内部组织**：`BaseConnection` 负责 `conninfo_to_dict`/`make_conninfo`/`timeout_from_conninfo`、多 host 尝试（`conninfo_attempts`/`conninfo_attempts_async`）、事务状态机与 `PrepareManager`（`prepare_threshold`/`prepared_max`/自动 DEALLOCATE）；`ClientCursor`/`RawCursor` 分别经 `PostgresClientQuery`/`PostgresRawQuery`；COPY 文本/二进制由 `TextFormatter`/`BinaryFormatter` 处理；`register_default_types` 建 `TypesRegistry`（含内置 range/multirange 二级键），`register_default_adapters` 注册默认适配器，`types.array.register_all_arrays` 注册数组适配；`dbapi20` 提供 `Binary`/`Date`/`Time`/`Timestamp`/`*FromTicks` 与 `register_dbapi20_adapters`；`_errors_gen.pyl` 由 `tools/gen_psycopg_tables.py` 从上游 `errors.py` 生成 254 个 SQLSTATE 类与 `_sqlcodes` 码/名表。
- **构建/分发备注**：Windows 需将 `tools/postgresql-win/<arch>/` 的 `libpq.dll`、`libintl-8.dll`、`libiconv-2.dll` 复制到 `build/Lib/`；libpq 的 OpenSSL 依赖复用 `_ssl` 步骤复制的 `tools/openssl-win-3.5` 同名 DLL；`embed` 构建把 `psycopg` shim 与 `db/drivers/psycopg` 内嵌，移走 `build/Lib` 后脚本导入仍成功，`libpq` 保持外置。

---

## 11. 限制与已知偏差

1. **`__module__` 与 `pq.__impl__`**：类定义在 `db.drivers.psycopg.*`（顶层 `psycopg` 是 shim）；`pq.__impl__ == "pil"`（上游为 `c`/`binary`/`python`）。
2. **缺 libpq**：`import psycopg` 成功，`connect()`/转义等操作才抛 `OperationalError`；`_psycopg.load_error()` 给出加载失败路径；`_psycopg.available() == 0`、`libversion() == 0`。上游在 import 期抛 `ImportError`。
3. **无 `zoneinfo`**：`timestamptz` 文本按字面偏移解码、二进制按 UTC；`ConnectionInfo.timezone` 返回 UTC；`types.datetime` 的时区解析不依赖 `zoneinfo`。
4. **异步 DNS**：`_conninfo_attempts_async` 使用同步 `socket.getaddrinfo`（本仓 asyncio 无 `loop.getaddrinfo`）。
5. **异步 `stream`**：`AsyncCursor.stream()` 为执行后逐行返回的迭代器，且 `size > 1` 抛 `NotSupportedError`（未用单行/分块协议）；同步 `Cursor.stream()` 走 `set_single_row_mode` / `set_chunked_rows_mode`，分块模式依赖 libpq 版本（`capabilities.has_stream_chunked()`，libpq >= 17）。
6. **COPY 写手**：`QueuedLibpqWriter` / `AsyncQueuedLibpqWriter` 是 `LibpqWriter` / `AsyncLibpqWriter` 的别名（无线程队列）；`Copy` 行格式为纯脚本转义，未接 C 加速 `format_row_*`/`parse_row_*`。
7. **`cancel_safe` 旧 libpq 回落**：libpq < 17 没有安全取消接口，驱动直接调用同步 `cancel()`（本仓无 `asyncio.to_thread`）。
8. **t-string**：不支持；`_tstrings` 为抛 `NotSupportedError` 的占位。
9. **不移植项**：`psycopg_pool`、`crdb`、`types/numpy`、`types/shapely`、SRV（`_dns`）、`pq._debug`、`pq_ctypes`、`trace`。
10. **扩展类型前提**：`hstore` 需服务端安装扩展；`enum`/`composite` 需先建对应类型并用 `TypeInfo.fetch` 取元数据后 `register_*`；自定义 range/multirange 同理。
11. **异步连接属性只读**：`AsyncConnection.autocommit` / `isolation_level` / `read_only` / `deferrable` 赋值抛 `AttributeError`，需 `await set_*()`；`AsyncConnection` 的 `transaction()`/`pipeline()`/`notifies()` 返回显式异步对象（不支持同步 `with`/`for`）。
12. **本仓语言/引擎差异**：`int(bytes)`/`float(bytes)` 不支持、`bytes` 无 `%` 格式化、`enum` 类内 `classmethod` 会被当成枚举成员、正则不支持行内 `(?ix)`；驱动脚本层已按本仓方言改写（数值二进制加载用 context 乘法 + 系数移位模拟 `Decimal.scaleb/shift`，结果 repr 对齐 CPython 3.15；`Column` 显式补齐 `Sequence` 方法）。
13. **枚举哈希**：`pq.*` 与 `psycopg._enums` 的 `IntEnum` 成员与 `int` 相等可比，但本仓 `IntEnum` 的 `hash` 与 `int` 不同；不要把枚举成员当字典键去索引 int 键（用 `int(member)` 或比较）。
14. **单 VM / 线程**：`threadsafety = 2` 为 DB-API 声明；本仓单 VM 协作模型下同步 `Lock` 为空实现，连接对象不应跨 VM/线程并发共享；异步连接用 `ALock` 串行化同连接操作。长查询/大结果读取在同步模式下阻塞当前 VM。
15. **联机基线未录制**：`tests/db/605–609` 已写好但尚未在真实 PostgreSQL 服务器执行；当前验证以离线 603/604 与构建门禁为准。
16. **无 pickle**：`types` 的 `__getstate__`/`__setstate__` 仅用于对象状态，不涉及 pickle 协议；`types` 不提供 numpy/shapely 适配。

---

## 12. 参考与相关文档

- 架构、原生层/脚本包装与实现维护：本文 §10.4、§10.2
- [已知问题.md](../已知问题.md) §3.3（差异与验证状态）
- [MariaDB数据库驱动使用说明及示例.md](MariaDB数据库驱动使用说明及示例.md)（另一套驱动，便于对比同步/异步风格）
- [DB-API设计.md](../DB-API设计.md)（公共 DB-API 约定）
- [asyncio使用说明与示例.md](asyncio使用说明与示例.md)（本仓 asyncio 事件循环与协程语义）
- 源码：`stdlib/psycopg.pyl`、`stdlib/db/drivers/psycopg/`、`src/ext/psycopg/`
- 用例：`tests/suite/603_psycopg_offline.pyl`、`604_psycopg_pq.pyl`、`tests/db/605–609_psycopg_*.pyl`、`tests/db/psycopg_compliance.py`

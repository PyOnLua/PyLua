# MariaDB 驱动设计（MariaDB Connector/Python 接口兼容）

> 状态：**原生层与脚本层已实施（2026-12-04）；离线用例 596 通过；连服务器的联调用例（`tests/db/`）已写好，待测试库连接参数后执行并录制基线。**
> 落地产物：`src/ext/mariadb/`（5 个 C 文件 → `build/Lib/_mariadb.pil`）、
> `stdlib/db/drivers/mariadb/`（脚本层）、顶层 shim `stdlib/mariadb.pyl`。
> 对齐基线：**MariaDB Connector/Python 1.1.16（GA）同步接口 + 2.0 新增项**（URI 连接串、
> `asyncConnect`/`AsyncConnection`/`AsyncCursor`、`create_pool`/`create_async_pool`）；
> 底层为 **MariaDB Connector/C 3.4.11**（`libmariadb`，运行期动态加载）。
> 口径：**主要接口兼容**——模块/类/方法/属性的名称与调用形状、返回值结构、异常类型一致；
> 错误文案不逐字对齐，行为差异见[已知问题](已知问题.md) §3.3。

---

## 1. 背景与目标

上层应用要用 MariaDB/MySQL，并把 CPython 代码原样移植到 PyOnLua。CPython 标准库没有
`mariadb` 模块，兼容目标是 PyPI 包 `mariadb`（MariaDB 官方 Connector/Python）的 API。

做法沿用 [DB-API 设计](DB-API设计.md) 的分层：原生插件只提供“句柄 + 原语”，运行期动态
加载客户端库；接口形状放在 `.pyl` 脚本层。这与上游连接器自身的架构一致（C 扩展包装
Connector/C）：协议、认证、TLS、类型编解码全部交给 `libmariadb`。不改内核 C++，不需要
升级 ABI。

交付边界：

- **做**：1.1 同步接口全量（`connect`/`Connection`/`Cursor`/`ConnectionPool`/常量/`dbapi20`/
  `fieldinfo`）+ 2.0 新增项；
- **不做**：MariaDB 批量协议（`executemany` 用预编译语句循环）、`status_callback`、真正的
  异步 I/O、对端证书解析；
- **不继承 `ConnectionBase`/`CursorBase`**：公共基类的 `execute()` 返回 self、`__exit__`
  正常时提交，而 mariadb 是 `execute()` 返回 None、`with connect()` 退出即关闭。硬套会带来
  错误的默认行为，所以 mariadb 自带类，只复用 `db.dbapi` 的异常身份。

---

## 2. 分层与文件布局

```text
业务代码
  │  import mariadb（顶层 shim，兼容 PyPI 包名）
  ▼
stdlib/mariadb.pyl                        from db.drivers.mariadb import *
  ▼
stdlib/db/drivers/mariadb/                脚本层（文件划分对应上游 mariadb/ 包）
  __init__.pyl        connect / asyncConnect / create_pool / create_async_pool、URI、版本
  _base.pyl           异常别名（= db.dbapi）、PoolError、版本标识、空锁
  _sql.pyl            语句解析（占位符/注释/字面量）、参数归一、字面量替换、URI 解析
  connections.pyl     Connection、AsyncConnection、xid、XA(TPC)
  cursors.pyl         Cursor、AsyncCursor
  connectionpool.pyl  1.1 ConnectionPool；2.0 PoolConfig / SyncConnectionPool / AsyncConnectionPool
  constants/          CLIENT CAPABILITY CURSOR FIELD_TYPE FIELD_FLAG INDICATOR STATUS ERR
                      EXT_FIELD_TYPE INFO TPC_STATE（同名同值）
  dbapi20.pyl         DbApiType 与 PEP 249 类型对象/构造器
  field.pyl           field_types / field_flags / fieldinfo
  ▼
_mariadb.pil                              外置原生低层（不 embed）
  mariadb_abi.h       手写的最小 Connector/C 3.4 ABI（不含 mysql.h，构建期不需要 SDK）
  mariadb_core.c      动态库加载、模块函数、connect()、错误映射、待决结果清理
  mariadb_conn.c      连接对象（方法 + 只读属性）
  mariadb_result.c    文本协议结果对象
  mariadb_stmt.c      二进制协议预编译语句对象
  mariadb_conv.c      取值转换、description/metadata、行组装
  ▼
libmariadb（Windows: .pil 同目录 libmariadb.dll；macOS: libmariadb.3.dylib；POSIX: libmariadb.so.3）
```

运行库分发：Windows 开发/测试期把 `tools/mariadb-win/<arch>/`（gitignore）下的
`libmariadb.dll` 与 `plugin/`（认证插件）复制进 `build/Lib/`；缺库时 `import mariadb` 仍成功，
`connect()` 抛 `InterfaceError`。

---

## 3. 原生层 `_mariadb.pil`

### 3.1 ABI 声明与核对

`mariadb_abi.h` 按官方公共头手写用到的结构体（`MYSQL_BIND`/`MYSQL_FIELD`/`MYSQL_TIME`）、
枚举与函数指针表 `MariadbApi`，与 `sqlite_core.c` “不含 sqlite3.h”同法。两份开发机校验
程序（不进构建；更换 Connector/C 大版本后重跑）：

- `tests/ext/mariadb_abi_check.c`：同时包含手写头与官方 `mysql.h`，对结构体 `sizeof`/`offsetof`
  与关键常量做静态断言；
- `tests/ext/mariadb_abi_proto.c`：函数表逐项与官方函数取地址比对类型
  （`__builtin_types_compatible_p`）。它抓到过一个真错误：`mysql_more_results` /
  `mysql_stmt_more_results` 返回 `my_bool`，按 `int` 声明会读到高位垃圾。

### 3.2 模块函数

| 函数 | 说明 |
|---|---|
| `available()` / `libversion()` / `load_error()` | 同 `_sqlite3` |
| `connect(opts)` | `opts` 为脚本层归一后的 `[名称, 值]` 列表；未知名称抛 `ProgrammingError` |
| `set_types(date, datetime, timedelta, Decimal)` | 登记四个构造类，取值时经 `pcall` 构造脚本对象 |

### 3.3 三类插件对象

- **连接** `_mariadb.connection`：`close/ping/reconnect/reset/change_user/kill/dump_debug_info/
  escape_string/query(sql, buffered)/prepare(sql, cursor)/commit/rollback/select_db/
  set_character_set/set_autocommit/set_auto_reconnect`；只读属性 `closed/affected_rows/
  insert_id/warning_count/field_count/server_status/errno/error/sqlstate/info/more_results/
  thread_id/fileno/server_version(_info)/server_info/server_name/server_mariadb/
  client_capabilities/server_capabilities/extended_server_capabilities/ssl_cipher/
  tls_version/user/schema/host/unix_socket/port/character_set/collation/autocommit/auto_reconnect`。
- **结果** `_mariadb.result`（文本协议）：`fetch_row(rowtype, named_cls)/fetch_rows(n, ...)/
  field_count/affected_rows/insert_id/warning_count/server_status/info/description/metadata/
  more_results/next_result/close`。
- **语句** `_mariadb.stmt`（二进制协议）：`execute(params)` 及与结果对象同名的取值/状态方法，
  另有 `param_count/errno/sqlstate/error/cursor`。

行形状码：元组 0 / 字典 1 / 命名元组 2（命名元组类由脚本层创建后传入，原生层 `pcall` 构造）。

### 3.4 生命周期与 GC 规则

- 连接、结果、语句各持连接引用计数；`free` 钩子只释放 C 资源、不触碰 VM。
- 同连接发新命令前先清待决结果：非缓冲文本结果读尽；语句结果逐个 `stmt_free_result`。
  库的状态机要求如此，否则新命令一律 `CR_COMMANDS_OUT_OF_SYNC`。
- `close`/`reset`/`change_user`/重连会让全部预编译语句失效（`ma_invalidate_stmts`），
  原生层同步把关联语句标为失效。
- C 局部里的脚本值（API 返回的 str/tuple）在分配点之间必须 `pin`；`gc_unpin` 只在栈顶
  时弹出，故 **unpin 必须与 pin 相反的顺序**（LIFO）。
- 会触发脚本异常的路径都走 `pcall_native` 守护（`madb_guard`）：先释放 C 资源再抛。

### 3.5 错误映射（`exc_class_for`，上游码表）

| 错误码 | 异常类 |
|---|---|
| `CR_SERVER_LOST`/`CR_SERVER_GONE_ERROR`/`CR_SERVER_HANDSHAKE_ERR`/`CR_IPSOCK_ERROR`/`CR_COMMANDS_OUT_OF_SYNC` | `InterfaceError` |
| 1406 1441 1230 1171 1264 1265 | `DataError` |
| 1065 1179 1007 1110 1111 1082 1741 1146 1449 1064 1149 1113 1112 1102 1103 1049 1054 | `ProgrammingError` |
| 1215 1062 1169 1364 1216 1452 1217 1451 1400 1401 1048 1690 4025 1826 | `IntegrityError` |
| 其余 ≥ 1000（含 2000 段的客户端错误，如连接失败 2002/2003） | `OperationalError` |
| < 1000（实际码表里没有这样的值） | `InternalError` |

异常实例带 `errno` / `sqlstate` / `msg`，`args = (errno, msg)`，类取自 `db.dbapi`。

### 3.6 取值与参数映射

取值：整数类 → int（按字段 UNSIGNED 标志）；`FLOAT/DOUBLE` → float；`NEWDECIMAL` → `Decimal`；
`DATE` → `date`、`DATETIME/TIMESTAMP` → `datetime`、`TIME` → `timedelta`（零值日期/越界 → None）；
字符集 63（binary）的列 → bytes，其余 → str。二进制协议用 `MADB_BIND_DUMMY` 只记录
NULL/长度，再按需 `mysql_stmt_fetch_column` 重取该列，避免为每列预估缓冲。

参数（脚本层归一后）：`None` → NULL；bool/int → LONGLONG（溢出时 OverflowError）；float →
DOUBLE；str → STRING；bytes → BLOB；`("date",y,m,d)` / `("datetime",…)` / `("time",…)` 标签元组
→ 日期时间；其余 TypeError。

`description` 每列 11 项（上游公式）：`(名, 类型码, 显示宽度, 内部长度, 精度, 小数位, 可空,
标志, 表, 原始列名, 原始表名)`；`metadata` 为 13 个键 → 各列元组的字典。

---

## 4. 脚本层

### 4.1 `connect()` 与连接参数

- 关键字与别名同上游：`user/username`、`password/passwd`、`database/db`；`dsn` →
  `ProgrammingError`；未知关键字 → `TypeError`；`port` 等 `_INT_KEYWORDS` 必须是 int；
  `ssl` 传字典时映射到 `ssl_*` 并置 `ssl=True`。
- `autocommit`（缺省 False）在连接建立后核对；`reconnect` → `auto_reconnect`。
- 2.0 新增参数收下并映射：`use_ssl` → `ssl`，`socket_timeout`/`query_timeout` → 读写超时，
  连接级 `binary/named_tuple/dictionary/native_object` 作为游标缺省。
- 位置实参按上游 `dsn_keys` 顺序对应关键字（首项是 `dsn`，所以上游的位置实参实际不可用）。
- URI：首个位置实参为 `mariadb://[user[:password]@][host][:port][/database][?a=b&c=d]`
  时解析成关键字，关键字优先；`urllib.parse` 按需导入。
- 带 `pool_name` 时复用（不存在则创建）1.1 连接池。

### 4.2 `Cursor` 的执行路径（与上游一致）

1. 解析语句（`_sql.parse_statement`，上游 `mariadb_parser.c` 的移植）：识别 `' " \`` 字面量与
   `/* */`（含 `/*!NNNNN`、`/*M!NNNNN` 版本注释）、`#`、`-- ` 注释；登记 `?`、`%s`/`%d`、
   `%(name)s`（后两种改写为 `?`），风格不能混用。**字面量与注释原样保留**。
2. 协议缺省按命令类型：`INSERT/UPDATE/REPLACE/DELETE/DO/CALL` 走二进制（预编译语句），
   其余走文本；参数含 bytes/bytearray/date（含 datetime）或 `binary=True` 强制二进制；
   无参数时走文本（`CALL` 与 `cursor_type=READ_ONLY` 除外）。
3. 文本协议：按 `?` 的位置替换字面量（None → NULL、Number → `str()`、bytes → latin1 解码后
   转义、timedelta → `[-]H:MM:SS[.ffffff]`、其余 → 转义后的 `str()` 加引号）。
4. 二进制协议：参数归一后交给 `prepared` 语句；`prepared=True` 的游标首次之后忽略语句文本，
   复用同一预编译语句。`executemany` 在非预编译游标上也只向服务器预编译一次。

缓冲游标（缺省）把行一次取进列表，`rownumber`/`scroll` 建立在列表上；非缓冲游标逐行向原生
结果对象取。行形状：元组（缺省）、`dictionary=True` → dict、`named_tuple=True` →
`mariadb.Row`（非法/下划线开头/关键字/重名的列名改记 `column_<列号>`）。

INDICATOR 的脚本层模拟：`NULL` → NULL；`DEFAULT` → 该行改走文本协议写 `DEFAULT`；
`IGNORE` → 沿用上一行同位置的值；`IGNORE_ROW` → 跳过该行（后两者仅 `executemany`）。

### 4.3 连接池

- **1.1 `ConnectionPool(pool_name=, pool_size=5, pool_reset_connection=True,
  pool_validation_interval=500, **连接参数)`**：建池时连满 `pool_size`，登记进
  `mariadb._CONNECTION_POOLS`；连接 `close()` 即归还，空闲超过校验间隔的取用前先 ping，
  失效则换新。
- **2.0 `create_pool(min_size, max_size, max_idle_time, max_lifetime, validation_interval,
  acquire_timeout, enable_health_check, reset_connection, ping_threshold, **连接参数)`**：
  池参数与连接参数分离，连接按需建立；`with pool.get_connection() as conn:` 或
  `acquire()`/`release()`；归还时连接仍归池所有。上游 2.0 的池在外部包 `mariadb_pool`，
  这里按其公开用法实现同等接口。
- 本 VM 单线程：池不跨线程共享，锁为空实现；池满时 `acquire()` 直接抛 `PoolError`
  （没有可让出的等待者，`acquire_timeout` 只作为配置保存）。

### 4.4 异步门面（2.0）

`AsyncConnection`/`AsyncCursor` 的协程方法与上游同名同形，内部直接走同步实现——
`await`/`async with`/`async for` 的形状一致，但 **I/O 期间不释放事件循环**。
`create_async_pool()` 是 2.0 池的可等待门面。真正的非阻塞卸载留作后续立项。

---

## 5. 1.1 与 2.0 的取舍

| 项 | 取舍 |
|---|---|
| 游标参数 | 保留 1.1 的 `cursor_type/prepared/binary/buffered/dictionary/named_tuple`（2.0 移除了 `cursor_type/prepared`） |
| `reconnect`/`auto_reconnect` | 保留 1.1 的连接参数与属性（2.0 移除） |
| `Cursor.next()`、`statement` | 保留（2.0 移除） |
| 类名 | `Connection`=`SyncConnection`、`Cursor`=`SyncCursor`（2.0 名字同时可用） |
| TLS 缺省 | 保留 1.1 行为（不强制校验证书） |
| 版本标识 | `__version__`/`__version_info__` 报告对齐的 API 版本 1.1.16；`mariadbapi_version`/`client_version_info`/`client_version` 是运行期实际加载的 Connector/C 版本；`__impl__ == 'pyonlua'` 标明实现来源 |

---

## 6. 验证

| 层 | 手段 |
|---|---|
| ABI | `tests/ext/mariadb_abi_check.c`、`mariadb_abi_proto.c`（GCC，开发机） |
| 离线 | `tests/suite/596_mariadb_offline`：导入与接口清单（8 个类逐名 `hasattr`）、常量、`DbApiType`、URI、非法连接参数在联网前报错；用假连接覆盖游标层的参数校验、文本替换、协议选择、缓冲/非缓冲取行、命名元组/字典行、`scroll`、`executemany` 与指示符、两种连接池与异步门面。有 libmariadb 与否结论相同 |
| 联机 | `tests/db/597–601`（需环境变量 `PYLUA_TEST_MARIADB`，URI 形式；显式运行 `pylua --test-suite tests/db`）：CRUD 与 fetch*、各列类型往返与参数绑定、事务与错误映射、游标变体与连接池、URI 与异步 |
| 缺库 | 移走 `build/Lib/libmariadb.dll`：`import mariadb` 成功，`connect()` 抛 `InterfaceError` |

构建：`./build.sh release` 产出 `Lib/_mariadb.pil` 并复制 DLL 与认证插件（2026-12-04 干净重建
通过）。`CMakeLists.txt` 里有同构的 `_mariadb` 目标，但**本轮未实跑验证**——开发机上没有 CMake
可用的构建工具（无 `make`/`mingw32-make`/`ninja`）。
`tests/ext/mariadb_abi_*.c` 的编译命令见各文件头。

---

## 7. 相关文档

- 公共层与 SQLite 驱动：[DB-API设计.md](DB-API设计.md)
- 差异清单：[已知问题.md](已知问题.md) §3.3
- 错误码常量的再生成：`python -I tools/gen_mariadb_err.py tools/mariadb-win/x64/include`

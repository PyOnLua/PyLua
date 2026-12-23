# psycopg 3 兼容驱动设计（`db.drivers.psycopg` / `psycopg`）

> 状态：**阶段 1–6 已完成（2026-12-23，分支 fiber，ABI v12）**。
> 对齐上游 `psycopg 3.3.9` 的主要接口（模块/类/方法/属性名与调用形状一致；口径为主要接口兼容，
> 不逐字节对齐文案）。设计目标：让 CPython 上的 psycopg 3 代码可原样移植到 PyOnLua。
> 落地产物：`stdlib/db/drivers/psycopg/`（脚本层）、`stdlib/psycopg.pyl`（顶层 shim）、
> `src/ext/psycopg/`（原生 `_psycopg.pil`）、`tools/gen_psycopg_tables.py`（SQLSTATE 码表生成）。
> 测试：离线 `tests/suite/603_psycopg_offline`、`604_psycopg_pq`；联机 `tests/db/605–609`。

## 1. 范围与不移植项

- **范围**：同步核心、异步核心（`AsyncConnection`/`AsyncCursor`/`AsyncTransaction`）、进阶功能
  （pipeline、服务端游标、COPY、ClientCursor/RawCursor/RawServerCursor、`types` 的
  range/multirange/composite/enum/hstore 及基础类型适配）、DB-API 2.0 兼容对象、连接串工具、类型注册表。
- **不移植**：`psycopg_pool`、`crdb`、`types/numpy`、`types/shapely`、t-string（`_tstrings` 为抛
  `NotSupportedError` 的占位）、`_dns`（SRV）、`pq._debug`、`pq_ctypes`、`_py_transformer`（本仓无 C 加速
  Transformer，脚本实现直接走 `_transformer.pyl`）。
- **COPY 线程队列写手**：`QueuedLibpqWriter`/`AsyncQueuedLibpqWriter` 退化为 `LibpqWriter`/`AsyncLibpqWriter`
  别名（不引入线程队列；见 §8）。
- **不做 pickle**：`types` 的 `__getstate__`/`__setstate__` 仅用于对象状态，不涉及 pickle 协议。

## 2. 分层结构

```text
脚本业务代码
  │  import psycopg / from psycopg.types.json import Jsonb
  ▼
stdlib/psycopg.pyl                    顶层兼容 shim：公开面 + psycopg.* 子模块别名
  │  sys.modules["psycopg.<name>"] = db.drivers.psycopg.<name>
  ▼
stdlib/db/drivers/psycopg/            纯脚本驱动（包）
  │  pq/            上游 psycopg.pq 的脚本包装（枚举、Conninfo/Escaping、命名元组、错误清洗）
  │  errors.pyl     异常层级 + Diagnostic + 254 个 SQLSTATE 类（_errors_gen.pyl 生成）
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

### 2.1 顶层 shim 与模块身份

- `stdlib/psycopg.pyl` 用 `from db.drivers.psycopg import *` 转发公开面，并显式绑定子模块；
  再把 `psycopg.<mod>`（含 `types.*`、`pq.*`、内部 `_*` 模块）登记进 `sys.modules` 别名。
  因此 `psycopg.sql is db.drivers.psycopg.sql`、`psycopg.types.json.Jsonb is db.drivers.psycopg.types.json.Jsonb`，
  类身份不分裂。`psycopg.__all__` 与上游一致（53 项）。
- 本仓导入机制在 `pyl_import_module` 先查 `sys.modules`、再查"父模块属性即子模块"；
  仅靠 `import *` 不会复制模块对象与下划线名，故 shim 显式导入/登记所有子模块。

### 2.2 原生层 `_psycopg.pil`

- 纯 C++ 插件（`src/ext/psycopg/{psycopg_core,psycopg_conn,psycopg_result,psycopg_cancel}.cpp` +
  `psycopg_internal.h`/`libpq_abi.h`），**不链接 libpq**：运行期按候选名动态加载
  （Windows `libpq.dll`、macOS `libpq.dylib`/`libpq.5.dylib`、POSIX `libpq.so.5`/`libpq.so`）。
  缺库时 `_psycopg.available() == 0`，`libversion() == 0`，`import psycopg` 成功，连接/转义等操作抛
  `OperationalError`（消息带 `load_error()` 的库路径）。
- 导出：模块函数（`available/libversion/load_error/connect/connect_start/ping/conninfo_get_defaults/
  conninfo_parse/escape_*/unescape_bytea`）与插件类型 `PGconn`/`PGresult`/`PGcancel`/`PGcancelConn`
  （契约对齐上游 `pq/abc.py`）；`PGnotice` 为内部诊断快照对象。
- **脚本包装补充**：`pq/__init__.pyl` 在插件类型上挂 `PGconn.connect/connect_start/ping` classmethod、
  `PGconn.info` 属性（经原生 `info_raw` 别名取 `ConninfoOption` 列表）、`get_copy_data`（返回 memoryview，
  经 `get_copy_data_raw` 调原生实现）、`notifies`（返回 `PGnotify` 命名元组）、`get_error_message`
  清洗；`PGresult`/`PGcancelConn.get_error_message` 同理。
- **异常分发**：`psycopg_core.cpp` 的 `raise_named` 优先通过 `new_exception` 实例化
  `db.drivers.psycopg.errors.<类名>` 再 `raise_value`（该模块已加载时）；未加载（裸用 `_psycopg`）或
  创建失败时回落 `db.dbapi.<类名>`。这样 `except psycopg.errors.X` 与 `except db.dbapi.X` 都能接住。
- **所有权与裸指针纪律**：原生对象状态由 `PgConnPtr`/`PgResPtr`/`PgCancelPtr`/`PgCancelConnPtr`/
  `PgMemPtr`/`MallocPtr`/`PgNoticeOwner` 等 RAII 包装持有；裸指针只出现在 C ABI 参数、libpq 出参
  与插件对象 `self` 视图，不新增拥有型裸指针。通知/警告回调在 libpq 调用返回后由 VM 投递，
  回调期只做快照拷贝（不触 VM）。
- 加载器与 ABI：按 v12 插件 ABI 编译（`-std=c++20 -fexceptions -fno-rtti`），`build.sh` 的
  `PIL=_psycopg` 可单独重建；Windows 构建从 `tools/postgresql-win/<arch>/` 复制 `libpq.dll`、
  `libintl-8.dll`、`libiconv-2.dll` 到 `build/Lib/`（该目录不入库）。

## 3. 同步与异步模型

### 3.1 生成器协议（`generators.pyl`）

- libpq 非阻塞调用封装为同步生成器：需要等待时 `yield Wait.R / Wait.W / Wait.RW`
  （或连接阶段的 `(fileno, wait_state)` 二元组）；等待方处理后以 `gen.send(ready)` 送回
  `Ready` 掩码（或 `0` 表示间隔/超时到期）。
- **本仓生成器语义差异**：生成器耗尽时 `gen.send()` 直接返回 return 值而不抛 `StopIteration`
  （`next()` 才抛且无 `.value`）。因此 `waiting.wait` / `waiting.wait_async` 以
  "`gen.send()` 返回值不是 `Wait`（或不是二元组）"判定完成，并在完成时**先返回结果再做超时判定**；
  `yield from` 的 return 值传递与 CPython 一致。

### 3.2 同步等待（`waiting.wait` / `wait_conn`）

- `wait()` 用 `select.select` 按当前 `Wait` 掩码等待 fd；每轮重算读/写集；间隔到期发送 `0`；
  超时抛 `errors._WaitTimeout`；`OSError` 归一为 `OperationalError("connection socket closed")`。
- `Connection.wait(gen, interval=_WAIT_INTERVAL, timeout=None)` 传入 `pgconn.socket`；
  捕获 `KeyboardInterrupt`/`SystemExit` 时若连接 `ACTIVE` 尝试 `cancel` 并消费结果。

### 3.3 异步等待（`waiting.wait_async` / `wait_conn_async`）

- 使用 `asyncio.get_running_loop()`：`loop.add_reader(fileno, wakeup, READY_R)` /
  `loop.add_writer(...)` 登记就绪回调，`loop.call_later(t, timedout)` 做间隔/超时定时器；
  `await loop.create_future()` 挂起，`finally` 中移除 reader/writer 并取消定时器。
- **写就绪快路径**：状态含 `WAIT_W` 时先 `_ready_select(fileno, s)` 零超时探测，可写则直接
  `gen.send(READY_W)`，避免 pipeline/copy 每轮命令都走一次事件循环往返；用
  `MAX_BUSY_TIME=0.005` 控制忙等待，超时用 running-loop 的未来让出一次（`_yield_loop`），
  **不调用 `asyncio.sleep(0)`**（本仓 `asyncio.sleep` 用 `get_event_loop()`，在手工
  `loop.run_until_complete` 下可能取到非运行循环；`_yield_loop` 显式用 running loop，两种驱动方式都正确）。
- `_acompat.ALock` 为异步锁（`get_running_loop()` + 等待 future；取消时处理所有权交接），
  用于连接串行化；同步 `_acompat.Lock` 在本仓单线程协作模型下为空实现。
- 异步上下文管理器/异步迭代器一律用显式 `__aenter__/__aexit__/__aiter__/__anext__` 类实现
  （`AsyncConnection.transaction()` 返回 `_AsyncTransactionCM`，`pipeline()` 返回 `_AsyncPipelineCM`，
  `notifies()` 返回 `_AsyncNotifies`，`AsyncCursor.results()/stream()` 返回迭代器对象），
  避免异步生成器在提前退出时的清理不确定性。

### 3.4 连接与游标

- `Connection`/`AsyncConnection` 共享 `BaseConnection` 状态机：连接参数解析（`conninfo_to_dict`/
  `make_conninfo`/`timeout_from_conninfo`）、多 host 尝试（`conninfo_attempts` /
  `conninfo_attempts_async`；异步版因本仓 asyncio 无 `loop.getaddrinfo`，DNS 用同步
  `socket.getaddrinfo`）、`autocommit`/`isolation_level`/`read_only`/`deferrable` 与隐式事务
  `BEGIN` 语句、TPC、notices/notifies 处理器与 backlog、prepared statements 缓存
  （`_preparing.PrepareManager`，含 `prepare_threshold`/`prepared_max`/自动 DEALLOCATE）。
- `Cursor`/`AsyncCursor` 共享 `BaseCursor`：结果队列（多结果 `nextset`/`results`/`set_result`）、
  `fetchone/fetchmany/fetchall`、`scroll`、`row_factory`（`tuple_row/dict_row/namedtuple_row/
  class_row/args_row/kwargs_row/scalar_row`）、`Column`（`Sequence` 接口）、`executemany`
  （有 pipeline 用 pipeline，否则 no-pipeline 分支）、`stream()`（同步走 libpq 单行/分块模式；
  异步当前为执行后逐行返回的迭代器，`size > 1` 抛 `NotSupportedError`）。
- `ServerCursor`/`AsyncServerCursor`：DECLARE/FETCH/MOVE/CLOSE、describe portal、`itersize`
  分页迭代、`scrollable`/`withhold`、`rownumber`、`executemany` 抛 `NotSupportedError`。
- `ClientCursor`/`AsyncClientCursor`：客户端 `%s` 绑定（`PostgresClientQuery` + `mogrify`）；
  `RawCursor`/`RawServerCursor` 及异步版：原样发送查询（`PostgresRawQuery`，占位符为 Postgres `$n`）。

### 3.5 Pipeline 与 COPY

- `BasePipeline`/`Pipeline`/`AsyncPipeline`：`enter/exit_pipeline_mode`、命令/结果队列、
  `pipeline_communicate`、`sync()`、嵌套 pipeline 与 `_no_lock`（executemany 内部）。
- COPY：`BaseCopy` + `TextFormatter`/`BinaryFormatter`（文本 `\t`/`\N`/转义；二进制签名/尾标/
  字段长度前缀）+ `Copy`/`AsyncCopy`（`write`/`write_row`/`read`/`read_row`/`rows`/`set_types`/
  `finish`）+ `Writer`/`LibpqWriter`/`FileWriter`（同步/异步）；`Cursor.copy()`/`AsyncCursor.copy()`
  为上下文管理器。

## 4. 适配器与类型

- 适配器映射：`AdaptersMap`（写时复制、按类/按 OID/按 MRO/FQN 查 dumper、按 `(oid, format)` 查 loader）、
  `Transformer`（每连接/游标一个；`dump_sequence`/`load_row`/`load_rows`/`load_sequence`/`as_literal`；
  取值优先走原生 `PGresult.get_row`/`get_rows` 批量接口）、`Dumper`/`Loader`/`RecursiveDumper`/`RecursiveLoader`。
- 基础类型：`bool`、`none`、`string`（text/varchar/name/bytea/未知类型；`SQL_ASCII` 保留 bytes）、
  `numeric`（int2/4/8/numeric/float4/8、Decimal 文本/二进制；本仓无 `Decimal.scaleb/shift`，
  二进制加载用 context 乘法 + 系数移位模拟，结果 repr 对齐 CPython 3.15）、`datetime`（date/time/
  timetz/timestamp/timestamptz/interval 文本/二进制；`_tz.get_tzinfo` 无 zoneinfo 时返回 UTC）、
  `json`（Json/Jsonb 文本/二进制，可 `set_json_dumps`/`set_json_loads` 按上下文覆盖）、`uuid`、
  `net`（inet/cidr，延迟导入 ipaddress）、`array`（文本/二进制数组、嵌套/维度/转义）。
- 进阶类型：`enum`（`EnumInfo`/`register_enum`，可自动生成枚举类或传 `enum=`/`mapping=`）、
  `composite`（`CompositeInfo`/`register_composite`，namedtuple/自定义 factory/`make_object`/
  `make_sequence`；Record 文本/二进制编解码）、`hstore`（`register_hstore`，dict 文本/二进制）、
  `range`（`Range`/`Int4Range`/... + `RangeInfo`/`register_range`，文本/二进制，内置 6 种范围）、
  `multirange`（`Multirange`/`Int4Multirange`/... + `MultirangeInfo`/`register_multirange`）。
- 内置类型/范围登记：`postgres.register_default_types` 建立 `TypesRegistry`（含内置 range/
  multirange 的 `(RangeInfo, subtype_oid)` 等二级键）；`register_default_adapters` 按上游顺序注册
  array/composite/datetime/enum/json/multirange/net/none/range/string/uuid/bool/numeric；
  `types.array.register_all_arrays` 为全部带 `array_oid` 的类型注册数组适配。
- 原生边界注意：本仓 `int(bytes)`/`float(bytes)` 不支持（加载器先 decode）；`bytes` 不支持 `%`
  格式化（查询/转义/JSON 等用拼接/`format`）；`enum` 类内的 `classmethod` 会被当成枚举成员
  （`PyFormat` 用 `staticmethod`）；正则不支持行内 `(?ix)`（统一传 flags）；`Column` 不依赖
  `collections.abc.Sequence` mixin，显式实现 `__iter__/__reversed__/__contains__/index/count`。

## 5. 错误与诊断

- `errors` 基础类同时继承 `db.dbapi` 对应类与 `psycopg.errors.Error`（如
  `IntegrityError(dbapi.IntegrityError, DatabaseError)`），`except db.dbapi.*` 与
  `except psycopg.*` 均可用；`_errors_gen.pyl` 由 `tools/gen_psycopg_tables.py` 从上游
  `errors.py` 的 autogenerated 段生成（254 类 + `_sqlcodes` 码/名双向表）。
- `Diagnostic` 兼容 `PGresult`（原生 `error_field`）与 dict 形式诊断；`Error.diag`/`pgresult`/`pgconn`
  与 `error_from_result`/`lookup`/`get_base_exception` 按上游实现。
- `FinishedPGconn` 为关闭后连接的只读快照（操作抛 `OperationalError("the connection is closed")`）。

## 6. 顶层 shim 与导出

- `stdlib/db/drivers/psycopg/__init__.pyl` 导出同步与异步连接/游标/事务、`Copy`/`Pipeline`/
  `ServerCursor`/`ClientCursor`/`RawCursor`/`RawServerCursor`、`Xid`、`ConnectionInfo`、`Notify`、
  `Capabilities`/`capabilities`、`IsolationLevel`、`Column`、`sql`/`rows`/`errors`/`types`/`dbapi20`/
  `postgres`/`conninfo`、DB-API 类型对象与构造函数；`__all__` 共 53 项（与上游一致）。
- `dbapi20`：`Binary`/`Date`/`Time`/`Timestamp`/`*FromTicks`、`BINARY/DATETIME/NUMBER/ROWID/STRING`；
  `register_dbapi20_adapters` 注册 `Binary` 文本/二进制 dumper。
- `tools/embed_stdlib.py` 的 `LAZY` 已登记 `"psycopg"`，包内文件随 `db` 包 `PACKAGES` 自动内嵌。

## 7. 已知差异与限制

1. **`__module__`**：类定义在 `db.drivers.psycopg.*`（顶层 `psycopg` 是 shim），与上游 `psycopg.*` 不同；
   `pq.__impl__ == "pil"`（上游为 `c`/`binary`/`python`）。
2. **缺 libpq**：上游在 import 期抛 `ImportError`；本仓 `import psycopg` 成功，`connect()`/转义等才抛
   `OperationalError`（`_psycopg.load_error()` 给出路径）。与 `sqlite3`/`mariadb` 驱动的"缺库 import 成功"一致。
3. **无 `zoneinfo`**：`timestamptz` 文本按字面偏移解码、二进制按 UTC；`ConnectionInfo.timezone` 返回 UTC。
4. **异步 DNS**：`_conninfo_attempts_async` 用同步 `socket.getaddrinfo`（本仓 asyncio 无 `loop.getaddrinfo`）。
5. **异步 stream**：`AsyncCursor.stream()` 为执行后逐行返回的迭代器，`size > 1` 抛 `NotSupportedError`
   （未用单行/分块协议）；同步 `Cursor.stream()` 走 `set_single_row_mode`/`set_chunked_rows_mode`。
6. **COPY 队列写手**：`QueuedLibpqWriter`/`AsyncQueuedLibpqWriter` 是 Libpq 写手别名（无后台线程队列）。
7. **`cancel_safe` 旧 libpq 回落**：无 `asyncio.to_thread`，直接调用同步 `cancel()`（仅 libpq < 17 路径）。
8. **t-string**：不支持；`_tstrings` 为抛 `NotSupportedError` 的占位。
9. **不提供**：`psycopg_pool`、`crdb`、`numpy`/`shapely` 适配、SRV 解析、trace。
10. **`Copy` 行格式**：纯脚本转义（未接 C 加速 `format_row_*`/`parse_row_*`）；`hstore` 需服务器安装扩展，
    `enum`/`composite` 需先建对应类型并用 `TypeInfo.fetch` 取元数据后 `register_*`。
11. **联机用例**：`tests/db/605–609` 已写好，但需 `PYLUA_TEST_POSTGRES`（URI 形式，不进仓库）；
    当前离线环境未运行、未录制 `.out`。离线用例 `603`（脚本层全量，含假 PGconn 异步往返）与
    `604`（原生 pq 层）已入库并全绿。

## 8. 测试与验证

- 离线（无需 libpq/服务器）：`tests/suite/603_psycopg_offline.pyl`（导入与别名身份、`__all__` 53 项、
  枚举/errors/sql/rows/Column、文本/二进制适配往返、查询占位符转换、Xid/typemod/编码/conninfo/
  PrepareManager、假连接同步/异步连接/游标/事务、range/multirange/composite/enum/hstore、
  ClientCursor.mogrify、COPY 文本/二进制行格式）与 `604_psycopg_pq.pyl`（原生层，需 libpq DLL）。
- 联机（需 `PYLUA_TEST_POSTGRES=postgresql://user:pass@host:port/dbname`）：
  `tests/db/605_psycopg_basic`、`606_psycopg_types`、`607_psycopg_tx_errors`、
  `608_psycopg_cursors_copy`、`609_psycopg_async`（均只建 TEMP 表；辅助 `psycopg_compliance.py`）。
  运行：`./build/pylua --test-suite tests/db`。
- 构建与门禁（本机实测 2026-12-23）：`./build.sh release`、suite 694/0/21、`build/tests.exe`
  36460/0/26、`./build.sh check` PASS、ext gate `EXT GATE OK`；`release embed` 与缺 `libpq.dll`
  验证见 §9。

## 9. 分发与缺库行为

- `build/Lib/_psycopg.pil` 外置（不内嵌）；Windows 需同目录 `libpq.dll` + `libintl-8.dll` +
  `libiconv-2.dll`（`build.sh`/CMake 从 `tools/postgresql-win/<arch>/` 复制到 `build/Lib/`）；
  libpq 的 OpenSSL 依赖复用 `_ssl` 步骤复制的 `tools/openssl-win-3.5` 同名 DLL。
- `embed` 构建（`./build.sh release embed`）把 `psycopg` shim 与 `db/drivers/psycopg` 脚本内嵌进二进制；
  移走 `build/Lib` 后 `import psycopg`、`import psycopg.sql`、`from psycopg.types.json import Jsonb` 仍成功；
  移走 `libpq.dll` 后 `import psycopg` 成功、`connect()` 抛 `OperationalError`（库未找到）。
- 新增/修改驱动后的维护清单：
  1. 改了 SQLSTATE 码表：重跑 `python tools/gen_psycopg_tables.py` 生成 `_errors_gen.pyl`；
  2. 改了 `src/ext/psycopg/` 或 ABI 头：`PIL=_psycopg ./build.sh release` 重建插件；
  3. 新增子模块：同步 `stdlib/psycopg.pyl` 的导入/别名列表与 `tests/suite/603` 的清单；
  4. 跑 §8 的离线用例、`check`、ext gate；有测试库时再跑 `tests/db/605–609`。

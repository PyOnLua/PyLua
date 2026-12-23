# mysqlclient（MySQLdb）迁移评估与设计（ABI v12）

> 状态：**同步驱动已实施（2026-12-23）；异步 Phase 2 未实施；联机用例已写好待真实服务器录制基线**。
> 目标：把 `A:\mysqlclient-2.3.2`（PyPI `mysqlclient` / 导入名 `MySQLdb`）迁到 PyOnLua，底层用
> `tools/mariadb-win/x64/libmariadb.dll`（MariaDB Connector/C 3.4.11）。
> 基线：ABI v12（`PYL_ABI_VERSION == PYL_ABI_MIN_VERSION == 12`，70 槽）、分支 `fiber`、HEAD `33fbebaf` 起。
> 口径：**主要接口兼容**——模块/类/方法/属性名与调用形状、返回值结构、异常类型一致；错误文案不逐字对齐，差异写入 `docs/已知问题.md`。
> 关联：[插件开发.md](插件开发.md)（ABI v12 权威）、[DB-API设计.md](DB-API设计.md)、[MariaDB驱动设计.md](MariaDB驱动设计.md)（2026-12-04 旧文，仅历史参考）、[Redis脚本库设计.md](Redis脚本库设计.md)、[已知问题.md](已知问题.md)。
>
> **2026-12-23 复审说明**：2026-12-04/05 的原计划基于 ABI v5/v6（pin/unpin、longjmp、C 源文件、用例 603–610）。项目此后经历了 v7（删 pin/unpin、`mark_slots`、`gc_poll`）、v8（句柄式值、搬迁 GC）、v9（`raise*` 非抛出 + `pending`）、v10（Fiber 全量迁移）、v11（GCObject 8B）、v12（payload 池并入 OldSpace）以及内建 `.pil` 改 C++ 编译。本版按当前工作树重写，旧结论不再适用。

---

## 1. 背景与目标

上层应用要把 CPython 上的 mysqlclient（MySQLdb）代码原样移植到 PyOnLua。mysqlclient 的 Windows 构建本来就链接 `mariadbclient`（`setup.py` 的 `get_config_win32`），与仓内 `tools/mariadb-win` 的 Connector/C 同源；协议、认证、TLS、类型编解码交给 libmariadb。

交付边界（拟定）：

- **做**：`MySQLdb` 同步接口（`connect`/`Connection`/`Cursor`/`DictCursor`/`SSCursor`/`SSDictCursor`/`constants`/`converters`/`times`/`_mysql`）+ 离线用例；
- **异步（Phase 2，扩展项，实施前需确认）**：mysqlclient 上游没有 async API；按本仓 `redis.asyncio` 的形态加 `db.drivers.mysqlclient.aio`；
- **不做**：CPython C 扩展 ABI 兼容、`_get_native_connection()`（PyCapsule/XTA）、`local_infile_dir`（MariaDB 库无此选项）。

---

## 2. 结论摘要

1. **不能直译 `_mysql.c`**。它是 3331 行的 CPython 静态类型扩展（`PyTypeObject` 位置初始化、引用计数、`Py_BEGIN_ALLOW_THREADS`、`PyMemberDef/offsetof`、直接读 `MYSQL` 结构体 `net.fd/host/server_status/server_capabilities/client_flag/port`）。`.pil` 是另一套 C ABI，没有 CPython C-API 兼容层。
2. **ABI v12 对“重写原生核”足够**，无需改内核、无需升版：动态加载、插件对象/类型、句柄与搬迁 GC、`temp_mark/temp_release`、`str_copy/bytes_copy`、`find_global`/`kwargs`/`type_name`、非抛出 `raise*` + `pending`、`aio_watch_cb` 都已具备。能力位用 `mariadb_get_info(MARIADB_CONNECTION_SERVER_CAPABILITIES / CLIENT_CAPABILITIES)` 取，**不必碰 `MYSQL` 内部布局**（比 upstream 更稳）。
3. **继承模型仍只能用方案 1（脚本基类 + 原生句柄）**：v12 的 `pyl_obj_hooks` 未加原生句柄代理，`class Sub(PluginType)` 仍是普通脚本实例、不携带原生 payload（[插件开发.md](插件开发.md) §4.3）。upstream 的 `class Connection(_mysql.connection)` 通过 `_mysql.connection` 写成 `.pyl` 脚本类、内部持原生句柄对象来成立；`super().__init__`、`_mysql.connection.autocommit(self, on)`、`self.converter[...]` 都是普通脚本语义，天然可用。方案 2（内核 `wrap_object`）只在本文 §13 立项。
4. **原生层必须按 v12 的 C++ 插件规范写**：`-std=c++20 -fexceptions -fno-rtti`，入口 `extern "C"` + `try/catch`；内部用 RAII 属主与 C++ 异常收口（`ExtFail`），`api->raise*` 只登记 pending 并返回 `PYL_UNDEF`；不再有 pin/unpin/longjmp。**尽量减少裸指针**：所有权一律用 RAII 属主，裸指针只作注明有效期的非拥有借用（§5.1.1）。模板见 `src/ext/mariadb/*.cpp`（同步）与 `src/ext/redis/redis_async.cpp`（异步）。
5. **语言/内建缺口实测仍在**（2026-12-23 用 `build/pylua.exe` 探针）：`bytes %`、`bytes/bytearray.strip/lstrip/rstrip`、`bytes.ljust`、`bytearray.clear`、`frozenset` 可继承全部不可用。移植 MySQLdb 需要它们或脚本层规避（§8）。

---

## 3. 当前基线（2026-12-23）

| 项 | 现状 |
|---|---|
| ABI | v12；70 槽；`PYL_ABI_MIN_VERSION == 12`，旧 `.pil` 加载期拒绝 |
| 值模型 | v8 起 `pyl_value` = 立即数或 per-VM 句柄；句柄即根；临时句柄活到当前调用帧；持久句柄 `handle_retain`/`handle_retain_slot`/`handle_release`；`temp_mark`/`temp_release` 回收批量产物；`str_copy`/`bytes_copy` 复制借用数据 |
| 插件对象 | `pyl_obj_hooks`：`getattr/setattr/free` + v5 协议/`mark` + v7 `mark_slots`；`self` 持脚本值须实现 `mark_slots` 并 `barrier`；子类不代理句柄 |
| 抛错 | v9 起 `raise/raise_value/raise_exception` 非抛出（登记 pending 返回 `PYL_UNDEF`）；`pending(vm)` 查询；宿主在 C++ 边界统一重抛 |
| 编译 | 内建 `.pil` 统一 C++ 编译（`build.sh` 的 `PIL_CXXFLAGS="$OPT -std=c++20 -fexceptions -fno-rtti -fPIC -Isrc"`）；`.pil` 默认增量（`PIL=all` 或 `PIL=_mysqlclient` 强制重建）；`PIL_KNOWN` 需登记新目标 |
| 同步模板 | `src/ext/mariadb/*.cpp`：`std::unique_ptr` 属主、`MadbActiveGuard`、`api->pending` 早退、`pylua::new_object_protected`、per-VM 状态、错误映射 |
| 异步模板 | `src/ext/redis/redis_async.cpp`：自定义事件适配器 → `aio_watch_cb`/`aio_unwatch`；脚本注册 dispatcher（`handle_retain_slot` + `mark_slots` + `barrier`），token→`asyncio.Future`；取消/超时由脚本 `wait_for` 驱动 |
| 运行库 | `tools/mariadb-win/x64/libmariadb.dll` 3.4.11 + `plugin/`；已核实导出 `mysql_real_connect_start`、`mysql_real_query_start`、`mysql_store_result_start`、`mysql_fetch_row_start`、`mysql_free_result_start`、`mysql_next_result_start`、`mysql_autocommit_start`、`mysql_get_socket`、`mariadb_cancel` 等 |
| 现有驱动 | `stdlib/db/drivers/mariadb/`（+ 顶层 `stdlib/mariadb.pyl`）、`stdlib/db/drivers/sqlite3.pyl`；psycopg 驱动正在并行落地（工作树仅有 `stdlib/db/drivers/psycopg/{errors,pq,__init__}` 雏形，暂无完整异步门面）；`import MySQLdb` 失败 |
| 测试编号 | suite 最大 **876**（803/804/861/862 有重号）；`tests/db` 只到 601 |
| 文档 | `docs/插件开发.md` 已到 v12；`docs/MariaDB驱动设计.md` 仍是旧文（写 C 文件/pin/longjmp），勿当现状 |

---

## 4. 总体架构与文件布局

```text
业务代码: import MySQLdb
  ▼
stdlib/MySQLdb/                        顶层转发包（保留 upstream 导入路径）
  __init__.pyl / _mysql.pyl / _exceptions.pyl / times.pyl / converters.pyl /
  connections.pyl / cursors.pyl / release.pyl / constants/{__init__,CLIENT,CR,ER,FIELD_TYPE,FLAG}.pyl
  → 各文件仅 from db.drivers.mysqlclient.X import *；类/异常身份不变
  ▼
stdlib/db/drivers/mysqlclient/         实现包（与 db/drivers/mariadb 同构）
  同上文件 + _mysql.pyl（脚本门面：connection / result / 模块函数）
  ▼
build/Lib/_mysqlclient.pil             原生核（flat 名，C++ 编译）
  mysqlclient_abi.h / mysqlclient_core.cpp / mysqlclient_conn.cpp / mysqlclient_result.cpp
  (+ mysqlclient_async.cpp，Phase 2)
  ▼
libmariadb.dll + plugin/               运行库（build/Lib，复用 _mariadb 的复制段）
```

要点：

- **顶层转发包**：`stdlib/MySQLdb/` 是一个包目录，需在 `tools/embed_stdlib.py` 的 `PACKAGES` 增加 `"MySQLdb"`；`db` 已在 `PACKAGES` 内，`db/drivers/mysqlclient/` 自动收录。`stdlib/mariadb.pyl` 是单文件 shim 的先例，但 `MySQLdb` 有子模块路径（`MySQLdb.constants`、`MySQLdb.cursors` 等），所以用包目录逐文件转发。
- **`MySQLdb.constants` 子模块绑定**：驱动侧 `constants/__init__.pyl` 必须显式 `from . import CLIENT, CR, ER, FIELD_TYPE, FLAG`（upstream 只有 `__all__`，子模块靠 import 副作用绑定），转发层 `from db.drivers.mysqlclient.constants import *` 才能让 `from MySQLdb.constants import FIELD_TYPE` 在包属性上命中。
- **原生模块名**：用 `_mysqlclient.pil`，不叫 `_mysql.pil`，避免与 `MySQLdb._mysql` 混淆；upstream 用户不直接 `import _mysql`，若确有需要可再加顶层 shim。
- 缺库行为：`import MySQLdb` 成功；`connect()` 抛 `MySQLdb.OperationalError(2002, ...)`（upstream 是 import 期 ImportError，记入差异）。

---

## 5. 原生层设计（`src/ext/mysqlclient/` → `_mysqlclient.pil`）

### 5.1 编译与入口（ABI v12）

- 源文件为 `.cpp`，与内核同工具链（MinGW-w64 GCC）：`-std=c++20 -fexceptions -fno-rtti`；入口 `extern "C" pyl_module__mysqlclient(...)` 与 `extern "C" int pyl_abi_version()`，入口体 `try { ... } catch (const ExtFail &) { return PYL_UNDEF; } catch (const std::bad_alloc &) { return api->raise(vm, "_mysqlclient: out of memory"); }`。
- 内部失败用 `ExtFail` + `api->raise/raise_exception`（v9 只登记 pending）；调用点用 `api->pending(vm)` 早退。C 库回调帧（若 Phase 2 用到）不得让 C++ 异常穿过。
- 属主用 `std::unique_ptr<MYSQL, ...>`/`MYSQL_RES`/`MYSQL_STMT`（本驱动不用 stmt）管理；连接对象/结果对象引用计数与 mariadb 同型（连接持有存活结果链，close 时先失效再关 `MYSQL`）。
- 实参：`str_data`/`bytes_data` 指针只到下次 API 调用；跨调用缓存用 `str_copy`/`bytes_copy` 或 `std::string` 拷贝。批量取行每轮 `temp_mark`/`temp_release` 回收上一轮临时句柄（见 `IterGuard` 先例）。
- 长循环（如 `executemany` 在原生层不做，但取大结果集逐行组行）按需调用 `api->gc_poll(vm)`。

#### 5.1.1 裸指针约束（设计要求）

**总则：尽量减少裸指针。** 所有权只由 RAII 属主表达，裸指针只允许作**非拥有借用**并注明所有者与有效期；不得以裸指针做资源所有权交接。

- **所有权**：`MYSQL`/`MYSQL_RES` 用 `std::unique_ptr<T, Deleter>`（Deleter 调 `g_api.close`/`free_result`）；变长缓冲用 `std::vector<char>`/`std::string` 或 `pylua::MallocPtr<char[]>`；字段元数据块照 `MadbFieldsPtr` 的紧凑块属主。**禁止裸 `new/delete` 与手工 `malloc/free` 配对**；确需 `malloc` 交给宿主时走 `RawBufOwner`/`release()` 显式移交。
- **非拥有借用**：`MYSQL*` 借给库调用、`MYSQL_FIELD*` 只在 `free_result` 前有效、`ConnObj*`/`ResultObj*` 互借——一律在字段/参数名或注释标明“借用（borrow）+ 所有者 + 有效期”。C 库返回的 `mysql_error`/`mysql_info`/`row`/`lengths` 指针只在下次库调用前有效，**取到立即拷贝**（`std::string`/`std::vector` 或直接 `new_str`/`new_bytes`），不得跨 API 调用保存。
- **函数签名**：不返回拥有裸指针；跨函数/模块移交所有权用 `unique_ptr::release()` 显式表达。输出参数优先 `T&`/`std::string&`，避免 `T**` 双指针。
- **插件对象 `self`**：`new_function(vm, fn, self)` 的 `user` 是 `void*` 裸指针，其有效性依赖脚本层 `connection`/`result` 包装对象持有原生对象；文档与注释必须写明该前提。`pyl_obj_hooks` 的 `self` 由 GC 对象生命周期保证。
- **容器/链表**：结果链可保留侵入式 `next/prev` 借用指针（与 `mariadb` 同型），但所有权只在 `ConnObj`，挂链/摘链必须成对且析构前摘链；若实现不复杂，优先 `std::list`/`unique_ptr` 链。
- **脚本值**：不裸存 `pyl_value`；同步对象不持脚本值（无 `mark`）；异步 dispatcher 等必须长期持有的脚本值走 `handle_retain_slot` 持久句柄 + `mark_slots` + `barrier`，释放配对 `handle_release`。
- **异步**：`aio_watch_cb` 的 `owner` 传 `self`（不另存裸指针）；回调 `user` 指向的对象由 owner 生命周期保证；跨线程只经 `aio_post`/`aio_wake` 传立即数或持久句柄。
- **评审**：对照 `docs/编码规范.md` 与 `tools/check_ptr_hygiene.py` 的仓内指针卫生口径检查新增代码；能不用裸指针的地方一律用容器/属主替代。

### 5.2 ABI 声明 `mysqlclient_abi.h`

- `#include "ext/mariadb/mariadb_abi.h"` 取 `madb_mysql`/`madb_res`/`madb_field`/`madb_row`/`madb_bool`/`madb_u64`/`madb_socket`、字段/选项/错误码常量；**不修改** `mariadb_abi.h`（`_mariadb.pil` 的必需符号集合不能被动）。
- 新定义 `MysqlApi` 函数表（运行期 `GetProcAddress/dlsym`，缺失必需符号则 `available()==0`）：
  - 与 `MariadbApi` 重叠的同步符号照抄；
  - 补齐 upstream 用到但 `MariadbApi` 没有的：`mysql_escape_string`、`mysql_get_host_info`、`mysql_get_proto_info`、`mysql_stat`、`mysql_set_server_option`、`mysql_send_query`、`mysql_read_query_result`、`mysql_get_client_version`、`mysql_debug`、`mysql_server_init`/`mysql_server_end`（`mysql_library_init` 别名）、`mysql_refresh`（可选）；
  - 非阻塞（Phase 2）：`mysql_real_connect_start/cont`、`mysql_real_query_start/cont`、`mysql_send_query_start/cont`、`mysql_read_query_result_start/cont`、`mysql_store_result_start/cont`、`mysql_fetch_row_start/cont`、`mysql_free_result_start/cont`、`mysql_next_result_start/cont`、`mysql_autocommit_start/cont`、`mysql_commit_start/cont`、`mysql_rollback_start/cont`、`mysql_select_db_start/cont`、`mysql_ping_start/cont`、`mysql_close_start/cont`、`mysql_change_user_start/cont`、`mysql_set_character_set_start/cont`、`mysql_reset_connection_start/cont`、`mysql_stat_start/cont`、`mysql_kill_start/cont`、`mysql_dump_debug_info_start/cont`、`mysql_set_server_option_start/cont`、`mysql_refresh_start/cont`；`mysql_get_socket`、`mysql_get_timeout_value`、`mysql_get_timeout_value_ms`、`mariadb_cancel`（后几项可缺省，缺失时降级）。
- 新常量：`MCL_OPT_NAMED_PIPE = 2`（`mariadb_abi.h` 的枚举跳过了 2）、`MYSQL_OPT_NONBLOCK = 6000`、`MYSQL_WAIT_READ/WRITE/EXCEPT/TIMEOUT = 1/2/4/8`；MySQLdb 错误码表（§5.6）。
- ABI 校验：照 `tests/ext/mariadb_abi_check.c` / `mariadb_abi_proto.c` 新建 `tests/ext/mysqlclient_abi_check.c`（对 `sizeof/offsetof` 与函数原型做静态断言；开发机手工编译，不进构建）。

### 5.3 对象模型

- `ConnObj`（`_mysqlclient.connection` 的 `self`）：`std::unique_ptr<MYSQL, MclMysqlDel>` 属主、`closed`、`active`/`in_fetch` 重入守卫、存活结果链（侵入式双向，**借用**，所有者是 `ConnObj`）、`client_flag`/`port` 快照、`nonblock` 标志（Phase 2）。**不持 `pyl_value`**（无 mark 钩子）。
- `ResultObj`（`_mysqlclient.result`）：`std::unique_ptr<MYSQL_RES, MclResDel>` 属主、所属连接引用（非拥有 `ConnObj*`，借用；`conn->refs` 计数保证存活）、字段元数据副本（`MYSQL_FIELD*` 只在 `free_result` 前有效，取到即拷进自有属主）、`unbuffered`/`eof`、`has_next`。**不持 `pyl_value`**。
- 连接 close/GC：先让全部结果失效并释放 `MYSQL_RES`，再 `mysql_close`；结果对象随后访问报错或返回空（修 upstream 关连接后结果悬垂的隐患）。
- 方法/属性仍由 `getattr` 每次返回 `api->new_function(vm, fn, self)`；脚本层 `connection` 包装类保证原生对象存活。
- 自省/错误文案用 v6 通用槽：`type_name`（实参类型错误）、`repr_value`（不可转字符串的值）、`kwargs`（原生 `connect(**kw)` 兼容）、`find_global`（按需取类，异常仍走 `new_exception`/`raise_exception` 按模块名查找）。

### 5.4 方法面（对齐 upstream `_mysql.c`）

- **连接方法**：`query(sql)`、`send_query(sql)`、`read_query_result()`、`store_result()`、`use_result()`、`discard_result()`、`next_result()`、`more_results()`、`affected_rows()`、`insert_id()`、`warning_count()`、`field_count()`、`errno()`、`error()`、`sqlstate()`、`info()`、`thread_id()`、`get_server_info()`、`get_host_info()`、`get_proto_info()`、`character_set_name()`、`set_character_set(name)`、`get_character_set_info()`、`select_db(db)`、`change_user(user[, passwd[, db]])`、`ping([reconnect])`、`kill(pid)`、`shutdown()`（走 `query("SHUTDOWN")`）、`stat()`、`dump_debug_info()`、`set_server_option(opt)`、`commit()`、`rollback()`、`autocommit(on)`、`get_autocommit()`、`escape_string(s)`、`fileno()`、`close()`。
- **只读属性**：`open`、`closed`、`server_capabilities`、`client_flag`、`port`（`mariadb_get_info` 取；`closed` 由脚本属性或原生 `closed` 给，注意 upstream 的 `closed` 是 getattro 特判，脚本基类用 property 即可）。
- **结果方法**：`fetch_row(maxrows=1, how=0)`（原生只提供 `fetch_raw(maxrows)` 原始行，行形状在脚本层）、`describe()`（可原生给元数据，脚本组 7 元组）、`field_flags()`、`num_fields()`、`num_rows()`、`data_seek(n)`、`discard()`；属性 `converter`/`has_next` 由脚本 result 提供。
- **模块函数**：`available()`、`load_error()`、`client_info()`、`library_init()`、`connect(opts)`、`escape_string(bytes)`（无连接版，`mysql_escape_string`）、`debug(msg)`。
- **不做**：`_get_native_connection()`（抛 `NotSupportedError`）；预处理语句（upstream `_mysql.c` 只用文本协议）。

### 5.5 取值与行组装

- 原生 **不做类型转换**：`fetch_raw(maxrows)` 返回 `list[tuple[bytes|None, ...]]`；每格用 `mysql_fetch_lengths` 的字节长度构造 `bytes`（内嵌 NUL 安全）；`maxrows=0` 取全（缓冲结果用 `mysql_num_rows`，非缓冲用大上限）。
- 元数据：`fields()` 返回每列 `(name, org_name, table, org_table, db, type, flags, charsetnr, length, max_length, decimals, name_length, ...)` 的必要子集（脚本要 `name/table/type/flags/charsetnr/length/max_length/decimals`）。列名是 `MYSQL_FIELD.name` 的字节串，脚本按连接编码解码。
- `store_result()`/`use_result()`：分别对应 `mysql_store_result`/`mysql_use_result`；无结果集且无错误 → 返回 `None`；有错误 → 抛异常。**不缓冲的 use_result 不自动丢弃**；`query()` 前不自动 drain，保留 upstream 的 `CR_COMMANDS_OUT_OF_SYNC` 语义（由 `Cursor._discard` 负责清理）。
- 多结果集：`next_result()` 返回 `0`（还有）/`-1`（没有）；`>0` 抛错；`more_results()` 返回 bool；`discard_result()` 用 `use_result` 读尽后释放。

### 5.6 错误映射（按 upstream `_mysql_Exception`，不是 mariadb 表）

| 条件 / errno | 异常类 |
|---|---|
| `errno == 0` | `InterfaceError` |
| `CR_COMMANDS_OUT_OF_SYNC`(2014)、1007、1149、1064、1146、1102、1103、1110、1111、1112、1113、1179 | `ProgrammingError` |
| 1265、1263、1264、1230、1171、1406、1441 | `DataError` |
| 1062、1169、1216、1452、1217、1451、1215、1364、1048 | `IntegrityError` |
| 1196（`ER_WARNING_NOT_COMPLETE_ROLLBACK`，MariaDB 头值）、1235、1289、1286 | `NotSupportedError` |
| 其它 `< 1000` | `InternalError` |
| 其它 `>= 1000`（含 2000 段客户端错误，如 2002/2003/2006） | `OperationalError` |

- 异常类来自 `MySQLdb._exceptions`（脚本模块）；实例 `args = (int errno, str msg)`，不额外加 `errno`/`sqlstate` 属性（保持 upstream 形状；`cursors._multi_statement_error_needs_close` 依赖 `exc.args[0]` 为 int）。
- 连接已关闭时不再调用 `mysql_errno`（upstream 有 GH-270 隐患）：直接 `OperationalError(2006, "MySQL server has gone away")`。
- 缺库：`connect()` 抛 `OperationalError(2002, "MariaDB Connector/C library not found")`。
- 文案取自 libmariadb（随版本变化）；脚本层错误文案不逐字对齐。

### 5.7 生命周期与 GC

- 连接对象强引用存活结果；结果对象以非拥有借用 `ConnObj*` 指向连接并让 `conn->refs++`，析构前摘链并归还计数（所有权仍在各自的 RAII 属主，见 §5.1.1）。
- 结果/连接对象 `free` 钩子只释放 C 资源、不触碰 VM（`handle_release` 除外——但本层对象不持句柄，不需要）。
- 显式 `close()` 后原生对象仍存在（`closed=1`），后续操作按 upstream 报错；GC 回收时若仍未关则关闭。
- 批量取行的临时句柄：`fetch_raw` 每轮建行元组；脚本层大结果集转换时按 `temp_mark/temp_release` 或分块（`fetch_row(n)`）控制句柄累积。

---

## 6. 脚本层设计（同步）

### 6.1 逐文件移植

| 文件 | 来源 | 适配 |
|---|---|---|
| `__init__.pyl` | upstream 同名 | `version_info` 校验；`DBAPISet`（见 §8）；`Connect/connect` |
| `_exceptions.pyl` | upstream | 原样（`MySQLError`、`Warning`、`Error` 及 9 个子类） |
| `release.pyl` | upstream | `__version__='2.3.2'`、`version_info=(2,3,2,'final',0)` |
| `times.pyl` | upstream | 原样（`Date/Time/Timestamp` 别名、`DateTime_or_None` 等） |
| `constants/*` | upstream | 原样（`CLIENT`/`CR`/`ER`/`FIELD_TYPE`/`FLAG`）；`__init__` 显式绑定子模块 |
| `converters.pyl` | upstream | `array.ArrayType` 走既有 `try/except AttributeError → array.array`（实测 `array` 无 `ArrayType`）；`Decimal2Literal` 用 `format(o,'f')`（实测可用） |
| `connections.pyl` | upstream | 基本原样；类体自引用（`Warning = Warning` 等）现引擎已按 `LOAD_NAME` 工作（实测 `Y = X + 1` 通过），仍建议先模块级别名以防回归 |
| `cursors.pyl` | upstream | 依赖 `bytes %`/`bytes.rstrip`/`bytearray.clear`（见 §8）；若内核不补则需局部改写 |
| `_mysql.pyl` | 新写（替代 C 扩展） | 见 §6.2 |

### 6.2 `_mysql.pyl` 门面

- 模块级：`version_info`、`__version__`、从 `._exceptions` 再导出的 11 个异常、`connect(*args, **kwargs)`、`escape(o, d=None)`、`escape_string(s)`、`string_literal(o)`、`debug(s)`、`get_client_info()`。
- `class connection`：
  - `__init__(host=None, user=None, password=None, database=None, port=0, unix_socket=None, conv=None, connect_timeout=0, compress=-1, named_pipe=-1, init_command=None, read_default_file=None, read_default_group=None, client_flag=0, ssl=None, ssl_mode=None, local_infile=-1, read_timeout=0, write_timeout=0, charset=None, auth_plugin=None, server_public_key_path=None, local_infile_dir=None)`；未知关键字 → `TypeError`。
  - 归一成 `opts` dict 交 `_mysqlclient.connect`：`ssl` dict → `ssl_key/cert/ca/capath/cipher`；`ssl=True` → 强制 SSL；`ssl=False` → 关闭；`ssl_mode` 映射（`DISABLED`/`PREFERRED`/`REQUIRED`/`VERIFY_CA`/`VERIFY_IDENTITY` → `ssl`/`ssl_verify_cert` 近似，MariaDB 无 `MYSQL_OPT_SSL_MODE`）；`auth_plugin` → `default_auth`；`server_public_key_path` → `server_public_key`；`local_infile_dir` → `NotSupportedError`。
  - `client_flag`：脚本按 upstream 逻辑 OR `CLIENT.MULTI_RESULTS`，`multi_statements` 默认 True 再 OR `MULTI_STATEMENTS`；原生**不默认开启**多语句、不强制 charset（upstream 未给 charset 时用连接默认，再由 `set_character_set` 设定）。
  - 属性：`converter`（可写 dict）、`open`/`closed`/`server_capabilities`/`client_flag`/`port`（只读）；方法薄转发到原生句柄（含 `escape`/`escape_string`/`string_literal` 的脚本实现）。
  - `__repr__`：`<_mysql.connection open to 'host' at 0x...>` 同形。
- `class result`：
  - 由 `store_result()/use_result()` 创建；也可按 upstream 签名 `result(connection, use=0, converter={})` 直接构造。
  - 创建时缓存 `fields()` 并按 upstream 规则生成逐列 converter 元组：按 `field.type` 查 `connection.converter`；值为 `((mask, conv), ...)` 序列时，先算有效 flags（`charsetnr == 63` → 置 `BINARY_FLAG`，否则清），取第一个 `(int mask, conv)` 且 `mask & flags` 非零的 `conv`，都不匹配为 `None`（→ 原始 bytes）。
  - `fetch_row(maxrows=1, how=0)`：原生 `fetch_raw(maxrows)` 后逐格转换；`how=0` 元组、`1` 字典（重名 → `table.name`）、`2` 字典（`table.name`，table 空则 name）；`maxrows=0` 全取；`how` 越界 → `ValueError`；返回元组（upstream 返回 tuple of rows）。
  - 单格转换（对齐 `_mysql_field_to_python`）：`None` → `None`；`converter is str` → 按连接编码解码；`converter is bytes` 或 `None` → 原始 bytes；`converter is int` → `int(bytes)`；其它 callable → `DECIMAL/NEWDECIMAL/TIMESTAMP/DATETIME/TIME/DATE` 传解码后的 str，其余传 bytes。
  - `describe()` 7 元组：`(name, type, max_length, length, length, decimals, not_null)`，`not_null = 0 if (flags & NOT_NULL_FLAG) else 1`；列名按连接编码 `replace` 解码。`field_flags()` 返回 flags 元组。
  - `num_fields()`/`num_rows()`/`data_seek(n)`/`discard()`；属性 `converter`（只读元组）、`has_next`。
- 编码：`_get_encoding` 同 upstream（utf8/utf8mb3/utf8mb4 → `utf8`，latin1 → `cp1252`，koi8r/koi8u 对应，其余原样）。
- `escape`/`string_literal`：按 upstream `_escape_item` / `_mysql_string_literal`——bytes/bytearray 直接转义；str 按连接编码（模块级按 UTF-8）编码后转义；其它 `str(o)`；结果两侧加单引号；连接级用 `real_escape_string`，模块级用 `mysql_escape_string`。

### 6.3 顶层转发包 `stdlib/MySQLdb/`

- 每个文件一行式转发（`from db.drivers.mysqlclient.connections import *` 等）；`__init__.pyl` 转发 `db.drivers.mysqlclient` 的公开面（含 `__all__`），并在导入时触发 `_mysql` 版本校验。
- 类/异常对象与驱动包同一身份：`MySQLdb.Connection is db.drivers.mysqlclient.connections.Connection`、`MySQLdb.Error is db.drivers.mysqlclient._exceptions.Error`。
- `MySQLdb.constants` 为转发子包，`__init__.pyl` 转发 `db.drivers.mysqlclient.constants`（后者已绑定 5 个子模块）。
- `MySQLdb._mysql` 为转发模块；驱动内 `connections.pyl` 的相对导入 `from . import _mysql` 指向 `db.drivers.mysqlclient._mysql`，与顶层 `MySQLdb._mysql` 是不同模块对象但共享同一份实现与类（转发模块 re-export）。文档注明这一 `__module__` 差异（与 mariadb 的已知差异同型）。

---

## 7. 异步扩展（Phase 2，需确认）

### 7.1 背景

mysqlclient 上游**没有** async API；本仓已有 `redis.asyncio` 先例与 ABI v6 事件桥，若需要异步，按扩展模块提供，不改变同步 MySQLdb 的阻塞语义。libmariadb 3.4.11 已核实导出全部非阻塞 `*_start/*_cont` 符号。

### 7.2 原生面

- 连接选项 `nonblock`：建连前 `mysql_optionsv(MYSQL_OPT_NONBLOCK, &timeout)`（timeout=0 表示无超时，由脚本层 `wait_for` 控制）。
- 非阻塞模式下所有操作走 `*_start/*_cont`；**不得与阻塞调用混用**（连接带 `nonblock` 标志，非阻塞连接的同步方法直接报 `ProgrammingError` 或只暴露 nb_* 方法）。
- 指针纪律同 §5.1.1：`MYSQL*` 只在调用期借用；进行中的操作状态、待完成结果、dispatcher 持久句柄都由 `ConnObj`/`ResultObj` 的 RAII 属主持有，不用裸指针传所有权。
- 原生方法（草案）：
  - `conn.nb_start(op, *args)` → `status`（`MYSQL_WAIT_*` 位掩码，0 表示完成）；`op ∈ connect/query/send_query/read_query_result/store_result/use_result/next_result/autocommit/commit/rollback/select_db/ping/close/change_user/set_character_set/reset_connection/stat/kill/dump_debug_info/set_server_option`；
  - `conn.nb_cont(status)` → 新 `status`；`conn.nb_finish()` → 完成值（`None`/int/`result` 对象；出错抛异常）；
  - `result.nb_fetch_start()` / `nb_fetch_cont(status)` / `nb_fetch_finish()` → 原始行元组或 `None`；
  - `conn.nb_fd()`（`mysql_get_socket` 转 int）、`conn.nb_timeout_ms()`（`mysql_get_timeout_value_ms`，0 = 无）、`conn.nb_cancel()`（`mariadb_cancel`，失败降级为关连接）。
- 就绪登记与完成通知（与 `redis_async.cpp` 同构）：
  - `nb_start/nb_cont` 返回的 status 含 READ/WRITE 时，原生把 fd 登记到 `aio_watch_cb(owner=self, fd, mask, token=op_token, PYL_AIO_LEVEL, cb)`；就绪回调在事件循环线程调 `nb_cont`，完成时经脚本注册的 dispatcher 回调通知（`api->pcall(vm, handler, [token, kind, payload], 3, &err)`）；`aio_unwatch` 在完成/取消时摘除；owner GC 时宿主自动摘除登记。
  - dispatcher 句柄用 `handle_retain_slot` 持久化，`mark_slots` 暴露给 GC，替换/释放时 `handle_release`，`free` 钩子中释放（照 `AsyncConn` 的 `async_mark_slots` / `async_free_fn`）。
  - 备选（更简单的 Phase 2a）：不写原生 dispatcher，由脚本 `asyncio.add_reader/add_writer(fd)`（v6 已原生承接）等待就绪后调 `nb_cont`；同样无 select 轮询，但每次操作多一层 Python 记账。推荐先按 redis 同构实现；若工期紧可先 2a。
- Windows：`aio_watch` 只接受 socket fd（`WSAPoll`），且 `fd` 为 `int`——`SOCKET` 超 `INT_MAX` 的极端情况不做承诺（记入已知问题）。

### 7.3 脚本门面

- 模块：`db.drivers.mysqlclient.aio`（`AsyncConnection`、`AsyncCursor`、`async def connect(...)`；可加顶层 `MySQLdb.aio` 转发，非 upstream）。
- 语义：`async with`/`async for`/`await execute/fetchone/fetchmany/fetchall/commit/rollback/close`；连接内串行（同时只允许一个在途操作，违反抛 `ProgrammingError`）；结果集复用同步层 converter/行形状规则（`fetch_raw` → 转换）。
- 超时/取消：`asyncio.wait_for` 或任务取消 → 调 `nb_cancel()`；取消在途操作即关闭该连接（迟到事件随连接丢弃，与 redis 一致），其余等待者以 `InterfaceError/OperationalError` 失败。
- `aio_running(vm)` 可用于判断是否处于事件循环（诊断/拒绝同步混用），不改变同步 API 默认行为。

---

## 8. 内核语言/内建补齐（实测现状与方案）

### 8.1 实测（2026-12-23，`build/pylua.exe` 探针）

| 特性 | 状态 | MySQLdb 用途 |
|---|---|---|
| `bytes % args` | **缺**（`unsupported operand type(s) for %: 'bytes' and 'tuple'`） | `cursors.py` 的 `_mogrify`/`executemany`/`callproc`、`connections.py` 的 `_tuple_literal`/`_set_literal` |
| `bytes/bytearray.strip/lstrip/rstrip` | **缺** | `cursors.py` 的 `q_values.rstrip()` |
| `bytes.ljust` | **缺** | 当前 MySQLdb 未用（`times.py` 用 str.ljust）；记录 |
| `bytearray.clear()` | **缺** | `cursors.py` 的 `_do_execute_many_multi` 的 `sql.clear()` |
| `frozenset` 可继承 | **缺**（`cannot inherit from builtin type 'frozenset'`；`set` 可继承） | `MySQLdb/__init__.py` 的 `class DBAPISet(frozenset)` |
| `array` 模块 | 可用（无 `ArrayType`） | `converters.py` 的 `try/except` 已覆盖 |
| `re` bytes、`Decimal` `format('f')`、`str.ljust`、`bytes.split/join/replace/find` | 可用 | `cursors.py`/`times.py`/`converters.py` |
| 类体自引用（`Y = X + 1`） | 可用（旧“局部赋值”坑已不在） | `connections.py` 类体 `Warning = Warning` |

### 8.2 两条路线

- **路线 A：补内核**（2026-12-04 用户曾选此项）：
  - `bytes %`：在 `src/vm/vm_arith.cpp` 的 `str_percent_format` 旁增加 bytes 版本（`%s/%b/%r/%a/%c/%d/%i/%u/%o/%x/%X/%e/%E/%f/%F/%g/%G/%%`、`#0- +`、宽度/精度/`*`、`%(name)s` mapping；右操作数 tuple/dict/单值；`%s` 要求 bytes-like）。按 CPython 3.15.2 生成 golden。
  - `bytes/bytearray` 的 `strip/lstrip/rstrip([chars])`：在 `src/runtime/methods_bytes_io.cpp` 用 `reg_method` 注册（同 `upper` 等），缺省 ASCII 空白集，返回同族类型；可顺带 `ljust/rjust/center`。
  - `bytearray.clear()`：同文件；有导出 `memoryview` 时按现有 bytearray 变长规则抛 `BufferError`。
  - `frozenset` 可继承：`src/core/obj_containers.cpp` / `src/runtime/rt_builtins.cpp` / `rt_class.cpp`（对齐 `set` 的 `BASETYPE` 与子类构造路径）；需回归搬迁 GC/IC。
  - 风险：引擎刚完成 Fiber/搬迁 GC/v11/v12 大改，四项均触碰热路径；须独立成阶段、各自配 CPython 对拍用例与 GC 压测。
- **路线 B：驱动内规避**（范围最小）：
  - `bytes %`：在 `MySQLdb/_compat.pyl` 写小助手 `_bytes_format(fmt, args)`（只覆盖 `%s/%d/%%` 与 mapping `%(name)s`，MySQLdb 实际只用这些），改写 `_mogrify`/`_tuple_literal` 等 4 处；
  - `bytes.rstrip`：`cursors.py` 改 `q_values = q_values.rstrip(b' \t\n\r')` 的等价切片或 `str` 层处理；
  - `bytearray.clear`：`del sql[:]`；
  - `DBAPISet(frozenset)`：照 `stdlib/db/drivers/mariadb/dbapi20.pyl` 的 `DbApiType` 组合实现（`==`/`!=`/`in`/迭代/`len`/哈希可用；`isinstance(x, frozenset)` 为 False，记已知差异）。
- **建议**：`frozenset` 用组合（已有先例、零内核风险）；`bytes %`/strip/clear 若追求通用兼容走路线 A（独立阶段），否则路线 B 可让驱动先落地。**实施前由用户拍板**。
- **2026-12-23 实施选择**：采用**路线 B**（驱动内规避），内核零改动——本轮以驱动落地为先；`_compat.pyl` 提供 `bytes_format`/`bytes_rstrip`，`cursors.pyl` 用 `del sql[:]`，`__init__.pyl` 的 `DBAPISet` 用组合类。路线 A 四项仍可后续单独补内核（届时删 `_compat` 并还原调用）。
- 路线 B 之外的移植适配（实测）：① 本仓 `re.Pattern.pattern` 是**方法**而非属性，`cursors.pyl` 改为用源码字符串常量分别编译 str/bytes 正则；② `int(bytes)` 不支持，converter 的 int 分支用 `int(v.decode('ascii'))`；③ 引擎的 `hash(DBAPISet 实例)` 走对象身份哈希（`__hash__()` 方法本身返回 frozenset 哈希），不影响 `==`/`in`。

---

## 9. 测试计划

编号以落盘时为准。**2026-12-23 实施时** suite 最大已到 878（877/878 被其他轮占用），实际落地如下：

- **驱动离线**：`tests/suite/879_mysqlclient_offline.pyl`（已入库，`suite 695 passed / 0 failed`）
  - 导入与 `_mysql.version_info` 校验、异常层级、常量抽查、`DBAPISet`、converters 纯函数、times 格式化、`_compat`、`_mysql.result` 的 converter 选择/行形状（tuple/dict/table.name）/describe/field_flags、假连接的游标层（mogrify/executemany/multi 回退/callproc/scroll/SSCursor）、连接参数校验、缺库或连不上时的异常类型。
- **联机（写好不跑）**：`tests/db/610–613`（需 `PYLUA_TEST_MYSQL`，URI 形式；辅助 `tests/db/mysqlclient_compliance.pyl`）
  - 610 基础 CRUD/fetch/游标变体；611 类型往返与参数绑定；612 事务与错误映射/多结果集；613 游标/批量 multi/callproc。已用 `pyluac` 做语法编译检查，`.out` 待真实服务器录制。
- **内核（未做，路线 A 备查）**：原计划的 877–879 编号已不适用；若后续补内核，另取编号并补 CPython 3.15.2 对拍 golden。
- **ABI 校验**：`tests/ext/mysqlclient_abi_check.c`（常量/选项）与 `mysqlclient_abi_proto.c`（`MysqlApi` 原型）已落盘并在开发机编译通过。

---

## 10. 构建与登记点

- `build.sh`：
  - `PIL_KNOWN` 增加 `_mysqlclient`；
  - 在 `_mariadb` 段之后新增 `if pil_want build/Lib/_mysqlclient.pil; then "$CXX" $PIL_CXXFLAGS -shared src/ext/mysqlclient/*.cpp ... -o build/Lib/_mysqlclient.pil; fi`（Windows 不链 libmariadb，POSIX 加 `-ldl -lpthread`）；
  - DLL/plugin 复制复用 `_mariadb` 段（`tools/mariadb-win/<arch>/` → `build/Lib`）；
  - 末尾产物回显加 `_mysqlclient.pil`。
- `CMakeLists.txt`：仿 `_mariadb` 加 `add_library(_mysqlclient MODULE ...)` + `pyl_ext_cxx(_mysqlclient)` + `PREFIX "" SUFFIX ".pil"` + POST_BUILD 拷贝 DLL/plugin（与 mariadb 一样标注 CMake 未实跑验证）。
- `tools/embed_stdlib.py`：`PACKAGES` 加 `"MySQLdb"`；`db` 已含 `db/drivers/mysqlclient`。核对 `sys.stdlib_module_names` 是否需要同步。
- `tests/ext/mysqlclient_abi_check.c` / `mysqlclient_abi_proto.c`（开发机手工编译，不进构建）。
- `.gitignore`：`tools/mariadb-win/` 已在忽略表（沿用）。

---

## 11. 验收门禁

1. 构建：`C:\Tools\Git\bin\bash.exe -lc "./build.sh release"`（必须 Git Bash 绝对路径，勿命中 WSL bash；全量重编前清 `stdlib/*.plc`，`PIL=all` 重建 `.pil`）。
2. `build/pylua.exe --test-suite tests/suite`、`build/tests.exe`、`tests/ext` 门禁。
3. `./build.sh apicheck` + suite；插件/内核相关套件叠加 `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 PYLUA_GC_GUARD=1`，搬迁相关加 `PYLUA_GC_MOVE_CHECK=1`。
4. `./build.sh check` 保持既有基线。
5. 手工：移走 `build/Lib/libmariadb.dll` 后 `import MySQLdb` 成功、`connect()` 抛 `OperationalError`；有库时 `_mysqlclient.available()==1`、`client_info()` 为 3.4.11。

---

## 12. 风险与已知差异

| 项 | 说明 |
|---|---|
| 不能直译 | 原生层为 C++ 重写；不承诺与 CPython C 扩展 ABI 互通 |
| 裸指针约束 | 所有权只走 RAII 属主，裸指针只作注明有效期的非拥有借用；禁止裸 `new/delete`、`malloc/free` 配对（§5.1.1） |
| 类型身份 | `_mysql.connection` 是脚本类（非 plugin 类型）；`__module__` 为 `db.drivers.mysqlclient.*`；`MySQLdb._mysql` 与驱动 `_mysql` 模块对象不同、实现同一 |
| `_get_native_connection` | 不提供，抛 `NotSupportedError` |
| `local_infile_dir` | MariaDB 库无 `MYSQL_OPT_LOAD_DATA_LOCAL_DIR`，抛 `NotSupportedError`（upstream 在 MariaDB 构建下同样） |
| `ssl_mode` | 映射到 `ssl_enforce`/`ssl_verify_server_cert` 近似；无 `MYSQL_OPT_SSL_MODE` |
| 缺库 | import 成功、`connect()` 抛 `OperationalError(2002)`（upstream 为 import 期 ImportError） |
| 错误文案 | 类映射与 `args=(errno,msg)` 对齐；消息文本随 libmariadb 版本变化 |
| 单 VM | 无 GIL/连接锁；upstream 的“另一线程在用”错误不会出现；长查询阻塞整个 VM（同步 API） |
| use_result | 非缓冲结果必须读尽/丢弃后才能发下一条命令；与 upstream 一致 |
| 字符集 | 列名/字符串解码在脚本层按连接编码；`escape_string(str)` 走 UTF-8（upstream 同） |
| 异步（Phase 2） | 非 upstream 扩展；Windows 仅 socket fd 且 fd 截为 int；取消即关连接（**本轮未实施**） |
| 语言缺口 | 已按 §8 路线 B 在驱动内规避（`_compat`/`del sql[:]`/`DBAPISet` 组合）；`bytes %` 等内核特性仍未补 |
| `DBAPISet` | 组合实现：`isinstance(x, frozenset)` 为 False；`hash(实例)` 走引擎对象身份哈希（`__hash__()` 方法返回 frozenset 哈希） |
| 错误模块名 | 原生层按 `db.drivers.mysqlclient._exceptions` 查找异常类（无论从 `MySQLdb` 还是驱动包导入都已在 `sys.modules`） |
| 旧文档 | `docs/MariaDB驱动设计.md` 仍写旧 ABI/C 文件/pin/longjmp，勿引用其实现描述；以 `docs/插件开发.md` 为准 |

---

## 13. 方案 2 立项摘要：原生句柄代理子类（后续 ABI，v13+）

- **需求**：让 `class Connection(_mysql.connection)` 的子类实例携带原生 payload、属性/方法/协议回落原生 hooks；原生方法可被 `Type.method(instance, ...)` 未绑定调用并校验 `self`；原生方法可被脚本子类覆写。
- **内核改动面**：`Instance` 载荷语义与构造路径（`__new__`/`__init__` 分发）、`pyl_obj_hooks` 增类型方法表/绑定描述符与 keepalive、全部协议分发点（getattr/setattr/call/iter/len/getitem/contains/repr）、GC 遍历/`mark_slots`/写屏障、IC 失效、VM 销毁、ABI 版本与槽位。
- **代价**：v5 起即列为“不做”；当前引擎（Fiber + 搬迁 GC + 句柄表）下改动面更大；即使做了，`_mysql.c` 仍不能编译，只省掉脚本包装层。
- **结论**：本轮不实施；需要时单独立项，先评估 `Instance` 载荷与搬迁 GC 的兼容性。

---

## 14. 未决事项

1. **异步 Phase 2**：尚未实施；待定路径为原生 `aio_watch_cb` + 脚本 `aio` 门面（与 redis 同构）或先 2a（脚本 `add_reader` 驱动 `nb_cont`）。
2. **联机基线**：`tests/db/610–613` 需 `PYLUA_TEST_MYSQL`（URI 形式，不进仓库）才能在真实服务器运行并录制 `.out`。
3. **路线 A 内核补齐**：`bytes %`/strip/clear/`frozenset` 继承本轮未补；如需通用兼容，另立阶段并配 CPython 对拍。
4. **已知差异收敛**：`DBAPISet` 组合（`isinstance(..., frozenset)`）、`ssl` 字典强制 SSL、`ssl_mode` 近似映射——按需再评估。

---

## 15. 实施记录（2026-12-23）

- **原生层**：`src/ext/mysqlclient/{mysqlclient_abi.h, mysqlclient_internal.h, mysqlclient_core.cpp, mysqlclient_conn.cpp, mysqlclient_result.cpp}` → `build/Lib/_mysqlclient.pil`；C++20、`-fexceptions -fno-rtti`、入口 `pyl_module__mysqlclient`；`ExtFail` + `pending` 非抛出错误；RAII 属主（`unique_ptr`/`vector`/`string`），仅非拥有借用裸指针；`temp_mark/temp_release` 控批量取行句柄。
- **脚本层**：`stdlib/db/drivers/mysqlclient/`（`__init__`/`_exceptions`/`release`/`times`/`constants/*`/`converters`/`connections`/`cursors`/`_mysql`/`_compat`）+ 顶层转发包 `stdlib/MySQLdb/`（逐子模块转发）。
- **构建/登记**：`build.sh`（`PIL_KNOWN` + `pil_want` 目标 + 产物回显）、`CMakeLists.txt`（`_mysqlclient` MODULE）、`tools/embed_stdlib.py`（`PACKAGES` 加 `"MySQLdb"`）。
- **测试**：`tests/suite/879_mysqlclient_offline.pyl/.out`；`tests/db/mysqlclient_compliance.pyl` + `610–613`（已语法编译，未跑）；`tests/ext/mysqlclient_abi_check.c` / `mysqlclient_abi_proto.c`（开发机编译通过，输出 `OK`）。
- **门禁结果**：`./build.sh release` OK；`--test-suite tests/suite` **695 passed / 0 failed**；`build/tests.exe` **36460 passed / 0 failed**；`./build.sh check` PASS（`ptr_hygiene` 告警已消）；ABI check/proto OK。
- **未做**：异步 Phase 2；路线 A 内核四项；联机基线录制；`CMake` 实跑（与 mariadb 轮同，未验证）。

下面给出一套可直接实施的分层功能测试方案。总体思路是：**先把 DB-API 2.0 契约测透，再把驱动差异隔离在驱动合规层，最后验证 ORM 协议（描述符/元类/Session）和真实 ORM 冒烟**；在线数据库测试与离线回归测试分离，避免因为服务器版本或网络导致回归套件不稳定。

---

## 1. 测试目标与边界

### 目标

1. **DB-API 2.0 公共层契约**：模块属性、异常层级、类型对象、Connection/Cursor 基类、参数风格、上下文管理、关闭后行为。
2. **驱动合规性**：`sqlite3`、`MySQLdb`、`mariadb`、`psycopg` 对 PEP 249 的主要接口一致，同时保留各驱动扩展（游标类型、异步连接、连接池、Row 工厂、COPY/NOTIFY、server cursor 等）。
3. **ORM 依赖的元编程协议**：通用描述符、`__set_name__`、`__init_subclass__`、元类、`__getattr__`/`__setattr__`、`__dict__` 稳定性、weakref、异常链、typing 注解、`contextvars`/asyncio 隔离。
4. **ORM 端到端冒烟**：声明式模型 → DDL → CRUD → 查询/关系 → 事务 → 身份映射 → 异常包装。
5. **健壮性**：多线程/多 VM、asyncio 并发、GC 搬迁/压力、连接/游标生命周期、错误恢复。
6. **性能门禁**：普通属性不退化，描述符/模型类属性热路径达到目标。

### 明确不测 / 不承诺

按现有设计口径，不应把以下能力写成必须通过的用例：

- pickle / 通用 `__reduce__`；
- 完整 `__slots__` 语义；
- `__bases__` 赋值、完整 `__getattribute__` 边缘语义（若当前仅部分支持，按能力矩阵注明）；
- `__prepare__`、完整 `__dir__` 覆写；
- SQLite 聚合/窗口/UDF 之外的 collation、authorizer、progress、trace、backup、iterdump、interrupt；
- CPython 逐字节行为一致——只要求**主要接口兼容**，行为差异记录到已知问题/偏差表。

对这些项建议写“明确的失败/不支持行为”测试（抛清晰异常或跳过），避免静默行为。

---

## 2. 分层测试体系

```text
L0 静态/构建门禁
   └─ build.sh check、release/apicheck 构建、tests.exe

L1 DB-API 2.0 公共层（纯脚本，不依赖数据库）
   └─ tests/suite/588_dbapi_core.pyl、594/595 扩展层

L2 驱动合规层
   ├─ 离线：SQLite 内存库 + fake/offline 驱动测试
   └─ 在线：MySQL/MariaDB/PostgreSQL/Redis（env 门控，输出现场断言）

L3 ORM 协议/元编程层
   └─ 描述符、__set_name__、元类、weakref、contextvars、asyncio、
      typing、异常链、__dict__/shape 物化

L4 ORM 功能集成层
   └─ mini-ORM：Model/Session/QuerySet/事务/关系/身份映射

L5 真实 ORM 冒烟层
   └─ SQLAlchemy 最小子集、Django 最小 app（纯脚本路径）

L6 健壮性/性能层
   └─ 多线程/多 VM 并发、asyncio gather、GC_STRESS/MOVE_CHECK、
      描述符 IC 失效、基准门槛
```

---

## 3. 现有测试资产盘点

| 已有文件/用例                             | 当前覆盖                                                     |
| ----------------------------------------- | ------------------------------------------------------------ |
| `tests/orm/orm_smoke.pyl`                 | 描述符读写删、`__set_name__`、Manager/QuerySet、cached_property、`__getattr__`、weakref identity map、异常 `from`、`object.__setattr__`、动态类字典、`type()` 建类、typing |
| `tests/orm/orm_db_smoke.pyl`              | mini-ORM + SQLite：声明式列描述符、Session、flush/query、identity map、CRUD、事务回滚、错误映射 |
| `tests/orm/orm_env_smoke.pyl`             | contextvars、asyncio Task 隔离/Lock/Event/Queue、threading 占位兼容 |
| `tests/suite/588_dbapi_core.pyl`          | DB-API 模块属性、异常层级、类型对象、ConnectionBase/CursorBase |
| `tests/suite/589–592`                     | sqlite3 基础 CRUD/参数/事务/错误/Row/extras                  |
| `tests/suite/594–595`                     | `dbapi.ext`、`dbapi.ext_conn`（Row/Transaction/Timeout/RetryPolicy） |
| `tests/suite/688/691/722/735/739/748`     | sqlite 绑定/关闭/错误/ORM 支撑面/UDF/转换器/重入守卫         |
| `tests/suite/733/736/738/785/885`         | 描述符协议、描述符 IC 失效、P4 统一三件套、负缓存失效、描述符快路径 |
| `tests/suite/596/603/604/689/695/696/879` | MariaDB/psycopg/mysqlclient 离线接口与选项                   |
| `tests/db/test_*.pyl`                     | Redis/PostgreSQL/MariaDB/MySQL 在线常见操作 + 并发；SQLite 单文件测试 |
| `tests/db/597–613`                        | 旧版联机 DB-API 兼容用例                                     |

**当前缺口**（建议作为本方案第一优先补齐）：

1. 真实 SQLAlchemy / Django 最小冒烟尚未落地（现只有 mini-ORM）。
2. 跨驱动 DB-API 一致性矩阵未系统化（目前是分散的驱动用例）。
3. ORM 功能层缺少“关系/延迟加载/级联/savepoint/会话生命周期/异常包装”的完整场景。
4. 在线驱动缺少统一的参数化/事务/错误/游标一致性断言模板。
5. 并发与 GC 压力下 ORM/描述符/Session 的专项用例不足。

---

## 4. 功能测试矩阵

### 4.1 L1：DB-API 2.0 公共层测试

用例以 `tests/suite/588` 为核心扩展，纯脚本执行，不依赖 `_sqlite3.pil`。

| 组             | 必测点                                                       |
| -------------- | ------------------------------------------------------------ |
| 模块属性       | `apilevel == "2.0"`、`threadsafety`、`paramstyle`、`DEFAULT_PARAMSTYLE`、`check_paramstyle` 对 5 种风格的校验 |
| 异常层级       | `Warning/Error/InterfaceError/DatabaseError/DataError/OperationalError/IntegrityError/InternalError/ProgrammingError/NotSupportedError` 继承关系；驱动异常与 `db.dbapi` 同一对象；`Connection` 上异常别名一致 |
| 类型对象       | `STRING/BINARY/NUMBER/DATETIME/ROWID` 比较行为；`Date/Time/Timestamp/*FromTicks/Binary` 构造器 |
| ConnectionBase | 默认属性、`cursor/commit/rollback/close` 默认 `NotSupportedError`、`execute/executemany` 快捷方式、`__enter__/__exit__` 提交/回滚/不吞异常 |
| CursorBase     | `arraysize`、`fetchone/fetchmany/fetchall` 默认形状、`arraysize=0/负值/大于剩余行`、迭代器 `StopIteration`、`row_factory(cursor, row)`、`setinputsizes/setoutputsize` 空实现、`close` 幂等 |
| 参数风格工具   | qmark/numeric/named/format/pyformat 常量与校验               |
| 扩展层         | `dbapi.ext` 的 RowBase/TransactionBase/SavepointBase/ConnectionPoolBase/Description/Adapter/TypeRegistry/ErrorInfo/IsolationLevel/DriverInfo/PreparedStatementBase/Async* 形状与默认 `NotSupportedError` |
| 连接管理扩展   | `Timeout` 剩余/过期/异常；`RetryPolicy` 退避、重试/耗尽/不可重试 |

**断言方式**：纯返回值与异常类名，适合 `.out` 基准。

---

### 4.2 L2：驱动合规层测试

#### （1）SQLite 离线矩阵（主力，CI 必跑）

在 `tests/db/test_sqlite.pyl` 与 `tests/suite/589–592/688/691/722/735/739/748` 基础上补齐：

| 维度           | 用例                                                         |
| -------------- | ------------------------------------------------------------ |
| 连接           | `:memory:` / 文件 / `uri=True` / `timeout` / `detect_types` / `factory` / `autocommit` 三态 / `isolation_level` 合法与非法值 / 非法路径报错 |
| DDL/CRUD       | 建表/索引/视图/触发器；INSERT/UPDATE/DELETE/SELECT；`lastrowid`、`rowcount`、`total_changes`；聚合/GROUP BY/JOIN/子查询/EXISTS；UPSERT、`RETURNING`、`INSERT OR IGNORE` |
| 参数绑定       | `?`、`?NNN`、`:name`、`@name`、`$name`；list/tuple/dict；None/空串/0/NaN；绑定数量/类型错误；参数化防注入 |
| 类型往返       | NULL、bool、int64 边界及溢出、float、str（含中文/emoji/NUL）、bytes/bytearray/memoryview、date/time/datetime（默认 adapter + `PARSE_DECLTYPES`/`PARSE_COLNAMES`）、`register_adapter`/`register_converter`、`text_factory` |
| 游标/行        | `fetchone/many/all`、迭代、`arraysize`、`description` 7 元组、`rowcount=-1` 场景、tuple/Row/dict 自定义 factory、游标关闭/重复关闭、连接关闭级联关闭游标 |
| 事务           | 隐式 `BEGIN`、`commit/rollback`、空事务、with 上下文成功/异常回滚、`autocommit=True/False`、`isolation_level=None/DEFERRED/IMMEDIATE/EXCLUSIVE`、保存点 SQL（`SAVEPOINT/RELEASE/ROLLBACK TO`）、失败后连接恢复 |
| 错误           | 语法/缺表/缺列 `OperationalError`；PK/UNIQUE/NOT NULL/CHECK/FOREIGN KEY `IntegrityError`；多语句/错误参数 `ProgrammingError`；错误码/错误名属性；错误后继续复用连接；关闭对象报错 |
| 扩展能力       | `create_function`（固定参数、`-1` 变参、`deterministic`、返回 None/bytes/float、抛异常→`OperationalError`）、`register_converter`、`Binary`、`complete_statement`、`executescript`、`total_changes`、`in_transaction` |
| 文件与生命周期 | 未提交 close 回滚、重开持久化、WAL 文件库、多连接读写、GC/关闭/悬挂引用、连接先于游标释放 |

#### （2）MySQL / MariaDB / PostgreSQL 驱动矩阵

复用/扩展现有 `tests/db/test_*_online.pyl`（env 门控），统一成同一套“合规断言模板”：

- 模块属性/连接属性（版本、编码、字符集、adapter 列表）；
- 参数风格：MySQLdb `%s`/`%(name)s`，mariadb `?` / `%s` 约束，psycopg `%s` / `%(name)s` / `%b`；
- 游标：普通/Dict/SSCursor/prepared/unbuffered/server cursor/stream；
- 类型往返：int/bigint/Decimal/bytes/str/date/time/datetime/timedelta/JSON/UUID/数组/范围；
- 事务：autocommit、commit/rollback、savepoints、隔离级别、失败后恢复；
- 错误映射：`errno/sqlstate/diag/pgresult`、异常类与 `db.dbapi` 身份一致、认证/连接失败；
- 异步驱动：psycopg `AsyncConnection` + gather、mariadb `AsyncConnection` / `asyncConnect` / async pool；
- 连接池/重连/超时/关闭幂等/游标生命周期；
- 在线输出只打印确定值（布尔、类型名、计数、规范化结果），不打印服务器版本/端口/时间戳；表/键按前缀清理。

#### （3）Redis

DB-API 2.0 不覆盖 Redis，但保留现有 `tests/db/test_redis_online.pyl` 与 suite 803–823：连接/认证、数据结构、Pipeline/事务、Lua、Streams、异步并发、多线程独立 VM。PubSub 按服务器 ACL 返回 `NOPERM` 时跳过并输出提示，不当作失败。

---

### 4.3 L3：ORM 协议/元编程层测试

对应 `tests/orm/orm_smoke.pyl` 与 suite 733/736/738/785/885，建议按矩阵补全：

| 组           | 用例                                                         |
| ------------ | ------------------------------------------------------------ |
| 描述符读     | 数据描述符 / 非数据描述符 × 实例字典有/无 × 类访问 `C.x` × `super().x` × 三参 `getattr(obj, name, default)` × 元类描述符 |
| 描述符写/删  | `__set__`/`__delete__` 成对或只实现一个；无 `__set__` 时 `AttributeError`；异常传播；`__set_name__` 抛错建类失败；类字典动态增删描述符后的缓存/负缓存失效；基类后加描述符 |
| 建类流水线   | `__set_name__` 调用顺序（类字典顺序）、继承不重调、`type(name,bases,dict)` 路径、元类路径、`__init_subclass__` 与 `__set_name__` 次序、关键字透传、`super().__init_subclass__` |
| 对象协议     | `object.__setattr__` / `object.__delattr__` 绕过自定义钩子但仍执行数据描述符；`__getattribute__` 显式调用；`__class__` 读取/赋值限制 |
| 存储契约     | 实例 `__dict__` 身份稳定；写透/删除互通；shape → dict 物化；`TF_MODEL_LIKE` 模型类直接 dict 模式；同名描述符不写槽 |
| weakref/身份 | 普通实例 weakref、`WeakValueDictionary` identity map、对象回收后清除、`weakref.finalize` 顺序/异常安全 |
| 异常/上下文  | `raise ... from`、`args`、`__cause__`/`__context__`、包装 DB-API 错误为 ORM 错误 |
| typing/注解  | `get_type_hints`、`Annotated`、`get_origin/get_args`、前向引用/继承注解；与声明式字段元数据协作 |
| 运行环境     | `contextvars` 同步/复制/协程隔离；asyncio `Task/Lock/Event/Queue/gather/wait_for`；`threading` 占位边界（不误用做真实互斥） |
| 标准库协作   | `functools.cached_property`、`dataclasses`、`copy/deepcopy` 的 `__getstate__`/`__setstate__` 边界（不做 pickle） |

**GC/重入专项**：
- 描述符 `__get__/__set__/__delete__` 内部触发 `gc.collect()`，验证不悬挂；
- `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1`、`PYLUA_GC_MOVE_CHECK=1`、apicheck 构建；
- 类字典动态修改与描述符缓存迭代期间并发（单 VM 重入）安全性；
- 关闭连接/游标与 GC 同时发生。

---

### 4.4 L4：ORM 功能集成层测试（mini-ORM）

在 `tests/orm/orm_db_smoke.pyl` 基础上扩展成完整功能场景：

| 场景        | 测试内容                                                     |
| ----------- | ------------------------------------------------------------ |
| 声明式模型  | Column/关系字段描述符、默认值、类型注解、表名映射、抽象基类、单表继承/字段覆盖、`__set_name__` 自动收集列 |
| Schema      | `create_all`/`drop_all`、主键/唯一/非空/外键/索引、DDL 幂等  |
| CRUD        | 单条/批量插入、lastrowid 回填、查询/过滤/排序/分页、更新部分字段、删除、行数统计 |
| 事务/会话   | Session `add/flush/commit/rollback/close`、`with session` 异常回滚、嵌套事务/savepoint、失败后会话继续可用、会话关闭后操作报错 |
| 身份映射    | 同一主键查询返回同一对象；对象回收后 identity map 移除；跨会话不共享对象；detached 实例行为 |
| 关系/查询   | one-to-many / many-to-one（JOIN 查询）、外键约束、按关系过滤、聚合/子查询、`QuerySet` 链式 filter/order/limit/get（0/1/多结果错误） |
| 脏跟踪/UoW  | 描述符赋值置 dirty、flush 生成 UPDATE/INSERT、无变化不写库、回滚丢弃变更 |
| 错误包装    | 唯一冲突/非空/语法错误从 DB-API 转为 ORM 异常，保留 `__cause__`、sqlstate/errno；错误后事务状态明确 |
| 异步/多环境 | asyncio Session（配合 psycopg/mariadb async 驱动）、每线程/每 VM 独立连接与会话、SQLite 文件并发 |

---

### 4.5 L5：真实 ORM 冒烟层

按 `ORM兼容架构设计.md §9.3`，在 `tests/orm/` 增加最小可用冒烟脚本，**只走纯脚本路径，不引入 C 加速扩展**：

#### SQLAlchemy 最小冒烟（`orm_sqlalchemy_smoke.pyl`）

- `create_engine("sqlite://")` / `sqlite:///file.db`；
- `MetaData()`、`Table/Column`、`create_all/drop_all`；
- 2.0 声明式：`DeclarativeBase`、`Mapped`/`mapped_column`（验证 typing 注解与描述符）；
- `Session`：`add`/`flush`/`commit`/`rollback`/`close`、identity map 同对象、`expire`/refresh；
- CRUD：`session.get`、`select(Model).where(...)`、`session.execute`、`update/delete`；
- relationship：一对多/多对一、JOIN 查询；
- 事务：异常回滚、嵌套 savepoint；
- 通过 `engine.raw_connection()` 验证 DB-API 工厂/游标/行工厂与驱动协作；
- 输出 `PASS/FAIL/SKIP` 清单，不输出随机 SQL/版本号；被缺失 stdlib 卡住时记录缺口。

#### Django 最小冒烟（`orm_django_smoke.pyl`）

- `DatabaseWrapper`（sqlite backend）连接、`cursor/commit/rollback`；
- 最小 app 的 `Model` 定义与 `Model.objects.create/get/filter/update/delete`；
- `migrate`/`SchemaEditor` 最小建表；
- `transaction.atomic`、异常回滚、嵌套 savepoint；
- `select_related`/JOIN；
- 缺失能力输出能力矩阵缺口，不改驱动打补丁。

> 必须保持“真实库缺什么就登记到兼容矩阵”，不要把 ORM 冒烟失败转嫁给引擎临时补丁。

---

### 4.6 L6：并发、GC 与性能测试

#### 并发

| 场景                  | 做法                                                         |
| --------------------- | ------------------------------------------------------------ |
| 多 OS 线程（独立 VM） | `threads.spawn` 每线程独立连接/会话，检查无共享堆对象、计数/行数精确、无连接串用；SQLite 文件库用 WAL + timeout；MySQL/MariaDB/PostgreSQL 用 InnoDB 行锁计数器（已有在线用例模式） |
| 单 VM asyncio         | psycopg `AsyncConnection`/mariadb `AsyncConnection`/redis async 各用独立连接，`gather` 并发写；验证同连接命令串行化与跨连接并发结果 |
| 连接池                | 池上限、等待/超时、归还、关闭后再获取报错、嵌套借用          |
| 事务隔离              | 两个连接同时更新同一行/尝试重复键，验证锁等待/回滚/错误恢复  |
| 上下文隔离            | asyncio Task 间 `contextvars` 隔离；不同 VM 不共享会话上下文 |

#### GC/生命周期

- 连接、游标、Row、Session、identity map 的 GC/析构顺序；
- `close()` 幂等、连接关闭自动关闭游标、未提交事务回滚；
- UDF/描述符/`__set_name__` 回调期间触发 GC；
- `PYLUA_GC_STRESS=1`、`PYLUA_GC_POISON=1`、`PYLUA_GC_MOVE_CHECK=1`、`build.sh apicheck` 定点跑；
- `build.sh check` 静态门禁。

#### 性能门槛

按架构设计 §10：

- 普通属性读写回归 ≤1%；
- 声明式描述符属性读写 ≤1.3×普通属性（IC 开启）；
- 建类（含 `__set_name__` 扫描）回归 ≤5%；
- 模型 CRUD 热路径基线平缓；
- 异常构造/`raise from` 不退化；
- 用 `PYLUA_NO_DESCR_IC=1` 等回退开关做 A/B，对比命中率/debug 计数器。

---

## 5. 测试组织与运行方式

### 建议目录

```text
tests/orm/
  orm_smoke.pyl                 # 协议冒烟（已有，继续扩充）
  orm_db_smoke.pyl              # mini-ORM + SQLite（已有，继续扩充）
  orm_env_smoke.pyl             # contextvars/asyncio（已有）
  orm_functional_relations.pyl  # 新增：关系/级联/JOIN/QuerySet
  orm_functional_session.pyl    # 新增：会话生命周期/savepoint/错误包装
  orm_gc_lifetime.pyl           # 新增：GC/weakref/close 顺序
  orm_sqlalchemy_smoke.pyl      # 新增：SQLAlchemy 最小冒烟
  orm_django_smoke.pyl          # 新增：Django 最小冒烟

tests/suite/                    # 确定性回归 + .out 基准
  588–595（已有）               # DB-API 公共层/扩展
  589–592/688/691/722/735/739/748（已有） # SQLite
  733/736/738/785/885（已有）   # 描述符协议/IC
  <新增编号>_dbapi_*.pyl        # 跨驱动离线契约/回归点
  <新增编号>_descr_*.pyl        # 描述符边缘回归

tests/db/                       # 在线/本地文件测试（断言式，不录 .out）
  test_sqlite.pyl               # 已有
  test_redis_online.pyl         # 已有
  test_postgresql_online.pyl    # 已有
  test_mariadb_online.pyl       # 已有
  test_mysql_online.pyl         # 已有
```

### 运行门禁

```bash
# 构建与静态门禁
./build.sh check

# C++ 内核
./build/tests.exe

# 确定性回归
./build/pylua --test-suite tests/suite

# ORM 协议/功能/环境冒烟
./build/pylua tests/orm/orm_smoke.pyl
./build/pylua tests/orm/orm_db_smoke.pyl
./build/pylua tests/orm/orm_env_smoke.pyl
./build/pylua tests/orm/orm_functional_session.pyl
./build/pylua tests/orm/orm_functional_relations.pyl

# 本地 SQLite
./build/pylua tests/db/test_sqlite.pyl

# 在线数据库（未设环境变量则 skip/退出）
PYLUA_TEST_MYSQL='mysql://lgytest:pass@host:3306/lgytest' \
PYLUA_TEST_MARIADB='mariadb://lgytest:pass@host:3306/lgytest' \
PYLUA_TEST_POSTGRES='postgresql://lgytest:pass@host:5432/lgytest' \
PYLUA_TEST_REDIS='redis://:pass@host:6379/0' \
  ./build/pylua tests/db/test_mariadb_online.pyl
# 其余在线文件同理

# 内存/GC 压力（改动描述符、根管理、驱动生命周期时）
PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 ./build/pylua tests/db/test_sqlite.pyl
./build.sh apicheck && PYLUA_GC_MOVE_CHECK=1 ./build/pylua --test-suite tests/suite
```

---

## 6. 优先级与验收标准

### P0（必须先绿）

- DB-API 公共层全量契约（588 + 扩展）；
- SQLite 常见操作/参数/事务/错误/生命周期（`test_sqlite.pyl` + 589–592 等）；
- 描述符协议、`__set_name__`、`__dict__` 契约、`object.__setattr__`、weakref identity map；
- mini-ORM 声明式模型 + CRUD + Session commit/rollback + 错误包装；
- 现有 `orm_smoke`/`orm_db_smoke`/`orm_env_smoke` 全 PASS。

### P1（主要兼容目标）

- MySQL/MariaDB/PostgreSQL 在线合规矩阵（连接/类型/游标/事务/错误/异步/池/并发）；
- 真实 SQLAlchemy/Django 最小冒烟（至少 SQLite 纯脚本路径）；
- 关系查询/级联/嵌套事务/savepoint/错误后恢复；
- 多线程/多 VM + asyncio 并发；
- `PYLUA_GC_STRESS/MOVE_CHECK` 下全绿；
- 性能基准达标。

### P2（进阶与稳定性）

- SQLite 进阶回调（aggregate/window/collation/authorizer/progress/trace/backup/iterdump/interrupt，按实现状态逐步纳入或标记不支持）；
- SQLAlchemy 高级特性（eager loading、events、迁移）；Django migrate/多 app；
- 大规模 DDL/行数性能基线；
- 崩溃/损坏库/断网重连等异常场景。

### 通过标准

- 所有 P0/P1 用例 PASS；在线用例在对应环境变量设置时 PASS、未设置时明确 SKIP（非失败）；
- `.out` 基线完全一致（确定性输出）；
- `build.sh check`、`tests.exe`、`tests/suite` 零失败；
- GC/apicheck 压力无崩溃/无断言失败/无悬垂；
- 真实 ORM 冒烟输出兼容矩阵：**PASS / FAIL / 已知缺口** 三类清楚记录，失败项必须能定位到具体协议/DB-API 缺口；
- 性能回归不超过既定门槛，回退开关可验证降级仍语义正确。

这套方案可以增量落地：优先把 L1/L2/SQLite 与 L3/L4（mini-ORM）补成完整回归，再推进真实 ORM 冒烟与跨数据库在线矩阵。
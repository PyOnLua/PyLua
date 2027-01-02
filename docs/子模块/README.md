# 内置模块与标准库子模块文档索引

本目录按“一个模块/主题一个文档”组织，收录 PyOnLua 内置原生模块、原生内核 + 脚本前端、外置 `.pil` 前端，以及纯脚本标准库工具、数据库驱动、并发/异步/测试/调试等专题文档的**设计定位、接口、使用示例与限制**。

> 口径说明：
> - 原生模块指由 VM 原生注册（`vm_bootstrap` / `rt_lazy_register_native_module`）的 C++ 模块与内核，以及由它们提供底座的同名脚本前端。
> - 纯脚本标准库工具与专题（如 `asyncio`、`executor`、`logging`、`unittest`、`typing`、`socket`/`ssl`、数据库驱动等）的独立文档也收录于本目录 §1.5；未单独展开的纯脚本标准库统一见[标准库说明](../标准库说明.md)与[文档总索引](../README.md)。
> - 外置 `.pil` 插件（`ctypes`、`_socket`、`_sqlite3`、`_redis` 等）属于扩展层；`_base64`、`_csv` 虽以 `.pil` 形式随构建产出，但属于内置标准库的原生内核，故一并收录；`ctypes`、`hashlib`、`aes_gcm_siv`、`complex`/`cmath`、`expat`、`sqlite3` 作为外置 `.pil` 前端按子模块文档组织，收录于 §1.4；数据库驱动使用说明收录于 §1.5。
> - 示例在 `build/pylua.exe` 上实跑验证；不同构建配置（如缺 `.pil`、裸 VM、`PYLUA_NO_PRELUDE=1`）可能导致个别模块不可用，见各文档“限制”一节。

## 1. 模块清单

### 1.1 公开原生模块

| 文档 | 导入名 | 原生实现 | 说明 |
|---|---|---|---|
| [math](math.md) | `math` | `src/runtime/stdlib_math.cpp` | 实数数学函数与常量 |
| [sys](sys.md) | `sys` | `src/runtime/stdlib_sys.cpp` + `monitoring.cpp` | 解释器元信息、路径、模块表、递归/帧接口 |
| [gc](gc.md) | `gc` | `src/core/gc.cpp` + `stdlib_sys.cpp` | 分代 GC 控制、统计与压力开关 |
| [serialize](serialize_序列化.md) | `serialize` | `src/core/serialize.cpp` | v4 二进制对象序列化 |
| [weakref](weakref_弱引用.md) | `weakref` | `src/core/gc.cpp` + `stdlib_sys.cpp` | 弱引用、弱键/弱值字典与 finalize |
| [zlib](zlib.md) | `zlib` | `src/runtime/zlib_mod.cpp` | miniz 压缩、解压与校验和 |
| [array](array.md) | `array` | `src/runtime/array_mod.cpp` | 连续原生数值数组 |
| [builtins](builtins.md) | `builtins` | `src/runtime/prelude.cpp` / `rt_lifecycle.cpp` | 内建命名空间模块（`vm.builtins` 的模块视图） |
| [loadlib](loadlib.md) | 内建函数 `loadlib`（不可 import） | `src/runtime/loadlib.cpp` + `src/core/dylib.cpp` | `.pil` 动态插件装载、ABI 校验、入口包装与 `import` 集成 |

### 1.2 原生内核 + 脚本前端

| 文档 | 原生内核 | 脚本前端 | 说明 |
|---|---|---|---|
| [time](time.md) | `_time` | `time` | 系统时钟、`struct_time`、`strftime`/`strptime`/`asctime`/`ctime` |
| [json](json.md) | `_json` | `json` | yyjson 编解码 + 流式/钩子前端 |
| [os](os.md) | `_os` | `os` | 系统调用、环境变量、fd 与路径底座 |
| [subprocess](subprocess.md) | `__sub_spawn`（`stdlib_os.cpp` 内建原语） | `subprocess` | 同步子进程执行、stdout/stderr 捕获、`run`/`Popen`/`check_output`/`getoutput`/`getstatusoutput`；恒 shell 执行，无 stdin/timeout/实时流 |
| [random](random.md) | `_random` | `random` | xorshift64* 内核 + 分布函数前端 |
| [re](re_正则表达式.md) | `_re` | `re` | 回溯正则引擎 + 编译缓存前端 |
| [decimal](decimal.md) | `_decimal` | `decimal` | libmpdec 十进制运算 + 异常/格式前端 |
| [base64](base64.md) | `_base64`（`.pil`） | `base64` | RFC 4648 / Ascii85 编解码 |
| [csv](csv.md) | `_csv`（`.pil`） | `csv` | CSV 状态机 + 方言/字典读写前端 |
| [locale](locale.md) | `_locale` | `locale` | 系统首选编码 |
| [functools](functools.md) | `_functools`（`reduce` / `partial` / `cmp_to_key` / `lru_cache`） | `functools`（`lru_cache` / `cache` / `wraps` / `total_ordering` / `singledispatch` / `cached_property`） | 函数归约、偏函数、LRU 缓存、元数据复制、比较补全、单分派与属性缓存 |
| [collections](collections.md) | `_collections`（`deque` / `defaultdict` / 计数原语） | `collections`（`Counter` / `namedtuple` / `OrderedDict` / `ChainMap` / `abc`） | 双端队列、默认字典、计数器、命名元组、链式映射、有序字典与 `collections.abc` |
| [contextlib](contextlib.md) | —（纯脚本标准库工具） | `contextlib` | `@contextmanager`、`suppress`/`closing`/`nullcontext`/`aclosing`、`ExitStack`、`redirect_*`/`chdir`、`ContextDecorator` |
| [shutil](shutil.md) | —（纯脚本标准库工具） | `shutil` | 文件/目录复制、目录树复制、移动、递归删除、`which` 与终端尺寸占位；无归档/`disk_usage`/`chown`，符号链接复制为内容复制 |
| [statistics](statistics.md) | —（纯脚本标准库工具） | `statistics` | 均值/中位数/众数/方差/标准差/协方差/相关/线性回归/分位数；无 `NormalDist`/`kde`，方差类为 float 两遍算法 |
| [sched](sched.md) | —（纯脚本标准库工具；Fiber 路径用 `greenthread`/`fiber`） | `sched` | 经典事件调度器 `scheduler` + 6/5 字段 crontab `CronExpression` + `FiberScheduler`/`CronScheduler` 协作式定时任务；无 RLock、单线程语义 |
| [cProfile](cProfile.md) | `_cProfile` | `cProfile` + `pstats` | 安全点采样剖析器 |
| [io](io.md) | `_io` | `io` | `StringIO` / `BytesIO` 原生缓冲 |
| [binascii](binascii.md) | `_binascii` | `binascii` | hex / quoted-printable 热路径与二进制转换 |
| [codecs](codecs.md) | 核心 `src/core/codec.cpp`（无 `_codecs` 模块） | `codecs` | 字符编码转换、错误处理、`CodecInfo`/`lookup`/`codecs.open` |
| [setuptools](setuptools.md) | —（纯脚本工具） | `setuptools` | C 扩展构建子集：编译器探测、编译 `.pil`、mtime 增量、`build_ext --inplace` |
| [xml](xml.md) | `pyexpat`（`.pil`，vendored expat） | `xml.etree` / `xml.dom` / `xml.parsers` | ElementTree / minidom / expat 上层（纯脚本；SAX 未移植；依赖外置 `pyexpat.pil`） |
| [http](http.md) | `_socket` / `_ssl`（`.pil`，经 `socket`/`ssl` 前端） | `http`（`client` / `server` / `cookies` / `cookiejar`） | HTTP/1.1 客户端/服务端、Cookie、HTTPS；纯脚本上层，依赖外置 `_socket.pil`/`_ssl.pil` |
| [email](email.md) | —（纯脚本标准库包；编码路径使用 `base64`/`quopri`） | `email`（`message` / `parser` / `policy` / `mime` / `header` 等） | 邮件消息解析/生成、MIME、策略与头部工具；编码路径依赖外置 `_base64.pil`，embed 未内嵌 |
| [urllib](urllib.md) | `http.client`（经 `http` 包；`_socket`/`_ssl` `.pil`） | `urllib`（`parse` / `request` / `response` / `error` / `robotparser`） | URL 解析与请求、重定向/代理/Cookie 处理器、`file:`/`data:`、robots.txt；纯脚本，网络路径依赖外置 `.pil` |
| [html](html.md) | —（纯脚本标准库包） | `html`（`escape` / `unescape` / `HTMLParser` / `entities`） | HTML 转义/反转义、HTML5 实体表与事件驱动解析器；纯脚本，embed 未内嵌 |
| [datetime](datetime.md) | `_datetime` | `datetime` | `date`/`time`/`datetime`/`timedelta`/`timezone`、ISO/`strftime`/`strptime`、算术与时区 |
| [bisect](bisect.md) | `_bisect` | `bisect` | 二分查找与有序插入 |
| [heapq](heapq.md) | `_heapq` | `heapq` | 原地堆与有界 Top-N |
| [struct](struct.md) | `_struct` | `struct` | 二进制打包/解包；原生格式解析/16 槽线程局部缓存 + 脚本 `Struct`/`pack_into`/`iter_unpack`/`error` 包装 |
| [itertools](itertools.md) | `_itertools`（惰性注册） | `itertools`（无限 / 组合 / 过滤 / 分组 / 并行迭代） | 无限序列、切片、累积、排列/组合/笛卡尔积、`groupby`/`tee`/`batched` 等；原生快路径 + 脚本生成器 |
| [thread_shared](thread_shared.md) | `_thread_shared` | `thread_shared` | 进程内共享内存、队列、映射与同步原语 |
| [blocking](blocking.md) | `_blocking` | `blocking` | 阻塞 Worker 池与 Future 适配 |

### 1.3 纯原生内部模块 / 类型底座

| 文档 | 导入名 | 实现 | 说明 |
|---|---|---|---|
| [_cachestore](cachestore_内置缓存注解.md) | `_cachestore` | `src/runtime/cachestore_mod.cpp` | `cache` 装饰器前端的 LRU/TTL 存储内核 |
| [fiber](fiber.md) | `fiber` | `src/runtime/fiber_mod.cpp` | 用户态 Fiber、调度器、等待队列与事件内核 |
| [bigint](bigint.md) | —（无导入名） | `src/core/bigint.cpp` | 任意精度整数子系统（`int48` → `Int64` → `BigInt` 自动升级/规范化，非可 import 模块） |

### 1.4 外置 `.pil` 插件前端

| 文档 | 原生插件 | 脚本前端 | 说明 |
|---|---|---|---|
| [ctypes](ctypes.md) | `_ctypes`（`.pil`，libffi 3.4.8） | `ctypes` | C 动态库调用、结构体/联合体/数组/指针、回调 |
| [hashlib](hashlib.md) | `_hashlib`（`.pil`，内置哈希 + 可选 OpenSSL EVP） | `hashlib` | MD5/SHA1/SHA224/SHA256/SHA384/SHA512 与 PBKDF2 |
| [expat](expat.md) | `pyexpat`（`.pil`，vendored expat） | `xml.parsers.expat` | Expat XML 解析器（事件回调、命名空间、DTD） |
| [aes_gcm_siv](aes_gcm_siv.md) | `_aes_gcm_siv`（`.pil`） | `aes_gcm_siv` | RFC 8452 AES-GCM-SIV AEAD（key 16/32、nonce 12、tag 16） |
| [complex / cmath](complex.md) | `_complex`（`.pil`） | `complex` / `cmath` | 复数类型（脚本类）与复数数学函数 |
| [sqlite3](sqlite3.md) | `_sqlite3`（`.pil`，动态加载系统 SQLite） | `sqlite3`（`db.drivers.sqlite3`） | DB-API 2.0 SQLite 驱动（qmark/命名占位符、事务、Row、转换器、UDF） |
| [fibersocket](fibersocket.md) | `_fibersocket`（`.pil`，ABI v13） | `fibersocket` | Fiber 协作非阻塞 socket（GreenThread `fiber._io_wait` 等待；缓冲区零拷贝/容器直通/对象协议钩子；TCP/UDP/地址解析） |
| [dbm](dbm模块设计及使用说明.md) | `_gdbm` / `_dbm`（`.pil`，运行期动态加载系统 libgdbm / libgdbm_compat） | `dbm`（门面）+ `dbm.sqlite3`/`dbm.dumb`（纯脚本）+ `dbm.gnu`/`dbm.ndbm`（转发） | 键值数据库门面与四后端：`open`/`whichdb`/`error`；sqlite3/dumb 纯脚本，gnu/ndbm 原生动态加载；`whichdb` 魔数判定与 CPython 双向格式互通；`shelve` 未移植 |

### 1.5 使用说明、专题与数据库驱动文档

| 文档 | 所属/导入名 | 说明 |
|---|---|---|
| [asyncio使用说明与示例](asyncio使用说明与示例.md) | `asyncio` | 无栈事件循环、Task/Future、超时/取消、流、同步原语与并发示例 |
| [executor使用说明与示例](executor使用说明与示例.md) | `executor`（原生内核 `_fiber_executor`） | `Executor` 本线程/跨线程模式、原生内核接口与分层设计、`greenthread.Future`、`FiberEvent` 与完整使用示例 |
| [greenthread模块设计及使用说明](greenthread模块设计及使用说明.md) | `greenthread`（原生内核 `fiber`） | 单线程协作式 GreenThread 调度器、Future/WaitSet、定时器、同步原语、Channel、TaskGroup/Supervisor 与诊断观测 |
| [logging日志模块设计及使用说明](logging日志模块设计及使用说明.md) | `logging` | 层级 Logger、Handler/Formatter/Filter、格式化与限制 |
| [mimalloc使用说明](mimalloc使用说明.md) | 分配器覆盖库 | mimalloc 3.7.2 全进程覆盖、构建开关、同源覆盖/回落边界与验证 |
| [pydoc模块设计及使用说明](pydoc模块设计及使用说明.md) | `pydoc`（纯脚本标准库工具） | 离线 Markdown 文档生成：类/模块/函数/属性文档、参数类型/默认值、返回类型、docstring、继承与 CLI 导出；不做在线服务 |
| [serialize序列化协议设计](serialize序列化协议设计.md) | `serialize` | v4 二进制线格式、tag/encoding、容器/memo、校验与性能口径（与 §1.1 `serialize` 接口说明互补） |
| [simd向量库性能优化使用说明与示例](simd向量库性能优化使用说明与示例.md) | `pyl::simd`（C++ 内部库） | 跨架构 SIMD 基础层、后端分发、性能优化与扩展示例 |
| [socket网络基础库使用说明及示例](socket网络基础库使用说明及示例.md) | `socket` | 同步阻塞 TCP/UDP、地址解析、socket 选项、`select`/`selectors`、`socketserver` |
| [ssl协议库使用说明及示例](ssl协议库使用说明及示例.md) | `ssl` | TLS 上下文/连接、证书校验、非阻塞/超时与 OpenSSL 动态加载边界 |
| [typing类型化系统设计及使用说明](typing类型化系统设计及使用说明.md) | `typing` | 类型对象/泛型/Annotated/PEP 649 注解、`@typed` 与兼容边界 |
| [unittest单元测试模块设计及使用说明](unittest单元测试模块设计及使用说明.md) | `unittest` | TestCase/Suite/Loader/Runner、mock/patch/mock_open 与限制 |
| [venv虚拟环境模块设计及使用说明](venv虚拟环境模块设计及使用说明.md) | `venv` / `sysconfig`（运行期消费端 `sys._init_venv`/`PYLUAVENV`） | 虚拟环境创建（`EnvBuilder`/`create`/`main`、`pylua -m venv`）、目录布局与启动激活流程、激活脚本、`.gitignore`/`CACHEDIR.TAG`、最小 `sysconfig` 与无 pip 边界 |
| [tty/pty 终端与伪终端模块设计及使用说明](tty_pty终端与伪终端模块设计及使用说明.md) | `termios` / `tty` / `pty`（POSIX-only） | 终端属性（原生 `termios`）、raw/cbreak 模式（`tty`）、伪终端 `openpty`/`fork`/`spawn`（`pty`）与 `_os` POSIX 原语；含分层设计、接口、示例与 fork/阻塞限制 |
| [MariaDB数据库驱动使用说明及示例](MariaDB数据库驱动使用说明及示例.md) | `mariadb` | MariaDB Connector/Python 1.1.16+2.0 兼容驱动、连接池/XA/异步门面 |
| [mysqlclient数据库驱动使用说明及示例](mysqlclient数据库驱动使用说明及示例.md) | `MySQLdb` | mysqlclient 2.3.2 / MySQLdb 兼容驱动、libmariadb 动态加载与游标/类型映射 |
| [PostgreSQL数据库驱动_psycopg3兼容使用说明及示例](PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md) | `psycopg` | psycopg 3.3.9 兼容驱动、同步/异步、Pipeline/COPY/类型适配与事件桥 |
| [Redis数据库驱动使用说明及示例](Redis数据库驱动使用说明及示例.md) | `redis` | redis-py 8.2.1 兼容客户端、连接池/Pipeline/PubSub/asyncio/Sentinel/Cluster/模块命令 |

## 2. 注册与加载架构

### 2.1 启动期（eager）与惰性（lazy）

`vm_bootstrap`（`src/runtime/rt_lifecycle.cpp`）按以下顺序装配 VM：

```
rt_register_methods        → 内置类型方法表（str/list/dict/bytes/memoryview/array/thread_shared 等）
rt_register_stdlib         → sys / serialize / _locale / _functools / _collections / _io / gc / weakref / _cProfile
rt_register_import         → import 机制
rt_register_loadlib        → builtins.loadlib
rt_run_prelude             → _prelude.pyl（异常层级、NotImplemented、WeakKeyDictionary、gc.paused 等）
rt_register_lru            → _functools.lru_cache
rt_run_script_modules      → 预留钩子（当前为空）
```

其余原生模块按 `rt_lazy_register_native_module` 的表在**首次 import 时**注册，避免子线程 VM / 短生命周期 VM 构造未用模块的开销：

```
_bisect / _heapq / _struct / _itertools / _datetime / _re / zlib / _decimal / _binascii /
_cachestore / array / fiber / _blocking / _fiber_executor / _thread_shared /
_os / _json / _time / math / _random / termios（POSIX-only）
```

`_base64`、`_csv` 由 `stdlib/base64.pyl`、`stdlib/csv.pyl` 在导入时加载构建产物 `build/Lib/_base64.pil`、`build/Lib/_csv.pil`（C ABI 插件），不编译进宿主。

### 2.2 模块对象与根

原生模块统一由 `native_register_module(vm, name)` 创建：

- 分配 `T_MODULE` 对象并注册进 `vm.modules`（`sys.modules` 同一张表）；
- `globals` 为普通 `Dict`，写入 `__name__`；
- 模块对象本身由 `vm.modules` 强根持有；模块内原生函数以 `Native` 对象挂在 `globals` 中；
- 构造窗口内遵守 GC 冻结/挂根纪律：`vm.gc.freeze++`（惰性注册由 `LazyNativeFreezeGuard` 负责）或显式 `Root`/`Handle`，不在未挂根时触发搬迁。

### 2.3 内核 + 前端的分层原则

多数模块采用两层：

1. **原生内核（`_xxx` 或公开原生名）**：只保留高频、需要 C/C++ 库或必须贴近内存布局的原语；参数校验尽量薄，错误统一抛 Python 异常。
2. **脚本前端（`stdlib/xxx.pyl`）**：补齐 CPython 兼容 API 形状、参数适配、缓存、异常层级、`Encoder/Decoder` 等；通过 `from _xxx import ...` 复用内核函数对象。

这样既避免把大量边缘 API 写进 C++，又保证热路径不经过脚本封装。`os`/`random`/`re` 等模块的 `from _xxx import ...` 是**同一函数对象的再绑定**，调用开销与直用内核一致。

### 2.4 状态归属与线程模型

| 状态 | 归属 | 说明 |
|---|---|---|
| 模块表、`globals`、原生函数对象 | 每 VM | 每个线程独立 VM，互不共享 |
| `_random` 生成器状态 | 每 VM | 同一 VM 内多个 `Random` 实例共享状态 |
| `gc` 堆/统计/阈值 | 每 VM | 每 VM 独立 GC |
| `_thread_shared` region / 命名表 | 进程级 | 进程内 malloc，GC 堆外；句柄按引用计数管理 |
| `_fiber_executor` 线程池/完成表 | 源 VM 属主 + 进程级注册表 | worker 为独立 VM 线程，跨线程只传序列化字节 |
| `_blocking` Worker 池 | 每 VM（惰性建立） | worker 只回传立即数，不把 GC 指针带回 VM |
| `_cachestore` store | 每 VM 的普通容器 | store/node 是普通 list/dict，不新增 GC 类型 |

原生函数默认在 VM 线程执行，**不得在原生调用内部再次进入 VM 执行脚本**，除非显式走 `pyl_call`/`pyl_call_status` 并遵守重入守卫与根规则；跨线程不得直接传递 `Value`/`GCObject*`，只能通过 `serialize` 字节或 `thread_shared` 原生区域。详见[VM整体架构与程序流程](../VM整体架构与程序流程.md)与[GC内存管理机制](../GC内存管理机制.md)。

## 3. 阅读方式

每个模块文档统一包含：

1. **定位与设计**：为什么存在、原生/脚本如何分层、状态与 GC 关系；
2. **接口**：常用函数/类/常量与返回/异常语义；
3. **示例**：可直接运行的 PyLua 代码；
4. **限制与注意事项**：与 CPython 的偏差、线程/重入/性能边界；
5. **相关文档**：指向标准库说明、专题文档与源码。

## 4. 相关文档

- [文档总索引](../README.md)：跨模块架构、规范、专题与构建文档总入口
- [标准库说明](../标准库说明.md)：三层架构与全量模块清单
- [使用说明](../使用说明.md)：安装、CLI、标准库速查
- [VM整体架构与程序流程](../VM整体架构与程序流程.md)：执行流程、重入限制
- [GC内存管理机制](../GC内存管理机制.md)：分配、回收与 C++ RAII
- [多线程使用说明与示例](../多线程使用说明与示例.md)：`threads` / `thread_shared` / 锁
- [executor使用说明与示例](executor使用说明与示例.md)：Fiber / 跨线程任务执行
- [asyncio使用说明与示例](asyncio使用说明与示例.md)：无栈协程与事件循环
- [缓存注解使用说明](../缓存注解使用说明.md)：`cache` 前端与 `_cachestore`

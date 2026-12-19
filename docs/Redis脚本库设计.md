# Redis 脚本库设计与开发计划（`_redis.pil` + `stdlib/redis`）

> 2026-12-16 修订。按仓库当前实现（ABI v9、C++20 插件 `.pil`、脚本标准库 `.pyl`）以及
> `A:\hiredis-1.5.1`、`A:\redis-py-8.2.1` 源码核对原稿；本文件同时是实施计划。
> 本轮只落文档，不改源码。

## 0. 结论先行

- 命名定案：二进制插件库 `_redis.pil`（`src/ext/redis/`），脚本库 `redis`（`stdlib/redis/`）。
- 目标是对齐 redis-py 8.2.1 的**主要接口**（常用同步客户端、连接池、Pipeline/事务、PubSub、
  常用命令与响应转换、异常体系），不是逐实现对 redis-py 全部 8.2.1 功能（Cluster、Sentinel、
  客户端缓存、维护通知、模块命令等明确不在本轮范围）。
- 分层不变：`redis` 脚本层负责 API 外形、参数编码、响应回调、异常映射、连接池、Pipeline、
  PubSub、asyncio；`_redis.pil` 原生层只做连接/传输、hiredis 协议解析、原生回复→VM 值转换、
  事件循环接入；脚本层永远看不到 `redisReply*`/`redisContext*`。
- hiredis 以源码 vendoring 进 `third_party/hiredis/`（MANIFEST SHA256 锁定），与仓库现有
  hashlib/expat/aes-gcm-siv 同一形态；不链接系统 hiredis，不引入 Python/Rust。
- 本机当前没有可用的 `redis-server`/`docker`（PATH 与 6379 端口均未发现），因此计划把
  “离线 mock RESP server 套件”作为默认门禁，“真实 Redis 联调”作为环境变量门控的可选验收。

## 1. 原稿需要修正的地方（本次修订结论）

| 原稿位置 | 原稿说法 | 修订 |
| --- | --- | --- |
| §6 异常与 C++ 边界 | “不能让 C++ 的 `longjmp` 越过 hiredis/C++ 资源栈帧” | 本仓库内核已无 `longjmp`：内核走 C++ 异常（`PylThrown`），而且 ABI v9 起 `api->raise*/raise_value/raise_exception` **只登记 pending、不抛出**。插件按 `-std=c++20 -fexceptions -fno-rtti` 编译，内部用 `ExtFail`/`std::bad_alloc` 收口，`extern "C"` 入口 catch 后返回 `PYL_UNDEF`；不得让 C++ 异常穿越 C ABI。hiredis 是纯 C，无异常。详见 §4.3。 |
| §10 目录结构 | `packages/redis` + `native/redis` + 灰底 `third_party/hiredis`，文件是 `.py` | 实际仓库形态：`stdlib/redis/`（`.pyl` 包）、`src/ext/redis/`（C++ 插件源码）、`third_party/hiredis/`（vendored C 源码 + MANIFEST）、`tests/suite/` 与 `tests/redis/`。详见 §5.1 / §4.6。 |
| §4.2 响应转换表 | 把 SET/STATUS/VERB 等写成任意“按命令转换”，并说 STATUS 可转 bool | 按 redis-py 8.2.1 的 RESP2/RESP3 parser 实际行为：`+` STATUS 默认就是 bytes/str；bool 是命令级 response callback（如 `SET`→`bool_ok`）的结果；RESP3 `~` SET 被 redis-py 当作 **list** 返回；`=` VERB 去掉前 4 字节格式前缀；`-` ERROR 先成为异常对象实例（`ConnectionError` 子类立即抛，其余在读取边界抛）；`>` PUSH 不进入普通命令应答流。详见 §3.3。 |
| §5 响应转换器 | 单一 `RESPONSE_CALLBACKS` 表，未区分协议/legacy | redis-py 8.2.1 实际是六张回调表 + `get_response_callbacks(user_protocol, legacy_responses)` 合并；`legacy_responses` 默认 `True`，且“默认 RESP3（protocol=None）→ `RESP3toRESP2Legacy`；显式 protocol=3 → `RESP3`；legacy_responses=False → Unified 表”。callback 确实会收到 `**options`（如 `withscores`/`score_cast_func`），但那是 `execute_command(**options)` 透传的 kv，不是扫描 argv 里的 `WITHSCORES`。详见 §3.5。 |
| §6 异常树 | `TimeoutError` 在 `ConnectionError` 下，`AuthenticationError` 在 `ResponseError` 下 | redis-py 8.2.1 中 `TimeoutError(RedisError)` 不继承 `ConnectionError`；`AuthenticationError`/`AuthorizationError`/`BusyLoadingError` 继承 `ConnectionError`；`AuthenticationWrongNumberOfArgsError` 继承 `ResponseError`；`EXCEPTION_CLASSES` 见 §3.4。 |
| §7 连接池位置 | “连接池由 C++ 实现” | 改为**脚本层连接池**。本 VM 单线程执行脚本、插件对象不能跨 `threads` VM 共享，C++ 池带不来并发收益，反而增加跨对象 GC 引用管理；池逻辑在 `stdlib/redis/pool.pyl`，原生层只提供连接对象与批量 append/read。同步 `BlockingConnectionPool` 的单 VM 限制见 §3.7。 |
| §3 `set` 示例 | 只演示 `ex/px/nx/xx` | 对齐 redis-py 8.2.1 还需支持 `exat/pxat/keepttl/get` 及互斥校验、`get` 返回值用 `parse_set_result`，方案见 §5.3。 |
| §8/§9 异步 | 说“建议第二阶段用 redisAsyncContext 接入事件循环” | 方向保留，但接入必须走 ABI v6 事件桥 `aio_watch_cb`/`aio_unwatch`/`aio_post`（仓库规范：新插件不要自写 select 轮询等待就绪）；不在后台线程里跑同步 hiredis。详见 §4.4 / §7 P7。 |
| §11 阶段表 | 只有功能优先级，没有工作量、验收与测试策略 | 展开为 §7 的 P0–P8 任务清单（含依赖、产出、验收门禁）与 §8 测试策略。 |

## 2. 参考基线与硬约束

- 目标参考：redis-py 8.2.1（`A:\redis-py-8.2.1`，只作行为参考，**不移植 Python 实现**）。
- 协议/传输底座：hiredis 1.5.1（`A:\hiredis-1.5.1`，BSD-3-Clause；只把核心源码
  `hiredis.c/read.c/async.c/net.c/sockcompat.c/alloc.c/dict.c/sds.c` 及对应头件与 `COPYING`
  vendor 到 `third_party/hiredis/`，`ssl.c/hiredis_ssl.*`、测试、示例、adapters 不 vendor）。
- 仓库基线（2026-12-16，分支 `orm` HEAD `9006b30`）：
  - 插件 ABI v9（`PYL_ABI_VERSION 9`，70 槽，尾加不降级；入口符号 `pyl_module_<模块名>`，
    所以 `_redis` 的入口是 `pyl_module__redis`）。
  - 内核与内置插件统一 C++20、`-fexceptions -fno-rtti`；静态门禁 `./build.sh check`
    （trav_check / pin_check / reentry_ptr_check / safepoint_check / ptr_hygiene / R16-R17 对照 /
    getenv 编码）。
  - `.pil` 产物落 `build/Lib/`（`<exe>/Lib` 查找槽），`build.sh` 的 `PIL_KNOWN` 缺省增量跳过，
    改动 `src/ext/` 或 vendor 源码后须 `PIL=_redis ./build.sh ...` 或 `PIL=all`。
  - 脚本包可多级目录（已有 `stdlib/db/`、`stdlib/xml/`、`stdlib/urllib/` 先例）。
- 脚本语言 API 能力已核实可用：包 `__init__.pyl`、类/继承/异常/生成器、`bytes.decode/str.encode`
  全 encoding/errors、`memoryview`、`import threads`（`spawn`/`channel`，用于测试 mock server）、
  `asyncio` 事件循环与 `__await__` 协议。

## 3. 对齐 redis-py 8.2.1 的行为事实（修正后的设计依据）

### 3.1 协议与握手

- `redis.utils.DEFAULT_RESP_VERSION = 3`；`Connection.__init__(protocol=None)` 时实际按 3。
- 显式 `protocol` 只允许 2 或 3，否则 `ConnectionError("protocol must be either 2 or 3")`。
- 握手顺序（`Connection.on_connect_check_health`）：
  - protocol≥3 且带凭据：`HELLO 3 AUTH default <password>`（`username` 优先；无 username 用
    `default`）；无凭据：`HELLO 3`。
  - 收到 `HELLO` 的 `ResponseError` 且消息（小写、去前导 `err `）为 `unknown command` /
    `noproto` 时：仅当用户**未显式指定 protocol** 且未启用依赖 RESP3 的特性，才降级 RESP2，
    `protocol=2`、`_resp2_fallback=True`，并用 log warning 提示；显式 `protocol=3` 直接抛错。
  - 降级后需要时走独立 RESP2 `AUTH`（兼容旧服务器只接受 1 参 AUTH：先 `AUTH user pass`，
    遇到参数个数错误再 `AUTH pass`）与 `SELECT db`。`protocol=2` 直接走 `AUTH` + `SELECT db`。
  - `client_name`（如配置）走 `CLIENT SETNAME`。`CLIENT SETINFO`/HIMPORT/维护通知等 8.2.1
    新特性不纳入 V1（可后续单列）。
- 正常 `HELLO` 回复不交给普通命令回调；`handshake_metadata` 暴露以便测试/调试。

### 3.2 参数编码（Encoder，脚本层）

完全按 redis-py 8.2.1 `redis/_parsers/encoders.py`：

| 输入类型 | 行为 |
| --- | --- |
| `bytes` / `bytearray` / `memoryview` | 原样作命令参数（原生层按 len 读取，**不做 `strlen`**；支持内嵌 NUL 二进制） |
| `bool` | 显式抛 `DataError("Invalid input of type: 'bool'. ...")`（bool 是 int 子类，必须拦） |
| `int` / `float` | `repr(value).encode()`（float 展示须与 CPython `repr` 对齐，纳入用例） |
| `str` | `value.encode(encoding, encoding_errors)`，默认 `utf-8`/`strict` |
| 其他 | 抛 `DataError("Invalid input of type: '<type>'. ...")` |

- `decode_responses` 与 `encoding`/`encoding_errors` 同属 Encoder 配置；V1 解码放在脚本层
  响应读取阶段：原生层叶子字符串一律返回 `bytes`，脚本层在 `decode_responses=True` 时递归
  把 `bytes` 解成 `str`（含 dict 的 key/value、list 元素；int/float/bool/None 不动）。
  这样可复用脚本层 `bytes.decode` 的完整编码表（含 gbk/shift_jis 等），原生层不重复实现编解码。
  若后续性能分析证明大回复解码是热点，再加原生 UTF-8 快路径（见 §9）。

### 3.3 RESP2/RESP3 回复类型映射（与 redis-py 8.2.1 parser 一致）

hiredis 1.5.1 可识别全部 RESP2/RESP3 类型。原生层把 `redisReply` 递归转成 VM 值，脚本层
再做可选的 decode 与 response callback：

| 线协议帧 | hiredis 类型 | 原生层 → VM（V1） | 脚本/兼容说明 |
| --- | --- | --- | --- |
| `+` simple string | `REDIS_REPLY_STATUS` | `bytes` | 默认返回 bytes（decode 后 str）；`SET` 等由 callback 转 bool |
| `-` error | `REDIS_REPLY_ERROR` | `_redis.ErrorReply`（原生薄对象，含原始消息 bytes；可暴露 `message`；供 `parse_error`） | 脚本层映射异常；`Connection.read_response` 抛出 |
| `$` blob string | `REDIS_REPLY_STRING` | `bytes`；`$-1` → `None` | 二进制安全；decode_responses 时 decode |
| `*` array | `REDIS_REPLY_ARRAY` | `list`；`*-1` → `None` | 递归 decode |
| `:` integer | `REDIS_REPLY_INTEGER` | `int`（超出 int48 自动 bigint） | — |
| `(` bignum | `REDIS_REPLY_BIGNUM` | `int` 语义（API 无 `new_int_str` 时用 `_redis.BigNum` 薄对象承载，脚本层归一化为 int；必须跑通 mock RESP3 `(` 帧） | redis-py 返回 Python int |
| `,` double | `REDIS_REPLY_DOUBLE` | `float` | — |
| `#` bool | `REDIS_REPLY_BOOL` | `bool` | — |
| `_` null | `REDIS_REPLY_NIL` | `None` | RESP3 |
| `%` map | `REDIS_REPLY_MAP` | `dict`（键/值递归；键不可哈希时按脚本字典语义报错） | redis-py RESP3 map→dict |
| `~` set | `REDIS_REPLY_SET` | `list` | **redis-py 明确把 set 返回为 list**（可能含不可哈希元素），不要返回 VM set |
| `=` verbatim | `REDIS_REPLY_VERB` | `bytes`，去掉前 4 字节 `xxx:` 前缀（保留 vtype 可由 native 单独查询/丢弃） | 与 redis-py RESP3 parser `read(...)[4:]` 一致 |
| `>` push | `REDIS_REPLY_PUSH` | `list` 或交给 push 回调 | 普通命令读取遇到 PUSH 不返回给该命令：继续读下一条在途应答；PubSub 连接由 PubSub 消费 |
| `!` blob error | `REDIS_REPLY_ERROR`/RESP3 等价 | `_redis.ErrorReply` | 消息按 utf-8 errors=replace 转成 `ResponseError` 文本，与 redis-py 一致 |
| `\|` attribute | `REDIS_REPLY_ATTR` | 不污染主应答（忽略/附属元数据；用 mock 帧固化 hiredis 行为） | 8.2.1 RESP3 parser 未暴露 attributes |

- 解析必须保持二进制安全：`argv`/`argvlen` 用 `redisCommandArgv` / `redisAppendCommandArgv`
  对应语义；回复 `str` 以 `len` 为准，禁止 `strlen`。
- 嵌套深度保护：递归转换设深度上限（如 512，超过按协议错误/InvalidResponse 返回），避免恶意
  RESP 嵌套打爆 C 栈；超长数组/映射循环内用 `temp_mark/temp_release` 限制临时句柄累积，
  错误路径必须 `freeReplyObject`。

### 3.4 异常体系与错误映射（脚本层 `redis.exceptions`）

按 redis-py 8.2.1 完整移植类层次（即使 Cluster 类 V1 不用也定义，保证 import/捕获兼容）：

- 基类 `RedisError(Exception)`：`error_type`（`ExceptionType` 枚举：NETWORK/TLS/AUTH/SERVER）、
  `status_code`。
- `ConnectionError(RedisError)`、`TimeoutError(RedisError)`（注意不是 ConnectionError 子类）、
  `AuthenticationError(ConnectionError)`、`AuthorizationError(ConnectionError)`、
  `BusyLoadingError(ConnectionError)`、`MaxConnectionsError(ConnectionError)`、
  `MaxClientsReachedError(ConnectionError)`、`InvalidResponse(RedisError)`、
  `ResponseError(RedisError)`、`DataError(RedisError)`、`PubSubError(RedisError)`、
  `WatchError(RedisError)`、`NoScriptError(ResponseError)`、`OutOfMemoryError(ResponseError)`、
  `ExecAbortError(ResponseError)`、`ReadOnlyError(ResponseError)`、`NoPermissionError(ResponseError)`、
  `ModuleError(ResponseError)`、`NoSuchFieldsetError(ResponseError)`、
  `AuthenticationWrongNumberOfArgsError(ResponseError)`、`LockError(RedisError, ValueError)`、
  `LockNotOwnedError(LockError)`、Cluster 族（`RedisClusterException(Exception)`、
  `ClusterError(RedisError)`、`ClusterDownError`、`AskError`、`TryAgainError`、
  `ClusterCrossSlotError`、`MovedError(AskError)`、`MasterDownError` 等）。
- 服务端错误解析（`BaseParser.parse_error`）：
  - `code = text.split(" ",1)[0]`；查 `EXCEPTION_CLASSES`：
    `ERR`（子串表：`max number of clients reached`→MaxClientsReachedError、
    `invalid password`→AuthenticationError、AUTH 参数个数错误→
    AuthenticationWrongNumberOfArgsError、模块相关→ModuleError 等）、`OOM`→OutOfMemoryError、
    `WRONGPASS`→AuthenticationError、`EXECABORT`→ExecAbortError、`LOADING`→BusyLoadingError、
    `NOSCRIPT`→NoScriptError、`READONLY`→ReadOnlyError、`NOAUTH`→AuthenticationError、
    `NOPERM`→NoPermissionError、`ASK`→AskError、`TRYAGAIN`→TryAgainError、`MOVED`→MovedError、
    `CLUSTERDOWN`→ClusterDownError、`CROSSSLOT`→ClusterCrossSlotError、`MASTERDOWN`→MasterDownError。
  - 命中映射：消息去掉 code 前缀，`status_code=code`；未命中：`ResponseError(原消息,
    status_code=code 若符合 `[A-Z][A-Z0-9_]{0,63}` 否则 None)`。
  - 若映射结果是 `ConnectionError` 子类（如 NOAUTH/LOADING），读取时立即抛出；
    普通 `ResponseError` 先作为实例返回，由 `Connection.read_response` 抛（Pipeline 捕获后
    放入结果列表，见 §3.6）。
- 传输错误：原生层通过 `api->raise_exception(vm, "redis.exceptions", cls, msg)` 抛
  `ConnectionError` / `TimeoutError` / `InvalidResponse`（初始化契约：`stdlib/redis/__init__.pyl`
  必须先 import `redis.exceptions` 再加载连接；缺失时回落 `RuntimeError`，测试要覆盖导入顺序）。
  连接超时/读超时消息格式尽量对齐 redis-py（如 `Timeout connecting to server` /
  `Timeout reading from host:port`，细节以 redis-py 8.2.1 + hiredis 实际用例固化）。

### 3.5 响应回调（Response Callback）

- 实现 redis-py 8.2.1 的六表模型（只移植已支持命令的条目，未支持命令保持默认返回）：
  `_RedisCallbacks`（协议无关）、`_RedisCallbacksRESP2`、`_RedisCallbacksRESP3`、
  `_RedisCallbacksRESP2Unified`、`_RedisCallbacksRESP3Unified`、
  `_RedisCallbacksRESP3toRESP2Legacy`。
- 选择规则（`get_response_callbacks(user_protocol, legacy_responses)`，与源码一致）：
  - `legacy_responses=True`（默认）：用户未指定 protocol（走默认 RESP3）→ 合并
    `_RedisCallbacksRESP3toRESP2Legacy`；显式 protocol=3 → 合并 `_RedisCallbacksRESP3`；
    protocol=2 → 合并 `_RedisCallbacksRESP2`。
  - `legacy_responses=False`：protocol=None 或 3 → `_RedisCallbacksRESP3Unified`；2 →
    `_RedisCallbacksRESP2Unified`。
  - 若连接发生自动 RESP2 回退（`_resp2_fallback`），按 redis-py `_get_response_callback` 逻辑
    为该连接选择 RESP2 对应回调（不改共享映射，不覆盖用户 `set_response_callback` 注册项）。
- 查找用不区分大小写映射（`CaseInsensitiveDict` 语义）；`execute_command("SET", ...)` 的
  `command_name = args[0]`（复合命令方法传 `"CONFIG GET"` 这类单 token 键）；
  `set_response_callback(command, cb)` 覆盖客户端私有回调表副本。
- 回调签名 `cb(response, **options)`；`options` 来自 `execute_command(*args, **options)` 的
  关键字（例如 `zrange(..., withscores=True)` 会把 `withscores=True`、`score_cast_func` 传入
  callback，`zset_score_pairs` 按 options 决定是否配对分数）。`NEVER_DECODE`/`EMPTY_RESPONSE`
  两个特殊 option 的语义也按 redis-py 实现（`NEVER_DECODE` 跳过 decode；`EMPTY_RESPONSE`
  捕获 `ResponseError` 时返回默认值）。
- 移植的 helper 函数（按支持命令裁剪，但保持行为）：`pairs_to_dict`、`parse_info`、
  `parse_hgetall`/`pairs_to_dict` 系列、`zset_score_pairs`（RESP2/RESP3/legacy/unified 变体）、
  `parse_zadd`、`parse_scan/hscan/sscan/zscan`、`parse_stream_list`/`parse_xread` 等
  （Streams 阶段）、`parse_geosearch_generic`（Geo 阶段）、`parse_client_list`/`parse_config_get`、
  `parse_strlago` 等按 V1.1 清单取舍，不做全量 8.2.1 2k 行 helpers 搬运。

### 3.6 Pipeline 与事务

- `Pipeline(Redis)` 复用命令方法，只重写 `execute_command` 为入队；`execute()` 行为：
  - `transaction=True`（默认）：`MULTI` → 入队命令 → `EXEC`；返回结果列表按命令顺序应用各自
    回调；`EXEC` 返回 `None`（WATCH 被打断）时抛 `WatchError`；错误在响应中按 `ResponseError`
    捕获；`raise_on_error=True` 时抛第一个错误并给异常附加命令序号/命令文本信息
    （`annotate_exception` 语义）；`raise_on_error=False` 把异常实例留在结果列表对应位置。
  - `transaction=False`：不包 `MULTI/EXEC`，一次打包发送多条命令后逐条读取回复；错误处理同上。
  - 无论成功/失败都把已发命令的回复读完再抛错，防止池中连接协议错位；回调抛错时直接丢弃连接。
  - `watch(*names)`、`unwatch()`、`multi()`、`reset()`、`__enter__/__exit__`；WATCH 后到 EXEC
    结束必须独占同一连接；`reset()` 清空命令栈并 unwatch。
- 原生层对 Pipeline 的支持：`append(argv)`（写 hiredis obuf，不立刻读）+
  `flush()`（把 obuf 写完）+ `read_reply()`（逐条读并转 VM 值）；`command(argv)` 作为
  append+flush+read 便捷路径。脚本层负责命令打包、回调顺序、事务包装与错误注解。

### 3.7 连接池与连接生命周期（脚本层）

- `Connection`（每个原生 `_redis.NativeConnection` 一个脚本包装）：
  - 构造参数对齐：`host`/`port`/`db`/`username`/`password`/`unix_socket_path`/`encoding`/
    `encoding_errors`/`decode_responses`/`socket_timeout`/`socket_connect_timeout`/
    `socket_keepalive`/`socket_keepalive_options`/`protocol`/`legacy_responses`/`client_name`/
    `health_check_interval`/`ssl*`（TLS 阶段）/`connection_class` 基本语义。
  - `connect()` 幂等，失败清理原生对象；`disconnect()` 关连接（幂等）；`is_connected`；
    `send_command(*args)` 编码并写；`read_response(disable_decoding=False, timeout=None,
    disconnect_on_error=True, push_request=False)` 读并解码/抛异常；
    `can_read(timeout=0)`；`reset()`（可选 `RESET` 命令或直接断开，V1 先断开/重建）。
  - 读超时/传输错误默认断开连接，池中归还时发现断开会重连；`health_check_interval` 到期在
    借用前 PING（失败则丢弃，触发重连）。
- `ConnectionPool`：
  - 空闲连接 LIFO 列表 + 创建数上限；超过 `max_connections` 借出时抛
    `MaxConnectionsError("Too many connections")`（redis-py 8.2.1 语义，不是泛化 RedisError）。
  - `get_connection()` / `release(conn)` / `disconnect(inuse_connections=True)` / `close()` /
    `get_encoder()` / `connection_kwargs`；借用时 `ensure_connection`（确保 connected；若空闲
    连接有意外待读数据则视为失效并重连，避免上一条命令未读完污染下一条）。
  - 共享池只在本 VM 内有效；插件对象不可跨 `threads` VM 传递是硬约束，脚本池不跨 VM 共享。
- `BlockingConnectionPool`：API/构造参数兼容，池满时按 redis-py 抛
  `ConnectionError("No connection available.")`。**单 VM 限制**：脚本同步执行时阻塞等待期间
  没有其它执行者能归还连接，所以同步版只能在 `timeout` 到后报错（无法做真实线程间等待）；
  真正的异步等待在 V2 `redis.asyncio` 的连接池用 `asyncio` 条件/事件实现；文档写入已知限制。
- `WATCH`/Pipeline/PubSub 必须从池借**独占连接**，操作结束才归还；中途出错丢弃连接而不是归还。

### 3.8 PubSub（V1.1）

- 专用连接（不混用普通命令连接）；`PubSub` API：`subscribe`/`psubscribe`/`unsubscribe`/
  `punsubscribe`/`ssubscribe`/`sunsubscribe`（V1.1 先普通频道+模式频道，shard 可后置）、
  `get_message(ignore_subscribe_messages=False, timeout=None)`、`listen()` 生成器、
  `handle_message` 归一化 `{'type','pattern','channel','data'}`、`ping`、`close`/`reset`。
- RESP2 与 RESP3 帧形状不同：RESP3 订阅消息是 PUSH（`['message', channel, payload]` 等），
  RESP2 是普通数组；脚本层统一归一化，`get_message` 返回 dict（`subscribe`/`unsubscribe`
  确认消息可被 `ignore_subscribe_messages` 过滤）。
- 原生层需提供**不会因空闲等待而损坏的连接模式**：hiredis 同步阻塞 context 一旦 recv 超时
  会置 `REDIS_ERR_TIMEOUT` 且之后 `c->err` 使 context 不可复用，因此 PubSub 连接使用
  `REDIS_OPT_NONBLOCK` + `redisGetReply`（无完整帧时返回 NULL，reader 保留半帧），
  配合单次 fd 就绪等待（`poll`/`WSAPoll`，带 deadline，仅一次等待不是循环轮询）；
  `reply(timeout)` 超时返回 `None`，连接存活。不要用阻塞 context 做可超时的 `get_message`。
- `PubSubWorkerThread`/`run_in_thread`：依赖 `threading` 兼容度（`stdlib/threading.pyl` 已有），
  作为 V1.1 可选项，先测试再决定是否宣称支持；不支持则记录已知差异。

### 3.9 asyncio（V2）

- `redis.asyncio` 是并列包（模块形状对齐 redis-py 8.2.1：`Redis`、`Connection`、
  `ConnectionPool`、`Pipeline`、`PubSub`、`from_url` 等），所有命令方法 `async def`，客户端
  方法直接 `await r.get(...)`，`await r.aclose()`。
- 原生异步连接基于 hiredis `redisAsyncContext` + 自定义 `redisAsyncEv` 适配器：
  - `addRead`/`delRead`/`addWrite`/`delWrite` → `aio_watch_cb`/`aio_unwatch`，回调在事件循环线程
    调用 `redisAsyncHandleRead`/`redisAsyncHandleWrite`；`owner` 必须是原生连接对象的 `self`
    （对象 GC 时宿主自动摘除登记并丢弃排队回调）；`cleanup` 释放适配器状态。
  - 连接/命令完成经脚本注册的事件处理函数回调：脚本层维护 `token → asyncio.Future` 映射，
    native 完成回调里把转换后的值/`ErrorReply` 传给脚本 dispatcher，由脚本 set_result/
    set_exception。dispatcher 脚本函数用持久句柄保存在原生对象（`handle_retain_slot` +
    `mark_slots`），每次完成/回收配对 `handle_release`。
  - 所有回调在 owner/事件循环线程执行；不得从其它线程调用 VM API（对 hiredis 后台无需求，
    全部事件驱动，不建后台同步线程）。
  - 超时策略：hiredis 的 `scheduleTimer` 不在原生层自建计时线程；由脚本层
    `asyncio.wait_for`/`call_later` 包装连接/命令等待，超时后关闭该连接（触发 hiredis
    断线回调使所有在途 Future 以 `ConnectionError`/`TimeoutError` 失败）。取消（Future.cancel）
    同样以“放弃并断开该连接”收口，避免迟到回复污染后续命令。
  - 异步 Pipeline 用同一连接批量 `async_command` 排队，按序收集每个 token 的 Future；
    async PubSub（V2.1）用 RESP3 push / RESP2 专用异步读循环接入同一适配器。

## 4. `_redis.pil` 原生层设计

### 4.1 模块名与文件

`src/ext/redis/`（C++20，`-fexceptions -fno-rtti -Isrc`，入口 `pyl_module__redis`）：

```
src/ext/redis/
  redis_core.cpp       模块入口、选项解析、公开函数/对象类型注册、错误收口
  redis_reply.cpp      hiredis redisReply → pyl_value 递归转换（含 ErrorReply/BigNum）
  redis_conn.cpp       sync 阻塞/非阻塞连接、append/flush/read_reply/command/close
  redis_async.cpp      V2：redisAsyncContext + aio_watch_cb/aio_post 适配器
  redis_tls.cpp        V1.1：动态加载 OpenSSL 的 TLS 传输/连接接入
  redis_internal.h     C++ 内部结构（options、CCtx、RAII 清理、ExtFail）
```

构建接线（见 §4.6）后，`src/ext/redis/` 随 `_redis` 目标单独按 MODULE 编译成 `build/Lib/_redis.pil`，
不进 `pylua_core`（`CMakeLists.txt` 的 `PYL_SRC` 排除 `src/ext/` 规则已覆盖）。

### 4.2 原生接口草案（脚本层只依赖这层）

公开面尽量小（不按 Redis 命令暴露函数）：

```
_redis.connect(options...) -> NativeConnection   # TCP/Unix 套接字、超时、keepalive、模式
NativeConnection 方法（getattr 钩子分发，参考 _hashlib 对象风格）：
  command(argv)            # 同步：append+flush+read，返回转换后的 VM 值 / ErrorReply
  append(argv)             # Pipeline/批量：把命令写入 hiredis obuf（二进制安全 argv/len）
  flush()                  # 把 obuf 写出去
  read_reply(timeout=None) # 同步读一个回复；非阻塞模式支持超时返回 None
  close()                  # 幂等断开并释放底层 context
  is_connected()           # 状态查询（不分配）
  fd()                     # 统计/调试/测试用
  # V2 异步对象另开（或模式参数区分）：
  async_connect(opts) / async_command(argv, token) / async_set_handler(handler_fn) / async_close()
```

- `argv` 由脚本层传 `list[bytes]`（或等价序列）进来；原生层逐个 `bytes_data` 取指针+长度，
  组装 `const char** argv` / `size_t* argvlen` 调 `redisCommandArgv`/`redisAppendCommandArgv`。
  不做 `strlen`，不把脚本 str 直接当 C 串传；临时缓冲/指针在当前调用内有效。
- 选项（`connect` 参数/kw）至少含：`host`（str，可解析域名/地址）、`port`（int）、
  `unix_socket`（str/None）、`connect_timeout`（float 秒/None）、`socket_timeout`（float/None）、
  `socket_keepalive`（bool）、`socket_keepalive_options`（可选 dict，V1.1 完整支持）、
  `mode`（`blocking`/`nonblocking`/`async`）、`prefer_ipv4/ipv6`（可选）、
  `ssl`/TLS 选项（V1.1）。不传凭据/db/protocol 给原生层——握手与 RESP 版本由脚本层发命令处理，
  原生层只需知道读取模式（blocking/nonblocking/async）与是否 TLS。
- 结果约定：
  - 正常回复返回 VM 值；`-`/`!` 错误返回 `_redis.ErrorReply`（不抛，供脚本统一映射；
    内嵌在 `EXEC` 数组里的错误也保持元素为 ErrorReply）。
  - 传输/协议错误用 `api->raise_exception(vm, "redis.exceptions", "ConnectionError" /
    "TimeoutError" / "InvalidResponse", msg)` 登记 pending 并返回 `PYL_UNDEF`（脚本层已保证
    `redis.exceptions` 先导入）。
- 对象生命周期：`free` 只释放 hiredis context/reader/obuf 与 C 堆内存（**禁止调 VM API**）；
  对象若持脚本值（V2 的 dispatcher/回调句柄）必须实现 `mark_slots` 并在写入后 `barrier(v)`，
  `free` 中仅允许 `handle_release` 归还持久所有权。构造期/转换期 OOM 用 `pcall_native`
  保护 + `ExtFail` 收口（参考 `hashlib_core.cpp` 的 `new_object_protected` 模式）。

### 4.3 异常/GC/资源纪律（替换原稿 longjmp 段）

- 内核没有 `longjmp`；插件内部允许 C++ 异常，但只允许在 `.pil` 内部展开并在入口 catch：
  - 统一 `struct ExtFail {}`；`EXT_FAIL(api, vm, ...)` 宏做 `api->raise(...)` + `throw ExtFail{}`；
    入口 `try { ... } catch (const ExtFail&) { return PYL_UNDEF; } catch (const std::bad_alloc&) {
    return api->raise(vm, "_redis: out of memory"); }`。
  - v9 的 `raise*`/`raise_value`/`raise_exception` 不抛出、只登记 pending 并返回 `PYL_UNDEF`；
    调用后必须立即 `return`（或用 `api->pending(vm)` 判断早退），不能继续跑后续会失败的逻辑。
  - C ABI 的“非抛出”契约不变：不允许 C++ 异常逃出 `extern "C"` 入口；hiredis 是 C，不会抛。
- 清理：hiredis `redisReply*` 用局部 RAII 守卫（`CxxGuard` 或专用 deleter）保证任何分支
  `freeReplyObject`；转换失败/脚本 pending 时不泄漏 `redisContext*`/obuf/临时 malloc。
- 句柄：`pyl_value` 在插件调用帧内是句柄（本身即根）；长循环/大回复转换用
  `temp_mark()`/`temp_release(mark)` 逐轮回收临时句柄；跨调用保存脚本值必须
  `handle_retain`/`handle_retain_slot` 并在回收/释放路径配对 `handle_release`。
- 重入/安全：插件内不调用任何会重入脚本的 API 做回复转换（不执行用户代码）；字典/列表
  插入用内置类型值；回调分发（V2）在事件循环线程做，脚本回调用保护式调用，异常不得穿透
  宿主 poll 循环（dispatcher 侧自捕获并按 Future 语义收口）。

### 4.4 同步超时、非阻塞 PubSub 与异步事件桥

- **同步普通命令（blocking）**：用 hiredis `redisContext` 阻塞模式，创建时传
  `redisOptions.connect_timeout`/`command_timeout`（或 `redisSetTimeout`）。读超时会让 hiredis
  context 进入错误态（`c->err` 置位后不可复用），因此脚本 `Connection` 收到 `TimeoutError`
  后必须丢弃该连接（池中归还前断开/重建），与 redis-py 超时断开的语义一致。
- **同步 PubSub（nonblocking）**：`REDIS_OPT_NONBLOCK` context + 原生单次等待 helper：
  - 发命令时循环 `redisBufferWrite(c, &done)`，未写完则等待 fd 可写（带剩余 deadline；
    `poll`/`WSAPoll` 单次等待，处理 EINTR）；
  - 读回复时循环 `redisGetReply(c, &reply)`：出了完整回复返回；没有完整回复且无错误则按剩余
    timeout 等 fd 可读后继续；到期返回 `None`；EOF/IO 错误抛 `ConnectionError`。
  - 这样半帧保留在 `redisReader` 缓冲区，超时不会毁连接；没有自建 `select` 轮询循环/忙等。
- **异步（V2）**：实现 hiredis `redisAsyncEv` 适配器：
  - `addRead`/`delRead`/`addWrite`/`delWrite` 映射到 `aio_watch_cb` / `aio_unwatch`
    （`mask` 为 `PYL_AIO_READ`/`PYL_AIO_WRITE`，`owner=self`，read/write 分别用稳定 token）；
    `aio_watch_cb` 回调里调用 `redisAsyncHandleRead` / `redisAsyncHandleWrite`；
  - `cleanup` 释放适配器结构；`scheduleTimer` 不在原生做定时（见 §3.9，脚本超时关闭连接）；
  - `aio_post` 只在需要把完成事件投递到事件循环时使用；payload 为脚本值时在 owner 线程
    `handle_retain`，回调结束 `handle_release`；worker 线程一律不碰 VM API；
  - 所有登记在对象被 GC 时由宿主按 owner 自动摘除，`free` 只做 C 资源释放。

### 4.5 TLS 路线（V1.1）

- 不直接链接 OpenSSL：仓库 `_ssl.pil` 已是运行期动态加载 OpenSSL 3.x（`LoadLibrary/dlopen`
  优先 `.pil` 同目录 `libssl-3-x64.dll`/`libcrypto-3-x64.dll` 等），`tools/openssl-win-3.5/<arch>/bin`
  只提供 DLL，没有头件/导入库。
- 方案：在 `redis_tls.cpp` 复用同样的动态 OpenSSL 解析方式，实现 TLS 传输层并接入 hiredis
  `redisContextFuncs`（`read/write/close/free_privctx` 及 async 所需的 async_read/async_write
  回调），对上层暴露普通 `NativeConnection`。不 vendor `hiredis_ssl.c`（它需要 OpenSSL 头件和
  链接期符号，与仓库运行期动态加载口径不一致）。
- TLS 配置对齐 redis-py `SSLConnection`：`ssl_ca_certs`、`ssl_ca_path`、`ssl_certfile`/
  `ssl_keyfile`、`ssl_cert_reqs`、`ssl_check_hostname`、`ssl_minimum_version`/`ssl_ciphers`、
  `server_hostname`；V1.1 先覆盖常用项并在文档列出未支持项。证书验证测试放离线自签证书
  + 真实 TLS 联调门控（Windows/Linux 都跑）。

### 4.6 构建与 vendoring 接线（P1）

- `third_party/hiredis/`：
  - 从 `A:\hiredis-1.5.1` 拷入 minimal 核心集（`hiredis.h`、`read.h/read.c`、`sds.h/sds.c`、
    `sdsalloc.h`、`alloc.h/alloc.c`、`async.h/async.c`、`async_private.h`、`dict.h/dict.c`、
    `net.h/net.c`、`hiredis.c`、`sockcompat.h/sockcompat.c`、`fmacros.h`、`win32.h`、`COPYING`），
    加 `README.md`（来源版本/剪枝说明/未修改上游的约束）和 `MANIFEST.sha256`。
  - 第三方源码保持 C 编译（`$CC_` 编成 `build/obj_hiredis/*.o` 再与插件 C++ TU 链接，与
    hashlib/expat/aes 同形态），不得修改上游源码；密码学/TLS 之外不需要额外编译开关。
- `build.sh`：
  - `PIL_KNOWN` 增加 `_redis`；新增 `_redis.pil` 构建段（`sha256sum -c MANIFEST.sha256`，
    失败 fail-fast；`$CC_ $OPT -fPIC -Ithird_party/hiredis -c` 编译 hiredis 源；`$CXX
    $PIL_CXXFLAGS -Ithird_party/hiredis -shared src/ext/redis/*.cpp $HIREDIS_OBJS` 链接；
    Windows 加 `-lws2_32`，POSIX 按需 `-lpthread`/`-ldl`）；最终 OK 行加入 `Lib/_redis.pil`。
  - 注意默认增量：`.pil` 已存在会跳过，改源码/vendor 后 `PIL=_redis` 或 `PIL=all` 重编。
- `CMakeLists.txt`：增加 `add_library(_redis MODULE src/ext/redis/... third_party/hiredis/*.c)`，
  `pyl_ext_cxx(_redis)`、`target_include_directories(... PRIVATE src third_party/hiredis)`、
  `WIN32` 链接 `ws2_32`、输出 `PREFIX "" SUFFIX ".pil"` 到 `${CMAKE_BINARY_DIR}/Lib`、
  `add_dependencies(_redis stdlib_lib)`；最终 echo/检查列表同步更新。
- 不把 `_redis.pil` 加进 `pylua_core` 或 `embed-kit`（与其他外置插件一致；若后续要求
  embed-kit 带核心 `.pil` 再统一处理）。

## 5. `stdlib/redis` 脚本层设计

### 5.1 目录与文件

```
stdlib/redis/
  __init__.pyl           导出 redis-py 兼容名字与 __version__
  exceptions.pyl          全部 redis-py 8.2.1 异常类 + EXCEPTION_CLASSES/parse_error 辅助
  _parsers/
    __init__.pyl
    encoders.pyl          Encoder（encode/decode/decode_responses）
    helpers.pyl           pairs_to_dict/zset 分数配对/parse_info/parse_scan 等（按需移植）
    response_callbacks.pyl 六张回调表 + get_response_callbacks/_get_response_callback
  connection.pyl          Connection/SSLConnection/UnixDomainSocketConnection（包原生对象）
  pool.pyl                ConnectionPool/BlockingConnectionPool
  client.pyl              Redis/StrictRedis/from_url/from_pool/execute_command/parse_response
  pipeline.pyl            Pipeline（transaction / 非 transaction / watch / reset）
  pubsub.pyl              PubSub / handle_message / listen（V1.1）
  utils.pyl               parse_url、str_if_bytes、dict_merge 等
  commands/
    __init__.pyl
    core.pyl              公共基类/execute_command 约定（或按分类拆到下面文件）
    keys.pyl strings.pyl hashes.pyl lists.pyl sets.pyl sorted_sets.pyl
    streams.pyl geo.pyl bitmaps.pyl hyperloglog.pyl scan.pyl server.pyl
    pubsub_cmds.pyl scripting.pyl
  asyncio/
    __init__.pyl client.pyl connection.pyl pool.pyl pipeline.pyl pubsub.pyl
```

说明：redis-py 8.2.1 实际把全部命令放在巨大的 `redis/commands/core.py`；本仓库按分类拆文件是
实现组织选择，不改变对外 API。`redis.__version__` 可对齐目标版本 `8.2.1` 以便版本判断，同时
文档注明这是 PyOnLua 兼容实现。

### 5.2 V1 命令覆盖清单（`execute_command` 始终是通用兜底）

- Key：`exists`、`delete`、`unlink`、`type`、`expire`、`pexpire`、`expireat`、`pexpireat`、
  `ttl`、`pttl`、`persist`、`rename`、`renamenx`、`keys`、`randomkey`、`touch`、`scan`/
  `scan_iter`、`dbsize`。
- String：`get`、`set`（完整 `ex/px/exat/pxat/nx/xx/keepttl/get` + 参数校验）、`setnx`、
  `setex`、`psetex`、`getset`、`getdel`、`getex`、`mget`、`mset`、`msetnx`、`incr`、`incrby`、
  `incrbyfloat`、`decr`、`decrby`、`append`、`strlen`、`getrange`、`setrange`。
- List：`lpush`、`rpush`、`lpushx`、`rpushx`、`lpop`、`rpop`、`llen`、`lrange`、`lindex`、
  `lset`、`lrem`、`ltrim`、`linsert`、`lpos`、`lmove`、`rpoplpush`。
- Hash：`hset`、`hsetnx`、`hmset`、`hget`、`hmget`、`hgetall`、`hdel`、`hexists`、
  `hincrby`、`hincrbyfloat`、`hkeys`、`hvals`、`hlen`、`hrandfield`、`hscan`/`hscan_iter`。
- Set：`sadd`、`srem`、`smembers`、`sismember`、`scard`、`spop`、`srandmember`、`sinter`、
  `sunion`、`sdiff`、`sinterstore`、`sunionstore`、`sdiffstore`、`smove`、`sscan`/`sscan_iter`。
- Sorted Set：`zadd`、`zrem`、`zscore`、`zmscore`、`zrank`、`zrevrank`、`zcard`、`zcount`、
  `zincrby`、`zrange`、`zrevrange`、`zrangebyscore`、`zrevrangebyscore`、`zremrangebyrank`、
  `zremrangebyscore`、`zpopmax`、`zpopmin`、`zscan`/`zscan_iter`（全部支持 `withscores`/
  `score_cast_func` 回调语义）。
- Bitmap：`setbit`、`getbit`、`bitcount`、`bitop`、`bitpos`（`bitfield` 操作对象归 V1.1）。
- HyperLogLog：`pfadd`、`pfcount`、`pfmerge`。
- Geo：`geoadd`、`geodist`、`geopos`、`geohash`、`geosearch`、`georadius` 基础
  （解析器按 redis-py 的 `parse_geosearch_generic` 形状；复杂选项按 V1.1 评估）。
- Server：`ping`、`echo`、`info`（`parse_info`）、`select`、`flushdb`、`flushall`、`save`、
  `bgsave`、`lastsave`、`time`、`config_get`/`config_set`、`client_*` 常用项。
- PubSub 命令：`publish`、`pubsub_channels`/`pubsub_numsub`/`pubsub_numpat`（对象 API 在 V1.1）。
- V1.1 追加：Stream 族（`xadd`/`xlen`/`xrange`/`xrevrange`/`xread`/`xdel`/`xtrim`/
  `xgroup_create`/`xreadgroup`/`xack`/`xinfo_*`）、Scripting（`eval`/`evalsha`/`script_*`/
  `register_script`/`Script`）、PubSub 对象与 `listen`/`run_in_thread`（视 threading 支持）。
- 明确不做/后置：Redis Cluster/Sentinel、客户端缓存、Keyspace Notifications、Monitor、
  HIMPORT、维护通知、RedisJSON/RediSearch/RedisBloom/TimeSeries 等模块命令。

### 5.3 Connection / Redis / Pipeline / PubSub 关键实现点

- `Connection`：
  - `connect()`：创建原生连接（传 host/port/timeout/keepalive 等）→ 握手（§3.1）→
    标记 connected；任一步失败关闭原生对象并抛映射后的异常。
  - `send_command(*args)`：`Encoder.encode` 每个参数 → 原生 `append`/`flush` 或 `command`；
    `read_response` 取回复 → 若 `ErrorReply` 按 `parse_error` 映射并抛（或供 Pipeline 捕获）→
    `decode_responses` 递归解码 → 返回；`can_read` 用原生非阻塞探测（V1 可先拒绝/保守实现）。
  - `from_url`：解析 `redis://`、`rediss://`、`unix://`，查询参数（`db`、`password`、
    `decode_responses`、`protocol`、`socket_timeout` 等）按 redis-py `parse_url` 主要项实现。
- `Redis`：`__init__(host,port,db,password,username,socket_timeout,...,connection_pool=None,
  single_connection_client=False, encoding, encoding_errors, decode_responses, protocol,
  legacy_responses, client_name, health_check_interval, ...)`；
  `ResponseCallbacks` 初始化（§3.5）；`execute_command(*args, **options)` →
  借连接/重试壳（V1 无 backoff retry，保留 `retry_on_timeout` 参数但先不重试或单次重连语义）→
  `send_command` + `parse_response` → 归还连接（异常时丢弃）；`pipeline(...)`、`pubsub(...)`、
  `close()`、`__enter__/__exit__`、`get_connection_kwargs()`、`get_encoder()`、
  `set_response_callback()`、`from_url()`（类方法）、`from_pool()`。`StrictRedis = Redis`。
- `Pipeline`：见 §3.6；保持命令方法返回 `self` 以支持链式；内部维护
  `command_stack`/`scripts`（V1 无脚本）；`execute()` 借独占连接执行后归还/丢弃。
- `PubSub`：见 §3.8；`get_message(timeout)` 调原生 `read_reply(timeout)` 返回覆盖命令应答的
  push/消息帧再归一化；订阅确认消息与数据消息都走同一读取循环。

## 6. 兼容性分层与验收口径

明确区分四层，V1 完成只按以下口径汇报，**不宣称完全兼容 redis-py**：

1. **API 兼容**：模块路径、类名、主要方法名/参数名/默认值、上下文管理器、`StrictRedis`/`from_url`。
2. **返回类型兼容**：bytes/str（decode_responses）、dict/list/int/float/bool/None/tuple 形状；
   RESP2/RESP3 与 legacy/unified 回调差异。
3. **异常兼容**：异常类名、继承关系、`status_code`、映射触发条件与抛出时机（读取边界 vs 管道）。
4. **行为兼容**：握手/降级、超时断连、连接池上限/归还、Pipeline 错误位置、PubSub 消息形状；
   事务/回退/二进制边界/Windows 网络行为用测试固化。

## 7. 开发计划（阶段、依赖、产出、验收）

估算为单人日粗略值，含对应测试与文档更新；阶段间串行推进，每阶段结束保持门禁全绿。

| 阶段 | 内容摘要 | 估算 | 依赖 | 里程碑/验收 |
| --- | --- | --- | --- | --- |
| P0 | 本设计文档修订与基线事实核对 | 0.5 | — | 本文件；事实矩阵已核对源码 |
| P1 | hiredis vendoring + 构建接线 + `_redis.pil` 空壳 | 1.5–2 | P0 | `PIL=_redis` 可生成 `build/Lib/_redis.pil`；`./build.sh release` / CMake 构建通过；check 通过；`_redis` 模块可 import 并加载 |
| P2 | 原生同步/非阻塞连接 + 回复转换 + 错误通道 + mock server 底座 | 4–6 | P1 | 离线用例覆盖 RESP2/3 全部回复类型、二进制 argv、超时、连接错误、GC 压力；`./build.sh check` 与 `tests`/suite 全绿 |
| P3 | 脚本层异常/编码/Connection/握手/Redis 壳 | 4–6 | P2 | 可 `import redis`；`Redis(...)` 建连、HELLO/AUTH/SELECT/回退、`execute_command`、GET/SET 走通离线 server |
| P4 | V1 命令方法 + 响应回调 + from_url/Scan | 6–8 | P3 | §5.2 V1 命令行覆盖率检查表；回调 RESP2/RESP3/legacy/unified 矩阵用例通过 |
| P5 | ConnectionPool / BlockingConnectionPool / Pipeline / 事务 / WATCH | 4–6 | P4 | 池上限异常、确保连接、pipeline 两模式、WatchError、回调抛错丢连接等离线用例 |
| P6 | V1.1：PubSub 对象 + TLS（+ 可选 Streams/Scripting 第一批） | 4–6 | P5 | PubSub RESP2/3 与超时不毁连接用例；TLS 自签环回/真实联调用例；Streams/Scripting 视进度 |
| P7 | V2：原生异步上下文 + `redis.asyncio` 客户端/池/Pipeline | 8–12 | P5（TLS 可并行 P6） | 离线异步用例（connect/命令/批处理/超时/取消/GC 压力）；不新增后台 select 轮询 |
| P8 | 兼容性硬化与剩余功能（Streams/Scripting 收尾、async PubSub、retry/backoff、health check、Windows/POSIX 实测、性能/内存压测） | 8–12 | P6–P7 | 真实 Redis/Valkey 联调矩阵；选定 redis-py 测试移植；`docs/已知问题.md` 更新 |

阶段明细：

### P0 设计定稿（已完成）
- 交付：本文件（设计 + 计划 + 原稿修正）；不改源码。

### P1 底座接入
- 任务：vendor hiredis 最小集 + `README.md`/`MANIFEST.sha256`；`build.sh` 的 `PIL_KNOWN`/构建段/
  最终输出；CMake `_redis` MODULE 目标；`src/ext/redis/redis_core.cpp` 最小模块（导出版本探针/
  空连接对象和 `pyl_abi_version`）；补一个最小 suite 用例验证 `.pil` 加载、ABI 版本、
  `PYLUA_GC_STRESS=1` 下模块对象可回收。
- 验收：`./build.sh release`、`./build.sh debug`、`./build.sh check`、CMake 配置构建均通过；
  `PIL=_redis` 重生成；vendored SHA 校验失败能 fail-fast（负例手工验证即可）。

### P2 原生连接与协议
- 任务：`redis_conn.cpp`（connect/close/command/append/flush/read_reply/fd/is_connected，
  blocking + nonblocking 两种模式）；`redis_reply.cpp`（§3.3 全类型 + ErrorReply/BigNum +
  深度保护 + RAII）；超时/EOF/协议错误→`redis.exceptions` 错误；`ExtFail`/pending 收口；
  长循环 `temp_mark/temp_release`。
- 任务（测试）：`tests/suite/pyl_redis_fake_srv.py` 用 `threads.spawn` + `_socket` 写最小
  RESP server（脚本线程内跑服务端，客户端连 127.0.0.1 随机端口；支持记录收到的 argv、按脚本
  回放原始 RESP2/3 字节帧、延迟/断连/错误帧）；先写原生层直接调用 `_redis` 的离线用例
  （不依赖脚本 redis 包），覆盖：二进制参数含 `\0`/非 UTF-8、`+`/`-`/`:`/`$`/`*`/`%`/`~`/
  `=`/`(`/`,`/`#`/`_`/`>`/`!` 帧、嵌套 map/list、超时/close 后可重建、非阻塞 get_reply 超时
  返回 None 且后到的半帧不丢、GC 压力下对象回收。
- 验收：新增 suite 编号从 795 起；`./build.sh release` + `./build.sh check` +
  `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 PYLUA_GC_GUARD=1 build/pylua --test-suite tests/suite`
  通过；`build/tests`、现有 suite 全绿。

### P3 脚本基础层
- 任务：`exceptions.pyl`（全层次 + parse_error）；`_parsers/encoders.pyl`；`connection.pyl`
  （封装 NativeConnection、握手/降级/AUTH/SELECT/close、read_response 异常/decode）；
  `client.pyl` 最小 `Redis`（constructor、execute_command、parse_response、close、ctx）；
  `utils.pyl` 的 `str_if_bytes`/`from_url` 基础。
- 测试：异常映射表每条（含 `status_code`、ConnectionError 子类立即抛/普通 ResponseError 在
  读边界抛、Pipeline 情形留 P5）；Encoder 全类型（含 bool 抛 DataError、float repr）；
  HELLO 正常/失败降级/显式 protocol=3 不降级/旧 AUTH 参数回退（用 fake server 回放）；
  decode_responses=True 的 bytes 递归解码（含 map key/value、非法 UTF-8/encoding_errors）。
- 验收：新增离线 suite 用例；`import redis` 导入顺序正确（`redis.exceptions` 先于原生错误路径
  加载的契约有用例）；门禁全绿。

### P4 V1 命令与响应回调
- 任务：按 §5.2 实现命令 mixin 文件；`response_callbacks.pyl` 六表与
  `get_response_callbacks`/`_get_response_callback`；`helpers.pyl` 裁剪移植；特殊参数
  （`set` 全选项与互斥校验、`zrange withscores`/`score_cast_func`、`scan` 返回 cursor/list、
  `hgetall` 在 RESP3 map 与 RESP2 flat 两种输入下的形状一致性）；`from_url` 主要 scheme/
  query；`set_response_callback`；`NEVER_DECODE`/`EMPTY_RESPONSE`。
- 测试：fake server 按命令回放 RESP2/RESP3 帧，断言返回值/异常；覆盖 legacy_responses
  默认 True 与显式 protocol=3/2 与 legacy_responses=False 的矩阵；`set` 校验错误；scan 迭代器；
  `info`/`config_get` 等形状；所有新 helper 纯脚本单测；检查命令覆盖率对照表。
- 验收：新增 suite 用例全绿；`./build.sh check`；记录仍缺失的 8.2.1 回调/命令到已知问题。

### P5 连接池 / Pipeline / 事务
- 任务：`pool.pyl`（ConnectionPool 上限与 LIFO、ensure_connection/health check、
  disconnect/close、encoder；BlockingConnectionPool 兼容参数与单 VM 超时行为文档化）；
  `pipeline.pyl`（入队、transaction/non、MULTI/EXEC、WATCH/UNWATCH、reset、__enter/exit、
  raise_on_error/annotate_exception、错误后连接丢弃）；Native `append/flush/read_reply` 批量
  路径集成与脚本层打包。
- 测试：池超限抛 `MaxConnectionsError`；复用/归还/断连重连；WATCH 成功与被打断 `WatchError`；
  非事务批处理含 `ResponseError` 元素在 `raise_on_error=True/False` 下的差异；回调抛错后连接
  不归还池；Pipeline 作为上下文管理器的 reset。
- 验收：离线 suite 用例 + 现有门禁全绿；`Threads`/多 VM 下各自模块实例互不干扰的回归用例。

### P6 PubSub + TLS（+ V1.1 可选命令）
- 任务：PubSub 对象（subscribe/psubscribe/unsubscribe/punsubscribe/get_message/listen/
  handle_message/ping/close/reset）；原生 nonblocking read_reply(timeout) 与 push/RESP2 消息
  归一化；TLS：`redis_tls.cpp` 动态 OpenSSL + ContextFuncs + `SSLConnection` 参数；
  Streams/Scripting 视剩余时间纳入。
- 测试：fake TLS server（复用/扩展现有 ssl 测试的本地证书方式）验证证书校验/失败/主机名；
  PubSub fake server 推送 RESP2 数组/RESP3 `>` push、订阅确认过滤、空闲超时后再收消息不丢；
  真实 Redis 联调用例放 `tests/redis/` 并 env 门控。
- 验收：suite 离线用例全绿；`./build.sh check`；TLS DLL 缺失时降级为明确异常而非崩溃。

### P7 asyncio 客户端（V2）
- 任务：原生 `redis_async.cpp`（`redisAsyncConnectWithOptions` +
  `redisAsyncSetConnectCallback/DisconnectCallback/SetPushCallback` + 自定义 `redisAsyncEv`
  适配 `aio_watch_cb/aio_unwatch`；命令完成回调 → `aio_post`/直接事件循环回调 → 脚本
  dispatcher；对象 `mark_slots`/`handle_retain_slot`/`handle_release`；`free` 清理）；
  `redis/asyncio/`（Redis/Connection/Pool/Pipeline 异步形状、`aclose`、取消/超时断连语义）。
- 测试：main VM 的 asyncio 运行 async 客户端，`threads` fake server 提供回放；覆盖
  connect/命令/大回复/多命令并发/取消/超时/断线回调/对象 GC 时 watch 登记自动摘除/
  GC 压力；验证没有新增 `select` 轮询（代码审查 + `aio_watch_cb` 登记用例如 615 同型）。
- 验收：async 离线 suite 全绿；`./build.sh check`；不出现跨线程调用 VM API 的门禁/审查问题。

### P8 兼容性硬化与剩余功能
- 任务：Streams/Scripting 完整收尾、async PubSub（V2.1）、retry/backoff（如果纳入 V2）、
  health_check_interval 完善、`client` 命令、`from_url` 全部常用参数、`lib_name/lib_version`
  （可选）、Windows/POSIX 联调修复、已知问题文档、README/标准库说明更新。
- 测试：尽可能移植 redis-py 8.2.1 相关测试思路为 `.pyl` 套件（重点：commands 返回形状、
  encoding、pipeline、pubsub、pool、exceptions、connection timeout）；真实 Redis/Valkey
  （多版本）矩阵由环境变量提供，无服务器时自动 skip 并保持离线门禁可跑。
- 验收：离线 suite/tests/check 全绿；真实 Redis 联调记录（Windows 必做）与剩余差异清单。

## 8. 测试与验收策略

1. **离线 mock RESP server（默认门禁）**：`tests/suite/pyl_redis_fake_srv.py`（按仓库先例用
   `threads.spawn` + `threads.channel` 传端口，客户端与 server 各在一个 VM 线程；server 用
   `_socket` 阻塞读取/写原始 RESP 帧）。能力：按序回放预设帧、按命令记录收到 argv（断言二进制
   参数未被截断）、模拟错误/超时/慢响应/断连/半包、RESP2/RESP3 切换、TLS 握手（P6）。
2. **suite 用例**：离线用例放 `tests/suite/795_...` 起续号，同时提交 golden `.out`（先由
   PyOnLua 校验行为后固化；若本机 CPython 装有 `redis` 包，可额外抽取关键用例对照 redis-py
   8.2.1 输出，但不作为默认门禁依赖）。
3. **真实服务器联调（`tests/redis/`）**：类似 `tests/db/`，由 `REDIS_TEST_HOST`/
   `REDIS_TEST_PORT`（或 `PYLUA_REDIS_TEST_URL`，支持密码/db/SSL）门控；无服务时明确 skip；
   本机当前未安装 redis-server/docker，需要后续提供 Redis/Valkey 可执行文件或远端实例。
   Windows 上按原稿提醒做独立验收（hiredis Windows 支持是 best-effort，不能只验 Linux）。
4. **门禁与压力**：每阶段结束跑
   - `./build.sh release` / `./build.sh debug`（必要时 CMake 构建）
   - `./build.sh check`
   - `build/tests`（C++ 单测，39900+）
   - `build/pylua --test-suite tests/suite`（现有 700+ 离线 suite）
   - 新插件对象/用例再叠 `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 PYLUA_GC_GUARD=1`
   - `tests/ext/main.pyl` 同型加载门禁（若新增 plugin ABI 用例）
5. **性能基线**：V1 完成后记录 `SET/GET`、`MGET` 100 项、Pipeline 100 条、大 value（10KB/1MB）
   的本机 rps/latency；只在基线明显异常时优化（例如 decode_responses 原生快路径），不做无
   目标调优。

## 9. 风险、已知限制与待验证点

- **hiredis 同步 context 超时后不可复用**：已纳入设计（`Connection` 超时丢弃连接；PubSub 走
  nonblocking 模式）。实现时须用用例证明超时后重连可用、PubSub 超时不丢半帧。
- **Windows 兼容**：hiredis Windows 支持标为 best-effort；`sockcompat.c/win32.h` 必须编入并
  实测 MinGW 工具链；`aio_watch/_watch_cb` 在 Windows 仅接受 socket 且接口是 `int fd`，
  SOCKET 句柄转换/截断风险需在 V2 实测确认；Unix domain socket 在 Windows 行为单独标注。
- **TLS 动态 OpenSSL**：不链接 OpenSSL 导致无法直接用 `hiredis_ssl.c`；自定义
  `redisContextFuncs` 与 TLS 验证/主机名检查是主要工作量，需在 P6 用自签证书和真实 TLS 服务
  双验证；OpenSSL 3.5 DLL 版本/加载路径与 `_ssl.pil` 保持一致。
- **RESP3 边角类型**：`ATTR`、`PUSH` 与普通读取交错、`BIGNUM`、`!` blob error 需要 mock
  帧逐项固化；`redis-py` 的 set→list 语义是有意为之，不能用 VM set 替换。
- **回调表移植规模**：redis-py 8.2.1 `helpers.py`/`response_callbacks.py` 很大且含大量模块/
  集群/Sentinel 逻辑；V1 只按 §5.2 裁剪移植，未覆盖命令默认返回原始值属预期，需写入
  `docs/已知问题.md`，不能默认宣称兼容全部命令。
- **单 VM 线程模型**：`BlockingConnectionPool` 同步等待无法像 CPython threading 那样被另一
  线程归还唤醒，同步版只保证超时报错语义；跨 VM 共享连接/池不支持；`threads` 多 VM 各有
  独立模块实例。
- **原生错误依赖导入顺序**：`_redis` 抛错指向 `redis.exceptions`；若用户绕过包直接
  `import _redis` 调原生接口会回落 RuntimeError；文档写明并测试正规导入路径。
- **异步取消/超时**：hiredis async 无“取消单个在途命令”语义；采用取消/超时即断开连接、
  所有在途 Future 失败的策略，需在文档与用例中固定，避免用户误以为能保留连接复用。
- **真实 Redis 环境缺失**：本机无 redis-server/docker；P8 真实联调验收需外部提供实例，
  在此之前只能用 fake server 离线验证协议与脚本行为。

## 10. 交付物清单

- 代码：`third_party/hiredis/`、`src/ext/redis/`、`stdlib/redis/`；
  修改 `build.sh`、`CMakeLists.txt`、`docs/标准库说明.md`（及必要 `docs/已知问题.md`）。
- 测试：`tests/suite/795_...` 起的离线用例与 golden `.out`、`tests/suite/pyl_redis_fake_srv.py`、
  `tests/redis/` 真实联调用例（env 门控）。
- 文档：本文件随阶段进展同步勾选/更新；发现的行为偏差记录到 `docs/已知问题.md`。

## 11. 实施状态（2026-12-18）

- P1–P6 已完成并提交：`third_party/hiredis/`（1.5.1 最小集 + MANIFEST）、`src/ext/redis/`（`redis_core.cpp`/`redis_conn.cpp`/`redis_reply.cpp`）、`stdlib/redis/`（`exceptions`/`utils`/`_parsers/encoders`/`_parsers/helpers`/`_parsers/response_callbacks`/`connection`/`pool`/`client`/`pipeline`/`pubsub`/`commands/*`）、`build.sh`/`CMakeLists.txt`/`tools/embed_stdlib.py` 接线；离线 suite 用例 `803`–`808` 与 fake RESP server `tests/suite/pyl_redis_fake_srv.pyl`。
- 实际测试框架与计划差异：仓库脚本扩展名为 `.pyl`，fake server 用 `pyl_redis_fake_srv.pyl`；suite 编号从 `803` 起（795–802 已被既有审核用例占用）。
- P7 `redis.asyncio` 也已实施（2026-12-18）：原生 `src/ext/redis/redis_async.cpp`（`redisAsyncContext` + 自定义 `redisAsyncEv` → `aio_watch_cb`/`aio_unwatch`，回调/断开经脚本 dispatcher 持久句柄 + `mark_slots` 通知，owner GC 自动摘除登记）与脚本 `stdlib/redis/asyncio/`（`connection`/`pool`/`client`/`pipeline`/`__init__`，`Redis`/`StrictRedis`/`Connection`/`ConnectionPool`/`BlockingConnectionPool`/`Pipeline`/`from_url`）；离线用例 `tests/suite/809_redis_asyncio.pyl`（连接/握手、并发、Pipeline 事务/非事务/WATCH、超时/取消断连、对端断开、GC watch 摘除、池等待、from_url，含 GC stress）。
- P6 TLS 已由后续提交（`3689e81`：`redis_tls.cpp` 动态 OpenSSL + 同步/异步 `SSLConnection` + suite `810_redis_tls`）补齐；P8（2026-12-19）补齐 Streams 命令/回调（suite `811_redis_streams`）、`redis.asyncio` PubSub V2.1（suite `813_redis_asyncio_pubsub`）、`from_url`/池参数与默认上限、CLIENT 命令扩展、`lib_name/lib_version` SETINFO、health_check 重连、SCRIPT 回调与同步/AsyncScript（suite `812_redis_compat_p8`、`814_redis_p8_integration`）。`tests/suite/pyl_redis_fake_srv.pyl` 增加 `serve_multi` 支持重连场景。
- P9 追加（2026-12-19，超出原 V1 后置清单的离线核心实现）：`PubSub.run_in_thread`/`PubSubWorkerThread`（独立 VM 线程 + `thread_shared` 队列双向帧/控制，主线程 `get_message`/`listen` 消费派发，suite 815）；同步/异步 PubSub health check PING 集成（suite 815/816）；async shard PubSub（`ssubscribe/sunsubscribe` 支持 RESP2/RESP3，原生层借 hiredis 公开 `sub.channels` 字典补登记并仅在 PubSub 启用 RESP3 push 回调，不改 `third_party/`，suite 816）；Sentinel 核心（`redis.sentinel`，suite 817）；Cluster 精简核心（`redis.crc`/`redis.cluster`，suite 818）；RedisJSON（`redis.commands.json`，suite 819）；同步 `BlockingConnectionPool` 保持单 VM 超时等待语义（`timeout` 到后抛 `ConnectionError('No connection available.')`；真实并发等待由异步池 Future 提供）。
- P10 追加（2026-12-19，纯脚本扩展）：同步/异步 Cluster 拓扑刷新（`CLUSTER SLOTS` 主从解析/连接失败或 CLUSTERDOWN 后重读）、MOVED/ASK、故障转移重试、`read_from_replicas`、多 key 拆分（MGET/DEL/EXISTS/TOUCH/UNLINK/MSET）、事务 Pipeline + WATCH/MULTI/EXEC 与跨槽拒绝（suite 820/821）；`redis.asyncio.Sentinel`（suite 821）；模块命令 `redis.commands.search`/`bf`/`timeseries`/`vectorset` 与 `ft()/ts()/bf()/cf()/cms()/topk()/tdigest()/vset()`（suite 822/823）。
- 仍未实施/记录于 `docs/已知问题.md` §3.6：自动 retry/backoff（`retry_on_timeout` 仅保存）、完整 Cluster 高级面（集群 PubSub/维护通知/复杂故障恢复/多节点分片事务细节）、RediSearch 全量高级 API（HYBRID/完整 Profiling 等）；真实 Redis/Valkey 非 TLS、真实集群/Sentinel/模块联调因本机无服务端仅保留 env 门控脚本（`tests/redis/`），未执行。
- 验收口径：离线 suite `803`–`823`（新增用例均 PASS，含 GC stress）；全量 release 构建通过；`./build.sh check` 受既有非 Redis 项（23 项）影响未绿。

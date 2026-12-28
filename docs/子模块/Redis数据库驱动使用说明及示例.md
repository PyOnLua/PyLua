# Redis 数据库驱动使用说明及示例

> 模块名：`redis`（同步）+ `redis.asyncio`（异步）
> 原生底座：`_redis.pil`（外置插件）+ vendored **hiredis 1.5.1**
> 接口基线：**redis-py 8.2.1**（主要接口兼容：常用同步客户端、连接池、Pipeline/事务、PubSub、`redis.asyncio`、TLS、Sentinel/Cluster 核心、Streams、Lua 脚本、RedisJSON/RediSearch/RedisBloom/TimeSeries/VectorSet 模块命令）
> 口径：主要接口兼容——模块/类/方法/属性名称与调用形状、返回值结构、异常类型一致；错误文案与细节行为不逐字对齐。
> 差异清单：[已知问题.md](../已知问题.md)（Redis 客户端条目）；公共 DB-API 层：[DB-API设计.md](../DB-API设计.md)；原生层/脚本包装实现说明见 §10.3。
> 回归用例：离线 `tests/suite/803–823_redis_*.pyl`（基于 fake RESP/TLS server，无需真实 Redis）；真实 TLS 联调脚本 `tests/redis/redis_ssl_live.pyl`（需真实 `redis-server`）。

---

## 1. 快速开始

### 1.1 同步客户端

```python
import redis

r = redis.Redis(
    host='127.0.0.1',
    port=6379,
    db=0,
    protocol=2,              # 可选：2 强制 RESP2；省略时默认 RESP3（不支持则自动回退）
    decode_responses=True,   # 默认 False：bulk/status 返回 bytes；True 时解码为 str
)

print(r.ping())              # True
r.set('greeting', 'hello')
print(r.get('greeting'))     # hello

r.hset('user:1', mapping={'name': 'alice', 'age': 30})
print(r.hgetall('user:1'))   # {'name': 'alice', 'age': '30'}

r.rpush('queue', 'a', 'b', 'c')
print(r.lrange('queue', 0, -1))   # ['a', 'b', 'c']

r.zadd('rank', {'alice': 10, 'bob': 20})
print(r.zrange('rank', 0, -1, withscores=True))  # [('alice', 10.0), ('bob', 20.0)]

r.close()
```

也可以使用上下文管理器（退出时关闭连接池）：

```python
with redis.Redis(host='127.0.0.1', port=6379, decode_responses=True) as r:
    r.set('k', 'v')
    print(r.get('k'))        # v
```

### 1.2 异步客户端

```python
import asyncio
import redis.asyncio as aioredis


async def main():
    r = aioredis.Redis(
        host='127.0.0.1',
        port=6379,
        protocol=2,
        decode_responses=True,
    )
    try:
        print(await r.ping())        # True
        await r.set('greeting', 'hello')
        print(await r.get('greeting'))   # hello

        async with r.pipeline() as p:
            p.set('a', '1')
            p.incr('n')
            p.get('a')
            print(await p.execute())     # [True, 1, '1']（视初始 n 而定）

        ps = r.pubsub()
        await ps.subscribe('news')
        print(await ps.get_message(timeout=1.0))
        await ps.unsubscribe('news')
        await ps.aclose()
    finally:
        await r.aclose()


asyncio.run(main())
```

### 1.3 关键约定

- **默认返回 `bytes`**：`decode_responses=False`（默认）时，Redis 的 bulk/status 回复为 `bytes`（如 `b'hello'`）；`decode_responses=True` 时递归解码为 `str`（含 list/dict 的键和值），`int`/`float`/`bool`/`None` 不变。`encoding`/`encoding_errors` 控制编解码（默认 `utf-8`/`strict`）。
- **默认协议 RESP3，可自动回退 RESP2**：`protocol=None` 时实际按 RESP3 连接，发送 `HELLO 3`（有密码时附带 `AUTH`）；若服务端不支持 HELLO 且用户未显式指定协议，自动降级为 RESP2。显式 `protocol=3` 时失败直接抛错；`protocol=2` 直接走 RESP2 握手（`AUTH` / `SELECT`）。
- **参数编码**：`str` 按 `encoding` 编码；`bytes`/`bytearray`/`memoryview` 原样发送（二进制安全，支持内嵌 NUL）；`int`/`float` 用 `repr` 文本；**`bool` 会被拒绝**（抛 `DataError`）；其他类型抛 `DataError`。
- **命令方法返回按响应回调转换后的值**：如 `SET`/`PING` 返回 `True`，`GET` 返回 `bytes` 或 `str`，`HGETALL` 返回 `dict`，`SMEMBERS` 返回 `set`，`ZRANGE(..., withscores=True)` 返回 `(成员, 分数)` 列表（legacy 默认形状），`XREAD` 返回嵌套列表等。
- **连接池默认 `max_connections=100`**：`Redis` 每次命令从池借用连接；池满时抛 `MaxConnectionsError("Too many connections")`。同步 `BlockingConnectionPool` 在单 VM 下无法真正等待其他执行流归还，只能等到 `timeout` 后抛 `ConnectionError("No connection available.")`；异步池使用 Future 真正排队等待。
- **上下文管理器**：`with redis.Redis(...) as r:` / `async with aioredis.Redis(...) as r:` 退出时关闭连接池；`with ps:` / `async with ps:` 退出时复位 PubSub。
- **单 VM 模型**：连接对象与连接池不能跨 `threads` VM 共享；`redis` 的同步客户端在本 VM 内执行，长命令/阻塞等待会阻塞当前 VM 线程。
- **缺少/直接加载 `_redis` 时**：正常应先 `import redis`（内部先加载 `redis.exceptions`），原生层错误通道才能映射为 `redis.exceptions.*`；绕过包直接 `import _redis` 时原生异常回落 `RuntimeError`。
- **离线验证**：本仓测试使用 fake RESP/TLS server（`tests/suite/pyl_redis_fake_srv.pyl`、`pyl_redis_tls_srv.pyl`），不需要真实 Redis；真实 TLS 联调用 `tests/redis/redis_ssl_live.pyl`。

---

## 2. 架构与导入路径

### 2.1 分层结构

```text
业务代码: import redis / import redis.asyncio as aioredis
  ▼
stdlib/redis/                         同步客户端（redis-py 8.2.1 兼容外形）
  __init__.pyl / client.pyl / connection.pyl / pool.pyl / pipeline.pyl /
  pubsub.pyl / pubsub_worker.pyl / exceptions.pyl / utils.pyl /
  sentinel.pyl / cluster.pyl / crc.pyl /
  commands/*（strings/keys/lists/hashes/sets/sorted_sets/bitmaps/
             hyperloglog/geo/server/pubsub_cmds/scripting/streams/sentinel）
  commands/json、commands/search、commands/bf、commands/timeseries、commands/vectorset
  _parsers/*（Encoder、响应回调表）
  ▼
stdlib/redis/asyncio/                 异步客户端（Redis/Connection/ConnectionPool/
  client.pyl / connection.pyl / pool.pyl / pipeline.pyl / pubsub.pyl /
  cluster.pyl / sentinel.pyl          Pipeline/PubSub/Cluster/Sentinel）
  ▼
build/Lib/_redis.pil                  原生层（C++ 插件，ABI v12）
  src/ext/redis/*.cpp
  ├─ 同步连接/协议：hiredis redisContext / redisAppendCommandArgv / redisGetReply
  ├─ 异步连接：hiredis redisAsyncContext + 自定义 redisAsyncEv
  │            → 宿主 aio_watch_cb / aio_unwatch / aio_post
  └─ TLS：redis_tls.cpp 运行期动态加载 OpenSSL 3.x，接入 hiredis redisContextFuncs
  ▼
third_party/hiredis/                  vendored hiredis 1.5.1（MANIFEST 锁定；不链接系统 hiredis）
```

- 脚本层负责 API 外形、参数编码、响应回调、异常映射、连接池、Pipeline、PubSub、Sentinel/Cluster、模块命令、asyncio Future 调度。
- 原生层只负责连接/传输、hiredis 协议解析、原始回复 → VM 值转换、TLS 与异步事件桥；脚本层不接触 `redisReply*`/`redisContext*`。
- 顶层 `redis` 导出：`Redis`、`StrictRedis`（`Redis` 别名）、`Connection`、`SSLConnection`、`UnixDomainSocketConnection`、`ConnectionPool`、`BlockingConnectionPool`、`Sentinel`、`SentinelConnectionPool`、`SentinelManagedConnection`、`SentinelManagedSSLConnection`、`RedisCluster`、`ClusterNode`、`from_url`、`__version__`（`"8.2.1"`）、`VERSION`，以及全部 `redis.exceptions` 异常类。
- `redis.asyncio` 导出：`Redis`、`StrictRedis`、`Connection`、`SSLConnection`、`UnixDomainSocketConnection`、`ConnectionPool`、`BlockingConnectionPool`、`Pipeline`、`PubSub`、`RedisCluster`、`ClusterNode`、`ClusterPipeline`、`Sentinel`、`SentinelConnectionPool`、`SentinelManagedConnection`、`SentinelManagedSSLConnection`、`from_url`、`create_redis` 及异常类。

### 2.2 推荐导入方式

```python
import redis
import redis.asyncio as aioredis
from redis import Redis, ConnectionPool, BlockingConnectionPool
from redis.exceptions import (
    RedisError, ConnectionError, TimeoutError, ResponseError,
    AuthenticationError, DataError, PubSubError, WatchError,
)
from redis.sentinel import Sentinel
from redis.cluster import RedisCluster, ClusterNode
from redis.crc import key_slot, REDIS_CLUSTER_HASH_SLOTS
from redis.commands.json.path import Path
from redis.commands.search import Query, TextField, NumericField
```

---

## 3. 连接与连接参数

### 3.1 `redis.Redis` 构造参数

```python
r = redis.Redis(
    host='localhost',
    port=6379,
    db=0,
    password=None,
    socket_timeout=None,
    socket_connect_timeout=None,
    socket_keepalive=False,
    socket_keepalive_options=None,
    connection_pool=None,
    unix_socket_path=None,
    encoding='utf-8',
    encoding_errors='strict',
    decode_responses=False,
    protocol=None,
    legacy_responses=True,
    client_name=None,
    health_check_interval=0,
    retry_on_timeout=False,
    ssl=False,
    ssl_ca_certs=None,
    ssl_ca_path=None,
    ssl_certfile=None,
    ssl_keyfile=None,
    ssl_cert_reqs='required',
    ssl_check_hostname=True,
    ssl_minimum_version=None,
    ssl_ciphers=None,
    server_hostname=None,
    single_connection_client=False,
    connection_class=None,
    max_connections=None,
    **kwargs,
)
```

常用参数：

| 参数 | 说明 |
|---|---|
| `host` / `port` / `db` | TCP 主机、端口与默认数据库编号（默认 `localhost`/`6379`/`0`） |
| `username` / `password` | 认证凭据；`username` 通过 `**kwargs` 传入（RESP3 `HELLO ... AUTH user pass`；RESP2 `AUTH user pass`，旧服务端回退单参 `AUTH pass`） |
| `unix_socket_path` | Unix socket 路径；也可用 `UnixDomainSocketConnection` 或 `unix://` URL |
| `socket_timeout` / `socket_connect_timeout` | 读写超时 / 连接超时（秒；支持小数） |
| `socket_keepalive` / `socket_keepalive_options` | `socket_keepalive` 透传到底层；`socket_keepalive_options` 仅接收保存，**当前不生效**（见 §11） |
| `connection_pool` | 使用已有 `ConnectionPool` 实例；提供后其余连接参数由池决定 |
| `encoding` / `encoding_errors` | 命令参数与响应解码的编码/错误策略（默认 `utf-8`/`strict`） |
| `decode_responses` | 是否递归把响应 `bytes` 解码为 `str`（默认 `False`） |
| `protocol` | `None`（默认按 RESP3，可回退）、`2`（强制 RESP2）、`3`（强制 RESP3，失败不降级）；其他值抛 `ConnectionError` |
| `legacy_responses` | 默认 `True`：使用 redis-py legacy 响应形状；`False` 使用 unified 形状（如 `ZRANGE WITHSCORES` 返回列表对） |
| `client_name` | 连接握手后发送 `CLIENT SETNAME` |
| `health_check_interval` | 连接借用前/周期健康检查间隔（秒）；到期发送 `PING`，失败丢弃并重连 |
| `retry_on_timeout` | 仅保存参数，**当前不做自动重试/退避**（见 §11） |
| `ssl` 及 `ssl_*` | TLS 连接；详见 §8 |
| `connection_class` | 自定义连接类（默认 `Connection`；`SSLConnection`/`UnixDomainSocketConnection` 或自定义子类） |
| `max_connections` | 新建连接池时的最大连接数（默认 `100`） |
| `lib_name` / `lib_version` | 可选：握手时发送 `CLIENT SETINFO LIB-NAME/LIB-VER`（老服务端不支持时吞掉错误） |
| `single_connection_client` | 兼容参数；当前实现仍通过连接池借用（见 §11） |

- `redis.Redis` 是惰性连接：构造时不连接，首次命令从池借出连接并 `connect()`。
- `StrictRedis` 是 `Redis` 的别名（`redis.StrictRedis is redis.Redis`）。
- `from_pool(connection_pool)` 可复用已有连接池构造客户端。

### 3.2 `from_url` 与连接串

```python
r = redis.Redis.from_url(
    'redis://user:pass@127.0.0.1:6380/2?protocol=2&decode_responses=true'
    '&socket_timeout=1.5&health_check_interval=7&max_connections=3',
    socket_timeout=9.9,     # 被查询串 socket_timeout=1.5 覆盖
)
print(r.get_connection_kwargs()['socket_timeout'])   # 1.5

pool = redis.ConnectionPool.from_url('unix:///tmp/redis.sock?db=1&max_connections=5')
# pool.connection_class 为 UnixDomainSocketConnection，unix_socket_path='/tmp/redis.sock'

ssl_r = redis.Redis.from_url('rediss://example.com:6380/0?socket_connect_timeout=2.5')
# connection_class 为 SSLConnection
```

支持三种 scheme：

| URL | 说明 |
|---|---|
| `redis://[user[:password]@]host[:port][/db][?query]` | 普通 TCP 连接；`/db` 解析为 `db` |
| `rediss://...` | TLS 连接，自动使用 `SSLConnection` |
| `unix:///path/to/socket[?query]` | Unix socket，自动使用 `UnixDomainSocketConnection` |

- 查询串参数会被解析为对应类型（`db`、`port`、`socket_timeout`、`socket_connect_timeout`、`socket_keepalive`、`retry_on_timeout`、`max_connections`、`health_check_interval`、`decode_responses`、`ssl_check_hostname`、`protocol`、`legacy_responses` 等；其他值保持字符串）。
- **查询串参数优先于关键字实参**（与 redis-py 行为一致）：如上例 URL 中 `socket_timeout=1.5` 覆盖关键字 `socket_timeout=9.9`。
- `Redis.from_url`、`ConnectionPool.from_url`、`redis.asyncio.Redis.from_url`、异步连接池 `from_url` 均支持；`redis.from_url(url, **kwargs)` 等价于 `Redis.from_url`。
- URL 中的用户名/口令会做百分号解码；`rediss://` 不自动提供 CA 证书，需通过 `ssl_ca_certs` 等参数或系统信任库验证（见 §8）。

### 3.3 握手与协议协商

连接建立后（`Connection.connect()` / 池首次借用）按以下顺序握手：

1. `protocol >= 3`（默认或显式 3）：
   - 发送 `HELLO 3`；有 `password` 时附带 `AUTH <username 或 default> <password>`。
   - 若服务端返回 `ResponseError` 且消息（忽略大小写、去掉前导 `err `）包含 `unknown command` 或 `noproto`：
     - 仅当用户**未显式指定 `protocol`** 时降级为 `protocol=2`、`_resp2_fallback=True`；
     - 显式 `protocol=3` 直接抛错，不降级。
   - RESP3 握手成功：若 `db != 0` 发送 `SELECT db`；若配置 `client_name` 发送 `CLIENT SETNAME`；若提供 `lib_name`/`lib_version` 发送 `CLIENT SETINFO`（错误吞掉）；握手回复保存在 `conn.handshake_metadata`。
2. RESP2 路径（显式 `protocol=2` 或 RESP3 降级）：
   - 有密码时发送 `AUTH`；若带 `username` 先尝试 `AUTH username password`，遇到参数个数错误回退单参 `AUTH password`；
   - `SELECT db`（`db != 0`）、`CLIENT SETNAME`、可选 `CLIENT SETINFO`。

```python
c = redis.Connection(host='127.0.0.1', port=6379, protocol=2)
c.connect()
print(c.protocol)              # 2
c.send_command('GET', 'k')
print(c.read_response())       # b'v'（decode_responses=False）
c.disconnect()
```

- 默认 `protocol=None` 时 `conn.protocol == 3`；发生自动降级后 `conn.protocol == 2`、`conn._resp2_fallback == True`（测试/诊断用）。
- 握手失败会断开连接并抛出对应异常；显式 `protocol` 非 2/3 抛 `redis.exceptions.ConnectionError('protocol must be either 2 or 3')`。

### 3.4 编码与解码（Encoder）

`Encoder` 规则（`redis._parsers.encoders.Encoder`，同步/异步连接共用）：

| 输入 | 行为 |
|---|---|
| `str` | 按 `encoding`/`encoding_errors` 编码为 `bytes`（默认 UTF-8/strict） |
| `bytes` / `bytearray` / `memoryview` | 原样作为命令参数（支持内嵌 NUL，二进制安全） |
| `int` / `float` | `repr(value).encode()`（如 `5` → `b'5'`，`2.5` → `b'2.5'`） |
| `bool` | 显式拒绝，抛 `redis.exceptions.DataError`（避免把 `True` 当 `1`） |
| 其他（`None`、`dict`、`list` 等） | 抛 `redis.exceptions.DataError` |

- 响应解码在脚本层进行：原生层叶子字符串一律返回 `bytes`；`decode_responses=True` 时递归解码 `bytes`/`bytearray` 为 `str`，覆盖 list/tuple/dict 的键和值；`int`/`float`/`bool`/`None` 保持不变。
- `decode_responses=False` 时 `GET` 返回 `bytes`，但 `PING`/`SET`/`EXPIRE` 等由响应回调返回 `bool`，`INCR` 返回 `int`，`HGETALL` 返回 `{bytes: bytes}`。
- `encoding_errors` 可设为 `'replace'` 等（如 `decode_responses=True, encoding='utf-8', encoding_errors='replace'` 时非法字节解码为 `\ufffd`）。
- `redis._parsers.encoders.Encoder` 可通过 `r.get_encoder()` / `pool.get_encoder()` 获取。

### 3.5 连接对象 `Connection`

`redis.Connection`（同步）与 `redis.asyncio.Connection`（异步）是池内实际连接对象，也可直接使用：

```python
# 同步直接使用（不经过连接池）
c = redis.Connection(host='127.0.0.1', port=6379, protocol=2)
c.connect()
print(c.is_connected)          # True
c.send_command('SET', 'k', 'v')
print(c.read_response())       # b'OK'（decode_responses=True 时为 'OK'）
c.disconnect()

# 异步直接使用
async def demo():
    ac = aioredis.Connection(host='127.0.0.1', port=6379, protocol=2)
    await ac.connect()
    print(await ac.send_command('GET', 'k'))   # b'v'
    await ac.aclose()
```

同步 `Connection` 主要成员：

| 成员 | 说明 |
|---|---|
| `connect()` / `disconnect()` / `close()` | 建立/断开连接（幂等）；`reset()` 断开后重连 |
| `is_connected` | 是否已连接 |
| `send_command(*args, **options)` | 编码并发送命令（不读取回复） |
| `read_response(disable_decoding=False, timeout=None, disconnect_on_error=True, push_request=False)` | 读取一条回复；服务端错误转为异常；`push_request=True` 时接受 RESP3 PUSH |
| `append_command(*args)` / `flush_buffered(timeout=None)` | Pipeline 批量打包用：仅写入缓冲 / 刷新发送 |
| `health_check(timeout=None)` | 按 `health_check_interval` 发送 `PING` 检查；失败断开并抛错 |
| `can_read(timeout=0)` | 当前实现保守返回 `False`（无 peek 原语） |
| `encode_command(*args)` | 编码命令参数；首参可含空格（如 `'CONFIG GET'` 拆成多 token） |
| `protocol` / `handshake_metadata` / `_resp2_fallback` | 当前协议版本 / 握手回复 / 是否 RESP2 自动回退 |
| `__enter__/__exit__` | 进入时 `connect()`，退出时 `disconnect()` |
| `UnixDomainSocketConnection(path='', **kwargs)` | Unix socket 连接类 |
| `SSLConnection(**kwargs)` | 自动置 `ssl=True` 的 TLS 连接类 |

异步 `Connection` 额外/不同成员：

| 成员 | 说明 |
|---|---|
| `async connect()` / `await disconnect()` / `await aclose()` / `await close()` | 异步连接/断开；`reset()` 异步重连 |
| `queue_command(*args)` | 入队命令，返回绑定该命令的 raw Future（不等待） |
| `await finish_response(raw_fut, disable_decoding=False)` | 等待并转换回复 |
| `await send_command(*args)` | 发送单条命令并等待转换后的应答（不等同同步的 send/read 分离形态） |
| `enable_pubsub_listener(callback)` / `send_pubsub_command(*args)` | PubSub 专用持久监听 token（由异步 PubSub 使用） |
| `await health_check()` | 异步健康检查 |

### 3.6 连接池

```python
pool = redis.ConnectionPool(
    host='127.0.0.1', port=6379, db=0, protocol=2,
    max_connections=100,
)
r = redis.Redis(connection_pool=pool)
# 或 r = redis.Redis.from_pool(pool)

conn = pool.get_connection()       # 借出连接（自动 ensure_connection）
conn.send_command('PING')
conn.read_response()
pool.release(conn)                 # 归还（LIFO 空闲列表）
pool.disconnect()                  # 断开所有连接
```

- `ConnectionPool(connection_class=Connection, max_connections=None, **connection_kwargs)`：`max_connections` 默认 `100`，必须是非负整数；空闲连接 LIFO 复用；创建数超过上限时抛 `MaxConnectionsError("Too many connections")`。
- `get_connection(command_name=None, *keys, **options)`：借出连接并确保已连接；若 `health_check_interval` 到期，先做健康检查，失败则断开并重连（同对象重连）；空闲连接若有异常状态也会重新连接。
- `release(connection)`：归还连接；`_discard(connection)`（内部）/出错路径会断开并减少创建计数；`disconnect(inuse_connections=True)` / `close()` / `reset()` 断开空闲（及可选在用）连接。
- `from_url(url, **kwargs)`：按 URL 创建池（`unix://`/`rediss://` 选择连接类，查询串覆盖 kwargs）。
- `get_encoder()` / `get_protocol()` / `make_connection()` / `ensure_connection()` 等可用于自定义扩展。
- **`BlockingConnectionPool(max_connections=50, timeout=20, connection_class=Connection, queue_class=None, **connection_kwargs)`**：
  - 池满时同步实现只能 `time.sleep` 直到 `timeout` 到期，然后抛 `ConnectionError("No connection available.")`；单 VM 同步执行期间没有其他执行流能归还连接，因此它不会真正“阻塞后被唤醒”；`timeout=None` 会一直等待（不建议在单 VM 主线程使用）。
  - 异步 `redis.asyncio.BlockingConnectionPool` 用 `asyncio` Future 实现真实排队等待（`await get_connection()` 可被 `release()` 唤醒；超时抛 `ConnectionError("No connection available.")`）；异步 `ConnectionPool` 在池满时也通过 Future 等待。
- 池只在本 VM 内有效，不能跨 `threads` VM 共享（插件对象不可跨 VM 传递）。

---

## 4. 基本命令与响应

### 4.1 通用执行与响应回调

```python
r.execute_command('SET', 'k', 'v')       # 返回 True（SET 响应回调）
r.execute_command('GET', 'k')            # b'v' 或 'v'
r.execute_command('CONFIG GET', 'maxmemory')  # 首参含空格会被拆分为 CONFIG + GET
```

- `execute_command(*args, **options)` 把参数编码后发送，按命令名查客户端私有响应回调表并返回转换后的值；`options` 会传给回调（如 `withscores=True`、`score_cast_func=int`）。
- 特殊 option：`NEVER_DECODE=True` 跳过 `decode_responses` 解码；`EMPTY_RESPONSE=default` 在 `ResponseError` 时返回默认值而不是抛错（Redis 内部/PubSub 等使用）。
- `set_response_callback(command, callback)` 覆盖当前客户端私有回调表（不影响其他客户端/全局表）；`get_response_callbacks()` 返回当前表。
- 默认 `legacy_responses=True`：协议版本决定使用哪张兼容回调表（默认 RESP3 走 `RESP3toRESP2Legacy`，显式 RESP3 走 RESP3 表，RESP2 走 RESP2 表）；`legacy_responses=False` 使用 unified 表。常见差异：`ZRANGE ... WITHSCORES` 在 legacy RESP2 下返回 `[(member, score), ...]`，在 `legacy_responses=False` 下返回 `[[member, score], ...]`（且 RESP3 响应可包含浮点分数）。
- 如果连接发生自动 RESP2 回退（`_resp2_fallback`），该连接按 RESP2 对应表选择回调（不修改共享映射，也不覆盖用户通过 `set_response_callback` 注册的私有项）；回调表查找不区分命令名大小写，复合命令方法以单 token 键注册（如 `"CONFIG GET"`）。

### 4.2 常用命令分组

客户端通过多个命令 mixin 提供 redis-py 风格方法，主要包括：

| 分组 | 常用方法 |
|---|---|
| Strings | `get`、`set`、`setnx`、`setex`、`psetex`、`getset`、`getdel`、`getex`、`mget`、`mset`、`msetnx`、`incr`、`incrby`、`incrbyfloat`、`decr`、`decrby`、`append`、`strlen`、`getrange`、`setrange` |
| Keys | `exists`、`delete`、`unlink`、`type`、`expire`、`pexpire`、`expireat`、`pexpireat`、`ttl`、`pttl`、`persist`、`rename`、`renamenx`、`keys`、`randomkey`、`touch`、`dbsize`、`scan`、`scan_iter` |
| Lists | `lpush`、`rpush`、`lpushx`、`rpushx`、`lpop`、`rpop`、`llen`、`lrange`、`lindex`、`lset`、`lrem`、`ltrim`、`linsert`、`lpos`、`lmove`、`rpoplpush` |
| Hashes | `hset`、`hsetnx`、`hmset`、`hget`、`hmget`、`hgetall`、`hdel`、`hexists`、`hincrby`、`hincrbyfloat`、`hkeys`、`hvals`、`hlen`、`hrandfield`、`hscan`、`hscan_iter` |
| Sets | `sadd`、`srem`、`smembers`、`sismember`、`scard`、`spop`、`srandmember`、`sinter`、`sunion`、`sdiff`、`sinterstore`、`sunionstore`、`sdiffstore`、`smove`、`sscan`、`sscan_iter` |
| Sorted Sets | `zadd`、`zrem`、`zscore`、`zmscore`、`zrank`、`zrevrank`、`zcard`、`zcount`、`zincrby`、`zrange`、`zrevrange`、`zrangebyscore`、`zrevrangebyscore`、`zremrangebyrank`、`zremrangebyscore`、`zpopmax`、`zpopmin`、`zscan`、`zscan_iter` |
| Bitmaps / HLL | `setbit`、`getbit`、`bitcount`、`bitop`、`bitpos`、`pfadd`、`pfcount`、`pfmerge` |
| Geo | `geoadd`、`geopos`、`geodist`、`geohash`、`geosearch`、`georadius` |
| Server | `ping`、`echo`、`info`、`select`、`flushdb`、`flushall`、`save`、`bgsave`、`lastsave`、`time`、`config_get`、`config_set`、`config_resetstat`、`client_list`、`client_list_iter`、`client_getname`、`client_getredir`、`client_reply`、`client_id`、`client_setname`、`client_setinfo`、`client_info`、`client_kill`、`client_kill_filter`、`client_pause`、`client_unpause`、`client_no_evict`、`client_no_touch`、`client_unblock` |
| PubSub 管理 | `publish`、`pubsub_channels`、`pubsub_numsub`、`pubsub_numpat` |
| Scripting | `eval`、`evalsha`、`script_load`、`script_exists`、`script_flush`、`script_kill`、`register_script` |
| Streams | `xadd`、`xlen`、`xack`、`xdel`、`xrange`、`xrevrange`、`xread`、`xreadgroup`、`xtrim`、`xgroup_create`、`xgroup_destroy`、`xgroup_setid`、`xgroup_createconsumer`、`xgroup_delconsumer`、`xinfo_stream`、`xinfo_groups`、`xinfo_consumers`、`xclaim`、`xautoclaim`、`xpending`、`xpending_range` |
| Sentinel 命令 | `sentinel`、`sentinel_get_master_addr_by_name`、`sentinel_master`、`sentinel_masters`、`sentinel_monitor`、`sentinel_remove`、`sentinel_sentinels`、`sentinel_set`、`sentinel_slaves`、`sentinel_reset`、`sentinel_failover`、`sentinel_ckquorum`、`sentinel_flushconfig` |

### 4.3 常见响应形状

以下以 `decode_responses=False`（默认）为例；`decode_responses=True` 时 `bytes` 叶子变为 `str`：

```python
r.set('k', 'v')                       # True
r.get('k')                            # b'v' 或 'v'
r.exists('a', 'b')                    # int
r.expire('k', 60)                     # True/False
r.ttl('k')                            # int（-2 不存在，-1 无过期）
r.mget('a', 'b')                      # [b'1', None]
r.incr('n')                           # int
r.hset('h', mapping={'f1': 'v1'})     # int（新增字段数）
r.hgetall('h')                        # {b'f1': b'v1'}（dict）
r.hscan('h', 0)                       # (cursor, {field: value})
r.sadd('s', 'a', 'b')                 # int
r.smembers('s')                       # {b'a', b'b'}（set）
r.zadd('z', {'a': 1, 'b': 2})         # int
r.zscore('z', 'a')                    # float
r.zrange('z', 0, -1, withscores=True) # [(b'a', 1.0), (b'b', 2.0)]
r.zrange('z', 0, -1, withscores=True, score_cast_func=int)  # [(b'a', 1), (b'b', 2)]
r.scan(0)                             # (cursor, [keys...])
r.scan_iter(match='user:*')           # 生成器，逐 key 产出
r.config_get('maxmemory')             # {'maxmemory': '0'}（回调已转 str）
r.info('server')                      # dict（字符串键/值；部分字段如 list 会转列表）
r.client_list()                       # [dict, ...]（解析 name=value 行）
r.time()                              # (seconds, microseconds)
```

- 集合类命令：`SMEMBERS`/`SINTER`/`SUNION`/`SDIFF` 返回 `set`（元素 bytes/str）；`ZRANGE WITHSCORES` 返回 `(member, score)` 列表（legacy）；`HGETALL`/`CONFIG GET` 返回 `dict`；`INFO` 返回 `dict`；`CLIENT LIST` 返回 `dict` 列表。
- `scan`/`hscan`/`sscan`/`zscan` 返回 `(cursor, data)`，其中 `hscan` 的 data 为 dict，`zscan` 为 `[(member, score), ...]`；`*scan_iter` 是生成器（异步客户端提供异步生成器版本）。
- 参数校验错误（如 `SET` 同时传 `ex` 和 `px`/`nx` 和 `xx`、`ZADD` 冲突选项、`XADD` 空 fields、`XREAD` 空 streams、`XTRIM` 缺少 `maxlen`/`minid`、`client_kill_filter()` 无过滤条件等）会抛 `redis.exceptions.DataError`，不会发送命令。

示例：

```python
r.set('k', 'v', ex=10, nx=True)             # True；互斥选项冲突抛 DataError
r.set('k', 'v', xx=True, get=True)          # 返回旧值（无旧值返回 None）
r.mget('a', 'b')                            # 等价 r.mget(['a', 'b'])
r.mset({'a': 1, 'b': 2})                    # 也可 r.mset(a=1, b=2)
r.hset('h', 'f1', 'v1')                     # 单字段
r.hset('h', mapping={'f2': 'v2'})           # 映射
r.zadd('z', {'a': 1, 'b': 2})               # 映射；支持 nx/xx/ch/incr/gt/lt
r.geoadd('g', [(13.361389, 38.115556, 'Palermo')])
```

### 4.4 Lua 脚本与 Streams 示例

```python
# Lua 脚本：自动缓存 SHA；遇到 NOSCRIPT 自动重新 SCRIPT LOAD 并重试
script = r.register_script("return redis.call('GET', KEYS[1])")
print(script(keys=['k'], args=[]))

# 直接执行
print(r.eval("return 1", 0))
print(r.script_load("return 1"))
print(r.script_exists(r.script_load("return 1")))

# Streams
entry_id = r.xadd('events', {'type': 'login', 'user': 'alice'})
print(entry_id)                        # 如 b'1000-0'
print(r.xlen('events'))
print(r.xrange('events', '-', '+', count=10))
print(r.xread({'events': '0-0'}, count=10))
r.xgroup_create('events', 'workers', '$', mkstream=True)
print(r.xreadgroup('workers', 'c1', {'events': '>'}))
print(r.xack('events', 'workers', entry_id))
print(r.xinfo_stream('events'))
print(r.xpending('events', 'workers'))
```

- `xadd(name, fields, id='*', maxlen=None, approximate=True, ...)` 的 `fields` 必须是非空 dict；`maxlen`/`minid` 互斥；`xrange`/`xrevrange` 的 `count` 必须为正整数。
- `xrange`/`xrevrange` 返回 `[(entry_id, {field: value}), ...]`；`xread` 返回 `[[stream_name, [(id, fields), ...]], ...]`（无数据返回 `[]`）；`xreadgroup` 返回同形；`xinfo_stream` 返回 dict；`xinfo_groups`/`xinfo_consumers` 返回 dict 列表；`xpending` 返回 dict（`pending`/`min`/`max`/`consumers`）；`xpending_range` 返回 `{'message_id','consumer','time_since_delivered','times_delivered'}` 列表。
- RESP3 legacy 下 `XREAD` 的 map 会被转换成与 RESP2 一致的列表形状。

---

## 5. 事务与 Pipeline

### 5.1 事务 Pipeline（默认）

```python
with r.pipeline() as p:
    p.set('k', 'v')
    p.incr('n')
    p.get('k')
    print(len(p))                 # 3
    results = p.execute()
print(results)                    # [True, 1, b'v']（decode_responses=False）
```

- `r.pipeline(transaction=True, shard_hint=None)` 返回 `Pipeline`（继承全部命令 mixin）；命令方法链式返回 `p` 自身并入队。
- `execute(raise_on_error=True)` 默认把 `MULTI` + 命令 + `EXEC` 一次性发送；返回结果列表按命令顺序应用各命令响应回调。
- `EXEC` 返回 `None`（WATCH 被修改）时抛 `WatchError("Watched variable changed.")`。
- `raise_on_error=True`（默认）时遇到 `ResponseError` 会抛出第一个错误，并在异常消息中标注 `Command # N (<命令>) of pipeline caused error: ...`；`raise_on_error=False` 时把异常实例放在结果列表对应位置。
- 执行结束或异常后清理命令栈；`with p:` 退出自动 `reset()`（丢弃未执行命令、UNWATCH、归还连接）。

### 5.2 WATCH / MULTI / EXEC

```python
r = redis.Redis(host='127.0.0.1', port=6379, decode_responses=True)
with r.pipeline() as p:
    p.watch('balance')
    current = int(p.get('balance') or 0)   # WATCH 后、MULTI 前的读取立即执行
    p.multi()
    p.set('balance', current + 10)
    try:
        p.execute()
    except redis.WatchError:
        print('balance 被并发修改，事务已中止')
```

- `p.watch(*names)`：发送 `WATCH`；WATCH 后到 `multi()` 前的读取命令立即在独占连接上执行（返回实际值，而不是入队）。
- `p.multi()`：显式开启事务（`explicit_transaction=True`）；必须在 WATCH 后、命令入队前调用（若有已入队命令会报错）。
- `p.unwatch()`：取消监视（`watching=False` 时直接返回 `True`）。
- `p.discard()`：清空命令栈并发送 `DISCARD`。
- `p.reset()` / `p.close()`：清空命令栈、UNWATCH、归还独占连接；`with p:` 退出时调用。
- WATCH 期间连接错误会丢弃连接并抛 `WatchError("A connection error occurred while watching one or more keys")`。

### 5.3 非事务 Pipeline

```python
p = r.pipeline(transaction=False)
p.set('k', 'v')
p.execute_command('BAD')      # 模拟服务端错误
p.get('k')
out = p.execute(raise_on_error=False)
# out[0] 为 True，out[1] 为 ResponseError 实例，out[2] 为 b'v'
```

- `transaction=False` 不发送 `MULTI/EXEC`，把命令批量打包发送并逐条读取回复；适合吞吐优化。
- 错误处理与事务 Pipeline 相同：`raise_on_error=False` 把 `ResponseError` 留在结果列表；`raise_on_error=True` 抛出并标注命令序号。
- 若读取过程中发生协议/回调异常，驱动会丢弃连接，避免未读完的回复污染池中后续命令。

### 5.4 异步 Pipeline

```python
p = r.pipeline()
p.set('k', 'v')          # 同步入队（返回 p，支持链式）
p.incr('n')
p.get('k')
out = await p.execute()  # 批量收发并等待

async with r.pipeline(transaction=False) as ap:
    ap.set('k', 'v')
    ap.get('k')
    print(await ap.execute())
```

- 异步 Pipeline 的命令方法仍同步入队（`p.set(...)` 不 `await`），只有 `await p.execute()` 批量收发；`async with` 退出 `await reset()`。
- 异步 `watch`/`unwatch`/`discard`/`reset` 为协程：`await p.watch('k')`、`await p.reset()`；`p.multi()` 为同步方法。
- 异步 `execute()` 支持 `raise_on_error=True/False`、`WatchError`、事务/非事务及回调应用，语义与同步一致。

---

## 6. PubSub

### 6.1 基本用法

```python
r = redis.Redis(host='127.0.0.1', port=6379, protocol=2, decode_responses=True)
ps = r.pubsub()

ps.subscribe('news')                # 返回 None；实际发送 SUBSCRIBE
msg = ps.get_message(timeout=1.0)   # 订阅确认
print(msg)
# {'type': 'subscribe', 'pattern': None, 'channel': 'news', 'data': 1}

# 另一个连接发布后：
msg = ps.get_message(ignore_subscribe_messages=True, timeout=5.0)
print(msg)
# {'type': 'message', 'pattern': None, 'channel': 'news', 'data': 'hello'}

ps.unsubscribe('news')
ps.close()
```

- `r.pubsub()` 创建 `PubSub`，使用**专用连接**（不复用普通命令连接；从池的连接类与参数创建非阻塞连接，但不占用池槽位）；`ps.subscribed` 表示当前是否有订阅。
- `subscribe(*args, **kwargs)` / `psubscribe` / `ssubscribe`：支持多个频道/模式（`*args` 可为字符串或列表）；`**kwargs` 形式 `ps.subscribe(**{'news': handler})` 可为频道注册回调（回调接收归一化消息 dict，处理后 `get_message` 返回 `None`）。
- `unsubscribe` / `punsubscribe` / `sunsubscribe`：指定名称或留空取消全部。
- `get_message(ignore_subscribe_messages=False, timeout=0.0)`：
  - `timeout=0.0`：非阻塞（立即返回当前可用消息或 `None`）；
  - `timeout=None`：阻塞等待消息；
  - `timeout>0`：最多等待指定秒数；超时返回 `None`，连接与未到帧保持可用。
  - `ignore_subscribe_messages=True` 或构造时传 `ignore_subscribe_messages=True` 会过滤 subscribe/unsubscribe/psubscribe/punsubscribe 等确认消息。
- `listen()`：生成器，在仍有订阅时持续产出消息（不产出被回调处理或忽略的确认消息）。
- `handle_message(response, ignore_subscribe_messages=False)`：把原始 RESP 帧归一化为消息 dict 并更新订阅状态、调用 handler。
- 消息 dict 形状：`{'type', 'pattern', 'channel', 'data'}`；`pmessage` 有 `pattern`；`pong` 的 `channel` 为 `None`、`data` 为 ping 参数；`smessage` 为分片频道消息。
- `ping(message=None)`：发送 PubSub ping（注意返回值为 `None`，响应通过 `get_message`/`listen` 以 `pong` 消息出现）。
- `close()` / `reset()`：断开专用连接并清空订阅状态；`with ps:` 退出自动 `reset()`。

### 6.2 RESP2 与 RESP3

- RESP2 订阅消息为普通数组（`['message', channel, payload]`）；RESP3 为 PUSH 帧（`['message', channel, payload]` 语义相同，以 `>` 帧传输）。`PubSub` 在脚本层统一归一化为同一 dict 形状，RESP2/RESP3 调用方式一致。
- RESP3 默认协议（`protocol=None`）下握手会发送 `HELLO 3`；若服务端不支持会按 §3.3 回退 RESP2。

### 6.3 后台线程监听 `run_in_thread`

```python
ps = r.pubsub()
t = ps.run_in_thread(sleep_time=0.01, daemon=True)
ps.subscribe('news')
msg = ps.get_message(timeout=10.0)
print(msg)
ps.unsubscribe('news')
ps.close()
t.join(timeout=10.0)
```

- `run_in_thread(sleep_time=0, daemon=False, exception_handler=None, queue_capacity=64, queue_slot_size=65536)` 返回 `PubSubWorkerThread`（也直接导出/可构造）。
- 底层在独立 `threads` VM 线程中运行监听循环与独立连接；主线程与子线程通过 `thread_shared` 队列双向传递帧与控制命令（subscribe/unsubscribe/ping/stop）。
- 主线程通过 `ps.get_message()` / `ps.listen()` 消费帧；**消息回调在主线程消费时派发**，不会在子线程调用主 VM 回调（子线程是独立 VM）。
- `stop()` 通知子线程停止；`join(timeout=None)` 等待退出；`is_alive()` 检查存活；`ps.close()`/`reset()` 也会停止并 join worker。
- `exception_handler(exc, pubsub, thread)`：worker 连接错误时回调；未提供时主线程 `get_message` 抛 `ConnectionError`。
- `queue_capacity` 默认 64、`queue_slot_size` 默认 65536 字节（单帧上限）；帧超过槽大小或队列满时可能丢失/阻塞，按需调大。
- 启动前已订阅的频道/模式会在 worker 连接建立后重放订阅；运行中 `subscribe`/`unsubscribe`/`ping` 经控制队列发给 worker。

### 6.4 健康检查

- 普通连接：`health_check_interval>0` 时，池借用连接前调用 `connection.health_check()`（到期发送 `PING`）；失败断开并重连。
- PubSub：到期发送 `PING redis-py-health-check` 并忽略对应的 `pong` 回复；同步/异步 PubSub 均支持。
- 异步 PubSub 同样支持 `health_check_interval`，在 `get_message`/读取路径检查。

---

## 7. 异步编程（`redis.asyncio`）

### 7.1 实现架构

- 原生异步连接基于 hiredis `redisAsyncContext` + 自定义 `redisAsyncEv` 适配器：
  - `addRead`/`delRead`/`addWrite`/`delWrite` → 宿主 `aio_watch_cb` / `aio_unwatch`；
  - 事件循环就绪回调调用 `redisAsyncHandleRead` / `redisAsyncHandleWrite`；
  - `owner` 为原生连接对象自身，对象 GC 时宿主自动摘除 watch 登记并丢弃排队回调；`cleanup` 释放适配器状态。
- 脚本层维护 `token → asyncio.Future` 映射：原生完成回调把转换后的值/错误交给脚本 dispatcher，由脚本 `set_result` / `set_exception`。
- **所有回调都在 owner 事件循环线程执行，不创建后台线程**；不建后台同步线程，全部事件驱动。
- 连接/命令超时与任务取消由脚本层 `asyncio.wait_for` / Future 取消驱动：
  - 等待方取消（含 `wait_for` 超时）→ 放弃该命令并断开整条连接（迟到回复随连接丢弃）；
  - 其他在途 Future 以 `ConnectionError` 失败；
  - `socket_timeout` 超时抛 `redis.exceptions.TimeoutError("Timeout reading from host:port")` 并断开连接。
- Windows `WSAPoll` 对失败的非阻塞 connect 可能不报可写就绪，因此异步连接在 connect 期同时关注读/写就绪并在 `start()` 立即探测一次；本机回环未监听端口可能表现为 connect 超时，脚本层 `socket_connect_timeout` 到期报 `TimeoutError("Timeout connecting to server")`。
- 异步连接不复用同步 `Connection.send_command/read_response` 分离形态，而使用 `queue_command` + `finish_response`；`await conn.send_command(...)` 是单条命令的发送并等待便捷方法。
- `redis.asyncio` 的 `Pipeline`/`PubSub`/`ConnectionPool`/`BlockingConnectionPool`/`RedisCluster`/`Sentinel` 均为异步版本；模块命名空间返回 `AsyncJSON`/`AsyncSearch`/`AsyncBFBloom` 等异步命名空间。

### 7.2 基本客户端与命令

```python
import asyncio
import redis.asyncio as aioredis


async def main():
    r = aioredis.Redis(
        host='127.0.0.1', port=6379, protocol=2, decode_responses=True,
    )
    try:
        print(await r.ping())             # True
        await r.set('k', 'v')
        print(await r.get('k'))           # v

        # 同一连接上的并发命令：按 token 对应，结果按 await 顺序返回
        a, b, c = await asyncio.gather(
            r.get('k'), r.exists('k'), r.incr('n')
        )
        print(a, b, c)

        # 异步迭代 scan
        async for key in r.scan_iter(match='user:*'):
            print(key)

        # 异步 Lua 脚本
        sc = r.register_script("return 1")
        print(await sc(keys=['k'], args=[]))

        # 异步 Streams
        eid = await r.xadd('events', {'type': 'login'})
        print(await r.xread({'events': '0-0'}))
    finally:
        await r.aclose()


asyncio.run(main())
```

- 所有命令方法返回 awaitable：`await r.get(...)`、`await r.set(...)`、`await r.hset(...)`、`await r.execute_command(...)`；`r.pipeline()` 中的命令入队方法例外（同步返回 `p`）。
- `await r.aclose()` / `await r.close()` 关闭连接池；`async with aioredis.Redis(...) as r:` 退出自动关闭。
- `aioredis.from_url(url, **kwargs)` 返回客户端（同步函数，不 `await`）；`await aioredis.create_redis(url, **kwargs)` 是异步便捷入口。
- `Redis.from_url` 同样支持 `redis://`/`rediss://`/`unix://` 与查询串参数覆盖（查询串优先）。
- `AsyncScript`（`register_script` 返回）与同步 `Script` 同形，`await script(keys=..., args=...)` 自动加载 SHA 并在 `NoScriptError` 时重载。
- 异步 `scan_iter`/`hscan_iter`/`sscan_iter`/`zscan_iter` 为异步生成器（`async for`）。

### 7.3 异步连接、连接池与 Pipeline

```python
async def demo():
    # 直接使用异步连接
    conn = aioredis.Connection(host='127.0.0.1', port=6379, protocol=2)
    await conn.connect()
    print(await conn.send_command('GET', 'k'))   # b'v'
    await conn.aclose()

    # 异步连接池：池满时 Future 排队等待
    pool = aioredis.ConnectionPool(
        host='127.0.0.1', port=6379, protocol=2, max_connections=1,
    )
    r = aioredis.Redis(connection_pool=pool)
    try:
        c1 = await pool.get_connection()
        pool.release(c1)
        print(await r.ping())
    finally:
        await r.aclose()

    # 异步 BlockingConnectionPool：满额等待可被 release 唤醒，超时抛 ConnectionError
    bpool = aioredis.BlockingConnectionPool(
        host='127.0.0.1', port=6379, protocol=2,
        max_connections=1, timeout=5,
    )
    br = aioredis.Redis(connection_pool=bpool)
    try:
        print(await br.ping())
    finally:
        await br.aclose()

    # 异步 Pipeline
    p = r.pipeline(transaction=True)
    p.set('k', 'v')
    p.incr('n')
    p.get('k')
    print(await p.execute())            # [True, ..., b'v']

    async with r.pipeline(transaction=False) as np:
        np.set('k', 'v')
        np.get('k')
        print(await np.execute())
```

- 异步 `ConnectionPool.get_connection()` 是协程：池有空闲则复用，否则在创建数未达上限时新建；满额时创建 Future 等待 `release()`/`discard()` 唤醒；`release(connection)` 是同步方法（唤醒等待者）；`await disconnect()` / `await aclose()` / `await close()` / `await reset()`。
- 异步 `BlockingConnectionPool.get_connection()` 在满额时 `await asyncio.wait_for(fut, timeout)`；`timeout=None` 永久等待；超时抛 `ConnectionError("No connection available.")`。
- 异步 `Pipeline`：`p.set(...)` 同步入队；`await p.execute()` 批量收发；`await p.watch(...)` / `await p.unwatch()` / `await p.discard()` / `await p.reset()`；`p.multi()` 同步；`async with p:` 退出 `await reset()`。

### 7.4 异步 PubSub

```python
async def pubsub_demo():
    r = aioredis.Redis(host='127.0.0.1', port=6379, protocol=2, decode_responses=True)
    ps = r.pubsub()
    try:
        await ps.subscribe('news')
        print(await ps.get_message(timeout=1.0))   # 订阅确认
        # 其他连接 publish 后：
        msg = await ps.get_message(ignore_subscribe_messages=True, timeout=5.0)
        print(msg)

        async for msg in ps.listen():              # 持续监听
            print(msg)
            break

        await ps.unsubscribe('news')
    finally:
        await ps.aclose()
        await r.aclose()
```

- 异步 PubSub 使用专用异步连接 + `enable_pubsub_listener` 持久 token 监听；原生层经 hiredis 订阅回调接收 RESP2 数组 / RESP3 PUSH 帧，脚本层归一化为同一 dict 消息形状。
- `await ps.subscribe` / `psubscribe` / `ssubscribe` / `unsubscribe` / `punsubscribe` / `sunsubscribe` / `ping` / `get_message` / `reset` / `aclose`；`get_sharded_message` 是 `get_message` 别名。
- `async for msg in ps.listen()` 持续产出消息；`async with ps:` 退出自动 `reset()`。
- 分片订阅 `ssubscribe`/`sunsubscribe` 在 RESP2 数组与 RESP3 PUSH 下均支持（原生层在 hiredis 公开的 `redisAsyncContext.sub.channels` 回调字典补登记分片频道并启用 RESP3 push 回调，不改 `third_party/`）。
- 异步 PubSub 不支持同步 `run_in_thread`（异步连接本身事件驱动，无需后台线程）。

### 7.5 异步 Sentinel / Cluster / 模块

```python
async def advanced():
    # 异步 Cluster：需先 await initialize()（或 async with）
    rc = aioredis.RedisCluster(
        startup_nodes=[{'host': '127.0.0.1', 'port': 7000}],
        protocol=2,
    )
    await rc.initialize()
    print(await rc.get('key'))
    await rc.aclose()

    # 异步 Sentinel
    sent = aioredis.Sentinel(
        [('127.0.0.1', 26379)],
        sentinel_kwargs={'protocol': 2},
        protocol=2,
    )
    master = sent.master_for('mymaster', protocol=2)
    replica = sent.replica_for('mymaster', protocol=2)
    print(await master.get('k'), await replica.get('k'))
    await master.aclose()
    await replica.aclose()
    await sent.aclose()

    # 异步模块命名空间
    r = aioredis.Redis(host='127.0.0.1', port=6379, protocol=2)
    try:
        print(await r.bf().add('bf', 'item'))
        print(await r.ts().get('ts'))
        print(await r.vset().vdim('v'))
        print(await r.json().get('doc', '$'))
        print(await r.ft('idx').search('hello'))
    finally:
        await r.aclose()
```

- 异步 `RedisCluster` 构造后需 `await rc.initialize()`，或 `async with aioredis.RedisCluster(...) as rc:`（`__aenter__` 自动初始化），或直接 `rc = await aioredis.RedisCluster(...)`（实现 `__await__`）；`await rc.aclose()` 关闭节点连接。
- 异步 `Sentinel` 的 `discover_master`/`discover_slaves`/`sentinel_*` 命令均为协程（`await`）；`master_for`/`replica_for` 返回异步 Redis 客户端（同步方法，不 `await`），其命令需 `await`；`await sent.aclose()`。
- 异步模块命名空间由 `r.json()`/`ft()`/`ts()`/`bf()`/`cf()`/`cms()`/`topk()`/`tdigest()`/`vset()` 返回异步版本（`AsyncJSON`/`AsyncSearch`/`AsyncTimeSeries`/`AsyncBFBloom` 等），命令方法需 `await`。

---

## 8. TLS 连接

```python
# 方式 1：显式 ssl 参数
r = redis.Redis(
    host='127.0.0.1',
    port=6380,
    ssl=True,
    ssl_ca_certs='/path/to/ca.pem',
    ssl_cert_reqs='required',
    ssl_check_hostname=True,
    server_hostname='redis.example.com',
    socket_connect_timeout=5,
)

# 方式 2：rediss:// URL
r2 = redis.Redis.from_url(
    'rediss://user:pass@redis.example.com:6380/0?socket_connect_timeout=5',
    ssl_ca_certs='/path/to/ca.pem',
)

# 方式 3：SSLConnection 类
r3 = redis.Redis(
    host='127.0.0.1', port=6380,
    connection_class=redis.SSLConnection,
    ssl_ca_certs='/path/to/ca.pem',
)

# 异步同样支持
ar = aioredis.Redis(
    host='127.0.0.1', port=6380, ssl=True,
    ssl_ca_certs='/path/to/ca.pem',
    server_hostname='127.0.0.1',
)
```

支持的 TLS 参数：

| 参数 | 说明 |
|---|---|
| `ssl` | `True` 或使用 `SSLConnection`/`rediss://` 时启用 TLS |
| `ssl_ca_certs` / `ssl_ca_path` | CA 证书文件 / 目录 |
| `ssl_certfile` / `ssl_keyfile` | 客户端证书 / 私钥文件 |
| `ssl_cert_reqs` | `'required'`（默认，校验证书链）、`'optional'`（当前实现与 `required` 同口径，仍校验证书链）、`'none'`（不校验证书/主机名） |
| `ssl_check_hostname` | 是否校验主机名（默认 `True`；`ssl_cert_reqs='none'` 时通常需设为 `False`） |
| `ssl_minimum_version` | 最低 TLS 版本（透传底层 TLS 配置） |
| `ssl_ciphers` | 加密套件配置 |
| `server_hostname` | SNI/主机名校验使用的名称（与连接地址不同时指定） |

- TLS 由 `src/ext/redis/redis_tls.cpp` 运行期动态加载 OpenSSL 3.x 并接入 hiredis `redisContextFuncs`；同步与 `redis.asyncio` 的 `SSLConnection`/`rediss://` 均可连接。
- 证书校验失败、主机名不匹配、客户端证书路径错误等统一映射为 `redis.exceptions.ConnectionError`（消息包含 SSL/certificate 信息）。
- `ssl_cert_reqs='none'` + `ssl_check_hostname=False` 可用于测试/自签场景，但会关闭证书验证。
- 离线 TLS 测试：`tests/suite/810_redis_tls.pyl`（fake TLS server）；真实 `redis-server` 联调脚本：`tests/redis/redis_ssl_live.pyl`（需外部环境）。

---

## 9. Sentinel、Cluster 与模块命令

### 9.1 Sentinel（主从发现与故障切换）

```python
import redis
from redis.sentinel import Sentinel

sent = redis.Sentinel(
    [('127.0.0.1', 26379), ('127.0.0.1', 26380)],
    sentinel_kwargs={'protocol': 2, 'socket_timeout': 2.0},
    protocol=2,
    socket_timeout=2.0,
)
master = sent.master_for('mymaster', protocol=2)
replica = sent.replica_for('mymaster', protocol=2)   # 或 slave_for

print(master.set('k', 'v'))
print(replica.get('k'))

print(sent.discover_master('mymaster'))   # (host, port)
print(sent.discover_slaves('mymaster'))   # [(host, port), ...]

master.close()
replica.close()
sent.close()
```

- `Sentinel(sentinels, min_other_sentinels=0, sentinel_kwargs=None, force_master_ip=None, **connection_kwargs)`：`sentinels` 为 `[(host, port), ...]`；`sentinel_kwargs` 未给时会继承 `connection_kwargs` 中的 `socket_*` 参数；`force_master_ip` 可覆盖发现到的主节点 IP。
- `master_for(service_name, redis_class=Redis, connection_pool_class=SentinelConnectionPool, **kwargs)` / `slave_for` / `replica_for` 返回绑定 `SentinelConnectionPool` 的 Redis 客户端；命令执行时通过 Sentinel 发现主/从地址并自动重连。
- Sentinel 管理命令：`sentinel_get_master_addr_by_name`、`sentinel_master`、`sentinel_masters`、`sentinel_monitor`、`sentinel_remove`、`sentinel_sentinels`、`sentinel_set`、`sentinel_slaves`、`sentinel_reset`、`sentinel_failover`、`sentinel_ckquorum`、`sentinel_flushconfig`；`Sentinel` 本身与客户端均提供这些方法（`return_responses=True` 时返回原始回复列表）。
- 主节点被降级为从节点时（写操作收到 `ReadOnlyError`），`SentinelManagedConnection` 断开并抛 `ConnectionError("The previous master is now a slave")`，连接池下次会重新发现主节点地址。
- `MasterNotFoundError` / `SlaveNotFoundError`（`ReplicaNotFoundError` 为其别名）表示发现失败；`SentinelConnectionPool`、`SentinelManagedConnection`、`SentinelManagedSSLConnection` 可单独使用。
- 异步版本：`aioredis.Sentinel`，发现与 `sentinel_*` 命令需 `await`；`master_for`/`replica_for` 返回异步 Redis 客户端；`await sent.aclose()`。
- 当前仅通过离线 fake server 验证，**尚未在真实 Sentinel 集群联调**。

### 9.2 Redis Cluster

```python
import redis
from redis.crc import key_slot, REDIS_CLUSTER_HASH_SLOTS

print(REDIS_CLUSTER_HASH_SLOTS)   # 16384
print(key_slot('{user1000}.following') == key_slot('user1000'))  # True

rc = redis.RedisCluster(
    startup_nodes=[{'host': '127.0.0.1', 'port': 7000}],
    protocol=2,
    read_from_replicas=False,
    cluster_error_retry_attempts=5,
    reinitialize_steps=5,
)
print(rc.set('alpha', 'v'))
print(rc.get('alpha'))
print(rc.mget(['{tag}1', '{tag}2']))   # 同槽多 key

# 非事务 Pipeline：按节点分组并保持结果顺序
p = rc.pipeline(transaction=False)
p.get('alpha')
p.get('beta')
print(p.execute())

rc.close()
```

- `RedisCluster(host=None, port=None, startup_nodes=None, require_full_coverage=False, decode_responses=False, read_from_replicas=False, cluster_error_retry_attempts=5, reinitialize_steps=5, load_balancing_strategy=None, **kwargs)`：
  - `startup_nodes` 为 `[{'host': ..., 'port': ...}]` 或 `ClusterNode` 列表；未提供时用 `host`/`port`（默认 `127.0.0.1:6379`）。
  - 通过 `CLUSTER SLOTS` 解析主从拓扑与槽范围；`require_full_coverage=True` 要求 0–16383 槽全覆盖。
  - `read_from_replicas=True` 时只读命令（`READ_COMMANDS`）按负载均衡策略路由到从节点，失败回退主节点；`get_node_from_key(key, read_from_replicas=...)` 可查询目标节点。
  - `MOVED` 更新槽映射并重试；`ASK` 先向目标节点发送 `ASKING` 再重试；连接失败/`CLUSTERDOWN` 可刷新拓扑并切换备用启动节点（`cluster_error_retry_attempts`/`reinitialize_steps`）。
  - 多 key 命令（`MGET`、`DEL`、`EXISTS`、`TOUCH`、`UNLINK`、`MSET` 等）按槽拆分执行并合并结果；单槽内多 key 操作若跨槽会抛 `ClusterCrossSlotError`。
  - `get_nodes()` / `get_primaries()` / `get_replicas()` / `get_node_from_key()` / `get_redis_connection(node)` 提供拓扑检查。
  - `RedisCluster.from_url(url, **kwargs)` 解析 URL 的 host/port 构造 `startup_nodes`；`close()`/`disconnect()` 关闭所有节点连接；支持 `with rc:`。
- `ClusterPipeline`：
  - `rc.pipeline(transaction=False)` 按节点分组执行并保持结果顺序；
  - `rc.pipeline()`（默认 `transaction=True`）要求单槽：支持 `WATCH`/`MULTI`/`EXEC`；跨槽事务抛 `CrossSlotTransactionError`；`WATCH` 失效抛 `WatchError`。
- 异步 `aioredis.RedisCluster`：构造后需 `await rc.initialize()`（或 `async with`/`await rc`），命令与 `pipeline.execute()` 需 `await`；支持拓扑刷新、读从节点、多 key 拆分、故障转移、ClusterPipeline 事务/非事务。
- 当前 Cluster 为**脚本层实现**，仅通过离线 fake cluster 节点验证；未实现完整高级面（维护通知、集群 PubSub、多节点分片事务细节、复杂拓扑恢复），未做真实集群联调。

### 9.3 模块命令命名空间

安装对应 Redis 模块（RedisJSON、RediSearch、RedisBloom、RedisTimeSeries、VectorSet）后，客户端提供命名空间方法；同步/异步/Cluster 客户端均提供 `json()/ft()/ts()/bf()/cf()/cms()/topk()/tdigest()/vset()` 命名空间。以下示例假设客户端启用了 `decode_responses=True`（默认 `False` 时字符串叶子为 `bytes`）：

```python
r = redis.Redis(host='127.0.0.1', port=6379, protocol=2, decode_responses=True)
```

#### RedisJSON（`r.json()`）

```python
from redis.commands.json.path import Path

j = r.json()
j.set('doc', '$', {'a': 1, 'b': [1, 2]})
print(j.get('doc', '$'))          # {'a': 1, 'b': [1, 2]}
print(j.type('doc', '$'))         # object
j.numincrby('doc', '$.a', 2)      # 3
j.arrappend('doc', '$.b', 3)      # [3]
j.arrindex('doc', '$.b', 2)       # [1]
j.arrinsert('doc', '$.b', 0, 0)   # [4]
j.arrlen('doc', '$.b')            # [4]
j.arrpop('doc', '$.b')            # 4
j.arrtrim('doc', '$.b', 0, 2)     # [3]
j.objkeys('doc', '$')             # ['a', 'b']
j.objlen('doc', '$')              # 2
j.mget(['doc', 'other'], '$.a')   # [1, None]
j.merge('doc', '$', {'c': 2})     # True
j.mset([('doc', '$', {'x': 1})])  # True
j.toggle('doc', '$.flag')         # True
j.strlen('doc', '$.a')            # 3
j.strappend('doc', 'x')           # 4
j.clear('doc', '$')               # 1
j.delete('doc', '$')              # 1
```

- 命名空间方法还包括 `arrpop`、`set_file`、`set_path`、`resp`、`debug`、`strlen`、`toggle`、`strappend`、`mset`、`merge` 等；`Path` 表示 JSONPath（`Path.root_path() == '.'`、`str(Path('$.a')) == '$.a'`）。
- `j.set(..., nx=True, xx=True)` 等互斥参数会抛 `DataError`；`j.debug('BAD')` 非法子命令抛 `DataError`。
- `j.pipeline(transaction=False)` 返回带 JSON 命令与编解码能力的 Pipeline（`p.set(...).get(...)`；`execute()` 应用 JSON 回调）。
- 异步 `aioredis.Redis.json()` 返回 `AsyncJSON`，方法需 `await`。
- 仅模块命令与核心回调子集，未覆盖全部 RedisJSON 选项/模块版本差异；需服务端安装 RedisJSON 模块。

#### RediSearch（`r.ft(index_name='idx')`）

```python
from redis.commands.search import (
    Query, AggregateRequest, TextField, NumericField, TagField,
    IndexDefinition, Suggestion, reducers,
)

ft = r.ft('idx')
ft.create_index(
    [
        TextField('title'),
        TextField('body'),
        NumericField('num', sortable=True),
        TagField('tag', separator=','),
    ],
    definition=IndexDefinition(prefix=['doc:']),
)
ft.add_document('doc1', title='hello', body='world', num=5, tag='red')

q = Query('hello').return_fields('title', 'num').paging(0, 10)
res = ft.search(q)
print(res.total, len(res.docs), res.docs[0].id, res.docs[0].title)

print(ft.info())
agg = ft.aggregate(
    AggregateRequest('*')
    .group_by('@tag', reducers.count().alias('total'))
    .apply(double='@num * 2')
    .limit(0, 10)
)
print(agg.rows)
print(ft.aliasadd('alias'), ft.aliaslist())
print(ft.config_get('MAXEXPANSIONS'))
print(ft.sugadd('sug', Suggestion('hello', 2.0)), ft.sugget('sug', 'hel'))
ft.dropindex(delete_documents=True)
```

- `Search` 常用方法：`create_index`、`alter_schema_add`、`dropindex`、`add_document`、`add_document_hash`、`delete_document`、`load_document`、`get`、`info`、`search`、`explain`、`aggregate`、`profile`、`spellcheck`、`dict_add`/`dict_del`/`dict_dump`、`config_get`/`config_set`、`tagvals`、`aliasadd`/`aliasupdate`/`aliasdel`/`aliaslist`、`sugadd`/`suglen`/`sugdel`/`sugget`、`synupdate`/`syndump`；`ft.pipeline()` 返回带搜索命令的 Pipeline。
- 查询构建：`Query`（`return_fields`/`return_field`/`paging`/`sort_by`/`highlight`/`summarize`/`filters` 等）、`Filter`/`NumericFilter`/`GeoFilter`/`SortbyField`；聚合：`AggregateRequest`（`group_by`/`apply`/`limit`/`sort_by`/`filter`/`cursor`/`dialect` 等）、`reducers`、`AggregateResult`（`rows`）。
- 仅 RediSearch 核心子集，未覆盖 HYBRID/完整 Profiling/全部模块选项；需服务端安装 RediSearch。

#### RedisBloom（`r.bf()` / `r.cf()` / `r.cms()` / `r.topk()` / `r.tdigest()`）

```python
bf = r.bf()
bf.create('bf', 0.01, 100)
bf.add('bf', 'item')
print(bf.madd('bf', 'a', 'b'))   # [1, 0] 等
print(bf.exists('bf', 'item'), bf.card('bf'))
info = bf.info('bf')
print(info.capacity, info.size, info.filterNum, info.insertedNum, info.expansionRate)

cf = r.cf()
cf.create('cf', 100)
cf.add('cf', 'x')
print(cf.info('cf').size)

cms = r.cms()
cms.initbydim('cms', 10, 5)
cms.incrby('cms', ['a', 'b'], [2, 3])
print(cms.query('cms', 'a'), cms.info('cms').width)

topk = r.topk()
topk.reserve('topk', 3, 100, 5, 0.9)
print(topk.add('topk', 'a', 'b'))

td = r.tdigest()
td.create('td', 100)
td.add('td', [1, 2, 3])
print(td.quantile('td', 0.5), td.min('td'))
```

- `BFBloom`：`create`/`add`/`madd`/`insert`/`exists`/`mexists`/`card`/`info`/`scandump`/`loadchunk`；`CFBloom`：`create`/`add`/`addnx`/`insert`/`insertnx`/`exists`/`mexists`/`delete`/`count`/`info`；`CMSBloom`：`initbydim`/`initbyprob`/`incrby`/`query`/`merge`/`info`；`TOPKBloom`：`reserve`/`add`/`incrby`/`query`/`count`/`list`/`info`；`TDigestBloom`：`create`/`reset`/`add`/`merge`/`min`/`max`/`quantile`/`cdf`/`info`/`trimmed_mean`/`rank`/`revrank`/`byrank`/`byrevrank`。
- `info()` 返回带属性的信息对象（如 `BFInfo.capacity/size/filterNum/insertedNum/expansionRate`）；需服务端安装 RedisBloom。

#### RedisTimeSeries（`r.ts()`）

```python
ts = r.ts()
ts.create('ts', retention_msecs=1000, labels={'sensor': '1'})
print(ts.add('ts', 1000, 1.5))          # 1000
print(ts.add('ts', 2000, 2.5))          # 2000
print(ts.range('ts', 0, 3000))          # [(1000, 1.5), (2000, 2.5)]
print(ts.get('ts'))                     # (1000, 1.5)
print(ts.mget(['sensor=1']))            # [{'ts': [{'sensor': '1'}, 2000, 2.5]}]
print(ts.mrange(0, 3000, ['sensor=1']))
info = ts.info('ts')
print(info.total_samples, info.retention_msecs, info.labels)
print(ts.queryindex(['sensor=1']), ts.querylabels('sensor'))
print(ts.delete('ts', 0, 3000))
```

- `TimeSeries` 常用方法：`create`、`alter`、`add`、`madd`、`incrby`、`decrby`、`delete`、`createrule`、`deleterule`、`range`、`revrange`、`read`、`nrange`、`nrevrange`、`mrange`、`mrevrange`、`get`、`mget`、`info`、`queryindex`、`querylabels`；`info` 返回带 `total_samples`/`retention_msecs`/`labels` 等属性的对象。需服务端安装 RedisTimeSeries。

#### VectorSet（`r.vset()`）

```python
vs = r.vset()
vs.vadd('v', [1.0, 2.0, 3.0], 'elem')
print(vs.vsim('v', 'elem', with_scores=True, count=2))  # {'e1': 0.9, 'e2': 0.8}
print(vs.vemb('v', 'elem'))        # [1, 2, 3]
print(vs.vlinks('v', 'elem'))      # [['e1', 'e2']]
print(vs.vinfo('v'))
print(vs.vgetattr('v', 'elem'), vs.vsetattr('v', 'elem', {'a': 2}))
print(vs.vrandmember('v', 2), vs.vrem('v', 'elem'))
```

- `VectorSet` 方法：`vadd`、`vsim`（`with_scores`/`count`）、`vdim`、`vcard`、`vrem`、`vemb`、`vlinks`、`vinfo`、`vsetattr`、`vgetattr`、`vrandmember`、`vrange`；需服务端安装 VectorSet 模块。
- 异步客户端对应 `AsyncVectorSet`（`await r.vset().vdim('v')` 等）。

> 模块命令目前仅通过离线 fake server 验证；未做真实模块服务联调，且为命令与核心回调子集（如 RediSearch 未覆盖 HYBRID/完整 Profiling/全部选项，TimeSeries/VectorSet 也未覆盖全部模块参数）。

---

## 10. 运行库、构建与验证

### 10.1 原生层与运行库

- 原生插件：`build/Lib/_redis.pil`（C++ 编译，ABI v12）；源码 `src/ext/redis/`（同步连接、协议解析、异步连接、TLS）。
- hiredis 1.5.1 以源码 vendoring 在 `third_party/hiredis/`（MANIFEST SHA256 锁定）；**不链接系统 hiredis**，不引入 Python/Rust。
- TLS 由 `redis_tls.cpp` 运行期动态加载 OpenSSL 3.x（复用 `_ssl` 步骤复制的 OpenSSL DLL/库）；不需要编译期链接 OpenSSL。
- 脚本包：`stdlib/redis/` 与 `stdlib/redis/asyncio/`（纯 `.pyl`）；`stdlib/redis_pubsub_worker.pyl` 为 PubSub 后台线程入口（顶层模块）。
- 修改 `src/ext/redis/`、vendor hiredis 或 ABI 头后重建插件：

```bash
PIL=_redis ./build.sh release
```

- ABI 升级时旧 `.pil` 会在加载期被拒绝；ABI v12 起必须用 `PIL=all` 重建全部 `.pil` 与插件。
- 首次导入建议 `import redis`（或 `import redis.asyncio`），保证 `redis.exceptions` 先加载；绕过包直接 `import _redis` 时原生异常回落 `RuntimeError`。

### 10.2 验证状态与命令

离线用例（基于 fake RESP/TLS server，不依赖真实 Redis）已入库：

```text
803_redis_native_load.pyl       原生插件加载与 ABI 版本
804_redis_native_conn.pyl       原生连接/回复转换/二进制 argv/超时/EOF
805_redis_script_base.pyl       异常/编码/握手/RESP2 回退/解码/客户端壳/from_url
806_redis_commands_callbacks.pyl 常用命令与六表响应回调（RESP2/RESP3/legacy/unified）
807_redis_pool_pipeline.pyl     连接池上限/复用、BlockingConnectionPool、Pipeline/事务/WATCH
808_redis_pubsub.pyl            PubSub（RESP2/RESP3/PUSH/模式订阅/超时半帧）
809_redis_asyncio.pyl           redis.asyncio（握手/并发/超时/取消/池/GC/Pipeline）
810_redis_tls.pyl               TLS 同步/异步、证书校验与失败路径
811_redis_streams.pyl           Streams 命令与响应回调
812_redis_compat_p8.pyl         from_url 参数、SETINFO、client_*、health_check、Script
813_redis_asyncio_pubsub.pyl    异步 PubSub（RESP2/RESP3/listen/断开）
814_redis_p8_integration.pyl    health_check 重连、异步 Streams/AsyncScript
815_redis_pubsub_thread.pyl     PubSub.run_in_thread、PubSub health_check、BlockingPool
816_redis_async_shard_health.pyl 分片 PubSub（同步/异步）、异步 health_check
817_redis_sentinel.pyl          Sentinel 发现/读写/只读切换
818_redis_cluster.pyl           Cluster 槽路由/CLUSTER SLOTS/MOVED/ASK/跨槽/ClusterPipeline
819_redis_json.pyl              RedisJSON 同步/异步/Pipeline
820_redis_cluster_full.pyl      Cluster 读从节点/多 key 拆分/事务 WATCH/故障转移
821_redis_asyncio_cluster_sentinel.pyl 异步 Cluster/Sentinel
822_redis_modules_bf_ts_vset.pyl RedisBloom/TimeSeries/VectorSet
823_redis_modules_search.pyl     RediSearch 同步/异步
```

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\805_redis_script_base.pyl
build\pylua.exe tests\suite\807_redis_pool_pipeline.pyl
build\pylua.exe tests\suite\809_redis_asyncio.pyl
build\pylua.exe tests\suite\810_redis_tls.pyl
build\pylua.exe tests\suite\819_redis_json.pyl
build\pylua.exe tests\suite\823_redis_modules_search.pyl
```

- 本机 2026-12-28 已运行 `803–823` 全部离线用例，均通过（输出 `done`）。
- 真实 Redis 联调：TLS 脚本 `tests/redis/redis_ssl_live.pyl` 需要真实 `redis-server` 与证书；Sentinel/Cluster/模块命令目前仅有离线 fake server 验证，**未做真实集群/Sentinel/模块服务联调**。

### 10.3 原生层与脚本包装实现

- **原生插件文件**：`src/ext/redis/{redis_core,redis_reply,redis_conn,redis_async,redis_tls}.cpp` + `redis_internal.h`（C++20，ABI v12，`-fexceptions -fno-rtti`，入口符号 `pyl_module__redis`）；`PIL=_redis ./build.sh release` 可单独重建。`third_party/hiredis/` 以最小核心集 vendoring（hiredis 1.5.1，含 `hiredis/read/async/net/sockcompat/alloc/dict/sds` 与对应头件、`COPYING`、`README.md`、`MANIFEST.sha256`；不 vendor `hiredis_ssl.c`/测试/示例/adapters），第三方 C 源码单独编译为对象后与插件 C++ TU 链接，不修改上游源码，MANIFEST 校验失败 fail-fast；`_redis.pil` 外置，不进 `pylua_core`/`embed-kit`。
- **脚本包文件组织**：`stdlib/redis/` 按职责拆分为 `exceptions.pyl`、`utils.pyl`、`_parsers/{encoders,helpers,response_callbacks}.pyl`、`connection.pyl`、`pool.pyl`、`client.pyl`、`pipeline.pyl`、`pubsub.pyl`/`pubsub_worker.pyl`、`sentinel.pyl`/`cluster.pyl`/`crc.pyl`、`commands/*`（按 Keys/Strings/Hashes/Lists/Sets/SortedSets/Streams/Geo/Bitmaps/HyperLogLog/Scan/Server/PubSub/Scripting 及 json/search/bf/timeseries/vectorset 分类；对外 API 形状不因文件拆分改变）和 `asyncio/*`；`redis.__version__` 对齐上游 `8.2.1` 作为兼容版本标识，实现来源以本仓代码为准。
- **原生公开面**：脚本层只依赖 `_redis.connect(options...) -> NativeConnection`；同步对象提供 `command(argv)`（append+flush+read 便捷路径）、`append(argv)`、`flush()`、`read_reply(timeout=None)`、`close()`（幂等）、`is_connected()`、`fd()`；异步对象提供 `async_connect(opts)`/`async_command(argv, token)`/`async_set_handler(handler_fn)`/`async_close()`。`options` 包含 `host`/`port`/`unix_socket`/`connect_timeout`/`socket_timeout`/`socket_keepalive`/`socket_keepalive_options`/`mode`（`blocking`/`nonblocking`/`async`）/`prefer_ipv4`/`prefer_ipv6`/TLS 选项；凭据、`db`、协议版本与握手均由脚本层发命令处理，原生层只负责传输、读写模式与 TLS。
- **参数与回复转换**：`argv` 为 `list[bytes]`/`bytearray`/`memoryview`，原生层按 `bytes_data` 指针 + 长度组装 `const char** argv`/`size_t* argvlen` 调 `redisCommandArgv`/`redisAppendCommandArgv`（按长度读取，**不做 `strlen`**，支持内嵌 NUL 二进制）；回复按 hiredis 类型递归转为 VM 值：`+` STATUS/`$` STRING → bytes，`:` INTEGER → int（超出 int48 自动 bigint），`,` DOUBLE → float，`#` BOOL → bool，`_` NIL → None，`*` ARRAY → list，`%` MAP → dict，`~` SET → **list**（与 redis-py 8.2.1 一致，不返回 VM set），`=` VERB → 去掉前 4 字节 `xxx:` 前缀的 bytes，`(` BIGNUM → 内部 `_redis.BigNum` 归一化为 int，`-`/`!` ERROR → `_redis.ErrorReply` 薄对象供脚本 `parse_error` 映射（不直接抛，`EXEC` 数组内也保留 ErrorReply 元素），`>` PUSH 不返回给普通命令应答流（PubSub 消费），`|` ATTRIBUTE 不污染主应答；递归转换有嵌套深度保护，超长容器循环使用 `temp_mark`/`temp_release` 限制临时句柄累积。
- **异常/GC/资源纪律**：传输/协议错误通过 `api->raise_exception(vm, "redis.exceptions", cls, msg)` 登记 pending 并返回 `PYL_UNDEF`（要求脚本层先加载 `redis.exceptions`；直接 `import _redis` 时回落 `RuntimeError`）；插件内部用 `ExtFail`/`std::bad_alloc` 收口，`pcall_native`/`new_object_protected` 防转换期 OOM，C++ 异常不得越过 `extern "C"` 入口，也不在回复转换中执行用户代码。`free` 钩子只释放 hiredis context/reader/obuf 与 C 堆内存、禁止调用 VM API；持脚本值的对象（如异步 dispatcher）实现 `mark_slots` + 写入后 `barrier(v)`，`free` 只允许 `handle_release` 归还持久句柄（`handle_retain_slot` 获取），脚本回调在 owner/事件循环线程执行。
- **同步超时/PubSub/异步事件桥/TLS**：阻塞命令用 hiredis 阻塞 context（`connect_timeout`/`command_timeout`），读超时会使 context 进入错误态，因此连接收到 `TimeoutError` 后丢弃并在池中重建；PubSub 使用 `REDIS_OPT_NONBLOCK` context + 原生单次等待 helper（`poll`/`WSAPoll` 带 deadline、处理 EINTR），`redisGetReply` 无完整帧时保留 `redisReader` 半帧，到期返回 `None` 且连接存活，不写自建 `select` 轮询循环。异步层把 hiredis `redisAsyncEv` 的 `addRead/addWrite` 映射到 `aio_watch_cb`、`del*` 到 `aio_unwatch`（`owner=self`，GC 自动摘除登记），完成事件经脚本 dispatcher 的持久句柄回调到 Future，必要时用 `aio_post`；超时/取消由脚本层的 `wait_for`/Future 取消驱动并断开整条连接。TLS 不链接 OpenSSL/hiredis_ssl：`redis_tls.cpp` 运行期动态加载 OpenSSL 3.x，实现 TLS 传输并接入 hiredis `redisContextFuncs`（含 async read/write 回调），对上层暴露普通 `NativeConnection`。
- **兼容性验收口径（四层）**：API 兼容（模块路径、类名、方法/参数名与默认值、上下文管理器、`StrictRedis`/`from_url`）；返回类型兼容（`bytes`/`str`、`decode_responses`、`dict`/`list`/`int`/`float`/`bool`/`None`/`tuple` 形状及 RESP2/RESP3 legacy/unified 回调差异）；异常兼容（类名、继承关系、`status_code`、映射触发条件与抛出时机）；行为兼容（握手/降级、超时断连、连接池上限/归还、Pipeline 错误位置、PubSub 消息形状）。离线 fake RESP/TLS server 按这四层固化行为；本实现不宣称逐项兼容 redis-py 8.2.1 全部功能（Cluster/Sentinel/模块命令等子集与限制见 §11）。

---

## 11. 限制与已知偏差

1. **自动重试未实现**：`retry_on_timeout` 仅保存参数，不做自动重试/退避（超时按 `redis.exceptions.TimeoutError` 抛出并断开连接）。
2. **同步 `BlockingConnectionPool` 单 VM 限制**：池满时同步实现只能 `sleep` 到 `timeout` 后抛 `ConnectionError("No connection available.")`；单 VM 同步执行期间没有其他执行流能归还连接，无法真正被唤醒；`timeout=None` 会一直等待。异步池（`ConnectionPool`/`BlockingConnectionPool`）用 Future 实现真实排队等待。
3. **`socket_keepalive_options` 不生效**：参数仅接收保存；`socket_keepalive` 透传到底层。
4. **`single_connection_client`**：兼容参数已接收，但当前实现仍通过连接池借用连接，不强制单一持久连接（见 §10.3 与[已知问题](../已知问题.md)）。
5. **异步连接模型差异**：异步连接不复用同步的 `send_command/read_response` 分离形态，使用 `queue_command` + `finish_response`；`send_command` 为单条 await 便捷方法；任务取消/超时会断开整条连接并使在途 Future 以 `ConnectionError` 失败。
6. **Windows 异步连接**：`WSAPoll` 对失败的非阻塞 connect 可能不报可写就绪，异步连接在 connect 期同时关注读/写就绪并在 `start()` 立即探测一次；本机回环未监听端口可能表现为 connect 超时（`TimeoutError("Timeout connecting to server")`）。
7. **TLS 证书校验口径**：`ssl_cert_reqs='optional'` 与 `'required'` 同口径（仍校验证书链，对齐客户端 `CERT_OPTIONAL` 语义）；`'none'` 才跳过证书/主机名验证；TLS 依赖运行期 OpenSSL 3.x 动态加载。
8. **RESP3 blob error**：hiredis 1.5.1 不识别 RESP3 `!` blob error 帧（消息可能按普通错误/兼容路径处理）；原生协议映射说明见 §10.3。
9. **原生错误通道依赖导入顺序**：必须先 `import redis`/`redis.exceptions` 再加载连接；绕过包直接 `import _redis` 时原生异常回落 `RuntimeError`。
10. **单 VM 线程模型**：连接、连接池、Pipeline、PubSub 对象不可跨 `threads` VM 共享；`PubSub.run_in_thread` 使用独立 VM 线程 + 独立连接，经 `thread_shared` 队列通信，回调由主线程消费消息时派发。
11. **PubSub `run_in_thread` 限制**：默认帧队列 64 槽、单帧 64 KiB（可调 `queue_capacity`/`queue_slot_size`）；超过槽大小/队列满可能阻塞或丢帧；worker 是独立 VM，不能直接执行主 VM 回调；`get_message`/`listen` 才派发回调。
12. **异步 PubSub**：`redis.asyncio.PubSub` 不支持同步 `run_in_thread`；分片订阅的原生分配逻辑依赖 hiredis 公开的 `redisAsyncContext.sub.channels` 结构布局（hiredis 1.5.1 锁定）。
13. **Sentinel/Cluster/模块命令仅离线验证**：未做真实 Sentinel 集群、真实 Redis Cluster、真实模块服务联调；Cluster 为脚本层实现，限制包括未实现集群 PubSub/维护通知/多节点分片事务细节/复杂拓扑恢复，事务仅单槽 WATCH/MULTI/EXEC（跨槽抛 `CrossSlotTransactionError`），非事务 Pipeline 按节点分组；多 key 拆分仅覆盖 `MGET/DEL/EXISTS/TOUCH/UNLINK/MSET` 等已实现命令。
14. **模块命令子集**：RedisJSON/RediSearch/RedisBloom/TimeSeries/VectorSet 为命令与核心回调子集，未覆盖全部高级选项（如 RediSearch HYBRID/完整 Profiling、TimeSeries/VectorSet 全参数）；需服务端安装对应模块。
15. **`can_read` 保守返回 `False`**：无 peek 原语；不影响常规命令/PubSub 读取。
16. **`retry_on_timeout`/`socket_keepalive_options` 等参数仅保存**：见上；另外 `lib_name`/`lib_version` 仅在显式提供时发送 `CLIENT SETINFO`（老服务端错误吞掉）。
17. **`redis.asyncio` 不创建后台线程**：所有回调在事件循环线程执行；`aio_watch_cb` owner GC 时自动摘除 watch 登记；连接超时/取消通过脚本 `wait_for`/Future 取消实现。
18. **真实 TLS 联调脚本**：`tests/redis/redis_ssl_live.pyl` 需外部 `redis-server` 与证书环境，不在离线门禁内。

---

## 12. 参考与相关文档

- 架构、原生层与脚本包装实现：本文 §10.3、§10.1
- [已知问题.md](../已知问题.md)（Redis 客户端条目：已实现项、边界与未实现项）
- [asyncio使用说明与示例.md](asyncio使用说明与示例.md)（本仓 asyncio 事件循环与协程语义）
- [多线程使用说明与示例.md](../多线程使用说明与示例.md)（`threads`/`thread_shared`，PubSub 后台线程使用）
- [DB-API设计.md](../DB-API设计.md)（公共 DB-API 约定）
- [PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md](PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md)、[MariaDB数据库驱动使用说明及示例.md](MariaDB数据库驱动使用说明及示例.md)（其他数据库驱动文档）
- 源码：`stdlib/redis/`、`stdlib/redis/asyncio/`、`src/ext/redis/`、`third_party/hiredis/`
- 用例：`tests/suite/803–823_redis_*.pyl`、`tests/suite/pyl_redis_fake_srv.pyl`、`pyl_redis_tls_srv.pyl`、`tests/redis/redis_ssl_live.pyl`

# socket 网络基础库使用说明及示例

> 模块名：`socket`（`stdlib/socket.pyl`）+ 原生 `_socket.pil`（外置插件）
> 相关模块：`select`、`selectors`、`socketserver`；TLS 由 `ssl` 提供；异步网络由 `asyncio` 提供
> 口径：CPython `socket` 接口级子集——IPv4/IPv6、TCP/UDP、阻塞/超时/非阻塞、`getaddrinfo`、`makefile`、`select`、基础选项与错误映射
> 差异清单：[已知问题.md](../已知问题.md)（`socket`/`select`/`socketserver` 条目）；标准库总览：[标准库说明.md](../标准库说明.md)；异步网络：[asyncio使用说明与示例.md](asyncio使用说明与示例.md)；多 VM 线程：[多线程使用说明与示例.md](../多线程使用说明与示例.md)。
> 回归用例：`tests/suite/258_socket.pyl`、`549_socket_ext.pyl`、`626_socket_init.pyl`、`555_http_server.pyl`（均为本地环回/fake 测试，不依赖外部网络）。

---

## 1. 快速开始

### 1.1 TCP 客户端

```python
import socket

# 推荐：标准 (host, port) 元组形式
with socket.create_connection(('127.0.0.1', 9000), timeout=5) as s:
    s.sendall(b'hello tcp')
    data = s.recv(4096)
    print(data)                 # 例如 b'echo:hello tcp'

# 也可以手工创建 socket
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
try:
    s.settimeout(5)
    s.connect(('127.0.0.1', 9000))
    s.sendall(b'ping')
    print(s.recv(1024))
finally:
    s.close()
```

- `socket.create_connection((host, port), timeout=..., source_address=None)` 会调用 `getaddrinfo`，依次尝试解析出的地址并返回已连接 socket；所有地址失败时抛出最后一个 `OSError`。
- 兼容旧的两参数形态：`socket.create_connection(host, port)`（第二参按端口处理，超时使用全局默认值）；推荐统一使用元组形式。
- `with socket(...)` / `with create_connection(...)` 退出自动 `close()`。

### 1.2 TCP 服务端

```python
import socket

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(('127.0.0.1', 0))          # 端口 0：由系统分配可用端口
srv.listen(8)
host, port = srv.getsockname()
print('listening on', host, port)

try:
    conn, addr = srv.accept()
    with conn:
        print('client:', addr)
        data = conn.recv(4096)
        if data:
            conn.sendall(b'echo:' + data)
finally:
    srv.close()
```

也可以用 `socket.create_server()` 快速创建监听 socket：

```python
import socket

with socket.create_server(('127.0.0.1', 0), backlog=16) as srv:
    port = srv.getsockname()[1]
    conn, addr = srv.accept()
    conn.sendall(b'hello')
    conn.close()
```

> 服务端和客户端在同一个 VM 中无法同时阻塞等待对方；通常把服务端放到独立 `threads` VM 线程（参见 `docs/多线程使用说明与示例.md`），或使用 `asyncio.start_server`（参见 `docs/asyncio使用说明与示例.md`）。

### 1.3 UDP

```python
import socket

u1 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
u2 = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
try:
    u1.bind(('127.0.0.1', 0))
    u2.bind(('127.0.0.1', 0))
    u1.sendto(b'udp-data', u2.getsockname())
    data, addr = u2.recvfrom(1024)
    print(data, addr)          # b'udp-data' ('127.0.0.1', <u1 端口>)
finally:
    u1.close()
    u2.close()
```

### 1.4 关键约定

- **只收发字节**：`recv`/`recvfrom` 返回 `bytes`；`send`/`sendall`/`sendto` 接受 `bytes`/`bytearray`（其他 bytes-like 会先 `bytes(data)` 转换）；不支持直接发送 `str`。
- **超时语义与 CPython 一致**：`timeout=None` 阻塞；`0` 非阻塞（`BlockingIOError`）；`>0` 使用 `select` 等待，超时抛 `TimeoutError('timed out')`。全局默认超时由 `socket.setdefaulttimeout()` 控制。
- **支持范围**：`AF_INET`（IPv4）、`AF_INET6`（IPv6）、`AF_UNSPEC`（主要用于 `getaddrinfo`）、`SOCK_STREAM`（TCP）、`SOCK_DGRAM`（UDP）；**不提供 `AF_UNIX`、`SOCK_RAW`、`SO_REUSEPORT`**。
- **Windows 首次网络调用**：`_socket.pil` 模块入口完成 `WSAStartup`（`626_socket_init.pyl` 覆盖）；`import socket` 即可正常调用 `getaddrinfo` 等。
- **外置插件**：`socket` 依赖外置 `_socket.pil`；`embed` 单文件构建不包含 `_socket.pil`，因此 `import socket` 不可用。
- **同步阻塞库**：本模块是同步阻塞 API，在当前 VM 线程执行；需要并发/事件驱动网络时使用 `asyncio`（其异步 socket 与外部 fd 就绪走宿主原生事件表，不依赖本模块的 `select`）。

---

## 2. 架构与导入路径

```text
业务代码: import socket / import select / import selectors / import socketserver
  ▼
stdlib/socket.pyl                     CPython socket 接口级前端（脚本层）
  │  socket 类、create_connection/create_server/socketpair/listen、
  │  getaddrinfo/inet_*/htons、超时与重试循环、SocketIO/makefile、异常映射
  ▼
build/Lib/_socket.pil                 原生层（C++ 插件，ABI v12）
  │  src/ext/socket/socket_core.cpp
  │  Winsock / BSD socket 原语：open/close/bind/listen/accept/connect/
  │  send/recv/sendto/recvfrom/shutdown/setblocking/setsockopt/getsockopt/
  │  getsockname/getpeername/getaddrinfo/gethost*/inet_*/select/error_string
  ▼
系统网络栈（Windows Winsock2 / POSIX socket API）
```

- 脚本层 `stdlib/socket.pyl` 负责 CPython 形状（超时循环、`makefile`、`create_connection`/`create_server`、错误转换）；原生层只提供基础原语。
- 原生 `_socket` 的**旧式错误协议**：函数以列表返回 `[value, errno]` 或 `[value, ..., errno]`；`socket.pyl` 通过 `_check()` 把非零 errno 转成 `OSError(errno, strerror)`。业务代码应使用 `socket` 模块，不需要直接调用 `_socket`。
- `stdlib/select.pyl` 是 `_socket.select` 的脚本包装（接受带 `fileno()` 的对象并返回原对象）；`stdlib/selectors.pyl` 是 `selectors` 常用子集；`stdlib/socketserver.pyl` 是 `socketserver` 常用子集。
- 常量与类型：
  - `AddressFamily.AF_INET`/`AF_INET6`/`AF_UNSPEC`、`SocketKind.SOCK_STREAM`/`SOCK_DGRAM`；
  - `AF_INET`、`AF_INET6`、`AF_UNSPEC`、`SOCK_STREAM`、`SOCK_DGRAM`；
  - `SOL_SOCKET`、`SO_REUSEADDR`、`SO_KEEPALIVE`、`SO_BROADCAST`、`SO_ERROR`、`SO_LINGER`；
  - `TCP_NODELAY`、`IPPROTO_TCP`、`IPPROTO_IP`、`IPPROTO_IPV6`、`IPV6_V6ONLY`；
  - `SHUT_RD`、`SHUT_WR`、`SHUT_RDWR`；
  - `AI_PASSIVE`、`AI_CANONNAME`、`AI_NUMERICHOST`、`AI_NUMERICSERV`；
  - `SocketType`（`socket` 类别名）、`has_ipv6`（布尔，表示系统是否支持 IPv6 socket 创建）。

### 2.1 推荐导入

```python
import socket
import select
import selectors
import socketserver
```

---

## 3. Socket 对象与生命周期

### 3.1 构造

```python
s = socket.socket(
    family=socket.AF_INET,      # AF_INET（IPv4）或 AF_INET6（IPv6）
    type=socket.SOCK_STREAM,    # SOCK_STREAM（TCP）或 SOCK_DGRAM（UDP）
    proto=0,                    # 通常为 0
    fileno=None,                # 可选：包装已有 fd
)
```

- 实例属性：`family`、`type`、`proto`、`fd`（底层描述符整数）；`SocketType` 是 `socket` 的别名。
- `socket` 对象不可跨 `threads` VM 共享；在哪个 VM 创建/使用就在哪个 VM 关闭。
- 地址表示：
  - IPv4：`(host, port)`，如 `('127.0.0.1', 9000)`；
  - IPv6：脚本层统一为 `(host, port, 0, 0)`（`getsockname()` / `getpeername()` / `recvfrom()` 返回 4 元组；`bind`/`connect` 也接受 `(host, port)` 或 4 元组）。

### 3.2 生命周期方法

| 方法/属性 | 说明 |
|---|---|
| `fileno()` | 返回底层 fd；关闭后返回 `-1` |
| `close()` | 关闭 socket（幂等）；若仍有 `makefile()` 返回的文件对象未关闭，会延迟到最后一个文件对象关闭时再真正关闭底层 fd |
| `detach()` | 取出 fd 并把 socket 标记为关闭（不关闭 fd）；之后由调用方负责 |
| `__enter__()` / `__exit__()` | 上下文管理器，退出自动 `close()` |
| `makefile(mode='r', buffering=-1, encoding=None, errors=None, newline=None)` | 返回文件对象包装（见 §5.2）；每调用一次增加内部引用计数 |
| `__repr__()` | `<socket fd=...>` |

```python
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
fd = s.fileno()
print(isinstance(fd, int))       # True
s.detach()                       # 之后 s 不再拥有 fd
# 需要时由调用方关闭 fd（例如通过原生/系统接口）
```

---

## 4. 阻塞、超时与非阻塞

### 4.1 超时设置

```python
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)

s.setblocking(True)       # 阻塞：timeout = None
print(s.getblocking())    # True
print(s.gettimeout())     # None

s.setblocking(False)      # 非阻塞：timeout = 0
print(s.getblocking())    # False
print(s.gettimeout())     # 0.0

s.settimeout(2.5)         # 非阻塞 + select 等待最多 2.5 秒
print(s.gettimeout())     # 2.5

s.settimeout(None)        # 恢复阻塞
s.settimeout(0)           # 非阻塞
```

- `settimeout(None)` 等价于 `setblocking(True)`；`settimeout(value)` 对负数抛 `ValueError('Timeout value out of range')`；`value=0` 表示非阻塞。
- `setblocking(True)` 将 `gettimeout()` 设为 `None`；`setblocking(False)` 设为 `0.0`。
- 全局默认超时：
  - `socket.setdefaulttimeout(t)`：`t=None` 或 `>=0`；负数抛 `ValueError`；
  - `socket.getdefaulttimeout()`：初始为 `None`；
  - 新建 `socket` 对象继承当前全局默认超时；`accept()` 返回的新连接在全局默认超时非 `None` 时也会应用该超时。
- 超时行为：
  - `timeout=None`：阻塞等待（由系统调用决定）；
  - `timeout=0`：不等待，不能立即完成时抛 `BlockingIOError`（`errno` 为平台 `EWOULDBLOCK`/`EAGAIN`；Windows 为 `10035`）；
  - `timeout>0`：脚本层用 `_socket.select` 等待 fd 就绪，超过总时间抛 `TimeoutError('timed out')`；`connect()` 超时后再通过 `SO_ERROR` 检查连接结果，非零则抛对应 `OSError`。

### 4.2 `connect` 与 `connect_ex`

```python
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.settimeout(2)
s.connect(('127.0.0.1', 9000))

# 非抛出形式：成功返回 0，失败返回 errno（无 errno 的超时返回 1）
s2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s2.settimeout(0.2)
print(s2.connect_ex(('127.0.0.1', 1)))   # 非 0（如 Windows 10061 / POSIX 111）
s2.close()
```

- `connect(address)` 成功返回 `None`；已连接（`EISCONN`）也视为成功；`EINPROGRESS`/`EALREADY`/`EWOULDBLOCK` 时按当前超时等待并检查 `SO_ERROR`。
- `connect_ex(address)` 捕获 `OSError` 并返回 `errno`；若异常没有 `errno`（例如单参 `TimeoutError('timed out')`）返回 `1`。

---

## 5. 收发与 I/O

### 5.1 Socket 收发方法

| 方法 | 说明 |
|---|---|
| `recv(bufsize, flags=0)` | 读取最多 `bufsize` 字节，返回 `bytes`；对端关闭返回 `b''`；非阻塞无数据抛 `BlockingIOError`；超时抛 `TimeoutError` |
| `recv_into(buffer, nbytes=0, flags=0)` | 读入已有可写 buffer（如 `bytearray`）；`nbytes=0` 表示 `len(buffer)`；返回实际读入字节数；`nbytes<0` 或超过 buffer 长度抛 `ValueError` |
| `recvfrom(bufsize, flags=0)` | UDP/数据报读取，返回 `(data, addr)`；IPv4 addr 为 2 元组、IPv6 为 4 元组 |
| `send(data, flags=0)` | 发送一次，返回实际发送字节数（可能小于 `len(data)`）；对端/缓冲满时按超时等待；非阻塞无空间抛 `BlockingIOError` |
| `sendall(data, flags=0)` | 循环发送直到全部写完，返回 `None`；对端关闭导致发送 0 字节时抛 `OSError(32, 'Broken pipe')` |
| `sendto(data, address)` | 向指定地址发送数据报，返回发送字节数 |
| `shutdown(how)` | 关闭连接方向：`SHUT_RD` / `SHUT_WR` / `SHUT_RDWR` |

- 当前实现接受 `flags` 参数但**不传递给底层**（效果等同 `flags=0`）；不支持 `MSG_*` 标志。
- `sendall` 按最多 256 KiB 分块循环调用 `send`，适合发送大块数据；需要控制单次发送边界时使用 `send` 并检查返回值。
- `recv` 的 `bufsize` 必须是正整数；返回数据长度不超过 `bufsize`；TCP 是字节流，不保证一次 `recv` 得到完整“消息”，应用层需自行分帧（长度前缀、换行、协议帧等）。

```python
# 简单的长度前缀协议（示例）
def send_frame(sock, payload):
    sock.sendall(len(payload).to_bytes(4, 'big') + payload)

def recv_exact(sock, n):
    chunks = []
    got = 0
    while got < n:
        chunk = sock.recv(n - got)
        if not chunk:
            raise EOFError('peer closed')
        chunks.append(chunk)
        got += len(chunk)
    return b''.join(chunks)

def recv_frame(sock):
    n = int.from_bytes(recv_exact(sock, 4), 'big')
    return recv_exact(sock, n)
```

> 本仓 `bytes` 支持 `int.from_bytes`/`to_bytes` 与拼接；注意 `int(bytes)` 不支持，解析整数文本请先 `.decode()`。

### 5.2 `makefile()` 文件对象

```python
m, n = socket.socketpair()

w = m.makefile('wb')
r = n.makefile('rb')
w.write(b'line1\nline2\n')
w.flush()
print(r.readline())    # b'line1\n'
print(r.readline())    # b'line2\n'
w.close()
r.close()
m.close()
n.close()
```

- `makefile(mode='r', buffering=-1, encoding=None, errors=None, newline=None)`：
  - `'rb'`：`io.BufferedReader(SocketIO)`（默认缓冲 8192）；
  - `'wb'`：`io.BufferedWriter(SocketIO)`；
  - `'r'`：`TextIOWrapper(BufferedReader)`（文本读取，支持 `encoding`/`errors`/`newline`）；
  - `'w'`：`TextIOWrapper(BufferedWriter)`（文本写入）；
  - `buffering` 为负数/None 时使用默认 8192。
- `SocketIO` 支持 `read`、`read1`、`readinto`、`readline`、`write`（内部 `sendall`）、`writelines`、`flush`（无操作）、`fileno`、`close`、`readable`/`writable`/`seekable`。
- `makefile()` 增加 socket 的 `_io_refs`；在文件对象关闭前调用 `socket.close()` 只会标记 socket 关闭，底层 fd 延迟到所有 makefile 关闭后释放。
- 文本模式按 `encoding`（默认 UTF-8）编解码；换行转换由 `TextIOWrapper` 处理。
- 仅支持上述基本模式（`r`/`w` 及带 `b` 的二进制形式）；`r+`/`w+` 等读写混合模式未按 CPython 完整语义实现，建议避免。

---

## 6. 地址解析与辅助函数

### 6.1 `getaddrinfo`

```python
import socket

for info in socket.getaddrinfo('127.0.0.1', 80, socket.AF_INET, socket.SOCK_STREAM):
    family, socktype, proto, canonname, sockaddr = info
    print(family, socktype, proto, canonname, sockaddr)
# 2 1 0  ('127.0.0.1', 80)

print(socket.getaddrinfo('localhost', 'http', socket.AF_UNSPEC, socket.SOCK_STREAM))
```

- 签名：`getaddrinfo(host, port, family=0, type=0, proto=0, flags=0)`。
- 返回 `[(family, socktype, proto, canonname, sockaddr), ...]`；`port` 可为数字、服务名或 `None`（`None` 转空字符串交给系统解析）。
- `family` 可用 `AF_INET`/`AF_INET6`/`AF_UNSPEC`（0）；`type` 可用 `SOCK_STREAM`/`SOCK_DGRAM`；`flags` 支持 `AI_PASSIVE`/`AI_CANONNAME`/`AI_NUMERICHOST`/`AI_NUMERICSERV`。
- 解析失败抛 `socket.gaierror`（`OSError` 子类，`errno` 为系统 EAI 错误码）。
- 本仓 `getaddrinfo` 使用同步阻塞解析（DNS 查询会阻塞当前 VM 线程）。

### 6.2 主机名与地址转换

```python
print(socket.gethostname())
print(socket.gethostbyname('localhost'))       # 如 '127.0.0.1'
print(socket.getfqdn('localhost'))             # 尽力解析，失败回退原名

# IPv4 文本 ↔ 字节
print(socket.inet_aton('127.0.0.1'))           # b'\x7f\x00\x00\x01'
print(socket.inet_ntoa(b'\x7f\x00\x00\x01'))   # '127.0.0.1'

# 通用 IPv4/IPv6
print(socket.inet_pton(socket.AF_INET, '127.0.0.1').hex())   # 7f000001
print(socket.inet_ntop(socket.AF_INET, b'\x7f\x00\x00\x01')) # '127.0.0.1'

# 字节序转换
print(socket.htons(1), socket.htonl(1))        # 256 16777216
print(socket.ntohs(256), socket.ntohl(16777216))
```

- `inet_aton`/`inet_ntoa` 仅 IPv4；`inet_pton`/`inet_ntop` 支持 `AF_INET`（4 字节）与 `AF_INET6`（16 字节）；非法地址抛 `OSError`。
- `htons`/`ntohs` 16 位，`htonl`/`ntohl` 32 位；均为纯脚本位运算（按主机/网络字节序标准行为实现）。
- `gethostbyaddr(ip)` 返回 `(hostname, aliases, addresses)`（`herror` 表示反向解析失败）；`gethostbyname(host)` 失败抛 `gaierror`。
- `getfqdn(name='')` 先尝试 `gethostbyaddr`，失败后尝试 `gethostbyname`，再失败返回原名。

### 6.3 `socketpair`、`listen` 与 `has_ipv6`

```python
# socketpair 通过本地环回连接模拟（不是 OS socketpair）：
a, b = socket.socketpair()                 # 默认 AF_INET / SOCK_STREAM
b.sendall(b'hello')
print(a.recv(16))                          # b'hello'
a.close()
b.close()

# 向后兼容的监听工厂：返回 (socket, 实际端口)
srv, port = socket.listen(0, '127.0.0.1')
print(port > 0)
srv.close()

print(socket.has_ipv6)
```

- `socket.socketpair(family=None, type=SOCK_STREAM, proto=0)`：`family` 默认 `AF_INET`（不是 `AF_UNIX`）；支持 `AF_INET`/`AF_INET6` 与 `SOCK_STREAM`/`SOCK_DGRAM`，内部通过本地环回地址绑定/连接实现；其他类型抛 `OSError`。要求本机环回可用。
- `socket.listen(port=0, host='127.0.0.1')`：本仓历史兼容工厂，设置 `SO_REUSEADDR`、绑定、`listen(16)`，返回 `(socket, 实际端口)`；标准代码建议直接使用 `socket` + `bind`/`listen` 或 `create_server`。
- `has_ipv6` 在模块导入时探测 `AF_INET6` socket 是否可创建；IPv6 测试示例：

```python
if socket.has_ipv6:
    s6 = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
    s6.bind(('::1', 0))
    print(s6.getsockname())     # ('::1', <port>, 0, 0)
    s6.close()
```

---

## 7. 服务端与客户端工厂

### 7.1 `create_connection`

```python
s = socket.create_connection(('127.0.0.1', 9000), timeout=5)
# 或带源地址
# s = socket.create_connection(('127.0.0.1', 9000), timeout=5,
#                              source_address=('127.0.0.1', 0))
```

- 签名：`create_connection(address, timeout=_GLOBAL_DEFAULT_TIMEOUT, source_address=None)`。
- `address` 为 `(host, port)` 时按标准形式解析；为 `str`/`bytes` 时兼容旧两参数 `create_connection(host, port)`。
- 遍历 `getaddrinfo(host, port, 0, SOCK_STREAM)` 的结果：创建 socket → 设置超时（若未传或非默认哨兵）→ 可选 `bind(source_address)` → `connect`；成功即返回；失败关闭当前 socket 并尝试下一个地址。
- 所有地址失败抛最后一个 `OSError`；结果为空抛 `OSError('getaddrinfo returns an empty list')`。

### 7.2 `create_server`

```python
srv = socket.create_server(('127.0.0.1', 0), backlog=32)
port = srv.getsockname()[1]

# IPv6 双栈（系统支持时）
# srv6 = socket.create_server(('::', 0), family=socket.AF_INET6,
#                             dualstack_ipv6=True)
```

- 签名：`create_server(address, family=AF_INET, backlog=None, reuse_port=False, dualstack_ipv6=False)`。
- 行为：创建 `SOCK_STREAM` socket；设置 `SO_REUSEADDR=1`；`dualstack_ipv6=True` 且 `family=AF_INET6` 时尝试设置 `IPV6_V6ONLY=0`（失败忽略）；`bind(address)`；`listen(backlog or 128)`；失败自动关闭 socket。
- `reuse_port` 参数被接受但当前实现**不设置** `SO_REUSEPORT`（socket 模块也未导出该常量）。
- 返回已监听的 socket，调用方负责 `accept()` 与 `close()`（或 `with`）。

---

## 8. Socket 选项与错误处理

### 8.1 `setsockopt` / `getsockopt`

```python
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

print(s.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR))   # 0
print(s.getsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR))  # 非 0
```

- `setsockopt(level, optname, value)`：`value` 为整数/布尔时按 C `int` 传递；为 `bytes` 时按原始字节缓冲传递（可传结构体字节，如 `SO_LINGER` 的自定义字节）。
- `getsockopt(level, optname, buflen=None)`：当前实现固定读取 C `int` 并返回整数；`buflen` 参数被接受但忽略，不支持返回原始字节选项。
- 常用常量：`SOL_SOCKET`、`SO_REUSEADDR`、`SO_KEEPALIVE`、`SO_BROADCAST`、`SO_ERROR`、`SO_LINGER`、`TCP_NODELAY`、`IPPROTO_TCP`、`IPPROTO_IP`、`IPPROTO_IPV6`、`IPV6_V6ONLY`。
- 注意：`SO_REUSEPORT` 未导出；`SO_LINGER` 等需要结构体布局的选项请按平台 ABI 传 `bytes`，`getsockopt` 仍只返回整数。

### 8.2 异常类型

```python
socket.error is OSError          # True
socket.timeout is TimeoutError   # True

try:
    s.recv(1)
except BlockingIOError as e:
    print('would block:', e.errno)       # Windows 常为 10035
except TimeoutError as e:
    print('timeout:', e)                 # timed out（单参异常，无 errno）
except OSError as e:
    print('os error:', e.errno, e.strerror)
```

- `socket.error` 是 `OSError` 别名；`socket.timeout` 是内建 `TimeoutError` 别名。
- `herror(OSError)`：反向主机名解析失败（`gethostbyaddr`）；`gaierror(OSError)`：地址解析失败（`getaddrinfo` / `gethostbyname`）。
- 系统调用失败统一抛 `OSError(errno, strerror)`；`errno` 由平台决定（Windows 为 WSA 错误码，如 `10035`、`10061`；POSIX 为系统 errno）。
- `TimeoutError('timed out')` 由脚本层抛出，只有一个参数、**不带 `errno` 属性**（本仓异常模型；`connect_ex` 对此返回 `1`）。
- `connect_ex` 不抛连接错误，返回 errno（无 errno 返回 1）；其他方法按上表抛出。
- `OSError.strerror` 文案：Windows 来自 `FormatMessageA`（系统本地化/英文文案，不输出 `[WinError ...]` 前缀）；POSIX 使用线程安全 `strerror_r`；`_socket.error_string(errno)` 可查询底层错误文案。

---

## 9. `select` 与 `selectors`

### 9.1 `select.select`

```python
import select
import socket

a, b = socket.socketpair()
b.sendall(b'x')

r, w, x = select.select([a], [], [], 1.0)
print(len(r) == 1 and r[0] is a)      # True

r2, _, _ = select.select([a], [], [], 0)   # 非阻塞轮询
a.close()
b.close()
```

- 签名：`select.select(rlist, wlist, xlist, timeout=None)`。
- 列表元素可为整数 fd 或带 `fileno()` 的对象（socket/文件对象）；返回**原对象**列表 `(readable, writable, exceptional)`。
- `timeout=None` 阻塞；`timeout=0` 立即返回；`timeout>0` 等待最多指定秒数（负数/NaN/Inf/过大值抛错）。
- 底层为 `_socket.select`（`fd_set` + `select(2)`/Winsock `select`）：
  - **Windows 仅支持 socket fd**（管道/文件/控制台等非 socket HANDLE 不支持）；
  - 单次调用受 `FD_SETSIZE` 限制（Windows 通常 64，含保留项约 63 个 fd；超限抛 `ValueError('too many file descriptors in select()')`）；
  - 空列表且 `timeout` 为有限值时在 Windows 上睡眠等待，`timeout=None` 会永久阻塞（与 CPython 语义一致）；
  - 无 `poll`/`epoll`/`kqueue`/`devpoll`。
- `select.error` 是 `OSError` 别名；底层失败抛 `OSError(errno, strerror)`。
- 注意：本仓 `asyncio` 的外来 fd 就绪等待走宿主原生就绪表（Windows `WSAPoll`/POSIX `epoll`/`kqueue`），不使用本模块的 `select`；大并发网络请优先使用 `asyncio`。

### 9.2 `selectors`

```python
import selectors
import socket

a, b = socket.socketpair()
sel = selectors.DefaultSelector()
try:
    key = sel.register(a, selectors.EVENT_READ, data='tag')
    print(key.fileobj is a, key.events, key.data)

    b.sendall(b'z')
    events = sel.select(timeout=1.0)
    for key, mask in events:
        print(key.data, mask)       # tag 1（EVENT_READ）
finally:
    sel.close()
    a.close()
    b.close()
```

- 常量：`EVENT_READ = 1`、`EVENT_WRITE = 2`；`SelectorKey = namedtuple('SelectorKey', ['fileobj', 'fd', 'events', 'data'])`。
- 类：`BaseSelector`、`SelectSelector`；`DefaultSelector = SelectSelector`（本仓无 `PollSelector`/`EpollSelector` 等）。
- 方法：
  - `register(fileobj, events, data=None)`：注册对象，返回 `SelectorKey`；同一 fd 重复注册抛 `KeyError`；`events` 必须包含 `EVENT_READ`/`EVENT_WRITE` 之一；
  - `unregister(fileobj)` / `modify(fileobj, events, data=None)` / `get_key(fileobj)` / `get_map()`；
  - `select(timeout=None)`：返回 `[(key, mask), ...]`，`mask` 为 `EVENT_READ`/`EVENT_WRITE` 或其按位组合；
  - `close()`；支持 `with sel:` 自动关闭。
- `SelectSelector.select` 内部把已注册对象分组成读/写列表交给 `select.select`，再把结果映射回 `SelectorKey`；同样受 `select` 的 fd 数量与 Windows socket-only 限制。
- `socketserver` 内部使用 `SelectSelector`（因无 `PollSelector`）。

---

## 10. `socketserver` 基础服务器

`socketserver` 提供 CPython 风格的同步服务器骨架，适合简单 TCP/UDP 服务或作为 `http.server` 的底座：

```python
import socketserver

class EchoHandler(socketserver.StreamRequestHandler):
    def handle(self):
        while True:
            line = self.rfile.readline()
            if not line:
                break
            self.wfile.write(line)

# 创建并绑定到系统分配的端口
server = socketserver.TCPServer(('127.0.0.1', 0), EchoHandler)
port = server.server_address[1]
print('listening on', port)

# 在另一 VM/线程中启动客户端并连接后，处理请求：
# server.handle_request()        # 处理一个请求（可配合 timeout）
# server.serve_forever()         # 循环处理直到 shutdown 标志
# server.server_close()          # 关闭监听 socket（with 退出自动调用）
```

### 10.1 类与职责

| 类 | 说明 |
|---|---|
| `BaseServer` | 服务器公共逻辑：`serve_forever(poll_interval=0.5)`、`handle_request()`、`shutdown()`、`server_close()`、`fileno()`、`verify_request`、`process_request`、`finish_request`、`handle_error`、`handle_timeout`、`service_actions` |
| `TCPServer` | TCP 监听服务器；`address_family=AF_INET`、`socket_type=SOCK_STREAM`、`request_queue_size`（默认 `getattr(socket, 'SOMAXCONN', 5)`，本仓无 `SOMAXCONN` 时取 5）、`allow_reuse_address=False`、`allow_reuse_port=False` |
| `UDPServer` | UDP 服务器；`socket_type=SOCK_DGRAM`、`max_packet_size=8192`；`get_request()` 返回 `(data, socket), client_addr` |
| `ThreadingMixIn` | 线程混入；本仓无线程实现，**退化为串行执行**（`process_request` 直接在当前线程调用 `process_request_thread`，类名/属性保留） |
| `ThreadingTCPServer` / `ThreadingUDPServer` | `ThreadingMixIn + TCPServer/UDPServer`，实际仍串行处理请求 |
| `BaseRequestHandler` | 请求处理基类：构造时保存 `request`、`client_address`、`server`，调用 `setup()` → `handle()` → `finish()` |
| `StreamRequestHandler` | 流式处理基类：`setup()` 创建 `self.rfile`（`connection.makefile('rb', rbufsize)`）与 `self.wfile`（`wbufsize=0` 时为无缓冲 `_SocketWriter`，否则 `makefile('wb', wbufsize)`）；`timeout`/`disable_nagle_algorithm` 可覆盖 |
| `DatagramRequestHandler` | 数据报处理基类：`self.packet`/`self.socket`、`BytesIO` 的 `rfile`/`wfile`；`finish()` 把 `wfile` 内容 `sendto` 回客户端 |
| `ForkingMixIn` 等 | 仅当 `hasattr(os, 'fork')` 时定义；Windows 不提供 |
| `UnixStreamServer` / `UnixDatagramServer` 等 | 仅当 `socket.AF_UNIX` 存在时定义；本仓 socket 未导出 `AF_UNIX`，因此不可用 |

### 10.2 使用要点与限制

- `TCPServer(server_address, RequestHandlerClass, bind_and_activate=True)` 在构造时创建 socket、绑定并 `listen`；绑定到端口 0 后 `server.server_address` 更新为实际分配的 `(host, port)`。
- `allow_reuse_address` / `allow_reuse_port` 默认 `False`；需要复用端口时可定义子类或设置类属性（`server_bind()` 中若 `allow_reuse_address=True` 且 socket 有 `SO_REUSEADDR` 则设置；`SO_REUSEPORT` 本仓未导出，因此 `allow_reuse_port` 实际不生效）。
- `serve_forever(poll_interval=0.5)` 使用 `SelectSelector` 监听 `self`，循环处理请求直到关闭标志；`handle_request()` 处理一个请求并遵守 `self.timeout`（若 `timeout` 到期则调用 `handle_timeout()`）。
- **单 VM 限制**：`BaseServer.shutdown()` 使用单线程 `_Event` 桩（无真实线程唤醒）；在单 VM 内调用 `serve_forever()` 会阻塞当前 VM，且 `shutdown()` 不能从另一个 VM 直接操作同一个服务器对象。本仓推荐用 `handle_request()` 循环处理固定数量请求，或在独立 VM 中运行服务器并自行通过 `threads`/共享区协调生命周期（参见 `docs/多线程使用说明与示例.md`）。
- `ThreadingMixIn` 的 `process_request` 是串行 fallback，**不会**并发处理多个连接；`ThreadingTCPServer`/`ThreadingUDPServer` 仅保持 API 形状。需要并发服务时，可结合多 VM（`threads.spawn`）或使用 `asyncio.start_server`。
- `StreamRequestHandler.wbufsize=0` 时 `wfile` 是无缓冲 `_SocketWriter`（`write` 直接 `sendall`，`flush` 为空操作）；`finish()` 关闭 `wfile`/`rfile`。
- `DatagramRequestHandler` 在 `finish()` 把 `wfile.getvalue()` 发回 `client_address`；不需要手动 `sendto`。
- `socketserver` 不提供 TLS；HTTPS/TLS 服务可通过子类包装 `server.socket`（见 `tests/suite/pyl_558_https_srv.py` 与 `ssl` 模块）。

---

## 11. 运行库、构建与验证

### 11.1 运行库与构建

- 原生插件：`build/Lib/_socket.pil`（C++ 编译，ABI v12；源码 `src/ext/socket/socket_core.cpp`）；脚本前端：`stdlib/socket.pyl`、`stdlib/select.pyl`、`stdlib/selectors.pyl`、`stdlib/socketserver.pyl`。
- Windows 上 `_socket.pil` 在模块入口调用 `WSAStartup`；`import socket` 后即可使用 `getaddrinfo`/socket API，无需业务代码手动初始化 Winsock。
- 不需要额外第三方库；使用系统网络栈（Winsock2 / POSIX socket）。
- 修改 `src/ext/socket/` 或 ABI 头后重建插件：

```bash
PIL=_socket ./build.sh release
```

- ABI 升级时旧 `.pil` 会在加载期被拒绝；ABI v12 起必须用 `PIL=all` 重建全部 `.pil` 与插件。
- `embed` 单文件构建不包含 `_socket.pil`，因此 `import socket` 不可用；需要网络的嵌入场景请保留外置插件与 `Lib` 目录。

### 11.2 验证状态与命令

离线用例（本地环回/fake，不访问外部网络）已入库：

```text
258_socket.pyl        TCP 环回 echo（threads worker 起服务端，主线程同步客户端；with 自动关闭）
549_socket_ext.pyl    外置 _socket + socket/select/selectors：常量、inet_pton/ntoa/htons、
                      getaddrinfo、TCP 环回、非阻塞/超时、UDP、selectors/select、makefile、IPv6
626_socket_init.pyl   Windows 首次网络调用 WSAStartup（getaddrinfo('localhost', 80)）
555_http_server.pyl   socketserver.TCPServer + http.server 与 http.client 环回端到端
```

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\258_socket.pyl
build\pylua.exe tests\suite\549_socket_ext.pyl
build\pylua.exe tests\suite\626_socket_init.pyl
build\pylua.exe tests\suite\555_http_server.pyl
```

- 本机 2026-12-28 已运行上述用例，均通过（IPv6 项按系统能力条件输出）。
- 真实公网/跨主机网络、防火墙/NAT、非环回 DNS 行为不在离线用例范围内。

---

## 12. 限制与已知偏差

1. **协议/地址族子集**：仅支持 `AF_INET`、`AF_INET6`（及 `getaddrinfo` 的 `AF_UNSPEC`）与 `SOCK_STREAM`/`SOCK_DGRAM`；**不支持 `AF_UNIX`、`SOCK_RAW`、`SOCK_SEQPACKET`、`SOCK_RDM`**，因此 `socketserver` 的 Unix 服务器类在本仓不定义。
2. **选项子集**：未导出 `SO_REUSEPORT`、`SOMAXCONN`、`IP_HDRINCL`、`IPV6_MULTICAST_*` 等常量；`setsockopt` 仅支持 int/bool/bytes 值；`getsockopt` 只返回 `int`（忽略 `buflen`，不支持返回原始字节选项）；`create_server(reuse_port=True)` 接受参数但不设置 `SO_REUSEPORT`。
3. **`flags` 参数**：`recv`/`recv_into`/`recvfrom`/`send`/`sendall` 接受 `flags` 但当前不透传，效果等同 `0`；不支持 `MSG_PEEK`、`MSG_WAITALL`、`MSG_DONTWAIT` 等。
4. **无 `recvmsg`/`sendmsg`/`recvmsg_into`/`sendmsg_afalg`/`send_fds`/`recv_fds`**，不支持辅助数据/文件描述符传递/`SO_TIMESTAMP` 等高级接口。
5. **`makefile` 模式有限**：支持 `'r'`、`'w'`、`'rb'`、`'wb'`；未完整实现 `r+`/`w+`/`a` 等混合/追加模式语义；文本模式依赖 `io.TextIOWrapper` 与 `SocketIO`。
6. **`socketpair` 为环回模拟**：不是 OS 原生 `socketpair(2)`；默认 family 为 `AF_INET`（非 `AF_UNIX`），通过本地环回 TCP/UDP 连接实现，需要本机环回可用；仅支持 `SOCK_STREAM`/`SOCK_DGRAM`。
7. **`select` 限制**：Windows 仅支持 socket fd；单次受 `FD_SETSIZE` 限制（约 63 个）；无 `poll`/`epoll`/`kqueue`/`devpoll`；`selectors.DefaultSelector` 恒为 `SelectSelector`；大并发/高 fd 场景请使用 `asyncio`（其外来 fd 就绪走宿主原生事件表）。
8. **`socketserver` 限制**：`ThreadingMixIn` 退化为串行执行（本仓无线程，类名/属性保留）；`ForkingMixIn` 仅 POSIX 有 `os.fork` 时定义；`BaseServer.shutdown()` 使用单线程 `_Event` 桩，单 VM 内 `serve_forever()` 阻塞且不能从另一 VM 操作同一服务器对象；`allow_reuse_port` 因无 `SO_REUSEPORT` 不生效；`request_queue_size` 因无 `SOMAXCONN` 默认 5。
9. **超时异常细节**：脚本层超时抛单参 `TimeoutError('timed out')`（无 `errno`）；`connect_ex` 对无 errno 的异常返回 `1`；`OSError.strerror` 在 Windows 取系统本地化文案，不带 `[WinError ...]` 前缀。
10. **外置插件/embed**：`socket` 依赖 `_socket.pil`；`embed` 单文件构建不包含 `_socket.pil`，`import socket` 不可用；`_socket` 原生层沿用旧式 `[value, errno]` 返回协议（业务代码用 `socket` 前端即可）。
11. **同步阻塞**：`socket` 是同步阻塞 API，DNS 解析、`connect`、`recv` 等会阻塞当前 VM 线程；异步网络请使用 `asyncio`，多连接并发可结合 `threads`/`asyncio`（连接对象不可跨 VM 共享）。
12. **TLS 不在本模块**：需要 TLS 时使用 `ssl` 模块（`SSLContext.wrap_socket` 等，基于 `_ssl.pil` 动态 OpenSSL 3.x）；`http.client`/`http.server`/`urllib` 等上层库在 socket/ssl 之上实现。

---

## 13. 参考与相关文档

- [标准库说明.md](../标准库说明.md)（`socket`/`select`/`selectors`/`socketserver` 在标准库中的位置与能力摘要）
- [已知问题.md](../已知问题.md)（`os`/`pathlib`/`subprocess`/`socket`、网络与 Web 标准库条目）
- [asyncio使用说明与示例.md](asyncio使用说明与示例.md)（异步 TCP/UDP、流、事件循环、原生就绪表）
- [多线程使用说明与示例.md](../多线程使用说明与示例.md)（`threads`/`thread_shared`，跨 VM 服务端/客户端协作）
- [使用说明.md](../使用说明.md)（模块总览、`_socket` 外置插件说明）
- 源码：`stdlib/socket.pyl`、`stdlib/select.pyl`、`stdlib/selectors.pyl`、`stdlib/socketserver.pyl`、`src/ext/socket/socket_core.cpp`
- 用例：`tests/suite/258_socket.pyl`、`549_socket_ext.pyl`、`626_socket_init.pyl`、`555_http_server.pyl`、`tests/suite/pyl_555_http_srv.py`

# fibersocket 模块（原生内核 `_fibersocket` + 脚本前端 `fibersocket`）设计与使用说明

> 原生内核：`_fibersocket.pil`（外置 `.pil` 插件，源码 `src/ext/fibersocket/fibersocket_core.cpp`，C++20 / ABI v13）
> 脚本前端：`stdlib/fibersocket.pyl`
> 回归用例：`tests/suite/971_fibersocket_abi13.pyl`、`tests/suite/972_fibersocket_fiber.pyl`
> 相关文档：[Fiber 用户态纤程使用示例](../Fiber_用户态纤程_使用示例.md)、[socket 网络基础库使用说明及示例](socket网络基础库使用说明及示例.md)、[插件开发](../插件开发.md)、[线程共享数据结构](../线程共享数据结构.md)

---

## 1. 定位与设计

`fibersocket` 是面向 **Fiber/GreenThread 协作** 的 socket 通讯库，分为两层：

- **原生层 `_fibersocket`（`_fibersocket.pil`）**：提供始终以非阻塞模式工作的 `_fibersocket.Socket` 插件对象与模块级原语（创建/包装/环回 socketpair/地址解析/等待就绪/inet 转换/错误描述）。原生函数只做单次系统调用，遇 `EWOULDBLOCK/EINPROGRESS` 抛带 `errno`/`strerror` 的 `BlockingIOError`，不在原生调用内切换 Fiber（当前 ABI 无插件可用的 Fiber 挂起槽，见 §6）。
- **脚本层 `fibersocket`（`stdlib/fibersocket.pyl`）**：提供同步阻塞风格的 `fibersocket.socket` 与模块函数，把原生的 `BlockingIOError` 转换为协作等待：
  - **GreenThread 内**：调用 `fiber._io_wait(fd, mask, timeout)` 挂起当前 Fiber；调度器空闲时直接驱动 `pyl_aio_poll_events` 并在 fd 就绪时唤醒，不阻塞 OS 线程，也不需要轮询。
  - **非 GreenThread（主线程/普通脚本）**：回退到原生 `_fibersocket.wait_ready(fd, mask, timeout)`（`select`）阻塞等待，语义等价于普通同步 socket。
  - **超时语义**：`None` 协作式无限等待；`0` 非阻塞（立即抛 `BlockingIOError`）；`> 0` 秒超过抛 `TimeoutError('timed out')`。

分层与数据流：

```text
业务脚本：import fibersocket
  fibersocket.socket (stdlib/fibersocket.pyl)
    ├─ 非阻塞原语调用（send/recv/recv_into/accept/connect/...）
    │    → _fibersocket.Socket（T_PLUGIN 对象，ABI v13 对象协议）
    ├─ EWOULDBLOCK → fiber._io_wait(fd, mask, timeout)（GreenThread）
    │                 或 _fibersocket.wait_ready(fd, mask, timeout)（主线程回退）
    └─ 缓冲流式读取（read/readline/readuntil/read_exact/recv_exact）
```

---

## 2. ABI v13 特性使用说明

| 分类 | 使用的 ABI v13 槽 / 钩子 | 在 `_fibersocket` 中的落点 |
|---|---|---|
| 缓冲区零拷贝 | `buffer_info` / `shared_data` / `new_bytes_uninit` | `send`/`sendto` 读取任意缓冲对象（`bytes`/`bytearray`/`memoryview`/`array`/`thread_shared.Buffer`/实现 `buffer` 钩子的插件对象）的原始指针直达系统调用；`recv_into`/`recvfrom_into` 把内核数据直接写入可写缓冲区；`memoryview(sock)` 通过 `buffer` 钩子暴露内部接收缓冲只读视图；`inet_pton` 与 `rx_take`/`next` 用 `new_bytes_uninit` 定长直写 GC `bytes` |
| 容器直通 | `new_list_n` / `list_push` / `seq_get` / `dict_next` / `dict_get_cstr` / `str_value` / `compare` | 地址/列表返回值用 `new_list_n` 预分配；`bind(host,port)`/`connect(host,port)`/`sendto(data,(host,port))` 支持单序列地址（`seq_get`）；`apply(options)` 用 `pylua::DictCursor`（`dict_next` 零迭代器分配）遍历选项字典；`create(..., options)` 用 `dict_get_cstr` 读 `bufsize`；`getitem/setitem` 用 `str_value` 转换选项键；`sndbuf/rcvbuf` 用 `compare` 校验 `>= 0` |
| 对象协议钩子（10 个 v13 新钩子全用齐） | `setitem`/`delitem`/`delattr`/`str`/`bool_val`/`equal`/`hash`/`enter`/`exit`/`buffer`（以及既有 `getattr`/`setattr`/`iter`/`next`/`len`/`getitem`/`contains`/`call`/`repr`/`free`） | 原生 `Socket` 支持 `sock[key]` 命名选项读写/删除、`sock.timeout = 1.0` 属性、未识别属性回落宿主属性字典（`PYL_OBJ_ALLOW_ATTRS`）、`str()/repr()`、`bool(sock)` 表示是否打开、`==`/`hash(sock)`（可作 dict 键）、`with sock as s:` 自动关闭、`memoryview(sock)` 只读未读缓冲、`len(sock)` 未读字节数、`b'x' in sock` 缓冲子串查找、`sock(data)` 等价 `send`、`for line in sock` 按行产出内部缓冲 |
| Fiber 协作提示 | `green_yield` / `green_cancelled` | `getaddrinfo` 大结果构建与 `apply` 选项遍历中周期调用：`green_yield` 标记公平让出点，`green_cancelled` 在 Fiber 已请求取消时抛 `RuntimeError('fiber cancelled')`（与调度器同文案） |
| 异常 | `find_global` + `pcall` 构造 OSError 族 + `raise_value`（v9 非抛出协议） | 原生错误保留 `errno`/`strerror` 属性并按 would-block 自动选择 `BlockingIOError`；C++ 异常仅在插件内部展开，所有导出入口/钩子 try/catch 收口，不穿透 C ABI |

> 说明：ABI v13 同版本表尾已追加 `fiber_event_wait` 槽，且 `blocking_call` 已实现 GreenThread 协作化（挂起当前 Fiber，worker 完成经 `FiberEvent(WAKE)`/`ExternalEventQueue` 唤醒；非 GreenThread 仍回退 `condition_variable`）。`fibersocket` 仍保持“原生非阻塞原语 + 脚本 `_io_wait`”分层（兼容原有脚本 API 与主线程回退），未改原生 Socket 契约；如需原生方法自身协作阻塞，可在 `_fibersocket` 后续版本直接改用 `fiber_event_wait`。实现细节见 §6。

---

## 3. 原生层 `_fibersocket` 接口

### 3.1 模块级函数与常量

| 接口 | 说明 |
|---|---|
| `create(family=AF_INET, type=SOCK_STREAM, proto=0, bufsize=65536, options=None)`（别名 `open`） | 创建非阻塞 `Socket` 对象；`bufsize` 为内部固定接收缓冲容量（1..64MiB）；`options` 为选项字典（支持 `bufsize` 及命名选项，见 §3.3） |
| `wrap(fd, family=AF_INET, type=SOCK_STREAM, proto=0, bufsize=65536)` | 包装已有 fd 为非阻塞 `Socket` 对象（与 `detach()` 配对） |
| `socketpair()` | 创建一对已连接的本地 TCP 环回套接字，返回 `[sock1, sock2]` |
| `wait_ready(fd, mask, timeout=None)` | 阻塞式 `select` 等待；`mask` 1=可读 2=可写 3=任一；返回就绪位，超时返回 0，`timeout=None` 无限等待 |
| `getaddrinfo(host, port, family=0, type=0, proto=0, flags=0)` | 返回 `[[family, type, proto, canonname, host, port], ...]` |
| `gethostname()` / `gethostbyname(host)` | 主机名/IPv4 解析 |
| `inet_pton(family, text)` / `inet_ntop(family, packed)` | 文本/二进制 IP 转换（`inet_pton` 用 `new_bytes_uninit` 直写） |
| `error_string(errno)` | 错误码文本 |
| 常量 | `AF_INET`/`AF_INET6`/`AF_UNSPEC`、`SOCK_STREAM`/`SOCK_DGRAM`、`SOL_SOCKET`、`SO_REUSEADDR`/`SO_KEEPALIVE`/`SO_BROADCAST`/`SO_ERROR`/`SO_SNDBUF`/`SO_RCVBUF`、`TCP_NODELAY`、`IPPROTO_*`、`IPV6_V6ONLY`、`SHUT_*`、`AI_*`、`MSG_PEEK`、`E*` 错误码 |

### 3.2 `Socket` 对象方法

- 生命周期：`fileno()`、`close()`（幂等）、`detach()`（返回 fd 且不再管理）、`shutdown(how)`；GC 回收对象时 `free` 钩子关闭仍打开的 fd。
- 地址/连接：`bind(host, port)` 或 `bind((host, port))`、`listen(backlog=128)`、`accept() -> [sock, host, port]`、`connect(host, port)` 或 `connect((host, port))`、`connect_result() -> SO_ERROR`（非阻塞 connect 后检查结果）、`getsockname()/getpeername() -> [host, port]`。
- 收发：`send(data[, flags]) -> n`、`sendto(data, host, port[, flags])` 或 `sendto(data, (host, port))`、`recv(size[, flags]) -> bytes`、`recv_into(buffer[, nbytes[, flags]]) -> n`、`recvfrom(size[, flags]) -> [bytes, host, port]`、`recvfrom_into(buffer[, nbytes[, flags]]) -> [n, host, port]`。
- 内部接收缓冲（固定容量、从不 realloc，供零拷贝视图/行迭代）：`recv_into_self(nbytes=0[, flags]) -> n`（追加式，满抛 `BufferError`）、`rx_take(nbytes=0) -> bytes`（消费前 n 字节）、`rx_clear()`。
- 选项：`setsockopt(level, optname, value)`（int 或缓冲对象）、`getsockopt(level, optname[, buflen])`、`apply(options_dict)`；命名选项对象协议见 §3.3。
- 状态：`stats() -> {fd, family, type, closed, rx_len, bufsize}`；属性 `fd`/`family`/`type`/`proto`/`closed`/`timeout`/`blocking`/`rx_len`/`buffered`/`bufsize`。
- 对象协议附加语义：`len(sock)` = 内部未读字节数；`iter(sock)`/`next(sock)` 从内部缓冲按 `\n` 切行（无完整行返回 `StopIteration`，保留残余待下次 `recv_into_self` 追加）；`b'x' in sock` 在未读缓冲中查找子串；`sock(data)` 等价 `send(data)`；`with sock as s:` 退出自动 `close()` 返回 `False`；`memoryview(sock)` 返回未读缓冲只读视图。

### 3.3 命名选项（`sock[key]` / `sock.apply(dict)`）

| 键 | 说明 |
|---|---|
| `nodelay` | `IPPROTO_TCP/TCP_NODELAY` 整数 |
| `reuseaddr`/`keepalive`/`broadcast` | `SOL_SOCKET/SO_*` 整数 |
| `sndbuf`/`rcvbuf` | `SOL_SOCKET/SO_*BUF`，设置值必须 `>= 0`（否则 `ValueError`） |
| `v6only` | `IPPROTO_IPV6/IPV6_V6ONLY` |
| `error` | `SOL_SOCKET/SO_ERROR`（只读，写入抛 `TypeError`） |
| `timeout` | `None` 或非负浮点秒（`sock.timeout = ...` 同义） |
| `blocking` | 布尔（`True` ↔ `timeout=None`，`False` ↔ `timeout=0`） |

`del sock[key]`：`timeout`/`blocking` 复位为 `None`，整数选项复位为 0；未知键或只读键行为同 Python 映射（`KeyError`/`TypeError`）。

---

## 4. 脚本层 `fibersocket` 接口

### 4.1 `fibersocket.socket`

构造：`socket(family=AF_INET, type=SOCK_STREAM, proto=0, fileno=None, bufsize=65536, options=None)`（前 4 个位置参数与 CPython 对齐；`bufsize`/`options` 建议关键字传入）。

- 基础：`family`/`type`/`proto`/`fd`/`closed` 属性，`fileno()`、`close()`、`detach()`、`shutdown(how)`、上下文管理（`with` 自动关闭）、`repr`/`str`/`bool`/`==`/`hash`/`len`/`in`/`call`/迭代（转发原生对象协议）。
- 超时/阻塞：`settimeout(v)`、`gettimeout()`、`setblocking(flag)`、`getblocking()`；`timeout` 与 `blocking` 属性可读写/删除。
- 连接/监听：`bind(address)`、`listen(backlog=128)`、`connect(address)`（协作等待可写 + `connect_result` 检查 `SO_ERROR`）、`connect_ex(address)`、`accept() -> (socket, addr)`。
- 收发：`recv(bufsize, flags=0)`、`recv_into(buffer, nbytes=0, flags=0)`（零拷贝直写）、`recvfrom`、`recvfrom_into`、`recv_into_self`、`send(data, flags=0)`（零拷贝读取任意缓冲对象）、`sendall(data, flags=0)`（`memoryview` 零拷贝切片循环）、`sendto(data, address, flags=0)`、`recv_exact(n)`。
- 流式缓冲：`read(n=-1)`、`readline(limit=-1)`、`readuntil(sep=b'\n')`、`read_exact(n)`、`view()`（返回内部未读缓冲只读 `memoryview`）。
- 选项/地址/状态：`setsockopt`、`getsockopt`、`getsockname`、`getpeername`、`apply(dict)`、`stats()`，以及命名选项 `sock[key]`/`sock[key] = v`/`del sock[key]`。

### 4.2 模块级函数

`getaddrinfo(host, port, family=0, type=0, proto=0, flags=0)`（失败抛 `gaierror(OSError)`）、`gethostname()`、`gethostbyname(host)`、`inet_pton`/`inet_ntop`/`inet_aton`/`inet_ntoa`、`htons`/`ntohs`/`htonl`/`ntohl`、`socketpair(family=AF_INET, type=SOCK_STREAM, proto=0)` → `(sock1, sock2)`、`create_connection(address, timeout=None, source_address=None)`、`create_server(address, family=AF_INET, backlog=128, reuse_port=False)`、`listen(port=0, host='127.0.0.1', backlog=128)` → `(sock, port)`、`error_string(err)`；常量与 `AddressFamily`/`SocketKind`/`error`/`timeout`/`herror`/`gaierror` 别名。

---

## 5. 使用示例

### 5.1 GreenThread 内协作 TCP 回显（不阻塞调度器）

```python
import fibersocket as fs
import greenthread as gt

def main():
    srv = fs.socket(fs.AF_INET, fs.SOCK_STREAM)
    srv.bind(('127.0.0.1', 0))
    srv.listen(8)
    port = srv.getsockname()[1]

    def client():
        c = fs.socket()
        c.connect(('127.0.0.1', port))
        c.sendall(b'hello' * 1000)
        got = c.recv_exact(5000)
        c.close()
        return got == b'hello' * 1000

    t = gt.spawn(client)
    conn, addr = srv.accept()
    data = conn.recv_exact(5000)
    conn.sendall(data)
    conn.close()
    print('client ok:', gt.join(t))
    srv.close()
    return True

gt.run_until_complete(main)
```

### 5.2 零拷贝收发与共享区

```python
import fibersocket as fs
import thread_shared as ts

a, b = fs.socketpair()
buf = bytearray(8)
a.send(b'12345678')
n = b.recv_into(buf, 8)          # 内核直写 bytearray（buffer_info）
print(n, bytes(buf[:n]))

sh = ts.buffer(8)
b.send(memoryview(buf)[:n])      # memoryview 零拷贝发送
m = a.recv_into(sh.view(), 8)    # thread_shared.Buffer 作为 recv_into 目标（shared_data）
print(m, bytes(sh.view()[:m]))
a.close(); b.close()
```

### 5.3 原生对象协议（直用 `_fibersocket`）

```python
import _fibersocket as nfs

a, b = nfs.socketpair()
a.apply({'nodelay': 1, 'timeout': 0.5})
a.send(b'line1\nline2\n')
print(b.recv_into_self(64))      # 7
print(len(b), list(b))           # 7, [b'line1\n', b'line2\n']
print(b'two' in b, bytes(memoryview(b)))   # True, b''
with a as s:
    pass
print(a.closed)                  # True
```

---

## 6. ABI 协作能力现状（已补齐项与剩余需求）

1. **插件侧 Fiber 协作等待槽（已实现，v13 同版本表尾追加、不提升版本号）**：
   - 新增 `pyl_ApiV1::fiber_event_wait(pyl_vm*, intptr_t fd, uint32_t mask, double timeout_s, int *err)`（宿主 `pyl_fiber_event_wait`）：在 GreenThread 内挂起当前 Fiber（调度器 `GreenWait mode=8` + aio watch + TimerService），由调度器 aio poll 唤醒；
   - 返回 `>0` 就绪位（1=可读 / 2=可写）、`0` 超时（`timeout_s == 0` 立即返回 0）、`-1` 失败且 `*err = PYL_FIBER_WAIT_ERR_*`（`NOT_GREEN=1` / `CANNOT_SUSPEND=2` / `INVALID=3` / `ABORTED=4` / `FAILED=5`）；`ABORTED` 表示被取消/异常唤醒且宿主持有 pending 异常，插件须立即返回 `PYL_UNDEF` 让宿主重抛；
   - 仅在可挂起的 GreenThread 内生效；主线程/普通 Fiber 返回 `NOT_GREEN`，`NoSwitchGuard`/跨原生回调边界返回 `CANNOT_SUSPEND`。回归用例：`tests/suite/973_fiber_wait_blocking_coop.pyl`（`testcxx.fiber_wait`）。`_fibersocket` 当前脚本分层仍走 `fiber._io_wait`，原生方法保持非阻塞契约。
2. **`blocking_call` 真正 Fiber 协作化（已实现）**：`pyl_blocking_run_sync` 在 GreenThread 内提交 worker 后不再用 `condition_variable` 阻塞 OS 线程，而是把当前 Fiber 挂到调度器 `GreenWait mode=9`（外部事件等待）；worker 完成回调向 `ExternalEventQueue` 投递 `FiberEvent(WAKE)` 并 `pyl_aio_wake` 唤醒 aio poll，调度器 `pyl_event_dispatch` 投递后唤醒该 Fiber。非 GreenThread（主线程/普通 Fiber/不可挂起上下文）仍保留 `condition_variable` 同步等待；取消/异常唤醒时等待 worker 完成后再返回，保证 ABI 同步契约下调用方栈上的 `fn`/`ud` 生命周期安全。回归用例：`tests/suite/973_fiber_wait_blocking_coop.pyl`（`testcxx.blocking_sleep`，含 ticker 协作性与并发）。
3. **`new_bytes_uninit` 可变长度/收缩（待补）**：`recv(size)` 等变长读取无法直接预分配 `want` 字节后按实际 `got` 缩短（没有 `bytes_set_len`/截断 API）：当前 `_fibersocket.recv` 对变长结果走中间缓冲 + `new_bytes` 拷贝，零拷贝直写只用于定长（`inet_pton`/`rx_take`/`next`）。建议新增 `int pyl_bytes_resize(pyl_vm*, pyl_value bytes, size_t new_len)`（仅允许缩短，更新 `len`）或 `new_bytes_uninit` 返回可由 `bytes_set_len` 调整的对象；这样 TCP `recv` 可把内核数据直接写入最终 `bytes` 载荷，无需二次拷贝。
4. **插件 buffer 导出指针的生命周期契约（待补）**：`memoryview(plugin_obj)` 通过 `buffer` 钩子捕获 `bi.data` 但宿主不跟踪后续重分配；当前库用固定容量内部缓冲规避（永不 realloc，`recv_into_self` 满则抛 `BufferError`）。若希望插件缓冲区动态扩容，建议 ABI 提供 buffer 锁定/重定位通知或 `buffer_release` 钩子（类似 Python buffer protocol 的 export count），否则文档应明确“`buffer` 钩子导出的指针须在对象存活期地址恒定”。
5. **（可选）插件侧异步 DNS**：`getaddrinfo(host)` 目前同步解析可能短暂阻塞 VM 线程；可把 DNS 解析经阻塞 Worker 池提交并以 Fiber 事件唤醒，实现完全非阻塞的域名连接（当前 `blocking_call` 已协作化，具备落地基础）。

---

## 7. 构建与限制

- 构建：`PIL=_fibersocket ./build.sh release` 重新生成 `build/Lib/_fibersocket.pil`；或 `PIL=all ./build.sh release`。CMake 目标为 `_fibersocket`（输出 `Lib/_fibersocket.pil`，Windows 链接 `ws2_32`）。
- 外置依赖：`fibersocket` 依赖外置 `_fibersocket.pil`；embed 单文件形态不包含 `.pil`，需将 `.pil` 放到宿主 `Lib/` 目录。
- 支持范围：`AF_INET`/`AF_INET6` 的 TCP/UDP（`SOCK_STREAM`/`SOCK_DGRAM`）、`getaddrinfo`、命名选项；`socketpair` 为本地 TCP 环回实现（仅 `AF_INET`/`SOCK_STREAM`）。不提供 `AF_UNIX`、`SOCK_RAW`、`makefile`/`SocketIO`、`ssl` 封装；`recv` 返回新 `bytes` 时有一次拷贝（零拷贝路径为 `recv_into`/共享区写入与 `send`/`sendall` 的缓冲读取）；原生层不改 `blocking` 模式（始终非阻塞，阻塞语义由前端 `timeout` + 协作等待实现）；异步 `await` 集成（asyncio）不在本模块范围（请用 `asyncio` 自带 socket 流）。
- 平台：Windows 使用 Winsock2（`ioctlsocket`/`select`），POSIX 使用 BSD socket（`fcntl(O_NONBLOCK)`/`select`）；`wait_ready` 受 `select` 的 `FD_SETSIZE` 限制（仅主线程回退路径使用）。

# ssl 协议库使用说明及示例

> 模块名：`ssl`（`stdlib/ssl.pyl`）+ 原生 `_ssl.pil`（外置插件，运行期动态加载 **OpenSSL 3.x**）
> 口径：CPython `ssl` 接口级子集——`SSLContext` / `SSLSocket`、证书与私钥加载、证书校验、主机名校验、ALPN、客户端/服务端握手、PEM/DER 转换、`RAND_bytes`
> 差异清单：[已知问题.md](../已知问题.md)（`ssl` 条目）；底层 socket：[socket网络基础库使用说明及示例.md](socket网络基础库使用说明及示例.md)；上层 HTTPS：[标准库说明.md](../标准库说明.md)；异步网络：[asyncio使用说明与示例.md](asyncio使用说明与示例.md)。
> 回归用例：`tests/suite/557_ssl.pyl`、`622_ssl_verify.pyl`、`694_ssl_audit08.pyl`、`558_https.pyl`（本地环回 TLS，证书在 `tests/data/ssl/`）。

---

## 1. 快速开始

### 1.1 TLS 客户端

```python
import socket
import ssl

ctx = ssl.create_default_context(cafile='/path/to/ca.pem')

raw = socket.create_connection(('127.0.0.1', 4433), timeout=5)
s = ctx.wrap_socket(raw, server_hostname='server.example.com')
try:
    s.sendall(b'hello tls')
    data = s.recv(4096)
    print(data)
    print(s.version())          # 如 'TLSv1.3'
    print(s.cipher())           # 如 ('TLS_AES_256_GCM_SHA384', 'TLSv1.3', 256)
finally:
    s.close()
```

- `create_default_context(cafile=...)` 创建客户端上下文：默认 `verify_mode=CERT_REQUIRED`、`check_hostname=True`。
- `ctx.wrap_socket(raw, server_hostname=host)` 会**接管并 detach 原 socket**；之后应使用返回的 `SSLSocket`，不要再使用 `raw`。
- `server_hostname` 是主机名校验与 SNI 使用的名称；使用 `check_hostname=True` 时必须提供。
- `with ctx.wrap_socket(...) as s:` 退出自动关闭；`s.close()` 关闭底层 socket。

### 1.2 TLS 服务端

```python
import socket
import ssl

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(('127.0.0.1', 0))
srv.listen(8)
port = srv.getsockname()[1]

ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain('/path/to/server.pem', '/path/to/server.key')

try:
    conn, addr = srv.accept()
    s = ctx.wrap_socket(conn, server_side=True)
    try:
        data = s.recv(4096)
        s.sendall(b'echo:' + data)
    finally:
        s.close()
finally:
    srv.close()
```

- 服务端上下文用 `PROTOCOL_TLS_SERVER`；必须 `load_cert_chain(certfile, keyfile)` 加载证书链与私钥。
- 默认服务端 `verify_mode=CERT_NONE`（不要求客户端证书）；需要双向认证时设置 `CERT_REQUIRED` 并 `load_verify_locations(...)` 提供客户端 CA。
- 服务端 `wrap_socket(conn, server_side=True)` 不接受 `server_hostname`。

### 1.3 与 HTTP 客户端/服务器配合

`http.client`、`urllib.request`、`http.server` 在 `socket`/`ssl` 之上实现 HTTPS：

```python
import http.client
import ssl
import urllib.request

ctx = ssl.create_default_context(cafile='/path/to/ca.pem')

conn = http.client.HTTPSConnection('127.0.0.1', 8443, context=ctx, timeout=3)
conn.request('GET', '/')
resp = conn.getresponse()
print(resp.status, resp.read())
conn.close()

with urllib.request.urlopen('https://127.0.0.1:8443/', context=ctx, timeout=3) as r:
    print(r.status, r.read())
```

### 1.4 关键约定

- **客户端必须显式提供信任来源**：`create_default_context()` 不带参数会加载系统信任库（Windows 系统存储 `ROOT`/`CA`；POSIX 默认验证路径）；测试/自签场景通常传 `cafile`/`capath`/`cadata`。
- **主机名校验**：`PROTOCOL_TLS_CLIENT` / `create_default_context()` 默认开启 `check_hostname`；`wrap_socket` 必须提供 `server_hostname`，DNS 名称会发送 SNI 并校验证书主机名，IP 字面量不发 SNI 而按 IP 校验证书。
- **证书格式**：`load_cert_chain` 加载 PEM 证书链与私钥（`keyfile` 省略时从 `certfile` 读取）；`load_verify_locations` 支持 `cafile`、`capath`、`cadata`（ASCII PEM 字符串或 DER `bytes`）。
- **超时与非阻塞**：`SSLSocket` 继承 `socket.socket` 的超时设置；`timeout=0` 时遇到 `WANT_READ`/`WANT_WRITE` 抛 `SSLWantReadError`/`SSLWantWriteError`；`timeout>0` 时内部按 socket 超时等待，超时抛 `TimeoutError('timed out')`。
- **缺 OpenSSL**：`import ssl` 仍成功，但 TLS 操作（创建上下文/包装/握手/`RAND_bytes` 等）失败；`_ssl.available() == 0`、`_ssl.error()` 给出加载原因（见 §10）。
- **外置插件**：`ssl` 依赖外置 `_ssl.pil` 与动态 OpenSSL 3.x；`embed` 单文件构建不含 `_ssl.pil`，`import ssl` 不可用。
- **同步阻塞**：`ssl` 是同步 API，握手与读写会阻塞当前 VM 线程；需要异步 TLS 网络时使用 `asyncio` 的网络栈/上层异步客户端（本模块不提供 `wrap_bio`/`MemoryBIO`）。

---

## 2. 架构与导入路径

```text
业务代码: import ssl / from ssl import SSLContext, create_default_context
  ▼
stdlib/ssl.pyl                       CPython ssl 接口级前端（脚本层）
  │  SSLContext / SSLSocket / 异常层次 / 证书转换 / RAND_* /
  │  create_default_context / wrap_socket / get_server_certificate
  ▼
build/Lib/_ssl.pil                   原生层（C++ 插件，ABI v12）
  │  src/ext/ssl/ssl_core.cpp
  │  运行期动态加载 OpenSSL 3.x：libssl-3-*.dll / libcrypto-3-*.dll
  │  （Windows 优先 .pil 同目录；POSIX 动态库搜索）
  │  SSL_CTX / SSL / X509 / PEM / DER / RAND_bytes / ALPN
  ▼
OpenSSL 3.x 运行库
```

- 脚本层负责 CPython 形状（上下文默认值、校验开关、`wrap_socket` 接管 socket、超时循环、异常映射、证书格式转换）；原生层直接调用 OpenSSL C API。
- `_ssl` 原生模块只导出少量入口：`available()`、`error()`、`ctx_new(server_side)`、`rand_bytes(n)`；上下文/SSL 对象通过插件对象方法暴露。
- 原生层错误沿用旧式 `[value, errno, msg]` / `[value, status, msg]` 列表返回；脚本层 `ssl.pyl` 转成 `SSLError` 或特定子类。部分底层参数错误会以 `RuntimeError` 形式透出（如主机名过长、直接调用 `_ssl` 时的非法参数），正常 `ssl` 高层 API 的 TLS 错误为 `SSLError` 子类。
- 支持导入的公共面：
  - 上下文：`SSLContext`、`create_default_context`、`_create_unverified_context`、`_create_default_https_context`、`wrap_socket`（legacy 模块级函数）；
  - 连接：`SSLSocket`；
  - 异常：`SSLError`、`SSLZeroReturnError`、`SSLWantReadError`、`SSLWantWriteError`、`SSLSyscallError`、`SSLEOFError`、`SSLCertVerificationError`、`CertificateError`；
  - 常量/枚举：`PROTOCOL_TLS`、`PROTOCOL_TLS_CLIENT`、`PROTOCOL_TLS_SERVER`、`PROTOCOL_SSLv23`、`CERT_NONE`/`CERT_OPTIONAL`/`CERT_REQUIRED`、`TLSVersion`、`Options`、`VerifyFlags`、`VerifyMode`、`Purpose`、`SSL_ERROR_*`、`HAS_*`；
  - 工具：`DER_cert_to_PEM_cert`、`PEM_cert_to_DER_cert`、`cert_time_to_seconds`、`get_server_certificate`、`RAND_bytes`、`RAND_status`、`RAND_add`、`get_sigalgs`；
  - 版本信息：`OPENSSL_VERSION`、`OPENSSL_VERSION_INFO`、`OPENSSL_VERSION_NUMBER`、`_OPENSSL_API_VERSION`、`_DEFAULT_CIPHERS`。

### 2.1 推荐导入

```python
import ssl
from ssl import SSLContext, create_default_context, Purpose, CERT_REQUIRED, CERT_NONE
```

---

## 3. `SSLContext` 上下文

### 3.1 构造与默认值

```python
ctx_client = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)   # 客户端：校验对端 + 主机名
ctx_server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)   # 服务端
ctx_generic = ssl.SSLContext(ssl.PROTOCOL_TLS)         # 通用 TLS（默认不校验）
```

| `protocol` | 含义 | 默认 `verify_mode` | 默认 `check_hostname` |
|---|---|---|---|
| `PROTOCOL_TLS_CLIENT`（0） | 客户端 TLS | `CERT_REQUIRED` | `True` |
| `PROTOCOL_TLS_SERVER`（2） | 服务端 TLS | `CERT_NONE` | `False` |
| `PROTOCOL_TLS`（1，`PROTOCOL_SSLv23` 别名） | 通用 TLS | `CERT_NONE` | `False` |

- 构造时创建原生 `SSL_CTX`（客户端/服务端 method 由协议决定）。
- 属性 `protocol` 保存传入值；`verify_mode` / `check_hostname` / `minimum_version` / `maximum_version` 为可读写属性（见下）。
- 兼容属性 `options`（默认 `0`）、`hostname_checks_common_name`（`True`）、`post_handshake_auth`（`None`）保留但当前不下发 OpenSSL（见 §11）。

### 3.2 校验模式与主机名校验

```python
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
print(ctx.verify_mode, ctx.check_hostname)   # 2 True

ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_REQUIRED          # 仍校验证书链，但不校主机名

# 或完全关闭校验（仅测试/自签场景）
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE
```

- `verify_mode` 取值：`CERT_NONE`（0）、`CERT_OPTIONAL`（1）、`CERT_REQUIRED`（2）；其他值抛 `ValueError('invalid verify_mode')`。
- 约束：
  - `check_hostname=True` 时不能把 `verify_mode` 设为 `CERT_NONE`（抛 `ValueError('Cannot set verify_mode to CERT_NONE when check_hostname is enabled.')`）；
  - `verify_mode=CERT_NONE` 时不能把 `check_hostname` 设为 `True`（抛 `ValueError('Cannot set check_hostname to True when verify_mode is CERT_NONE')`）。
- 修改 `verify_mode` 会立即下发到 OpenSSL `SSL_CTX_set_verify`：
  - `CERT_NONE` → 不校验；
  - `CERT_REQUIRED`/`CERT_OPTIONAL` → 客户端/服务端均启用 `SSL_VERIFY_PEER`；服务端 `CERT_REQUIRED` 额外启用 `SSL_VERIFY_FAIL_IF_NO_PEER_CERT`。
- 主机名校验由 `check_hostname` + `wrap_socket(..., server_hostname=host)` 驱动：DNS 名称通过 SNI + OpenSSL `SSL_set1_host` 校验；IP 字面量通过 `X509_VERIFY_PARAM_set1_ip_asc` 校验（不发 SNI）。
- `Purpose.SERVER_AUTH` / `Purpose.CLIENT_AUTH` 是 `create_default_context` 的用途标记（`repr` 为 `<Purpose.SERVER_AUTH>` / `<Purpose.CLIENT_AUTH>`）。

### 3.3 证书与私钥加载

```python
# 服务端：证书链 + 私钥（keyfile 省略时从 certfile 中读取）
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain('/path/to/server.pem', '/path/to/server.key')

# 或证书与私钥合并在同一 PEM 文件
ctx.load_cert_chain('/path/to/combined.pem')

# 校验私钥与证书是否匹配（返回 1/0）
print(ctx.check_private_key())

# 加载 CA（文件 / 目录 / 内存）
ctx.load_verify_locations(cafile='/path/to/ca.pem')
ctx.load_verify_locations(capath='/etc/ssl/certs')
ctx.load_verify_locations(cadata='-----BEGIN CERTIFICATE-----\n...')
ctx.load_verify_locations(cadata=der_bytes)
```

- `load_cert_chain(certfile, keyfile=None, password=None)`：
  - 证书链文件必须为 PEM；`keyfile` 为 `None` 时使用 `certfile`；
  - 加载后检查证书与私钥匹配，失败抛 `SSLError`；
  - `password` 参数被接受但当前**未用于加密私钥解密**（加密私钥请先解密为明文 PEM，见 §11）。
- `load_verify_locations(cafile=None, capath=None, cadata=None)`：
  - `cafile`：CA PEM 文件；`capath`：CA 目录；
  - `cadata`：`str`（ASCII PEM 文本，可含多个证书）或 `bytes`（DER 证书，可拼接多个 DER）；
  - 失败（文件不存在/格式错误/未加入任何证书）抛 `SSLError`；仅传空参数时成功但不加入证书。
- `load_default_certs(purpose=None)`：
  - Windows：从系统证书存储 `ROOT` 与 `CA` 导入可用于 ServerAuth 的证书（过滤禁用/非 ServerAuth 项）；
  - POSIX：调用 `SSL_CTX_set_default_verify_paths`；
  - 原生加载失败时脚本层静默返回（不抛错）；`purpose` 参数当前不用于过滤。
- `set_default_verify_paths()`：直接调用 OpenSSL 默认验证路径；失败抛 `SSLError`。
- `SSLContext` 可在同一 VM 内复用创建多个连接；不要跨 `threads` VM 共享上下文或 socket。

### 3.4 协议版本与加密套件

```python
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.minimum_version = ssl.TLSVersion.TLSv1_2
ctx.maximum_version = ssl.TLSVersion.TLSv1_3

ctx.set_ciphers('ECDHE+AESGCM:ECDHE+CHACHA20')
# TLS 1.3 套件也可直接传（原生会尝试 set_cipher_list 与 set_ciphersuites）
ctx.set_ciphers('TLS_AES_256_GCM_SHA384')
```

- `TLSVersion` 常量：`MINIMUM_SUPPORTED=0`、`SSLv3=0x0300`、`TLSv1=0x0301`、`TLSv1_1=0x0302`、`TLSv1_2=0x0303`、`TLSv1_3=0x0304`、`MAXIMUM_SUPPORTED=0xFFFF`。
- `minimum_version` / `maximum_version` 设为 `MINIMUM_SUPPORTED`/`MAXIMUM_SUPPORTED` 时下发 0（由 OpenSSL 使用默认上下界）；非法版本值由原生层拒绝（报错）。
- `set_ciphers(cipherlist)`：空串或无效套件抛 `SSLError`；同时尝试 TLS 1.2 的 `SSL_CTX_set_cipher_list` 与 TLS 1.3 的 `SSL_CTX_set_ciphersuites`，任一成功即成功。
- `HAS_TLSv1`/`HAS_TLSv1_1`/`HAS_TLSv1_2`/`HAS_TLSv1_3` 均为 `True`；`HAS_SSLv2`/`HAS_SSLv3` 为 `False`。

### 3.5 ALPN

```python
ctx = ssl.create_default_context(cafile=CA)
ctx.set_alpn_protocols(['h2', 'http/1.1'])

raw = socket.create_connection((host, port), timeout=5)
s = ctx.wrap_socket(raw, server_hostname=host)
print(s.selected_alpn_protocol())    # 协商结果（如 'h2'）或 None
```

- `set_alpn_protocols(protocols)`：接受 ASCII 协议名列表，每个长度 1–255 字节；脚本按 ALPN 线格式编码后调用 `SSL_CTX_set_alpn_protos`；空列表可接受（不广告协议）。
- 客户端广告协议后，由支持 ALPN 的服务端选择；`selected_alpn_protocol()` 返回协商结果字符串或 `None`。
- 服务端 ALPN 选择回调当前未实现：在服务端上下文调用 `set_alpn_protocols` 只保存列表，不会自动注册 `SSL_CTX_set_alpn_select_cb` 选择协议（见 §11）。

### 3.6 `wrap_socket` 与 `wrap_bio`

```python
s = ctx.wrap_socket(
    raw_sock,
    server_side=False,
    do_handshake_on_connect=True,
    suppress_ragged_eofs=True,
    server_hostname='example.com',
)
```

- 签名：`wrap_socket(sock, server_side=False, do_handshake_on_connect=True, suppress_ragged_eofs=True, server_hostname=None, session=None)`。
- 行为：
  1. 检查 `_ssl.available()`（缺 OpenSSL 抛 `SSLError`）；
  2. `server_side=True` 且传 `server_hostname` → `ValueError`；
  3. `check_hostname=True` 且未传 `server_hostname` → `ValueError('check_hostname requires server_hostname')`；
  4. 取原 socket 的 `gettimeout()`、`family`、`type`、`proto`，`fd = sock.detach()`；
  5. 原生 `ctx.wrap_socket(fd, server_side, server_hostname, check_hostname)` 创建 SSL 对象；
  6. 构造 `SSLSocket(family, type, proto, fileno=fd)`，恢复原超时，保存 `server_side`/`server_hostname`/`_context`/`suppress_ragged_eofs`；
  7. `do_handshake_on_connect=True` 时立即 `do_handshake()`；失败关闭 fd/SSLSocket 并抛异常。
- 原 `sock` 在 `detach()` 后已失效（`fileno()` 为 `-1`）；由返回的 `SSLSocket` 拥有底层 fd。
- `session` 参数被接受但当前不支持会话复用（忽略）。
- `wrap_bio(incoming, outgoing, ...)`、`MemoryBIO`、`SSLObject` 均抛 `NotImplementedError('wrap_bio/MemoryBIO is not supported')`（见 §11）。

### 3.7 其他上下文方法

| 方法 | 说明 |
|---|---|
| `check_private_key()` | 检查证书与私钥是否匹配，返回 `1`/`0` |
| `set_servername_callback(cb)` | 仅保存 `self.sni_callback = cb`；服务端 SNI 回调未实现（不调用） |
| `get_ca_certs(binary_form=False)` | 返回 `[]`（桩） |
| `cert_store_stats()` | 返回 `{'x509': 0, 'x509_ca': 0, 'crl': 0}`（桩） |

---

## 4. 客户端连接与证书校验

### 4.1 `create_default_context`

```python
ctx = ssl.create_default_context()                       # 系统信任库
ctx = ssl.create_default_context(cafile='/path/ca.pem')  # 指定 CA 文件
ctx = ssl.create_default_context(capath='/etc/ssl/certs')
ctx = ssl.create_default_context(cadata=ca_pem_or_der)
```

- `create_default_context(purpose=Purpose.SERVER_AUTH, *, cafile=None, capath=None, cadata=None)`：
  - `purpose=SERVER_AUTH`（默认）：`SSLContext(PROTOCOL_TLS_CLIENT)`，设置 `verify_mode=CERT_REQUIRED`、`check_hostname=True`；
  - `purpose=CLIENT_AUTH`：`SSLContext(PROTOCOL_TLS_SERVER)`，设置 `verify_mode=CERT_REQUIRED`（`check_hostname` 保持服务端默认 `False`）；
  - 其他 purpose 抛 `ValueError('invalid purpose')`；
  - 提供 `cafile`/`capath`/`cadata` 时调用 `load_verify_locations`，否则调用 `load_default_certs()`。

### 4.2 校验失败行为

```python
try:
    raw = socket.create_connection(('127.0.0.1', port), timeout=3)
    s = ctx.wrap_socket(raw, server_hostname='wrong.example')
    s.close()
except ssl.SSLCertVerificationError as e:
    print('certificate/hostname verify failed:', e)
except ssl.SSLError as e:
    print('tls error:', e)
```

- 证书链不受信任、证书过期、主机名不匹配等握手失败会抛 `SSLError` 或其子类：
  - 主机名校验失败且 `check_hostname=True` 时，`do_handshake()` 检测到原生 verify result 非零，抛 `SSLCertVerificationError(vr, 'certificate verify failed')`；
  - 其他 OpenSSL 握手错误抛 `SSLError`（如 `untrusted` 场景为 `SSLError`）；
  - 网络层错误可能为 `socket`/`OSError`/`TimeoutError`。
- 测试覆盖（`622_ssl_verify.pyl`）：
  - 合法 CA + 正确主机名 → 握手成功；
  - 非受信 CA → `SSLError`；
  - 正确 CA + 错误主机名 → `SSLError`。

### 4.3 自签/不校验场景

```python
# 仅用于测试/内网自签：完全不校验证书与主机名
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
ctx.check_hostname = False
ctx.verify_mode = ssl.CERT_NONE

# 或使用内部辅助（http.client 等在 unverified 场景使用）
ctx2 = ssl._create_unverified_context()
```

- `_create_unverified_context(protocol=PROTOCOL_TLS_CLIENT, *, cafile=None, capath=None, cadata=None)` 是内部辅助：创建上下文后关闭 `check_hostname` 并设 `CERT_NONE`；若提供 CA 仍会加载但默认不校验（除非再改 `verify_mode`）。
- 生产环境应使用 `create_default_context` 或显式 CA + `CERT_REQUIRED`；`CERT_NONE` 不验证对端身份，存在中间人风险。

### 4.4 `get_server_certificate`

```python
pem = ssl.get_server_certificate(('127.0.0.1', 4433), ca_certs='/path/ca.pem', timeout=5)
print(pem.startswith('-----BEGIN CERTIFICATE-----'))   # True
```

- `get_server_certificate(addr, ssl_version=None, ca_certs=None, timeout=None)`：
  - 创建不校验上下文；若提供 `ca_certs` 则加载并要求校验证书链（`CERT_REQUIRED`）；
  - `socket.create_connection(addr, timeout=timeout)` 建立 TCP，`wrap_socket(server_hostname=host)`，取 `getpeercert(True)` DER 并转 PEM 返回；
  - 连接/握手失败抛对应 `OSError`/`SSLError`；
  - `ssl_version` 参数当前未生效（使用默认 TLS 客户端上下文）。

---

## 5. 服务端 TLS

### 5.1 服务端上下文与证书

```python
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain('/path/to/server.pem', '/path/to/server.key')

# 可选：最低/最高版本、加密套件
ctx.minimum_version = ssl.TLSVersion.TLSv1_2
ctx.set_ciphers('ECDHE+AESGCM')

# 可选：要求客户端证书（双向 TLS）
ctx.load_verify_locations(cafile='/path/to/client-ca.pem')
ctx.verify_mode = ssl.CERT_REQUIRED
```

- 服务端默认不校验客户端证书（`CERT_NONE`）；设置 `CERT_REQUIRED` 后，客户端未提供可信证书时握手失败。
- `load_cert_chain` 加载的证书链应包含服务端证书（及必要中间证书）；私钥与证书必须匹配（`check_private_key()` 可预检）。

### 5.2 接受连接并握手

```python
srv = socket.create_server(('127.0.0.1', 0), backlog=16)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.load_cert_chain(CERT, KEY)
try:
    conn, addr = srv.accept()
    s = ctx.wrap_socket(conn, server_side=True)
    try:
        data = s.recv(4096)
        s.sendall(b'echo:' + data)
    finally:
        s.close()
finally:
    srv.close()
```

- `wrap_socket(conn, server_side=True)` 在 `do_handshake_on_connect=True`（默认）时立即完成 TLS 握手；客户端证书校验也在此阶段进行。
- 如需先设置超时/非阻塞再握手：`s = ctx.wrap_socket(conn, server_side=True, do_handshake_on_connect=False)`，设置 `s.settimeout(...)` 后调用 `s.do_handshake()`。
- 与 `socketserver.TCPServer` 结合时，可在子类 `server_bind`/`get_request` 中包装监听或连接 socket（参考 `tests/suite/pyl_558_https_srv.py` 的 HTTPS 服务器写法）；`socketserver` 本身不处理 TLS。

---

## 6. `SSLSocket` 读写与生命周期

### 6.1 方法一览

| 方法 | 说明 |
|---|---|
| `do_handshake()` | 执行/继续 TLS 握手；`do_handshake_on_connect=False` 时需手动调用；失败抛 `SSLError`/`SSLCertVerificationError` |
| `read(len=1024, buffer=None)` | 读取最多 `len` 字节；不传 `buffer` 返回 `bytes`；传可写 buffer（如 `bytearray`/`memoryview`）则写入并返回读入字节数；buffer 只读或非连续抛 `TypeError` |
| `write(data)` | 写入数据（`str` 按默认 UTF-8 编码；`bytes`/`bytearray`/bytes-like 转 `bytes`）；返回实际写入字节数 |
| `recv(bufsize, flags=0)` | 等价 `read(bufsize)`；返回 `bytes`（对端正常关闭返回 `b''`） |
| `recv_into(buffer, nbytes=0, flags=0)` | 读入可写 buffer；返回读入字节数；`nbytes<0` 或超过 buffer 抛 `ValueError` |
| `send(data, flags=0)` | 等价 `write(data)`；返回写入字节数 |
| `sendall(data)` | 循环 `write` 直到全部发送，返回 `None`；对端关闭导致写入 0 字节抛 `SSLEOFError` |
| `unwrap()` | 发送/执行 TLS shutdown，清除 `_sslobj`，返回 `self`；底层 socket 保持打开，需再 `close()` |
| `getpeercert(binary_form=False)` | 握手完成前抛 `ValueError('handshake not done yet')`；`True` 返回 DER `bytes`（无对端证书返回 `None`）；`False` 返回精简字典 |
| `version()` | 协商的 TLS 版本字符串（如 `'TLSv1.3'`）；未握手/无 SSL 对象返回 `None` |
| `cipher()` | 协商套件 `(name, version, bits)` 元组；无则 `None` |
| `selected_alpn_protocol()` | 协商的 ALPN 协议字符串或 `None` |
| `selected_npn_protocol()` | 恒返回 `None`（NPN 不支持） |
| `compression()` | 恒返回 `None` |
| `pending()` | 已解密但尚未读取的字节数；无 SSL 对象返回 `0` |
| `get_channel_binding(cb_type='tls-unique')` | 恒返回 `None`（桩） |
| `session_reused()` | 恒返回 `False`（不支持会话复用） |
| `close()` | 关闭连接；若仍有 `makefile()` 文件对象未关闭，SSL 对象延迟到最后一个文件对象关闭后释放 |
| 继承自 `socket.socket` | `settimeout`/`setblocking`/`gettimeout`/`makefile`/`fileno`/`shutdown`/上下文管理器等 |

### 6.2 超时、非阻塞与错误

```python
s.settimeout(0)             # 非阻塞
try:
    data = s.recv(1024)
except ssl.SSLWantReadError:
    print('need more data / retry later')
except ssl.SSLWantWriteError:
    print('write buffer busy / retry later')

s.settimeout(2.0)           # 2 秒超时
try:
    data = s.recv(1024)
except TimeoutError:
    print('timed out')
```

- `SSLSocket` 内部对 `SSL_ERROR_WANT_READ` / `SSL_ERROR_WANT_WRITE` 的处理：
  - `timeout == 0`（非阻塞）：直接抛 `SSLWantReadError` / `SSLWantWriteError`，由调用方等待可读/可写后重试；
  - `timeout > 0`：调用底层 socket 的 `_wait`（`select` 等待 fd）后重试；总超时到期抛 `TimeoutError('timed out')`；
  - `timeout is None`（阻塞）：持续重试直到完成。
- 关闭/EOF 语义：
  - `SSL_ERROR_ZERO_RETURN`：读返回 `b''`；写抛 `SSLZeroReturnError`；
  - `SSL_ERROR_EOF`（对端未发 close_notify 直接断开）：读在 `suppress_ragged_eofs=True`（默认）时返回 `b''`，否则抛 `SSLEOFError`；写/握手抛 `SSLEOFError`；
  - `SSL_ERROR_SYSCALL`：抛 `SSLSyscallError`；
  - 其他 SSL 错误：抛 `SSLError`（带状态码与 OpenSSL 消息）。
- `do_handshake()` 中若 `_context.check_hostname` 为真且原生 verify result 非零，抛 `SSLCertVerificationError`；其他握手失败抛 `SSLError`。
- `recv`/`read` 的 `flags` 参数被接受但当前不透传（效果等同 0）；`send` 同理。

### 6.3 `makefile()` 与 `close()` 引用计数

```python
s = ctx.wrap_socket(raw, server_hostname=host)
f = s.makefile('rb')
line = f.readline()
f.close()
s.close()
```

- `SSLSocket` 继承 `socket.socket.makefile()`：返回 `BufferedReader`/`BufferedWriter`/`TextIOWrapper` 包装，底层 `SocketIO` 调用 `SSLSocket.recv`/`sendall`（即 TLS 读写）。
- `makefile()` 增加 `_io_refs`；`s.close()` 在文件对象未关闭时只标记关闭，`_sslobj` 与底层 fd 延迟到最后一个 `SocketIO` 关闭后释放（与 CPython `_io_refs` 同型，便于 `http.client` 提前 close 连接后仍读取响应）。
- 文本模式按 `encoding`（默认 UTF-8）编解码；二进制模式返回 `bytes`。

### 6.4 证书读取

```python
der = s.getpeercert(True)          # DER bytes
info = s.getpeercert()             # dict
print(info.keys())                 # subject / issuer / version / notBefore / notAfter
print(info['subject'])             # 单行字符串，如 '/CN=...'
print(info['notAfter'])            # 如 'Dec 31 23:59:59 2030 GMT'
```

- `getpeercert(False)` 返回精简字典，字段为：`subject`、`issuer`（`X509_NAME_oneline` 单行字符串）、`version`（整数）、`notBefore`、`notAfter`（ASN.1 时间字符串）。**不包含** `subjectAltName`、`serialNumber` 等完整字段（见 §11）。
- `getpeercert(True)` 返回 DER 编码证书字节；无对端证书时返回 `None`。
- 握手完成前（`_sslobj is None`）调用 `getpeercert` 抛 `ValueError('handshake not done yet')`。
- `getpeercert()` 需要先完成握手（`wrap_socket` 默认立即握手，或手动 `do_handshake()`）。

---

## 7. 证书与工具函数

### 7.1 PEM / DER 转换

```python
der = s.getpeercert(True)
pem = ssl.DER_cert_to_PEM_cert(der)
print(pem.startswith('-----BEGIN CERTIFICATE-----'))   # True
print(ssl.PEM_cert_to_DER_cert(pem) == der)            # True
```

- `DER_cert_to_PEM_cert(der_cert_bytes)`：返回带 `-----BEGIN CERTIFICATE-----` / `-----END CERTIFICATE-----` 的 PEM 字符串（每行 base64）。
- `PEM_cert_to_DER_cert(pem_cert_string)`：去掉首尾 `-----` 行后 base64 解码，返回 DER `bytes`。
- `cert_time_to_seconds(cert_time)`：解析 `%b %d %H:%M:%S %Y GMT` 格式证书时间（如 `'Jan  2 03:04:05 2030 GMT'`）为 Unix 秒数（UTC）。

### 7.2 随机数与版本信息

```python
print(ssl.RAND_bytes(16))          # 16 字节随机 bytes
print(ssl.RAND_status())           # 1（OpenSSL 可用）
ssl.RAND_add(b'entropy', 1.0)      # 兼容桩，无操作

print(ssl.OPENSSL_VERSION)         # 'OpenSSL 3.x'（兼容标识）
print(ssl.HAS_TLSv1_3, ssl.HAS_ALPN, ssl.HAS_SNI)   # True True True
```

- `RAND_bytes(n)`：`0 <= n <= 1024*1024`（1 MiB）；返回 `bytes`；OpenSSL 不可用或调用失败抛 `SSLError`/原生错误。
- `RAND_status()`：OpenSSL 可用返回 `1`，否则 `0`；`RAND_add(string, entropy)` 兼容空操作。
- `OPENSSL_VERSION` / `OPENSSL_VERSION_INFO` / `OPENSSL_VERSION_NUMBER` 是兼容常量（当前为 `'OpenSSL 3.x'`、`(3, 0, 0, 0, 0)`、`0x30000000`），不反映运行库精确小版本。
- `HAS_SNI=True`、`HAS_ALPN=True`、`HAS_ECDH=True`；`HAS_NPN=False`、`HAS_SSLv2=False`、`HAS_SSLv3=False`、`HAS_TLSv1/1_1/1_2/1_3=True`、`HAS_PSK=False`、`HAS_PSK_TLS13=False`、`HAS_PHA=False`。
- `Options` 常量全部为 `0x0`（未实现细粒度 OpenSSL 选项）；`VerifyFlags` 仅保留常量定义；`VerifyMode` 与 `CERT_*` 同值；`get_sigalgs()` 返回 `[]`。

### 7.3 模块级 `wrap_socket`（legacy）

```python
s = ssl.wrap_socket(
    raw,
    keyfile=None,
    certfile=None,
    server_side=False,
    cert_reqs=ssl.CERT_REQUIRED,
    ssl_version=ssl.PROTOCOL_TLS,
    ca_certs='/path/ca.pem',
    do_handshake_on_connect=True,
    suppress_ragged_eofs=True,
    ciphers=None,
)
```

- 签名：`wrap_socket(sock, keyfile=None, certfile=None, server_side=False, cert_reqs=CERT_NONE, ssl_version=PROTOCOL_TLS, ca_certs=None, do_handshake_on_connect=True, suppress_ragged_eofs=True, ciphers=None)`。
- 内部创建 `SSLContext(ssl_version or PROTOCOL_TLS)`，按需 `set_ciphers`、`load_cert_chain(certfile, keyfile)`、`load_verify_locations(ca_certs)`、设置 `verify_mode=cert_reqs`，再调用 `ctx.wrap_socket(...)`。
- **不支持 `server_hostname`/SNI**（legacy API）；需要主机名校验或 SNI 时请使用 `SSLContext` + `wrap_socket(..., server_hostname=...)`。
- 新代码推荐 `create_default_context` + `SSLContext.wrap_socket`。

---

## 8. 异常处理

```text
OSError
└── ssl.SSLError
    ├── ssl.SSLZeroReturnError
    ├── ssl.SSLWantReadError
    ├── ssl.SSLWantWriteError
    ├── ssl.SSLSyscallError
    ├── ssl.SSLEOFError
    └── ssl.SSLCertVerificationError

ValueError
└── ssl.CertificateError
```

- `SSLError(OSError)`：TLS 握手/读写/证书加载/上下文配置等错误基类；脚本层通常以 `(code, message)` 构造（`code` 为 SSL 错误状态码或 OpenSSL 错误码，不保证是系统 errno）。
- `SSLWantReadError` / `SSLWantWriteError`：非阻塞模式下需要等待读/写就绪（`timeout=0` 时抛出）。
- `SSLZeroReturnError`：TLS 层收到关闭通知（`SSL_ERROR_ZERO_RETURN`）。
- `SSLEOFError`：协议层 EOF（对端未发 close_notify 断开，且 `suppress_ragged_eofs=False` 或写方向）。
- `SSLSyscallError`：底层系统调用错误（`SSL_ERROR_SYSCALL`）。
- `SSLCertVerificationError`：`check_hostname` 校验失败时由 `do_handshake()` 抛出；证书链不受信任等 OpenSSL 握手错误可能表现为 `SSLError`。
- `CertificateError(ValueError)`：兼容类；当前实现未在主路径抛出（主机名校验错误走 `SSLError`/`SSLCertVerificationError`）。
- 底层 `_ssl` 参数错误（如主机名过长、直接调用 `_ssl` 时非法参数）可能以 `RuntimeError` 透出；正常使用 `ssl` 高层 API 时，捕获 `ssl.SSLError`（及 `OSError`/`TimeoutError`）即可覆盖大多数 TLS 失败场景。

```python
try:
    s = ctx.wrap_socket(raw, server_hostname=host)
except ssl.SSLError as e:
    print('TLS failed:', e)
finally:
    # 若 wrap_socket 失败，raw 已被 detach/关闭，无需再使用
    pass
```

---

## 9. 与上层库集成

### 9.1 `http.client.HTTPSConnection`

```python
import http.client
import ssl

ctx = ssl.create_default_context(cafile=CA)
conn = http.client.HTTPSConnection('127.0.0.1', port, context=ctx, timeout=3)
conn.request('GET', '/abc')
resp = conn.getresponse()
print(resp.status, resp.read())
conn.close()
```

- `HTTPSConnection(..., context=ctx)` 使用传入的 `SSLContext` 包装底层 socket；未传 `context` 时使用默认上下文（`ssl._create_default_https_context()`）。
- `558_https.pyl` 已验证 GET/POST 与 `urllib.request.urlopen(..., context=ctx)` 环回端到端。

### 9.2 `urllib.request`

```python
import urllib.request
import ssl

ctx = ssl.create_default_context(cafile=CA)
with urllib.request.urlopen('https://127.0.0.1:%d/' % port, context=ctx, timeout=3) as r:
    print(r.status, r.read())
```

- `urlopen(..., context=ctx)` 使用传入上下文；`cafile`/`capath`/`cadefault` 等参数按上层实现处理；证书校验失败抛 `urllib.error.URLError`（包装 `ssl.SSLError`）。

### 9.3 `http.server` / `socketserver`

- `http.server.HTTPServer`/`ThreadingHTTPServer` 本身不自动启用 TLS；可在子类中把 `server.socket` 用服务端 `SSLContext.wrap_socket(..., server_side=True)` 包装（参考 `tests/suite/pyl_558_https_srv.py`）。
- `socketserver` 的 `ThreadingMixIn` 在本仓退化为串行执行（详见 `docs/socket网络基础库使用说明及示例.md`）；TLS 服务端并发需结合多 VM 或 `asyncio`。

---

## 10. 运行库、构建与验证

### 10.1 运行库与构建

- 原生插件：`build/Lib/_ssl.pil`（C++ 编译，ABI v12；源码 `src/ext/ssl/ssl_core.cpp`）；脚本前端：`stdlib/ssl.pyl`。
- 运行期动态加载 **OpenSSL 3.x**：
  - Windows：仅支持 3.x（不含 1.1.1/x86）；优先 `_ssl.pil` 同目录 `libssl-3-*.dll`/`libcrypto-3-*.dll`；由构建脚本从 `tools/openssl-win-3.5` 复制到 `build/Lib/`（该目录不入库）。
  - POSIX：通过系统动态库搜索加载 OpenSSL 3.x。
- 缺库行为：`import ssl` 成功；`_ssl.available() == 0`、`_ssl.error()` 返回加载错误；TLS 操作失败（`wrap_socket`/`RAND_bytes` 抛 `SSLError`，部分底层入口可能透出 `_ssl` 错误）。`embed` 单文件构建不包含 `_ssl.pil`，`import ssl` 不可用。
- 修改 `src/ext/ssl/` 或 ABI 头后重建插件：

```bash
PIL=_ssl ./build.sh release
```

- ABI 升级时旧 `.pil` 会在加载期被拒绝；ABI v12 起必须用 `PIL=all` 重建全部 `.pil` 与插件。

### 10.2 验证状态与命令

离线 TLS 环回用例（证书在 `tests/data/ssl/`，不访问外部网络）已入库：

```text
557_ssl.pyl          TLS 环回 echo：create_default_context + wrap_socket、
                     version/cipher/ALPN、getpeercert DER/PEM 转换、证书字段
622_ssl_verify.pyl   verify_mode/check_hostname 下发 OpenSSL：合法 CA 成功、
                     非受信 CA/错误主机名失败
694_ssl_audit08.pyl  原生层边界：超长主机名拒绝、缺主机名拒绝、空 ALPN 接受
558_https.pyl        http.client.HTTPSConnection + urllib HTTPS 环回端到端
```

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\557_ssl.pyl
build\pylua.exe tests\suite\622_ssl_verify.pyl
build\pylua.exe tests\suite\694_ssl_audit08.pyl
build\pylua.exe tests\suite\558_https.pyl
```

- 本机 2026-12-28 已运行上述用例，均通过。
- 真实公网 HTTPS/证书链（公共 CA、OCSP/CRL、TLS 1.3 全套特性）与跨主机网络未在离线用例范围内。

---

## 11. 限制与已知偏差

1. **不支持 MemoryBIO / `wrap_bio` / `SSLObject`**：`SSLContext.wrap_bio`、`MemoryBIO()`、`SSLObject()` 均抛 `NotImplementedError`；不支持内存 BIO 驱动（如异步 TLS 桥接需由上层另行实现或使用其他方案）。
2. **无会话复用**：`session_reused()` 恒返回 `False`，`wrap_socket(..., session=...)` 忽略会话；不支持会话票据/恢复配置。
3. **无 NPN / PHA / PSK**：`HAS_NPN=False`、`HAS_PHA=False`、`HAS_PSK=False`、`HAS_PSK_TLS13=False`；`selected_npn_protocol()` 返回 `None`；`post_handshake_auth` 属性仅保留。
4. **无服务端 SNI 回调**：`set_servername_callback(cb)` 仅保存 `sni_callback`，不会注册到 OpenSSL，服务端不会按 SNI 切换证书/配置；客户端 SNI 发送正常（`HAS_SNI=True`）。
5. **服务端 ALPN 选择回调未实现**：`set_alpn_protocols` 只调用 `SSL_CTX_set_alpn_protos`（客户端广告协议）；服务端不会自动注册选择回调来协商协议；客户端可通过 `selected_alpn_protocol()` 读取服务端选择结果。
6. **`getpeercert()` 精简字典**：只返回 `subject`、`issuer`（单行字符串）、`version`、`notBefore`、`notAfter`；不含 `subjectAltName`、`serialNumber`、完整 RDN 结构等；需要完整字段请用 `getpeercert(True)` 取 DER 自行解析（本仓无 `cryptography` 依赖）。
7. **`options` / `verify_flags` 未生效**：`Options` 常量全为 0；`options` 属性仅存储；`VerifyFlags` 仅保留常量，不下发 OpenSSL；`hostname_checks_common_name`、`post_handshake_auth` 等兼容属性仅保留。
8. **加密私钥口令不支持**：`load_cert_chain(..., password=...)` 接受参数但当前不用于解密私钥；加密私钥需先用外部工具解密为明文 PEM。
9. **证书/上下文桩方法**：`get_ca_certs()` 返回 `[]`；`cert_store_stats()` 返回全 0；`get_channel_binding()` 返回 `None`；`compression()` 返回 `None`；`get_sigalgs()` 返回 `[]`；`RAND_add()` 为空操作；`RAND_status()` 仅反映 OpenSSL 是否可用。
10. **`get_server_certificate` 的 `ssl_version` 未生效**：使用默认 TLS 客户端上下文（`_create_unverified_context()`）；`ca_certs` 提供时要求校验证书链。
11. **主机名限制**：`server_hostname` 最长 255 字节（原生缓冲区限制），超长会报错；非 ASCII 主机名不支持（`idna` 按 ASCII 恒等，无 IDNA 编码）；IP 字面量不发 SNI，改用 IP 校验证书。
12. **缺 OpenSSL 行为**：`import ssl` 成功但 TLS 操作失败；`_ssl.available()==0`、`_ssl.error()` 给出加载原因；Windows 仅支持 OpenSSL 3.x（不含 1.1.1/x86）。
13. **同步阻塞**：`ssl` 的握手与读写是同步阻塞操作（可配超时/非阻塞）；异步 TLS 网络请使用 `asyncio` 上层支持或自行组合；本模块不提供异步 API。
14. **`embed` 不含 `_ssl.pil`**：单文件嵌入构建中 `import ssl` 不可用；需要 TLS 时保留外置 `_ssl.pil` 与 OpenSSL 运行库。
15. **版本常量是兼容标识**：`OPENSSL_VERSION='OpenSSL 3.x'`、`OPENSSL_VERSION_INFO=(3,0,0,0,0)`、`OPENSSL_VERSION_NUMBER=0x30000000` 不反映运行库精确小版本。

---

## 12. 参考与相关文档

- [已知问题.md](../已知问题.md)（`ssl` 条目：动态 OpenSSL、缺失功能、证书字典与限制）
- [socket网络基础库使用说明及示例.md](socket网络基础库使用说明及示例.md)（`socket`、`select`、`socketserver` 基础）
- [标准库说明.md](../标准库说明.md)（`ssl` 与 `http.client`/`http.server`/`urllib` 的关系）
- [asyncio使用说明与示例.md](asyncio使用说明与示例.md)（异步网络与事件循环）
- [使用说明.md](../使用说明.md)（模块总览与 `_ssl` 外置插件说明）
- 源码：`stdlib/ssl.pyl`、`src/ext/ssl/ssl_core.cpp`
- 用例：`tests/suite/557_ssl.pyl`、`622_ssl_verify.pyl`、`694_ssl_audit08.pyl`、`558_https.pyl`、`tests/suite/pyl_557_ssl_srv.py`、`pyl_558_https_srv.py`；测试证书：`tests/data/ssl/`

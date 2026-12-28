# http 模块使用说明及示例

> 模块名：`http`（纯脚本标准库包 `stdlib/http/`，含 `http.client` / `http.server` / `http.cookies` / `http.cookiejar`）
> 网络底座：`_socket.pil`（经 `socket` 脚本前端）+ `_ssl.pil`（经 `ssl` 脚本前端，仅 HTTPS 路径需要）
> 接口基线：CPython 3.15.2 `http` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/554_http_client.pyl`、`555_http_server.pyl`、`558_https.pyl`、`698_stdlib_p0_fixes.pyl`、`754_audit_p0_mariadb_http.pyl`
> 相关：[socket 网络基础库使用说明及示例](../socket网络基础库使用说明及示例.md)、[ssl 协议库使用说明及示例](../ssl协议库使用说明及示例.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码
  ├─ http.client     HTTP/1.1 客户端：HTTPConnection / HTTPSConnection / HTTPResponse / HTTPMessage
  ├─ http.server     HTTP 服务端：HTTPServer / ThreadingHTTPServer / HTTPSServer /
  │                   BaseHTTPRequestHandler / SimpleHTTPRequestHandler
  ├─ http.cookies    Cookie 字符串与 Morsel 编解码：SimpleCookie / BaseCookie / Morsel
  └─ http.cookiejar  Cookie 策略与 Jar：CookieJar / DefaultCookiePolicy / LWPCookieJar / MozillaCookieJar
        ▼
stdlib/http/*.pyl（纯脚本实现，按 CPython 3.15.2 接口移植/裁剪）
  │  无 C 层 HTTP 协议栈、无 HTTP/2、无异步客户端
  ▼
stdlib/socket.pyl + build/Lib/_socket.pil（TCP 套接字、超时、makefile）
stdlib/ssl.pyl    + build/Lib/_ssl.pil（动态加载 OpenSSL 3.x，仅 HTTPS 使用）
```

- **纯脚本 HTTP 层**：`http` 包没有对应的 C++ 原生模块；请求行/头部/响应体解析、chunked 解码、服务端请求分发、Cookie 解析都在 `.pyl` 中完成。`_socket.pil` 与 `_ssl.pil` 只提供套接字和 TLS 传输底座。
- **HTTP/1.1 客户端**：`http.client` 默认以 HTTP/1.1 发送请求，支持 `Content-Length`、`Transfer-Encoding: chunked`、`HEAD`/`204`/`304` 无响应体、`100 Continue` 跳过、CONNECT 代理隧道和 TLS；只支持 HTTP/1.x，不实现 HTTP/2。
- **服务端模型**：`http.server` 在 `socketserver.TCPServer` 上提供 `HTTPServer`；`BaseHTTPRequestHandler` 只负责解析请求并按 `do_<METHOD>` 分发，不实现具体业务；`SimpleHTTPRequestHandler` 提供静态文件 GET/HEAD。`ThreadingHTTPServer` 继承 `ThreadingMixIn`，但本仓 `socketserver.ThreadingMixIn` 退化为串行执行，见 §5。
- **HTTPS 服务端扩展**：`HTTPSServer` / `ThreadingHTTPSServer` 是本仓在 CPython 接口之外提供的类；构造时用 `certfile`/`keyfile`/`password` 建立 `SSLContext(PROTOCOL_TLS_SERVER)`，在 `get_request()` 中对已接受的连接执行服务端握手。
- **Cookie 两层分工**：
  - `http.cookies` 负责**单个 Cookie 头/字符串**的解析与生成（`Morsel` + `SimpleCookie`），适合读写 `Set-Cookie` / `Cookie` 头；
  - `http.cookiejar` 负责**跨请求保存与按域名/路径/安全策略回送 Cookie**，与 `urllib.request.HTTPCookieProcessor` 配合使用。
- **状态与线程**：连接、响应、Handler、CookieJar 都是当前 VM 内的普通 GC 对象，不可跨 VM 线程共享；`http.cookiejar` 的锁为 `_DummyLock` 空实现，不提供跨线程互斥；套接字为阻塞 I/O，需要并发服务时用 `threads` 或多进程。
- **部署形态**：`http` 是普通脚本包，位于 `build/Lib/http/`；`_socket.pil`/`_ssl.pil` 是外置插件。`http` 不在 `tools/embed_stdlib.py` 的 `PACKAGES` 名单中，embed 单文件构建也不含 `_socket.pil`/`_ssl.pil`，因此 embed 部署不能直接依赖 `http` 联网（见 §4）。

### 1.2 能力边界

- **已支持**：`http.client` 常用请求/响应、HTTP/1.1 持久连接状态机、chunked、HTTPS、CONNECT 隧道；`http.server` 自定义 `BaseHTTPRequestHandler`、`SimpleHTTPRequestHandler` 静态文件服务、HTTP/1.1 持久连接（需设置 `protocol_version`）、TLS 服务端扩展；`http.cookies` 与 `http.cookiejar` 常用接口；`urllib.request` 的 `HTTPCookieProcessor` / HTTPS 集成。
- **未支持/不提供**：HTTP/2、HTTP/3、WebSocket、异步 HTTP 客户端、`http.server` 的真实多线程并发（`ThreadingMixIn` 串行）、`ForkingMixIn`、CPython 的彩色终端日志（本仓 `_colorize` 是空主题 shim）、生产级 Web 服务器特性（认证、压缩、Range、虚拟主机、反向代理等）。
- **引擎层差异**：本仓 `bytes` 不支持 `%` 格式化，`http.client` 内部已改为字节拼接；用户代码不要依赖 `b'%s' % ...`。`_io_refs` 等套接字生命周期细节按 `socket` 脚本层实现，见 [已知问题](../已知问题.md)。

---

## 2. 接口

### 2.1 包顶层：`http.HTTPStatus` / `http.HTTPMethod`

`import http` 只保证导出 `HTTPStatus` 与 `HTTPMethod`；使用子模块需显式 `import http.client` / `import http.server` / `import http.cookies` / `import http.cookiejar`。

| 名称 | 说明 |
|---|---|
| `HTTPStatus(IntEnum)` | HTTP 状态码枚举（100–511 常用子集）；成员如 `OK=200`、`CREATED=201`、`NO_CONTENT=204`、`MOVED_PERMANENTLY=301`、`NOT_MODIFIED=304`、`BAD_REQUEST=400`、`NOT_FOUND=404`、`INTERNAL_SERVER_ERROR=500` 等 |
| `.phrase` | 原因短语，如 `HTTPStatus.OK.phrase == 'OK'` |
| `.description` | 该状态码的说明文本 |
| `.is_informational` / `.is_success` / `.is_redirection` / `.is_client_error` / `.is_server_error` | 按百位区间判断类别 |
| `HTTPMethod(StrEnum)` | `CONNECT` / `DELETE` / `GET` / `HEAD` / `OPTIONS` / `PATCH` / `POST` / `PUT` / `TRACE` |
| `HTTPMethod.description` | 方法说明；`str(HTTPMethod.GET) == 'GET'` |

- `http.client` 将 `HTTPStatus` 成员复制到模块全局（如 `http.client.OK`），并提供 `responses = {状态码: 原因短语}`；`http.server.BaseHTTPRequestHandler.responses` 则是 `{状态码: (原因短语, 说明)}`。
- `HTTPStatus` 是 `IntEnum`，在需要整数的地方可直接比较/转换；`HTTPMethod` 是 `StrEnum`，可直接作为方法名字符串使用。

### 2.2 `http.client`

#### `HTTPMessage` 与 `parse_headers`

| 接口 | 说明 |
|---|---|
| `HTTPMessage` | 继承 `email.message.Message`，用于承载响应头；额外提供 `getallmatchingheaders(name)` |
| `parse_headers(fp, _class=HTTPMessage, *, _max_headers=None)` | 从二进制文件对象读取并解析 RFC 5322 响应头；默认最多 100 个头（`_MAXHEADERS`），单行最长 65536 字节（`_MAXLINE`） |

#### `HTTPResponse`

```python
HTTPResponse(sock, debuglevel=0, method=None, url=None)
```

- `sock` 需要提供 `makefile('rb')`（真实套接字或测试替身均可）；`begin(*, _max_headers=None)` 读取状态行与响应头。`HTTPResponse` 本身不强制连接状态机，状态机由 `HTTPConnection` 执行。
- 解析后的属性：`status` / `code`（整数）、`reason`（原因短语）、`version`（`11` 或 `10`）、`headers` / `msg`（`HTTPMessage`）、`chunked`、`length`、`will_close`、`chunk_left`。
- 正文读取：`read(amt=None)`、`readinto(b)`、`read1(n=-1)`、`peek(n=-1)`、`readline(limit=-1)`；支持迭代；`close()`、`isclosed()`、`fileno()`。
- 响应头与兼容接口：`getheader(name, default=None)`（多个同名头用 `, ` 连接）、`getheaders()`（`(name, value)` 列表）、`info()`（返回 `headers`）、`getcode()`（返回 `status`）。
- 协议行为：识别 `Content-Length`、`Transfer-Encoding: chunked`、HTTP/1.0 连接关闭、`HEAD`/`1xx`/`204`/`304` 无正文；跳过 `100 Continue` 等临时响应（最多 100 个）；拒绝冲突的 `Content-Length`、非末尾/重复的 `chunked`、负块长、过长行/过多头/过多 trailer。
- 偏差：当前实现接受构造参数 `url` 但未保存为 `self.url`，直接调用 `HTTPResponse.geturl()` 会抛 `AttributeError: 'HTTPResponse' object has no attribute 'url'`；需要状态码请用 `status`/`getcode()`。

#### `HTTPConnection`

```python
HTTPConnection(host, port=None, timeout=socket._GLOBAL_DEFAULT_TIMEOUT,
               source_address=None, blocksize=8192, *, max_response_headers=None)
```

| 方法 | 说明 |
|---|---|
| `connect()` | 建立 TCP 连接；若已 `set_tunnel()` 则发送 `CONNECT` 并检查 200；`__init__` 不会立即连接 |
| `close()` | 关闭底层套接字并释放当前响应 |
| `send(data)` | 发送 `str`/`bytes`/类字节对象、可迭代对象或带 `read()` 的文件对象；未连接且 `auto_open` 为真时自动 `connect()` |
| `putrequest(method, url, skip_host=False, skip_accept_encoding=False)` | 发送请求行与 HTTP/1.1 默认头（`Host`、`Accept-Encoding: identity`）；进入 Request-started 状态 |
| `putheader(header, *values)` | 追加请求头；校验头名/头值，防止 CRLF 注入；必须在 `putrequest()` 之后、`endheaders()` 之前调用 |
| `endheaders(message_body=None, *, encode_chunked=False)` | 发送头部与可选正文，进入 Request-sent 状态 |
| `request(method, url, body=None, headers={}, *, encode_chunked=False)` | 组合调用 `putrequest`/`putheader`/`endheaders`；`str` 正文按 latin-1 编码；`bytes`/buffer/文件/可迭代对象均可；未知长度正文自动 chunked（HTTP/1.1） |
| `getresponse()` | 读取响应头并返回 `HTTPResponse`；未发送请求或上一响应未处理完时抛 `ResponseNotReady` |
| `set_tunnel(host, port=None, headers=None)` | 设置 HTTP CONNECT 代理隧道（必须在连接建立前调用）；自动补 `Host` 头 |
| `get_proxy_response_headers()` | 返回 CONNECT 响应头解析结果（`HTTPMessage`）；未发送 CONNECT 时返回 `None` |
| `set_debuglevel(level)` | 设置调试输出级别 |

- 默认 `HTTP_PORT = 80`；HTTP/1.1 请求会自动添加 `Host` 与 `Accept-Encoding: identity`；`POST`/`PUT`/`PATCH` 且正文为 `None` 时自动写 `Content-Length: 0`。
- **状态机**：`putrequest()` 后处于 Request-started，`endheaders()` 后处于 Request-sent；调用 `getresponse()` 后响应头才可读。持久连接下，上一响应未读完/关闭时不能获取下一响应（`getresponse()` 抛 `ResponseNotReady`），实际使用应先读完或关闭上一响应；HTTP/1.0/`Connection: close` 响应会关闭连接，下一次请求自动重连。
- 请求/路径/主机名中的控制字符会被拒绝（`ValueError`/`InvalidURL`）；头行、头数量、块大小等都有上限保护。

#### `HTTPSConnection`

```python
HTTPSConnection(host, port=None, *, timeout=socket._GLOBAL_DEFAULT_TIMEOUT,
                source_address=None, context=None, blocksize=8192,
                max_response_headers=None)
```

- 仅当 `ssl` 模块可导入时定义（否则 `http.client` 没有 `HTTPSConnection` 属性）；默认端口 `443`。
- `context` 省略时调用 `ssl._create_default_https_context()`，为 HTTP/1.1 设置 ALPN `['http/1.1']`，并在上下文支持时打开 `post_handshake_auth`。
- `connect()` 先建立 TCP 连接，再用 `context.wrap_socket(..., server_hostname=隧道目标或 host)` 包装；`set_tunnel()` 的代理场景使用隧道目标作为 SNI。
- 自签名/私有 CA 测试时，用 `ssl.create_default_context(cafile=ca_path)` 构造 `context` 传入，不要关闭证书校验。

#### 异常层级

```text
Exception
└── HTTPException（别名 http.client.error）
    ├── NotConnected
    ├── InvalidURL
    ├── UnknownProtocol
    ├── UnknownTransferEncoding
    ├── UnimplementedFileMode
    ├── IncompleteRead（partial / expected）
    ├── ImproperConnectionState
    │   ├── CannotSendRequest
    │   ├── CannotSendHeader
    │   └── ResponseNotReady
    ├── BadStatusLine
    │   └── RemoteDisconnected（同时继承 ConnectionResetError）
    └── LineTooLong
```

### 2.3 `http.server`

#### 服务端类

| 类 | 说明 |
|---|---|
| `HTTPServer(server_address, RequestHandlerClass, bind_and_activate=True)` | 基于 `socketserver.TCPServer`；`allow_reuse_address=True`；`server_bind()` 设置 `server_name`（`socket.getfqdn(host)`）与 `server_port`；支持 `serve_forever()`、`handle_request()`、`server_close()` 与 `with` 上下文 |
| `ThreadingHTTPServer` | `socketserver.ThreadingMixIn + HTTPServer`，`daemon_threads=True`；本仓 `ThreadingMixIn` 实际串行执行 |
| `HTTPSServer` | **本仓扩展**：`HTTPServer` 的 TLS 版本；构造参数 `(server_address, RequestHandlerClass, bind_and_activate=True, *, certfile, keyfile=None, password=None, alpn_protocols=None)`；需要 `ssl` 模块，缺失时抛 `RuntimeError("SSL module is missing; HTTPS support is unavailable")` |
| `ThreadingHTTPSServer` | `ThreadingMixIn + HTTPSServer`，同样串行 |

- `HTTPSServer.server_activate()` 创建 `SSLContext(PROTOCOL_TLS_SERVER)` 并调用 `load_cert_chain(certfile, keyfile, password)`、`set_alpn_protocols(alpn_protocols)`；默认 `alpn_protocols=['http/1.1']`。`get_request()` 在 `accept()` 后对连接执行 `wrap_socket(..., server_side=True)`。
- `HTTPSServer` 的 `certfile` 是必填关键字参数；`keyfile` 可省略（证书文件内含私钥时），`password` 传给 `load_cert_chain`。
- `http.server._make_server(...)` 在传入 `tls_cert` 时会把普通 `HTTPServer`/`ThreadingHTTPServer` 自动切换到 `HTTPSServer`/`ThreadingHTTPSServer`；`http.server.test(...)` 与 `_main()` 的 `--tls-*` 选项走这条路径。

#### `BaseHTTPRequestHandler`

- 继承 `socketserver.StreamRequestHandler`；请求行解析后设置 `command`、`path`、`request_version`、`headers`（`MessageClass`，默认 `HTTPMessage`）、`rfile`、`wfile`、`client_address`、`close_connection`。
- 按 `do_<COMMAND>` 分发（方法名大小写敏感）；没有对应方法时返回 `501 Not Implemented`。只实现 `do_GET`/`do_POST` 等实际方法，`BaseHTTPRequestHandler` 本身不提供业务响应。
- 默认类属性：`protocol_version = "HTTP/1.0"`、`server_version = "BaseHTTP"`、`sys_version = "Python/<版本>"`、`error_message_format`（HTML 错误模板）、`error_content_type = "text/html;charset=utf-8"`、`responses`。
- 常用方法：`parse_request()`、`handle_one_request()`、`handle()`、`handle_expect_100()`、`send_response(code, message=None)`、`send_response_only(code, message=None)`、`send_header(keyword, value, *, _is_extra=False)`、`end_headers()`、`flush_headers()`、`send_error(code, message=None, explain=None)`、`log_request()`、`log_error()`、`log_message()`、`version_string()`、`date_time_string()`、`log_date_time_string()`、`address_string()`。
- 协议细节：`protocol_version='HTTP/1.1'` 且请求为 HTTP/1.1 时默认保持连接（需正确发送 `Content-Length` 或 `Connection: close`）；支持 `Expect: 100-continue`；`send_error()` 对 `1xx`/`204`/`304`/`205` 不发正文，其余发送 HTML 错误页并做 HTML 转义；`HEAD` 不发正文；过长请求行、过多/过长请求头分别返回 414/431；HTTP/2 请求返回 505。
- 日志：`log_message()` 默认写 `sys.stderr`，包含客户端地址、时间、请求行/状态；`_colorize` 是空主题 shim，**不输出 ANSI 彩色日志**。测试或安静运行时可覆盖 `log_message`（或 `log_error`）为空操作。

#### `SimpleHTTPRequestHandler`

```python
SimpleHTTPRequestHandler(*args, directory=None, extra_response_headers=None, **kwargs)
```

- 继承 `BaseHTTPRequestHandler`，实现 `do_GET` 与 `do_HEAD`；`directory` 默认当前工作目录（`os.getcwd()`），`extra_response_headers` 为 `[(header, value), ...]`。
- `send_head()`：路径映射到 `directory`；目录且 URL 不以 `/`、`%2f`、`%2F` 结尾时返回 `301` 重定向到带斜杠路径；依次尝试 `index.html`、`index.htm`；否则生成目录列表；普通文件返回 `200` 与 `Content-Type`/`Content-Length`/`Last-Modified`；支持 `If-Modified-Since` → `304`；文件不存在/尾部斜杠等返回 `404`。
- `translate_path(path)`：去掉 `#`/`?` 后缀、URL 解码、`posixpath.normpath` 归一，并忽略含路径分隔符或 `.`/`..` 的组件，防止目录穿越；不解析符号链接目标。
- `guess_type(path)`：先查类属性 `extensions_map`（`.gz`/`.Z`/`.bz2`/`.xz`），再调用 `mimetypes.guess_file_type(path)`，未知扩展返回 `default_content_type`（默认 `application/octet-stream`）。
- `list_directory(path)`：按名称不区分大小写排序，生成 UTF-8 HTML 目录列表；目录项显示 `/`，符号链接显示 `@`。
- 仅支持 GET/HEAD；POST/PUT 等其他方法会得到 501。`extra_response_headers` 只附加在成功文件/目录响应上，且不会覆盖已有同名默认头。

#### `test()` 与命令行入口

- `http.server.test(HandlerClass=SimpleHTTPRequestHandler, ServerClass=ThreadingHTTPServer, protocol="HTTP/1.0", port=8000, bind=None, content_type=..., tls_cert=None, tls_key=None, tls_password=None)`：创建服务器并调用 `serve_forever()`，打印监听地址。
- `http.server._main(args=None)` 使用 `argparse` 提供命令行入口：

| 选项 | 说明 |
|---|---|
| `-b, --bind ADDRESS` | 绑定地址；默认所有接口 |
| `-d, --directory DIR` | 静态文件根目录；默认当前目录 |
| `-p, --protocol VERSION` | 响应协议版本；默认 `HTTP/1.0` |
| `--content-type TYPE` | 未知扩展名的默认 Content-Type |
| `--tls-cert PATH` | TLS 证书链文件；设置后切换到 HTTPS 服务端类 |
| `--tls-key PATH` | TLS 私钥文件；未给 `--tls-cert` 时报错 |
| `--tls-password-file PATH` | 从文件读取私钥口令（去除首尾空白）；未给 `--tls-cert` 时报错 |
| `-H, --header HEADER VALUE` | 添加额外响应头，可重复 |
| `port`（位置参数） | 监听端口；默认 `8000` |

PyOnLua CLI 没有 `python -m http.server` 形式的 `-m` 入口；需要命令行启动时，可写一个小脚本调用 `http.server._main()`（或直接调用 `http.server.test()`）：

```python
# serve_http.py
import http.server

http.server._main(['-b', '127.0.0.1', '-d', '.', '8000'])
```

### 2.4 `http.cookies`

| 接口 | 说明 |
|---|---|
| `CookieError(Exception)` | Cookie 非法键/保留键/控制字符等错误 |
| `Morsel(dict)` | 单个 `(key, value)` 及其属性的容器；`key`/`value`/`coded_value` 只读属性；`set(key, val, coded_val)`；`output(attrs=None, header="Set-Cookie:")`；`OutputString(attrs=None)`；`js_output(attrs=None)`（已弃用，发出弃用警告）；`copy()`、`update()`、`__ior__`、`isReservedKey()` |
| `BaseCookie(dict)` | Cookie 集合；`value_decode(val)` / `value_encode(val)` 可覆盖；`output(attrs=None, header="Set-Cookie:", sep="\015\012")`；`load(rawdata)` 支持字符串或字典；`js_output()` 已弃用 |
| `SimpleCookie(BaseCookie)` | 标准字符串值的编码/解码实现；空格等需要引号的 coded value 会输出双引号形式 |
| `__all__` | `CookieError`、`BaseCookie`、`SimpleCookie` |

- `Morsel` 保留属性键（小写）：`expires`、`path`、`comment`、`domain`、`max-age`、`secure`、`httponly`、`version`、`samesite`、`partitioned`；其中 `secure`、`httponly`、`partitioned` 是布尔标志。`expires` 为整数时输出 GMT 日期；`max-age` 为整数时输出整数；`comment` 为字符串时加引号。
- `output()` 按 Cookie 名排序，多个 Cookie 默认以 `\r\n` 连接；`header` 可改为 `Cookie:`，`attrs` 可限制输出哪些属性。
- `load()` 解析 `Cookie` 或 `Set-Cookie` 风格字符串；非法/含控制字符的 Cookie 会抛 `CookieError`。`SimpleCookie` 的 `value` 是解码后的字符串，`coded_value` 是网络表示。

### 2.5 `http.cookiejar`

| 接口 | 说明 |
|---|---|
| `Cookie` | 单个 Cookie 数据对象；构造签名 `Cookie(version, name, value, port, port_specified, domain, domain_specified, domain_initial_dot, path, path_specified, secure, expires, discard, comment, comment_url, rest, rfc2109=False)`；方法 `is_expired(now=None)`、`has_nonstandard_attr()`、`get_nonstandard_attr()`、`set_nonstandard_attr()` |
| `CookiePolicy` | 策略基类：`set_ok(cookie, request)`、`return_ok(cookie, request)`、`domain_return_ok()`、`path_return_ok()` |
| `DefaultCookiePolicy` | 默认策略；支持 `blocked_domains`、`allowed_domains`、`netscape`、`rfc2965`、`rfc2109_as_netscape`、`hide_cookie2`、`strict_domain`、`strict_rfc2965_unverifiable`、`strict_ns_unverifiable`、`strict_ns_domain`、`strict_ns_set_initial_dollar`、`strict_ns_set_path`、`secure_protocols=("https", "wss")` 等参数；提供域名允许/阻止列表与 `set_ok_*` / `return_ok_*` 检查 |
| `CookieJar(policy=None)` | 默认使用 `DefaultCookiePolicy`；`make_cookies(response, request)`、`extract_cookies(response, request)`、`set_cookie(cookie)`、`set_cookie_if_ok(cookie, request)`、`add_cookie_header(request)`、`clear(domain=None, path=None, name=None)`、`clear_session_cookies()`、`clear_expired_cookies()`；可迭代、`len()`、`repr()`/`str()` |
| `FileCookieJar(filename=None, delayload=False, policy=None)` | 文件持久化基类；`save()` 在基类抛 `NotImplementedError`，`load()`/`revert()` 调用子类 `_really_load()`；`delayload` 仅保存标志，不会自动加载 |
| `LWPCookieJar` | 保存/加载 `#LWP-Cookies-2.0` 格式（`Set-Cookie3` 行）；提供 `as_lwp_str(ignore_discard=True, ignore_expires=True)` |
| `MozillaCookieJar` | 保存/加载 Netscape `cookies.txt` 格式 |
| `LoadError(OSError)` | 加载格式错误时抛出 |

- `CookieJar` 内部按 `_cookies[domain][path][name]` 存储；`Set-Cookie` 中显式域名会被归一为前导点形式（如 `Domain=example.com` 存为 `.example.com`）。
- `extract_cookies(response, request)` 从 `response.info()` 读取 `Set-Cookie`/`Set-Cookie2` 头，并经过策略的 `set_ok()`；`add_cookie_header(request)` 为 `urllib.request.Request` 添加 `Cookie` 头（必要时添加 `Cookie2`）。
- `http.cookiejar` 的锁是 `_DummyLock` 空实现（本仓无线程共享模型）；不同 VM 线程不要共享同一个 `CookieJar` 实例。
- 与 `urllib.request` 集成：

```python
import urllib.request
import http.cookiejar

jar = http.cookiejar.CookieJar()
opener = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(jar))
# 后续用 opener.open(...) 发起请求，Cookie 会自动保存与回送
```

- 文件持久化类已实现；本轮文档验证对 `LWPCookieJar` 与 `MozillaCookieJar` 做了最小 `save()`/`load()` 冒烟，但回归套件尚未逐项覆盖所有格式细节，生产使用前请按实际文件内容验证。

---

## 3. 示例

### 3.1 HTTPStatus / HTTPMethod / SimpleCookie / CookieJar

以下示例在 `build/pylua.exe` 上实跑，输出与代码一致：

```python
import email.message
import http
import http.cookies
import http.cookiejar
import urllib.request

print(http.HTTPStatus.OK, int(http.HTTPStatus.CREATED),
      http.HTTPStatus.OK.phrase, http.HTTPStatus.NOT_FOUND.is_client_error)
print(str(http.HTTPMethod.GET), http.HTTPMethod.POST.description)

c = http.cookies.SimpleCookie()
c['sid'] = 'abc'
c['sid']['path'] = '/'
c['sid']['httponly'] = True
print(c.output())

c2 = http.cookies.SimpleCookie()
c2.load('sid=xyz; Path=/; Secure')
print(c2['sid'].value, c2['sid']['path'], c2['sid']['secure'])

jar = http.cookiejar.CookieJar()
req = urllib.request.Request('http://example.com/a/b')
headers = email.message.Message()
headers.add_header('Set-Cookie', 'sid=abc; Path=/; Domain=example.com')

class Resp:
    def info(self):
        return headers

jar.extract_cookies(Resp(), req)
print(len(jar), list(jar._cookies.keys()),
      jar._cookies['.example.com']['/']['sid'].value)
req2 = urllib.request.Request('http://example.com/a/c')
jar.add_cookie_header(req2)
print(req2.get_header('Cookie'))
```

输出：

```text
200 201 OK True
GET Perform target-specific processing with the request payload.
Set-Cookie: sid=abc; HttpOnly; Path=/
xyz / True
1 ['.example.com'] abc
sid=abc
```

### 3.2 使用假套接字解析 `HTTPResponse`

无需真实网络即可验证响应解析、chunked 与 204 无正文；下面的 `FakeSock` 只实现 `makefile()`（与 `tests/suite/554_http_client.pyl` 同型）：

```python
import io
import http.client

class FakeSock:
    def __init__(self, data):
        self.data = data

    def makefile(self, mode, *args):
        return io.BytesIO(self.data)

r = http.client.HTTPResponse(FakeSock(
    b'HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n'
    b'Content-Length: 5\r\nX-Test: yes\r\n\r\nhello'))
r.begin()
print(r.status, r.reason, r.version)
print(r.getheader('content-type'), r.getheader('X-Test'))
print(r.read())
r.close()

r2 = http.client.HTTPResponse(FakeSock(
    b'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n'
    b'5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n'))
r2.begin()
print(r2.getheader('Transfer-Encoding'), r2.read())
r2.close()

r3 = http.client.HTTPResponse(FakeSock(b'HTTP/1.0 204 No Content\r\n\r\n'))
r3.begin()
print(r3.status, r3.reason, r3.read())
```

输出：

```text
200 OK 11
text/plain yes
b'hello'
chunked b'hello world'
204 No Content b''
```

### 3.3 自定义 `BaseHTTPRequestHandler` 与 `HTTPConnection`

服务端辅助模块（保存为 `http_srv.py`，与主脚本同目录或位于 `PYLUAPATH`）：

```python
# http_srv.py
import http.server
import socketserver

class Handler(http.server.BaseHTTPRequestHandler):
    def _reply(self):
        n = 0
        if self.command == 'POST':
            n = int(self.headers.get('Content-Length', '0'))
            self.rfile.read(n)
        body = ('%s %s %d' % (self.command, self.path, n)).encode('ascii')
        self.send_response(200)
        self.send_header('Content-Type', 'text/plain')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self._reply()

    def do_POST(self):
        self._reply()

    def log_message(self, *args):
        pass

def make_server():
    httpd = socketserver.TCPServer(('127.0.0.1', 0), Handler)
    return httpd, httpd.server_address[1]

def serve_once(httpd, count=2):
    for _ in range(count):
        httpd.handle_request()
    httpd.server_close()
    return count

def serve_thread(ch):
    import threads
    httpd, port = make_server()
    threads.send(ch, port)
    return serve_once(httpd)
```

客户端主脚本：

```python
import http.client
import threads

ch = threads.channel(4)
t = threads.spawn('http_srv.serve_thread', channels=[ch])
port = threads.recv(ch)

c = http.client.HTTPConnection('127.0.0.1', port, timeout=2)
c.request('GET', '/abc?x=1')
r = c.getresponse()
print(r.status, r.reason)
print(r.getheader('Content-Type'), r.getheader('Content-Length'))
print(r.read())

c.request('POST', '/post', body=b'12345')
r = c.getresponse()
print(r.status, r.read())
c.close()
print('server', threads.join(t))
```

输出：

```text
200 OK
text/plain 14
b'GET /abc?x=1 0'
200 b'POST /post 5'
server 2
```

说明：`Handler` 未覆盖 `protocol_version`，默认 `HTTP/1.0`，每次响应后服务端关闭连接；`HTTPConnection` 在 `getresponse()` 后感知 `will_close` 并关闭底层连接，下一次 `request()` 自动重连。若改为 `protocol_version = 'HTTP/1.1'`，务必为每个响应发送 `Content-Length`（或使用 chunked），否则客户端无法判断正文结束。

### 3.4 静态文件服务与 `SimpleHTTPRequestHandler`

`SimpleHTTPRequestHandler` 默认服务当前目录；也可传入 `directory` 与 `extra_response_headers`：

```python
import os
import http.server

class FileHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        kwargs['directory'] = os.environ.get('HTTP_ROOT', os.getcwd())
        kwargs['extra_response_headers'] = [('X-Demo', '1')]
        super().__init__(*args, **kwargs)

    def log_message(self, *args):
        pass

httpd = http.server.HTTPServer(('127.0.0.1', 0), FileHandler)
print(httpd.server_address)
# httpd.serve_forever()  # 或交给 threads.spawn / 在独立进程中运行
```

- 文件 `hello.txt` 内容为 `hello-file` 时，用 `HTTPConnection` 请求 `/hello.txt` 得到：

```text
200 text/plain b'hello-file'
```

- 目录请求不带尾部 `/` 时返回 `301` 并带 `Location`；带 `/` 时优先返回 `index.html`/`index.htm`，否则返回目录列表。
- 命令行式启动可用 §2.3 的 `http.server._main(['-b', '127.0.0.1', '-d', '.', '8000'])`；TLS 静态服务追加 `--tls-cert`/`--tls-key`（以及可选的 `--tls-password-file`）即可自动切换 HTTPS 服务端类。

### 3.5 HTTPS：`HTTPSServer` 与 `HTTPSConnection`

本仓提供 `HTTPSServer`/`ThreadingHTTPSServer`，与 `HTTPSConnection` 配合的最小服务端如下：

```python
import http.server

class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b'plain-ok'
        self.send_response(http.HTTPStatus.OK)
        self.send_header('Content-Type', 'text/plain')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass

httpd = http.server.HTTPSServer(
    ('127.0.0.1', 0), Handler,
    certfile='tests/data/ssl/server.pem',
    keyfile='tests/data/ssl/server.key')
print(httpd.server_address[1])
# 在另一个 VM 线程/进程中 serve_forever() 或 handle_request()
```

客户端使用 CA 证书校验服务端：

```python
import ssl
import http.client

ctx = ssl.create_default_context(cafile='tests/data/ssl/ca.pem')
c = http.client.HTTPSConnection('127.0.0.1', port, context=ctx, timeout=3)
c.request('GET', '/tls')
r = c.getresponse()
print(r.status, r.read())
c.close()
```

实测输出：

```text
200 b'plain-ok'
```

`tests/suite/558_https.pyl` 另外验证了 `HTTPSConnection` 的 GET/POST 与 `urllib.request.urlopen` 的 HTTPS 请求（测试中使用手动 `TLSServer` 包装套接字，输出为 `https-get 200 b'GET /abc 0'`、`https-post 200 b'POST /post 5'`、`urllib 200 b'GET /urllib 0'`）；本轮也用 `HTTPSServer` 做了环回冒烟，确认上述 TLS 服务端类可用。

---

## 4. 构建、部署与测试

- **无需单独编译**：`http` 是纯脚本包，随标准库复制/编译为 `build/Lib/http/*.pyl`（或 `.plc`）；直接 `import http.client` 即可。
- **必需插件**：
  - 明文 HTTP 需要 `build/Lib/_socket.pil`（由 `stdlib/socket.pyl` 加载）；
  - HTTPS 需要 `build/Lib/_ssl.pil` 及运行期 OpenSSL 3.x（Windows 优先加载 `_ssl.pil` 同目录的 `libssl-3-*.dll`/`libcrypto-3-*.dll`）；缺库时 `import ssl` 可能成功，但 TLS 操作会抛 `SSLError`，见 [已知问题](../已知问题.md)。
- **embed 边界**：`tools/embed_stdlib.py` 的 `PACKAGES` 当前不包含 `http`；embed 单文件构建也不含外置 `_socket.pil`/`_ssl.pil`。若要在 embed 构建中使用 HTTP，需要把 `http` 包加入嵌入清单（或随程序携带 `Lib/http/`），并随包提供 `_socket.pil`（HTTPS 还需 `_ssl.pil` 与 OpenSSL 动态库）；详见[嵌入指南](../嵌入指南.md)。
- **回归测试**：

```bat
build\pylua.exe tests\suite\554_http_client.pyl
build\pylua.exe tests\suite\555_http_server.pyl
build\pylua.exe tests\suite\558_https.pyl
build\pylua.exe tests\suite\698_stdlib_p0_fixes.pyl
build\pylua.exe tests\suite\754_audit_p0_mariadb_http.pyl
```

  `558_https.pyl` 使用 `tests/data/ssl/` 下的 `ca.pem`、`server.pem`、`server.key` 测试证书；`754_audit_p0_mariadb_http.pyl` 同时覆盖 HTTP 分块/头限制、`HTTPSServer` 自动切换等项（该用例还包含 MariaDB 检查）。

---

## 5. 限制与注意事项

1. **协议范围**：仅 HTTP/1.x；不支持 HTTP/2、HTTP/3、WebSocket、`Upgrade` 升级后的协议切换、压缩传输（客户端只发 `Accept-Encoding: identity`）和异步 I/O。`HTTPConnection` 固定 HTTP/1.1 请求行；`BaseHTTPRequestHandler` 默认以 HTTP/1.0 响应，除非显式设置 `protocol_version = 'HTTP/1.1'`。
2. **服务端并发**：`ThreadingHTTPServer` / `ThreadingHTTPSServer` 因 `socketserver.ThreadingMixIn` 在本仓退化为串行，一个慢请求会阻塞后续连接；需要并发时请用 `threads.spawn` 启动多个服务实例/独立进程，或使用仓库的 `asyncio`/`executor` 等方案自行组织。`socketserver` 不提供 `ForkingMixIn`。
3. **生产安全**：`SimpleHTTPRequestHandler` 是静态演示服务器，不做认证、访问控制、Range、ETag、压缩、限流或 TLS 客户端证书校验；`translate_path` 仅做组件级目录穿越过滤，不解析符号链接。不要直接暴露到不可信网络。
4. **HTTPS 扩展**：`HTTPSServer`/`ThreadingHTTPSServer` 是本仓额外类，不是 CPython 标准库 API；`certfile` 必填，`keyfile`/`password` 按需；默认 ALPN `http/1.1`；握手在 `get_request()` 中进行，证书/私钥错误会在 accept 阶段抛出。`HTTPSConnection` 只有 `ssl` 模块可导入时才定义；默认上下文会校验服务端证书，测试自签名证书时请显式传入 CA 上下文。
5. **`HTTPResponse.geturl()` 偏差**：当前 `HTTPResponse` 构造时未保存 `url`，直接调用 `geturl()` 抛 `AttributeError`；请使用 `status`/`getcode()`、`getheader()` 或上层 `urllib` 响应对象。`HTTPResponse` 需要 `sock.makefile('rb')`，`FakeSock` 必须实现该方法。
6. **客户端状态机与资源释放**：`HTTPConnection` 构造后不立即连接；`request()`/`send()` 才自动连接。持久连接下，上一响应未读完/关闭时调用 `getresponse()` 会抛 `ResponseNotReady`；实际使用应先读取或关闭上一响应。响应结束后建议显式 `response.close()`/`connection.close()`，避免套接字延迟释放。
7. **请求限制与异常**：默认最多 100 个响应头（可用 `max_response_headers` 调整）、单行 65536 字节、最多 100 个 `1xx` 临时响应；超限/非法 chunk/冲突 `Content-Length` 会抛 `HTTPException` 系列异常。`RemoteDisconnected` 同时是 `ConnectionResetError` 和 `BadStatusLine`；`IncompleteRead` 带 `partial` 与 `expected`。
8. **Cookie 相关**：`http.cookies` 的 `Morsel` 会拒绝控制字符和非法键；`SimpleCookie.output()` 默认用 `\r\n` 分隔多个 `Set-Cookie`。`http.cookiejar` 的锁为无操作 `_DummyLock`，不支持跨线程共享；`FileCookieJar` 基类 `save()` 不实现，使用 `LWPCookieJar`/`MozillaCookieJar` 时注意 `ignore_discard`/`ignore_expires` 参数，以及 `DefaultCookiePolicy` 的域名/路径/安全协议规则。
9. **日志与调试**：`http.server` 的日志默认写 `sys.stderr`，本仓没有 `_colorize` 彩色输出；`log_message`/`log_error` 可覆盖。`HTTPConnection.set_debuglevel(1)` 会打印请求/响应调试信息，生产环境应保持默认 0。
10. **引擎差异**：本仓 `bytes` 不支持 `%` 格式化；`http` 内部已规避，但业务代码若拼接 HTTP 报文请使用 `str` 格式化或 `bytes` 拼接。`_io_refs` 等套接字内部语义以 `socket` 脚本层为准。

---

## 6. 相关文档

- [socket 网络基础库使用说明及示例](../socket网络基础库使用说明及示例.md)
- [ssl 协议库使用说明及示例](../ssl协议库使用说明及示例.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [子模块文档索引](README.md)

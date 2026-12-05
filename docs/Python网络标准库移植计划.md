# Python 3.15.2 网络标准库移植计划

> 状态：**已实施（2026-12-03）**。范围：`urllib` / `http` / `email` / `xml` / `ipaddress` / `socketserver`，以及其依赖的 `socket` / `select` / `selectors` / `ssl`。落地结果与偏差见 `标准库说明.md`、`已知问题.md` §3.3。
> 口径：**必要接口 + 常用接口**，接口级兼容，不做 CPython 全量复刻。

---

## 1. 背景与已确认结论

PyOnLua 现有标准库为「C++ 原生内核 + 85 个平铺 `stdlib/*.pyl` + 外置 `.pil`」三层，网络只有阻塞 IPv4 TCP 的薄 `socket.pyl`（`__sock_*` natives）；`urllib/http/email/xml/ipaddress/socketserver/ssl` 全部缺失。

已确认的实施方向：

1. **socket 原生层改为外置 `_socket.pil`**，`stdlib/socket.pyl` 保留为脚本前端；`select` 同步外置。
2. **`_ssl` 采用运行期动态加载 OpenSSL 3.x DLL**，不 vendor OpenSSL 源码、不静态链接；**Windows 只支持 OpenSSL 3.x，不支持 1.1.1**。
3. **xml 做到 `ElementTree + minidom`**，SAX 不做。

关键探查结论：

- `third_party/` 无 OpenSSL、无 expat。
- OpenSSL 3.5.9 预编译二进制位于 `A:\openssl-3.5.9`（x64 / x86 / arm64）；本计划只使用 **x64 与 arm64**，x86 不使用。
- 已复制运行所需文件到 `tools/openssl-win-3.5/`：
  - `x64/bin/libssl-3-x64.dll`、`x64/bin/libcrypto-3-x64.dll`
  - `arm64/bin/libssl-3-arm64.dll`、`arm64/bin/libcrypto-3-arm64.dll`
  - `LICENSE.txt`
  - 不带 `ossl-modules/legacy.dll`、`engines-3/`（TLS 1.2/1.3 走内置 default provider，不需要 legacy/engine）。
- `.pil` ABI v4（当时）**不能建 tuple / 类 / 自定义异常**，插件只能 `raise` RuntimeError / `raise_value`；因此原生层统一返回 `[值, errno]` 列表，异常与 tuple 形状在 `.pyl` 前端完成。**注（2026-12-04）**：ABI v5 已补 `new_tuple/new_set/new_exception/raise_exception`，但本批网络模块的列表协议按"旧 v1–v4 冻结"保持原样，不回溯改写。
- 插件对象不能持有未生根的 `pyl_value`；因此 `pyexpat` 的脚本回调表由 `.pyl` 侧持有、每次 `Parse` 传字典；`_ssl` 用不透明对象 + 方法。
- `build.sh` 只 `cp stdlib/*.pyl`，**不会复制包子目录**；必须改为保留目录结构。
- 仓库无 `threading`，`socketserver.ThreadingMixIn` 将以串行降级实现；测试用 `threads.spawn`（多 VM）做环回服务端。
- 无 skip 机制；网络用例需要确定性输出与固定辅助模块。

---

## 2. 目标范围（必要 + 常用）

### 2.1 `_socket.pil` + `socket.pyl` + `select.pyl` + `selectors.pyl`

原生 `src/ext/socket/socket_core.c` → `build/Lib/_socket.pil`，入口 `pyl_module__socket`，仅依赖 Winsock/POSIX socket（Windows 链 `-lws2_32`）。所有可能失败的原语返回 `[值, errno]`：

- `open/bind/listen/accept/connect/connect_ex/send/recv/sendto/recvfrom/shutdown/close`
- `setblocking/getsockopt/setsockopt/getsockname/getpeername`
- `getaddrinfo`（返回扁平列表条目，脚本转 tuple）、`gethostname/gethostbyname/gethostbyaddr`
- `inet_pton/inet_ntop`、`select(r, w, x, timeout)`、`error_string(errno)`
- IPv4/IPv6、TCP/UDP、`SO_REUSEADDR/SO_KEEPALIVE/SO_BROADCAST/TCP_NODELAY/IPV6_V6ONLY`、`AI_PASSIVE/AI_NUMERICHOST` 等常用常量

脚本 `socket.pyl` 重写为 CPython `socket.py` 形态的常用子集：

- `socket` 类：family/type/proto/fd、timeout、`bind/listen/accept/connect/connect_ex/send/sendall/sendto/recv/recv_into/recvfrom/shutdown/close/detach/fileno/getsockopt/setsockopt/getsockname/getpeername/setblocking/getblocking/settimeout/gettimeout`、`makefile` + `SocketIO`（复用现有 `io.BufferedReader/TextIOWrapper`）、上下文管理。
- 模块级：`create_connection/create_server/getaddrinfo/gethostbyname/gethostbyaddr/getfqdn/inet_aton/inet_ntoa/inet_pton/inet_ntop/htons/ntohs/htonl/ntohl/socketpair/get·setdefaulttimeout/AddressFamily/SocketKind` 与 `error/herror/gaierror/timeout`。

超时语义在脚本层用非阻塞 fd + `select` 循环实现，错误统一 `OSError(errno, msg)`。

`select.pyl` 包装 `_socket.select`；`selectors.pyl` 移植 CPython（无 `poll` 时 `DefaultSelector = SelectSelector`）。删除 `runtime.cpp` 中旧的 `__sock_*` 注册（`socket.pyl` 不再使用）；asyncio 继续走 `aio.cpp`，不动。

### 2.2 `ipaddress`（纯脚本）

直接移植 `Lib/ipaddress.py`，仅补 PyOnLua 缺失的 `int` 方法/字符串方法差异。它是 `urllib.parse` 的硬依赖。

### 2.3 `email` + `quopri`（纯脚本）

移植 `email/` 全部常用模块：

- `parser/feedparser/message/policy/_policybase/headerregistry/header/charset/encoders/generator/contentmanager/errors/utils/_parseaddr/_encoded_words/_header_value_parser/quoprimime/base64mime/iterators`
- `email.mime.{text,image,audio,application,multipart,message,base,nonmultipart}`

补齐缺失的 `quopri` 模块（`email.message` / `generator` 直接 import）。保留 `message_from_string/bytes`、`EmailMessage`、`add_header/set_content/get_payload/decode`、`Parser/BytesParser`、`utils.formatdate/parsedate/parseaddr/formataddr/make_msgid` 等常用面。

### 2.4 `xml`：`pyexpat.pil` + ElementTree + minidom

- vendor `third_party/expat/`（源码 + `MANIFEST.sha256`，按现有纪律构建期校验），`src/ext/expat/expat_core.c` → `build/Lib/pyexpat.pil`。
- 插件提供 `new_parser(encoding, namespace_separator)`、`parse(parser, data, isfinal, handlers_dict, flags)`、行列/字节索引读取；脚本回调经 `api->pcall` 调用，错误以 `[ok, code, msg, line, col]` 返回。
- `stdlib/xml/parsers/expat.pyl` 是脚本 shim：定义 `ExpatError`、常量、`errors/model` 内容，`Parser` 类持有 handler 字典并委托插件；避免插件持有 `pyl_value` 与自定义异常问题。
- 移植 `xml/etree/{__init__,ElementTree,ElementPath}`（走纯 Python 路径，不做 `_elementtree`）、`xml/dom/{__init__,minidom,minicompat,domreg,xmlbuilder}`。
- 常用面：`fromstring/parse/tostring/iterparse/Element/SubElement/register_namespace/QName`；minidom `parseString/parse/toprettyxml/toxml`。

### 2.5 `http` + 小依赖

移植 `http/{__init__,client,server,cookies,cookiejar}`；补齐 `html`、`mimetypes`（`http.server` 直接 import）。

- `http.client`：`HTTPConnection/HTTPSConnection/HTTPResponse`、`putrequest/putheader/endheaders/send/getresponse/request`、chunked、常用状态码。
- `http.server`：`HTTPServer/ThreadingHTTPServer/BaseHTTPRequestHandler/SimpleHTTPRequestHandler`；删除 3.15 的 `lazy import _colorize`（PyOnLua 无 PEP 810 语法）。
- `http.cookies` / `http.cookiejar`：`SimpleCookie/CookieJar/DefaultCookiePolicy` 常用面；文件持久化类保持接口，格式实现按需。

### 2.6 `socketserver`（纯脚本）

移植 `BaseServer/TCPServer/UDPServer/BaseRequestHandler/StreamRequestHandler/DatagramRequestHandler/ThreadingMixIn/ThreadingTCPServer/ThreadingUDPServer`。

无 `threading`：`ThreadingMixIn.process_request` 串行直接 `finish_request`，属性与类名保留；`ForkingMixIn` 仍按 `os.fork` 条件不提供。`serve_forever` 通过 `selectors` 工作。

### 2.7 `urllib`

移植常用面：

- `urlparse/urlsplit/urljoin/urlencode/quote/unquote/parse_qs/parse_qsl`
- `urlopen`（HTTP/HTTPS/file/data）、`Request`（headers/data/method）、`build_opener/install_opener`
- `HTTPRedirectHandler/HTTPDefaultErrorHandler/HTTPErrorProcessor/ProxyHandler/HTTPBasicAuthHandler/HTTPDigestAuthHandler/HTTPCookieProcessor`、`urlretrieve`
- `URLError/HTTPError`；`robotparser`
- FTP 处理器保留类但 `ftp_open` 明确报 `URLError`（无 `ftplib`）。

### 2.8 `_ssl.pil` + `ssl.pyl`（重点）

**依赖结论**：`_ssl` 需要 OpenSSL 3.x 的 `libssl` + `libcrypto`、系统证书存储、已连接的 socket fd；仓库无 OpenSSL，故运行期动态加载。

**Windows 版本口径**：只支持 OpenSSL 3.x；不支持 1.1.1。预编译二进制来源 `A:\openssl-3.5.9`，只取 x64 与 arm64，x86 不使用。所需文件已复制到 `tools/openssl-win-3.5/`。

原生 `src/ext/ssl/ssl_core.c` + 自写最小 `openssl_api.h`（不依赖 OpenSSL 头件），按名解析：

- `SSL_CTX_new/SSL_CTX_use_certificate_chain_file/SSL_CTX_use_PrivateKey_file/SSL_CTX_load_verify_locations/SSL_CTX_set_default_verify_paths/SSL_CTX_set_verify/SSL_CTX_set_min·max_proto_version/SSL_CTX_set_cipher_list/SSL_CTX_set_ciphersuites/SSL_CTX_set_alpn_protos/SSL_CTX_ctrl`
- `SSL_new/SSL_set_fd/SSL_set1_host/SSL_set_tlsext_host_name(SSL_ctrl)/SSL_connect/SSL_accept/SSL_do_handshake/SSL_read/SSL_write/SSL_shutdown/SSL_get_error/SSL_get_verify_result/SSL_get_version/SSL_get_current_cipher/SSL_CIPHER_*/SSL_get1_peer_certificate/X509_*/ASN1_TIME_print/RAND_bytes/ERR_*`

DLL 查找顺序：

- Windows：`.pil` 同目录 → `LoadLibraryExW(..., LOAD_WITH_ALTERED_SEARCH_PATH)`，候选 `libssl-3-x64.dll` / `libssl-3-arm64.dll` / `libssl-3.dll`。
- POSIX：同目录 `libssl.so.3`，`libcrypto` 先以 `RTLD_GLOBAL` 载入以解依赖。
- 开发/测试期：`build.sh` 按目标架构把 `tools/openssl-win-3.5/<arch>/bin/` 下两个 DLL 复制到 `build/Lib/`（存在才复制）；部署时同样要求 DLL 与 `_ssl.pil` 同目录。
- 找不到时 `import ssl` 仍成功，TLS 操作抛 `SSLError("OpenSSL not available")`，便于接口探测。

证书信任：

- Windows 用 `crypt32` 枚举 `ROOT`/`CA` 存储并 `d2i_X509 + X509_STORE_add_cert`（链 `-lcrypt32`）。
- POSIX 调 `SSL_CTX_set_default_verify_paths`，支持 `SSL_CERT_FILE/SSL_CERT_DIR`。

`ssl.pyl` 以组合方式包装插件对象，提供：

- `SSLContext`：`load_cert_chain/load_verify_locations/load_default_certs/set_default_verify_paths/set_ciphers/set_alpn_protocols/wrap_socket/min·max_version/verify_mode/check_hostname/options/hostname_checks_common_name`
- `SSLSocket`：`do_handshake/read/write/recv/recv_into/send/sendall/makefile/unwrap/close/getpeercert/cipher/version/selected_alpn_protocol/pending`
- `create_default_context/_create_unverified_context`
- 异常层级：`SSLError/SSLWantReadError/SSLWantWriteError/SSLSyscallError/SSLEOFError/SSLCertVerificationError`
- `cert_time_to_seconds/PEM/DER` 转换、`get_server_certificate`

错误码在 `.pil` 内映射为整数状态（OK/WANT_READ/WANT_WRITE/ZERO_RETURN/SYSCALL/SSL/EOF + errno + message），脚本层转异常；超时由 SSL 层配合非阻塞 socket + `select` 循环实现。

不做：`MemoryBIO/wrap_bio/SSLObject` 完整实现、会话复用、NPN、SNI 回调、post-handshake auth、asyncio TLS；`getpeercert()` 返回常用字典（subject/issuer/version/notBefore/notAfter），`subjectAltName` 暂缺。

---

## 3. 实施顺序与提交批次

按依赖序，每批完成后 `build.sh release` + suite + tests.exe 全绿再提交（下文的用例编号是计划时的占位，实际落地编号见 `tests/suite/`：socket=549、xml=552/553、ssl=557/558 等）：

1. `_socket.pil` + `socket/select/selectors` + 用例 549（含 `549_sock_srv.pyl` 辅助模块、改写 258 用例）；同步修 `build.sh` 包目录拷贝。
2. `ipaddress` + 543。
3. `quopri` + `email` + 544/545。
4. `third_party/expat` + `pyexpat.pil` + `xml.etree/xml.dom` + 546/547。
5. `http.client` + `http.cookies` + `html` + `mimetypes` + 548。
6. `socketserver` + `http.server` 环回端到端 + 549。
7. `urllib.parse/error/response/request/robotparser` + `http.cookiejar` + 550/551。
8. `_ssl.pil` + `ssl.pyl` + 552。
9. HTTPS 端到端（urllib + 本地 TLS server）+ 553；收尾文档与偏差。

测试编号从 542 起（现最大 541）；每个 `.pyl` 配同名 `.out`：

- 纯解析类用本机 `C:\Python\Python315\python.exe` 生成 golden。
- 网络类用 `threads.spawn` 起辅助服务端，输出固定。
- TLS 用 `tests/data/ssl/` 下自签 CA/服务端证书（用 `C:\Tools\Git\usr\bin\openssl.exe` 一次性生成后检入）。

---

## 4. 构建与打包改动

- `build.sh`：
  - 新增三个 `.pil` 构建段（`_socket.pil`、`pyexpat.pil`、`_ssl.pil`）；
  - expat 先 `sha256sum -c MANIFEST.sha256`；
  - `_ssl.pil` 只链 `-lws2_32 -lcrypt32`，不链 OpenSSL；
  - 按目标架构从 `tools/openssl-win-3.5/<arch>/bin/` 复制 `libssl-3-*.dll` / `libcrypto-3-*.dll` 到 `build/Lib/`（目录不存在则跳过，不报错）；
  - `stdlib → build/Lib` 改为保留子目录（清空后 `cp -r stdlib/. build/Lib/`）；
  - `== OK ==` 产物列表与 embed-kit 拷贝同步。
- `CMakeLists.txt`：新增同名 MODULE 目标，输出 `Lib/`；顺带补齐现有 `_ctypes/_complex` 缺失目标（与 build.sh 对齐，避免两套构建漂移）。
- `tools/embed_stdlib.py`：`LAZY` 只登记顶层模块；包子目录不内嵌（embed 单文件不含 `.pil` 与 urllib/http/email/xml 包），在文档中明示；`build.sh embed` 仍须能编译通过。
- `sys.stdlib_module_names` 已有这些名字，核对后补 `select/selectors/socketserver/quopri/html/mimetypes`。

---

## 5. 验证

1. `C:\Tools\Git\bin\bash.exe -lc 'cd /d/RSocket/PyOnLua && ./build.sh release'`（cwd 不得在 `C:\Temp`）；再做 `MIMALLOC=1` 一档。
2. `build/tests.exe`、`build/pylua --test-suite tests/suite`。
3. `./build.sh check`（trav_check/指针卫生/R16-R17 对照）。
4. TLS 测试使用 `build/Lib/` 下的 OpenSSL 3.5.9 DLL（由 `build.sh` 从 `tools/openssl-win-3.5/` 复制）；`_ssl.pil` 从自身目录加载。
5. `tests/ext` 插件门禁与 `examples/*.cpp` 编译运行保持通过。
6. 端到端冒烟：`urllib.request.urlopen` 访问本地 `http.server`（HTTP 与 HTTPS）、`email` 解析/生成、ElementTree/minidom 解析、`ipaddress` 与 CPython 逐字节对比。

---

## 6. 已知偏差（同步写入 `docs/已知问题.md` §3.3）

- `_socket` / `_ssl` / `pyexpat` 为外置 `.pil`，**embed 单文件构建不含**；`socket` 在 embed 下不可用。
- `_ssl` 在 Windows 只支持 OpenSSL 3.x（本计划按 3.5.9 验证），不支持 1.1.1、不支持 x86；`MemoryBIO/wrap_bio`、会话复用、NPN、SNI 回调、asyncio TLS 不做；`getpeercert()` 无 `subjectAltName`。
- `socketserver.ThreadingMixIn` 串行执行（无 threading）；`ForkingMixIn` 不提供。
- `urllib` 的 FTP 路径报 `URLError`；`http.server` 的 `_colorize` 彩色日志去掉。
- Windows 证书信任走系统存储；POSIX 走 OpenSSL 默认路径/环境变量。
- 32 位 `int` fd 约定沿用（Win64 `SOCKET` 实际 64 位，现有网络层同假设）。

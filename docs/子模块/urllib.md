# urllib 模块使用说明及示例

> 模块名：`urllib`（纯脚本标准库包 `stdlib/urllib/`，含 `urllib.parse` / `urllib.request` / `urllib.response` / `urllib.error` / `urllib.robotparser`）
> 网络底座：`http.client`（经 `http` 包）+ 外置 `_socket.pil`；HTTPS 另需 `ssl` / 外置 `_ssl.pil` 与 OpenSSL 3.x
> 接口基线：CPython 3.15.2 `urllib` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/556_urllib.pyl`、`558_https.pyl`、`699_stdlib_p1_fixes.pyl`、`701_stdlib_round4.pyl`、`754_audit_p0_mariadb_http.pyl`、`775_audit_net_json_sql.pyl`、`906_perf_round_20261225.pyl`、`958_uuid_urlencode_fastpath.pyl`
> 相关：[http 模块](http.md)、[email 模块](email.md)、[socket 网络基础库使用说明及示例](../socket网络基础库使用说明及示例.md)、[ssl 协议库使用说明及示例](../ssl协议库使用说明及示例.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码
  ├─ urllib.parse      URL 解析/拼接/编码/查询串解析
  ├─ urllib.request    Request / OpenerDirector / Handler 链 / urlopen / urlretrieve
  ├─ urllib.response   addbase / addinfo / addinfourl / addclosehook 响应包装
  ├─ urllib.error      URLError / HTTPError / ContentTooShortError
  └─ urllib.robotparser robots.txt 解析与抓取许可判断
        ▼
stdlib/urllib/*.pyl（纯脚本实现，按 CPython 3.15.2 接口移植/裁剪）
  ├─ http.client（HTTP/HTTPS 请求/响应，依赖 http 包）
  ├─ socket（_socket.pil）与 ssl（_ssl.pil，仅 HTTPS）
  └─ email / http.cookiejar / hashlib / base64 等脚本标准库
```

- **纯脚本包**：`urllib` 没有对应的 C++ 原生模块；URL 解析、请求构造、Handler 链、重定向、代理、Cookie 处理和 robots.txt 解析都在 `.pyl` 中完成。`urllib.parse` 不依赖网络或 `.pil`。
- **请求执行模型**：`urllib.request` 通过 `OpenerDirector` 组织 Handler 链；默认 opener 包含 `ProxyHandler`、`UnknownHandler`、`HTTPHandler`、`HTTPDefaultErrorHandler`、`HTTPRedirectHandler`、`FTPHandler`、`FileHandler`、`HTTPErrorProcessor`、`DataHandler`，以及可用的 `HTTPSHandler`。`urlopen()` 使用全局默认 opener（`install_opener()` 可替换）。
- **协议支持**：HTTP/HTTPS 经 `http.client`；`file:` 由 `FileHandler` 本地读取；`data:` 由 `DataHandler` 解码；FTP 处理器类保留，但本仓没有 `ftplib`，运行时不可用（见 §5）。
- **响应包装**：HTTP/HTTPS 的 `urlopen()` 返回 `http.client.HTTPResponse`（补上 `url`、`msg=reason` 等 urllib 兼容属性）；`file:`/`data:` 返回 `urllib.response.addinfourl`；HTTP 非 2xx 默认抛 `urllib.error.HTTPError`（同时是有效响应对象）。
- **无持久连接**：`urllib.request` 的 HTTP 请求固定带 `Connection: close`，`AbstractHTTPHandler.do_open()` 在返回响应前关闭连接套接字，适合一次性请求；需要连接复用/精细控制时直接使用 [http.client](http.md)。
- **状态与线程**：`OpenerDirector`、`Request`、响应对象和 `RobotFileParser` 都是当前 VM 的普通 GC 对象，不可跨 VM 线程共享；`install_opener()` 修改模块级全局 `_opener`，多 VM 线程应各自 `build_opener()` 并使用局部 opener。阻塞网络调用会阻塞当前 VM 线程；并发请求请结合 `threads`/`executor` 或直接使用 `http.client`/`asyncio` 方案。

### 1.2 能力边界

- **已支持**：`urllib.parse` 的 URL 拆分/拼接/百分号编码/查询串解析/`urlencode`；`urllib.request` 的 HTTP/HTTPS GET/POST、`Request` 自定义头/方法、重定向、Cookie 处理器、Basic/Digest 认证处理器接口、代理、`file:`、`data:`、`urlretrieve`、`pathname2url`/`url2pathname`；`urllib.response` 包装类；`urllib.error` 异常；`urllib.robotparser` 解析与 `can_fetch`/`crawl_delay`/`request_rate`/`site_maps`。
- **未支持/有偏差**：FTP 处理器保留类但无 `ftplib`，运行即报错；`urllib.request` 不支持 HTTP/2、连接池/持久连接；`HTTPError.read()` 在当前移植中未直接透传（用 `e.fp.read()`，见 §5）；`urlopen` 的 `context` 仅对 HTTPS 生效；`urllib.parse` 的部分 3.15 新参数/边界行为以本仓实现为准。
- **不提供**：异步 HTTP 客户端（见 `asyncio`/`aiohttp` 类方案）、完整浏览器级 Cookie/重定向策略（Cookie 由 `http.cookiejar` 负责）、压缩传输自动解压（`urllib.request` 不自动处理 gzip/deflate）、HTTP/2 或 WebSocket。

---

## 2. 接口

### 2.1 包与模块清单

| 模块 | 作用 |
|---|---|
| `urllib.parse` | `urlparse` / `urlsplit` / `urlunparse` / `urlunsplit` / `urljoin` / `urldefrag` / `urlencode` / `quote` / `quote_plus` / `quote_from_bytes` / `unquote` / `unquote_plus` / `unquote_to_bytes` / `parse_qs` / `parse_qsl`；结果类型 `ParseResult` / `SplitResult` / `DefragResult` 及其 Bytes 版本 |
| `urllib.request` | `Request`、`OpenerDirector`、`BaseHandler`、`urlopen`、`build_opener`、`install_opener`、`urlretrieve`、`urlcleanup`、`pathname2url`、`url2pathname`、`getproxies` 及各类 Handler/Auth/PasswordMgr |
| `urllib.response` | `addbase`、`addclosehook`、`addinfo`、`addinfourl`（含 `info()`/`geturl()`/`getcode()`/`status`/上下文管理） |
| `urllib.error` | `URLError(OSError)`、`HTTPError(URLError, addinfourl)`、`ContentTooShortError(URLError)` |
| `urllib.robotparser` | `RobotFileParser`、`RuleLine`、`Entry`、`RequestRate` 等 robots.txt 解析与查询 |

### 2.2 `urllib.parse`

#### URL 拆分与拼接

| 接口 | 说明 |
|---|---|
| `urlparse(url, scheme=None, allow_fragments=True, *, missing_as_none=False)` | 拆成 6 字段 `ParseResult(scheme, netloc, path, params, query, fragment)`；支持 `username`/`password`/`hostname`/`port` 属性与 `geturl()`；`allow_fragments=False` 时 `#` 不拆为 fragment |
| `urlsplit(url, scheme=None, allow_fragments=True, *, missing_as_none=False)` | 拆成 5 字段 `SplitResult(scheme, netloc, path, query, fragment)`；不拆 `params`，一般优先使用；带 `lru_cache` 缓存 |
| `urlunparse(components, *, keep_empty=...)` / `urlunsplit(components, *, keep_empty=...)` | 重新拼接；默认省略空组件（如空 query/fragment），`keep_empty=True` 保留显式空分隔符；对 `missing_as_none=False` 的结果传 `keep_empty=True` 会抛 `ValueError` |
| `urljoin(base, url, allow_fragments=True)` | 按 RFC 3986 相对规则拼接；`../`、`.`、根路径、协议/主机覆盖按标准处理 |
| `urldefrag(url, *, missing_as_none=False)` | 返回 `DefragResult(url, fragment)`（无 fragment 时默认 `''`，`missing_as_none=True` 时为 `None`） |
| `clear_cache()` | 清空内部性能缓存（非公开 API，供测试/调优使用） |

- `urlparse` / `urlsplit` 接受 `str` 或 `bytes`；`bytes` 输入返回对应的 `ParseResultBytes` / `SplitResultBytes`，字段及 `username`/`password`/`hostname` 为 `bytes`，`port` 为整数。
- `%` 转义不会被解析展开；`urlsplit` 对非 ASCII 主机名保留原 Unicode（不做 IDNA 编码），支持 IPvFuture 字面量（如 `http://[v1.a]/` → `hostname == 'v1.a'`）；非法 IPv6/括号形式抛 `ValueError`；NFKC 后会引入 `/ ? # @ :` 分隔符的字符会被拒绝（无 `unicodedata` 时用等价映射表检查）。
- `ParseResult`/`SplitResult` 支持 `_replace()`、`__copy__`/`__deepcopy__` 等 namedtuple 行为；`params` 仅 `urlparse` 拆分，且仅对 `uses_params` 中的 scheme 生效。

#### 编码/解码与查询串

| 接口 | 说明 |
|---|---|
| `quote(string, safe='/', encoding=None, errors=None)` | 对 `str`/`bytes` 做百分号编码；`str` 默认 `utf-8`/`strict`；默认保留 `/`；始终保留 RFC 3986 unreserved `A-Za-z0-9_.-~` |
| `quote_plus(string, safe='', encoding=None, errors=None)` | 同 `quote`，但把空格编码为 `+`，默认 `safe=''` |
| `quote_from_bytes(bs, safe='/')` | 直接对 bytes-like 编码 |
| `unquote(string, encoding='utf-8', errors='replace')` | 解码 `%XX` 序列；默认 UTF-8 + `replace` |
| `unquote_plus(string, encoding='utf-8', errors='replace')` | 先把 `+` 转空格，再 `unquote` |
| `unquote_to_bytes(string)` | 返回 `bytes`；接受 `str`（按 UTF-8 编码）或 bytes-like |
| `parse_qs(qs, keep_blank_values=False, strict_parsing=False, encoding='utf-8', errors='replace', max_num_fields=None, separator='&')` | 解析查询串为 `{name: [value, ...]}`；重复键合并为列表；`strict_parsing=True` 对无 `=` 字段抛 `ValueError`；`max_num_fields` 限制字段数 |
| `parse_qsl(...)` | 同参数，返回 `[(name, value), ...]`；保留输入顺序；`bytes` 输入返回 `(bytes, bytes)` 列表 |
| `urlencode(query, doseq=False, safe='', encoding=None, errors=None, quote_via=quote_plus)` | 把 mapping 或二元组序列编码为查询串；`doseq=True` 展开序列值；`quote_via` 可替换为 `quote` 等；支持 `bytes` 及 `bytes` 子类 |

- `quote` 对 ASCII 快路径做了查表优化；`urlencode` 对 bytes 子类保留其 bytes 语义（`958_uuid_urlencode_fastpath.pyl` 回归覆盖）。
- 旧式兼容函数 `to_bytes`、`unwrap`、`splittype`、`splithost`、`splituser`、`splitpasswd`、`splitport`、`splitnport`、`splitquery`、`splittag`、`splitattr`、`splitvalue` 仍保留；除 `unwrap` 外大多发出 `DeprecationWarning`，新代码应使用 `urlsplit`/`urlparse`/`parse_qsl`。

### 2.3 `urllib.request`

#### `urlopen` / `build_opener` / `install_opener`

```python
urlopen(url, data=None, timeout=socket._GLOBAL_DEFAULT_TIMEOUT, *, context=None)
build_opener(*handlers)
install_opener(opener)
```

- `urlopen` 接受 URL 字符串或 `Request`；`data` 非 `None` 时默认方法为 `POST`（`Request.get_method()`），HTTP 处理器要求 `data` 为 `bytes`、字节可迭代对象或带 `read()` 的文件对象，**传 `str` 会抛 `TypeError`**。
- `timeout` 传给底层连接；`context` 为 `ssl.SSLContext` 时，`urlopen` 创建带该上下文的 `HTTPSHandler` 并构建 opener（仅影响 HTTPS）。
- `build_opener(*handlers)` 安装默认 Handler；若传入默认 Handler 的子类或实例，对应默认 Handler 会被替换；自定义 Handler 通过 `handler_order` 排序。`install_opener(opener)` 设置模块级默认 opener；`urlcleanup()` 会清理 `urlretrieve` 临时文件并重置默认 opener。
- `urlopen` 返回对象支持上下文管理；HTTP/HTTPS 返回 `HTTPResponse` 并补 `.url`、`.msg`（被设为 reason 字符串而非 headers）、`.headers`/`.info()`、`.status`/`.getcode()`、`.geturl()`；`file:`/`data:` 返回 `addinfourl`（`.status`/`.getcode()` 为 `None`）。

#### `Request`

```python
Request(url, data=None, headers={}, origin_req_host=None,
        unverifiable=False, method=None)
```

| 属性/方法 | 说明 |
|---|---|
| `full_url` / `get_full_url()` | 完整 URL；setter 会拆 fragment 并解析 `type`/`host`/`selector`；`unwrap()` 支持 `<URL:...>` 形式 |
| `type` / `host` / `selector` / `fragment` | scheme（如 `http`）、主机、请求目标、fragment |
| `data` | 请求体；修改时会移除旧的 `Content-length` 头 |
| `get_method()` | 未显式 `method` 时：`data is not None` 返回 `POST`，否则 `GET` |
| `add_header(key, val)` / `add_unredirected_header(key, val)` | 添加普通/不随重定向复制的头；键经 `key.capitalize()` 归一（如 `X-Test` → `X-test`） |
| `has_header(name)` / `get_header(name, default=None)` / `remove_header(name)` / `header_items()` | 头部查询/删除/列表；`header_items()` 合并 unredirected 与普通头 |
| `set_proxy(host, type)` / `has_proxy()` | 代理设置与判断（HTTPS 走隧道时记录 `_tunnel_host`） |

#### 默认 Handler 与扩展点

| Handler | 说明 |
|---|---|
| `ProxyHandler(proxies=None)` | 读取 `getproxies()`（环境变量优先，Windows 回退注册表）并安装各 scheme 的代理；`proxy_open()` 支持代理认证头、`no_proxy` 旁路（`proxy_bypass()`）；自定义代理映射可用于测试 |
| `UnknownHandler` | 未知 scheme 抛 `URLError('unknown url type: ...')` |
| `HTTPHandler` / `HTTPSHandler` | 基于 `http.client.HTTPConnection` / `HTTPSConnection`；`HTTPSHandler` 仅在 `http.client.HTTPSConnection` 存在时定义，可传 `context`、`check_hostname`、`debuglevel` |
| `HTTPDefaultErrorHandler` / `HTTPErrorProcessor` | 非 2xx 响应进入错误处理链；无其他处理器处理时抛 `HTTPError` |
| `HTTPRedirectHandler` | 处理 301/302/303/307/308；`max_repeats=4`、`max_redirections=10`；仅允许重定向到 http/https/ftp/相对地址；跨源重定向会剥离 `Authorization`、`Cookie`、`Host`（`754_audit_p0_mariadb_http.pyl` 回归覆盖），同源保留；POST 仅对 301/302/303 自动转 GET，307/308 的 POST 不自动重定向（抛 `HTTPError`） |
| `HTTPCookieProcessor(cookiejar=None)` | 与 `http.cookiejar.CookieJar` 集成：请求前 `add_cookie_header()`，响应后 `extract_cookies()` |
| `FileHandler` | `file:` URL 本地读取；`open_local_file()` 返回 `addinfourl`（带 `Content-type`/`Content-length`/`Last-modified` 头）；`get_names()` 在缺少 `gethostbyname_ex` 时回退 `gethostbyname('localhost')` |
| `DataHandler` | `data:[mediatype][;base64],data`；`unquote_to_bytes` 解码，`;base64` 再 Base64 解码；默认 `text/plain;charset=US-ASCII`；mediatype 中控制字符抛 `ValueError`；忽略 POST 数据 |
| `FTPHandler` / `CacheFTPHandler` | 类与接口保留，但运行期 `import ftplib` 不存在，FTP URL 不可用（见 §5） |
| 认证处理器 | `HTTPPasswordMgr`、`HTTPPasswordMgrWithDefaultRealm`、`HTTPPasswordMgrWithPriorAuth`、`AbstractBasicAuthHandler`、`HTTPBasicAuthHandler`、`ProxyBasicAuthHandler`、`AbstractDigestAuthHandler`、`HTTPDigestAuthHandler`、`ProxyDigestAuthHandler`；`HTTPBasicAuthHandler(password_mgr)` 可通过 `password_mgr.add_password(realm, uri, user, passwd)` 配置，`build_opener` 安装后处理 401/407 重试 |

#### 工具函数

| 接口 | 说明 |
|---|---|
| `urlretrieve(url, filename=None, reporthook=None, data=None)` | 下载到文件并返回 `(filename, headers)`；`filename=None` 时写入 `NamedTemporaryFile` 并登记到 `_url_tempfiles`；`reporthook(blocknum, blocksize, totalsize)` 按 8 KiB 块回调；若 `Content-Length` 大于实际读取字节数，抛 `ContentTooShortError`；`file:` URL 且未给 `filename` 时直接返回本地路径与 headers |
| `urlcleanup()` | 删除 `urlretrieve` 产生的临时文件并重置默认 opener |
| `pathname2url(pathname, *, add_scheme=False)` | 本地路径转 URL 路径；Windows 下 `C:\Temp\a b.txt` → `///C:/Temp/a%20b.txt`（`add_scheme=True` 时加 `file:`） |
| `url2pathname(url, *, require_scheme=False, resolve_host=False)` | `file:` URL 转本地路径；Windows 支持盘符/UNC/旧式 `|`；POSIX 仅允许本地 authority（否则 `URLError`） |
| `getproxies()` | 返回 `{scheme: proxy}`；环境变量优先，Windows 回退注册表，macOS 回退系统配置，其余平台读环境变量 |
| `localhost()` / `thishost()` / `noheaders()` | 返回本机 IP/主机 IP 元组/空 `Message` 对象 |
| `parse_http_list(s)` / `parse_keqv_list(l)` | 解析 RFC 2068 逗号列表与 `key=value` 列表（认证头辅助） |

### 2.4 `urllib.response`

| 类 | 说明 |
|---|---|
| `addbase(fp)` | 包装文件对象 `fp`（继承 `tempfile._TemporaryFileWrapper`），提供上下文管理；`__exit__` 调 `close()` |
| `addclosehook(fp, closehook, *hookargs)` | 关闭时先调用 `closehook(*hookargs)` 再关闭底层文件 |
| `addinfo(fp, headers)` | 增加 `info()` 返回 headers |
| `addinfourl(fp, headers, url, code=None)` | 增加 `info()`、`geturl()`、`getcode()`、`status` 属性；`urlopen` 对 `file:`/`data:` 返回此对象 |

### 2.5 `urllib.error`

```text
OSError
└── URLError（reason；str 为 "<urlopen error ...>"）
    ├── HTTPError（同时继承 addinfourl；code/msg/reason/headers/hdrs/fp/url/status）
    └── ContentTooShortError（content；下载长度不足）
```

- `URLError(reason, filename=None)`：`.reason`；`str(e)` 为 `<urlopen error ...>`；继承 `OSError`。
- `HTTPError(url, code, msg, hdrs, fp)`：同时是异常和响应对象；提供 `.code`、`.msg`、`.reason`、`.headers`/`.hdrs`、`.fp`、`.url`、`.status`、`info()`、`getcode()`、`geturl()`、`close()`；**当前移植中 `HTTPError.read()` 未直接透传**，请通过 `e.fp.read()` 读取错误响应体（实测）。
- `ContentTooShortError(message, content)`：`urlretrieve` 发现实际字节数小于 `Content-Length` 时抛出，`.content` 为 `(filename, headers)`。

### 2.6 `urllib.robotparser`

```python
RobotFileParser(url='')
```

| 方法 | 说明 |
|---|---|
| `set_url(url)` | 设置 robots.txt URL，并解析 `host`/`path` |
| `parse(lines)` | 从字符串行序列解析 robots.txt；支持 `User-agent`、`Allow`、`Disallow`、`Crawl-delay`、`Request-rate`、`Sitemap`，忽略 `#` 注释；`modified()` 更新时间戳 |
| `read()` | 通过 `urllib.request.urlopen(url)` 读取；401/403 → `disallow_all=True`；其他 4xx → `allow_all=True`；5xx → `disallow_all=True`；其他响应解析正文 |
| `can_fetch(useragent, url)` | 判断是否允许抓取；未 `parse`/`read`（`last_checked == 0`）时返回 `False`；`/robots.txt` 隐式允许；支持 `*` 通配与 `$` 结尾匹配；查询串不参与路径匹配（`699_stdlib_p1_fixes.pyl` 回归覆盖） |
| `crawl_delay(useragent)` / `request_rate(useragent)` | 返回匹配条目的延迟/速率；未读取或无匹配返回 `None` |
| `site_maps()` | 返回 sitemap URL 列表；没有则 `None` |
| `mtime()` / `modified()` | 返回/设置 `last_checked` 时间戳 |
| `__str__()` | 重新输出解析后的规则文本 |

- `parse()` 接受行列表（字符串），不要求最后有空行；`read()` 使用 `urlopen` 且不设置超时；实际抓取前可自行设置 `timeout`/代理或直接 `parse()` 已获取的文本。
- `RobotFileParser` 只实现 robots.txt 规则判断，不负责实际抓取调度或速率限制。

---

## 3. 示例

### 3.1 `urllib.parse`：URL 拆分、拼接与查询串

```python
import urllib.parse

p = urllib.parse.urlparse('https://user:pass@host:8080/p;q?x=1#f')
print(p)
print(p.scheme, p.netloc, p.path, p.params, p.query, p.fragment)
print(p.username, p.password, p.hostname, p.port, p.geturl())

print(urllib.parse.urlsplit('http://host/a/b?x=1'))
print(urllib.parse.urljoin('http://a/b/c', '../d'))
print(urllib.parse.urlencode({'a': '1', 'b': 'x y'}))
print(urllib.parse.quote('a b/'), urllib.parse.unquote('a%20b'))
print(urllib.parse.parse_qs('a=1&a=2&b=x%20y'))
print(urllib.parse.parse_qsl(b'a=1&b=2'))
```

输出：

```text
ParseResult(scheme='https', netloc='user:pass@host:8080', path='/p', params='q', query='x=1', fragment='f')
https user:pass@host:8080 /p q x=1 f
user pass host 8080 https://user:pass@host:8080/p;q?x=1#f
SplitResult(scheme='http', netloc='host', path='/a/b', query='x=1', fragment='')
http://a/d
a=1&b=x+y
a%20b/ a b
{'a': ['1', '2'], 'b': ['x y']}
[(b'a', b'1'), (b'b', b'2')]
```

更多常用形式（实测）：

```python
import urllib.parse as up

print(up.urlencode([('a', '1'), ('a', '2')]))
print(up.urlencode({'a': [1, 2]}, doseq=True))
print(up.quote_plus('a b/c'), up.unquote_plus('a+b'))
print(up.quote_from_bytes(b'a b'), up.unquote_to_bytes('a%20b'))
print(up.urldefrag('http://a/b#frag'))
print(up.urlsplit(b'http://u:p@h:81/').hostname)
print(up.urlsplit('http://münich.example/x').hostname)
print(up.urlsplit('http://[v1.a]/').hostname)
```

输出：

```text
a=1&a=2
a=1&a=2
a+b%2Fc a b
a%20b b'a b'
DefragResult(url='http://a/b', fragment='frag')
b'h'
münich.example
v1.a
```

### 3.2 HTTP GET/POST 与 `Request`

服务端使用 `tests/suite/pyl_555_http_srv.py`（与 [http 模块](http.md) 示例同一辅助模块，`threads.spawn` 启动环回服务器）：

```python
import urllib.request

u = 'http://127.0.0.1:%d/abc?x=1' % port
with urllib.request.urlopen(u, timeout=2) as r:
    print('get', r.status, r.getheader('Content-Type'), r.read())

req = urllib.request.Request(u.replace('abc', 'post'), data=b'12345',
                             headers={'X-Test': '1'}, method='POST')
with urllib.request.urlopen(req, timeout=2) as r:
    print('post', r.status, r.read())
```

输出（与 `tests/suite/556_urllib.pyl` 一致）：

```text
get 200 text/plain b'GET /abc?x=1 0'
post 200 b'POST /post?x=1 5'
```

- `urlopen` 返回的 HTTP 响应支持 `with`、`status`/`getcode()`、`getheader()`/`headers`/`info()`、`read()`、`url`/`geturl()`。
- `Request` 的 `data` 必须是 bytes/可迭代字节/文件对象；字符串正文会触发 `TypeError`。请求头键会被归一为 `key.capitalize()` 形式（如 `X-Test` → `X-test`）。

### 3.3 HTTPS `urlopen`

```python
import ssl
import urllib.request

ctx = ssl.create_default_context(cafile=CA)   # tests/data/ssl/ca.pem
with urllib.request.urlopen('https://127.0.0.1:%d/urllib' % port,
                            context=ctx, timeout=3) as r:
    print('urllib', r.status, r.read())
```

`tests/suite/558_https.pyl` 实测输出：

```text
urllib 200 b'GET /urllib 0'
```

- `context` 会交给 `HTTPSHandler`；不传时使用默认 HTTPS 上下文。自签名/私有 CA 测试请显式传入 `ssl.create_default_context(cafile=...)`，不要关闭证书校验。
- HTTPS 依赖 `http.client.HTTPSConnection`（即 `ssl` 模块可用）及外置 `_ssl.pil`/OpenSSL 3.x；缺库时 TLS 操作抛 `SSLError`。

### 3.4 `data:`、`file:`、`urlretrieve` 与 `Request`

```python
import os
import tempfile
import urllib.request

with urllib.request.urlopen('data:text/plain;base64,aGVsbG8=') as r:
    print('data', r.status, r.info().get('Content-type'), r.read())
with urllib.request.urlopen('data:,hello') as r:
    print('data2', r.info().get('Content-type'), r.read())

root = tempfile.mkdtemp()
path = os.path.join(root, 'a b.txt')
with open(path, 'w') as f:
    f.write('file-body')
url = urllib.request.pathname2url(path, add_scheme=True)
with urllib.request.urlopen(url) as r:
    print('file', r.status, r.info().get('Content-Type'), r.read())

out = os.path.join(root, 'out.txt')
name, headers = urllib.request.urlretrieve('data:text/plain,hello', filename=out)
print('retrieve', name == out, headers.get('Content-type'), open(out).read())

req = urllib.request.Request('http://example.com/a?x=1', data=b'123',
                             headers={'X-Test': '1'}, method='PUT')
print('req', req.full_url, req.type, req.host, req.selector,
      req.get_method(), req.data)
print('headers', req.header_items())
```

实测输出（临时目录路径随运行变化）：

```text
data None text/plain b'hello'
data2 text/plain;charset=US-ASCII b'hello'
file None text/plain b'file-body'
retrieve True text/plain hello
req http://example.com/a?x=1 http example.com /a?x=1 PUT b'123'
headers [('X-test', '1')]
```

- `file:`/`data:` 返回 `addinfourl`，`.status`/`.getcode()` 为 `None`，但仍可 `info()`、`geturl()`、`read()`。
- Windows 下路径转换实测：`pathname2url(r'C:\Temp\a b.txt') == '///C:/Temp/a%20b.txt'`，`url2pathname('///C:/Temp/a%20b.txt')` 返回 `C:\Temp\a b.txt`。

### 3.5 错误处理与 `robotparser`

```python
import urllib.error
import urllib.request
import urllib.robotparser

try:
    urllib.request.urlopen('nosuchscheme://x')
except urllib.error.URLError as e:
    print(type(e).__name__, isinstance(e, OSError), str(e))

# 服务端返回 404 时（本轮用环回 404 服务实测）
try:
    urllib.request.urlopen('http://127.0.0.1:%d/missing' % port, timeout=2)
except urllib.error.HTTPError as e:
    print(e.code, e.reason, e.headers.get('Content-Type'), e.fp.read())

rp = urllib.robotparser.RobotFileParser()
rp.parse(['User-agent: *', 'Disallow: /private',
          'Crawl-delay: 5', 'Sitemap: http://x/sitemap.xml'])
print(rp.can_fetch('*', 'http://x/public'),
      rp.can_fetch('*', 'http://x/private'),
      rp.crawl_delay('*'), rp.site_maps())
```

输出：

```text
URLError True <urlopen error unknown url type: nosuchscheme>
404 Not Found text/plain b'not found'
True False 5 ['http://x/sitemap.xml']
```

注意：本仓 `HTTPError` 直接调用 `e.read()` 会抛 `AttributeError`，应使用 `e.fp.read()`（`e.info()`/`e.headers`/`e.code`/`e.getcode()`/`e.geturl()`/`e.close()` 可用）。

---

## 4. 构建、部署与测试

- **无需单独编译**：`urllib` 是纯脚本包，位于 `build/Lib/urllib/`（或 `.plc`）。`urllib.parse` 无外部依赖；`urllib.request` 的 HTTP 路径依赖 `http` 包、`_socket.pil`，HTTPS 依赖 `_ssl.pil` 与 OpenSSL 3.x，`file:`/`data:` 路径不依赖网络插件。
- **相关脚本依赖**：`urllib.request` 使用 `email`、`http.client`、`http.cookiejar`、`hashlib`、`base64` 等脚本标准库；其中 `base64` 需要 `build/Lib/_base64.pil`，HTTPS 需要 `build/Lib/_ssl.pil`，普通 HTTP 需要 `build/Lib/_socket.pil`。
- **embed 边界**：`tools/embed_stdlib.py` 的 `PACKAGES` 当前不包含 `urllib`，embed 单文件构建不内嵌 `urllib/`；需要时请随程序提供 `Lib/urllib/`（或把 `urllib` 加入嵌入清单），并保留所需的外置 `.pil`。详见[嵌入指南](../嵌入指南.md)。
- **回归测试**：

```bat
build\pylua.exe tests\suite\556_urllib.pyl
build\pylua.exe tests\suite\558_https.pyl
build\pylua.exe tests\suite\699_stdlib_p1_fixes.pyl
build\pylua.exe tests\suite\701_stdlib_round4.pyl
build\pylua.exe tests\suite\754_audit_p0_mariadb_http.pyl
build\pylua.exe tests\suite\775_audit_net_json_sql.pyl
build\pylua.exe tests\suite\906_perf_round_20261225.pyl
build\pylua.exe tests\suite\958_uuid_urlencode_fastpath.pyl
```

  其中 `556` 覆盖 `urllib.parse` 常用面与 HTTP GET/POST/Request/robotparser；`558` 覆盖 HTTPS `urlopen`；`699` 覆盖 bytes/IDN/IPvFuture/`parse_qsl`/`file:` 路径转换/robotparser；`701` 覆盖 `FileHandler.get_names`；`754` 覆盖重定向跨源剥离敏感头；`775` 覆盖 NFKC netloc 检查；`906`/`958` 覆盖 `urllib.parse` 快路径与 bytes 子类语义。

---

## 5. 限制与注意事项

1. **FTP 不可用**：`FTPHandler` / `CacheFTPHandler` / `ftpwrapper` 类与接口保留，但本仓没有 `ftplib`；访问 `ftp://` 会在运行期 `import ftplib` 失败（或经处理器报错），不要依赖 FTP 功能。
2. **`HTTPError.read()` 偏差**：当前 `HTTPError` 未把 `read()` 直接透传到 `fp`，实测 `e.read()` 抛 `AttributeError`；请使用 `e.fp.read()`。`e.headers`/`e.hdrs`/`e.info()`/`e.getcode()`/`e.geturl()`/`e.close()` 可用；`HTTPError` 同时是 `URLError`/`OSError` 子类，可作为异常捕获。
3. **无持久连接/无自动解压**：`urllib.request` 的 HTTP 请求固定 `Connection: close`，每次请求后关闭连接；不支持连接复用、HTTP/2、自动 gzip/deflate 解压或重试策略。需要精细控制时请直接用 `http.client`。
4. **重定向与安全**：`HTTPRedirectHandler` 限制重定向次数（单 URL 4 次、总 10 次），只允许 http/https/ftp/相对地址；跨源重定向会移除 `Authorization`、`Cookie`、`Host`，同源保留。POST 仅对 301/302/303 自动转 GET，307/308 不自动降级；重定向响应体按 64 KiB 分块丢弃。
5. **代理与 `no_proxy`**：`ProxyHandler` 默认读取 `getproxies()`；已知问题记录 `no_proxy` 值仍会进入 `getproxies()`（与 CPython 一致），代理 `open` 的闭包按工厂冻结；需要完全控制代理行为时显式传 `proxies={}` 或自定义 `ProxyHandler`。环境变量 `REQUEST_METHOD` 存在时会忽略非小写 `HTTP_PROXY`（防 CGI 污染）。
6. **`Request` 头部归一**：`add_header` 会把键转为 `key.capitalize()`（如 `X-Test` → `X-test`），因此 `get_header()`/`has_header()` 使用归一后的键或通过 `header_items()` 查看；`data` 修改会移除旧的 `Content-length` 头。
7. **`urlopen` 响应属性**：HTTP 响应由 `http.client.HTTPResponse` 改造，`.msg` 被设为原因短语字符串（不是 headers），响应头用 `.headers`/`.info()`；`file:`/`data:` 的 `addinfourl` `.status`/`.getcode()` 为 `None`。`HTTPResponse.geturl()` 在 `urlopen` 路径可用（由 `do_open` 设置 `.url`），直接构造的 `HTTPResponse` 偏差见 [http 文档](http.md)。
8. **`file:`/`data:` 限制**：`FileHandler` 仅本地文件；POSIX 非 localhost authority 抛 `URLError`，Windows 支持盘符/UNC；`DataHandler` 不处理 POST 数据，mediatype 中控制字符抛 `ValueError`，大 `data:` URL 会整体解码到内存。
9. **解析边界**：`urlsplit` 不做 IDNA 编码，非 ASCII 主机名保留原字符；NFKC 后引入 URL 分隔符的 netloc 会被拒绝（无 `unicodedata` 时用等价映射）；`urlparse`/`urlsplit` 支持 `missing_as_none`、`urlunparse`/`urlunsplit` 支持 `keep_empty`，与 CPython 3.15 行为对齐但旧代码不要依赖空分隔符是否保留。
10. **robotparser**：`can_fetch()` 在未 `parse`/`read` 前返回 `False`；`read()` 用 `urlopen` 且不设超时，生产使用应自行控制超时/代理或直接 `parse()` 已获取内容；`crawl_delay`/`request_rate` 只是规则查询，不自动限速。
11. **线程与状态**：`install_opener()` 修改模块级全局 opener；`urlopen` 默认 opener 按 VM 缓存。多 VM 线程应使用局部 `build_opener()`，不要共享 `Request`/响应对象；阻塞网络调用会阻塞当前 VM 线程。
12. **embed 与部署**：`urllib` 不在 embed `PACKAGES`，单文件 embed 不含 `urllib/`、`_socket.pil`/`_ssl.pil`；联网部署需随包提供脚本目录和对应 `.pil`/OpenSSL 运行库。

---

## 6. 相关文档

- [http 模块](http.md)
- [email 模块](email.md)
- [socket 网络基础库使用说明及示例](../socket网络基础库使用说明及示例.md)
- [ssl 协议库使用说明及示例](../ssl协议库使用说明及示例.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [子模块文档索引](README.md)

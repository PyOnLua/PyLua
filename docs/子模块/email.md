# email 模块使用说明及示例

> 模块名：`email`（纯脚本标准库包 `stdlib/email/`，含 `message` / `parser` / `feedparser` / `policy` / `mime` / `header` / `headerregistry` / `utils` / `charset` / `encoders` / `generator` / `iterators` / `contentmanager` / `errors` 等）
> 接口基线：CPython 3.15.2 `email` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 依赖：纯脚本实现；编码路径使用脚本标准库 `base64` / `quopri` / `codecs` 等（`base64` 依赖外置 `_base64.pil`）
> 回归用例：`tests/suite/551_email.pyl`、`698_stdlib_p0_fixes.pyl`、`699_stdlib_p1_fixes.pyl`、`700_stdlib_round3.pyl`、`763_audit_low_misc.pyl`、`773_audit_unittest_email.pyl`、`797_audit_stdlib_linear.pyl`、`906_perf_round_20261225.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)、[base64 模块](base64.md)、[codecs 模块](codecs.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码
  ├─ email.message / email.parser / email.feedparser
  │    消息模型（Message / EmailMessage / MIMEPart）、解析与缺陷收集
  ├─ email.policy / email.contentmanager
  │    策略（compat32 / default / strict / SMTP / HTTP）与内容管理
  ├─ email.mime / email.encoders / email.charset / email.header / email.headerregistry
  │    MIME 类型、传输编码、字符集、RFC 2047 头部编解码、结构化头部
  ├─ email.utils / email.iterators / email.generator
  │    地址/日期/Message-ID 工具、遍历器、文本/字节/解码生成器
  └─ email.errors
       异常与解析缺陷（defect）层级
        ▼
stdlib/email/*.pyl（纯脚本实现，按 CPython 3.15.2 接口移植/裁剪）
  │  无 email 专属 C++ 原生模块，也没有 C 扩展加速
  ▼
脚本标准库 base64 / quopri / codecs / datetime / urllib.parse 等
（使用 Base64/Quoted-Printable 编码路径时，base64 会加载外置 _base64.pil）
```

- **纯脚本消息库**：`email` 没有对应的 C++ 原生模块。RFC 5322 头部解析、MIME 树、Content-Manager、头部折叠和序列化全部在 `.pyl` 中完成。
- **解析与生成分离**：`Parser` / `BytesParser` / `FeedParser` 把原始文本或字节解析成 `Message` 树；`Generator` / `BytesGenerator` / `DecodedGenerator` 把消息树重新序列化；`email.message` 同时提供兼容 5.1 风格的 `Message` 和 email6 风格的 `EmailMessage`。
- **策略驱动**：`email.policy.compat32` 是向后兼容策略；`email.policy.default` 使用 `EmailMessage` 和 `raw_data_manager`，支持 `set_content` / `get_content` / `add_attachment` / `get_body` / `iter_attachments` 等接口；`strict`、`SMTP`、`HTTP` 是预设变体。
- **无网络发送功能**：`email` 只负责消息对象、解析、编码与序列化，不包含 SMTP/IMAP 客户端；本仓未提供 `smtplib`/`imaplib` 模块，实际发信需要自行接入外部传输层。
- **状态与线程**：消息对象、解析器、生成器、Cookie 之外的模块级注册表（如 `email.charset.CHARSETS`、`HeaderRegistry` 实例）都属于当前 VM 的普通脚本状态，不可跨 VM 线程共享；不同 VM 线程应各自构造和使用消息对象。
- **部署形态**：`email` 是普通脚本包，位于 `build/Lib/email/`；`tools/embed_stdlib.py` 的 `PACKAGES` 当前不包含 `email`，embed 单文件构建不内嵌该包。若要在 embed 构建中使用，需要随包提供 `Lib/email/`（或自行加入嵌入清单）；涉及 Base64/Quoted-Printable 编码时还要保留外置 `_base64.pil` 及所需依赖。

### 1.2 能力边界

- **已支持**：RFC 5322/MIME 常用解析与生成；`EmailMessage` 的文本/字节/附件/`multipart` 内容管理；`MIMEText` / `MIMEMultipart` / `MIMEBase` / `MIMEImage` / `MIMEAudio` / `MIMEApplication` / `MIMEMessage`；RFC 2047 头部编解码（`Header` / `decode_header` / `make_header`）；`email.utils` 常用地址/日期/Message-ID 工具；`HeaderRegistry` / `Address` / `Group` 基础接口；`FeedParser` 增量解析；`Generator` / `BytesGenerator` / `DecodedGenerator`；`walk` / `body_line_iterator` / `typed_subpart_iterator`。
- **未完整支持/有偏差**：`policy.default` 是精简策略，`header_factory` 返回轻量对象，普通 `msg['Subject']` 返回 `str` 而不是 CPython 的 header 对象；`email.headerregistry` 模块可导入并支持基础用法，但默认策略未接入它；`surrogateescape` 近似为 `replace`，原始 8bit 二进制/非 ASCII 字节不能保真；`EmailMessage.set_content()` 默认 `cte_type='8bit'` 时非 ASCII 文本会损坏（见 §5）；`FeedParser` 对 MIME 嵌套深度超过 500 层抛 `errors.MessageParseError`。
- **不提供**：SMTP/IMAP/POP 传输、DKIM/SPF/DMARC、MIME 病毒扫描、完整 RFC 5322 地址/头部语法校验、`email.policy` 的全部 CPython 3.15 扩展。

---

## 2. 接口

### 2.1 包顶层与模块清单

`import email` 的顶层便捷函数（均为延迟导入，不主动加载整个包）：

| 函数 | 说明 |
|---|---|
| `message_from_string(s, *args, **kws)` | 用 `Parser` 解析字符串，返回消息对象；可传 `policy=`、`_class=` |
| `message_from_bytes(s, *args, **kws)` | 用 `BytesParser` 解析字节串 |
| `message_from_file(fp, *args, **kws)` | 从文本文件对象解析 |
| `message_from_binary_file(fp, *args, **kws)` | 从二进制文件对象解析 |

`email.__all__` 列出常用子模块与上述函数：`base64mime`、`charset`、`encoders`、`errors`、`feedparser`、`generator`、`header`、`iterators`、`message`、`mime`、`parser`、`quoprimime`、`utils` 等。

| 子模块 | 作用 |
|---|---|
| `email.message` | `Message` / `EmailMessage` / `MIMEPart` 消息模型 |
| `email.parser` | `Parser` / `HeaderParser` / `BytesParser` / `BytesHeaderParser` |
| `email.feedparser` | `FeedParser` / `BytesFeedParser` 增量解析、缺陷收集 |
| `email.policy` | `Policy` / `Compat32` / `compat32` / `EmailPolicy` / `default` / `strict` / `SMTP` / `HTTP` |
| `email.contentmanager` | `ContentManager`、`raw_data_manager` 及文本/字节/消息内容处理函数 |
| `email.mime.*` | `MIMEBase`、`MIMENonMultipart`、`MIMEText`、`MIMEMultipart`、`MIMEImage`、`MIMEAudio`、`MIMEApplication`、`MIMEMessage` |
| `email.header` | `Header`、`decode_header`、`make_header` |
| `email.headerregistry` | `HeaderRegistry`、`Address`、`Group`、各类结构化 Header 类 |
| `email.utils` | 地址/日期/Message-ID/RFC 2231 等工具函数 |
| `email.charset` | `Charset`、`add_charset`、`add_alias`、`add_codec` |
| `email.encoders` | `encode_base64`、`encode_quopri`、`encode_7or8bit`、`encode_noop` |
| `email.base64mime` / `email.quoprimime` | RFC 2045 传输编码底层辅助函数 |
| `email.generator` | `Generator`、`BytesGenerator`、`DecodedGenerator` |
| `email.iterators` | `walk`（同时挂为 `Message.walk()`）、`body_line_iterator`、`typed_subpart_iterator` |
| `email.errors` | 解析异常与 `MessageDefect` 缺陷类 |

### 2.2 `email.message`：`Message` / `EmailMessage`

#### `Message`

```python
Message(policy=compat32)
```

- **头部映射接口**：`msg[name]` / `msg.get(name, failobj=None)` / `msg.get_all(name, failobj=None)` / `msg[name] = value` / `del msg[name]` / `name in msg` / `keys()` / `values()` / `items()` / `raw_items()` / `set_raw(name, value)`；`__setitem__` 追加而不覆盖同名头，删除用 `del`。
- **扩展头部**：`add_header(name, value, **params)`（参数名下划线转连字符，值可传 `(charset, language, value)` 三元组做 RFC 2231 编码）；`replace_header(name, value)`（找不到抛 `KeyError`）。
- **负载**：`attach(payload)`（转为多部件列表）、`get_payload(i=None, decode=False)`（`decode=True` 对 base64/quoted-printable 解码为 `bytes`；多部件返回 `None`）、`set_payload(payload, charset=None)`、`set_charset(charset)`、`get_charset()`、`get_unixfrom()` / `set_unixfrom()`。
- **内容类型与参数**：`get_content_type()` / `get_content_maintype()` / `get_content_subtype()` / `get_default_type()` / `set_default_type()`；`get_params()` / `get_param()` / `set_param()` / `del_param()` / `set_type()`；`get_filename()` / `get_boundary()` / `set_boundary()`；`get_content_charset()` / `get_charsets()` / `get_content_disposition()`。
- **遍历**：`walk()`（深度优先，产出自身与所有子部件）；`is_multipart()`；`as_string(unixfrom=False, maxheaderlen=0, policy=None)` / `as_bytes(unixfrom=False, policy=None)` / `__str__()` / `__bytes__()`。
- 兼容 5.1 风格的 `Message` 默认 `policy=compat32`；它的子部件也是 `Message`，没有 `get_content()` / `set_content()` 方法，需要改用 `policy=default` 或 `EmailMessage`。

#### `EmailMessage`（及 `MIMEPart`）

```python
EmailMessage(policy=None)  # policy 省略时使用 email.policy.default
```

- 继承 `MIMEPart(Message)`，默认使用 `EmailPolicy` 与 `raw_data_manager`；`set_content` 后自动补 `MIME-Version: 1.0`。
- **内容管理**：`get_content(*args, content_manager=None, **kw)` / `set_content(*args, content_manager=None, **kw)`；`get_body(preferencelist=('related', 'html', 'plain'))`、`iter_attachments()`、`iter_parts()`、`is_attachment()`。
- **多部件构造**：`make_related(boundary=None)`、`make_alternative(boundary=None)`、`make_mixed(boundary=None)`；`add_related(*args, **kw)`、`add_alternative(*args, **kw)`、`add_attachment(*args, **kw)`；`clear()`、`clear_content()`。
- `raw_data_manager` 支持的 `set_content` 对象：
  - `str`：按文本内容写入（默认 `charset='utf-8'`、`subtype='plain'`）；
  - `bytes` / `bytearray` / `memoryview`：按二进制内容写入，需显式 `maintype`/`subtype`（默认 `cte='base64'`）；
  - `Message`：按 `message/rfc822` 或指定子类型嵌入子消息。
- **重要编码偏差**：`EmailMessage.set_content('你好')` 使用默认策略 `cte_type='8bit'` 时，因本仓 `surrogateescape` 近似为 `replace`，文本会被写成 `8bit` 并在序列化时变成 `?`；对非 ASCII 文本请显式传 `cte='base64'`/`cte='quoted-printable'`，或使用 `MIMEText`，或使用 `policy.clone(cte_type='7bit')`。二进制附件优先用 `EmailMessage.add_attachment(bytes, maintype=..., subtype=..., filename=...)`（直接 Base64 编码，实测可保真）。
- `EmailMessage.as_string()` 使用消息策略的 `max_line_length` 与 `linesep`；`EmailMessage.get_body()` 会跳过 `Content-Disposition: attachment` 的部件，按优先级返回第一个匹配的正文部件。

### 2.3 `email.parser` 与 `email.feedparser`

| 接口 | 说明 |
|---|---|
| `Parser(_class=None, *, policy=compat32)` | `parse(fp, headersonly=False)`、`parsestr(text, headersonly=False)`；默认生成 `Message`，传 `policy=default` 时生成 `EmailMessage` |
| `HeaderParser(Parser)` | 只解析头部，`headersonly` 默认 `True` |
| `BytesParser` | `parse(fp, headersonly=False)`、`parsebytes(text, headersonly=False)`；内部以 ASCII + `surrogateescape` 解码字节 |
| `BytesHeaderParser(BytesParser)` | 仅解析头部 |
| `FeedParser(_factory=None, *, policy=compat32)` | `feed(data)` 增量送入文本；`close()` 返回根消息；解析问题记录到 `msg.defects` 而不抛解析异常 |
| `BytesFeedParser(FeedParser)` | `feed(data)` 接收字节，按 ASCII + `surrogateescape` 解码后送入父类 |

- `Parser` 可选 `_class` 指定消息工厂；默认使用策略的 `message_factory`（`compat32` 为 `Message`，`default` 为 `EmailMessage`）。
- `FeedParser` 对 MIME 嵌套深度超过 500 层抛 `email.errors.MessageParseError('Too many nested MIME parts')`，用于防止本 VM 递归生成器链栈溢出；普通格式问题仍以 defect 形式挂在消息对象上。
- `BytesParser` / `BytesFeedParser` 的 `surrogateescape` 在本仓近似为 `replace`：**原始 8bit 字节或未编码的 UTF-8 字节不保真**，会变成替换字符/`?`；Base64、Quoted-Printable 等 ASCII 传输编码的正文不受影响。解析二进制邮件时，请确保正文已按 MIME 传输编码编码为 ASCII，或自行保留原始字节。

### 2.4 `email.policy`

| 名称 | 说明 |
|---|---|
| `Policy` / `Compat32` / `compat32` | 策略基类与兼容 5.1 的默认策略实例；属性包括 `raise_on_defect`、`linesep`、`cte_type`、`max_line_length`、`mangle_from_`、`message_factory`、`verify_generated_headers` |
| `EmailPolicy` | 精简的 email6 策略：`content_manager=raw_data_manager`、`message_factory=EmailMessage`、`header_factory` 返回轻量 `_SimpleHeader` |
| `default` | `EmailPolicy()`，默认策略；`linesep='\n'`、`cte_type='8bit'` |
| `strict` | `EmailPolicy(raise_on_defect=True)` |
| `SMTP` / `HTTP` | `EmailPolicy(linesep='\r\n')` |
| 策略操作 | `policy.clone(**kw)`、`policy(**kw)`、`policy1 + policy2`（右侧非默认值覆盖左侧）；`handle_defect(obj, defect)`、`register_defect(obj, defect)`、`header_max_count(name)`、`header_source_parse()`、`header_store_parse()`、`header_fetch_parse()`、`fold()`、`fold_binary()` |

- **`policy.default` 的简化点**：`header_factory` 返回 `_SimpleHeader(name, value)`，`header_fetch_parse` 继承 `Compat32` 的行为；普通 `msg['Subject']` 返回 `str`（不是 CPython 的 `UnstructuredHeader`/`_UniqueUnstructuredHeader` 对象）。`set_content(headers=[...])` 存入的轻量 header 对象在序列化时可用，但不要依赖完整 header 属性。
- `policy.default` 生成 `EmailMessage`；`policy.compat32` 生成 `Message`。解析复杂 MIME 并需要 `get_content()` / `get_body()` 时，应显式传 `policy=default`。
- `email.headerregistry` 模块本身可导入并支持基础 `HeaderRegistry` / `Address` / `Group`（本轮实测），但 `policy.default` 未把它接入 `header_factory`；这与 `docs/已知问题.md` 中“未接入”的描述一致，不要假设 `msg['Subject']` 是结构化 Header 对象。

### 2.5 `email.mime`、`email.encoders` 与 `email.charset`

#### MIME 类

| 类 | 构造与说明 |
|---|---|
| `MIMEBase(_maintype, _subtype, *, policy=None, **_params)` | 基类；设置 `Content-Type` 与 `MIME-Version: 1.0`；默认策略 `compat32` |
| `MIMENonMultipart` | 非多部件基类；`attach()` 抛 `errors.MultipartConversionError` |
| `MIMEText(_text, _subtype='plain', _charset=None, *, policy=None)` | 文本部件；`_charset=None` 时 ASCII 用 `us-ascii`，否则 `utf-8`；自动选择 CTE（非 ASCII 通常 Base64） |
| `MIMEMultipart(_subtype='mixed', boundary=None, _subparts=None, *, policy=None, **_params)` | 多部件容器；可传 `boundary`、初始子部件序列；`attach()` 追加子部件 |
| `MIMEImage(_imagedata, _subtype=None, _encoder=encoders.encode_base64, *, policy=None, **_params)` | 图片部件；可自动识别 jpeg/png/gif/tiff/rgb/pbm/pgm/ppm/rast/xbm/bmp/webp/exr；无法识别且未给 `_subtype` 抛 `TypeError` |
| `MIMEAudio(_audiodata, _subtype=None, _encoder=encoders.encode_base64, *, policy=None, **_params)` | 音频部件；可识别 aiff/au/wav；无法识别且未给 `_subtype` 抛 `TypeError` |
| `MIMEApplication(_data, _subtype='octet-stream', _encoder=encoders.encode_base64, *, policy=None, **_params)` | 应用数据部件；`_subtype=None` 抛 `TypeError` |
| `MIMEMessage(_msg, _subtype='rfc822', *, policy=None)` | 嵌入 `Message`；参数不是 `Message` 实例抛 `TypeError`；默认子类型 `message/rfc822` |

- `MIMEImage` / `MIMEAudio` / `MIMEApplication` 默认使用 `encode_base64`，通过 `set_payload(bytes)` 保存原始字节；**由于本仓 `set_payload(bytes)` 使用 `decode('ascii', 'surrogateescape')` 而 `surrogateescape` 近似 `replace`，含 0x80 以上字节的原始二进制会被替换成 `?`**。二进制附件建议改用 `EmailMessage.add_attachment(bytes, maintype=..., subtype=..., filename=...)`，或先自行做 Base64 编码再以 ASCII 文本设置 payload。
- `MIMEText` 的文本路径（`set_payload(str, charset)`）不会经过上述 bytes 解码，非 ASCII 文本（如中文）可正常 Base64 编码，实测可往返解析。

#### `email.encoders`

| 函数 | 说明 |
|---|---|
| `encode_base64(msg)` | 读取 `msg.get_payload(decode=True)`，Base64 编码并设置 `Content-Transfer-Encoding: base64` |
| `encode_quopri(msg)` | Quoted-Printable 编码并设置 `quoted-printable`（空格编码为 `=20`） |
| `encode_7or8bit(msg)` | 根据负载是否为纯 ASCII 设置 `7bit` 或 `8bit` |
| `encode_noop(msg)` | 不处理 |

#### `email.charset`

- `Charset(input_charset=DEFAULT_CHARSET)`：解析字符集别名，提供 `input_charset`、`output_charset`、`input_codec`、`output_codec`、`header_encoding`、`body_encoding`；方法 `get_body_encoding()`、`get_output_charset()`、`header_encode()`、`header_encode_lines()`、`body_encode()`。
- 常量：`QP`、`BASE64`、`SHORTEST`、`DEFAULT_CHARSET`、`UNKNOWN8BIT`；模块级表 `CHARSETS`、`ALIASES`、`CODEC_MAP`。
- 注册函数：`add_charset(charset, header_enc=None, body_enc=None, output_charset=None)`、`add_alias(alias, canonical)`、`add_codec(charset, codecname)`；注册表按 VM 的模块状态生效。

#### `email.base64mime` / `email.quoprimime`

- `base64mime`：`header_length(bytearray)`、`header_encode(header_bytes, charset='iso-8859-1')`、`body_encode(s, maxlinelen=76, eol='\n')`、`decode(string)`。
- `quoprimime`：`header_check`、`body_check`、`header_length`、`body_length`、`unquote`、`quote`、`header_encode`、`body_encode`、`decode`、`header_decode`。

### 2.6 `email.utils`、`email.header`、`email.iterators`、`email.generator`、`email.errors`、`email.headerregistry`

#### `email.utils`

| 接口 | 说明 |
|---|---|
| `formataddr(pair, charset='utf-8')` | `(realname, address)` → 适合 `From`/`To` 的字符串；非 ASCII 显示名用 RFC 2047 编码 |
| `formatdate(timeval=None, localtime=False, usegmt=False)` / `format_datetime(dt, usegmt=False)` | 生成 RFC 2822 日期字符串；`usegmt=True` 要求 UTC aware datetime |
| `parsedate(data)` / `parsedate_tz(data)` / `parsedate_to_datetime(data)` / `mktime_tz(data)` | 解析日期；`parsedate_to_datetime` 返回 aware/naive `datetime` |
| `parseaddr(addr, *, strict=True)` / `getaddresses(fieldvalues, *, strict=True)` | 地址解析；严格模式对明显畸形输入返回 `('', '')` 或 `[('', '')]` |
| `make_msgid(idstring=None, domain=None)` | 生成 `<...@host>` Message-ID；`idstring` 增加唯一性，`domain` 默认本机 FQDN |
| `encode_rfc2231(s, charset=None, language=None)` / `decode_rfc2231(s)` / `decode_params(params)` / `collapse_rfc2231_value(value, ...)` | RFC 2231 参数编解码辅助；受本仓 `raw-unicode-escape` 近似 latin-1 影响，复杂非 ASCII 参数请实测 |
| `unquote(str)` / `localtime(dt=None)` | 去掉 RFC 2822 引号；返回本地时区 aware datetime |
| `supports_strict_parsing` | 恒为 `True` |

#### `email.header`

| 接口 | 说明 |
|---|---|
| `decode_header(header)` | 解码 RFC 2047 编码字，返回 `(bytes/str, charset)` 列表 |
| `make_header(decoded_seq, maxlinelen=None, header_name=None, continuation_ws=' ')` | 从 `decode_header` 结果构造 `Header` |
| `Header(s=None, charset=None, maxlinelen=None, header_name=None, continuation_ws=' ', errors='strict')` | 支持多字符集追加、折叠与 RFC 2047 编码；`append()`、`encode(splitchars=';, \t', maxlinelen=None, linesep='\n')`、`__str__()`（未编码文本） |

#### `email.iterators`

- `walk(self)`：挂载为 `Message.walk()`；深度优先遍历消息树。
- `body_line_iterator(msg, decode=False)`：逐行产出文本部件负载。
- `typed_subpart_iterator(msg, maintype='text', subtype=None)`：按主类型/子类型过滤子部件。

#### `email.generator`

| 类 | 说明 |
|---|---|
| `Generator(outfp, mangle_from_=None, maxheaderlen=None, *, policy=None)` | 文本生成器；`flatten(msg, unixfrom=False, linesep=None)`、`clone(fp)`、`write(s)` |
| `BytesGenerator` | 输出 `bytes` 的生成器（`Message.as_bytes()` 使用） |
| `DecodedGenerator(outfp, mangle_from_=None, maxheaderlen=None, fmt=None, *, policy=None)` | 解码输出；非文本部件默认输出 `[Non-text (type/subtype) part of message omitted, filename ...]`，可用 `fmt` 定制 |

#### `email.errors`

- 解析异常：`MessageError`、`MessageParseError`、`HeaderParseError`、`BoundaryError`、`MultipartConversionError`、`CharsetError`、`HeaderWriteError`。
- 缺陷：`MessageDefect(ValueError)` 及子类，如 `NoBoundaryInMultipartDefect`、`StartBoundaryNotFoundDefect`、`CloseBoundaryNotFoundDefect`、`FirstHeaderLineIsContinuationDefect`、`MisplacedEnvelopeHeaderDefect`、`MissingHeaderBodySeparatorDefect`、`MultipartInvariantViolationDefect`、`InvalidMultipartContentTransferEncodingDefect`、`UndecodableBytesDefect`、`InvalidBase64PaddingDefect`、`InvalidBase64CharactersDefect`、`InvalidBase64LengthDefect`、`HeaderDefect`、`InvalidHeaderDefect`、`HeaderMissingRequiredValue`、`NonPrintableDefect`、`ObsoleteHeaderDefect`、`NonASCIILocalPartDefect`、`InvalidDateDefect`。
- 缺陷实例带 `.line`；零参缺陷的 `args` 为 `()`，`str()` 为空串（`698_stdlib_p0_fixes.pyl` 回归覆盖）。

#### `email.headerregistry`

- `HeaderRegistry(base_class=BaseHeader, default_class=UnstructuredHeader, header_map=None)`：`register(name, cls)`、`__call__(name, value)` 返回对应结构化 Header 实例；预置 `Subject`、`Date`、`From`、`To`、`Content-Type` 等映射。
- `Address(display_name='', username='', domain='', addr_spec=None)`、`Group(display_name=None, addresses=None)`：地址/组对象，提供 `display_name`、`username`、`domain`、`addr_spec`、`addresses` 与字符串化。
- 结构化 Header 类：`BaseHeader`、`UnstructuredHeader`、`DateHeader`、`AddressHeader`、`ContentTypeHeader`、`ContentDispositionHeader`、`ContentTransferEncodingHeader`、`MIMEVersionHeader`、`MessageIDHeader`、`ReferencesHeader` 等。
- 本轮实测 `HeaderRegistry` 可正常解析 `Subject` / `Date` / `From` / `Content-Type`；但 `policy.default` 仍使用简化 `header_factory`，两者未打通。

---

## 3. 示例

### 3.1 `EmailMessage` 构造、序列化与内容读取

```python
from email.message import EmailMessage

m = EmailMessage()
m['Subject'] = 'Hello'
m['From'] = 'a@example.com'
m['To'] = 'b@example.com'
m.set_content('hello\nworld\n')
print(repr(m['Subject']), m.get_content_type())
print(repr(m.get_content()))
print(repr(m.as_bytes()))
```

输出：

```text
'Hello' text/plain
'hello\nworld\n'
b'Subject: Hello\nFrom: a@example.com\nTo: b@example.com\nContent-Type: text/plain; charset="utf-8"\nContent-Transfer-Encoding: 7bit\nMIME-Version: 1.0\n\nhello\nworld\n'
```

### 3.2 多部件、正文选择与二进制附件

```python
from email.message import EmailMessage

m = EmailMessage()
m.set_content('body')
m.add_alternative('<p>hi</p>', subtype='html')
print(m.get_content_type(), [p.get_content_type() for p in m.iter_parts()])
print(m.get_body(preferencelist=('plain',)).get_content().strip())
print(m.get_body(preferencelist=('html',)).get_content().strip())

m2 = EmailMessage()
m2.set_content('body')
m2.add_attachment(b'\xff\x00\xfe', maintype='application',
                  subtype='octet-stream', filename='x.bin')
print(m2.get_content_type(), [p.get_content_type() for p in m2.iter_attachments()])
att = list(m2.iter_attachments())[0]
print(att.get_filename(), repr(att.get_payload(decode=True)))
```

输出：

```text
multipart/alternative ['text/plain', 'text/html']
body
<p>hi</p>
multipart/mixed ['application/octet-stream']
x.bin b'\xff\x00\xfe'
```

说明：`add_attachment` 的 `bytes` 路径直接进行 Base64 编码，能够保真二进制；若改用 `MIMEApplication`/`MIMEImage` 传入原始二进制，含 0x80 以上字节时会因 `set_payload(bytes)` 的 `surrogateescape` 近似而损坏，见 §5。

### 3.3 解析：`Parser` / `BytesParser` / `FeedParser` / `policy.default`

```python
from email.parser import Parser, BytesParser, FeedParser
from email.policy import default

raw = 'Subject: simple\r\nFrom: x@y\r\n\r\nbody text\r\n'
p = Parser().parsestr(raw)
print(p['Subject'], repr(p.get_payload()))

raw2 = ('Subject: multi\r\nMIME-Version: 1.0\r\n'
        'Content-Type: multipart/mixed; boundary="BOUND"\r\n\r\n'
        '--BOUND\r\nContent-Type: text/plain\r\n\r\npart-one\r\n'
        '--BOUND\r\nContent-Type: text/plain\r\n\r\npart-two\r\n'
        '--BOUND--\r\n')
mp = Parser(policy=default).parsestr(raw2)
print(mp.is_multipart(), mp.get_content_type(), mp.get_boundary())
print(mp.get_payload(0).get_content().strip())
print(mp.get_payload(1).get_content().strip())

bp = BytesParser().parsebytes(raw.encode())
print(bp['Subject'], repr(bp.get_payload()))

fp = FeedParser()
fp.feed('Subject: fed\r\n\r\nbo')
fp.feed('dy')
fm = fp.close()
print(fm['Subject'], repr(fm.get_payload()))
```

输出：

```text
simple 'body text\r\n'
True multipart/mixed BOUND
part-one
part-two
simple 'body text\r\n'
fed 'body'
```

- `Parser()` 默认返回 `Message`，适合兼容 5.1 的 `get_payload()` 用法；`Parser(policy=default)` 返回 `EmailMessage`，才能对子部件调用 `get_content()` / `get_body()`。
- `BytesParser().parsebytes(raw.encode())` 对纯 ASCII 原始报文可用；原始 8bit 非 ASCII 字节受 `surrogateescape` 近似影响，见 §5。

### 3.4 `email.utils`、`email.header` 与 `HeaderRegistry`

```python
import email.utils
from email.header import decode_header, make_header
from email.headerregistry import HeaderRegistry, Address

print(email.utils.formatdate(0, usegmt=True))
print(email.utils.parsedate('Mon, 20 Nov 1995 19:12:08 -0500'))
print(email.utils.parseaddr('A B <a@b>'))
print(email.utils.getaddresses(['a@b', 'C <c@d>']))
print(email.utils.parsedate_to_datetime('Mon, 20 Nov 1995 19:12:08 -0500'))

dh = decode_header('=?utf-8?b?5L2g5aW9?=')
print(dh)
print(str(make_header(dh)))

reg = HeaderRegistry()
h = reg('Content-Type', 'text/plain; charset=utf-8')
print(type(h).__name__, h.params['charset'])
print(str(Address(display_name='A', username='a', domain='b')))
```

输出：

```text
Thu, 01 Jan 1970 00:00:00 GMT
(1995, 11, 20, 19, 12, 8, 0, 1, -1)
('A B', 'a@b')
[('', 'a@b'), ('C', 'c@d')]
1995-11-20 19:12:08-05:00
[(b'\xe4\xbd\xa0\xe5\xa5\xbd', 'utf-8')]
你好
_ContentTypeHeader utf-8
A <a@b>
```

### 3.5 传统 MIME 类与非 ASCII 文本/二进制

```python
from email.mime.text import MIMEText
from email.mime.multipart import MIMEMultipart
from email.message import EmailMessage

t = MIMEText('plain text', 'plain', 'utf-8')
print(t.get_content_type(), t.get_payload())
mp = MIMEMultipart()
mp['Subject'] = 'mix'
mp.attach(t)
print(mp.is_multipart(), len(mp.get_payload()))

m = EmailMessage()
m.set_content('你好', charset='utf-8', cte='base64')
print(m['Content-Transfer-Encoding'], repr(m.get_payload()))
```

输出：

```text
text/plain cGxhaW4gdGV4dA==
True 1
base64 '5L2g5aW9Cg==\n'
```

- `MIMEText('plain text', 'plain', 'utf-8')` 使用 Base64 编码 ASCII 文本，输出 `cGxhaW4gdGV4dA==`；中文文本同样由 `MIMEText` 正常编码。
- `EmailMessage.set_content('你好')` 必须显式指定 `cte='base64'` 或 `cte='quoted-printable'`（或使用 `policy.clone(cte_type='7bit')`）；默认 `8bit` 会因 `surrogateescape` 近似而损坏非 ASCII 文本。

---

## 4. 构建、部署与测试

- **无需编译**：`email` 是纯脚本包，随标准库复制/编译为 `build/Lib/email/*.pyl`（或 `.plc`）。
- **运行依赖**：
  - 仅使用消息模型/解析/头部工具时，不依赖额外 `.pil`；
  - 使用 `MIMEApplication`/`MIMEText`/`encoders` 等 Base64/Quoted-Printable 路径时，会间接使用 `base64`/`quopri` 等脚本模块，其中 `base64` 需要 `build/Lib/_base64.pil`。
- **embed 边界**：`tools/embed_stdlib.py` 的 `PACKAGES` 当前不包含 `email`，embed 单文件构建不内嵌 `email/`；需要在 embed 构建中使用时，请随程序提供 `Lib/email/`（或把 `email` 加入嵌入清单），并保留所需的外置 `.pil`（如 `_base64.pil`）。详见[嵌入指南](../嵌入指南.md)。
- **回归测试**：

```bat
build\pylua.exe tests\suite\551_email.pyl
build\pylua.exe tests\suite\698_stdlib_p0_fixes.pyl
build\pylua.exe tests\suite\699_stdlib_p1_fixes.pyl
build\pylua.exe tests\suite\700_stdlib_round3.pyl
build\pylua.exe tests\suite\763_audit_low_misc.pyl
build\pylua.exe tests\suite\773_audit_unittest_email.pyl
build\pylua.exe tests\suite\797_audit_stdlib_linear.pyl
build\pylua.exe tests\suite\906_perf_round_20261225.pyl
```

  其中 `551_email.pyl` 覆盖常用解析/生成/策略/MIME/utils/header；`698` 覆盖零参 defect；`699` 覆盖 `MIMEText` 非 ASCII、`get_body`、`set_content(headers=...)`；`700` 覆盖 MIME 嵌套深度保护；`763` 覆盖 `MIMEImage` pbm/`encode_q`；`773` 覆盖 `DecodedGenerator`/`HeaderRegistry`；`797` 覆盖 `quoprimime` 线性性能；`906` 覆盖 `parseaddr` 快路径。

---

## 5. 限制与注意事项

1. **非 ASCII/二进制保真度**：
   - `BytesParser` / `BytesFeedParser` 和 `Message.set_payload(bytes)` 依赖 `surrogateescape`，本仓将其近似为 `replace`；原始 8bit 字节、未按传输编码包装的 UTF-8 字节会变成替换字符/`?`，**二进制附件不能保真**。
   - `EmailMessage.set_content('非 ASCII 文本')` 默认策略 `cte_type='8bit'` 会走 8bit 路径并损坏文本；请显式 `cte='base64'` / `cte='quoted-printable'`，或 `policy.clone(cte_type='7bit')`，或使用 `MIMEText`。
   - `EmailMessage.add_attachment(bytes, maintype=..., subtype=..., filename=...)` 直接 Base64 编码，实测可保留任意字节；`MIMEApplication` / `MIMEImage` / `MIMEAudio` 通过 `set_payload(bytes)` 保存原始数据，含 0x80 以上字节时会损坏。二进制附件优先用 `EmailMessage.add_attachment`，或自行 Base64 编码后再构造 MIME 部件。
2. **`policy.default` 是精简策略**：`header_factory` 返回轻量对象，普通 `msg['Subject']` 返回 `str`，不是结构化 Header；`headerregistry` 模块本身可用，但默认策略未接入。`policy.default` 生成 `EmailMessage`；`policy.compat32` 生成 `Message`，后者没有 `get_content`/`set_content`。需要结构化头部时请显式使用 `HeaderRegistry`，不要依赖 `msg['From']` 的属性。
3. **解析深度保护**：`FeedParser` 对 MIME 嵌套深度超过 500 层抛 `errors.MessageParseError`，这是为防止本 VM 递归生成器链栈溢出而加入的硬限制，不是 CPython 的默认行为。
4. **字节解析限制**：`BytesParser` / `BytesFeedParser` 以 ASCII + `surrogateescape` 解码；虽然 Base64/Quoted-Printable 正文（ASCII）能正常还原为 `bytes`，但原始 8bit 邮件不能保证字节级一致。解析不受信任邮件时请限制大小/嵌套深度并做好异常处理。
5. **头部/参数解析偏差**：`email.headerregistry` 基础接口可用，但不要假设覆盖 CPython 全部 RFC 5322 校验细节；`email.utils.decode_params` / `collapse_rfc2231_value` 在复杂非 ASCII 参数上受 `raw-unicode-escape` 近似 latin-1 影响，生产使用前应实测。`email.header.Header` 的折叠输出可能与 CPython 的换行位置略有不同，但编码字与解码结果可用。
6. **没有邮件传输层**：`email` 不负责 SMTP/IMAP 发送与收取；本仓未提供 `smtplib`/`imaplib`。构造好的消息可 `as_string()` / `as_bytes()` 后交给外部传输层。
7. **`Message` 与 `EmailMessage` 的方法差异**：`get_content()` / `set_content()` / `get_body()` / `iter_attachments()` / `add_attachment()` 属于 `EmailMessage`（`MIMEPart`）接口；`Message`（`compat32`）只提供传统 `get_payload()` / `set_payload()` 等。`MIMEText` / `MIMEMultipart` 默认使用 `compat32`，除非显式传 `policy=`。
8. **全局注册表**：`email.charset.CHARSETS` / `ALIASES` / `CODEC_MAP` 等是模块级可变状态；每个 VM 有独立模块表，但同一 VM 内的修改会影响后续 `Charset` 行为。多 VM 线程请各自设置。
9. **性能**：全部为纯脚本实现，解析/生成大邮件或高频 MIME 操作时性能低于 CPython 的 C 加速路径；`quoprimime` 等已做线性化优化，但仍应避免在热循环中反复构造/序列化大消息。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [base64 模块](base64.md)
- [codecs 模块](codecs.md)
- [http 模块](http.md)
- [子模块文档索引](README.md)

# html 模块使用说明及示例

> 模块名：`html`（纯脚本标准库包 `stdlib/html/`，含 `html.escape` / `html.unescape`、`html.entities`、`html.parser`）
> 接口基线：CPython 3.15.2 `html` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 依赖：纯脚本实现，无 `html` 专属 `.pil`；`html.parser` 依赖 `_markupbase`
> 回归用例：`tests/suite/554_http_client.pyl`、`699_stdlib_p1_fixes.pyl`、`906_perf_round_20261225.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)、[http 模块](http.md)、[urllib 模块](urllib.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码
  ├─ html.escape / html.unescape     字符串级 HTML 特殊字符转义与字符引用反转义
  ├─ html.entities                    HTML5 命名实体表、名称/码点映射表
  └─ html.parser.HTMLParser           事件驱动的 HTML/XHTML 词法解析器
        ▼
stdlib/html/__init__.pyl / entities.pyl / parser.pyl（纯脚本实现）
  ├─ _markupbase（ParserBase 位置/更新逻辑）
  └─ html.entities.html5（HTML5 命名实体表）
```

- **纯脚本工具包**：`html` 没有对应的 C++ 原生模块；`escape`/`unescape`、实体表和 `HTMLParser` 均在 `.pyl` 中实现。
- **两类能力**：
  - **字符串转义/反转义**：`html.escape()` 把 `& < >`（以及可选的引号）转成 HTML 安全序列；`html.unescape()` 按 HTML5 规则把命名/十进制/十六进制字符引用还原为 Unicode。
  - **事件驱动解析**：`html.parser.HTMLParser` 是增量式词法解析器，通过回调 `handle_starttag` / `handle_endtag` / `handle_data` 等把标签、属性、文本、注释、声明和字符引用交给调用方；它**不构建 DOM 树**，也不实现浏览器级 HTML5 树构建算法。
- **无 DOM/序列化/清洗**：本模块不提供 DOM API、HTML 文档树、CSS 选择器、HTML 序列化器或 HTML 清洗（sanitize）器；需要这些能力时请在 `HTMLParser` 事件之上自行构建，或使用专门库。
- **状态与线程**：`html.entities` 的字典是当前 VM 模块表中的普通可变对象；`HTMLParser` 实例保存增量解析状态（`rawdata`、`lasttag`、CDATA 模式等），不可跨 VM 线程共享；不同 VM 线程应各自创建解析器实例。
- **部署形态**：`html` 是纯脚本包，位于 `build/Lib/html/`；`tools/embed_stdlib.py` 的 `PACKAGES` 当前不包含 `html`，embed 单文件构建不内嵌该包，使用时需随程序提供 `Lib/html/`（或自行加入嵌入清单）。

### 1.2 能力边界

- **已支持**：
  - `html.escape(s, quote=True)` / `html.unescape(s)`；
  - `html.entities.html5`、`name2codepoint`、`codepoint2name`、`entitydefs`；
  - `HTMLParser` 的增量 `feed()`/`close()`/`reset()`、`getpos()`、`get_starttag_text()`、`convert_charrefs`、`scripting`、`set_cdata_mode()`/`clear_cdata_mode()`；
  - 开始/结束/自闭合标签、属性解析与属性值实体反转义、文本数据、注释、`<!DOCTYPE>` 声明、处理指令、字符引用/实体引用回调；
  - `script`/`style` 等 rawtext 元素、`textarea`/`title` RCDATA 元素、`plaintext` 的 CDATA 模式处理。
- **不提供**：DOM/ElementTree 风格的 HTML 树、HTML5 完整树构建与浏览器错误恢复、HTML 序列化、HTML 清洗/白名单过滤、CSS 选择器、JavaScript 执行、HTML 表单提交等。
- **解析器定位**：`HTMLParser` 是宽松的词法解析器，遇到不完整或畸形输入通常不会抛异常，而是把可识别部分作为标签/数据/注释回调，剩余部分留到 `close()` 或作为数据处理；不要把它当作严格校验器。

---

## 2. 接口

### 2.1 `html.escape` / `html.unescape`

| 接口 | 说明 |
|---|---|
| `escape(s, quote=True)` | 把 `&`、`<`、`>` 分别替换为 `&amp;`、`&lt;`、`&gt;`；`quote=True`（默认）时再把 `"` → `&quot;`、`'` → `&#x27;`；`quote=False` 只替换前三个字符 |
| `unescape(s)` | 按 HTML5 规则还原命名/十进制/十六进制字符引用（`&amp;`、`&#65;`、`&#x42;` 等）；支持省略分号的引用、最长命名匹配、非法码点按 HTML5 规则替换或忽略 |

- `escape` 输入为 `str`，返回 `str`；使用单遍 `str.translate` 映射，不转义非 ASCII 字符，也不改变其他字符。
- `escape` 不转义 `/`、反引号等；单引号固定输出 `&#x27;`（不是 `&#39;`）。
- `unescape` 的 HTML5 规则要点：
  - 命名引用优先在 `html.entities.html5` 中做最长匹配（例如 `&notit;` → `¬` + `it;`）；未识别的 `&unknown;` 原样保留；
  - 数字引用支持十进制 `&#65;` 与十六进制 `&#x42;`/`&#X42;`，分号可省略；
  - `&#0;` → U+FFFD（`�`）；HTML5 的 `0x80`–`0x9F` 映射（如 `&#x80;` → `€`）；代理区 `0xD800`–`0xDFFF` 或 `> 0x10FFFF` → U+FFFD；其他非法码点按 `_invalid_codepoints` 规则忽略/替换。
- `unescape` 输入为 `str`，返回 `str`；不含 `&` 时直接返回原串；实现含 ASCII 快路径。

### 2.2 `html.entities`

| 表 | 说明 |
|---|---|
| `html5` | HTML5 命名实体表：键为实体名（带分号形式如 `'amp;'`，也包含历史无分号形式如 `'amp'`），值为对应 Unicode 字符串；当前构建实测 `len(html5) == 2231` |
| `name2codepoint` | 传统 HTML 4 名称 → 码点整数映射（如 `'amp': 38`） |
| `codepoint2name` | 码点整数 → 传统名称映射（如 `38: 'amp'`） |
| `entitydefs` | 传统名称 → 字符映射（如 `'amp': '&'`） |

- 四张表均为模块级普通 `dict`，由 `html.unescape` 与 `HTMLParser` 使用；同一 VM 内修改会影响后续解析行为，通常只读使用。
- `html.entities` 没有 `__all__` 限制；直接 `import html.entities` 使用上述名称。大表在导入时一次性构建，首次导入有一定初始化成本。

### 2.3 `html.parser.HTMLParser`

```python
HTMLParser(*, convert_charrefs=True, scripting=False)
```

- 继承 `_markupbase.ParserBase`；实例保存增量解析状态，支持 `feed()` 分块输入和 `close()` 收尾。

#### 构造参数与属性

| 名称 | 说明 |
|---|---|
| `convert_charrefs=True` | 为真时，普通文本中的字符引用由解析器自动 `unescape` 后通过 `handle_data()` 交付；此时不调用 `handle_entityref()`/`handle_charref()`。为假时分别回调 `handle_entityref(name)`/`handle_charref(name)` |
| `scripting=False` | 为假时 `<noscript>` 内容按普通 HTML 解析；为真时 `<noscript>` 内容作为原始文本交付 `handle_data()` |
| `lasttag` | 最近解析的开始/自闭合标签名（小写）；初始为 `'???'` |
| `rawdata` | 尚未处理完的原始输入缓冲（增量解析内部状态） |
| `cdata_elem` | 当前 CDATA/rawtext/RCDATA 元素名；无则为 `None` |
| `CDATA_CONTENT_ELEMENTS` | `('script', 'style', 'xmp', 'iframe', 'noembed', 'noframes')`，这些元素内容按原始文本处理 |
| `RCDATA_CONTENT_ELEMENTS` | `('textarea', 'title')`，内容按 RCDATA 处理（字符引用会转换，标签不解析） |

#### 方法

| 方法 | 说明 |
|---|---|
| `feed(data)` | 增量喂入 `str`；内部按阈值缓冲未完成标签/字符引用，避免每次重复扫描长缓冲 |
| `close()` | 处理缓冲与 EOF；解析结束应调用 |
| `reset()` | 重置解析器状态，丢弃未处理数据；`convert_charrefs`/`scripting` 保留 |
| `getpos()` | 返回当前解析位置 `(line, column)`（1-based 行号、0-based 列号） |
| `get_starttag_text()` | 返回最近一次开始标签的完整源码文本（如 `'<br/>'`），未解析到则为 `None` |
| `set_cdata_mode(elem, *, escapable=False)` | 进入指定元素的 CDATA/rawtext 模式；`escapable=True` 时仍处理字符引用（RCDATA）；可在自定义 `handle_starttag` 中调用 |
| `clear_cdata_mode()` | 退出 CDATA/rawtext 模式，恢复普通解析 |
| `_set_support_cdata(flag=True)` | 控制是否识别 `<![CDATA[...]]>` 声明（内部/扩展用；默认开启） |

#### 可覆盖回调

| 回调 | 触发时机/参数 |
|---|---|
| `handle_starttag(tag, attrs)` | 开始标签；`tag` 小写；`attrs` 为 `[(name, value), ...]`，属性名小写，带引号/无引号值去引号，属性值中的字符引用会反转义；无值属性 `value` 为 `None` |
| `handle_startendtag(tag, attrs)` | 自闭合形式 `<tag .../>`；默认实现依次调用 `handle_starttag(tag, attrs)` 与 `handle_endtag(tag)` |
| `handle_endtag(tag)` | 结束标签；`tag` 小写 |
| `handle_data(data)` | 文本数据（可能分块）；`convert_charrefs=True` 且当前可转义时已反转义 |
| `handle_entityref(name)` | 命名实体引用 `&name;`（`convert_charrefs=False` 时；`name` 不含 `&`/`;`） |
| `handle_charref(name)` | 数字字符引用 `&#...;`/`&#x...;`（`convert_charrefs=False` 时；`name` 不含 `&#`/`;`） |
| `handle_comment(data)` | 注释 `<!-- ... -->` 的内部文本 |
| `handle_decl(decl)` | `<!DOCTYPE ...>` 声明；`decl` 不含 `<!` 与 `>`，如 `'DOCTYPE html'` |
| `handle_pi(data)` | 处理指令 `<?...>`；`data` 不含 `<?` 与 `>` |
| `unknown_decl(data)` | 未识别声明（如 CDATA 声明） |

- 标签名和属性名统一转小写；属性按出现顺序追加，重复属性会全部保留在 `attrs` 列表中。
- 自闭合标签与普通开始标签区分：`<br/>` 走 `handle_startendtag`；`<br>` 走 `handle_starttag`。
- `script`/`style`/`xmp`/`iframe`/`noembed`/`noframes`/`plaintext` 内容不会被当作普通标签解析；`textarea`/`title` 作为 RCDATA 处理字符引用但不解析标签；`scripting=True` 时 `noscript` 也作为原始文本。
- `HTMLParser` 不校验标签嵌套/闭合，不自动补全或修正树结构；事件顺序完全按输入词法顺序。

---

## 3. 示例

### 3.1 `html.escape` / `html.unescape`

```python
import html

print(html.escape('<a href="x&y">\'</a>'))
print(html.escape('<a href="x&y">\'</a>', quote=False))
print(html.unescape('&lt;&#65;&#x42;&amp;'))
print(html.unescape('&lt;x&gt;&#65;'))
print(repr(html.unescape('&notit; &amp &unknown; &#0; &#x80; &#x110000; &#xD800;')))
print(html.escape('你好 & < >'))
```

输出：

```text
&lt;a href=&quot;x&amp;y&quot;&gt;&#x27;&lt;/a&gt;
&lt;a href="x&amp;y"&gt;'&lt;/a&gt;
<AB&
<x>A
'¬it; & &unknown; � € � �'
你好 &amp; &lt; &gt;
```

说明：`&notit;` 按 HTML5 最长匹配解析为 `¬` + `it;`；`&#0;`、超范围码点和代理区码点转为替换字符 `�`；`&#x80;` 按 HTML5 映射为 `€`；未知命名引用 `&unknown;` 原样保留。

### 3.2 `html.entities` 表查询

```python
import html.entities

print(len(html.entities.html5),
      html.entities.html5['amp;'],
      html.entities.name2codepoint['amp'],
      html.entities.codepoint2name[38],
      html.entities.entitydefs['amp'])
```

输出（当前构建）：

```text
2231 & 38 amp &
```

- `html5` 同时包含带分号与历史无分号形式（如 `'amp;'` 和 `'amp'` 都映射到 `'&'`）；`html.unescape` 使用它做命名引用最长匹配。
- `name2codepoint` / `codepoint2name` / `entitydefs` 是传统 HTML 4 映射表，与 HTML5 表并存。

### 3.3 `HTMLParser` 事件回调

```python
import html.parser

class P(html.parser.HTMLParser):
    def __init__(self, **kw):
        html.parser.HTMLParser.__init__(self, **kw)
        self.events = []

    def handle_starttag(self, tag, attrs):
        self.events.append(('start', tag, attrs))

    def handle_startendtag(self, tag, attrs):
        self.events.append(('startend', tag, attrs))

    def handle_endtag(self, tag):
        self.events.append(('end', tag))

    def handle_data(self, data):
        self.events.append(('data', data))

    def handle_comment(self, data):
        self.events.append(('comment', data))

    def handle_decl(self, decl):
        self.events.append(('decl', decl))

    def handle_pi(self, data):
        self.events.append(('pi', data))

p = P()
p.feed('<p class="x" data-y=\'a&amp;b\'>hi &amp; &#65;<br/>')
p.feed('<!-- c --><?pi?><!DOCTYPE html></p>')
p.close()
print(p.events)
print('lasttag', p.lasttag, 'starttext', p.get_starttag_text(), 'pos', p.getpos())
```

输出：

```text
[('start', 'p', [('class', 'x'), ('data-y', 'a&b')]), ('data', 'hi & A'), ('startend', 'br', []), ('comment', ' c '), ('pi', 'pi?'), ('decl', 'DOCTYPE html'), ('end', 'p')]
lasttag br starttext <br/> pos (1, 84)
```

- 属性值中的 `&amp;` 被反转义为 `&`；`convert_charrefs` 默认 `True`，文本中的 `&amp;`/`&#65;` 已合并进 `handle_data('hi & A')`。
- `<?pi?>` 的 `handle_pi` 参数为 `'pi?'`（`parse_pi()` 去掉 `<?` 与末尾 `>`，保留问号）；`<!DOCTYPE html>` 的 `handle_decl` 参数为 `'DOCTYPE html'`。
- `get_starttag_text()` 返回最近一次开始/自闭合标签的完整源码（这里是 `'<br/>'`）。

### 3.4 关闭字符引用转换与 rawtext/RCDATA/`noscript`

```python
import html.parser

class P(html.parser.HTMLParser):
    def __init__(self, **kw):
        html.parser.HTMLParser.__init__(self, **kw)
        self.events = []

    def handle_starttag(self, tag, attrs):
        self.events.append(('start', tag, attrs))

    def handle_endtag(self, tag):
        self.events.append(('end', tag))

    def handle_data(self, data):
        self.events.append(('data', data))

    def handle_entityref(self, name):
        self.events.append(('entity', name))

    def handle_charref(self, name):
        self.events.append(('char', name))

p = P(convert_charrefs=False)
p.feed('<p>a &amp; &#65; b</p>')
p.close()
print(p.events)

p2 = P()
p2.feed('<script>if (a < b) x = "&amp;";</script>'
        '<textarea>a &amp; b</textarea><title>t &amp;</title>')
p2.close()
print(p2.events)

p3 = P(scripting=True)
p3.feed('<noscript><b>x</b></noscript>')
p3.close()
print(p3.events)
```

输出：

```text
[('start', 'p', []), ('data', 'a '), ('entity', 'amp'), ('data', ' '), ('char', '65'), ('data', ' b'), ('end', 'p')]
[('start', 'script', []), ('data', 'if (a < b) x = "&amp;";'), ('end', 'script'), ('start', 'textarea', []), ('data', 'a & b'), ('end', 'textarea'), ('start', 'title', []), ('data', 't &'), ('end', 'title')]
[('start', 'noscript', []), ('data', '<b>x</b>'), ('end', 'noscript')]
```

- `convert_charrefs=False` 时，文本中的命名/数字引用分别进入 `handle_entityref`/`handle_charref`，不再自动合并进 `handle_data`；但**属性值中的引用仍会被反转义**（由 `_unescape_attrvalue` 处理）。
- `script`/`style` 等 rawtext 内容中的 `<` 与 `&amp;` 原样作为数据；`textarea`/`title` 作为 RCDATA，字符引用会转换但内部标签不解析；`scripting=True` 时 `noscript` 内容原样作为数据。

---

## 4. 构建、部署与测试

- **无需编译**：`html` 是纯脚本包，位于 `build/Lib/html/`（或 `.plc`）；不依赖外置 `.pil`。
- **embed 边界**：`tools/embed_stdlib.py` 的 `PACKAGES` 当前不包含 `html`，embed 单文件构建不内嵌 `html/`；需要时请随程序提供 `Lib/html/`（或把 `html` 加入嵌入清单）。详见[嵌入指南](../嵌入指南.md)。
- **回归测试**：

```bat
build\pylua.exe tests\suite\554_http_client.pyl
build\pylua.exe tests\suite\699_stdlib_p1_fixes.pyl
build\pylua.exe tests\suite\906_perf_round_20261225.pyl
```

  其中 `554` 覆盖 `html.escape`/`html.unescape` 基础行为；`699` 覆盖 `html.parser.HTMLParser` 开始标签回调；`906` 覆盖 `escape`/`unescape` 常用路径与性能回归。

---

## 5. 限制与注意事项

1. **仅字符串输入**：`html.escape`/`html.unescape` 面向 `str`；不要传入 `bytes` 期望自动解码。非 ASCII 字符不会被 `escape` 转义，输出编码由调用方决定（通常 UTF-8）。
2. **不是完整 HTML5 解析器**：`HTMLParser` 是事件驱动词法解析器，不构建 DOM、不做 HTML5 树构建/隐式闭合/插入模式切换、不校验嵌套、不报告语法异常；畸形输入会被宽松地拆成标签/数据/注释回调。需要 DOM/选择器/清洗时请使用专门库或自行基于回调构建。
3. **`convert_charrefs` 语义**：默认 `True` 时文本中的字符引用被合并到 `handle_data`，`handle_entityref`/`handle_charref` 不会因普通文本引用被调用；设为 `False` 才会逐引用回调。无论该参数如何，**属性值中的字符引用都会反转义**。`script`/`style` 等 rawtext 内容不会做字符引用转换（即使 `convert_charrefs=True`）；`textarea`/`title` RCDATA 会转换。
4. **`scripting` 与 `noscript`**：默认 `scripting=False`，`<noscript>` 内容按普通 HTML 解析；`scripting=True` 时内容作为原始文本交给 `handle_data`。需要模拟“启用脚本”的浏览器行为时显式传 `scripting=True`。
5. **CDATA 与自定义模式**：`script`/`style` 等元素自动进入 CDATA/rawtext 模式；`set_cdata_mode()`/`clear_cdata_mode()` 可用于自定义元素，但需自行保证在正确的 `handle_starttag`/`handle_endtag` 时机调用。`_set_support_cdata()` 是内部/扩展接口，默认开启 `<![CDATA[...]]>` 识别。
6. **实体表**：`html.entities.html5` 包含 HTML5 命名实体（当前构建 2231 项，含带/不带分号形式）；`name2codepoint`/`codepoint2name`/`entitydefs` 是传统 HTML 4 表。`unescape` 对未知命名引用原样保留，对非法数字引用按 HTML5 规则替换/忽略（如 `&#0;` → `�`、`&#x80;` → `€`）。
7. **实体表可变**：`html.entities` 的字典是模块级普通对象；修改会影响后续 `unescape`/`HTMLParser` 行为，多 VM 线程各自有独立模块表，但同一 VM 内应避免并发修改。
8. **性能**：`escape` 使用单遍 `translate`（ASCII 有快路径）；`unescape` 有 ASCII 快路径；`HTMLParser` 对未完成标签/引用做增量缓冲并按阈值重试，避免重复扫描长缓冲。大文档仍为纯脚本解析，性能低于 C 加速解析器。
9. **无内置 HTML 清洗**：`escape` 只做字符级转义，不能替代 HTML 白名单清洗；把用户输入插入属性/脚本/URL 上下文时仍需按上下文做相应校验和编码。
10. **embed 部署**：`html` 不在 embed `PACKAGES`，单文件 embed 不内嵌 `html/`；若 embed 程序需要 `html.escape`/`HTMLParser`，需随包提供 `Lib/html/` 或自行扩展嵌入清单。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [http 模块](http.md)
- [urllib 模块](urllib.md)
- [子模块文档索引](README.md)

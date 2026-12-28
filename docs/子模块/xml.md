# xml 模块使用说明及示例

> 模块名：`xml`（纯脚本标准库包 `stdlib/xml/`，含 `etree` / `dom` / `parsers` / `utils`）
> 解析底座：外置原生插件 `pyexpat.pil`（`src/ext/expat/expat_core.cpp` + vendored Expat；公开 shim 为 `xml.parsers.expat`）
> 回归用例：`tests/suite/552_xml_etree.pyl`、`553_xml_minidom.pyl`、`627_expat_recursion.pyl`、`759_audit_ext1.pyl`、`619_ext_audit_fixes.pyl`、`697_audit08_perf.pyl`
> 相关：[expat 模块](expat.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码
  ├─ xml.etree.ElementTree / cElementTree / ElementPath / ElementInclude
  ├─ xml.dom.minidom / expatbuilder / xmlbuilder / domreg / NodeFilter
  ├─ xml.parsers.expat（脚本 shim）
  └─ xml.utils（is_valid_name / is_valid_text）
        ▼
stdlib/xml/...（纯脚本，按 CPython 3.15.2 接口移植/裁剪）
  │  ElementTree：纯脚本实现（无 _elementtree C 加速；尝试 import 失败后回退）
  │  minidom：DOM Level 1 + 部分 Level 2/3，默认经 expatbuilder 建树
  │  expat shim：ParserCreate / Parser / 处理器属性 / ExpatError / errors / model
  ▼
build/Lib/pyexpat.pil（外置原生插件，ABI v12）
  │  src/ext/expat/expat_core.cpp + vendored third_party/expat
  │  仅提供 new_parser() 与不透明 parser 对象；回调表按次 Parse 传入
  ▼
vendored Expat（xcs / xmlparse / xmlrole / xmltok；MANIFEST.sha256 锁定）
```

- **纯脚本上层**：`xml.etree.ElementTree`、`xml.dom.minidom` 等均为脚本实现；没有 `_elementtree` 加速模块，也没有 `lxml` 兼容层。
- **唯一原生依赖**：`pyexpat.pil`（外置 `.pil`，源码 `src/ext/expat/expat_core.cpp`，vendored Expat 2.x）。`xml.parsers.expat` 是它的脚本 shim；`ElementTree` 的 `XMLParser` 与 `minidom` 的 `expatbuilder` 都通过 `xml.parsers.expat` 使用它。
- **未移植 SAX**：仓库没有 `xml.sax` / `xml.sax.handler`；因此 `xml.dom.pulldom`（`import xml.sax`）不可导入，`minidom.parse(..., parser=...)` / `parseString(..., parser=...)` 的 `parser` 分支（走 pulldom）也不可用；默认 `parser=None` 走 `expatbuilder` 路径正常。
- **状态归属**：DOM/Element 树对象是 VM 内普通 GC 对象，不可跨 VM 共享；解析器回调在调用它的 VM 线程执行；`ElementTree.register_namespace` 等模块级状态按 VM 的模块表隔离。不同 VM 线程请各自导入使用。
- **部署形态**：`pyexpat.pil` 是外置插件，`embed` 单文件构建不含它，`xml` 包本身也不在 `tools/embed_stdlib.py` 的 `PACKAGES` 名单中；embed 部署需外置 `xml/` 文件与 `pyexpat.pil`，或自行把 `xml` 加入 `PACKAGES` 并保留外置 `pyexpat.pil`。

### 1.2 能力边界

- 支持：`xml.etree.ElementTree` 解析/生成/命名空间/`iterparse`/`ElementPath` 子集/`indent`/`canonicalize`/`ElementInclude`；`xml.dom.minidom` 解析/生成/查询/命名空间/DOM 操作；`xml.parsers.expat` 事件驱动解析；`xml.utils` 名称/文本合法性检查。
- 不支持/不可用：`xml.sax`、`xml.dom.pulldom`、`_elementtree` C 加速、`lxml`；`minidom` 的 `parser=` 参数路径；Expat 的部分高级能力见 [expat 模块](expat.md) §5。
- `xml.etree.ElementTree` 为纯脚本实现，性能低于 CPython 的 `_elementtree` 加速器；大文档/高频解析应关注性能并复用 `XMLParser`/`iterparse`。

---

## 2. 接口

### 2.1 包与模块清单

| 模块 | 说明 |
|---|---|
| `xml.etree.ElementTree` | 主 XML 树 API：`Element`/`ElementTree`/`XMLParser`/`TreeBuilder`/`iterparse`/`tostring` 等 |
| `xml.etree.cElementTree` | 兼容别名：`from xml.etree.ElementTree import *` |
| `xml.etree.ElementPath` | ElementTree 的受限 XPath 引擎（由 `find`/`findall`/`iterfind` 内部调用） |
| `xml.etree.ElementInclude` | 受限 XInclude 展开（`include`/`default_loader`/`FatalIncludeError`/`LimitedRecursiveIncludeError`） |
| `xml.dom` | DOM 常量/异常（`Node` 节点类型常量、`DOMException` 及子类、`XML_NAMESPACE` 等） |
| `xml.dom.minidom` | 轻量 DOM 实现（`parse`/`parseString`/`Document`/`Element`/`Text`/`Attr` 等） |
| `xml.dom.expatbuilder` | 基于 expat 的 DOM builder（`parse`/`parseString`/`parseFragment` 等；minidom 默认路径使用） |
| `xml.dom.xmlbuilder` | DOM Level 3 Load/Save 部分形状（`DOMBuilder`/`DOMInputSource`/`DOMEntityResolver`/`DOMImplementationLS` 等） |
| `xml.dom.domreg` | DOM 实现注册表（`getDOMImplementation`/`registerDOMImplementation`） |
| `xml.dom.NodeFilter` | DOM `NodeFilter` 常量 |
| `xml.dom.minicompat` | `NodeList`/`EmptyNodeList`/`defproperty` 兼容辅助 |
| `xml.dom.pulldom` | **不可用**：依赖未移植的 `xml.sax`，导入即 `ImportError` |
| `xml.parsers.expat` | Expat 公开 API shim（`ParserCreate`/`Parser`/`ExpatError`/`errors`/`model` 等） |
| `xml.parsers.expat.errors` / `xml.parsers.expat.model` | shim 注册的子模块（`from xml.parsers.expat import errors, model`） |
| `xml.utils` | `is_valid_name(name)` / `is_valid_text(data)`（XML 1.0 名称/字符合法性） |
| `xml.sax` | **未提供**（无 `xml/sax` 目录） |

### 2.2 `xml.etree.ElementTree`

#### 模块级函数/类

| 接口 | 说明 |
|---|---|
| `fromstring(text, parser=None)` / `XML(text, parser=None)` | 从字符串/字节解析，返回根 `Element`；`fromstring` 是 `XML` 的别名 |
| `fromstringlist(sequence, parser=None)` | 从字符串/字节片段序列解析，返回根 `Element` |
| `parse(source, parser=None)` | 解析文件名或文件对象（`read`），返回 `ElementTree` |
| `iterparse(source, events=None, parser=None)` | 增量解析，产出 `(event, elem)`；事件支持 `start`、`end`、`start-ns`、`end-ns`（默认 `end`）；迭代器有 `.root`、`.close()` |
| `tostring(element, encoding=None, method=None, *, xml_declaration=None, default_namespace=None, short_empty_elements=True)` | 序列化；`encoding=None` 返回 `bytes`（默认 US-ASCII），`encoding='unicode'` 返回 `str`；`method` 支持 `xml`/`html`/`text`/`c14n` |
| `tostringlist(element, ...)` | 返回序列化片段列表（参数同 `tostring`） |
| `dump(elem)` | 调试输出到 `sys.stdout`（`Element` 或 `ElementTree`） |
| `indent(tree, space="  ", level=0)` | 原地给树加缩进/换行（`Element` 或 `ElementTree`） |
| `iselement(element)` | 是否有 `tag` 属性 |
| `SubElement(parent, tag, attrib={}, **extra)` | 创建子元素并追加到 `parent` |
| `Comment(text=None)` / `ProcessingInstruction(target, text=None)` / `PI` | 注释/处理指令节点工厂 |
| `QName(text_or_uri, tag=None)` | 限定名包装（`{uri}local`）；支持与字符串比较 |
| `register_namespace(prefix, uri)` | 注册序列化时的命名空间前缀（模块级表；非法前缀/保留前缀抛 `ValueError`） |
| `XMLID(text, parser=None)` | 解析并返回 `(root, {id: element})` |
| `canonicalize(xml_data=None, *, out=None, from_file=None, **options)` | C14N 规范化输出（返回 `str` 或写入 `out`） |
| `C14NWriterTarget(write, **options)` | 配合 `XMLParser`/`TreeBuilder` 做 C14N 流式输出 |
| `TreeBuilder(element_factory=None, *, comment_factory=None, pi_factory=None, insert_comments=False, insert_pis=False)` | 通用元素树 builder |
| `XMLParser(*, target=None, encoding=None)` | 基于 `xml.parsers.expat` 的 `feed`/`close`/`flush` 解析器；`target` 默认 `TreeBuilder()` |
| `XMLPullParser(events=None, *, _parser=None)` | 拉取式解析器：`feed`/`close`/`read_events`/`flush` |
| `ParseError(SyntaxError)` | 解析错误；带 `code` 与 `position`（`(line, column)`） |

#### `Element` 对象

- 字段：`tag`、`attrib`（`dict`）、`text`、`tail`；子元素存于内部序列。
- 容器协议：`len(e)`、迭代 `for child in e`、`e[i]` / 切片 / `e[i] = ...` / `del e[i]`、`append`、`extend`、`insert`、`remove`（按身份移除，找不到抛 `ValueError`）。
- 查询：`find(path, namespaces=None)`、`findtext(path, default=None, namespaces=None)`、`findall(path, namespaces=None)`、`iterfind(path, namespaces=None)`。
- 属性：`get(key, default=None)`、`set(key, value)`、`keys()`、`items()`。
- 遍历：`iter(tag=None)`（文档序，`tag='*'` 等价全部）、`itertext()`（按文档序产出所有文本/tail）。
- 其他：`clear()`（清空子元素/属性/text/tail）、`makeelement(tag, attrib)`、`copy.copy(e)`；`bool(e)` 会发 `DeprecationWarning` 并返回 `len(e) != 0`。

#### `ElementTree` 对象

- `ElementTree(element=None, file=None)`；`getroot()`；`parse(source, parser=None)`（返回根元素并设置 `_root`）。
- `iter(tag=None)`、`find`/`findtext`/`findall`/`iterfind`（委托根元素）。
- `write(file_or_filename, encoding=None, xml_declaration=None, default_namespace=None, method=None, *, short_empty_elements=True)`：
  - `encoding` 缺省为 US-ASCII（`method='c14n'` 时为 UTF-8）；`encoding='unicode'` 写文本流/返回文本；
  - `xml_declaration=None` 时在非 UTF-8/US-ASCII 且非 unicode 编码下自动加 XML 声明；
  - `method` 支持 `xml`（默认）、`html`、`text`、`c14n`；
  - `short_empty_elements=False` 时空元素输出 `<e></e>`，默认输出 `<e />`。
- `write_c14n(file)`：等价 `write(file, method="c14n")`。

#### 命名空间

- 解析后标签/属性名以 `{uri}local` 表示（如 `{urn:d}root`）；`find`/`findall` 可用 `{uri}tag` 或 `namespaces={'p': 'urn:p'}` + `p:tag`。
- `tostring`/`write` 自动为未注册命名空间生成 `ns0`/`ns1` 前缀并写 `xmlns` 声明；`register_namespace('p', 'urn:p')` 可指定前缀；`default_namespace` 用于默认命名空间输出。
- `QName` 可用于属性/标签值，确保输出时按命名空间规则处理。

#### `ElementPath` 受限 XPath

支持语法（与 CPython ElementPath 对齐的常用子集）：

- 路径：`tag`、`*`、`.`、`..`、`//tag`、`//*`、`{uri}tag`、`{}*`、`{*}tag`、`{uri}*`、`{*}*`、`a/b/c`；
- 谓词：`[@attr]`、`[@attr='v']`、`[@attr!='v']`、`[tag]`、`[.='v']`、`[tag='v']`、`[n]`（位置）、`[last()]`、`[last()-n]`；
- 命名空间前缀通过 `namespaces` 映射解析；未定义前缀抛 `SyntaxError`。

不支持任意 XPath 函数/轴/算术表达式等完整 XPath；复杂查询请在 Python 层遍历/过滤。

#### `ElementInclude`

- `include(elem, loader=None, base_url=None, max_depth=6)`：展开 `{http://www.w3.org/2001/XInclude}include`；默认 `default_loader` 读取本地文件（`parse='xml'` 用 `ElementTree.parse`，`parse='text'` 读文本）；
- 默认递归深度上限 6（`DEFAULT_MAX_INCLUSION_DEPTH`），超限抛 `LimitedRecursiveIncludeError`，格式/加载失败抛 `FatalIncludeError`；`max_depth=None` 关闭限制，负数抛 `ValueError`。

### 2.3 `xml.dom.minidom` 与 DOM

#### 解析与创建

- `minidom.parse(file, parser=None, bufsize=None)`：默认 `parser=None` 走 `expatbuilder.parse(file)`（支持文件名或文件对象）；返回 `Document`。
- `minidom.parseString(string, parser=None)`：默认走 `expatbuilder.parseString(string)`（支持 `str`/`bytes`）；返回 `Document`。
- `minidom.getDOMImplementation(features=None)`：返回 `Document.implementation`；`features` 不满足时返回 `None`。
- `minidom.Document()`：手工创建文档；常用创建方法：`createElement`、`createElementNS`、`createTextNode`、`createComment`、`createCDATASection`、`createProcessingInstruction`、`createAttribute`、`createAttributeNS`、`createDocumentFragment`。

> `parser=` 分支会导入 `xml.dom.pulldom`，而 pulldom 依赖未移植的 `xml.sax`；当前调用该分支会失败（实测 `AttributeError`，根因是 pulldom 不可导入）。使用默认 `parser=None` 即可。

#### 常用对象/方法

- `Document`：`documentElement`、`getElementsByTagName(name)`、`getElementsByTagNameNS(uri, local)`、`getElementById(id)`、`importNode(node, deep)`、`cloneNode(deep)`、`writexml(...)`、`toxml()`、`toprettyxml(indent="\t", newl="\n", encoding=None)`。
- `Node`：`parentNode`、`childNodes`、`firstChild`、`lastChild`、`previousSibling`、`nextSibling`、`ownerDocument`、`appendChild`、`insertBefore`、`replaceChild`、`removeChild`、`cloneNode`、`normalize`、`hasChildNodes`、`nodeType`/`nodeName`/`nodeValue`、`toxml`/`toprettyxml`。
- `Element`：`tagName`、`localName`、`prefix`、`namespaceURI`、`attributes`、`getAttribute`/`setAttribute`/`removeAttribute`/`hasAttribute`、`getAttributeNS`/`setAttributeNS`/`removeAttributeNS`/`hasAttributeNS`、`getAttributeNode`/`setAttributeNode`/`removeAttributeNode`、`getElementsByTagName`/`NS`、`writexml`。
- 其它节点：`Attr`、`NamedNodeMap`、`Text`（`data`/`nodeValue`、`splitText`、`replaceWholeText`）、`Comment`、`CDATASection`、`DocumentFragment`、`ProcessingInstruction`、`DocumentType`、`Entity`、`Notation`、`DOMImplementation`、`TypeInfo`、`ElementInfo`。
- 序列化：`toxml(encoding=None, standalone=None)` 输出含 `<?xml version="1.0" ?>` 声明的 XML；`toprettyxml(indent="\t", newl="\n", encoding=None, standalone=None)` 做缩进换行；`encoding` 非 `None` 时返回 `bytes`，否则返回 `str`。
- DOM 常量/异常在 `xml.dom`：`Node.ELEMENT_NODE` 等节点类型、`INDEX_SIZE_ERR` 等错误码、`DOMException` 及 `HierarchyRequestErr`/`NotFoundErr`/`WrongDocumentErr` 等子类、`XML_NAMESPACE`/`XMLNS_NAMESPACE`/`XHTML_NAMESPACE`。
- 低层：`xml.dom.expatbuilder.parse`/`parseString`/`parseFragment`/`parseFragmentString`；`xml.dom.xmlbuilder` 提供 DOM Level 3 Load/Save 形状（`DOMBuilder`/`DOMInputSource`/`DOMEntityResolver`/`DOMImplementationLS` 等）；`xml.dom.domreg.getDOMImplementation`/`registerDOMImplementation`；`xml.dom.NodeFilter` 常量。

### 2.4 `xml.parsers.expat`（摘要）

完整接口、回调表、错误码/限制见 [expat 模块](expat.md)；要点：

- `ParserCreate(encoding=None, namespace_separator=None)` → `Parser`；`ExpatError`/`error`、`errors`（`XML_ERROR_*` 0–37）、`model`（DTD 内容模型常量）、`XML_PARAM_ENTITY_PARSING_*`。
- `Parser`：处理器属性（`StartElementHandler`、`EndElementHandler`、`CharacterDataHandler`、`ProcessingInstructionHandler`、`CommentHandler`、CDATA/命名空间/DOCTYPE/实体/记号/元素/属性声明、`DefaultHandler*`、`ExternalEntityRefHandler` 等）；`Parse(data, isfinal)`、`ParseFile(file)`、`SetParamEntityParsing(flag)`、`SetBase`/`GetBase`、`ExternalEntityParserCreate`；`ordered_attributes`/`specified_attributes`/`buffer_text`/`intern`/`namespace_prefixes`；`ErrorLineNumber`/`ErrorColumnNumber`/`ErrorByteIndex`/`ErrorCode`、`Current*`。
- `namespace_separator` 为单字符时启用命名空间：原生返回 `uri<sep>local`（例如分隔符 `}` → `urn:d}r`）；`ElementTree` 的 `_fixname` 再转为 `{uri}local`。
- `xml.parsers.expat` 依赖 `pyexpat.pil`；缺少插件时 `import xml.parsers.expat` 抛 `ImportError`，`ElementTree`/`minidom` 随之不可用。

### 2.5 `xml.utils`

- `is_valid_name(name)`：按 XML 1.0 `NameStartChar`/`NameChar` 规则判断元素/属性名（字符串匹配；非字符串可能抛 `TypeError`）。
- `is_valid_text(data)`：检查是否不含 XML 1.0 非法控制字符（`\x00-\x08`、`\x0B`、`\x0C`、`\x0E-\x1F`、`\uFFFE`、`\uFFFF`）。

---

## 3. 使用示例

> 以下示例在 `build/pylua.exe` 上运行验证；依赖 `build/Lib/pyexpat.pil` 与 `build/Lib/xml/` 存在。

### 3.1 `ElementTree` 解析、命名空间与生成

```python
from xml.etree import ElementTree as ET

raw = ('<root xmlns="urn:d" xmlns:p="urn:p">'
       '<p:a id="1">t</p:a><b><![CDATA[cd]]></b><!--c--><?pi data?></root>')
r = ET.fromstring(raw)
print(r.tag)
# => {urn:d}root
print([e.tag for e in r])
# => ['{urn:p}a', '{urn:d}b']
print(r[0].attrib)
# => {'id': '1'}
print(ET.tostring(r, encoding='unicode'))
# => <ns0:root xmlns:ns0="urn:d" xmlns:ns1="urn:p"><ns1:a id="1">t</ns1:a><ns0:b>cd</ns0:b></ns0:root>
print(ET.tostring(r))
# => b'<ns0:root xmlns:ns0="urn:d" xmlns:ns1="urn:p"><ns1:a id="1">t</ns1:a><ns0:b>cd</ns0:b></ns0:root>'
print(r.find('{urn:p}a').text)
# => t
print([e.tag for e in r.findall('.//{urn:d}b')])
# => ['{urn:d}b']
print(r.findall('p:a', {'p': 'urn:p'})[0].text)
# => t
```

- `tostring` 默认返回 `bytes`（US-ASCII）；需要 `str` 用 `encoding='unicode'`。
- 命名空间未注册时自动分配 `ns0`/`ns1` 前缀；也可 `ET.register_namespace('p', 'urn:p')` 指定前缀。

### 3.2 建树、遍历、查找与缩进

```python
from xml.etree import ElementTree as ET

r = ET.fromstring('<a x="1">t<b>u</b>v</a>')
print(r.tag, r.attrib, r.text, r.tail, len(r), r[0].tag, r[0].text, r[0].tail)
# => a {'x': '1'} t None 1 b u v
print(r.find('b').text, r.findtext('b'), [e.tag for e in r.iter()], [e.tag for e in r.iter('b')])
# => u u ['a', 'b'] ['b']
print(''.join(r.itertext()))
# => tuv

r.find('b').set('k', 'v')
print(ET.tostring(r, encoding='unicode'))
# => <a x="1">t<b k="v">u</b>v</a>

e = ET.Element('a', {'x': '1'})
b = ET.SubElement(e, 'b')
b.text = 'z'
e.append(ET.Comment('hi'))
e.append(ET.ProcessingInstruction('p', 'd'))
print(ET.tostring(e, encoding='unicode'))
# => <a x="1"><b>z</b><!--hi--><?p d?></a>

print(ET.tostring(ET.Element('e'), encoding='unicode'),
      ET.tostring(ET.Element('e'), encoding='unicode', short_empty_elements=False))
# => <e /> <e></e>

r2 = ET.fromstring('<a><b>1</b><c>2</c></a>')
ET.indent(r2)
print(repr(ET.tostring(r2, encoding='unicode')))
# => '<a>\n  <b>1</b>\n  <c>2</c>\n</a>'
```

### 3.3 `iterparse`、`ElementTree.write`、`ParseError` 与辅助 API

```python
import io
from xml.etree import ElementTree as ET

buf = io.BytesIO(b'<r><a>1</a><a>2</a></r>')
for ev, el in ET.iterparse(buf, events=('start', 'end')):
    print(ev, el.tag, el.text)
# => start r None
# => start a 1
# => end a 1
# => start a 2
# => end a 2
# => end r None

s = io.StringIO()
ET.ElementTree(ET.fromstring('<a x="1">t<b>u</b>v</a>')).write(s, encoding='unicode')
print(s.getvalue())
# => <a x="1">t<b>u</b>v</a>

try:
    ET.fromstring('<a><b></a>')
except ET.ParseError as e:
    print('parseerror', hasattr(e, 'code'), hasattr(e, 'position'), e.code, e.position)
# => parseerror True True 7 (1, 8)

print(ET.XMLID('<r><a id="x">1</a></r>')[1]['x'].text)
# => 1
print(ET.fromstringlist(['<a>', 'x', '</a>']).text)
# => x
print(ET.canonicalize('<a b="1" c="2"><d/></a>'))
# => <a b="1" c="2"><d></d></a>
print(ET.QName('urn:x', 't'), repr(ET.QName('{urn:x}t')))
# => {urn:x}t <QName '{urn:x}t'>
```

### 3.4 `minidom` 解析、查询与生成

```python
import io
from xml.dom import minidom

d = minidom.parseString('<a x="1"><b>t</b><b>u</b></a>')
print(d.toxml())
# => <?xml version="1.0" ?><a x="1"><b>t</b><b>u</b></a>
print(d.documentElement.tagName, d.documentElement.getAttribute('x'))
# => a 1
print([n.firstChild.data for n in d.getElementsByTagName('b')])
# => ['t', 'u']
print(d.toprettyxml(indent='  '))
# => <?xml version="1.0" ?>
# => <a x="1">
# =>   <b>t</b>
# =>   <b>u</b>
# => </a>

doc = minidom.Document()
e = doc.createElement('x')
e.setAttribute('a', '1')
doc.appendChild(e)
print(doc.toxml())
# => <?xml version="1.0" ?><x a="1"/>

print(minidom.parse(io.BytesIO(b'<a/>')).documentElement.tagName)
# => a
d3 = minidom.parseString('<?xml version="1.0" encoding="utf-8"?><r><n>5</n></r>')
print(d3.getElementsByTagName('n')[0].firstChild.nodeValue)
# => 5
print(minidom.getDOMImplementation().hasFeature('core', '2.0'))
# => True
```

- `toxml()` 默认带 XML 声明；`toprettyxml(indent='  ')` 输出缩进文本（末尾带换行）。
- 解析默认走 `expatbuilder`；`minidom.parseString(..., parser=...)` 的 `parser` 参数分支当前不可用（pulldom/SAX 未移植）。

### 3.5 `xml.parsers.expat` 事件回调

```python
from xml.parsers import expat

p = expat.ParserCreate()
out = []
p.StartElementHandler = lambda name, attrs: out.append(('s', name, attrs))
p.EndElementHandler = lambda name: out.append(('e', name))
p.CharacterDataHandler = lambda data: out.append(('t', data))
p.Parse('<a x="1">t</a>', True)
print(out)
# => [('s', 'a', {'x': '1'}), ('t', 't'), ('e', 'a')]

p2 = expat.ParserCreate(namespace_separator='}')
nsout = []
p2.StartElementHandler = lambda name, attrs: nsout.append((name, attrs))
p2.Parse('<r xmlns="urn:d" a="1"/>', True)
print(nsout)
# => [('urn:d}r', {'a': '1'})]

print(expat.errors.XML_ERROR_SYNTAX, expat.model.XML_CTYPE_EMPTY)
# => 2 1
print(p.GetBase())
# => None
p.SetBase('file:///tmp/x')
print(p.GetBase())
# => file:///tmp/x
```

- `expat` 回调/错误/命名空间/DTD/实体等完整语义与限制见 [expat 模块](expat.md)。

### 3.6 `xml.utils` 与不可用模块

```python
import xml.utils

print(xml.utils.is_valid_name('a'), xml.utils.is_valid_name('1a'))
# => True False
print(xml.utils.is_valid_text('a\nb'), xml.utils.is_valid_text('a\x00b'))
# => True False

for name in ('xml.sax', 'xml.dom.pulldom'):
    try:
        __import__(name)
        print(name, 'ok')
    except Exception as e:
        print(name, type(e).__name__)
# => xml.sax ImportError
# => xml.dom.pulldom ImportError
```

- `xml.sax` 未移植；`xml.dom.pulldom` 依赖它，导入失败；`minidom` 的 `parser=` 分支同样不可用。

---

## 4. 构建与验证

### 4.1 构建依赖

- 脚本包：`stdlib/xml/**`（纯脚本；`build.sh` 会整体复制到 `build/Lib/xml/`）。
- 原生插件：`build/Lib/pyexpat.pil`（源码 `src/ext/expat/expat_core.cpp` + vendored `third_party/expat`，ABI v12）。
- 重建 `pyexpat.pil`：

```bash
PIL=pyexpat ./build.sh release
# 或修改 ABI 头/全部插件后：
PIL=all ./build.sh release
```

- `xml` 包不在 `tools/embed_stdlib.py` 的 `PACKAGES` 中，`embed` 单文件构建不含 `xml/` 脚本与 `pyexpat.pil`；embed 部署需外置 `Lib/xml/` 与 `Lib/pyexpat.pil`，或把 `xml` 加入 `PACKAGES` 并保留外置 `pyexpat.pil`。
- 缺 `pyexpat.pil` 时 `xml.parsers.expat` 导入失败，`ElementTree`/`minidom` 也随之不可用（`XMLParser` 的 ImportError 提示中提到的 `SimpleXMLTreeBuilder` 本仓未提供）。

### 4.2 回归测试

```bash
build\pylua.exe tests\suite\552_xml_etree.pyl
build\pylua.exe tests\suite\553_xml_minidom.pyl
build\pylua.exe tests\suite\627_expat_recursion.pyl
build\pylua.exe tests\suite\759_audit_ext1.pyl
build\pylua.exe tests\suite\619_ext_audit_fixes.pyl
build\pylua.exe tests\suite\697_audit08_perf.pyl
```

当前 Windows 构建实跑均通过，输出与各自 `.out` 基线一致：

| 用例 | 覆盖点 |
|---|---|
| `552_xml_etree.pyl` | ElementTree 解析/命名空间/`tostring`/`find`/`iterparse`/`write`/`QName`/`ParseError`/构建 |
| `553_xml_minidom.pyl` | minidom `parseString`/`parse`/`toxml`/`toprettyxml`/DOM 创建/查询/XML 声明 |
| `627_expat_recursion.pyl` | Expat 递归解析防护与 DTD 模型深度上限（详见 [expat](expat.md)） |
| `759_audit_ext1.pyl` | Expat 编码/命名空间/有序属性/显式属性/外部实体边界 |
| `619_ext_audit_fixes.pyl` | 回调期间输入缓冲修改隔离等 |
| `697_audit08_perf.pyl` | 按需注册事件/大量事件少量 handler 性能路径 |

快速自检：

```python
from xml.etree import ElementTree as ET
from xml.dom import minidom

r = ET.fromstring('<a x="1"><b>u</b></a>')
print(r.tag, r.findtext('b'))
print(minidom.parseString('<a><b>t</b></a>').getElementsByTagName('b')[0].firstChild.data)
```

当前构建输出：

```text
a u
t
```

---

## 5. 限制与注意事项

### 5.1 与 CPython 的偏差

- **纯脚本 ElementTree**：无 `_elementtree` C 加速器；大文档解析/序列化性能低于 CPython 的加速路径；接口按 CPython 3.15.2 纯 Python `ElementTree` 移植/裁剪。
- **SAX 未移植**：无 `xml.sax` / `xml.sax.handler`；`xml.dom.pulldom` 不可导入；`minidom.parse(..., parser=...)` / `parseString(..., parser=...)` 的 `parser` 分支会失败（默认 `parser=None` 的 expatbuilder 路径正常）。
- **`xml` 不在 embed 内嵌表**：`embed` 构建不包含 `xml/` 脚本与 `pyexpat.pil`；需要外置或自行加入 `PACKAGES`；`pyexpat.pil` 本身永不内嵌（外置 `.pil`）。
- **Expat 偏差**：`buffer_text`/`intern` 仅兼容保留、`UseForeignDTD` 桩、`ExternalEntityParserCreate` 返回新 parser、回调异常转为 `ExpatError`、DTD 模型深度上限 256、同 parser 递归 `Parse` 抛 `ValueError`、外部实体不自动加载等，详见 [expat](expat.md) §5。
- **`ElementTree` 细节**：`tostring` 默认编码 US-ASCII 返回 `bytes`（不是 `str`）；空元素默认 `<e />`；命名空间输出自动分配 `ns0`/`ns1`（除非 `register_namespace` 指定）；`ElementTree.write` 的 `encoding='unicode'` 用于文本输出；`Element` 布尔判断会发 `DeprecationWarning`。
- **`ElementPath` 受限**：只支持 §2.2 列出的路径/谓词子集，不是完整 XPath；复杂查询用 Python 遍历/过滤。
- **DOM 实现范围**：`minidom` 为 Level 1 + 部分 Level 2/3（命名空间、部分 DOM LS 形状在 `xmlbuilder`/`expatbuilder` 中）；不保证 CPython 全量 DOM Level 3 行为；`minidom` 的 `parser=` 路径不可用。
- **`SimpleXMLTreeBuilder` 未提供**：`ElementTree.XMLParser` 在缺 expat 时的错误提示提到它，但本仓没有该模块；请确保 `pyexpat.pil` 可用。
- **序列化/解析错误**：`ElementTree.ParseError` 继承 `SyntaxError`，带 `code`/`position`；`minidom` 解析错误来自 expatbuilder/Expat，类型与消息按 Expat/脚本实现；`minidom` 默认 `toxml` 带 `<?xml version="1.0" ?>` 声明。
- **`xml.utils.is_valid_name`**：按 XML 1.0 名称规则正则匹配，非字符串输入会抛 `TypeError`；`is_valid_text` 不检查孤立代理（本仓 str 为合法 UTF-8，不能携带孤立代理）。

### 5.2 部署与安全

- **外置 `pyexpat.pil`**：部署时必须把 `build/Lib/pyexpat.pil` 放到运行期可发现的 `Lib/`（或宿主自定义路径 + `pyl_load_stdlib`）；单文件 `embed` 需额外携带它。
- **`xml` 脚本文件**：非 embed 构建随 `build/Lib/xml/` 分发；embed 构建默认不内嵌 `xml/`，需外置 `xml/` 或登记 `PACKAGES` 重建。
- **不可信 XML**：不要对不可信输入启用外部实体/DTD 展开；`ElementInclude` 默认 `max_depth=6` 限制递归包含；Expat 外部实体不自动读取，回调自行处理时注意安全；对超深/超大文档自行限制大小/深度。
- **线程/VM**：`Element`/`Document`/解析器对象属于创建它们的 VM，不要跨 VM 线程共享；回调在调用线程执行；`register_namespace` 等模块状态按 VM 隔离。
- **性能**：纯脚本 ElementTree + 每次解析回调桥接；高频/大文档建议复用 `XMLParser`/`iterparse`、减少重复解析，或直接用 `xml.parsers.expat` 事件流式处理。

---

## 6. 相关文档

- [expat 模块](expat.md)：Expat 解析器完整 API、回调、错误码、命名空间与限制
- [标准库说明](../标准库说明.md)：`xml` 包与三层标准库架构
- [已知问题](../已知问题.md)：`xml`/SAX/embed 边界条目
- [嵌入指南](../嵌入指南.md)：`pyexpat.pil` 外置部署与 `embed` 差异
- [使用说明](../使用说明.md)：`PIL=pyexpat` 重建与标准库部署
- 源码：`stdlib/xml/etree/ElementTree.pyl`、`stdlib/xml/etree/ElementPath.pyl`、`stdlib/xml/etree/ElementInclude.pyl`、`stdlib/xml/dom/minidom.pyl`、`stdlib/xml/dom/expatbuilder.pyl`、`stdlib/xml/dom/xmlbuilder.pyl`、`stdlib/xml/parsers/expat.pyl`、`stdlib/xml/utils.pyl`、`src/ext/expat/expat_core.cpp`

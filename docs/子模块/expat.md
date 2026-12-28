# expat 模块设计与使用说明

> 公开模块：`xml.parsers.expat`（脚本 shim `stdlib/xml/parsers/expat.pyl`）+ 原生插件 `pyexpat.pil`（外置 `.pil`）
> 算法底座：vendored **Expat**（CPython 3.15.2 `Modules/expat` 源集，`third_party/expat/`，`MANIFEST.sha256` 锁定）
> 源码：`src/ext/expat/expat_core.cpp`、`stdlib/xml/parsers/expat.pyl`
> 上层应用：`xml.etree.ElementTree`（`xml/etree/ElementTree.pyl`）、`xml.dom.minidom`（`xml/dom/expatbuilder.pyl`）
> 回归用例：`tests/suite/627_expat_recursion.pyl`、`759_audit_ext1.pyl`、`619_ext_audit_fixes.pyl`、`697_audit08_perf.pyl`、`552_xml_etree.pyl`、`553_xml_minidom.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)、[子模块索引](README.md)

---

## 1. 定位与设计

### 1.1 功能定位

`xml.parsers.expat` 是 **Expat XML 解析器** 的 PyOnLua 接口，提供：

- 事件驱动的流式 XML 解析（`ParserCreate` / `Parser.Parse` / `ParseFile`）；
- 元素、字符数据、处理指令、注释、CDATA、命名空间声明、DTD/实体/记号/元素声明/属性声明等回调；
- 命名空间支持（`namespace_separator`、`set_namespace_prefixes`）；
- 有序属性/仅显式属性（`ordered_attributes`、`specified_attributes`）；
- 参数实体解析开关（`SetParamEntityParsing`）、外部实体回调（`ExternalEntityRefHandler`）、base URI（`SetBase`/`GetBase`）；
- 错误码/行列/字节位置查询（`ExpatError`、`errors`、`model`、`Current*`/`Error*`）。

它**不是** DOM/ElementTree 实现；`xml.etree.ElementTree`、`xml.dom.minidom` 在脚本层基于本模块构建对象树。SAX 模块未移植。

### 1.2 分层架构

```text
业务代码:
  from xml.parsers import expat
  import xml.etree.ElementTree / xml.dom.minidom（内部使用 expat）
  ▼
stdlib/xml/parsers/expat.pyl        公开 API shim（脚本层）
  │  ParserCreate / Parser / ExpatError / error /
  │  errors / model / 处理器属性 / ordered·specified·buffer_text /
  │  Parse / ParseFile / SetParamEntityParsing / UseForeignDTD /
  │  SetBase / GetBase / ExternalEntityParserCreate /
  │  Error*/Current* 属性；sys.modules 注册 .errors/.model
  ▼
build/Lib/pyexpat.pil               原生插件（C++ 胶水 + vendored Expat，ABI v12）
  │  src/ext/expat/expat_core.cpp
  │  导出：new_parser(encoding, namespace_separator)、
  │  不透明 parser 对象：parse(data, isfinal, handlers, ordered, specified) /
  │  set_base / get_base / set_param_entity_parsing / set_return_ns_triplet /
  │  current_line / current_column / current_byte_index
  │  常量 XML_PARAM_ENTITY_PARSING_*
  ▼
third_party/expat/                  vendored Expat（xcs/xmlparse/xmlrole/xmltok）
```

- 原生模块名是 **`pyexpat`**（`build/Lib/pyexpat.pil`），只提供低层 `new_parser()` 与不透明 parser 对象；`import pyexpat` 得到的是低层接口，不是 CPython `pyexpat` 公开面。
- 公开 API 位于 `xml.parsers.expat` 脚本 shim：`ParserCreate`、`Parser`、`ExpatError`、`errors`、`model`、处理器属性等；`xml/parsers/expat.pyl` 还注册 `sys.modules['xml.parsers.expat.errors']` 与 `sys.modules['xml.parsers.expat.model']`，支持 `from xml.parsers.expat import errors, model`。
- **回调表不驻留插件对象**：shim 在每次 `Parse()` 时把当前非 `None` 的 handler 收集成 dict 传给原生层；原生层仅在该次 `parse` 调用期间持有回调（通过 `mark_slots` 保证搬迁 GC 下 handler 地址正确），解析返回后清空 `userData`，不在插件对象里保存脚本值。
- **输入安全**：原生层在解析前复制输入数据（`bytes`/`bytearray`/`str` 均按本次 `parse` 的字节内容拷贝），因此回调内清空/修改原 `bytearray` 不会影响解析（`619_ext_audit_fixes.pyl` 覆盖）；输入长度上限 `0x7FFFFFFF` 字节。
- **按需注册事件**：本次 `handlers` dict 中未提供的事件不注册到 Expat，既不构造回调参数也不触发回调（`697_audit08_perf.pyl` 覆盖大量事件+少量 handler 场景）。
- **递归与深度保护**：
  - 同一 `Parser` 在 `Parse()` 回调中再次调用 `Parse()` 抛 `ValueError("cannot parse recursively")`，外层解析继续；
  - DTD 元素内容模型（`ElementDeclHandler` 的 `model`）嵌套深度超过 256 时停止解析并返回 `ExpatError`（`627_expat_recursion.pyl` 覆盖 2000 层括号）；
  - 回调内脚本异常被捕获为解析失败（不穿过 Expat C 栈帧）：原生层返回 `[0, -2, line, col, byte, "script callback raised an exception"]`，shim 抛 `ExpatError`；解析器状态不可信，建议丢弃该 parser。
- **外部实体**：原生层不自动读取/加载外部实体；`ExternalEntityRefHandler` 返回假值会中止解析（shim 抛 `ExpatError`）；需要解析外部实体时由回调自行处理并返回真值（`759_audit_ext1.pyl` 覆盖返回 0 的中止路径）。

### 1.3 加载与分发

- 原生插件：`build/Lib/pyexpat.pil`（C++ 胶水 + vendored Expat，ABI v12）；脚本 shim：`stdlib/xml/parsers/expat.pyl`（`xml.parsers` 包内）。
- vendored Expat 来源：CPython 3.15.2 `Modules/expat`；源集 `xcs.c`、`xmlparse.c`、`xmlrole.c`、`xmltok.c`（与 CPython `PCbuild/pyexpat.vcxproj` 一致），编译宏 `-DXML_STATIC`；`expat_config.h` 仅去除对 CPython `pyconfig.h` 的依赖；`third_party/expat/MANIFEST.sha256` 由 `build.sh` 构建前校验。
- `pyexpat.pil` 是**外置插件**：`embed` 单文件构建不包含它，此时 `xml.parsers.expat` 不可用；`xml.etree.ElementTree` 尝试导入 expat 失败时会报 `ImportError`（提示可使用 `SimpleXMLTreeBuilder`）；`xml.dom.minidom` 依赖 `xml.dom.expatbuilder` 同样需要它。
- 构建/重建：修改 `src/ext/expat/`、`third_party/expat/` 或 ABI 头后：

```bash
PIL=pyexpat ./build.sh release
```

- ABI 升级时旧 `.pil` 会被拒绝；ABI v12 起必须用 `PIL=all` 重建全部 `.pil` 与插件。

---

## 2. 接口

### 2.1 模块级对象

| 名称 | 说明 |
|---|---|
| `ParserCreate(encoding=None, namespace_separator=None)` | 创建并返回 `Parser` 实例 |
| `ExpatError` / `error` | 解析错误异常类（`error` 是 `ExpatError` 别名） |
| `errors` | 错误码命名空间：`XML_ERROR_NONE=0` … `XML_ERROR_SUSPEND_PE=37`；`messages={}` |
| `model` | DTD 内容模型常量：`XML_CTYPE_EMPTY=1`、`ANY=2`、`MIXED=3`、`NAME=4`、`CHOICE=5`、`SEQ=6`；`XML_CQUANT_NONE=0`、`OPT=1`、`REP=2`、`PLUS=3` |
| `XML_PARAM_ENTITY_PARSING_NEVER` / `_UNLESS_STANDALONE` / `_ALWAYS` | `0` / `1` / `2`，供 `SetParamEntityParsing` 使用 |

- `errors` 与 `model` 同时注册为 `xml.parsers.expat.errors` / `xml.parsers.expat.model` 子模块，可用 `from xml.parsers.expat import errors, model` 或 `import xml.parsers.expat.errors`。
- `ParserCreate` 参数校验：
  - `encoding`：`None` 或非空 `str`（长度上限约 63 字节，且不能含 NUL；超长/非法抛异常；`759_audit_ext1.pyl` 覆盖 `'x'*100` 拒绝）；
  - `namespace_separator`：`None` 或单个字符的 `str`（如 `'}'`）；长度不是 1 抛异常；
  - 提供 `namespace_separator` 时，元素/属性名按 `uri<sep>local` 展开（如分隔符 `'}'` → `{uri}local`，ElementTree 使用该形式）；同时启用命名空间声明回调。

### 2.2 `Parser` 属性

| 属性 | 默认 | 说明 |
|---|---|---|
| `ordered_attributes` | `0` | `0`：`StartElementHandler` 的 `attrs` 为 `dict`；`1`：为 `[name1, value1, name2, value2, ...]` 列表 |
| `specified_attributes` | `0` | `0`：`attrs` 包含 DTD 默认属性；`1`：只报告文档中显式指定的属性（`759_audit_ext1.pyl` 覆盖） |
| `buffer_text` | `0` | 兼容属性（保留读写）；当前实现不保证把相邻字符数据合并为一次 `CharacterDataHandler` 调用 |
| `namespace_prefixes` | `0` | 配合 `set_namespace_prefixes(enable)`；开启后名字为 `uri<sep>local<sep>prefix` 三元组（minidom 使用） |
| `intern` | `{}` | 兼容字典（保留；当前实现不使用） |

- 属性在每次 `Parse` 时读取并生效（`ordered_attributes`/`specified_attributes` 传给原生层；`namespace_prefixes` 通过 `set_namespace_prefixes` 下发）。
- 错误/位置属性（只读）：
  - `ErrorLineNumber`、`ErrorColumnNumber`、`ErrorByteIndex`、`ErrorCode`：最近一次 `Parse` 的错误位置/错误码；初始 `line=1, col=0, byte=0, code=0`；
  - `CurrentLineNumber`、`CurrentColumnNumber`、`CurrentByteIndex`：当前解析位置（实时查询原生 parser）。

### 2.3 处理器（Handler）属性

所有处理器属性默认 `None`；赋值为可调用对象后，在下一次 `Parse` 中按需注册：

| 属性 | 回调签名 | 触发时机 |
|---|---|---|
| `StartElementHandler` | `(name, attrs)` | 元素开始；`attrs` 为 dict 或 ordered list |
| `EndElementHandler` | `(name)` | 元素结束 |
| `CharacterDataHandler` | `(data)` | 字符数据（可能分多次调用，按 Expat 分段行为） |
| `ProcessingInstructionHandler` | `(target, data)` | `<?pi data?>` |
| `CommentHandler` | `(data)` | `<!--...-->` |
| `StartCdataSectionHandler` / `EndCdataSectionHandler` | `()` | CDATA 区段开始/结束 |
| `StartNamespaceDeclHandler` | `(prefix, uri)` | 命名空间声明开始（`prefix` 可为 `None`，表示默认命名空间） |
| `EndNamespaceDeclHandler` | `(prefix)` | 命名空间声明结束 |
| `StartDoctypeDeclHandler` | `(doctypeName, systemId, publicId, has_internal_subset)` | `<!DOCTYPE ...>` 开始；`has_internal_subset` 为 0/1 |
| `EndDoctypeDeclHandler` | `()` | DOCTYPE 结束 |
| `EntityDeclHandler` | `(entityName, is_parameter_entity, value, base, systemId, publicId, notationName)` | 实体声明；不适用项为 `None` |
| `NotationDeclHandler` | `(notationName, base, systemId, publicId)` | 记号声明 |
| `XmlDeclHandler` | `(version, encoding, standalone)` | XML 声明（`standalone` 为 -1/0/1） |
| `ElementDeclHandler` | `(name, model)` | 元素声明；`model` 为嵌套列表 `[type, quant, name, children]`（`type`/`quant` 取 `model.*` 常量）；嵌套深度上限 256 |
| `AttlistDeclHandler` | `(elname, attname, type, default, required)` | 属性声明；`required` 为 0/1 |
| `SkippedEntityHandler` | `(entityName, is_parameter_entity)` | 跳过实体（如未展开的外部实体） |
| `DefaultHandlerExpand` / `DefaultHandler` | `(data)` | 未处理默认数据；`DefaultHandlerExpand` 优先，未提供/未处理时尝试 `DefaultHandler` |
| `ExternalEntityRefHandler` | `(context, base, systemId, publicId)` | 外部实体引用；返回真值继续，返回假值中止解析（`759_audit_ext1.pyl` 覆盖） |

- 回调参数中不适用的字符串为 `None`；`StartElementHandler` 的 `attrs` 键/值均为 `str`；开启命名空间时名字已按分隔符展开。
- 仅设置少量 handler 时，未设置的事件不会回调，也不会产生参数构造开销。
- 回调内可正常访问/修改 parser 属性、调用其他脚本逻辑；但**不得在同一 parser 上递归调用 `Parse()`**（抛 `ValueError`）。

### 2.4 方法

| 方法 | 说明 |
|---|---|
| `Parse(data, isfinal)` | 解析一段 XML 数据；`data` 可为 `str`、`bytes` 或 `bytearray`；`isfinal` 表示是否为最后一段（真/假）；成功返回 `1`，失败抛 `ExpatError`（并更新 `Error*` 属性） |
| `ParseFile(file)` | 按 64 KiB 分块读取 `file.read(65536)` 并调用 `Parse(chunk, False)`，最后以空块 `Parse(''或 b'', True)` 收尾；返回 `None`；错误抛 `ExpatError`；最后一块类型决定收尾用 `str` 还是 `bytes`（空文件用 `bytes`） |
| `SetParamEntityParsing(flag)` | 设置参数实体解析策略（`XML_PARAM_ENTITY_PARSING_*`），返回 `1`；默认 `NEVER` |
| `UseForeignDTD(flag=True)` | 兼容桩，返回 `None`（当前不改变解析行为） |
| `SetBase(base)` / `GetBase()` | 设置/读取解析器 base URI（`str`）；`SetBase` 失败抛异常，未设置时 `GetBase()` 返回 `None` |
| `ExternalEntityParserCreate(context, encoding=None)` | 返回一个新的 `Parser` 实例（`encoding` 可指定；当前实现不共享上下文/外部实体解析状态） |
| `set_namespace_prefixes(enable)` | 开启/关闭命名空间三元组模式（同时更新 `namespace_prefixes`） |

- `Parse` 的 `data` 支持分块多次调用：前几次 `isfinal=False`，最后一次 `isfinal=True`；可混合 `bytes`/`str` 分块（建议保持同一类型）。
- `Parse` 返回 `1`（CPython 兼容）；原生 `pyexpat` 低层 `parse` 返回 `[ok, code, line, col, byte, msg]`（见 §2.6）。
- 输入 `bytearray` 在解析开始前会被复制，回调中修改原 `bytearray` 不会破坏本次解析（`619_ext_audit_fixes.pyl`）。

### 2.5 `ExpatError` 与错误信息

```python
from xml.parsers import expat

p = expat.ParserCreate()
try:
    p.Parse(b'<a><b></a>', True)
except expat.ExpatError as e:
    print(e.code, e.lineno, e.offset, str(e))
# 7 1 8 mismatched tag
```

- `ExpatError` 属性：
  - `code`：Expat 错误码（对应 `errors.XML_ERROR_*`；脚本回调异常时为 `-2`）；
  - `lineno`：错误行号（从 1 开始）；
  - `offset`：错误列号（从 0 开始，按字节/字符偏移由 Expat 提供）；
  - `str(e)`：错误消息文本（Expat 的 `XML_ErrorString` 或 `"script callback raised an exception"`）。
- 解析错误码示例：`errors.XML_ERROR_TAG_MISMATCH == 7`（`mismatched tag`）、`XML_ERROR_SYNTAX == 2`、`XML_ERROR_UNCLOSED_TOKEN == 5`、`XML_ERROR_DUPLICATE_ATTRIBUTE == 8`、`XML_ERROR_JUNK_AFTER_DOC_ELEMENT == 9`、`XML_ERROR_UNDEFINED_ENTITY == 11` 等（完整 0–37 见 `errors` 常量）。
- 错误后 `Parser.ErrorCode/ErrorLineNumber/ErrorColumnNumber/ErrorByteIndex` 保存最近一次 `Parse` 的错误信息。
- 回调内异常：解析中止，shim 抛 `ExpatError`（`code == -2`，消息 `"script callback raised an exception"`）；此时解析器内部状态不可信，建议丢弃该 parser 并重新 `ParserCreate()`。
- 递归 `Parse` 抛 `ValueError("cannot parse recursively")`，不是 `ExpatError`；外层解析可继续（`627_expat_recursion.pyl` 中内层 `ValueError`、外层 `outer ok`）。

### 2.6 原生 `pyexpat` 低层接口

`import pyexpat` 得到原生插件（不是公开的 CPython pyexpat 兼容面）；通常业务代码应使用 `xml.parsers.expat`。低层接口供 `xml.parsers.expat` shim 与高级/测试代码使用：

| 成员 | 说明 |
|---|---|
| `new_parser(encoding=None, namespace_separator=None)` | 创建原生 parser 对象（参数校验同 `ParserCreate`） |
| `parser.parse(data, isfinal, handlers, ordered, specified)` | 执行解析；`data` 为 `str`/`bytes`/`bytearray`，`isfinal` 为 0/1，`handlers` 为 dict，`ordered`/`specified` 为 0/1；返回 `[ok, code, line, col, byte, msg]`（`ok=1` 成功，`ok=0` 失败） |
| `parser.set_base(base)` / `parser.get_base()` | base URI 设置/读取 |
| `parser.set_param_entity_parsing(flag)` | 设置参数实体解析策略（返回 1） |
| `parser.set_return_ns_triplet(on)` | 开启/关闭命名空间三元组返回（返回 1） |
| `parser.current_line()` / `current_column()` / `current_byte_index()` | 当前解析位置 |

- `handlers` 键为事件名：`StartElement`、`EndElement`、`CharacterData`、`ProcessingInstruction`、`Comment`、`StartCdataSection`、`EndCdataSection`、`StartNamespaceDecl`、`EndNamespaceDecl`、`StartDoctypeDecl`、`EndDoctypeDecl`、`EntityDecl`、`NotationDecl`、`XmlDecl`、`ElementDecl`、`AttlistDecl`、`SkippedEntity`、`Default`、`DefaultHandlerExpand`、`ExternalEntityRef`。
- 原生层直接调用时参数错误多为 `RuntimeError`（如 `parse` 参数类型错误、handler dict 缺失）；递归解析抛 `ValueError`；回调异常以 `[0, -2, ..., "script callback raised an exception"]` 返回。
- 原生 parser 对象绑定单个 VM，不可跨 `threads` VM 共享；`handlers` 只在本次 `parse` 期间被引用，返回后不保留脚本值。

---

## 3. 使用示例

### 3.1 基本事件解析

```python
from xml.parsers import expat

p = expat.ParserCreate()
events = []

p.StartElementHandler = lambda name, attrs: events.append(('start', name, attrs))
p.EndElementHandler = lambda name: events.append(('end', name))
p.CharacterDataHandler = lambda data: events.append(('text', data))

print(p.Parse('<root a="1"><b>hi</b></root>', True))   # 1
print(events)
# [('start', 'root', {'a': '1'}), ('start', 'b', {}),
#  ('text', 'hi'), ('end', 'b'), ('end', 'root')]
```

### 3.2 分块解析与 `ParseFile`

```python
from xml.parsers import expat
import io

p = expat.ParserCreate()
names = []
p.StartElementHandler = lambda name, attrs: names.append(name)
p.Parse(b'<root>', False)
p.Parse(b'<a/>', False)
p.Parse(b'</root>', True)
print(names)                          # ['root', 'a']

p2 = expat.ParserCreate()
seen = []
p2.StartElementHandler = lambda name, attrs: seen.append(name)
p2.ParseFile(io.BytesIO(b'<r><a/></r>'))
print(seen)                           # ['r', 'a']
```

- 分块 `Parse` 可跨块保持解析状态；最后一块必须 `isfinal=True`。
- `ParseFile` 内部按 64 KiB 分块读取；接受带 `read(size)` 的二进制/文本文件对象。

### 3.3 有序属性与 DTD 默认属性

```python
from xml.parsers import expat

p = expat.ParserCreate()
p.ordered_attributes = 1
seen = []
p.StartElementHandler = lambda name, attrs: seen.append((name, attrs))
p.Parse(b'<r b="2" a="1"/>', True)
print(seen)
# [('r', ['b', '2', 'a', '1'])]

xml = (b'<!DOCTYPE r [<!ELEMENT r EMPTY>'
       b'<!ATTLIST r a CDATA "d" b CDATA #IMPLIED>]><r b="x"/>')
for spec in (0, 1):
    p = expat.ParserCreate()
    p.specified_attributes = spec
    out = []
    p.StartElementHandler = lambda name, attrs: out.append(attrs)
    p.Parse(xml, True)
    print(spec, out)
# 0 [{'b': 'x', 'a': 'd'}]
# 1 [{'b': 'x'}]
```

- `ordered_attributes=1` 时 `attrs` 为扁平列表 `[name1, value1, ...]`；默认 0 为 dict。
- `specified_attributes=0` 报告 DTD 默认属性（如 `a="d"`）；`1` 只报告文档中显式出现的属性。

### 3.4 命名空间与三元组

```python
from xml.parsers import expat

p = expat.ParserCreate(namespace_separator='}')
names = []
p.StartElementHandler = lambda name, attrs: names.append(name)
p.Parse(b'<root xmlns="urn:d"><a/></root>', True)
print(names)                          # ['urn:d}root', 'urn:d}a']

# 三元组模式（uri<sep>local<sep>prefix）
p2 = expat.ParserCreate(namespace_separator='}')
p2.set_namespace_prefixes(True)
seen = []
p2.StartElementHandler = lambda name, attrs: seen.append(name)
p2.StartNamespaceDeclHandler = lambda prefix, uri: seen.append(('ns', prefix, uri))
p2.Parse(b'<p:root xmlns:p="urn:p"/>', True)
print(seen)                           # [('ns', 'p', 'urn:p'), 'urn:p}root}p']
```

- 未提供 `namespace_separator` 时不做命名空间展开；提供后名称按 `uri<sep>local` 形式传入。
- `namespace_separator='}'` 是 `xml.etree.ElementTree` 使用的形式（`{uri}local`）；minidom 使用三元组模式。

### 3.5 错误处理与递归保护

```python
from xml.parsers import expat

p = expat.ParserCreate()
try:
    p.Parse(b'<a><b></a>', True)
except expat.ExpatError as e:
    print(e.code, e.lineno, e.offset, str(e))
# 7 1 8 mismatched tag

# 回调内递归 Parse：ValueError，外层继续
p2 = expat.ParserCreate()


def start(name, attrs):
    try:
        p2.Parse(b'<b/>', True)
        print('inner no-error')
    except Exception as e:
        print('inner', type(e).__name__)


p2.StartElementHandler = start
p2.Parse(b'<a/>', True)
print('outer ok')
# inner ValueError
# outer ok

# DTD 内容模型深度超限：ExpatError
p3 = expat.ParserCreate()
p3.ElementDeclHandler = lambda name, model: None
try:
    p3.Parse(b'<!DOCTYPE r [' + b'(' * 2000 + b'a' + b')' * 2000 + b']><r/>', True)
except expat.ExpatError:
    print('dtd depth rejected')
```

### 3.6 回调异常与可变输入

```python
from xml.parsers import expat

p = expat.ParserCreate()


def boom(name, attrs):
    raise RuntimeError('handler-boom')


try:
    p.Parse(b'<r/>', True)
except expat.ExpatError as e:
    print(e.code, str(e))
# -2 script callback raised an exception
# 解析器状态不可信：建议丢弃 p，重新 ParserCreate()

# 回调内清空可变输入 bytearray 不会破坏本次解析
p2 = expat.ParserCreate()
ba = bytearray(b'<r><a x="1"/></r>')
seen = []


def start(name, attrs):
    seen.append(name)
    del ba[:]


p2.StartElementHandler = start
p2.Parse(ba, True)
print(seen)                           # ['r', 'a']
```

### 3.7 参数实体 / 外部实体回调

```python
from xml.parsers import expat

p = expat.ParserCreate()
p.SetParamEntityParsing(expat.XML_PARAM_ENTITY_PARSING_ALWAYS)
p.ExternalEntityRefHandler = lambda context, base, sysid, pubid: 0
try:
    p.Parse(b'<!DOCTYPE r [<!ENTITY e SYSTEM "x.txt">]><r>&e;</r>', True)
except expat.ExpatError:
    print('external entity aborted')
```

- `ExternalEntityRefHandler` 返回假值会中止解析并抛 `ExpatError`；返回真值则继续（原生层不自动读取 `systemId` 指向的文件，需回调自行处理）。
- 默认 `XML_PARAM_ENTITY_PARSING_NEVER`；设置 `ALWAYS` 后参数实体/外部实体引用会进入外部实体处理流程。

### 3.8 与 `xml.etree.ElementTree` / `xml.dom.minidom` 配合

`ElementTree` 与 `minidom` 在脚本层使用本模块：

```python
from xml.etree import ElementTree as ET

raw = ('<root xmlns="urn:d" xmlns:p="urn:p">'
       '<p:a id="1">t</p:a><b><![CDATA[cd]]></b><!--c--><?pi data?></root>')
r = ET.fromstring(raw)
print(r.tag)                          # {urn:d}root
print([e.tag for e in r])             # ['{urn:p}a', '{urn:d}b']
print(ET.tostring(r, encoding='unicode'))
# <ns0:root xmlns:ns0="urn:d" xmlns:ns1="urn:p"><ns1:a id="1">t</ns1:a><ns0:b>cd</ns0:b></ns0:root>
```

```python
from xml.dom import minidom

d = minidom.parseString('<a x="1"><b>t</b><b>u</b></a>')
print(d.documentElement.tagName, d.documentElement.getAttribute('x'))  # a 1
print(d.getElementsByTagName('b')[0].firstChild.data)                  # t
```

- `ElementTree` 使用 `namespace_separator='}'`（`{uri}local`）、`ordered_attributes`/`specified_attributes` 与 expat 事件构建元素树；`iterparse` 支持 `start`/`end` 事件。
- `minidom` 通过 `xml.dom.expatbuilder` 使用 expat（含命名空间三元组模式）。
- 两者均要求 `pyexpat.pil` 可加载；`embed` 单文件构建缺少该插件时不可用。

---

## 4. 限制与注意事项

1. **外置插件依赖**：`xml.parsers.expat` 依赖外置 `build/Lib/pyexpat.pil`；`embed` 单文件构建不包含该插件，此时 `xml.parsers.expat` 不可用，`xml.etree.ElementTree`/`xml.dom.minidom` 也会因缺少 expat 报错。
2. **公开面与原生面区分**：`import pyexpat` 得到原生低层接口（`new_parser()`、`parse(...)` 返回列表等），不是 CPython `pyexpat` 的 `ParserCreate`/`ExpatError`；业务代码应使用 `xml.parsers.expat`。
3. **SAX 未移植**：不提供 `xml.sax`；`xml.dom.minidom`/`xml.etree.ElementTree` 可用；`ElementTree` 为纯脚本回退，无 `_elementtree` C 加速。
4. **不支持递归 Parse**：同一 parser 在回调中再次 `Parse()` 抛 `ValueError("cannot parse recursively")`；外层解析可继续，但不要依赖递归解析。
5. **回调异常语义**：回调抛异常会中止解析，shim 抛 `ExpatError`（`code=-2`）；解析器内部状态不可信，应丢弃并重新创建；异常不会穿过 Expat 的 C 栈帧。
6. **DTD 内容模型深度上限**：`ElementDeclHandler` 的 `model` 嵌套超过 256 层会停止解析并抛 `ExpatError`，避免恶意 DTD 打爆 C 栈。
7. **外部实体不自动加载**：原生层不读取/解析 `systemId` 指向的外部文件；`ExternalEntityRefHandler` 返回假值会中止解析；需要外部实体解析时由回调自行加载并通过 `ExternalEntityParserCreate`/新解析器处理（当前 `ExternalEntityParserCreate` 仅返回新 `Parser`，不共享上下文）。
8. **`UseForeignDTD` 为兼容桩**：返回 `None`，不改变解析行为。
9. **`buffer_text`/`intern` 兼容属性**：保留字段/字典形状；`buffer_text` 当前不保证合并相邻字符数据，`CharacterDataHandler` 仍可能被多次调用（与分块/Expat 分段有关）；`intern` 当前未使用。
10. **命名空间模式**：未传 `namespace_separator` 时名称保持原样；传入后按 `uri<sep>local` 展开；三元组模式仅在调用 `set_namespace_prefixes(True)` 后启用；命名空间声明回调中的 `prefix` 可为 `None`（默认命名空间）。
11. **`Parse` 输入**：接受 `str`/`bytes`/`bytearray`；原生层解析前复制输入，回调中修改原可变缓冲不影响本次解析；输入长度上限约 2 GiB（`0x7FFFFFFF` 字节）；编码名长度上限约 63 字节、不能含 NUL；`namespace_separator` 必须单字符。
12. **`ParseFile`**：按 64 KiB 分块读取，最后一次以空块收尾；只要求 `file.read(size)`；空文件以 `bytes` 空块收尾；返回 `None`。
13. **位置/错误属性**：`Error*` 反映最近一次 `Parse` 结果；`Current*` 查询当前解析位置；错误对象 `ExpatError` 带 `code`/`lineno`/`offset` 属性。
14. **线程/VM 模型**：Parser 对象属于单个 VM，不可跨 `threads` VM 共享；回调在调用 `Parse` 的 VM 线程同步执行；原生层只在本次 `parse` 期间持有 handler 字典，返回后不保留脚本值；无进程级可变解析状态。
15. **安全建议**：解析不可信 XML 时注意实体扩展/外部实体风险；默认 `XML_PARAM_ENTITY_PARSING_NEVER`，不要随意启用 `ALWAYS` 或让 `ExternalEntityRefHandler` 读取任意本地/网络资源；对 DTD 深度/输入大小保持限制。

---

## 5. 构建与验证

### 5.1 构建

```bash
PIL=pyexpat ./build.sh release
```

- 原生插件：`build/Lib/pyexpat.pil`（`src/ext/expat/expat_core.cpp` + `third_party/expat/{xcs,xmlparse,xmlrole,xmltok}.c`，ABI v12）；脚本 shim：`stdlib/xml/parsers/expat.pyl`。
- `build.sh` 构建前校验 `third_party/expat/MANIFEST.sha256`；vendored Expat 来自 CPython 3.15.2 `Modules/expat`，编译宏 `-DXML_STATIC`；`expat_config.h` 本地适配不依赖 CPython `pyconfig.h`。
- ABI 升级时需 `PIL=all` 重建全部 `.pil`。

### 5.2 验证状态与命令

离线用例：

```text
627_expat_recursion.pyl          回调内递归 Parse → ValueError；DTD 2000 层内容模型 → ExpatError
759_audit_ext1.pyl               specified_attributes、参数实体/外部实体回调、
                                 ParserCreate 非法编码拒绝
619_ext_audit_fixes.pyl          回调清空可变 bytearray 输入、分块解析、回调异常失败路径
697_audit08_perf.pyl             按需事件注册（少量 handler + 大量事件）与逐事件释放
552_xml_etree.pyl                pyexpat + ElementTree：命名空间/CDATA/注释/PI/iterparse/错误
553_xml_minidom.pyl              pyexpat + minidom：解析/生成/查询
```

运行命令（Windows cmd）：

```bat
build\pylua.exe tests\suite\627_expat_recursion.pyl
build\pylua.exe tests\suite\759_audit_ext1.pyl
build\pylua.exe tests\suite\619_ext_audit_fixes.pyl
build\pylua.exe tests\suite\552_xml_etree.pyl
build\pylua.exe tests\suite\553_xml_minidom.pyl
```

- 本机 2026-12-28 已运行上述用例，均通过。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)（`pyexpat.pil`、`xml.etree`、`xml.dom.minidom` 在标准库中的位置）
- [已知问题](../已知问题.md)（`xml` 条目：SAX 未移植、外置插件、embed 缺失）
- [嵌入指南](../嵌入指南.md)（`pyexpat.pil` 随包分发）
- [使用说明](../使用说明.md)（外置 `.pil` 插件与模块总览）
- [子模块索引](README.md)
- 源码：`src/ext/expat/expat_core.cpp`、`stdlib/xml/parsers/expat.pyl`、`stdlib/xml/etree/ElementTree.pyl`、`stdlib/xml/dom/expatbuilder.pyl`、`third_party/expat/`
- 用例：`tests/suite/627_expat_recursion.pyl`、`759_audit_ext1.pyl`、`619_ext_audit_fixes.pyl`、`697_audit08_perf.pyl`、`552_xml_etree.pyl`、`553_xml_minidom.pyl`

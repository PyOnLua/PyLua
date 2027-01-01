# pydoc 文档生成模块设计与使用说明

> 范围：PyOnLua 的离线 Markdown 文档生成模块——参考 CPython `pydoc` 的功能定位，将模块、类、函数、方法、属性、数据的定义、说明文档（docstring）、参数类型/默认值、返回类型与继承关系渲染为 Markdown，可输出到标准输出或 `.md` 文件。
> 口径：**纯脚本标准库 + 离线生成**；不做 HTTP 服务、浏览器界面、在线检索或远程文档抓取。
> 实现源码：`stdlib/pydoc.pyl`；登记点：`tools/embed_stdlib.py`（`LAZY`）、`src/runtime/stdlib_sys.cpp`（`sys.stdlib_module_names`）；回归用例：`tests/suite/983_pydoc_markdown.pyl`（辅助模块 `tests/suite/helper_pydoc_983.pyl`）。
> 状态：已实现（2027-01-02，纯脚本离线 Markdown 文档生成；本文与当前实现、输出格式及测试保持一致）。
> 相关文档：[标准库说明](../标准库说明.md)、[使用说明](../使用说明.md)、[已知问题](../已知问题.md)、[typing类型化系统设计及使用说明](typing类型化系统设计及使用说明.md)、[框架元编程设计及使用说明](../框架元编程设计及使用说明.md)、[语言规范](../语言规范.md)、[子模块索引](README.md)。

---

## 1. 定位、目标与能力边界

### 1.1 设计定位

PyLua 已有 `inspect`、`annotationlib`、`typing` 与运行时对象元数据（`__doc__`、`__annotations__`、`__dict__`、`__mro__` 等），但缺少将这些内省信息整理成文档的工具：`_prelude.pyl` 的 `help(obj)` 只打印原始 `__doc__`，不展示函数签名、参数类型、返回类型、字段与继承关系。

`pydoc` 模块的定位：

1. **离线文档生成**：读取运行期对象，不依赖源码解析器、AST 或网络，生成自包含的 Markdown 文本。
2. **以类文档为核心**：类文档包含类定义（基类、模块、源码位置）、功能说明、构造器签名、字段/类属性、实例/静态/类方法、property、嵌套类与继承成员。
3. **模块与函数文档**：模块级 `__all__`/公开成员清单、模块 docstring、类/函数/数据分区；函数包含签名、参数表、返回类型与 docstring。
4. **运行期与 CLI 双入口**：既可在脚本中 `import pydoc` 调用 API，也可通过 `pylua -m pydoc` 命令行生成或导出 `.md`。
5. **确定性输出**：成员排序、标题层级、锚点与表格格式稳定，相同输入渲染结果逐字节一致，适合纳入版本库或生成文档站点源文件。

### 1.2 能力矩阵

| 能力 | 状态 | 说明 |
|---|---|---|
| 类文档 | 已支持 | 类定义、基类/MRO、源码位置、docstring、构造器、字段、方法、property、嵌套类 |
| 模块文档 | 已支持 | 模块 docstring、`__all__` 或公开成员、类/函数/数据分区与目录 |
| 函数/方法/内建文档 | 已支持 | 签名、参数表（名称/种类/类型/默认值）、返回类型、docstring、函数种类 |
| 参数类型与默认值 | 已支持 | 取 PEP 649 注解（源码原文优先）与 `__defaults__`/`__kwdefaults__`；支持 `/`、`*`、`*args`、`**kwargs` |
| 返回类型 | 已支持 | 取 `return` 注解；构造器不显示 `__init__` 的 `-> None` |
| docstring | 已支持 | `inspect.cleandoc` 清理后原样作为 Markdown 正文；普通 `#` 注释不提取 |
| 继承成员 | 已支持 | 沿 `__mro__` 收集并按首次定义归属，标注 `Defined in`，可关闭 |
| 描述符 | 已支持 | `staticmethod`/`classmethod`/`property`/抽象方法分别识别与解包 |
| 注解容错 | 已支持 | 未解析前向引用按源码文本展示，不使文档生成失败 |
| Markdown 转义 | 已支持 | 表格竖线与换行转义、行内代码反引号自适应、锚点去重 |
| CLI 离线导出 | 已支持 | `pylua -m pydoc TARGET` 输出 stdout；`-o FILE` / `-w` 写 `.md` 文件 |
| 在线功能（HTTP 服务/浏览器） | **明确不做** | 不提供 `-b`/`-g`/`-p` 与任何网络监听 |
| HTML 文档 | 不做 | 仅 Markdown 输出 |
| `-k` 全库关键字检索 | 首版不做 | 避免导入扫描全部模块的副作用；后续可独立扩展 |
| `.pyi` 存根解析 | 不做 | 运行时只消费 `.pyl`/`.py`/`.plc`/`.pil`；外置存根中的文档不会出现 |
| 源码静态解析（AST） | 不做 | 仓库无 `ast` 依赖，也不引入源码解析；只做运行期内省 |

### 1.3 非目标与边界

- 不实现 CPython `pydoc` 的 `HTMLDoc`、分页器、帮助服务器、浏览器打开、`-k` 关键字扫描。
- 不解析 `.pyi`、不解析源码注释、不从 docstring 中猜测参数说明（如 `:param x:` 风格）；参数表只反映运行期签名。
- 不保证保真还原 CPython `pydoc` 的文本排版；Markdown 结构按本文档约定输出。
- 内建/原生函数没有参数元数据时，按 `(*args, **kwargs)` 回退展示，并在文档中标注为通用签名；不虚构参数名。
- 文档生成是只读操作：内省过程不修改被检查对象，不触发属性 `__get__` 副作用（类成员优先读取 `cls.__dict__` 与 `__annotations__`，必要时才 `getattr` 取默认值）。

---

## 2. 总体架构与关键设计

### 2.1 分层结构

```text
stdlib/pydoc.pyl
├─ 1) 定位与分类层
│    locate(path)          点分路径逐段导入模块 + getattr，包装 ErrorDuringImport
│    describe(obj)         module / class / function / method / builtin / property / data
├─ 2) 运行期内省层
│    _get_doc(obj)         getattr(obj, '__doc__', None) + inspect.cleandoc + 换行归一
│    _get_annotation_map    annotationlib Format.STRING → FORWARDREF → VALUE → 原始 __annotations__
│    _signature_parts       __code__/__defaults__/__kwdefaults__ 提取参数；不触发注解求值
│    _collect_class_members 遍历 MRO + cls.__dict__ + cls.__annotations__ + __slots__
│    _collect_module_members __all__ 优先，否则公开名（跳过模块对象与下划线名）
├─ 3) 渲染层
│    MarkdownDoc            缓冲输出、标题层级、锚点、表格、摘要、转义
│    docclass / docmodule / docroutine / docproperty / docdata
└─ 4) 入口与输出层
     render_doc / render_class / render_module / write_markdown / doc
     main(argv)            argparse 解析，stdout / -o FILE / -w
```

各层只通过普通 Python 对象/字典/字符串交互；不新增 GC 类型、不改动 VM 或编译器。`pydoc` 为懒载脚本模块，只有 `import pydoc` 或 `pylua -m pydoc` 时才装载。

### 2.2 运行期内省事实与处理策略

以下约束来自当前运行期实测，实现必须遵守：

| 运行期事实 | 影响 | 处理策略 |
|---|---|---|
| 类 `__dict__` 不包含“仅注解未赋值”的字段（如 `x: int`） | 只遍历 `__dict__` 会漏字段 | 合并 `cls.__annotations__` 的键；缺省值显示 `—`，类型取注解 |
| 类 `__dict__` 含 `__annotate__`、`__firstlineno__` 等框架键 | 可能被误当成员输出 | 固定黑名单过滤；默认跳过 `_` 开头成员 |
| 模块无 docstring 时直接访问 `module.__doc__` 抛 `AttributeError` | `inspect.getdoc` 或直接访问可能失败 | 一律 `getattr(obj, '__doc__', None)`；空文档省略正文 |
| 多数 stdlib 文件以 `#` 头注释代替模块 docstring | 无法自动生成模块简介 | 不解析注释；模块文档可无 Description 节 |
| `staticmethod`/`classmethod` 对象在类字典中保存为描述符对象 | 直接取签名/文档失败或包含错误首参 | 取 `raw.__func__`；`classmethod` 与实例方法跳过首参 `cls`/`self`；`staticmethod` 不跳 |
| `property` 的签名在 `.fget`，访问控制看 `.fset`/`.fdel` | `inspect.signature(property)` 抛 `TypeError` | 用 `fget` 提取 getter 签名/返回注解；按 `fset`/`fdel` 标注只读/可写/可删 |
| PEP 649 注解惰性求值，访问 `__annotations__` 可能抛 `NameError`（前向引用未定义） | `inspect.signature(fn)` 可能整体失败 | 优先 `annotationlib.get_annotations(obj, format=Format.STRING)` 取源码文本，失败按 `FORWARDREF → VALUE → 原始 __annotations__` 回退；文档生成不崩溃 |
| `inspect` 无 `classify_class_attrs` / `getsource` | 不能直接复用 CPython pydoc 的成员分类 | 在 `pydoc` 内基于 MRO/`__dict__`/描述符类型实现分类；不扩展 `inspect` 公共行为 |
| 内建/原生函数无签名元数据 | `inspect.signature(len)` 回退 `(*args, **kwargs)` | 签名区显示通用签名并省略/标注参数明细，不编造参数 |
| `.pyi` 存根仅外部工具读取，运行时不消费 | `_prelude`/`threads`/`thread_shared` 运行时 `__doc__` 为空 | 文档不读取 `.pyi`；边界写入[已知问题](../已知问题.md) |
| `open(..., newline='\n')` 可用；源码行尾约定 LF | Windows 生成文件可能变 CRLF | `write_markdown` 显式 `encoding='utf-8', newline='\n'`；渲染结果只含 `\n` |
| `sys.exit(code)` 抛 `SystemExit`，`argparse` 可用 | CLI 错误退出码需统一 | argparse 错误与目标解析失败走 stderr + 退出码 2；成功返回 None |

签名提取不直接调用 `inspect.signature(fn)`（避免其读取 `fn.__annotations__` 触发求值异常），而是：

1. 从 `fn.__code__` 读取 `co_varnames`、`co_argcount`、`co_posonlyargcount`、`co_kwonlyargcount`、`co_flags`，确定位置参数、仅位置参数、仅关键字参数、`*args`、`**kwargs` 的名称与顺序；
2. 从 `fn.__defaults__` / `fn.__kwdefaults__` 取默认值；
3. 从 `_get_annotation_map(fn)` 取每个参数与 `return` 的注解文本；
4. 构造 `inspect.Parameter` 列表并交给 `inspect.Signature` 格式化（注解以字符串传入，原样显示）。

类构造器优先 `__init__`，无 `__init__` 时尝试 `__new__`（跳过首参）；无自定义构造器时展示空参数签名。构造器签名不附带 `-> None` 返回标注。

### 2.3 公开 API

| 名称 | 签名/类型 | 语义 |
|---|---|---|
| `ErrorDuringImport` | `Exception` 子类 | 目标模块导入失败；携带目标名与原异常摘要 |
| `MarkdownDoc` | `MarkdownDoc(include_private=False, include_inherited=True)` | Markdown 渲染器；方法 `render(obj, title=None)`、`docmodule`、`docclass`、`docroutine`、`docproperty`、`docdata`、`inline_code`、`escape_cell`、`slug` |
| `render_doc` | `render_doc(thing, title=None, forceload=False, *, include_private=False, include_inherited=True) -> str` | `thing` 为对象或点分路径字符串；按对象类型分派渲染，返回完整 Markdown（末尾恰一个 `\n`，LF） |
| `render_class` | `render_class(cls, *, title=None, include_private=False, include_inherited=True) -> str` | 类文档便捷入口；非类抛 `TypeError` |
| `render_module` | `render_module(mod, *, title=None, include_private=False, include_inherited=True) -> str` | 模块文档便捷入口；`mod` 可为模块或模块名字符串 |
| `write_markdown` | `write_markdown(thing, path, *, ...) -> str` | 渲染并以 UTF-8/LF 写入 `path`，返回 `path`；不自动创建缺失的父目录 |
| `doc` | `doc(thing, output=None, *, ...) -> None` | 渲染并写入 `output`（默认 `sys.stdout`）；不追加额外换行 |
| `locate` | `locate(path, forceload=False) -> object` | 点分路径定位：尝试最长可导入模块前缀（`importlib.import_module`），剩余段逐级 `getattr`；模块导入失败抛 `ErrorDuringImport`，属性缺失抛 `AttributeError` |
| `describe` | `describe(obj) -> tuple[str, str, object]` | 返回 `(kind, name, obj)`；`kind` ∈ `module`/`class`/`function`/`method`/`builtin`/`property`/`data` |
| `main` | `main(argv=None) -> None` | `pylua -m pydoc` 入口；`argv` 缺省为 `sys.argv[1:]` |

`forceload` 保留以对齐 CPython `pydoc` 的调用形状；PyLua 导入器缓存于 `sys.modules`，当前实现不主动重新加载模块。

`title` 缺省按对象自动生成（见 §2.6）；传入非空字符串时作为 H1 标题文本，不参与锚点之外的结构变化。

### 2.4 成员收集、分类与继承规则

**类成员**：

1. 沿 `cls.__mro__` 从派生类向基类遍历，跳过 `object`；同名成员只取首次定义（子类覆盖父类），记录 `defined_in = 定义所在类`。`include_inherited=False` 时只处理 `cls` 自身。
2. 合并字段来源：`cls.__annotations__` 的全部键（含仅注解字段）、`cls.__dict__` 的数据属性、`__slots__` 中的名称（若声明）；类型取注解，默认值取类属性值（仅注解字段默认值为 `—`）。
3. 方法分类依据定义所在类的 `__dict__` 原始对象：
   - `staticmethod` → `static method`（不跳过首参）；
   - `classmethod` → `class method`（跳过首参 `cls`）；
   - `property` → 属性节，读取 `fget`/`fset`/`fdel`；
   - 普通函数 → `instance method`（跳过首参 `self`）；
   - `getattr(fn, '__isabstractmethod__', False)` 为真 → 额外标记 `abstract`。
4. `__init__`/`__new__` 仅用于构造器节，不重复列入方法表；构造器签名始终沿完整 MRO 查找 `__init__`/`__new__`（即使 `include_inherited=False`，以免丢失继承的构造器参数）；`include_private=True` 时其余 `_` 开头成员（含 dunder 方法）纳入输出。
5. 固定过滤框架键：`__module__`、`__doc__`、`__dict__`、`__weakref__`、`__slots__`、`__annotations__`、`__annotate__`、`__firstlineno__`、`__static_attributes__`、`__type_params__`。
6. 嵌套类（`isinstance(raw, type)` 且 `raw is not cls`）进入 `Nested Classes` 索引表（名称 + 首行摘要）；直接以点分路径指定嵌套类时按完整类文档渲染。渲染器维护已访问对象集合，防止类属性/嵌套引用造成循环递归。
7. 接口解析（`Protocol`/抽象基类）通过 `__abstractmethods__` 与逐成员 `__isabstractmethod__` 标记，不额外做静态分析。

**模块成员**：

- 若模块定义 `__all__`，按其顺序输出清单；否则按名称字典序遍历公开名字（不以 `_` 开头），跳过模块对象（`inspect.ismodule`）以及导入进来的模块实例（如 `import typing` 产生的 `typing`）。
- 每个名字按值分类为 class（`inspect.isclass`）、function/routine（`inspect.isfunction`/`isbuiltin`/`ismethod`）或 data（其余）；模块级注解来自 `annotationlib.get_annotations(module, format=Format.STRING)`，用于 `Data` 表的 Type 列。

**函数/可调用对象**：

- `render_doc` 目标为函数、内建函数或绑定方法时输出函数文档；方法在类文档内已按类成员规则归一（去 `self`/`cls`）。
- 生成器/异步函数可在 `Kind` 中补充 `generator function`/`async function` 标记（基于 `__code__.co_flags`），不影响签名与参数表。

### 2.5 注解、类型与默认值显示

- 注解文本优先取源码写法（`Format.STRING`），例如源码中写 `typing.Dict[str, int]` 就显示为 `typing.Dict[str, int]`，不强制改写为 `dict[str, int]`；动态赋值的 `__annotations__` 值经 `annotationlib.type_repr`/`repr` 格式化。
- 未解析前向引用（`NameError`）走 `FORMAT.FORWARDREF` 得到 `ForwardRef`，显示其 `__forward_arg__` 源码文本；仍失败则显示 `—`，不抛出异常。
- 参数表中：类型缺失显示 `—`；默认值缺失（必填）显示 `—`；默认值用 `repr(value)` 表示（字符串带引号），过长单行截断并加 `…`。表格单元格中的 `|` 与换行按 §2.6 转义。
- 参数种类标签：`positional-only`、`positional-or-keyword`、`var-positional`、`keyword-only`、`var-keyword`；签名文本使用 `/` 与 `*` 分隔标记（复用 `inspect.Signature` 格式化）。
- 返回类型缺失时不输出 `**Returns:**` 行；明确注解为 `None` 时输出 `None`。
- 类字段无注解时若类属性存在，类型列填 `type(value).__name__`（枚举成员等复杂对象可留空 `—`）；有注解时以注解为准。
- 类 docstring 缺失时可回退使用 `__init__.__doc__` 作为类说明（与 CPython pydoc 习惯一致），不重复在构造器节重复显示同一段。

### 2.6 Markdown 输出约定

**通用规则**：

- 始终使用 `\n` 行尾；渲染结果末尾恰有一个 `\n`；不输出 BOM。
- 标题默认英文，便于跨语言工具与静态站点解析；docstring 原样保留原文（中文/英文均可）。docstring 经 `inspect.cleandoc` 清理后作为 Markdown 正文输出，不包裹引用块、不再次转义，保留其中的列表/代码块/段落。
- 标题前可插入显式锚点 `<a id="..."></a>` 供目录链接；锚点由标题文本生成：保留字母/数字/中文，其余折叠为 `-`，去首尾 `-`，同名追加 `-2`、`-3`。
- 行内代码统一用反引号包裹；若内容包含反引号，则使用比最长连续反引号多一个的围栏，并在首尾按需补空格。
- 表格单元格转义：`|` → `\|`；换行 → `<br>`；类型/签名中的 `<`、`>`、`&` 保持原样（Markdown 表格中合法）。
- 空表/空节省略，不输出“无内容”占位；摘要（`Summary`）取 docstring 首个非空行，去掉多余空白并截断至约 120 字符（超出加 `…`），无摘要显示 `—`。
- 成员顺序：类方法/属性/字段默认按名称字典序；模块有 `__all__` 时按 `__all__` 顺序，否则按名称字典序。输出不包含时间戳、随机 ID 或绝对路径以外的环境信息（`Source` 仅在可取得 `__file__`/`co_filename` 时输出，取不到则省略该字段）。

**类文档骨架**（`render_class`，H1 起始）：

```markdown
# Class example.DocClass

<a id="description"></a>
## Description

<类的 cleandoc docstring 原文>

**Module:** `example`
**Source:** `example.pyl:12`
**Bases:** `Base`

<a id="constructor"></a>
## Constructor

### `DocClass(a: int, b: str = 'x', *args: int, flag: bool = False, **kwargs: object)`

<__init__ docstring（若与类文档不同）>

**Parameters**

| Name | Kind | Type | Default |
|---|---|---|---|
| `a` | positional-or-keyword | `int` | — |
| `b` | positional-or-keyword | `str` | `'x'` |

<a id="attributes"></a>
## Attributes

| Name | Type | Default | Defined in | Description |
|---|---|---|---|---|
| `count` | `int` | — | `DocClass` | — |
| `label` | `str` | `'demo'` | `DocClass` | — |

<a id="methods"></a>
## Methods

### `method(x: int = 1) -> str`

**Kind:** instance method  ·  **Defined in:** `Base`

**Parameters**

| Name | Kind | Type | Default |
|---|---|---|---|
| `x` | positional-or-keyword | `int` | `1` |

**Returns:** `str`

<method docstring 原文>

### `property size -> int`

**Kind:** property (read-write)  ·  **Defined in:** `DocClass`

**Returns:** `int`

<property docstring 原文>

**Setter:** `setter(value: int)`

<setter docstring 原文（若与属性文档不同）>

<a id="nested-classes"></a>
## Nested Classes

| Name | Summary |
|---|---|
| `Inner` | 嵌套类首行摘要 |
```

**函数文档骨架**（`# Function <module>.<qualname>`）：`Source`、一行签名代码块、`Description`、`Parameters` 表、`Returns`、`Kind`（function / static method / class method / builtin / generator function / async function）。

**模块文档骨架**（`render_module`）：

```markdown
# Module example

<模块 docstring 原文（若存在）>

**Source:** `example.pyl`

## Contents

| Kind | Name | Summary |
|---|---|---|
| Class | [DocClass](#class-docclass) | 类摘要 |
| Function | [compute](#function-compute) | 函数摘要 |

## Classes

## Class DocClass（H2 子节，内部为降一级的类文档）

## Functions

### `compute(a: int, b: str = 'x') -> list`

## Data

| Name | Type | Value | Summary |
|---|---|---|---|
| `VERSION` | `str` | `'1.0'` | — |
```

模块内嵌类/函数继承外部类的成员按 §2.4 规则；`Contents` 锚点与各节标题一致。

**数据文档骨架**（目标为模块变量/非可调用对象）：`# Data <module>.<name>`，列出 `Type`、`Value`（`repr` 单行截断）与摘要（可取值的 `__doc__`，没有则省略）。

### 2.7 CLI 设计

命令行入口复用现有 `-m MODULE` 机制（`cli/pylua_main.cpp`：导入模块并调用其 `main()`，`sys.argv = ['pydoc', ...]`），模块内用 `argparse` 解析（与 `venv.main` 一致，`prog='pydoc'`）：

```text
pylua -m pydoc [options] TARGET...
```

| 参数 | 语义 |
|---|---|
| `TARGET...` | 一个或多个目标：模块名（`sysconfig`）、点分对象（`sysconfig.EnvBuilder`、`mymod.Outer.Inner.method`）；不支持文件路径 |
| `-o FILE` / `--output FILE` | 将**单个**目标的 Markdown 写入 `FILE`（UTF-8、LF）；多目标同时指定 `-o` 报错退出 2 |
| `-w` | 对每个目标在当前工作目录写 `<安全文件名>.md`（点分名保留 `.`、字母数字、`_`、`-`，其他字符替换为 `_`，如 `sysconfig.EnvBuilder.md`） |
| `--include-private` | 包含 `_` 开头的私有/dunder 成员（构造器仍不重复列出 `__init__`） |
| `--no-inherited` | 不包含继承成员，默认包含继承成员 |
| `-h` / `--help` | 打印帮助 |

行为约定：

- 无 `-o`/`-w` 时输出到 `sys.stdout`；多目标时每个目标文档之间以 `\n---\n\n` 分隔。
- 目标无法定位、模块导入失败（`ErrorDuringImport`）或未知对象：错误信息写 `sys.stderr`，`sys.exit(2)`；部分目标成功、部分失败时不写半成品文件（先全部解析/渲染再落盘，或明确失败退出）。
- `-o` 与 `-w` 同时给出时以参数错误退出 2。
- **不提供** `-b`（HTTP 服务）、`-g`（GUI）、`-p`（端口/分页）、`-k`（关键字检索）等选项；argparse 对未知选项返回非 0（退出码 2），确保不存在任何在线/监听能力。
- 成功时 `main` 返回 None（退出码 0）；写入失败（权限/路径不存在）打印错误并以非零码退出。

---

## 3. 使用说明与示例

> 以下示例均可直接运行。示例中的临时模块需位于 `sys.path`（当前目录或 `PYLUAPATH`）或使用点分路径导入。

### 3.1 生成单个类的文档

```python
import pydoc


class Base:
    """基础组件。"""

    def ping(self, times: int = 1) -> str:
        """返回重复的提示文本。"""
        return 'pong' * times


class DocClass(Base):
    """演示用文档类。

    支持字段、方法、属性与继承成员的文档生成。
    """

    count: int
    label: str = 'demo'

    def __init__(self, a: int, b: str = 'x', *args: int,
                 flag: bool = False, **kwargs: object) -> None:
        """构造 DocClass。"""
        self.a = a
        self.b = b

    def method(self, x: int = 1) -> str:
        """把一个整数转成字符串。"""
        return str(x)

    @staticmethod
    def helper(name: str) -> str:
        """静态辅助方法。"""
        return name.upper()

    @classmethod
    def build(cls, a: int) -> 'DocClass':
        """按整数构造实例。"""
        return cls(a)

    @property
    def size(self) -> int:
        """当前大小。"""
        return self.a


# 1) 直接渲染为 Markdown 字符串
md = pydoc.render_doc(DocClass)
print(md)

# 2) 写入文件（UTF-8、LF）
pydoc.write_markdown(DocClass, 'docs/api/DocClass.md')

# 3) 通过点分名字符串指定类（需要模块可导入）
pydoc.write_markdown('mymodule.DocClass', 'DocClass.md')

# 4) 输出到自定义流
import io
buf = io.StringIO()
pydoc.doc(DocClass, output=buf)
text = buf.getvalue()
```

类文档结果包含：类摘要与描述、`Module`/`Source`/`Bases`、构造器签名与参数表、字段表（`count` 仅注解、`label` 带默认值）、方法（含继承自 `Base` 的 `ping`，标注 `Defined in: Base`）、`staticmethod`/`classmethod`/`property` 以及嵌套类索引。默认不输出私有成员；需要时传 `include_private=True`。

### 3.2 生成模块与函数文档

```python
import pydoc

# 模块：按 __all__ 顺序（若存在）列出类、函数与数据
print(pydoc.render_module('sysconfig'))

# 函数/方法：签名、参数表、返回类型与 docstring
print(pydoc.render_doc('sysconfig.get_paths'))
print(pydoc.render_doc('inspect.Signature'))

# 只取单个对象并用点分路径定位
obj = pydoc.locate('sysconfig.get_path')
print(pydoc.describe(obj))     # ('function', 'get_path', <function ...>)
print(pydoc.render_doc(obj))
```

模块文档的 `Contents` 表提供目录链接；`Classes`、`Functions`、`Data` 分区分别展开完整细节。模块没有 docstring（例如仅含 `#` 头注释的常见 stdlib 文件）时，仅省略模块描述，不影响成员文档生成。

### 3.3 命令行导出

```bash
# 输出到标准输出（默认）
pylua -m pydoc sysconfig

# 生成类的单文件文档
pylua -m pydoc -o docs/api/DocClass.md mymodule.DocClass

# 按 CPython pydoc -w 习惯在当前目录生成 <目标>.md
pylua -m pydoc -w sysconfig.EnvBuilder
# 生成 ./sysconfig.EnvBuilder.md

# 同时导出多个模块/对象（stdout 以 --- 分隔；仅 -w 可多目标）
pylua -m pydoc sysconfig sysconfig.EnvBuilder

# 包含私有成员 / 不展开继承成员
pylua -m pydoc --include-private mymodule.DocClass
pylua -m pydoc --no-inherited mymodule.DocClass

# 错误示例：无在线服务选项
pylua -m pydoc -b sysconfig     # 未知选项，退出码 2，不监听端口
```

在脚本中批量导出模块内所有公开类：

```python
import inspect
import pydoc
import mymodule

for name, obj in inspect.getmembers(mymodule, inspect.isclass):
    if obj.__module__ != mymodule.__name__ or name.startswith('_'):
        continue
    pydoc.write_markdown(obj, 'docs/api/%s.md' % (name,))
```

### 3.4 与 `help()` 的协作

- `_prelude.pyl` 的内建 `help(obj)` 保持现状（终端快速查看 `__doc__`），不做改动。
- 需要结构化文档（参数类型、返回类型、继承与 Markdown 文件）时使用 `import pydoc` 或 `pylua -m pydoc`。
- 文档生成结果适合作为文件提交到仓库文档目录，也可交给外部静态站点工具（如 MkDocs）渲染，本模块不生成站点、不启动服务。

---

## 4. 实现边界与已知限制

| 限制 | 表现 | 说明/后续方向 |
|---|---|---|
| 无在线功能 | 无 HTTP 服务、无浏览器/GUI、无端口 | 明确非目标；`-b`/`-g`/`-p` 为未知选项 |
| 无 `-k` 全库检索 | 无法按关键字搜索模块说明 | 首版不做，避免大量导入副作用 |
| 仅 Markdown | 不输出 HTML/reST/纯文本 | 需要其他格式可由外部工具转换 Markdown |
| 模块 docstring 依赖源码字符串 docstring | 多数 stdlib 文件用 `#` 头注释，模块无描述 | 不解析注释；可在后续为文档化模块补充字符串 docstring |
| 源码注释不可见 | 类/函数旁的 `#` 注释不会出现在文档中 | 运行期只能读取 docstring |
| `.pyi` 不参与 | `_prelude`/`threads`/`thread_shared` 等热模块无运行时 docstring | `.pyi` 仅外部 IDE/类型检查使用（见[标准库说明 §2](../标准库说明.md)） |
| 内建/原生函数无参数元数据 | 签名显示 `(*args, **kwargs)`，无参数表明细 | 不伪造参数；如需详细文档，后续可为原生函数增加签名元数据 |
| 不解析 docstring 中的参数说明 | 参数说明表只含签名元数据，不解析 `:param:`/`Args:` | 避免引入不稳定的文档字符串方言解析 |
| 前向引用未定义 | 注解显示源码文本（如 `Missing`） | 不抛错；求值失败按字符串展示 |
| 注解源码文本保真 | 显示源码写法（如 `typing.Dict[str, int]`） | 与 `annotationlib.Format.STRING` 一致 |
| 继承的重复/覆盖 | 同名成员只展示子类覆盖后的定义 | 沿 MRO 首次定义优先；`--no-inherited` 可只看本类 |
| 自定义描述符/元类动态属性 | 只处理 `cls.__dict__`、`__annotations__`、`__slots__` 与标准描述符 | 不主动调用任意描述符的 `__get__`，避免副作用 |
| dataclass/enum | 通过普通类注解与类属性展示字段/成员 | 不依赖 `dataclasses`/`enum` 私有协议；特殊默认工厂显示为对象 repr |
| 文件写入 | 不自动创建父目录；失败抛 `OSError`/CLI 非零退出 | 由调用方确保目标目录存在 |
| 文件编码/行尾 | 固定 UTF-8 无 BOM、LF | `write_markdown` 使用 `newline='\n'` |
| 版本/时间 | 输出不包含 PyLua 版本号或生成时间 | 保证相同源码生成结果可重复 |
| 非 `object` 的循环引用 | 类属性/嵌套类循环引用由 visited 集合防护 | 不无限递归；重复目标按首次输出 |

上述限制已同步写入[已知问题](../已知问题.md) 与[标准库说明](../标准库说明.md) 的 `pydoc` 条目。

---

## 5. 测试与验收

### 5.1 用例与覆盖

1. **辅助模块** `tests/suite/helper_pydoc_983.pyl`（无 `.out`，由 runner 预编译作为被导入辅助模块）：
   - 模块 docstring、`__all__`、模块级注解与常量；
   - 基类 `Base`（公开方法/docstring/字段）；
   - `DocClass(Base)`：类 docstring、构造器（仅位置参数、关键字参数、`*args`、`**kwargs`、默认值、类型注解）、仅注解字段、带默认值字段、`staticmethod`、`classmethod`、`property`（含 setter）、私有方法、嵌套类、抽象方法、前向引用注解，以及包含 `|`/反引号/换行的默认值或 docstring 用于转义验证。
2. **主用例** `tests/suite/983_pydoc_markdown.pyl` + 固定 `.out`：
   - `render_doc(DocClass)` 的完整 Markdown 快照，覆盖构造器、字段表、继承成员 `Defined in`、方法节、property 读写、静态/类方法、嵌套类、过滤规则；
   - `include_private=True`、`include_inherited=False` 行为；重复渲染完全一致；结果仅含 `\n` 且末尾恰一个换行；
   - 注解回退：`typing.Dict[str, int]` 源码文本、未定义前向引用不崩、无注解显示 `—`、默认值 `repr` 与表格 `|`/换行转义、反引号围栏正确；
   - 模块文档：`__all__` 顺序、模块 docstring、`Contents` 链接、类/函数/数据分区、无 `__all__` 时跳过模块对象/私有名、无 docstring 模块不报错、`sysconfig` 冒烟；
   - 定位与错误：`locate` 点分解析、`render_doc('不存在模块_983')` 抛 `ErrorDuringImport`、缺失属性抛 `AttributeError`、`write_markdown` 文件内容与 `render_doc` 一致且 LF、`doc(..., output=StringIO)` 输出一致；
   - CLI（`subprocess.run([os.path.abspath(sys.executable), '-m', 'pydoc', ...], cwd=临时目录, capture_output=True, encoding='utf-8')`）：stdout 渲染、`-o` 文件、`-w` 生成 `<目标>.md`、未知目标退出码非 0 且 stderr 有信息、`-b` 退出码非 0；
   - 使用 `build/_983_pydoc` 临时目录并在结束时清理，避免留下测试产物。
3. **回归**：`import pydoc` 不影响 `inspect`/`typing`/`annotationlib`/`help()` 现有行为；运行 306/438/542 等注解/内省用例与全量套件。

### 5.2 登记与文档同步

- `tools/embed_stdlib.py`：`LAZY` 增加 `"pydoc"`（否则 embed 构建未登记模块守卫 FATAL）。
- `src/runtime/stdlib_sys.cpp`：`sys.stdlib_module_names` 的 `NAMES[]` 增加 `"pydoc"`。
- `docs/标准库说明.md`：§3.2 类型与抽象相关条目已补 `pydoc` 接口与限制摘要。
- `docs/使用说明.md`：`-m` 示例与模块速查表已补 `pylua -m pydoc` 用法。
- `docs/已知问题.md`：已登记 §4 的限制（无在线功能、`-k` 不做、内建签名回退、`.pyi`/注释不参与等）。
- `docs/子模块/README.md`：§1.5 已增加本文档索引。

### 5.3 验收标准

- `PYLUA_SUITE_ONLY=983 ./build/pylua --test-suite tests/suite` 通过，且全量套件无回归。
- 手工冒烟通过：`./build/pylua -m pydoc sysconfig`、`./build/pylua -m pydoc -w sysconfig.EnvBuilder`、`./build/pylua -m pydoc -b foo`（非零退出且无监听）。
- 生成文件为 UTF-8 无 BOM、LF 行尾、单文件自包含 Markdown；同一输入重复生成字节一致。
- `./build.sh check` 通过（仅 `stdlib_sys.cpp` 名单改动；无 GM/GC 相关变更）。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)：标准库分层、模块清单与维护约定（`pydoc` 已在 §3.2 列出）。
- [使用说明](../使用说明.md)：CLI `-m MODULE` 机制与常用命令。
- [已知问题](../已知问题.md)：运行期限制与偏差登记。
- [typing类型化系统设计及使用说明](typing类型化系统设计及使用说明.md)：PEP 649 注解模型、`annotationlib.Format` 与 `typing.get_type_hints`。
- [框架元编程设计及使用说明](../框架元编程设计及使用说明.md)：类创建、描述符协议与属性访问规则。
- [语言规范](../语言规范.md)：语法、类型与运行时语义。
- [pdb_bdb调试使用说明](../pdb_bdb调试使用说明.md)：另一类开发工具模块的 CLI/裁剪约定参考。

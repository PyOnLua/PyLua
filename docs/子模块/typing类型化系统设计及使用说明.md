# typing 类型化系统设计与使用说明

> 范围：PyOnLua 的 Python 类型系统运行时——PEP 649/749 注解模型、PEP 695/696 类型参数与类型别名语法、PEP 484/585/604/612/646/647/742/747 类型对象、`typing` / `_typing` / `annotationlib` / `types` 分层、`@typed` 运行时校验，以及与 `dataclasses`、描述符和 ORM 的注解互操作。
> 口径：**运行时类型对象 + 惰性注解 + 轻量运行时校验**，不是静态类型检查器；静态检查由外部工具（mypy/pyright 等）负责，本仓不内置。
> 主要源码：`stdlib/typing.pyl`、`stdlib/_typing.pyl`、`stdlib/annotationlib.pyl`、`stdlib/types.pyl`、`stdlib/_prelude.pyl`、`src/compiler/cg_func_class.cpp`、`src/compiler/cg_expr.cpp`、`src/core/obj_attr.cpp`。
> 回归用例：`tests/suite/273_typed.pyl`、`438_annotations.pyl`、`439_posonly_typeparams.pyl`、`440_type_alias.pyl`、`441_typing.pyl`、`493_audit_p0_p1_p2.pyl`、`501_remaining_audit_fixes.pyl`、`706_stdlib_round9.pyl`、`733_descriptor_protocol.pyl`、`756_audit_p1_regress.pyl`、`762_audit_core_types.pyl`、`789_audit_compiler_format.pyl`。
> 相关文档：[框架元编程设计及使用说明](../框架元编程设计及使用说明.md)、[语言规范](../语言规范.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[ORM兼容架构设计](../ORM兼容架构设计.md)、[VM整体架构与程序流程](../VM整体架构与程序流程.md)。

---

## 1. 定位、目标与能力边界

### 1.1 设计定位

PyOnLua 的 `typing` 目标不是复刻 CPython 的全部静态语义，而是提供框架和业务代码在运行期所需的类型系统基础：

1. **类型对象可运行**：`List[int]`、`dict[str, int]`、`int | str`、`Optional[int]`、`Annotated[...]`、`Literal[...]`、`TypeVar`/`Generic`/`Protocol`/`TypedDict`/`NamedTuple`/`NewType` 等在运行期可构造、可比较、可内省。
2. **注解惰性求值**：按 PEP 649/749 模型，函数/类/模块注解在首次访问 `__annotations__` 时才求值并缓存，支持 `VALUE`、`STRING`、`FORWARDREF` 三种格式。
3. **PEP 695/696 语法可用**：`def f[T](...)`、`class C[T]:`、`type X = ...`、`type X[T] = ...` 由编译器直接支持，类型参数在独立作用域创建，不泄漏到外层。
4. **渐进类型与运行时辅助**：`typing` 提供 `cast`、`assert_type`、`overload`、`final`、`override`、`runtime_checkable` 等静态/运行时辅助；额外提供 `@typed` 作为可选的轻量运行时参数/返回值检查（PyOnLua 扩展）。
5. **框架互操作**：`dataclasses`、描述符、ORM/数据建模框架通过 `__annotations__` / `annotationlib.get_annotations` / `typing.get_type_hints` 读取类型信息；`Annotated` 元数据可用于携带列映射、校验器等附加信息。

### 1.2 能力矩阵

| 能力 | 状态 | 说明 |
|---|---|---|
| PEP 649/749 惰性注解 | **已支持** | 编译器为每条注解生成 thunk，`__annotate__(format)` 按需求值；`__annotations__` 缓存；`VALUE`/`STRING`/`FORWARDREF` 三种格式 |
| `from __future__ import annotations` | **已支持** | 注解按源码字符串形式生成；`get_annotations(..., Format.STRING)` 返回源码文本，`get_type_hints` 负责解析 |
| PEP 695 类型参数 `def f[T]` / `class C[T]` | **已支持** | 类型参数作用域、`__type_params__`、上界/默认值 thunk、隐式 `Generic` 基类、泛型方法不继承类型参数 |
| PEP 695 `type X = ...` 类型别名 | **已支持** | `TypeAliasType`、右值惰性 thunk、`__value__`/`evaluate_value()`、泛型别名下标与 `|` 并集 |
| `TypeVar` / `ParamSpec` / `TypeVarTuple` | **已支持（有边界）** | 约束、上界、默认值、协变/逆变、`P.args`/`P.kwargs`、`Unpack[Ts]`；`ParamSpec(bound=...)` 当前只收参不暴露 `__bound__` |
| 泛型别名 / 并集 | **已支持** | 内建 `list[int]` 走 `types.GenericAlias`；`int | str`/`Union[...]` 走 `types.UnionType`（`typing.Union is types.UnionType`）；`typing.List[int]` 走 `_GenericAlias` |
| 特殊形式 | **已支持** | `Any`、`Never`、`NoReturn`、`Self`、`LiteralString`、`ClassVar`、`Final`、`Optional`、`Literal`、`TypeAlias`、`Concatenate`、`TypeGuard`、`TypeIs`、`TypeForm`、`Annotated`、`Unpack`、`Required`、`NotRequired`、`ReadOnly` 等 |
| `Protocol` | **已支持** | 静态结构子类型；`@runtime_checkable` 提供 `isinstance`/`issubclass` 成员存在性检查；`is_protocol`、`get_protocol_members` |
| `TypedDict` / `NamedTuple` / `NewType` | **已支持** | 运行时分别为 `dict` 子类、`tuple` 子类、恒等可调用对象；类型信息可通过注解内省 |
| `get_type_hints` / `get_origin` / `get_args` | **已支持** | 支持函数/类/模块、继承注解、字符串/ForwardRef、`include_extras`、`format=`、PEP 695 类型参数 |
| `annotationlib` | **已支持（有偏差）** | `Format`、`ForwardRef`、`get_annotations`、`call_annotate_function`、`call_evaluate_function`、`type_repr`、`annotations_to_string` |
| `@typed` 运行时校验 | **已支持（轻量）** | 基于注解字典做参数/返回值基类型检查；不检查泛型元素、未知类型名放行；PyOnLua 扩展，非 CPython |
| 静态类型检查 | **不内置** | 依赖外部 mypy/pyright；本仓只提供运行期对象与注解内省，不执行静态分析 |
| `cast`/`assert_type`/`final`/`override`/`dataclass_transform` | **仅静态/标记** | 运行时只返回原值或写标记属性，不做强制检查 |

### 1.3 非目标与边界

- 不实现静态类型检查器、类型推断器、mypy/pyright 插件；`typing` 的类型对象主要用于运行期内省、框架集成和可选 `@typed` 校验。
- 不实现 CPython 3.15 的完整 `annotationlib` 源码串反解析器；`Format.STRING` 返回注解源码原文（本仓编译器直接生成三种格式）。
- 不实现 `typing_extensions` 全部 API；部分 CPython 3.15 私有/边缘行为、错误文案和 repr 细节不逐字对齐。
- 不提供 `ParamSpec` 的完整方差/上界语义；不提供 `TypedDict` 的运行时键/值校验；`Protocol` 运行时只检查成员存在性，不检查签名。
- 不提供旧式 `Generic[*Ts]` / `tuple[*Ts]` 下标星号语法（解析器限制）；PEP 695 的 `class C[*Ts]` / `def f[*Ts]` 语法可用。

---

## 2. 总体架构与关键设计

### 2.1 分层结构

```text
用户代码 / 框架（dataclasses、ORM、校验器、依赖注入）
  │  注解语法：x: T、def f(x: T) -> U、class C[T]、type X = ...
  ▼
编译器（src/compiler）
  ├─ 注解模型：每条注解 → (name, source, thunk)，登记进 __annotate__(format)
  ├─ 类型参数作用域：匿名 <typeparams> 包装函数，创建 T / *Ts / **P
  ├─ type X = ...：脱糖为 __type_alias__(name, thunk, qualname, type_params)
  └─ 函数/类/模块对象挂 __annotate__、__type_params__
  ▼
运行时（src/core/obj_attr.cpp、_prelude.pyl）
  ├─ __annotations__ 惰性求值与缓存；赋值/删除语义；__annotate__ 不继承
  ├─ __TypeVar__ / __ParamSpec__ / __TypeVarTuple__ / __TypeAliasType__
  ├─ __NoDefault__ / __NoExtraItems__（typing 侧）
  └─ __ann_new__ / __ann_add__、__type_var__、__param_spec__、__type_var_tuple__
  ▼
脚本层
  ├─ annotationlib：Format / ForwardRef / get_annotations / type_repr / annotations_to_string
  ├─ types：GenericAlias（list[int]）、UnionType（int | str）、NoneType 等
  ├─ _typing：TypeVar/ParamSpec/TypeVarTuple/TypeAliasType/NoDefault 再导出、Union 别名、Generic、ParamSpecArgs/Kwargs
  └─ typing：公共类型对象、特殊形式、Protocol/TypedDict/NamedTuple/NewType、get_type_hints、@typed
```

### 2.2 注解模型（PEP 649/749）

#### 编译器生成的注解结构

- 每条注解在编译期被表示为 `(name, source, thunk)`：
  - `name`：参数名或 `'return'` / 类/模块字段名；
  - `source`：注解表达式源码原文（用于 `Format.STRING`）；
  - `thunk`：无参嵌套函数，捕获定义处作用域；调用时才求值（支持前向引用、局部类型参数、闭包变量）。
- 带注解的 `def` 在函数对象上挂 `__annotate__(format)`（并写 `__ann_owner__` 指向所属函数）；类体和模块的注解语句把 `__annotate__` 放在类/模块命名空间中。没有注解的函数/类/模块不生成 `__annotate__`（类体注解也不会泄漏到模块 `__annotate__`，见 `789_audit_compiler_format.pyl`）。
- `_prelude.pyl` 的 `__ann_new__(owner)` / `__ann_add__(ann, name, src, thunk, owner)` 负责组装 `__annotate__`：
  - `format=1`（VALUE）：逐条调用 thunk 求值；
  - `format=4`（STRING）：返回 `{name: source}`；
  - `format=3`（FORWARDREF）：逐条调用 thunk，捕获 `NameError` 时把**整条**注解替换为 `annotationlib.ForwardRef(source, owner=owner_obj, is_argument=False)`；
  - 其他 format 抛 `ValueError`。

#### 缓存与赋值/删除语义

- 函数 `__annotations__` 存在函数槽中；类/模块 `__annotations__` 存在类字典/模块全局表。首次访问 `__annotations__` 时调用 `__annotate__(Format.VALUE)` 并缓存结果。
- 给 `__annotations__` 赋值即视为缓存写入，同时把 `__annotate__` 置为 `None`；删除 `__annotations__` 后下次访问会重新计算（类上从未缓存过时删除会抛 `AttributeError: __annotations__`）。
- `__annotate__` 不随继承复制：子类默认没有自己的 `__annotate__`（为 `None`/不在 `__dict__`），`get_annotations(Sub)` 只反映子类自身注解；`get_type_hints` 才会沿 MRO 汇总父类注解。
- 注解表达式在定义时不求值（除非 `from __future__ import annotations` 走字符串路径）；名字错误延迟到首次访问 `__annotations__` 或显式求值格式时才出现。

#### `annotationlib` 格式与差异

`annotationlib.Format` 取值与 CPython 一致，但本仓是手写 `_FormatMember` 整数枚举（非 `enum.IntEnum`）：

| 成员 | 值 | 说明 |
|---|---:|---|
| `VALUE` | 1 | 正常求值注解字典；字符串注解保持字符串（不递归 eval） |
| `VALUE_WITH_FAKE_GLOBALS` | 2 | CPython 内部格式；本仓 `get_annotations`/`call_annotate_function` 拒绝 |
| `FORWARDREF` | 3 | 求值；无法解析的整条注解变为 `ForwardRef(源码)` |
| `STRING` | 4 | 返回注解源码字符串字典（不做 CPython 式反解析规整） |

- `Format` 成员支持与 `int` 比较、`int()`、`str()`（数字）、`repr()`（`<Format.FORWARDREF: 3>`）、哈希；`Format(3)` 返回成员，非法值抛 `ValueError`。
- `ForwardRef` 字段：`__forward_arg__`、`__forward_module__`、`__forward_is_argument__`、`__forward_is_class__`、`__owner__`、`__resolved_str__`、`__forward_code__`；方法 `evaluate(globals=None, locals=None, type_params=None, owner=None, format=Format.VALUE)`、`copy_with_module(module)`；相等性比较包含 arg/module/is_class/owner，哈希取 arg/module/is_class。
- `get_annotations(obj, *, globals=None, locals=None, eval_str=False, format=Format.VALUE)` 的对象可为模块/类/函数；VALUE 优先 `__annotations__` 缓存，FORWARDREF 优先尝试缓存再调 `__annotate__`，STRING 优先 `__annotate__(4)` 再回落 `annotations_to_string`。`eval_str=True` 仅配合 `VALUE`。
- 本仓与 CPython 的已知差别：
  - `STRING` 返回源码原文（如 `'int'`），CPython 返回规整后的文本；`from __future__ import annotations` 下嵌套字符串注解可能表现为 `"'X'"`。
  - `FORWARDREF` 对整条注解回退为单个 `ForwardRef`（CPython 可定位到 `list[Missing]` 中缺失子表达式并生成 `list[ForwardRef('Missing')]`）。
  - 引擎 `eval` 不接收独立 `locals`；`ForwardRef.evaluate`/`get_type_hints` 会把 `locals` 合并进 `globals`，类体局部名参与求值的细节与 CPython 不同。
  - 本解释器的 `__annotate__` 原生支持三种格式，可直接调用；CPython 直接调用非 VALUE 格式可能抛 `NotImplementedError`，可移植代码应统一走 `annotationlib.get_annotations`。

### 2.3 PEP 695/696 类型参数与类型别名

#### 类型参数作用域

- `def f[T](...)` / `class C[T]:` 由编译器编成一个匿名 `<typeparams>` 包装函数（独立作用域）：
  - 类型参数通过 `__type_var__(name, bound_thunk, default_thunk)`、`__param_spec__`、`__type_var_tuple__` 创建；
  - 上界/默认值是 thunk（取属性时才求值）；无默认值时 `__default__` 为 `typing.NoDefault`，`has_default()` 为 `False`；
  - 函数/类对象写入 `__type_params__` 元组；PEP 695 泛型类隐式继承 `typing.Generic`（排在显式基类之后），`__orig_bases__` 记录 `Generic[...]` 形式；
  - 方法自身的 `__type_params__` 为 `()`（不继承类的类型参数）；类型参数不泄漏到外层 `globals()`；装饰器看到的是已创建类型参数作用域后的函数对象。
- 类型参数对象位于 `_prelude.pyl`，公开名由 `_typing`/`typing` 再导出：
  - `TypeVar`：`__name__`、`__constraints__`、`__bound__`、`__default__`、`has_default()`、`__covariant__`、`__contravariant__`、`__infer_variance__`、`evaluate_bound/constraints/default()`；repr 按方差显示 `+T`/`-T`/`~T`，PEP 695 的 `infer_variance=True` 显示裸名 `T`。
  - `ParamSpec`：`__name__`、`__default__`、`has_default()`、`args`/`kwargs`（返回 `ParamSpecArgs`/`ParamSpecKwargs`）；当前实现接收 `bound` 但不保存 `__bound__`，也无协变/逆变标志。
  - `TypeVarTuple`：`__name__`、`__default__`、`has_default()`；通过 `Unpack[Ts]` 或 PEP 695 的 `*Ts` 展开。
  - `TypeAliasType`：`__name__`、`__qualname__`、`__module__`、`__type_params__`、`__parameters__`、`__value__`、`evaluate_value()`；右值惰性求值并缓存（抛错不缓存）。
  - `NoDefault`：哨兵对象，repr 为 `typing.NoDefault`；`NoExtraItems` 是 `typing` 的另一个哨兵（用于 `TypedDict(extra_items=...)`）。
- 参数替换协议：`__typing_subst__`、`__typing_prepare_subst__` 用于泛型别名下标/并集成员替换；`_collect_type_parameters` 收集 `__parameters__` 并校验默认值顺序（必填参数不能跟在带默认值的参数后，带默认值参数不能跟在 `TypeVarTuple` 后）。

#### 类型别名语句

- `type X = ...` / `type X[T] = ...` 脱糖为 `X = __type_alias__(name, value_thunk, qualname, type_params)`；`value_thunk` 捕获定义处作用域，首次访问 `__value__` 才求值，异常不缓存。
- 公开 `typing.TypeAliasType(name, value)` 的第二参是**已求值对象**，不是 thunk；编译器路径使用 `__AliasThunk__` 区分。
- 泛型别名 `X[int]` 返回 `typing._GenericAlias(X, args)`，`__origin__` 是别名本体 `X`（`X[int].__origin__ is X`）；非泛型别名下标抛 `TypeError('Only generic type aliases are subscriptable')`。
- `TypeAliasType | T` 会构造并集，但**不会自动展开别名的右值**（例如 `type Alias = int; Alias | str` 的并集成员是 `Alias` 与 `str`，与 `Union[int, str]` 不相等）；需要展开时显式使用 `Alias.__value__` 或 `Union[Alias.__value__, str]`。
- `TypeAliasType` 的泛型下标当前不校验元数（与 CPython 3.15 实测一致）；别名对象不可调用（`callable(X) is False`）。

### 2.4 泛型别名与并集

#### `types.GenericAlias`（内建容器）

- `list[int]`、`dict[str, int]`、`tuple[int, ...]`、`type[int]` 等由内建容器的 `__class_getitem__` 创建 `types.GenericAlias`。
- 属性：`__origin__`、`__args__`、`__parameters__`（由 `_free_params` 收集自由 `TypeVar`/`ParamSpec`/`TypeVarTuple`，支持递归别名）、`__unpacked__`、`__module__`（转发 origin）。
- 行为：`__getattr__` 转发到 origin；`__call__` 转发 `origin(*args, **kw)`（如 `list[int]([1])`）；`__mro_entries__` 作为基类展开为 `(origin,)`；`__getitem__` 支持二次特化（`list[T][int]` → `list[int]`），无自由参数时抛 `TypeError`（`type` 特例除外）；`__or__` 构造并集；`__eq__`/`__hash__` 按 `(origin, args)`。
- `typing.List[int]` / `typing.Dict[str, int]` 不是 `types.GenericAlias`，而是 `typing._GenericAlias`（origin 为 `list`/`dict`，repr 带 `typing.` 前缀）；`get_origin(List[int]) == list`。

#### `types.UnionType`（`typing.Union`）

- CPython 3.15 起 `typing.Union` 与 `types.UnionType` 是同一个类（`typing.Union is types.UnionType`）；`int | str` 由类的 `__or__`/`TypeVar.__or__`/`GenericAlias.__or__` 等构造。
- `_make_union` 行为：`None` 转 `NoneType`；字符串转 `annotationlib.ForwardRef`；扁平化嵌套并集；按出现顺序去重（不做子类吸收，`int | object` 保留两项）；折叠成单个类型时返回该类型本身。
- 属性/行为：`__args__`、`__parameters__`（自由类型参数）、`__or__`/`__ror__`、`__getitem__` 按 `__parameters__` 特化；`__eq__` 按成员集合比较（交换律：`Union[int, str] == Union[str, int]` 为真），`__hash__` 取 `frozenset(__args__)`；`__repr__` 为 `int | str`。
- `typing.Union[int, str]`、`typing.Optional[int]`、`typing.List[int] | None` 都产出 `UnionType`；`get_origin(Union[int, str])`/`get_origin(int | str)`/`get_origin(Optional[int])` 都是 `typing.Union`（即 `types.UnionType`），`get_args(Optional[int])` 为 `(int, NoneType)`。
- `typing._UnionGenericAlias` 仅保留兼容 shim（访问会发弃用警告），不是主路径。

#### `typing` 泛型别名与特殊形式

- `_GenericAlias`：参数化 `typing.List`/`typing.Dict`/用户 `Generic` 类/`Final[int]`/`ClassVar[int]`/`TypeGuard[int]`/`TypeIs[int]`/`TypeForm[int]`/`Concatenate[...]` 等；字段 `__origin__`/`__args__`/`__parameters__`；`__eq__`/`__hash__` 按 `(origin, args)`；`__or__` 转并集；`__getitem__` 做类型参数替换并校验参数数量；`__mro_entries__` 支持作为基类；`__call__` 实例化 origin 并尝试写 `__orig_class__`。
- `_SpecialGenericAlias`：`List`/`Dict`/`Tuple`/`Callable`/`Type`/`Set`/`FrozenSet`/`Iterable`/`Mapping` 等 ABC 别名；带参数个数/默认参数（如 `Generator` 默认 `NoneType` 参数）；`List`/`Dict`/`Set`/`FrozenSet`/`Type` 不可直接实例化（`inst=False`），调用抛 `TypeError`；`isinstance([], List[int])` 等带下标泛型检查抛 `TypeError('Subscripted generics cannot be used with class and instance checks')`。
- `_CallableType`/`_CallableGenericAlias`：`Callable[[int], str]`、`Callable[..., int]`、`Callable[P, T]`、`Callable[Concatenate[int, P], T]`；内部参数扁平化并按需还原。
- `_TupleType`：`Tuple[int, str]`、`Tuple[int, ...]`（末尾 `...` 表示变长同类）。
- `_LiteralGenericAlias`：`Literal[...]` 按 `(值, 类型)` 去重/比较（`Literal[1]` 与 `Literal[True]` 不相等）；`get_origin(Literal[1]) is Literal`，`get_args` 为值元组。
- `_AnnotatedAlias`：`Annotated[T, meta...]` 的 `__origin__` 为 `T`，`__metadata__` 为元数据元组，嵌套 `Annotated` 扁平化；`get_origin(Annotated[int, 'm']) is Annotated`，`get_args` 返回 `(int, 'm')`；`get_type_hints(include_extras=False)` 会剥离 `Annotated` 元数据。
- `_UnpackGenericAlias`：`Unpack[Ts]` / `Unpack[tuple[int, str]]`；`__typing_unpacked_tuple_args__`、`__typing_is_unpacked_typevartuple__` 供泛型参数替换使用。
- `_SpecialForm`：不可实例化/不可继承/不可用于 `isinstance`/`issubclass` 的特殊形式（`Any` 为单独类，`Any()`/`isinstance(x, Any)` 抛 `TypeError`）；支持 `|` 转并集；部分形式支持下标（`Optional`、`Literal`、`Annotated`、`Final`、`ClassVar`、`TypeGuard`、`TypeIs`、`TypeForm`、`Concatenate`、`Unpack`、`Required`、`NotRequired`、`ReadOnly`），`NoReturn`/`Never`/`Self`/`LiteralString`/`TypeAlias` 不可下标。

### 2.5 公共对象与运行时行为

#### 类型参数与泛型容器

| 接口 | 说明 |
|---|---|
| `TypeVar(name, *constraints, bound=None, default=NoDefault, covariant=False, contravariant=False, infer_variance=False)` | 类型变量；按对象身份比较/哈希；约束、上界、默认值、方差；`__typing_subst__`/`__typing_prepare_subst__` 支持泛型替换 |
| `ParamSpec(name, default=NoDefault, *, bound=None)` | 参数规格变量；`P.args`/`P.kwargs`；用于 `Callable[P, T]`、`Concatenate`；当前 `bound` 不保存 |
| `TypeVarTuple(name, default=NoDefault)` | 类型变量元组；PEP 695 `*Ts` 或 `Unpack[Ts]` 展开；裸替换不支持 |
| `Generic` | 泛型基类；`class C(Generic[T])`；收集 `__parameters__`；禁止裸继承 `Generic`、重复 `Generic[...]`、参数不在 `Generic[...]` 列表等错误 |
| `Union` / `Optional` | `Union` 即 `types.UnionType`；`Optional[X]` 等价 `X | None`；支持前向引用/typing 别名并集（`706_stdlib_round9.pyl` 回归覆盖） |
| `AnyStr` | `TypeVar('AnyStr', bytes, str)` |
| `IO` / `BinaryIO` / `TextIO` | 泛型文件接口基类（`AnyStr`），含常用方法注解；用于静态类型与文档，不是运行时校验器 |
| `List`/`Dict`/`Tuple`/`Set`/`FrozenSet`/`Deque`/`DefaultDict`/`OrderedDict`/`Counter`/`ChainMap`/`Generator`/`AsyncGenerator`/`Type`/`Callable` 等 | 内建/`collections.abc` 的 typing 别名；`List[int]` 等可下标；`List` 等 `inst=False` 不可直接实例化 |
| `Iterable`/`Iterator`/`Sequence`/`Mapping`/`MutableMapping`/`MutableSequence`/`MutableSet`/`Collection`/`Container`/`Sized`/`Hashable`/`Reversible`/`Awaitable`/`Coroutine`/`AsyncIterable`/`AsyncIterator`/`AsyncGenerator`/`MappingView`/`KeysView`/`ItemsView`/`ValuesView`/`AbstractSet` | `collections.abc` 的 typing 别名 |
| `SupportsInt`/`SupportsFloat`/`SupportsComplex`/`SupportsBytes`/`SupportsIndex`/`SupportsAbs`/`SupportsRound` | `@runtime_checkable` 协议（结构检查） |
| `Pattern` / `Match` / `ContextManager` / `AsyncContextManager` / `ByteString` / `ForwardRef` | 通过 `typing.__getattr__` 惰性创建/导出；`ByteString` 带弃用警告 |

#### 特殊形式

| 形式 | 运行期语义/说明 |
|---|---|
| `Any` | 静态“任意类型”；运行期不能 `isinstance`/`issubclass`/实例化；`repr` 为 `typing.Any` |
| `Never` / `NoReturn` | 底类型/不返回标记；不可下标；仅静态语义 |
| `Self` | 返回当前类实例的标记；仅静态语义 |
| `LiteralString` | 字面量字符串标记；仅静态语义 |
| `ClassVar[T]` / `Final[T]` | 类变量/终值标记；`ClassVar`/`Final` 可作为泛型参数特殊形式，运行时无强制检查 |
| `Optional[T]` | 等价 `Union[T, NoneType]` |
| `Literal[...]` | 值类型；按 `(值, 类型)` 去重/比较 |
| `TypeAlias` | 旧式类型别名标记（`Predicate: TypeAlias = ...`）；不可下标 |
| `Concatenate[...]` | 与 `ParamSpec` 组合，末项必须是 `ParamSpec` 或 `...` |
| `TypeGuard[T]` / `TypeIs[T]` | 类型谓词返回类型标记；仅静态窄化语义 |
| `TypeForm[T]` | 类型表达式值标记（PEP 747）；仅静态语义 |
| `Annotated[T, meta...]` | 附加元数据；`__metadata__`、`get_origin`/`get_args`；`include_extras` 控制是否保留 |
| `Unpack[Ts]` / `Unpack[tuple[...]]` | 解包类型参数元组/元组类型 |
| `Required[T]` / `NotRequired[T]` / `ReadOnly[T]` | `TypedDict` 键限定符；影响 `__required_keys__`/`__optional_keys__`/`__readonly_keys__`/`__mutable_keys__` |
| `NewType(name, tp)` | 恒等可调用对象（`UserId(42) == 42`）；`__supertype__`、`__name__`/`__qualname__`/`__module__`；无运行时检查；不能被子类化；支持 `|` 并集 |
| `TypeAliasType(name, value)` | 类型别名对象；`__value__` 惰性/已求值；泛型别名下标；`__parameters__`；`__or__` 并集 |

#### `NamedTuple` / `TypedDict` / `Protocol`

- **`NamedTuple`**：类语法 `class Pt(NamedTuple): x: int; y: int = 0` 或函数语法 `NamedTuple('Pt', [('x', int), ('y', int)])`；生成 `tuple` 子类，带 `_fields`、`_field_defaults`、字段注解；支持 `NamedTuple` + `Generic[T]`（`__orig_bases__`、`__parameters__`、`GPT[int]`）；字段默认值必须位于非默认值之后；不允许在方法中使用 `super()`/`__class__`；基类只能是 `NamedTuple`/`Generic`；禁止覆盖 `_fields` 等保留属性。
- **`TypedDict`**：类语法 `class Movie(TypedDict): name: str; year: NotRequired[int]` 或函数语法 `TypedDict('Movie', {'name': str}, total=False, closed=None, extra_items=NoExtraItems)`；运行时是普通 `dict` 子类，实例化/键值不做运行时校验；通过 `__annotations__` / `__required_keys__` / `__optional_keys__` / `__readonly_keys__` / `__mutable_keys__` / `__total__` / `__closed__` / `__extra_items__` 暴露类型信息；`is_typeddict(tp)` 判断；`issubclass`/`isinstance` 抛 `TypeError`（仅静态结构子类型）；支持 `Generic`。
- **`Protocol`**：`class P(Protocol): ...` 用于静态结构子类型；`Protocol` 类不能实例化，只能继承其他 Protocol/`Generic`/允许的 ABC；`@runtime_checkable` 标记后可用于 `isinstance`/`issubclass`，但只检查成员存在性（不检查签名/类型）；`issubclass` 对包含非方法成员的 runtime protocol 抛 `TypeError`；`is_protocol(tp)`、`get_protocol_members(tp)` 可内省；继承已标记 runtime_checkable 的协议会触发弃用警告（CPython 3.15 同型）。

#### 辅助函数与装饰器

| 接口 | 说明 |
|---|---|
| `get_type_hints(obj, globalns=None, localns=None, include_extras=False, *, format=None)` | 获取模块/类/方法/函数的类型提示；类沿 MRO 汇总父类注解；解析字符串/ForwardRef；PEP 695 类型参数注入作用域；`include_extras=False` 剥离 `Annotated`/`Required`/`NotRequired`/`ReadOnly`；`__no_type_check__` 返回 `{}`；`format=Format.STRING` 返回源码串 |
| `get_origin(tp)` / `get_args(tp)` | `List[int]`→`(list, (int,))`；`Union[int,str]`/`int|str`/`Optional[int]`→`(typing.Union, args)`；`Annotated[int,'m']`→`(typing.Annotated, (int,'m'))`；`Generic[T]`→`Generic`；`P.args`→`P`；不支持的类型 `(None, ())` |
| `evaluate_forward_ref(forward_ref, *, owner=None, globals=None, locals=None, type_params=None, format=None)` | 递归求值 ForwardRef（含嵌套类型参数/并集/别名）；循环引用保护；`format=STRING` 直接返回源码串 |
| `cast(typ, val)` | 原样返回 `val`，不做运行时检查 |
| `assert_type(val, typ, /)` | 原样返回 `val`，不做运行时检查（供静态检查器使用） |
| `assert_never(arg)` | 运行时抛 `AssertionError("Expected code to be unreachable, but got: ...")` |
| `reveal_type(obj)` | 向 `sys.stderr` 打印 `Runtime type is '<type>'` 并返回 `obj` |
| `overload(func)` | 注册重载桩（按 module/qualname/co_firstlineno），返回 `_overload_dummy`（调用抛 `NotImplementedError`）；`get_overloads(func)` 返回重载列表；`clear_overloads()` 清空注册表 |
| `final(obj)` | 尝试写 `__final__ = True`；无运行时强制 |
| `override(method)` | 尝试写 `__override__ = True`；无运行时强制 |
| `no_type_check(obj)` | 给函数/类（递归方法/嵌套类）写 `__no_type_check__ = True`；`get_type_hints` 对带该标记对象返回 `{}` |
| `dataclass_transform(*, eq_default=True, order_default=False, kw_only_default=False, frozen_default=False, field_specifiers=(), **kwargs)` | 在装饰对象上写 `__dataclass_transform__` 元数据；仅静态/框架标记 |
| `disjoint_base(cls)` | 写 `__disjoint_base__ = True`；仅静态标记 |
| `runtime_checkable(cls)` | 标记 Protocol 可运行时检查；计算 `__non_callable_proto_members__` |
| `is_protocol(tp)` / `get_protocol_members(tp)` | 判断 Protocol、返回协议成员 frozenset；非 Protocol 的 `get_protocol_members` 抛 `TypeError` |
| `is_typeddict(tp)` | 判断 TypedDict 类 |
| `TYPE_CHECKING` | 恒为 `False` |
| `NoDefault` / `NoExtraItems` | 类型参数默认值/`TypedDict` 扩展键哨兵 |

### 2.6 `@typed` 运行时校验（PyOnLua 扩展）

`@typed` 不是 CPython API，而是本仓在 `typing.pyl` 末尾提供的轻量运行时校验装饰器；它不改变注解本身，只在调用函数时做基类型检查：

1. 通过 `annotationlib.get_annotations(fn, format=Format.VALUE)` 取注解；若求值失败则回退 `Format.STRING`。
2. 若注解字典中存在非 `str`/非 `type` 的值（如 `Optional[int]`、`List[int]`、`int | str`、`ForwardRef` 等 typing 对象），整份注解切换为 `Format.STRING` 字符串模式。
3. 字符串模式用 `_tnames()` 解析注解文本：
   - 去掉外层引号；`Any`/`object`/`...` 归为 `Any`；
   - 按顶层 `,`/`|` 拆分联合；`Optional[X]`/`Union[X, ...]` 拆出内部名称（`Optional` 额外加 `None`）；
   - 带下标的形式只取 `head`（如 `List[int]` → `{'List'}`，不检查元素类型）。
4. 位置实参按函数声明的形参名表（`__param_names__`）对齐（只校验已标注形参，避免“注解字典跳过未标注参数”导致错位）；关键字实参按名查注解；函数返回后校验 `'return'` 注解。
5. `_base_ok(v, tn)` 规则：
   - `Any`/`object`：恒真；`None`：仅 `v is None`；`Callable`：`callable(v)`；
   - `int`：接受 `int` 和 `bool`；`float`：接受 `float` 和 `int`（不含 `bool`）；
   - `List`/`Iterable`/`Sequence`：接受 `list`/`tuple`；`Tuple`：`tuple`；`FrozenSet`：`frozenset`；`Set`：`set`/`frozenset`；`Mapping`/`Dict`：`dict`；
   - 未知类型名（不在 `_KNOWN` 集合）：一律通过（例如 `UnknownType`、`T`、`Self` 等）；
   - 其他已知类型：按 `type(v).__name__ == tn` 精确匹配。
6. 失败抛 `TypeError('<参数名>: expect <注解文本>, got <实际类型名>')`；返回失败用 `'return'` 作为名字。

限制：`@typed` 不检查泛型元素、不检查 `*args`/`**kwargs` 逐项、不检查默认值/未传参数、不解析 `Literal`/`Annotated` 等复杂语义、不校验 `TypeVar`/类型变量（未知名称放行）、不保留被装饰函数的 `__name__`/`__doc__` 等元数据（返回的 `wrapper` 未用 `functools.wraps`）；需要完整类型检查请使用外部静态检查器，或在 `@typed` 外自行包装。

### 2.7 与 `dataclasses`、描述符、ORM 的协作

- **`dataclasses`**：`@dataclass` 通过 `__annotations__` / `annotationlib.get_annotations` 读取字段声明（包括延迟注解/字符串注解），生成 `__init__`、`__repr__`、比较等；`@typed` 可叠加在方法上做参数检查，但 `dataclass` 生成的方法不会自动被 `@typed` 校验。
- **描述符协议**：类体注解是普通注解语句，不改变描述符 `__set_name__`/`__get__` 行为；ORM 描述符可在 `__set_name__` 中读取 owner 类的注解（`typing.get_type_hints` 可解析继承注解与 `Annotated` 元数据）。框架元编程协议详见[框架元编程设计及使用说明](../框架元编程设计及使用说明.md)。
- **ORM/数据建模**：常见模式是用 `Annotated[int, Column(...)]` 或 `typing.List[int]` 作为字段注解，框架用 `get_type_hints(cls, include_extras=True)` 读取基础类型与元数据；`get_type_hints` 对类会沿 MRO 汇总父类注解，并注入 `__type_params__` 供泛型模型解析。`733_descriptor_protocol.pyl` 覆盖了 `get_type_hints(Typed)`、`get_origin`/`get_args` 与 `Annotated` 的 ORM 声明式用法。
- **注解惰性**：在类创建阶段访问 `__annotations__` 会触发 thunk 求值；若注解引用尚未定义的名字，可能在类创建/首次内省时抛 `NameError`。需要延迟解析时使用字符串注解/`ForwardRef` 或 `from __future__ import annotations`，并在名字可用后通过 `get_type_hints` 解析。

---

## 3. 使用说明与示例

### 3.1 注解内省：`__annotations__` / `annotationlib`

```python
import annotationlib

def f(x: int, y: 'Str') -> list:
    ...

print(f.__annotations__)
print(annotationlib.get_annotations(f, format=annotationlib.Format.STRING))
print(annotationlib.get_annotations(f, format=annotationlib.Format.FORWARDREF))

def late(a: Missing, b: int):
    ...

fr = annotationlib.get_annotations(late, format=annotationlib.Format.FORWARDREF)
print(type(fr['a']).__name__, fr['a'].__forward_arg__, fr['b'])
```

实测输出：

```text
{'x': <class 'int'>, 'y': 'Str', 'return': <class 'list'>}
{'x': 'int', 'y': 'Str', 'return': 'list'}
{'x': <class 'int'>, 'y': 'Str', 'return': <class 'list'>}
ForwardRef Missing <class 'int'>
```

- `Format.VALUE`（默认）求值注解；未解析的名字会抛 `NameError`（如访问 `late.__annotations__`）。
- `Format.STRING` 返回源码文本（本仓不反解析规整）；`Format.FORWARDREF` 对无法求值的整条注解生成 `ForwardRef`，可用 `.evaluate()` 在合适命名空间中重试。
- `Format` 取值：`VALUE=1`、`VALUE_WITH_FAKE_GLOBALS=2`（内部）、`FORWARDREF=3`、`STRING=4`；`int(Format.STRING) == 4`，`repr(Format.FORWARDREF)` 为 `<Format.FORWARDREF: 3>`。

### 3.2 泛型、`TypeVar`、并集与 `get_type_hints`

```python
from typing import (Any, List, Dict, Optional, Union, Callable, TypeVar,
                    Generic, Annotated, get_origin, get_args, get_type_hints)

T = TypeVar('T')
U = TypeVar('U', int, str)
V = TypeVar('V', bound=int)
T_co = TypeVar('T_co', covariant=True)

print(List[int], Dict[str, int], Optional[int], Union[int, str], Any)
print(Union[int, str] == Union[str, int])
print(Callable[[int], str])
print(repr(T), repr(U), repr(V), repr(T_co))
print(U.__constraints__, V.__bound__, T.__infer_variance__)
print(repr(T | int), repr(list[T]))

class Box(Generic[T]):
    def __init__(self, v):
        self.v = v

print(Box[int], Box.__parameters__, Box[int].__origin__ is Box)
print(get_origin(List[int]), get_args(List[int]))
print(get_origin(Union[int, str]), get_args(Union[int, str]))
print(get_origin(int | str))
print(get_origin(Optional[int]), get_args(Optional[int]))
print(get_origin(Annotated[int, 'm']), get_args(Annotated[int, 'm']))

class Base:
    a: int
    def m(self, x: List[int]) -> Optional[str]:
        ...

class Sub(Base):
    b: str = 'x'

print(get_type_hints(Sub))
print(get_type_hints(Sub.m))
```

实测输出：

```text
typing.List[int] typing.Dict[str, int] int | None int | str typing.Any
True
typing.Callable[[int], str]
~T ~U ~V +T_co
(<class 'int'>, <class 'str'>) <class 'int'> False
~T | int list[~T]
__main__.Box[int] (~T,) True
<class 'list'> (<class 'int'>,)
<class 'typing.Union'> (<class 'int'>, <class 'str'>)
<class 'typing.Union'>
<class 'typing.Union'> (<class 'int'>, <class 'NoneType'>)
typing.Annotated (<class 'int'>, 'm')
{'a': <class 'int'>, 'b': <class 'str'>}
{'x': typing.List[int], 'return': str | None}
```

- `typing.List[int]` 的 origin 是 `list`（`_GenericAlias`）；`list[T]` 是 `types.GenericAlias`，repr 为 `list[~T]`。
- `typing.Union[int, str]`、`int | str`、`Optional[int]` 的 origin 都是 `typing.Union`（即 `types.UnionType`）；`Optional[int]` 的参数为 `(int, NoneType)`。
- `get_type_hints(Sub)` 沿 MRO 汇总 `Base.a` 与 `Sub.b`；`get_type_hints(Sub.m)` 解析字符串/ForwardRef 与 `Optional`。

### 3.3 PEP 695 类型参数与 `type` 别名

```python
def pf[T](x: T) -> T:
    return x

class PC[T]:
    X = T
    def m(self, v: T) -> T:
        return v

type Alias = int
type GAlias[T] = (T, int)

print(pf.__type_params__, pf(3), pf.__type_params__[0] is pf.__annotations__['x'])
print(PC.X, PC.__type_params__, PC.__bases__, PC().m(5), PC.m.__type_params__)
print(Alias, Alias.__value__, GAlias, GAlias.__type_params__, GAlias.__value__)
print(GAlias[int], GAlias[int].__origin__ is GAlias)
```

实测输出：

```text
(T,) 3 True
T (T,) (<class 'typing.Generic'>,) 5 ()
Alias <class 'int'> GAlias (T,) (T, <class 'int'>)
GAlias[int] True
```

- `pf.__type_params__`/`PC.__type_params__` 为类型参数元组；`T` 不泄漏到模块全局；`PC` 隐式继承 `typing.Generic`，`PC.m.__type_params__` 为 `()`。
- `type Alias = int` 创建 `TypeAliasType`；`__value__` 惰性求值并缓存；`GAlias[T]` 的 `__value__` 为 `(T, int)`；`GAlias[int].__origin__ is GAlias`。
- 类型参数默认值/上界、重复名、默认值顺序等由编译器校验；`439_posonly_typeparams.pyl` 覆盖语法错误与 `/` 仅位置参数。

### 3.4 `NamedTuple`、`TypedDict`、`Protocol`、`NewType`

```python
import typing
from typing import (NamedTuple, TypedDict, NewType, Protocol,
                    runtime_checkable, NotRequired)

class Pt(NamedTuple):
    x: int
    y: int = 0

class Movie(TypedDict):
    name: str
    year: NotRequired[int]

UserId = NewType('UserId', int)

@runtime_checkable
class HasLen(Protocol):
    def __len__(self) -> int: ...

class Impl:
    def __len__(self):
        return 3

print(Pt(1, 2), Pt._fields, Pt(1, 2)[0], Pt.__annotations__)
print(Movie.__annotations__, Movie.__required_keys__,
      Movie.__optional_keys__, Movie(name='x'))
print(UserId.__name__, UserId.__supertype__, UserId(42))
print(isinstance(Impl(), HasLen), isinstance([], HasLen), issubclass(Impl, HasLen))
print(typing.is_protocol(HasLen), typing.get_protocol_members(HasLen))
print(typing.is_typeddict(Movie), typing.is_typeddict(dict))
```

实测输出：

```text
Pt(x=1, y=2) ('x', 'y') 1 {'x': <class 'int'>, 'y': <class 'int'>}
{'name': <class 'str'>, 'year': typing.NotRequired[int]} frozenset({'name'}) frozenset({'year'}) {'name': 'x'}
UserId <class 'int'> 42
True True True
True frozenset({'__len__'})
True False
```

- `TypedDict` 实例是普通 `dict`；`Movie(name='x')` 缺少 `NotRequired` 字段也允许，运行期不校验键值类型；`__required_keys__`/`__optional_keys__` 反映静态键约束。
- `Protocol` 的运行时检查只看成员是否存在；`isinstance([], HasLen)` 为真（列表有 `__len__`），不校验签名。
- `NewType` 运行时是恒等函数，`UserId(42) == 42`；`__supertype__` 供静态检查/内省。

### 3.5 `@typed` 运行时校验

```python
from typing import typed, Optional, List

@typed
def add(a: int, b: int) -> int:
    return a + b

print(add(1, 2))
try:
    add(1, 'x')
except TypeError as e:
    print(e)

@typed
def maybe(x: Optional[int]) -> int:
    return 0 if x is None else x

print(maybe(None), maybe(5))
try:
    maybe('s')
except TypeError as e:
    print(e)

@typed
def lst(l: List) -> int:
    return len(l)

print(lst([1, 2]), lst((3,)))
try:
    lst('no')
except TypeError as e:
    print(e)

@typed
def rt(v: int) -> str:
    return v

try:
    rt(1)
except TypeError as e:
    print(e)

@typed
def free(u: UnknownType) -> int:
    return 1

print(free(99))
```

实测输出：

```text
3
b: expect int, got str
0 5
x: expect Optional[int], got str
2 1
l: expect List, got str
return: expect str, got int
1
```

- `Optional[int]` 通过字符串模式解析为 `int` 或 `None`，因此 `maybe(None)`/`maybe(5)` 通过、`maybe('s')` 报错。
- `List` 只检查基类型 `list`/`tuple`（`lst([1,2])`、`lst((3,))` 通过），不检查元素类型；未知类型名 `UnknownType` 直接放行。

### 3.6 其他常用接口

```python
import typing
from typing import cast, overload, final, override, assert_type, assert_never

print(cast(int, 'x'))          # x（不检查）
print(assert_type('a', str))   # a（不检查）

@overload
def ov(x: int) -> int: ...
@overload
def ov(x: str) -> str: ...
def ov(x):
    return x
print(ov(1), ov('a'))
print(len(typing.get_overloads(ov)))

@final
class Leaf:
    pass

class Base:
    @override
    def run(self):
        return 1
```

- `cast`/`assert_type` 原样返回；`overload` 仅注册重载桩并返回 `_overload_dummy`（直接调用会抛 `NotImplementedError`），`get_overloads`/`clear_overloads` 可内省/清理；`final`/`override` 仅写 `__final__`/`__override__` 标记。
- `assert_never(arg)` 在运行期抛 `AssertionError`；`reveal_type(obj)` 向 `stderr` 打印运行时类型并返回 `obj`。
- `typing.TypeAliasType`/`NoDefault`/`NoExtraItems`/`TYPE_CHECKING` 等可按需导入；`typing.ForwardRef` 与 `annotationlib.ForwardRef` 为同一实现。

---

## 4. 构建、部署与测试

- **纯脚本**：`typing`、`_typing`、`annotationlib`、`types` 均无需编译；标准构建位于 `build/Lib/`（或 `.plc`）。无专属 `.pil` 依赖。
- **embed 裁剪**：如自定义 embed 清单，请保留 `typing`、`_typing`、`annotationlib`、`types` 及 `abc`/`collections`/`functools` 等依赖；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\273_typed.pyl
build\pylua.exe tests\suite\438_annotations.pyl
build\pylua.exe tests\suite\439_posonly_typeparams.pyl
build\pylua.exe tests\suite\440_type_alias.pyl
build\pylua.exe tests\suite\441_typing.pyl
build\pylua.exe tests\suite\493_audit_p0_p1_p2.pyl
build\pylua.exe tests\suite\501_remaining_audit_fixes.pyl
build\pylua.exe tests\suite\706_stdlib_round9.pyl
build\pylua.exe tests\suite\733_descriptor_protocol.pyl
build\pylua.exe tests\suite\756_audit_p1_regress.pyl
build\pylua.exe tests\suite\762_audit_core_types.pyl
build\pylua.exe tests\suite\789_audit_compiler_format.pyl
```

  覆盖：`273` `@typed` 参数/返回值校验；`438` PEP 649 注解格式/缓存/ForwardRef；`439` PEP 570/695 类型参数与仅位置参数；`440` `type` 别名；`441` typing 核心/高级面；`493`/`501` 审计回归；`706` Union 前向引用/`TypeAliasType(name, value)`/annotationlib 类型参数；`733` 描述符/ORM 注解面；`756` Generic/Protocol 回归；`762` Protocol 名义检查；`789` 类体注解不泄漏模块 `__annotate__`。

---

## 5. 已知偏差与使用限制

1. **不是静态检查器**：`typing` 对象和注解不会自动校验参数/返回值；`cast`、`assert_type`、`final`、`override`、`dataclass_transform`、`disjoint_base` 仅提供静态/标记语义，运行时不强制。需要运行时检查请显式使用 `@typed`（并接受其轻量限制）或自行校验。
2. **`annotationlib` 偏差**：
   - `Format` 是手写整数枚举（非 `enum.IntEnum`）；`VALUE_WITH_FAKE_GLOBALS` 为内部格式，对外拒绝。
   - `Format.STRING` 返回源码原文而非 CPython 的规整文本；`from __future__ import annotations` 下嵌套字符串注解可能保留额外引号（如 `"'X'"`）。
   - `Format.FORWARDREF` 对整条无法解析的注解生成单个 `ForwardRef`（CPython 可定位到子表达式）。
   - 引擎 `eval` 不接收独立 `locals`，`eval_str=True`/`ForwardRef.evaluate` 把 `locals` 合并进 `globals`；类体局部名求值与 CPython 有差异。
   - 本仓 `__annotate__` 原生支持三种格式，直接调用与 CPython 的 `NotImplementedError` 行为不同；可移植代码请走 `annotationlib.get_annotations`。
3. **注解缓存/继承**：`__annotate__` 不被子类继承；类/函数/模块的 `__annotations__` 赋值即缓存并清空 `__annotate__`；删除未缓存过的类 `__annotations__` 会抛 `AttributeError`；`get_type_hints` 对类会汇总 MRO 注解，`get_annotations` 不会。
4. **PEP 695 边界**：旧式 `Generic[*Ts]` / `tuple[*Ts]` 下标星号语法受解析器限制；PEP 695 的 `def f[*Ts]`/`class C[*Ts]` 可用。类型参数默认值顺序、重复名、空列表等由编译器检查（`439_posonly_typeparams.pyl` 覆盖）。
5. **`ParamSpec`/`TypeVarTuple`**：`ParamSpec(bound=...)` 当前只接收参数但不保存 `__bound__`；`ParamSpec` 无协变/逆变标志；裸 `TypeVarTuple` 不能直接替换；`Unpack[Ts]`/`*Ts` 的展开由 `__typing_prepare_subst__` 处理。
6. **`TypeAliasType`**：公开构造 `TypeAliasType(name, value)` 第二参是已求值对象（不是 thunk）；`type X = ...` 才是惰性 thunk；`TypeAliasType | T` 不会自动展开别名右值；泛型别名下标不校验参数元数；别名对象不可调用。
7. **`NamedTuple`**：仅支持继承 `NamedTuple`/`Generic`；方法内使用 `super()`/`__class__` 不支持；禁止覆盖 `_fields`/`_make` 等保留属性；字段默认值必须位于非默认值之后。
8. **`TypedDict`**：运行时是普通 `dict`，不做键/值校验；`isinstance`/`issubclass` 抛 `TypeError`；`total`/`closed`/`extra_items`/`Required`/`NotRequired`/`ReadOnly` 主要作为静态与元数据（`__required_keys__` 等），不阻止运行时增删键。
9. **`Protocol`**：运行时检查仅成员存在性，不检查签名/类型；`issubclass` 对包含非方法成员的 runtime protocol 抛 `TypeError`；协议只能继承协议/`Generic`/白名单 ABC；协议不能实例化；继承 runtime_checkable 协议会触发弃用警告。
10. **`@typed` 限制**：只做基类型名检查；泛型元素、`Literal`/`Annotated`/`TypeVar`/复杂联合语义不校验；未知类型名放行；不检查 `*args`/`**kwargs` 逐项、默认值/未传参数；`@typed` 返回的 wrapper 未复制函数元数据（`__name__`/`__doc__` 等）。
11. **细节对齐**：`typing` 个别 `repr`/模块前缀/错误文案未逐字对齐 CPython；`Any` 不能用于 `isinstance`；带下标的泛型不能用于 `isinstance`/`issubclass`；`List` 等 typing 别名不可直接实例化（应使用 `list()` 等内建构造）。`typing` 不提供 `typing_extensions` 全量 API。

---

## 6. 相关文档

- [框架元编程设计及使用说明](../框架元编程设计及使用说明.md)
- [语言规范](../语言规范.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [ORM兼容架构设计](../ORM兼容架构设计.md)
- [VM整体架构与程序流程](../VM整体架构与程序流程.md)

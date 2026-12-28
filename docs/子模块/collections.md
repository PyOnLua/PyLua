# collections 模块使用说明及示例

> 模块名：`collections`（脚本前端 `stdlib/collections.pyl` + 原生内核 `_collections`：`src/runtime/collections_native.cpp` + `stdlib_sys.cpp` 注册）
> 接口基线：CPython 3.15.2 `collections` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/100_lang_v03.pyl`、`294_prelude_fixes.pyl`、`468_deque_ops.pyl`、`493_audit_p0_p1_p2.pyl`、`701_stdlib_round4.pyl`、`756_audit_p1_regress.pyl`、`764_audit_collections_more.pyl`、`766_audit_more_script.pyl`、`892_collections_fastpath.pyl`、`895_native_types.pyl`、`921_counter_count_elements_fastpath.pyl`、`922_defaultdict_hit_fastpath.pyl`、`951_collections_fastpaths.pyl`
> 相关：[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)、[使用说明](../使用说明.md)、[typing 类型化系统设计及使用说明](../typing类型化系统设计及使用说明.md)、[多线程使用说明与示例](../多线程使用说明与示例.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import collections / from collections import deque, defaultdict, Counter, ChainMap, OrderedDict, namedtuple
  ▼
stdlib/collections.pyl（纯脚本前端）
  ├─ Counter / namedtuple / OrderedDict / ChainMap（脚本实现）
  ├─ deque / defaultdict（从 _collections 再导出的原生类型）
  ├─ _count_elements / _most_common（原生加速原语，Counter 使用）
  └─ abc = _collections_abc；注册 sys.modules['collections.abc']
        ▼
build/Lib/_collections_abc.pyl（collections.abc 的实现/别名）
        ▼
内建原生模块 _collections（C++，VM 启动期注册）
  ├─ src/runtime/collections_native.cpp：deque、defaultdict 原生类型与操作
  └─ src/runtime/stdlib_sys.cpp：注册 _collections 模块与 _most_common 等函数
```

- **混合实现**：
  - **原生类型**：`deque`（2 的幂环形缓冲，头/尾 O(1) 操作，`maxlen` 逐出）和 `defaultdict`（底层 `Dict` + `default_factory`，`__missing__` 工厂填充）；两者由 `collections_native.cpp` 实现，经 `_collections` 再导出到 `collections`。
  - **脚本类型**：`Counter`、`namedtuple`、`OrderedDict`、`ChainMap` 在 `collections.pyl` 中实现；`Counter.most_common()` 与计数热路径调用原生 `_most_common` / `_count_elements`。
  - **`collections.abc`**：`collections.abc` 是 `_collections_abc` 的别名；`collections.pyl` 导入它并写入 `sys.modules['collections.abc']`，`collections.abc` 属性与 `import collections.abc` 均指向同一模块对象。
- **GC 与生命周期**：`deque`/`defaultdict` 是非移动原生 GC 对象（GC 遍历经 `gc.cpp` 注册；子类实例通过 `T_INSTANCE` 载荷代理转发内建槽位）；`Counter`/`ChainMap`/`OrderedDict` 是普通脚本 GC 对象；`namedtuple` 是脚本生成、以 `tuple` 为基类的不可变类型。所有对象归属当前 VM，不可跨 VM 线程共享。
- **状态与线程**：没有共享堆锁；`deque`/`defaultdict`/`Counter`/`ChainMap`/`OrderedDict` 都是可变容器，单 VM 线程内使用。跨 VM 线程共享数据请使用 `thread_shared`（Buffer/Array/Queue/SharedMap 等），不要把 Python 对象直接跨线程传递。

### 1.2 能力边界

- **已支持**：
  - `deque`：双端队列、`maxlen`、索引/赋值/删除、`append/appendleft/pop/popleft/extend/extendleft/rotate/reverse/clear/count/index/remove/insert/copy`；
  - `defaultdict`：`default_factory`、缺失键 `__missing__` 自动填充、`get/setdefault/update/pop/popitem/clear/copy/keys/values/items`、子类覆盖 `__missing__`；
  - `Counter`：计数构造/更新/减法/`most_common`/`total`/`elements`、算术与集合运算（`+`/`-`/`&`/`|` 及原地版本）、与 `Counter`/`dict` 等值比较；
  - `namedtuple`：字段/默认值/`rename`/`module`、`_fields`/`_field_defaults`/`__match_args__`/`_asdict`/`_replace`/`__replace__`/`_make`/`__getnewargs__`、元组值相等与哈希、字段只读；
  - `ChainMap`：多映射链查、首层写入、`maps`/`parents`/`new_child`/`get`/`pop`/`popitem`/`setdefault`/`update`/`clear`/`copy`；
  - `OrderedDict`：`dict` 子类、`move_to_end`/`popitem(last=...)`、顺序敏感比较（对 `OrderedDict`）与值比较（对 `dict`）；
  - `collections.abc`：PEP 3119 ABC 集（`Iterable`/`Iterator`/`Sequence`/`Mapping`/`MutableMapping`/`Set`/`MutableSet`/`Callable`/`Awaitable`/`Coroutine`/`Async*`/`Generator`/`Buffer` 等）及 `__subclasshook__`、`GenericAlias` 下标。
- **未提供/有偏差**：
  - `collections` 没有 `UserDict` / `UserList` / `UserString`（CPython 顶层 `collections` 有，本仓未实现）；
  - 原生 `deque` 不支持切片（`dq[1:3]` 抛 `TypeError`）；`deque` 只与 `deque` 做值相等，不与 `list` 相等；
  - `defaultdict`/`Counter` 不是 `dict` 子类（`isinstance(defaultdict(), dict)`、`isinstance(Counter(), dict)` 为 `False`），但支持映射/计数协议并与 `dict` 做等值比较；`deque` 不是 `list` 子类；
  - `collections.abc` 对原生 `deque`/`defaultdict` 及脚本 `ChainMap` 的结构检查不完整：`isinstance(deque(), Iterable)`、`isinstance(defaultdict(), Mapping)`、`isinstance(ChainMap(), Mapping)` 当前为 `False`（`OrderedDict`/`Counter` 对应检查为 `True`）；
  - `OrderedDict.move_to_end(key, last=True)` 依赖底层 `dict` 的删除+重插；本仓 `dict` 删除后重插同名键时，`keys()/values()/items()` 当前可能暴露 `<undef>` 哨兵项（详见 §5）；
  - `deque`/`defaultdict`/`Counter`/`ChainMap` 不可哈希（`hash()` 抛 `TypeError`）；`namedtuple` 按元组内容可哈希；
  - `namedtuple` 字段名必须为合法标识符、不能是关键字/重复/以下划线开头；`rename=True` 时非法/重复名替换为 `_N`；`defaults` 数量不能超过字段数。

---

## 2. 接口

### 2.1 `deque`（原生类型）

```python
deque(iterable=(), maxlen=None)
```

| 接口/属性 | 说明 |
|---|---|
| `maxlen` | 最大长度；`None` 表示不限制；构造时 `maxlen` 必须是非负整数，否则 `ValueError`/`TypeError`；`maxlen=0` 时 append 被忽略 |
| `append(x)` / `appendleft(x)` | 尾部/头部追加；达到 `maxlen` 时分别逐出最左/最右元素 |
| `pop()` / `popleft()` | 弹出尾部/头部；空队列抛 `IndexError('pop from an empty deque')` |
| `extend(iterable)` / `extendleft(iterable)` | 尾部/头部批量追加（`extendleft` 逐项前插，最终顺序反转）；当前实现按逐项追加执行 `maxlen` 逐出 |
| `rotate(n=1)` | 右旋转 `n` 步（负数为左旋转）；`n` 可为任意整数，按长度取模；空/单元素无操作 |
| `reverse()` | 原地反转 |
| `clear()` | 清空，保留 `maxlen` |
| `count(x)` / `index(x, start=0, stop=...)` | 计数/查找；`index` 未找到抛 `ValueError('deque.index(x): x not in deque')`；支持负 `start`/`stop` |
| `remove(x)` | 删除第一个等于 `x` 的元素；未找到抛 `ValueError('deque.remove(x): x not in deque')` |
| `insert(i, x)` | 在位置 `i` 插入；`i` 越界按 0/len 钳位；`maxlen` 已满时抛 `IndexError('deque already at its maximum size')` |
| `copy()` | 浅拷贝（保留 `maxlen`） |
| `dq[i]` / `dq[i] = x` / `del dq[i]` | 整数下标（支持负数）；**不支持切片**，切片抛 `TypeError('sequence index must be integer, not \'slice\'')` |
| `len(dq)` / `iter(dq)` / `x in dq` / `repr(dq)` | 长度、迭代、成员、`deque([...], maxlen=N)` 形式 repr |
| 比较 | `deque == deque` 按内容比较；与 `list` 不相等；`hash(dq)` 抛 `TypeError`（不可哈希） |

- `deque` 是原生环形缓冲（容量按 2 的幂扩容，头/尾操作均摊 O(1)）；`append`/`appendleft` 在满 `maxlen` 时逐出对端；`rotate` 对小步长只移动必要元素。
- 当前实现中 `extend`/`extendleft` 也按逐项追加执行 `maxlen` 逐出（实测 `deque([1,2,3], maxlen=3).extend([4,5,6])` 得到 `[4,5,6]`，`extendleft([4,5,6])` 得到 `[6,5,4]`）。
- `deque` 是原生类型，不是 `list` 子类；`isinstance(deque(), collections.abc.Iterable)` 当前为 `False`（见 §5）。

### 2.2 `defaultdict`（原生类型）

```python
defaultdict(default_factory=None, mapping_or_iterable=..., **kwargs)
```

| 接口/属性 | 说明 |
|---|---|
| `default_factory` | 可读写属性；`None` 时缺失键抛 `KeyError`；可以是可调用对象（如 `list`/`int`/`dict`/`set`/lambda） |
| `dd[key]` | 命中直接返回；缺失时调用 `default_factory()`（或子类 `__missing__(key)`），插入并返回；`default_factory=None` 且无 `__missing__` 时抛 `KeyError` |
| `get(key, default=None)` | 不触发工厂、不插入 |
| `setdefault(key, default=None)` | 命中返回已有值；否则插入 `default` 并返回 |
| `update(other=None, **kwargs)` | 合并 mapping/二元组可迭代对象/关键字参数；不触发工厂 |
| `pop(key, *args)` / `popitem()` | 删除并返回；缺失且无默认值抛 `KeyError`；`popitem()` 按底层 dict 的 LIFO 弹出 |
| `keys()` / `values()` / `items()` / `__iter__` / `__len__` / `__contains__` | 映射视图/迭代/长度/成员 |
| `clear()` / `copy()` | 清空/浅拷贝（复制 `default_factory` 与键值；嵌套值共享引用） |
| `repr(dd)` | `defaultdict(<factory repr>, {...})` |
| 比较/哈希 | 与 `dict`/`defaultdict` 按内容相等（`defaultdict(int, {'a':1}) == {'a':1}` 为真）；不可哈希 |

- 构造器支持 `defaultdict(list)`、`defaultdict(int, {'x': 5})`、`defaultdict(list, [('a', [1])])`、`defaultdict(list, a=[1])` 等形式；`default_factory` 为 `None` 时缺失键不插入并抛 `KeyError`。
- 子类可覆盖 `__missing__(key)`：`dd[key]` 缺失时优先调用子类 `__missing__`（`922_defaultdict_hit_fastpath.pyl` 回归覆盖），其返回值不会自动回填，除非 `__missing__` 自己写入。
- 原生快路径：简单键（`int`/`str`）命中直接读底层 dict；默认工厂为精确 `list`/`dict`/`set` 时缺失键一次完成创建与插入；其他工厂走通用调用。
- `defaultdict` 是原生类型而非 `dict` 子类（`isinstance(dd, dict)` 为 `False`），但实现映射协议并与 `dict` 做等值比较。

### 2.3 `Counter`（脚本类型）

```python
Counter(iterable_or_mapping=None, **kwds)
```

| 接口 | 说明 |
|---|---|
| `c[key]` | 返回计数；缺失键返回 `0`（不插入）；`c[key] = n` 直接设置计数；`del c[key]` 删除 |
| `__contains__` / `__len__` / `__iter__` | 底层计数字典的键集合；`__iter__` 返回键列表迭代 |
| `update(iterable_or_mapping)` | 列表/元组/其他可迭代对象逐项 +1（走原生 `_count_elements`）；mapping 按其值累加 |
| `subtract(iterable_or_mapping)` | 可迭代对象逐项 -1；mapping 按值相减；保留 0/负计数 |
| `most_common(n=None)` | 按计数稳定降序返回 `[(key, count), ...]`；`n=None` 全部，`n<=0` 返回 `[]`，`n` 非整数抛 `TypeError`；原生 `_most_common` 实现 |
| `total()` | 所有计数之和（Python 3.10+） |
| `elements()` | 按计数重复产出键（计数 `<=0` 不产出） |
| `keys()` / `values()` / `items()` / `get()` / `setdefault()` / `copy()` / `clear()` / `pop()` / `popitem()` | 映射式接口；`copy()` 浅拷贝计数字典；`popitem()` 按底层 dict LIFO |
| `+` / `-` / `&` / `|` 及 `+=` / `-=` / `&=` / `|=` | 计数合并/差/最小交集/最大并集；结果只保留计数 `> 0` 的键（与 CPython Counter 语义一致） |
| `+c` / `-c` | 一元正/负：分别保留正计数/把负计数转正，丢弃非目标计数 |
| `==` / `!=` | 与 `Counter` 按底层计数字典比较；与 `dict` 按字典比较；其他类型 `False` |
| `repr(c)` | `Counter({...})` |
| 哈希 | 不可哈希（`hash(c)` 抛 `TypeError`） |

- `Counter` 是脚本类，内部持有 `_d` 普通字典，不是 `dict` 子类；`Counter(a=2) == {'a': 2}` 为真，`isinstance(Counter(), dict)` 为 `False`。
- `Counter` 的 `most_common()` 对相同计数保持插入顺序（稳定排序）；`n` 超过条目数返回全部，`n<=0` 返回 `[]`。
- `Counter` 算术中非正计数会被过滤（如 `Counter(a=2) - Counter(a=2)` 为空；`Counter(a=2, b=-1) | ...` 只保留正值）；`subtract` 是原地操作，保留 0/负值。

### 2.4 `namedtuple`（脚本工厂）

```python
namedtuple(typename, field_names, *, rename=False, defaults=None, module=None)
```

| 接口/属性 | 说明 |
|---|---|
| `field_names` | 空格/逗号分隔字符串或字符串序列；字段名必须是合法标识符、非关键字、非重复、不能以下划线开头；否则抛 `ValueError`（`rename=True` 时非法/重复字段改为 `_N`） |
| `defaults` | 字段默认值序列；只作用于末尾字段；数量不能超过字段数（否则 `TypeError`）；`_field_defaults` 为 `{字段名: 默认值}` |
| `module` | 生成类的 `__module__`；省略时由创建环境决定 |
| `P(...)` | 位置/关键字参数构造；字段默认值生效；缺参/多参/未知关键字抛 `TypeError`；字段值写入实例属性 |
| `P._fields` / `P._field_defaults` / `P.__match_args__` | 字段名元组 / 默认值字典 / 模式匹配位置参数元组 |
| `p._asdict()` / `p._replace(**kw)` / `p.__replace__(**kw)` | 转普通 `dict`（新字典）/ 返回替换字段后的新实例；`_replace` 遇到未知字段抛 `ValueError` |
| `P._make(iterable)` | 由可迭代对象构造实例（等价 `P(*list(it))`） |
| `p.__getnewargs__()` | 返回字段值元组（供序列化/重建） |
| `p.x` / `p[0]` / `p[-1]` / `tuple(p)` / `len(p)` / 迭代 | 字段属性与元组下标/切片/长度/迭代 |
| `p == q` / `hash(p)` | 与普通 `tuple` 按值比较/同元组哈希；不可变（字段和额外属性赋值/删除抛 `AttributeError`） |
| `repr(p)` | `P(x=..., y=...)` |

- 生成类是 `tuple` 子类，字段同时以属性形式保存；`__new__` 由生成器按字段签名生成（支持位置/关键字/默认值），字段错误提示由 `_gather`/生成函数给出。
- `namedtuple` 额外接受内部参数 `_bases`/`_orig_bases` 供 `typing.NamedTuple` 与 `Generic` 集成使用；普通业务代码不需要传。
- `namedtuple` 无 `__dict__` 额外字段（严格不可变）；`p.z = 1` 同样抛 `AttributeError`（`_namedtuple_strict`）。

### 2.5 `ChainMap`（脚本类型）

```python
ChainMap(*maps)   # 无参数时为 [{}]
```

| 接口/属性 | 说明 |
|---|---|
| `maps` | 底层映射列表（首层为写层；直接暴露，修改会影响对象） |
| `parents` | `ChainMap(*maps[1:])` 视图；首层为空时为空链 |
| `new_child(m=None)` | 返回 `ChainMap(m or {}, *maps)`，新映射置于最前 |
| `cm[key]` / `get(key, default=None)` / `__contains__` | 从首层向后查找 |
| `cm[key] = value` / `setdefault(key, default=None)` | 只写/设置首层映射 |
| `del cm[key]` | **只删除首层**中的键；首层没有该键时抛 `KeyError` |
| `pop(key, *args)` | 本仓实现从首层向后搜索并删除**首个包含该键的映射**中的键；未找到返回默认值或抛 `KeyError` |
| `popitem()` | 从首个非空映射弹出 `(key, value)`；全空抛 `KeyError` |
| `update(other=None, **kwargs)` | 逐项写入首层（mapping 或二元组序列 + 关键字） |
| `clear()` | 清空所有层映射 |
| `copy()` | 对每层做 `dict(m)` 浅拷贝后重建 `ChainMap` |
| `__len__` / `__iter__` / `items()` / `values()` | 键并集；迭代从最后一层向前，同键只出现一次；`items()`/`values()` 按该顺序返回 |
| `==` | 与 `ChainMap`/`dict` 按合并后的键值比较 |
| `repr` | `ChainMap([...])` |
| 哈希 | 不可哈希 |

- 写永远落 `maps[0]`；`del` 只删首层，但 `pop` 在当前实现中会向后搜索并删除命中层；这是本仓实现行为，使用时注意与 `del` 的差异。
- `ChainMap` 不是 `collections.abc.Mapping` 的子类/注册类，`isinstance(ChainMap(), Mapping)` 当前为 `False`（见 §5）。

### 2.6 `OrderedDict`（脚本类型，`dict` 子类）

| 接口 | 说明 |
|---|---|
| `OrderedDict(...)` | 继承 `dict` 构造；本解释器 `dict` 本身保持插入序 |
| `move_to_end(key, last=True)` | 把已有键移动到末尾（`last=True`）或开头（`last=False`）；键不存在抛 `KeyError` |
| `popitem(last=True)` | 弹出末尾（`last=True`）或开头（`last=False`）键值对；空字典抛 `KeyError('dictionary is empty')` |
| `__repr__` | 空为 `OrderedDict()`；否则 `OrderedDict({...})` |
| `==` | 两个 `OrderedDict` 比较**顺序敏感**；与普通 `dict` 比较按值（顺序不敏感） |

- `OrderedDict` 是脚本类，继承内建 `dict`；`isinstance(OrderedDict(), dict)` 与 `isinstance(OrderedDict(), collections.abc.Mapping)` 均为 `True`。
- **注意**：当前底层 `dict` 删除键后重新插入同名键时，`keys()/values()/items()` 会出现 `<undef>` 哨兵项（普通 `dict` 也复现）；`move_to_end(key, last=True)` 采用 `del`+重新赋值实现，因此 `move_to_end` 后遍历 `items()/keys()/values()` 可能看到 `(<undef>, value)`。`repr`/直接索引正常；`move_to_end(..., last=False)` 使用 `clear`+重建路径，实测不受影响。详见 §5。

### 2.7 `collections.abc`

- `collections.abc` 是 `_collections_abc` 的别名（`collections.abc is _collections_abc`）；`collections.pyl` 将 `_collections_abc` 写入 `sys.modules['collections.abc']`。
- 主要 ABC：`Hashable`、`Awaitable`、`Coroutine`、`AsyncIterable`、`AsyncIterator`、`AsyncGenerator`、`Iterable`、`Iterator`、`Reversible`、`Generator`、`Sized`、`Container`、`Collection`、`Buffer`、`Callable`、`Set`、`MutableSet`、`Mapping`、`MutableMapping`、`MappingView`、`KeysView`、`ItemsView`、`ValuesView`、`Sequence`、`MutableSequence`、`ByteString`（带弃用语义）。
- 大多数 ABC 提供 `__subclasshook__`（按方法存在性结构判断）与 `__class_getitem__ = classmethod(GenericAlias)`，可写 `Iterable[int]`、`Mapping[str, int]` 等（供 `typing` 别名/静态注解使用）。
- `collections` 顶层没有 `UserDict` / `UserList` / `UserString`；`collections.abc` 的 `__all__` 也不包含它们。
- `isinstance` 兼容性实测：`isinstance([], Sequence)`、`isinstance({}, Mapping)`、`isinstance(OrderedDict(), Mapping)`、`isinstance(Counter(), Iterable)` 为 `True`；`isinstance(deque(), Iterable)`、`isinstance(defaultdict(), Mapping)`、`isinstance(ChainMap(), Mapping)` 为 `False`（原生类型方法不在 `__dict__` 中/脚本类未注册，见 §5）。

### 2.8 原生内部原语

`_collections` 是内建原生模块，除 `deque`/`defaultdict` 类型外还提供：

- `_count_elements(mapping, iterable)`：对可迭代对象逐项累加计数到字典（`Counter` 构造/`update` 快路径）。
- `_most_common(mapping, n=None)`：按计数稳定降序返回 `[(key, count), ...]`（`Counter.most_common` 实现）。

这些原语不是公开 API；业务代码应使用 `collections` 前端。

---

## 3. 示例

### 3.1 `Counter`

```python
from collections import Counter

c = Counter({'a': 3, 'b': 2})
print(c, c['a'], c['z'], len(c), c.total())
c.update({'b': 5, 'c': 1})
c.update(['a', 'd'])
c.subtract({'a': 1, 'b': 1})
print(c['a'], c['b'], c['c'], c['d'])
print(Counter('abracadabra').most_common(3))
print(Counter(a=2, b=1) + Counter(a=1, c=1),
      Counter(a=2, b=1) & Counter(a=1, b=3))
print(+Counter(a=2, b=-1), -Counter(a=2, b=-1))
print(Counter(a=2) == {'a': 2}, isinstance(c, dict))
```

实测输出：

```text
Counter({'a': 3, 'b': 2}) 3 0 2 5
3 6 1 1
[('a', 5), ('b', 2), ('r', 2)]
Counter({'a': 3, 'b': 1, 'c': 1}) Counter({'a': 1, 'b': 1})
Counter({'a': 2}) Counter({'b': 1})
True False
```

- 缺失键 `c['z']` 返回 `0` 且不插入；`isinstance(c, dict)` 为 `False`（`Counter` 是脚本包装类）。
- `most_common(3)` 按计数降序、同计数保持插入序；`+`/`&` 只保留正计数。

### 3.2 `deque`

```python
from collections import deque

d = deque([1, 2, 3], maxlen=4)
print(d, len(d), d[0], d[-1], d.maxlen)
d.append(4)
d.append(5)
d.appendleft(0)
print(list(d))

d2 = deque([1, 2, 3], maxlen=3)
d2.extend([4, 5, 6])
print(list(d2))

d3 = deque([1, 2, 3], maxlen=3)
d3.extendleft([4, 5, 6])
print(list(d3))

d4 = deque([1, 2, 3, 4])
d4[0] = 9
del d4[1]
print(list(d4), d4.count(9), d4.index(9),
      d4 == deque([9, 3, 4]), d4 == [9, 3, 4])
d4.rotate(1)
print(list(d4))
d4.rotate(-2)
print(list(d4))
d4.reverse()
print(list(d4))

try:
    print(d4[1:3])
except TypeError as e:
    print('slice', type(e).__name__, str(e))
```

实测输出：

```text
deque([1, 2, 3], maxlen=4) 3 1 3 4
[0, 2, 3, 4]
[4, 5, 6]
[6, 5, 4]
[9, 3, 4] 1 0 True False
[4, 9, 3]
[3, 4, 9]
[9, 4, 3]
slice TypeError sequence index must be integer, not 'slice'
```

- `maxlen` 满时 `append` 逐出最左、`appendleft` 逐出最右；当前 `extend`/`extendleft` 也逐项逐出。
- `deque` 只与 `deque` 做值相等，不与 `list` 相等；不支持切片。

### 3.3 `defaultdict`

```python
from collections import defaultdict

dd = defaultdict(list)
dd['a'].append(1)
dd['b']
print(dd, list(dd.items()), dd.default_factory is list, len(dd),
      'a' in dd, 'c' in dd)
print(dd.get('z'), dd.get('z', 7), 'z' in dd)
print(dd.setdefault('a', [9]), dd.setdefault('c', [3]))

cp = dd.copy()
cp['a'].append(2)
print(dd['a'], cp['a'])
print(dd.pop('c'), dd.pop('none', 'def'))

class MyDD(defaultdict):
    def __missing__(self, key):
        v = ('miss', key)
        self[key] = v
        return v

md = MyDD(list)
print(md[5], md[5], isinstance(md, defaultdict), md.default_factory is list)
try:
    defaultdict(None)['x']
except KeyError as e:
    print(type(e).__name__, str(e))
```

实测输出：

```text
defaultdict(<class 'list'>, {'a': [1], 'b': []}) [('a', [1]), ('b', [])] True 2 True False
None 7 False
[1] [3]
[1, 2] [1, 2]
[3] def
('miss', 5) ('miss', 5) True True
KeyError 'x'
```

- `dd['b']` 触发 `list()` 创建并插入空列表；`get('z')` 不触发工厂、不插入；`copy()` 浅拷贝，嵌套列表共享引用。
- 子类 `__missing__` 优先于 `default_factory`；`default_factory=None` 且未覆盖 `__missing__` 时缺失键抛 `KeyError`。

### 3.4 `ChainMap` 与 `OrderedDict`

```python
from collections import ChainMap, OrderedDict

cm = ChainMap({'a': 1}, {'b': 2})
print(list(cm), cm.items(), repr(cm), cm == {'a': 1, 'b': 2})
print(list(cm.new_child({'c': 3})), list(cm.parents), cm.parents['b'])
print(cm.pop('b'), cm.get('b', 'x'), list(cm))

od1 = OrderedDict([('a', 1), ('b', 2)])
od2 = OrderedDict([('b', 2), ('a', 1)])
print(od1 == od1, od1 == od2, od1 == {'a': 1, 'b': 2}, repr(od1))
print(od1.popitem(), list(od1.items()))
```

实测输出：

```text
['b', 'a'] [('b', 2), ('a', 1)] ChainMap([{'a': 1}, {'b': 2}]) True
['b', 'a', 'c'] ['b'] 2
2 x ['a']
True False True OrderedDict({'a': 1, 'b': 2})
('b', 2) [('a', 1)]
```

- `ChainMap` 迭代从最后一层向前，后层键先出现；`pop('b')` 从第二层删除并返回 `2`，之后 `get('b', 'x')` 返回 `'x'`。
- `OrderedDict` 与另一个 `OrderedDict` 比较顺序敏感（`od1 == od2` 为 `False`），与普通 `dict` 按值比较（为 `True`）。

### 3.5 `namedtuple`

```python
from collections import namedtuple

P = namedtuple('P', 'x y z', defaults=[3])
p = P(1, 2)
print(p, P._fields, P._field_defaults, P.__match_args__)
print(p.x, p[0], p[-1], tuple(p), len(p),
      p == (1, 2, 3), hash(p) == hash((1, 2, 3)))
print(p._asdict(), p._replace(y=8), P._make([4, 5, 6]))
try:
    p.x = 9
except AttributeError as e:
    print('immut', type(e).__name__, str(e))
try:
    P(1)
except TypeError:
    print('missing', 'TypeError')
```

实测输出：

```text
P(x=1, y=2, z=3) ('x', 'y', 'z') {'z': 3} ('x', 'y', 'z')
1 1 3 (1, 2, 3) 3 True True
{'x': 1, 'y': 2, 'z': 3} P(x=1, y=8, z=3) P(x=4, y=5, z=6)
immut AttributeError can't set attribute
missing TypeError
```

- 字段默认值只作用于末尾字段；`_make` 等价 `P(*list(it))`；`_replace` 返回新实例且不修改原对象。
- `namedtuple` 生成类是不可变 `tuple` 子类，字段与额外属性赋值/删除都会抛 `AttributeError`。

### 3.6 `collections.abc`

```python
import collections

print(collections.abc is __import__('_collections_abc'),
      isinstance([], collections.abc.Sequence),
      isinstance({}, collections.abc.Mapping),
      hasattr(collections, 'UserDict'))
```

实测输出：

```text
True True True False
```

---

## 4. 构建、部署与测试

- **无需编译**：`collections`、`_collections_abc` 为脚本模块；`deque`/`defaultdict` 由内建原生模块 `_collections` 提供，随 VM 启动注册，无外置 `.pil` 依赖。
- **embed 裁剪**：如自定义 embed 清单，需保留 `collections`、`_collections_abc` 脚本模块及内建 `_collections` 原生注册；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\100_lang_v03.pyl
build\pylua.exe tests\suite\294_prelude_fixes.pyl
build\pylua.exe tests\suite\468_deque_ops.pyl
build\pylua.exe tests\suite\493_audit_p0_p1_p2.pyl
build\pylua.exe tests\suite\701_stdlib_round4.pyl
build\pylua.exe tests\suite\756_audit_p1_regress.pyl
build\pylua.exe tests\suite\764_audit_collections_more.pyl
build\pylua.exe tests\suite\766_audit_more_script.pyl
build\pylua.exe tests\suite\892_collections_fastpath.pyl
build\pylua.exe tests\suite\895_native_types.pyl
build\pylua.exe tests\suite\921_counter_count_elements_fastpath.pyl
build\pylua.exe tests\suite\922_defaultdict_hit_fastpath.pyl
build\pylua.exe tests\suite\951_collections_fastpaths.pyl
```

  覆盖：`deque` 随机操作/`maxlen`/快路径、`defaultdict` 工厂与 `__missing__`/子类/快路径、`Counter` 计数/算术/`most_common` 稳定排序、`namedtuple` 默认值/不可变/相等哈希、`ChainMap`/`OrderedDict` 语义、原生类型不可哈希与审计回归。

---

## 5. 已知偏差与使用限制

1. **`OrderedDict.move_to_end` 与 `<undef>` 哨兵**：本仓底层 `dict` 删除键后重新插入同名键时，`keys()/values()/items()` 会暴露 `(<undef>, value)` 项（普通 `dict` 同样复现）。`OrderedDict.move_to_end(key, last=True)` 用 `del`+重新赋值实现，因此 `move_to_end` 后遍历 `items()/keys()/values()` 可能看到 `<undef>`；`repr`、直接索引与 `len` 正常。`move_to_end(..., last=False)` 走 `clear`+重建路径，实测无此现象。依赖 `move_to_end` 后迭代结果的代码需注意，待底层 dict 修复。
2. **原生类型不是 `dict`/`list` 子类**：`isinstance(defaultdict(), dict)`、`isinstance(Counter(), dict)`、`isinstance(deque(), list)` 均为 `False`；`defaultdict`/`Counter` 仍支持映射/计数协议并与 `dict` 做等值比较。`deque` 只与 `deque` 做值相等，不与 `list` 相等。
3. **`collections.abc` 结构检查不完整**：`isinstance(deque(), Iterable)`、`isinstance(defaultdict(), Mapping)`、`isinstance(ChainMap(), Mapping)` 当前为 `False`；`isinstance([], Sequence)`、`isinstance({}, Mapping)`、`isinstance(OrderedDict(), Mapping)`、`isinstance(Counter(), Iterable)` 为 `True`。依赖 `collections.abc` 做 `isinstance` 分派的代码需注意。
4. **`deque` 切片不支持**：`dq[1:3]` 抛 `TypeError('sequence index must be integer, not \'slice\'')`；只支持整数下标（含负数）与赋值/删除整数下标。`deque` 的 `maxlen` 是只读属性；`insert` 在已满时抛 `IndexError`；`maxlen=0` 时 append 被忽略。
5. **`deque` 的 `extend`/`extendleft`**：当前按逐项追加执行 `maxlen` 逐出（实测与 CPython 一致）；旧测试注释中的“maxlen 不逐出”已不适用，但若后续改批量实现请保持该语义。
6. **`defaultdict` 语义**：缺失键通过 `default_factory` 或子类 `__missing__` 自动插入；`get` 不触发工厂；`copy()` 浅拷贝（嵌套值共享引用）；`default_factory=None` 时缺失键抛 `KeyError`；`defaultdict` 不可哈希。
7. **`Counter` 语义**：缺失键返回 `0` 且不插入；`Counter` 是脚本包装类而非 `dict` 子类；`most_common` 稳定降序，`n<=0` 返回 `[]`；算术结果过滤 `<=0` 计数，`subtract` 保留 0/负值；`Counter` 不可哈希；`Counter` 与 `dict` 比较按底层计数字典直接比较（零计数键不会自动忽略）。
8. **`ChainMap` 语义**：写只落 `maps[0]`；`del cm[k]` 只删除首层；`pop(k)` 在当前实现中向后搜索并删除命中层（与 `del` 不同）；迭代/`items()`/`values()` 从最后一层向前并去重；`ChainMap` 不是 `Mapping` 的实例/注册类；`ChainMap` 不可哈希。
9. **`namedtuple` 限制**：字段名必须合法、非关键字、非重复、不能以下划线开头；`rename=True` 时非法/重复字段改为 `_N`；`defaults` 只作用于末尾字段且不能超过字段数；字段与额外属性均不可写/删除；不支持通过 `super()`/`__class__` 在方法中访问类体（与 `typing.NamedTuple` 限制一致）；`_make` 对长度不足/过多会抛 `TypeError`。
10. **顶层 `User*` 缺失**：`collections` 未提供 `UserDict`/`UserList`/`UserString`，`collections.abc` 也没有这些类；需要时自行基于 `MutableMapping`/`MutableSequence` 实现或引入外部代码。
11. **线程与共享**：所有容器都归属创建它的 VM，不能跨 `threads` VM 直接共享；`deque`/`defaultdict` 是原生 GC 对象，`Counter`/`ChainMap`/`OrderedDict` 是脚本对象，均无内建锁。跨 VM 共享数据请使用 `thread_shared`（仅原生字节/标量/队列等），不要把 Python 容器放入共享区域。

---

## 6. 相关文档

- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [使用说明](../使用说明.md)
- [typing 类型化系统设计及使用说明](../typing类型化系统设计及使用说明.md)
- [多线程使用说明与示例](../多线程使用说明与示例.md)
- [子模块文档索引](README.md)

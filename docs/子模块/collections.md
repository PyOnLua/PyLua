# collections 模块（原生内核 `_collections` + 脚本前端 `collections`）设计与使用说明

> 原生内核：`_collections`（启动期注册）+ `collections_native.cpp`（`deque`/`defaultdict` 类型）
> 脚本前端：`stdlib/collections.pyl`
> 相关：[functools](functools.md)、[itertools](itertools.md)、`collections.abc`（`_collections_abc`）

## 1. 定位与设计

`collections` 采用“**原生容器类型 + 脚本组合类型**”：

- **原生类型（`collections_native.cpp`）**：
  - `deque`：`PK_DEQUE` 原生非搬对象；内部用 2 的幂环形缓冲，`append/appendleft/pop/popleft` O(1) 均摊；支持 `extend/extendleft/rotate/reverse/clear/count/index/remove/insert/copy`、迭代/下标/`len`、比较与 `repr`；
  - `defaultdict`：`PK_DEFAULTDICT` 原生对象，持有底层 `Dict` + `default_factory`；子类实例经 `T_INSTANCE` 载荷代理；支持 `get/keys/values/items/setdefault/update/pop/popitem/clear/copy/__missing__`；
  - `_count_elements(d, iterable)`：`Counter` 计数快路径（每元素一次哈希）；
  - `_most_common(d, n=None)`：按计数稳定降序返回 `[(key, count), ...]`。
- **脚本前端 `collections.pyl`**：
  - 转出 `deque`/`defaultdict` 原生类型与 `_count_elements`/`_most_common`；
  - `Counter`：脚本类（内部 `_d` 普通 dict），支持计数、`most_common`、`total`、算术/集合族（`+ - & |`，结果只保留正值）、与 `dict`/`Counter` 按值比较；
  - `OrderedDict(dict)`：本仓 `dict` 已保持插入序，脚本子类补 `move_to_end`、`popitem(last=)`、顺序敏感 `__eq__`；
  - `ChainMap`：多 dict 链查（写落首层；`maps/parents/new_child` 等）；
  - `namedtuple(name, fields, *, rename=False, defaults=None, module=None, ...)`：脚本生成 tuple 子类，支持 `_fields/_field_defaults/_replace/_asdict/_make`、`__match_args__`、`__orig_bases__`（typing 泛型 NamedTuple 兼容）；
  - `collections.abc` 别名指向 `_collections_abc` 并注册 `sys.modules['collections.abc']`。
- **GC**：`deque` 环形缓冲存 `Value` 并参与 GC 遍历；`defaultdict` 持底层 `Dict`/factory 并参与遍历；脚本 `Counter` 等为普通实例。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `deque([iterable[, maxlen]])` | 双端队列（原生类型）；`maxlen` 限制长度，满时自动淘汰另一端 |
| `defaultdict(default_factory=None[, ...])` | 缺失键调用 factory 生成默认值（原生类型） |
| `Counter([iterable-or-mapping])` | 计数器；`most_common([n])`、`total()`、算术/集合运算 |
| `OrderedDict(...)` | 插入序字典（`dict` 子类），`move_to_end`/`popitem(last=)` |
| `ChainMap(*maps)` | 多映射链查 |
| `namedtuple(typename, field_names, *, rename=False, defaults=None, module=None, ...)` | 轻量记录类型 |
| `collections.abc` | 抽象基类模块别名 |

## 3. 使用示例

```python
import collections

dq = collections.deque([1, 2, 3], maxlen=3)
dq.append(4)
dq.appendleft(0)
print(list(dq), len(dq))
dq.rotate(1)
print(list(dq))
print(dq.pop(), dq.popleft())

dd = collections.defaultdict(list)
dd['a'].append(1)
dd['a'].append(2)
print(dd['a'], dd.get('missing'))

c = collections.Counter('abracadabra')
print(c['a'], c.most_common(2))
print((collections.Counter(a=2, b=1) + collections.Counter(a=1, c=3)).most_common())

od = collections.OrderedDict([('a', 1), ('b', 2)])
print(list(od.keys()), od.popitem(last=False))

cm = collections.ChainMap({'a': 1}, {'a': 2, 'b': 3})
print(cm['a'], cm['b'])

Point = collections.namedtuple('Point', 'x y')
p = Point(3, 4)
print(p.x, p.y, p._replace(x=10).x, p._asdict()['y'])
```

预期输出：

```
[0, 2, 3] 3
[3, 0, 2]
2 3
[1, 2] None
5 [('a', 5), ('b', 2)]
[('a', 3), ('c', 3), ('b', 1)]
['a', 'b'] ('a', 1)
1 3
3 4 10 4
```

## 4. 限制与注意事项

- **`deque` 与 `defaultdict` 是原生类型**：不能脚本继承（或经载荷代理限制），需要扩展请组合包装；`deque` 的 `maxlen` 满时从对端淘汰，`append`/`extend` 行为按实现。
- **`Counter` 是脚本类不是 `dict` 子类**：`isinstance(c, dict)` 为 `False`（与 CPython 不同）；但支持常用映射方法/比较/算术；`most_common()` 稳定排序（同计数按首次出现顺序）。
- **`OrderedDict` 语义**：本仓 `dict` 本身插入序，`OrderedDict` 仅补齐 `move_to_end` 等；与 `dict` 比较按值，与 `OrderedDict` 比较顺序敏感。注意：当前构建中 `dict` 删除键后重新插入同一键时，`keys()/items()` 迭代可能暴露内部占位项（`<undef>`）；`move_to_end` 采用“删除+重新插入”实现，若需要枚举键，请先用 `repr`/值访问核对或等待引擎修复（见[已知问题](../已知问题.md)）。
- **`namedtuple` 参数**：支持 `rename/defaults/module` 与 typing 内部 `_bases/_orig_bases` 参数；字段名非法/重复（未 rename）抛 `ValueError`；生成类为 `tuple` 子类，不可变。
- **`ChainMap` 写入**：只写首层 `maps[0]`；删除也只删首层，首层无键抛 `KeyError`。
- **`deque` 随机访问**：索引访问按环形缓冲偏移计算，`len` 大时非严格 O(1)（与 CPython 块链类似）；大量随机访问请转 `list`。
- **`collections.abc`**：别名到 `_collections_abc`；部分抽象方法/注册语义按该模块实现，第三方库若依赖完整 ABC 需核对。
- **线程**：所有容器属于创建 VM；不可跨 VM 线程共享；跨线程共享请用 `thread_shared`（见 [thread_shared.md](thread_shared.md)）。

## 5. 相关文档

- [functools 模块](functools.md)
- [itertools 模块](itertools.md)
- [thread_shared 模块](thread_shared.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

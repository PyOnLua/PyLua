# functools 模块（原生内核 `_functools` + 脚本前端 `functools`）设计与使用说明

> 原生内核：`_functools`（启动期注册）+ `lru_mod.cpp`（`_lru` 节点，非独立模块）
> 脚本前端：`stdlib/functools.pyl`
> 相关：[collections](collections.md)、[itertools](itertools.md)、[标准库说明](../标准库说明.md)

## 1. 定位与设计

`functools` 将高频/需贴近调用协议的部件放入原生内核，其余工具留在脚本层：

- **`_functools` 原生内核**：
  - `reduce(function, iterable[, initializer])`：原生循环，避免脚本逐项调用开销；空序列无初值抛 `TypeError`；
  - `partial`：`T_PARTIAL` 原生可调用对象，存 `fn` / 绑定位置参数元组 / 关键字字典；调用分派在 `vm_call.cpp` 的 `precall` `T_PARTIAL` 分支完成（不经过脚本 `__call__` 包装）；支持属性 `func/args/keywords`（按实现）；
  - `cmp_to_key(mycmp)`：返回 `T_BOUND`（`OBJ_FLAG_CMPKEY`）键对象，比较时直接调用 `mycmp`，避免每次比较构造 Python 包装；用于 `sorted(..., key=cmp_to_key(cmp))`；
  - `lru_cache`（`lru_mod.cpp` 的 `_lru` 节点）：构造 `T_LRU` 包装，真 LRU（命中 O(1) 重排到尾、有界淘汰摘头），支持 `maxsize`（`None`/负数为无界）与 `typed`；方法 `cache_info()` 返回 `(hits, misses, maxsize, currsize)`，`cache_clear()` 清空并重置统计；`__wrapped__` 指向原函数。
- **`functools` 脚本前端**：
  - 转出 `reduce/partial/cmp_to_key`；`lru_cache` 适配 `@lru_cache`、`@lru_cache(128)`、`@lru_cache(maxsize=None)`、`typed` 等调用形式；`cache = lru_cache(maxsize=None)`；
  - 脚本实现 `wraps`、`total_ordering`、`singledispatch`、`update_wrapper` 等（按标准库实现）；
  - `partial` 类型对象由原生提供，脚本层不再定义类。
- **GC**：`T_PARTIAL`/`T_LRU` 均为 GC 类型，遍历 `fn/args/keywords/缓存键值`；`lru_cache` 键可为任意可哈希对象，缓存持有强引用（不会自动释放参数/结果）；`reduce`/`partial` 调用期间遵守根/重入守卫。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `reduce(function, iterable[, initializer])` | 累积归约 |
| `partial(func, *args, **keywords)` | 偏函数；可继续 `partial(p, ...)` 合并参数 |
| `cmp_to_key(mycmp)` | 旧式比较函数转 `key` 对象 |
| `lru_cache(maxsize=128, typed=False)` | LRU 缓存装饰器；`maxsize=None` 无界 |
| `cache(fn)` | 无界缓存（等价 `lru_cache(maxsize=None)`） |
| `wraps(wrapped, assigned=..., updated=...)` | 装饰器元数据复制 |
| `total_ordering(cls)` | 由单个比较根补齐其余比较方法 |
| `singledispatch(func)` | 单分派泛型函数（脚本实现） |

## 3. 使用示例

```python
import functools

print(functools.reduce(lambda a, b: a + b, [1, 2, 3, 4], 10))

p = functools.partial(int, base=2)
print(p('1010'))

def cmp(a, b):
    return (a > b) - (a < b)

print(sorted([3, 1, 2], key=functools.cmp_to_key(cmp)))

@functools.lru_cache(maxsize=2)
def sq(n):
    return n * n

print(sq(2), sq(3), sq(2), sq(4))
info = sq.cache_info()
print(info[0] >= 1, info[2], info[3] <= 2)
sq.cache_clear()
print(sq.cache_info()[0], sq.cache_info()[3])

def base(x):
    return x

@functools.wraps(base)
def wrapper(x):
    return base(x)
print(wrapper.__name__)
```

预期输出（`sq.__name__` 为 `sq`）：

```
20
10
[1, 2, 3]
4 9 4 16
True 2 True
0 0
base
```

## 4. 限制与注意事项

- **`lru_cache` 语义**：真 LRU（命中重排），`maxsize` 为 0 时不缓存；`cache_info()` 返回普通元组（字段序 `hits, misses, maxsize, currsize`），不是具名元组，不能用 `.hits` 属性（用索引或解包）。
- **缓存键**：参数必须可哈希；`typed=True` 会把类型纳入键（`1` 与 `1.0` 区分）；关键字参数按调用形式参与键（`f(1)` 与 `f(x=1)` 可能不同，按实现）。
- **强引用**：缓存会持有键和结果，长期缓存大对象会阻止 GC；需要弱引用/淘汰策略请用 `weakref` 或自行管理。
- **`partial` 属性**：`p.func`、`p.args`、`p.keywords` 为只读/属性访问；关键字参数合并时新关键字覆盖旧值；`partial` 可嵌套。
- **`reduce` 空序列**：无 `initializer` 且序列为空抛 `TypeError`；有 `initializer` 返回它。
- **`cmp_to_key`**：`mycmp(a,b)` 应返回负数/0/正数；返回值不符合比较语义会导致排序异常。
- **`singledispatch`**：脚本实现，支持按第一个参数类型分派与 `register`；不支持多分派（`multipledispatch`）。
- **线程**：`lru_cache` 包装对象属于创建 VM；不同 VM 不共享缓存；同 VM 内并发由 VM 单线程模型保证。

## 5. 相关文档

- [collections 模块](collections.md)
- [itertools 模块](itertools.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

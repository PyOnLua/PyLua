# itertools 模块（原生内核 `_itertools` + 脚本前端 `itertools`）设计与使用说明

> 原生内核：`_itertools`，源码 `src/runtime/itertools_mod.cpp`，惰性注册
> 脚本前端：`stdlib/itertools.pyl`
> 相关：[collections](collections.md)、[functools](functools.md)、[heapq](heapq.md)

## 1. 定位与设计

`itertools` 将常用组合迭代器放入原生内核，脚本层补齐其余生成器工具：

- **`_itertools` 原生内核**：
  - 无限/重复：`count(start=0, step=1)`、`repeat(obj[, times])`；
  - 串联/切片：`chain_new(iterables)`、`chain_from_iterable(iterable)`、`islice(iterable, start, stop[, step])`（或 `islice(iterable, stop)` 形式，按实现）；
  - 累积/映射：`accumulate(iterable[, func, initial])`、`starmap(func, iterable)`；
  - 组合：`permutations(iterable, r=None)`、`combinations(iterable, r)`、`combinations_with_replacement(iterable, r)`、`product(*iterables, repeat=1)`；
  - 邻接：`pairwise(iterable)`；
  - 迭代器对象为原生 GC 对象，内部状态参与 GC 遍历；消费时遵守迭代器协议与 `StopIteration`。
- **`itertools` 脚本前端**：
  - 转出上述原生函数；
  - `chain` 类（`__iter__`/`__next__`/`from_iterable`）；
  - 脚本生成器：`cycle`（首遍惰性收存，之后循环；支持无限输入不预物化）、`takewhile`、`dropwhile`、`filterfalse`、`zip_longest`、`groupby`（**急切物化分组**：组可重复访问，半组丢弃不阻断底层迭代器，键连续语义同 CPython）、`tee`（共享缓冲 + 分块截断）、`compress`、`filterfalse`、`islice` 包装等；
  - `groupby` 与 CPython 的惰性组差异需注意。
- **GC/性能**：原生迭代器避免每步 Python 生成器帧切换；`permutations/combinations/product` 的结果物化为 `tuple`；`accumulate` 支持自定义二元函数（会回调脚本）。

## 2. 接口概览

| 接口 | 说明 |
|---|---|
| `count(start=0, step=1)` | 无限等差序列 |
| `repeat(obj[, times])` | 重复对象（无 `times` 则无限） |
| `chain(*iterables)` / `chain.from_iterable(iterable)` | 串联迭代器 |
| `islice(iterable, start, stop[, step])` | 切片迭代器 |
| `accumulate(iterable[, func, initial])` | 累积（默认加法） |
| `permutations(iterable, r=None)` | 排列 |
| `combinations(iterable, r)` | 组合 |
| `combinations_with_replacement(iterable, r)` | 可重复组合 |
| `product(*iterables, repeat=1)` | 笛卡尔积 |
| `pairwise(iterable)` | 相邻对 |
| `starmap(func, iterable)` | 展开参数映射 |
| `cycle/takewhile/dropwhile/filterfalse/zip_longest/groupby/tee/compress` | 脚本生成器工具 |

## 3. 使用示例

```python
import itertools

print(list(itertools.islice(itertools.count(1, 2), 4)))
print(list(itertools.repeat('x', 3)))
print(list(itertools.chain([1, 2], [3, 4])))
print(list(itertools.chain.from_iterable([[1, 2], [3]])))
print(list(itertools.accumulate([1, 2, 3, 4])))

print(list(itertools.permutations('abc', 2)))
print(list(itertools.combinations([1, 2, 3], 2)))
print(list(itertools.combinations_with_replacement([1, 2], 2)))
print(list(itertools.product([0, 1], repeat=2)))
print(list(itertools.pairwise([1, 2, 3])))
print(list(itertools.starmap(pow, [(2, 3), (3, 2)])))

print(list(itertools.takewhile(lambda x: x < 3, [1, 2, 3, 1])))
print(list(itertools.dropwhile(lambda x: x < 3, [1, 2, 3, 1])))
print(list(itertools.zip_longest([1], [2, 3], fillvalue=0)))
print(list(itertools.groupby([1, 1, 2, 2, 1])))
```

预期输出（`groupby` 组为列表；`product` 顺序按输入）：

```
[1, 3, 5, 7]
['x', 'x', 'x']
[1, 2, 3, 4]
[1, 2, 3]
[1, 3, 6, 10]
[('a', 'b'), ('a', 'c'), ('b', 'a'), ('b', 'c'), ('c', 'a'), ('c', 'b')]
[(1, 2), (1, 3), (2, 3)]
[(1, 1), (1, 2), (2, 2)]
[(0, 0), (0, 1), (1, 0), (1, 1)]
[(1, 2), (2, 3)]
[8, 9]
[1, 2]
[3, 1]
[(1, 2), (0, 3)]
[(1, [1, 1]), (2, [2, 2]), (1, [1])]
```

## 4. 限制与注意事项

- **`groupby` 急切物化**：与 CPython 惰性组不同，本仓返回的组是已收集的 `list`，可重复访问/丢弃不影响底层迭代器；但会一次性消耗输入，无限迭代器会挂死。
- **`cycle`**：首遍惰性收存；输入无限时不会进入循环阶段，内存持续增长；大输入注意内存。
- **`tee`**：共享缓冲按块截断（最小游标判定），分支数多时缓冲增长；无引用计数，分支对象需显式释放/退出作用域。
- **`islice`**：参数形式/负值/`step=0` 按实现；`islice(count(), ...)` 安全，`islice` 不消费超过 `stop` 的元素（但可能推进到边界）。
- **`accumulate`**：自定义 `func` 会回调脚本，可能触发 GC/重入；`initial` 参数按实现支持。
- **`product` 输入物化**：会预先将各输入转 `tuple`（与 CPython 一致）；无限输入会挂死。
- **`permutations/combinations`**：结果数量大时内存/时间爆炸；`r` 非法（负数/超过长度）按 CPython 返回空或抛异常。
- **线程**：迭代器属于创建 VM，不可跨 VM 线程共享；原生迭代器内部状态不跨线程安全。

## 5. 相关文档

- [collections 模块](collections.md)
- [functools 模块](functools.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

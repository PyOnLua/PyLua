# bisect 模块（原生内核 `_bisect` + 脚本前端 `bisect`）设计与使用说明

> 原生内核：`_bisect`，源码 `src/runtime/perf_kernels.cpp`，惰性注册
> 脚本前端：`stdlib/bisect.pyl`
> 相关：[heapq](heapq.md)、[collections](collections.md)

## 1. 定位与设计

`bisect` 是纯原生二分查找/插入内核，脚本前端只做导出与别名：

- **`_bisect` 原生内核**：
  - `bisect_left(a, x[, lo[, hi[, key]]])`、`bisect_right(a, x[, lo[, hi[, key]]])`：在已排序序列 `a` 中查找插入点；
  - `insort_left(a, x[, lo[, hi[, key]]])`、`insort_right(...)`：查找并原地插入 `x`；
  - `key=` 仅关键字参数；语义对齐 CPython 3.12 实测规则：
    - `bisect_*`：`key` 只作用于 `a` 的元素，不作用于 `x`（如 `bisect_left([10,20], 15, key=str)` 会报 `str < int` 的 `TypeError`）；
    - `insort_*`：先对 `x` 求 `key` 再定位（等价 `bisect_*(a, key(x), key=key)`），元组记录插入才正确；
  - 二分循环在 C++ 内完成，避免脚本层 `while`/索引开销；对 `list`/通用序列按 `__getitem__`/`__len__` 访问，越界/非序列按异常传播；
  - 插入走 `list` 原生插入（移动尾部元素），复杂度 O(n) 移动 + O(log n) 比较。
- **`bisect` 脚本前端**：
  - `from _bisect import bisect_left, bisect_right, insort_left, insort_right`；
  - 别名 `bisect = bisect_right`、`insort = insort_right`。

## 2. 接口

| 接口 | 说明 |
|---|---|
| `bisect_left(a, x, lo=0, hi=len(a), *, key=None)` | 返回 `x` 左侧插入点（第一个 `>= x` 的位置） |
| `bisect_right(a, x, lo=0, hi=len(a), *, key=None)` | 返回 `x` 右侧插入点（第一个 `> x` 的位置） |
| `insort_left(a, x, lo=0, hi=len(a), *, key=None)` | 插入到左侧位置 |
| `insort_right(a, x, lo=0, hi=len(a), *, key=None)` | 插入到右侧位置 |
| `bisect` / `insort` | `bisect_right` / `insort_right` 别名 |

## 3. 使用示例

```python
import bisect

a = [1, 3, 5, 7]
print(bisect.bisect_left(a, 4), bisect.bisect_right(a, 5))
print(bisect.bisect_left(a, 5), bisect.bisect_right(a, 4))

bisect.insort(a, 6)
print(a)
bisect.insort_left(a, 5)
print(a)

# key=：按元素键查找
words = ['apple', 'banana', 'cherry']
print(bisect.bisect_left(words, 'b', key=lambda s: s[0]))
print(bisect.bisect_left(words, 'banana', key=lambda s: s[0]))

# lo/hi 限定范围
print(bisect.bisect_left([1, 2, 3, 4, 5], 3, 1, 4))
```

预期输出：

```
2 3
2 2
[1, 3, 5, 6, 7]
[1, 3, 5, 5, 6, 7]
1
2
2
```

## 4. 限制与注意事项

- **序列必须已排序**：未排序输入结果未定义；`key=` 必须与排序时使用的键一致。
- **`key` 不作用于 `x`（`bisect_*`）**：与 CPython 一致但易错；`bisect_left(records, target, key=lambda r: r.id)` 中 `target` 应直接与 `key(record)` 比较，而不是传被键函数处理的对象。
- **`insort_*` 的 `key` 先作用于 `x`**：插入对象本身 `x` 存入列表，但比较用 `key(x)`；若 `x` 不是与元素同型的对象，可能报错。
- **插入复杂度**：`insort` 需要移动插入点后的元素，O(n)；频繁插入大量数据应改用堆/树/批量排序。
- **`lo`/`hi`**：为切片式半开区间；越界/负值按 CPython 规则处理或抛异常（按实现）。
- **类型**：支持实现了 `__len__`/`__getitem__` 的序列；`insort` 需要可变序列（`list`）。
- **线程**：无状态纯函数；输入列表属于当前 VM，不可跨线程共享。

## 5. 相关文档

- [heapq 模块](heapq.md)
- [collections 模块](collections.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

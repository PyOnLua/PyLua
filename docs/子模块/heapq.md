# heapq 模块（原生内核 `_heapq` + 脚本前端 `heapq`）设计与使用说明

> 原生内核：`_heapq`，源码 `src/runtime/perf_kernels.cpp`，惰性注册
> 脚本前端：`stdlib/heapq.pyl`
> 相关：[bisect](bisect.md)、[collections](collections.md)

## 1. 定位与设计

`heapq` 采用“**原生堆操作 + 脚本 Top-N/归并**”：

- **`_heapq` 原生内核**：
  - 最小堆：`heapify(h)`、`heappush(h, x)`、`heappop(h)`、`heappushpop(h, x)`、`heapreplace(h, x)`；操作在 `list` 上原地进行（`h[0]` 恒最小）；
  - 最大堆：`heapify_max(h)`、`heappop_max(h)`、`heapreplace_max(h)`（`h[0]` 恒最大）；
  - Top-N 快路径：`_nlargest_fast(n, iterable)`、`_nsmallest_fast(n, iterable)`，对可直接索引/长度可用的序列走原生有界堆，返回 `list` 或 `None`（回退脚本通用路径）；
  - 比较通过通用 `Value` 比较协议（`<`/`==`），支持元组/对象等；无 `key=` 参数（由前端包装）。
- **`heapq` 脚本前端**：
  - 转出原生函数；
  - `nlargest(n, iterable, key=None)` / `nsmallest(n, iterable, key=None)`：有界堆 O(m log n)，稳定序与 `sorted()` 对齐（内部序号序数入复合键，同键先出现者胜）；`key=None` 优先走 `_nlargest_fast/_nsmallest_fast`；
  - `merge(*iterables, key=None, reverse=False)`：多路归并惰性生成器；正序走堆（并列取先出现者），`reverse=True` 用反序键包装 + 堆；
  - 不提供 `heappush_max`/`heappushpop_max` 等 CPython 3.14 新增全族（仅列出的 max 三件套）。

## 2. 接口

| 接口 | 说明 |
|---|---|
| `heapify(h)` | 原地建最小堆 |
| `heappush(h, x)` | 压入并维护最小堆 |
| `heappop(h)` | 弹出最小值 |
| `heappushpop(h, x)` | 先压后弹（比 push+pop 快） |
| `heapreplace(h, x)` | 先弹最小值再压入 `x` |
| `heapify_max(h)` | 原地建最大堆 |
| `heappop_max(h)` | 弹出最大值 |
| `heapreplace_max(h, x)` | 弹出最大值再压入 `x` |
| `nlargest(n, iterable, key=None)` | 取最大 `n` 个（降序，稳定） |
| `nsmallest(n, iterable, key=None)` | 取最小 `n` 个（升序，稳定） |
| `merge(*iterables, key=None, reverse=False)` | 多路归并生成器 |

## 3. 使用示例

```python
import heapq

h = [3, 1, 4, 1, 5]
heapq.heapify(h)
print(h[0], heapq.heappop(h))
heapq.heappush(h, 2)
print(h[0])
print(heapq.heappushpop(h, 0), h[0])
print(heapq.heapreplace(h, 9), h[0])

print(heapq.nlargest(2, [1, 5, 3, 4]))
print(heapq.nsmallest(2, [1, 5, 3, 4]))
print(heapq.nlargest(2, ['a', 'bbb', 'cc'], key=len))

mh = [1, 3, 2]
heapq.heapify_max(mh)
print(mh[0], heapq.heappop_max(mh))

print(list(heapq.merge([1, 3], [2, 4])))
```

预期输出（堆内部数组顺序可能不同，`h[0]`/弹出值确定）：

```
1 1
1
0 1
1 2
[5, 4]
[1, 3]
['bbb', 'cc']
3 3
[1, 2, 3, 4]
```

## 4. 限制与注意事项

- **最小堆/最大堆分别使用**：`heapify_max` 建的堆只能用 `heappop_max`/`heapreplace_max`；不要混用最小堆操作。
- **元素必须可比较**：混合类型（如 `int` 与 `str`）在比较时抛 `TypeError`；需要按字段排序请用 `key=`（`nlargest/nsmallest/merge` 支持，原生堆操作不支持 `key`）。
- **`nlargest/nsmallest` 稳定性**：同键按输入顺序保留；`n <= 0` 返回空列表；`n >= len` 时等价排序。
- **`merge` 输入须已排序**：各输入必须按同一键升序（`reverse=True` 时降序）；否则归并结果无意义。
- **`max` 堆族**：只提供 `heapify_max`/`heappop_max`/`heapreplace_max`；没有 `heappush_max`/`heappushpop_max` 等，需要完整 max-heap API 请自行用负键或封装。
- **`heapreplace` 空堆**：对空列表调用抛 `IndexError`；`heappushpop` 空堆返回 `x` 并保持空。
- **线程**：纯函数/列表原地操作，无全局状态；列表属于当前 VM，不可跨线程共享。

## 5. 相关文档

- [bisect 模块](bisect.md)
- [collections 模块](collections.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

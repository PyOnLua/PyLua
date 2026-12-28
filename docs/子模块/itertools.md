# itertools 模块使用说明及示例

> 模块名：`itertools`（脚本前端 `stdlib/itertools.pyl` + 原生内核 `_itertools`：`src/runtime/itertools_mod.cpp`，惰性注册）
> 接口基线：CPython 3.15.2 `itertools` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/100_lang_v03.pyl`、`294_prelude_fixes.pyl`、`477_stdlib_residuals.pyl`、`493_audit_p0_p1_p2.pyl`、`701_stdlib_round4.pyl`、`747_vm_reentry_depth.pyl`、`763_audit_low_misc.pyl`、`889_itertools_kernels.pyl`、`896_lazy_native_imports.pyl`、`907_sum_range_fastpath.pyl`、`908_iter_natiter_fastpath.pyl`、`918_itertools_chain_fastpath.pyl`、`919_itertools_pairwise_starmap_native.pyl`、`929_itertools_combinatorics_fastpath.pyl`、`947_iterator_fastpaths.pyl`
> 相关：[collections 模块](collections.md)、[functools 模块](functools.md)、[heapq 模块](heapq.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import itertools
  ▼
stdlib/itertools.pyl（脚本前端）
  ├─ 原生函数再导出：count / repeat / islice / accumulate / permutations /
  │                  combinations / combinations_with_replacement / product /
  │                  pairwise / starmap
  ├─ chain 类（chain(*its) / chain.from_iterable）
  └─ 脚本生成器：cycle / takewhile / dropwhile / filterfalse / zip_longest /
                  groupby / tee / batched / compress
        ▼
_itertools（原生内核，惰性注册）
  ├─ src/runtime/itertools_mod.cpp
  ├─ count / repeat / chain_new / chain_from_iterable / islice / accumulate /
  │  permutations / combinations / combinations_with_replacement / product /
  │  pairwise / starmap
  └─ 迭代器载体：T_NATITER 的 kind 8..19；状态数组 malloc，GC 回收时释放
```

- **原生内核**：无限/重复、串联/切片、累积/映射、组合数学和相邻对由 `_itertools` 原生实现；结果迭代器是原生 GC 对象（`T_NATITER`），避免每步切换脚本生成器帧。
- **脚本前端**：`chain` 是类（`chain.from_iterable` 返回 `chain` 实例）；`cycle`、`takewhile`、`dropwhile`、`filterfalse`、`zip_longest`、`groupby`、`tee`、`batched`、`compress` 是脚本生成器/函数；`pairwise`/`starmap` 直接使用原生实现。
- **惰性加载**：`_itertools` 在首次 `import itertools` 时由惰性表注册；`itertools.pyl` 顶部导入 `_itertools` 并再导出函数；`896_lazy_native_imports.pyl` 覆盖导入路径。
- **GC/性能**：原生组合迭代器把输入物化为内部 `List`（`permutations`/`combinations`/`product` 等），输出 `tuple`；`count`/`repeat`/`chain`/`islice`/`accumulate`/`pairwise`/`starmap` 有原生快路径。`product` 因子总数上限 1,000,000；`starmap` 单次展开参数上限 1,000,000。
- **状态与线程**：所有迭代器都属于创建它的 VM，不可跨 VM 线程共享；原生迭代器内部状态不跨线程安全；`tee` 使用弱引用跟踪分支，不依赖引用计数。

### 1.2 能力边界

- **已支持**：
  - 无限/重复：`count(start=0, step=1)`、`repeat(obj, times=None)`；
  - 串联/切片：`chain(*iterables)`、`chain.from_iterable(iterable)`、`islice(iterable, stop)` / `islice(iterable, start, stop, step)`；
  - 累积/映射：`accumulate(iterable, func=None, *, initial=...)`、`starmap(func, iterable)`；
  - 组合：`permutations(iterable, r=None)`、`combinations(iterable, r)`、`combinations_with_replacement(iterable, r)`、`product(*iterables, repeat=1)`；
  - 过滤/分组/并行迭代：`cycle`、`takewhile`、`dropwhile`、`filterfalse`、`zip_longest`、`groupby`、`tee`、`batched`、`compress`、`pairwise`。
- **未提供/有偏差**：
  - `groupby` 是**急切物化**实现：返回的组是 `list`（不是 CPython 的惰性共享组迭代器），会先消费完输入再产出；
  - `accumulate(..., initial=None)` 当前把 `None` 当作“未给 initial”（与 CPython 不同）；
  - `islice` 仅接受位置参数（不支持 `start=`/`stop=`/`step=` 关键字），负索引/`step<=0` 抛 `ValueError`；
  - 原生 `deque`/`Counter` 不在本模块；`itertools` 不提供 `itertools.chain.from_iterable` 之外的 `chain` 额外方法；
  - 没有 `itertools.pairwise` 的脚本回退（由原生提供）；没有 `itertools.tee` 的引用计数语义（使用弱引用 + 最小游标裁剪）；
  - `count` 对数值序列使用原生整数快路径/通用算术回退，非数值 `start`/`step` 在推进时可能抛 `TypeError`。

---

## 2. 接口

### 2.1 无限与重复

| 接口 | 说明 |
|---|---|
| `count(start=0, step=1)` | 无限等差序列；支持 `start`/`step` 关键字；整数走 int48 快路径（超出转通用算术，支持 BigInt），浮点如 `count(0.5, 0.25)` 走通用路径 |
| `repeat(obj, times=None)` | 重复 `obj`；`times=None` 无限；`times<=0` 立即为空；支持 `times=` 关键字；`repeat` 缺失对象抛 `TypeError` |

### 2.2 串联、切片与累积

| 接口 | 说明 |
|---|---|
| `chain(*iterables)` / `chain.from_iterable(iterable)` | 依次串联多个可迭代对象；`chain.from_iterable` 展平一层并返回 `chain` 实例（`isinstance(ci, itertools.chain)` 为真）；`chain` 对象支持 `iter()` 与 `next()` |
| `islice(iterable, stop)` / `islice(iterable, start, stop, step=1)` | 惰性切片；`start`/`stop` 可为 `None`，`step` 必须为正整数；**只接受位置参数**；负索引/非整数/`step<=0` 抛 `ValueError` |
| `accumulate(iterable, func=None, *, initial=...)` | 累积迭代；默认加法，`func` 为二元函数（位置参数）；`initial` 为关键字参数，作为首个产出值；`initial=None` 当前视为未给 `initial` |
| `starmap(func, iterable)` | 对每个元素解包后调用 `func`；元素可为 tuple/list 或其他可迭代对象（如字符串、range、生成器）；函数异常原样传播 |

- `islice` 的消费语义：**先无条件跳过 `start` 个元素，再判断 `stop`**；例如 `islice(it, 7, 3)` 返回空但会消费前 7 个元素，`next(it)` 为 7（见 `477_stdlib_residuals.pyl`）。`stop=None` 时会在产出选中的元素后继续推进到源耗尽；`step` 只决定产出间隔，不改变上述跳过/终止规则。
- `accumulate` 的 `initial` 会先产出 `initial`，再依次对原序列累积；空序列配 `initial` 仍产出 `initial`；`func` 默认 `None` 使用加法。自定义 `func` 会回调脚本，可能触发 GC/重入。
- `starmap` 对 tuple/list 参数走直接展开快路径；其他可迭代元素逐个消费为参数；空参数 `()` 可调用零参函数。

### 2.3 组合数学

| 接口 | 说明 |
|---|---|
| `permutations(iterable, r=None)` | 排列；`r=None` 取输入全长；`r=0` 产出 `[()]`；`r>len` 产出空；`r<0` 抛 `ValueError`；输入按位置处理，重复元素会产生重复排列 |
| `combinations(iterable, r)` | 组合；`r` 必填（位置或 `r=`）；`r=0` 产出 `[()]`；`r>len` 产出空；`r<0` 抛 `ValueError`；按输入顺序 |
| `combinations_with_replacement(iterable, r)` | 可重复组合；`r` 必填；`r=0` 产出 `[()]`；空输入且 `r>0` 产出空；`r<0` 抛 `ValueError` |
| `product(*iterables, repeat=1)` | 笛卡尔积；`repeat` 仅关键字；`repeat=0` 或 `product()` 产出 `[()]`；任一输入为空则产出空；`repeat<0` 抛 `ValueError`；因子总数超过 1,000,000 抛 `ValueError('product() too many factors')` |

- 组合函数在创建迭代器时会先将输入物化为内部列表（与 CPython 行为一致），因此**无限输入会挂死**，大输入会占用内存；结果均为 `tuple`。
- `permutations`/`combinations`/`product` 的原生快路径与重入保护由 `889`/`929`/`747` 等用例覆盖；`product` 对大量重复因子使用迭代索引，不会为每个组合递归建栈。

### 2.4 过滤、分组与并行迭代

| 接口 | 说明 |
|---|---|
| `pairwise(iterable)` | 相邻重叠对：`[1,2,3] -> [(1,2),(2,3)]`；空/单元素输入产出空；原生实现，支持任意可迭代对象 |
| `cycle(iterable)` | 首遍惰性产出并保存元素，之后循环；空输入直接结束；输入无限时永远不会进入循环阶段，且已产出元素持续占用内存 |
| `takewhile(pred, iterable)` | 产出 `pred(x)` 为真的前缀；遇到首个假值即停止（不消费后续） |
| `dropwhile(pred, iterable)` | 跳过 `pred(x)` 为真的前缀，之后全部产出（不再调用 `pred`） |
| `filterfalse(pred, iterable)` | 产出 `pred(x)` 为假的元素；`pred=None` 时用 `bool` 判断 |
| `zip_longest(*iterables, fillvalue=None)` | 对齐拉链，短侧用 `fillvalue` 补齐；内部哨兵避免把真值等于 `fillvalue` 的元素误判为耗尽；无参数时为空 |
| `compress(data, selectors)` | 仅保留 `selectors` 为真的位置对应的 `data` 元素；`zip` 语义，任一序列耗尽即停止 |
| `groupby(iterable, key=None)` | 按连续相同键分组；返回 `(key, list)` 的生成器；`key` 可调用；**急切物化**：首个 `next()` 时会消费完整个输入，组是普通 `list`（可重复访问） |
| `tee(iterable, n=2)` | 返回 `n` 个独立迭代器组成的元组，共享输入与缓冲；`n=0` 返回 `()` 且不消费源；`n<0` 抛 `ValueError('n cannot be negative')`；分支通过弱引用跟踪，缓冲前段按最小游标分块回收 |
| `batched(iterable, n, *, strict=False)` | 按 `n` 个一批产出 `tuple`；`n<1` 抛 `ValueError('n must be at least one')`；`strict=True` 时末批不足 `n` 抛 `ValueError('batched(): incomplete batch')`；`strict=False` 时末批可短 |

- `groupby` 的组是**已物化的列表**，不是 CPython 的惰性共享组；组可重复访问/丢弃不影响底层迭代器，但会一次性消费全部输入（无限输入会挂死）。
- `tee` 的分支共享缓冲：消费较慢的分支会使缓冲保留未读元素；当所有分支都越过某段后，按 `_TEE_CHUNK=57` 整块截断；分支对象被丢弃后其弱引用失效，不再冻结最小游标。无引用计数语义，长生命周期分支需注意缓冲内存。
- `zip_longest` 的 `fillvalue` 可为任意对象（含 `None`/自定义对象）；内部哨兵是独立对象，不会与用户值冲突。
- `batched` 是 CPython 3.12+ 接口，本仓按 3.15 基线提供。

### 2.5 内部原生入口

`_itertools` 除公开函数外还暴露 `chain_new(iterables_tuple_or_list)`、`chain_from_iterable(iterable)` 等供 `itertools.pyl` 使用；业务代码应使用 `itertools` 前端，不直接依赖 `_itertools` 的内部函数。

---

## 3. 示例

### 3.1 无限序列、切片与串联

```python
import itertools

print(list(itertools.islice(itertools.count(), 5)))
print(list(itertools.islice(itertools.count(10, -2), 4)))
print(list(itertools.islice(itertools.count(0.5, 0.25), 3)))
print(list(itertools.repeat('x', 3)), list(itertools.repeat('x', 0)),
      list(itertools.islice(itertools.repeat(9), 3)))

print(list(itertools.chain([1, 2], (3,), range(4, 6))),
      list(itertools.chain.from_iterable([[1, 2], [], [3]])))
ci = itertools.chain.from_iterable([[4, 5]])
print(isinstance(ci, itertools.chain), list(ci),
      next(itertools.chain([8, 9])))

print(list(itertools.islice([0, 1, 2, 3, 4, 5], 3)),
      list(itertools.islice([0, 1, 2, 3, 4, 5], 1, 5, 2)),
      list(itertools.islice(itertools.count(), 1, 10, 3)))

src = iter(range(10))
print(list(itertools.islice(src, 3)), next(src))
src2 = iter(range(10))
print(list(itertools.islice(src2, 7, 3)), next(src2))
```

实测输出：

```text
[0, 1, 2, 3, 4]
[10, 8, 6, 4]
[0.5, 0.75, 1.0]
['x', 'x', 'x'] [] [9, 9, 9]
[1, 2, 3, 4, 5] [1, 2, 3]
True [4, 5] 8
[0, 1, 2] [1, 3] [1, 4, 7]
[0, 1, 2] 3
[] 7
```

- `islice(src, 3)` 产出 0/1/2 后，源迭代器停在 3；`islice(src2, 7, 3)` 虽然结果为空，但已消费前 7 个元素，`next(src2)` 为 7。
- `chain.from_iterable` 返回 `chain` 实例（`isinstance(ci, itertools.chain)` 为 `True`）；`chain([8, 9])` 可直接 `next()`。

### 3.2 累积与映射

```python
import itertools

print(list(itertools.accumulate([1, 2, 3, 4])))
print(list(itertools.accumulate([1, 2, 3], initial=10)))
print(list(itertools.accumulate([1, 2, 3], lambda a, b: a * b)))
print(list(itertools.accumulate([], initial=5)))
print(list(itertools.accumulate([1, 2], initial=None)))

print(list(itertools.starmap(lambda a, b: a * b, [(2, 3), (4, 5)])))
print(list(itertools.starmap(lambda: 2, [(), []])))
```

实测输出：

```text
[1, 3, 6, 10]
[10, 11, 13, 16]
[1, 2, 6]
[5]
[1, 3]
```

- `initial=None` 在本仓按“未给 `initial`”处理，因此输出 `[1, 3]`（见 §5）。
- `starmap` 支持 tuple/list/其他可迭代元素解包；空参数序列可调用零参函数。

### 3.3 组合数学

```python
import itertools

print(list(itertools.permutations([1, 2, 3])))
print(list(itertools.permutations([1, 2, 3], 2)))
print(list(itertools.permutations([1, 2], 0)))

print(list(itertools.combinations([1, 2, 3, 4], 2)))
print(list(itertools.combinations([1, 2], 0)))
print(list(itertools.combinations_with_replacement([1, 2, 3], 2)))

print(list(itertools.product([1, 2], [3, 4])))
print(list(itertools.product([0, 1], repeat=2)))
print(list(itertools.product()), list(itertools.product([1, 2], repeat=0)))
print(list(itertools.product([1], [])))
```

实测输出：

```text
[(1, 2, 3), (1, 3, 2), (2, 1, 3), (2, 3, 1), (3, 1, 2), (3, 2, 1)]
[(1, 2), (1, 3), (2, 1), (2, 3), (3, 1), (3, 2)]
[()]
[(1, 2), (1, 3), (1, 4), (2, 3), (2, 4), (3, 4)]
[()]
[(1, 1), (1, 2), (1, 3), (2, 2), (2, 3), (3, 3)]
[(1, 3), (1, 4), (2, 3), (2, 4)]
[(0, 0), (0, 1), (1, 0), (1, 1)]
[()] [()]
[]
```

- `r=0` 的排列/组合/可重复组合都产出单元素 `()`；任一输入为空时 `product` 产出空；`product()` 与 `repeat=0` 产出 `[()]`。
- 输入在创建迭代器时物化，重复元素按位置处理（如 `permutations([1,1,2])` 会产生重复排列）。

### 3.4 过滤、分组、`tee` 与 `batched`

```python
import itertools

print(list(itertools.islice(itertools.cycle([1, 2]), 5)))
print(list(itertools.takewhile(lambda x: x < 3, [1, 2, 3, 1])))
print(list(itertools.dropwhile(lambda x: x < 3, [1, 2, 3, 1])))
print(list(itertools.filterfalse(None, [0, 1, '', 'a'])),
      list(itertools.filterfalse(lambda x: x % 2, range(6))))
print(list(itertools.zip_longest([1], [2, 3], fillvalue=0)),
      list(itertools.zip_longest([None, None], [1])),
      list(itertools.zip_longest()))
print(list(itertools.compress('abc', [1, 0, 1])),
      list(itertools.compress('abc', [1, 0])))
print(list(itertools.pairwise([])), list(itertools.pairwise([7])),
      list(itertools.pairwise([1, 2, 3, 4])))

print(list(itertools.batched('abcde', 2)))
try:
    list(itertools.batched('abc', 2, strict=True))
except ValueError as e:
    print('strict', str(e))

g = itertools.groupby([1, 1, 2, 2, 1])
gl = list(g)
print(gl, type(gl[0][1]).__name__, list(gl[0][1]))
print([(k, xs) for k, xs in itertools.groupby(['a', 'A', 'b'], key=lambda s: s.lower())])

seen = []
def gen():
    for i in range(4):
        seen.append(i)
        yield i
t0 = itertools.tee(gen(), 0)
print(t0, seen)
t = itertools.tee([1, 2, 3], 2)
print(list(t[0]), list(t[1]))
t2 = itertools.tee([1, 2, 3], 2)
print(next(t2[0]), next(t2[0]), next(t2[1]), list(t2[0]), list(t2[1]))
```

实测输出：

```text
[1, 2, 1, 2, 1]
[1, 2]
[3, 1]
[0, ''] [0, 2, 4]
[(1, 2), (0, 3)] [(None, 1), (None, None)] []
['a', 'c'] ['a']
[] [] [(1, 2), (2, 3), (3, 4)]
[('a', 'b'), ('c', 'd'), ('e',)]
strict batched(): incomplete batch
[(1, [1, 1]), (2, [2, 2]), (1, [1])] list [1, 1]
[('a', ['a', 'A']), ('b', ['b'])]
() []
[1, 2, 3] [1, 2, 3]
1 2 1 [3] [2, 3]
```

- `groupby` 的组是 `list`（不是 CPython 的惰性组）；`groupby` 首个 `next()` 会消费全部输入后再产出各组。
- `tee(gen(), 0)` 返回空元组且不消费源（`seen` 仍为空）；分支独立消费时按共享缓冲回放。
- `zip_longest` 的内部哨兵与 `fillvalue` 无关，`fillvalue=None` 时 `None` 值不会被误判为耗尽。

---

## 4. 构建、部署与测试

- **无需编译**：`itertools` 是脚本模块；`_itertools` 是内建原生模块，随 VM 惰性注册，无外置 `.pil` 依赖。
- **embed 裁剪**：如自定义 embed 清单，需保留 `itertools` 脚本模块及内建 `_itertools` 注册；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\100_lang_v03.pyl
build\pylua.exe tests\suite\294_prelude_fixes.pyl
build\pylua.exe tests\suite\477_stdlib_residuals.pyl
build\pylua.exe tests\suite\493_audit_p0_p1_p2.pyl
build\pylua.exe tests\suite\701_stdlib_round4.pyl
build\pylua.exe tests\suite\747_vm_reentry_depth.pyl
build\pylua.exe tests\suite\763_audit_low_misc.pyl
build\pylua.exe tests\suite\889_itertools_kernels.pyl
build\pylua.exe tests\suite\896_lazy_native_imports.pyl
build\pylua.exe tests\suite\907_sum_range_fastpath.pyl
build\pylua.exe tests\suite\908_iter_natiter_fastpath.pyl
build\pylua.exe tests\suite\918_itertools_chain_fastpath.pyl
build\pylua.exe tests\suite\919_itertools_pairwise_starmap_native.pyl
build\pylua.exe tests\suite\929_itertools_combinatorics_fastpath.pyl
build\pylua.exe tests\suite\947_iterator_fastpaths.pyl
```

  覆盖：`islice` 消费语义（`477`）、`product` 多因子/深度（`747`）、`chain.from_iterable` 返回类型（`763`）、原生组合/`pairwise`/`starmap` 快路径（`889`/`919`/`929`）、`chain` 快路径（`918`）、`accumulate`/`islice`/`pairwise`/`starmap` 快路径（`947`）等。

---

## 5. 已知偏差与使用限制

1. **`groupby` 急切物化**：本仓 `groupby` 在首次迭代时一次性收集全部分组并返回 `(key, list)`；CPython 的组是惰性共享迭代器。优点是组可重复访问/丢弃不影响底层迭代器，缺点是会立即消费全部输入，**不能用于无限迭代器**。
2. **`accumulate(initial=None)`**：当前实现把 `initial=None` 视为未给 `initial`（`has_init = initial is not None`），因此 `accumulate([1, 2], initial=None)` 输出 `[1, 3]`；CPython 会把 `None` 当作初始值并尝试相加。需要显式 `None` 初值时请避免依赖此接口或自行包装。
3. **`islice` 仅位置参数**：不支持 `start=`/`stop=`/`step=` 关键字；负索引、非整数、`step<=0` 抛 `ValueError`。消费语义是**先跳过 `start` 个再判断 `stop`**：`islice(it, 7, 3)` 返回空但消费 7 个元素；`stop=None` 会推进到源耗尽。
4. **`cycle`**：首遍惰性保存已产出元素；输入无限时不会进入循环阶段，且保存列表持续增长；大输入注意内存。
5. **`tee`**：共享缓冲按最小游标每 57 个元素整块裁剪；无引用计数，靠弱引用感知分支是否仍存活。慢分支会保留缓冲；分支对象需显式释放/退出作用域；`n<0` 抛 `ValueError`，`n=0` 返回 `()` 且不消费源。
6. **`product`/`permutations`/`combinations` 输入物化**：创建迭代器时先把输入转内部列表，无限输入会挂死；`product` 因子总数超过 1,000,000 抛 `ValueError`；`permutations`/`combinations` 的 `r<0` 抛 `ValueError`，`r>len` 返回空，`r=0` 返回 `[()]`；重复元素按位置处理。
7. **`starmap`**：对每个元素解包后调用 `func`；函数异常原样传播；元素可为 tuple/list/任意可迭代对象；单次展开参数上限 1,000,000。若函数抛出 `StopIteration`，原生实现按迭代结束处理（与普通异常传播不同，业务函数不应把 `StopIteration` 当控制流）。
8. **`count`**：整数序列走 int48 快路径并自动回退通用算术（支持浮点、BigInt）；非数值 `start`/`step` 可能延迟到 `next()` 才报 `TypeError`；`repeat(obj, times)` 的 `times` 为负按 0 处理，`times=None` 无限。
9. **`zip_longest`/`compress`**：`zip_longest` 无参数时为空，`fillvalue` 不影响耗尽判定（内部独立哨兵）；`compress` 按 `zip(data, selectors)` 停止于较短序列。
10. **`batched`**：`n<1` 抛 `ValueError`；`strict=True` 且末批不足 `n` 抛 `ValueError('batched(): incomplete batch')`；`strict=False` 允许末批短于 `n`。
11. **线程与共享**：迭代器属于创建它的 VM，不能跨 `threads` VM 共享；原生迭代器内部状态无锁；`groupby`/`tee` 的脚本状态同样 VM 本地。跨 VM 数据共享请使用 `thread_shared`。

---

## 6. 相关文档

- [collections 模块](collections.md)
- [functools 模块](functools.md)
- [heapq 模块](heapq.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [子模块文档索引](README.md)

# functools 模块使用说明及示例

> 模块名：`functools`（脚本前端 `stdlib/functools.pyl` + 原生内核 `_functools`：`reduce` / `partial` / `cmp_to_key` / `lru_cache`，`src/runtime/lru_mod.cpp` 等）
> 接口基线：CPython 3.15.2 `functools` 常用接口子集；口径为**主要接口兼容**，偏差见 §5
> 回归用例：`tests/suite/100_lang_v03.pyl`、`294_prelude_fixes.pyl`、`307_contextlib_functools.pyl`、`477_stdlib_residuals.pyl`、`493_audit_p0_p1_p2.pyl`、`699_stdlib_p1_fixes.pyl`、`701_stdlib_round4.pyl`、`711_audit11_batch2.pyl`、`733_descriptor_protocol.pyl`、`757_audit_p2_stdlib.pyl`、`763_audit_low_misc.pyl`、`891_p1_4_fixes.pyl`、`895_native_types.pyl`、`905_lru_key_fastpath.pyl`、`906_perf_round_20261225.pyl`
> 相关：[collections 模块](collections.md)、[itertools 模块](itertools.md)、[typing 类型化系统设计及使用说明](../typing类型化系统设计及使用说明.md)、[标准库说明](../标准库说明.md)、[已知问题](../已知问题.md)、[嵌入指南](../嵌入指南.md)

---

## 1. 定位与设计

### 1.1 分层结构

```text
业务代码: import functools
  ▼
stdlib/functools.pyl（脚本前端）
  ├─ 再导出原生：reduce / partial（类型对象）/ lru_cache（脚本适配）/ cmp_to_key（脚本包装）
  ├─ cache = lru_cache(maxsize=None)
  ├─ wraps / total_ordering / singledispatch（_Dispatch）
  └─ cached_property
        ▼
_functools（原生内核，启动期注册）
  ├─ src/runtime/lru_mod.cpp：lru_cache 的 T_LRU（真 LRU 链表 + map + cache_info/cache_clear）
  ├─ reduce：原生归约循环（runtime.cpp）
  ├─ partial：T_PARTIAL 原生可调用对象（vm_call.cpp precall 分派）
  └─ cmp_to_key：原生比较键对象（OBJ_FLAG_CMPKEY）
```

- **原生内核**：
  - `reduce`：原生循环，避免脚本逐项调用开销；空序列无初值抛 `TypeError`；
  - `partial`：`T_PARTIAL` 原生可调用对象，保存 `fn`/绑定位置参数/关键字字典；调用在 `vm_call.cpp` 的 `precall` 分派，不经过脚本 `__call__` 包装；提供 `func`/`args`/`keywords` 只读属性；
  - `cmp_to_key`：原生比较键对象，比较时直接调用用户 `mycmp`，供 `sorted(..., key=cmp_to_key(cmp))` 使用；
  - `lru_cache`：`T_LRU` 包装，真 LRU（命中 O(1) 重排到尾、有界淘汰摘头），支持 `maxsize`（`None` 无界、负数按 0）与 `typed`；提供 `cache_info()`、`cache_clear()`、`__wrapped__`；带重入/`cache_clear` 期间键回调保护（`busy` 时绕过缓存直接调用）。
- **脚本前端**：
  - `lru_cache` 负责兼容 `@lru_cache`、`@lru_cache(128)`、`@lru_cache(None)`、`@lru_cache(128, True)`、`@lru_cache(maxsize=..., typed=...)` 等调用形式，内部转交原生 `_functools.lru_cache`；
  - `cache(fn)` 等价 `lru_cache(fn, maxsize=None)`；
  - `wraps`、`total_ordering`、`singledispatch`（`_Dispatch`）、`cached_property` 为脚本实现；`cmp_to_key` 包装原生 `_cmp_to_key_native`。
- **GC/生命周期**：`T_PARTIAL`、`T_LRU` 为原生 GC 类型，遍历 `fn/args/keywords`、缓存键/值；`lru_cache` 缓存强引用键和结果（不会自动释放大对象）；`reduce`/`partial`/`cmp_to_key` 调用期间遵守根与重入守卫；脚本 `singledispatch` 注册表、`cached_property` 缓存属于当前 VM/实例。
- **状态与线程**：`lru_cache` 包装对象、`partial`、`singledispatch` 注册表都归属创建它的 VM；不同 VM 不共享缓存；同 VM 由单线程模型保证；`cached_property` 缓存写入实例 `__dict__`。跨 VM 共享数据请使用 `thread_shared`，不要直接共享 Python 对象。

### 1.2 能力边界

- **已支持**：`reduce`、`partial`、`cmp_to_key`、`lru_cache`（含 `cache_info`/`cache_clear`/`__wrapped__`）、`cache`、`wraps`、`total_ordering`、`singledispatch`（`register`、MRO/ABC 回退、无参 `@register` 注解注册、方法绑定）、`cached_property`（非数据描述符 + `__set_name__` + 实例字典缓存）。
- **未提供/有偏差**：
  - 顶层 `functools` 没有 `update_wrapper`、`partialmethod`、`singledispatchmethod`（`hasattr` 均为 `False`）；需要这些 API 的代码需自行实现或调整；
  - `lru_cache` 包装对象没有转发 `__name__`/`__doc__`（`getattr(wrapper, '__name__', None)` 为 `None`），但保留 `__wrapped__`、`cache_info()`、`cache_clear()`；
  - `lru_cache` 的关键字参数按调用时字典顺序参与键（当前实现不排序），同义换序可能被当作不同缓存键；`cache_info()` 返回普通 4 元组，不是具名元组（不能用 `.hits`）；
  - `singledispatch` 用于实例方法时，`__get__` 把 `self` 作为第一实参传入，因此实际按 `self` 的类型分派而非业务参数；`singledispatchmethod` 未提供，方法多分派请改用模块级函数或自行包装；
  - `partial` 嵌套不扁平化：`partial(partial(f, ...), ...)` 的 `func` 是内层 `partial`，`args` 仅外层绑定参数；`partial` 的 `func`/`args`/`keywords` 为只读属性；
  - `singledispatch` 只有单分派（按第一个参数类型），不支持多分派；`register` 无参形式要求函数有首参数注解；
  - `total_ordering` 只补比较方法，不检查 `__eq__` 是否存在；`cached_property` 无线程锁、无 `__set__`，首次访问写入实例 `__dict__`。

---

## 2. 接口

### 2.1 `reduce`

```python
reduce(function, iterable[, initializer])
```

- 从左到右累积：有 `initializer` 时以它为初值，否则以第一个元素为初值；空序列无初值抛 `TypeError('reduce() of empty iterable with no initial value')`；有初值时返回初值。
- 原生循环实现，支持生成器/任意可迭代对象；`function` 异常原样传播；调用期间遵守根/重入守卫（`331`/`332`/`661`/`687` 回归覆盖）。

### 2.2 `partial`

```python
partial(func, *args, **keywords)
```

| 属性/行为 | 说明 |
|---|---|
| `p.func` / `p.args` / `p.keywords` | 原函数/绑定位置参数元组/绑定关键字字典（只读；赋值抛 `AttributeError`） |
| `p(*more_args, **more_keywords)` | 先传入绑定的位置参数，再追加调用时位置参数；关键字以调用时提供者覆盖绑定值 |
| `repr(p)` | `functools.partial(<func repr>, ...)` 形式（含函数对象地址，不保证跨运行稳定） |
| 嵌套 | `partial(partial(f, 1, 2), 9)` 的 `func` 是内层 `partial`，`args` 为 `(9,)`；调用按层组合，不扁平化 |
| `isinstance(p, functools.partial)` | 为 `True`；`partial` 是原生类型对象，可直接用于 `isinstance` |

- 支持位置参数与关键字参数；调用时新关键字覆盖绑定关键字；`partial` 可作为回调/可调用对象传递。
- 关键字参数绑定时不检查目标函数签名，错误在调用时由目标函数抛出。

### 2.3 `cmp_to_key`

```python
cmp_to_key(mycmp)
```

- `mycmp(a, b)` 返回负数/0/正数；返回的键对象支持 `<`、`<=`、`==`、`!=`、`>`、`>=`，比较时直接调用 `mycmp`。
- 主要用于 `sorted(iterable, key=cmp_to_key(cmp))`；`mycmp` 返回值不符合比较语义会导致排序结果异常。原生键对象，避免每次比较构造脚本包装。

### 2.4 `lru_cache` 与 `cache`

```python
lru_cache(fn=_UNSET, maxsize=128, typed=False)
cache(fn)
```

| 接口/属性 | 说明 |
|---|---|
| `@lru_cache` / `@lru_cache()` | 默认 `maxsize=128`、`typed=False` |
| `@lru_cache(maxsize=None)` | 无界缓存（`cache_info().maxsize` 为 `None`） |
| `@lru_cache(128, True)` / `@lru_cache(maxsize=2, typed=True)` | `typed=True` 把参数/关键字值类型纳入键 |
| `maxsize=0` | 不缓存任何结果（`cache_info()` 的 `currsize` 恒 0，misses 递增） |
| `maxsize<0` | 当前原生实现等价于 `0`（不缓存），`cache_info().maxsize` 为 `0` |
| `cache(fn)` | 等价 `lru_cache(fn, maxsize=None)`，无界缓存 |
| `wrapper.cache_info()` | 返回普通 4 元组 `(hits, misses, maxsize, currsize)`（不是具名元组，不能用 `.hits`） |
| `wrapper.cache_clear()` | 清空缓存并重置 `hits/misses/currsize` 为 0（`maxsize` 不变） |
| `wrapper.__wrapped__` | 指向被装饰原函数；当前 wrapper 不转发 `__name__`/`__doc__` |

- **真 LRU**：命中后把条目移到链表尾；达到 `maxsize` 时从链表头淘汰最久未使用项；`maxsize=None` 无界；`maxsize=0` 直接调用原函数不写缓存。
- **缓存键**：
  - 非 `typed` 且单参数为 `int`/`str` 时直接以参数作键（快路径）；
  - 其他情况构造键元组（参数 + 关键字标记/键值；`typed=True` 再附加参数类型与关键字值类型）；
  - 关键字参数按调用时字典顺序参与键，当前实现不排序（`f(a=1,b=2)` 与 `f(b=2,a=1)` 可能不同键）；
  - 参数必须可哈希，不可哈希（如 `list`）抛 `TypeError('unhashable type: ...')`。
- **异常与重入**：被包装函数抛异常时不写缓存（每次调用重新 miss）；`lru_cache` 内部维护 `busy` 标记，若用户键的 `__hash__`/`__eq__` 回调重入同一缓存，内层绕过缓存直接调用，避免破坏链表/map；键回调中 `cache_clear()` 有回滚/校验保护。
- **强引用**：缓存持有键和结果的强引用；长期缓存大对象会阻止 GC，需用 `cache_clear()` 或自行管理。
- `cache_info()`/`cache_clear()` 是原生 `T_LRU` 方法；`lru_cache` 脚本层只做装饰器调用形式适配。

### 2.5 `wraps`

```python
wraps(wrapped, assigned=('__module__', '__name__', '__qualname__', '__doc__',
                         '__annotations__', '__type_params__'),
      updated=('__dict__',))
```

- 返回装饰器 `deco(wrapper)`：把 `wrapped` 的 `assigned` 属性逐个复制到 `wrapper`（缺失或不可写时跳过），把 `updated` 中的字典合并到 `wrapper` 对应字典，最后设置 `wrapper.__wrapped__ = wrapped`。
- 当前顶层没有 `update_wrapper`；`wraps` 内部直接实现复制逻辑。`wraps` 保留 `__wrapped__` 供 `inspect.signature`/`typing.get_type_hints` 等解包。

### 2.6 `total_ordering`

```python
total_ordering(cls)
```

- 类必须至少定义 `__lt__`/`__le__`/`__gt__`/`__ge__` 之一，否则抛 `ValueError("total_ordering requires one of __lt__/__le__/__gt__/__ge__")`。
- 根据已有根比较方法补齐其余三个比较方法；实现显式参与 `==`/`!=`，不是简单取反；对 `NotImplemented` 原样返回。
- 不检查/不自动提供 `__eq__`；通常应同时定义 `__eq__`。

### 2.7 `singledispatch`

```python
@singledispatch
def func(x): ...
```

| 接口 | 说明 |
|---|---|
| `func.register(cls, impl=None)` | 注册 `cls` 的实现；`@func.register(SomeType)` 装饰器形式；`func.register(SomeType, impl)` 直接注册 |
| `@func.register`（无参） | 从被装饰函数的首参数注解取类型并注册；无注解/无首参注解抛 `TypeError` |
| `func.registry` | `{type: impl}` 字典（按注册顺序保存） |
| `func(*args, **kw)` | 无参数时调用默认实现；否则按第一参数类型查找：精确类型 → MRO 基类 → 遍历 registry 做 `isinstance`（支持 ABC 虚拟子类）→ 默认实现 |
| 方法绑定 | `_Dispatch.__get__` 在实例访问时返回绑定闭包，将 `self` 作为第一实参传入（**因此按 `self` 类型分派**，不是按业务参数） |

- 单分派：只按第一个参数的类型；无多分派（`multipledispatch`）；没有 `singledispatchmethod`；`_Dispatch` 没有 `dispatch()` 方法，只有 `registry`/`register`/`__call__`/`__get__`。
- 没有首参数的调用直接走默认实现；第一参数为 `None` 时按 `NoneType` 分派；ABC 虚拟子类通过 `isinstance` 回退命中。

### 2.8 `cached_property`

```python
@cached_property
def value(self): ...
```

- 非数据描述符（无 `__set__`/`__delete__`）：首次访问计算 `func(instance)` 并写入 `instance.__dict__[attrname]`；之后实例字典直接遮蔽描述符，不再调用函数。
- `__set_name__(owner, name)` 记录 `attrname`；同一个 `cached_property` 实例被绑定到两个不同名字抛 `TypeError`；未调用 `__set_name__` 时访问抛 `TypeError`。
- `attrname`/`func`/`__doc__` 可读；`__repr__` 为 `<cached_property '<func name>'>`；无线程锁（单 VM 线程模型）；源码对无 `__dict__` 的实例访问抛 `TypeError('No __dict__ found on type ...')`（本 VM 普通实例通常都有 `__dict__`，`__slots__` 不改变这一点）。
- 由于是非数据描述符，给实例同名属性赋值会直接覆盖缓存（写入实例字典），之后读取新值；需要只读缓存请在业务层避免赋值。

---

## 3. 示例

### 3.1 `reduce`、`partial` 与 `cmp_to_key`

```python
import functools

print(functools.reduce(lambda a, b: a + b, [1, 2, 3, 4], 10))
print(functools.reduce(lambda a, b: a + b, [1, 2, 3, 4]))
print(functools.reduce(lambda a, b: a + b, [], 7))

def f(a, b, c=0, d=0):
    return (a, b, c, d)

p1 = functools.partial(f, 1, 2)
p2 = functools.partial(f, 1, c=2)
print(p1(3), p1(c=4), p1(3, d=5))
print(p2(9), p2(9, d=7), p2(9, c=8))
print(p1.func is f, p1.args, p1.keywords, p2.keywords,
      isinstance(p1, functools.partial))
p4 = functools.partial(p1, 9)
print(p4(8), p4.func is f, p4.args, p4.keywords)

def cmp(a, b):
    return (a > b) - (a < b)
print(sorted([3, 1, 2], key=functools.cmp_to_key(cmp)))
k = functools.cmp_to_key(cmp)
a, b = k(1), k(2)
print(a < b, a <= b, a == b, a != b, a > b, a >= b)
```

实测输出：

```text
20
10
7
(1, 2, 3, 0) (1, 2, 4, 0) (1, 2, 3, 5)
(1, 9, 2, 0) (1, 9, 2, 7) (1, 9, 8, 0)
True (1, 2) {} {'c': 2} True
(1, 2, 9, 8) False (9,) {}
[1, 2, 3]
True True False True False False
```

- `partial` 的新关键字覆盖绑定关键字；嵌套 `partial(p1, 9)` 不扁平化，`func` 是内层 `p1`，`args` 仅 `(9,)`。
- `partial` 属性只读；`p1.args = (1,)` 抛 `AttributeError`（当前错误文案可能为 `'partial' object has no attribute 'args'`）。
- `reduce` 空序列无初值抛 `TypeError`；有初值返回初值。

### 3.2 `lru_cache` 与 `cache`

```python
import functools

@functools.lru_cache(maxsize=2)
def sq(n):
    return n * n

print(sq(2), sq(3), sq(2), sq(4), sq(2), sq(3))
print(sq.cache_info())
sq.cache_clear()
print(sq.cache_info())

calls = []
@functools.lru_cache(None)
def fu(x):
    calls.append(x)
    return x
print(fu(1), fu(1), fu(1.0), fu(True), calls, fu.cache_info())

@functools.lru_cache(maxsize=8, typed=True)
def ft(x):
    return x
print(ft(1), ft(1.0), ft(True), ft.cache_info())

@functools.lru_cache(maxsize=0)
def fz(x):
    calls.append(('z', x))
    return x
print(fz(1), fz(1), fz.cache_info())

@functools.lru_cache(maxsize=8)
def kwf(a=0, b=0):
    return a + b
print(kwf(a=1, b=2), kwf(b=2, a=1), kwf(1, b=2), kwf.cache_info())

@functools.cache
def fib(n):
    return n if n < 2 else fib(n - 1) + fib(n - 2)
print(fib(20), fib.cache_info())
```

实测输出：

```text
4 9 4 16 4 9
(2, 4, 2, 2)
(0, 0, 2, 0)
1 1 1.0 1.0 [1, 1.0] (2, 2, None, 2)
1 1.0 True (0, 3, 8, 3)
1 1 (0, 2, 0, 0)
3 3 3 (0, 3, 8, 3)
6765 (18, 21, None, 21)
```

- `cache_info()` 是普通 4 元组 `(hits, misses, maxsize, currsize)`；`maxsize=None` 时第三项为 `None`。
- `maxsize=2` 下命中会重排 LRU：`sq(2)` 命中后 `3` 成为最旧，`sq(4)` 淘汰 `3`。
- `typed=True` 下 `1`、`1.0`、`True` 分别 miss（类型参与键）；`maxsize=0` 不缓存；`cache` 无界缓存。
- `kwf(a=1,b=2)` 与 `kwf(b=2,a=1)` 当前按关键字顺序生成不同键（`misses=3`）；`fu(True)` 命中 `(1.0,)` 是因为键元组相等（`True == 1.0`），属于当前键构造语义。
- `sq.__wrapped__` 存在；`getattr(sq, '__name__', None)` 当前为 `None`（wrapper 未转发元数据）。

### 3.3 `wraps`、`total_ordering`、`singledispatch`、`cached_property`

```python
import functools

def base(x):
    'doc-base'
    return x

@functools.wraps(base)
def wrapper(x):
    return base(x)
print(wrapper.__name__, wrapper.__doc__, wrapper.__wrapped__ is base)
print(hasattr(functools, 'update_wrapper'),
      hasattr(functools, 'partialmethod'),
      hasattr(functools, 'singledispatchmethod'),
      hasattr(functools, 'cached_property'))

@functools.total_ordering
class Ver:
    def __init__(self, v): self.v = v
    def __eq__(self, o): return isinstance(o, Ver) and self.v == o.v
    def __lt__(self, o): return self.v < o.v
print(Ver(1) < Ver(2), Ver(2) >= Ver(1), Ver(1) <= Ver(1), Ver(3) > Ver(1))

@functools.singledispatch
def fmt(x):
    return 'default:' + str(x)

@fmt.register(int)
def _(x):
    return 'int:' + str(x)

@fmt.register(str)
def _(x):
    return 'str:' + x

@fmt.register
def _float(x: float):
    return 'float:' + str(x)

print(fmt(1), fmt('a'), fmt(1.5), fmt([]))

class Obj:
    @functools.singledispatch
    def m(self, x):
        return 'default'
    @m.register(int)
    def _(self, x):
        return 'int'

o = Obj()
print(o.m(1), o.m('x'))

class CP:
    def __init__(self):
        self.calls = 0
    @functools.cached_property
    def value(self):
        self.calls += 1
        return 42

c = CP()
print(c.value, c.value, c.calls, c.__dict__['value'], CP.value.attrname)
```

实测输出：

```text
base doc-base True
False False False True
True True True True
int:1 str:a float:1.5 default:[]
default default
42 42 1 42 value
```

- `wraps` 复制 `__name__`/`__doc__` 并设置 `__wrapped__`；顶层缺少 `update_wrapper`/`partialmethod`/`singledispatchmethod`。
- `singledispatch` 普通函数按首参数类型分派；`@fmt.register` 无参形式读取首参数注解 `float`；实例方法上使用 `@singledispatch` 会按 `self` 类型分派（`o.m(1)`/`o.m('x')` 都落到默认实现），方法多分派需自行处理或改用模块级函数。
- `cached_property` 首次访问计算一次并写入实例 `__dict__`；之后读取直接命中实例字典。

---

## 4. 构建、部署与测试

- **无需编译**：`functools` 是脚本模块；`_functools` 为内建原生模块（启动期注册，`lru_cache` 的 `T_LRU` 由 `lru_mod.cpp` 提供），无外置 `.pil` 依赖。
- **embed 裁剪**：如自定义 embed 清单，需保留 `functools` 脚本模块及内建 `_functools` 注册；常规构建随标准库加载。
- **回归测试**：

```bat
build\pylua.exe tests\suite\100_lang_v03.pyl
build\pylua.exe tests\suite\294_prelude_fixes.pyl
build\pylua.exe tests\suite\307_contextlib_functools.pyl
build\pylua.exe tests\suite\477_stdlib_residuals.pyl
build\pylua.exe tests\suite\493_audit_p0_p1_p2.pyl
build\pylua.exe tests\suite\699_stdlib_p1_fixes.pyl
build\pylua.exe tests\suite\701_stdlib_round4.pyl
build\pylua.exe tests\suite\711_audit11_batch2.pyl
build\pylua.exe tests\suite\733_descriptor_protocol.pyl
build\pylua.exe tests\suite\757_audit_p2_stdlib.pyl
build\pylua.exe tests\suite\763_audit_low_misc.pyl
build\pylua.exe tests\suite\891_p1_4_fixes.pyl
build\pylua.exe tests\suite\895_native_types.pyl
build\pylua.exe tests\suite\905_lru_key_fastpath.pyl
build\pylua.exe tests\suite\906_perf_round_20261225.pyl
```

  覆盖：`lru_cache` 调用形式/无界 `maxsize=None`/`maxsize=0`/`typed`/键快路径/递归重入、`partial` 属性与调用、`reduce` 生成器/异常、`cmp_to_key` 排序、`wraps`/`total_ordering`/`singledispatch`/`cached_property` 回归。

---

## 5. 已知偏差与使用限制

1. **缺少顶层 API**：当前 `functools` 没有 `update_wrapper`、`partialmethod`、`singledispatchmethod`；`hasattr(functools, ...)` 均为 `False`。`wraps` 自带元数据复制逻辑，但需要 `update_wrapper` 或方法级 `singledispatchmethod` 的代码需自行适配。
2. **`lru_cache` wrapper 元数据**：wrapper 提供 `cache_info()`、`cache_clear()`、`__wrapped__`，但不转发 `__name__`/`__doc__`（`getattr(sq, '__name__', None)` 为 `None`）；需要保留函数名时可在装饰后手动设置或用 `functools.wraps` 包装外层。
3. **`lru_cache` 键语义**：单参数 `int`/`str` 走快路径；其他参数组成元组键；关键字参数按调用时字典顺序参与键（不排序，`a=1,b=2` 与 `b=2,a=1` 可能不同键）；`typed=True` 将参数/关键字值类型纳入键；`cache_info()` 是普通 4 元组，不是具名元组；`maxsize` 负数按 0 处理（不缓存）；`maxsize=0` 不缓存；缓存强引用键与结果，大对象长期缓存会阻止 GC。
4. **`lru_cache` 重入/异常**：被包装函数抛异常时不写缓存；键的 `__hash__`/`__eq__` 回调重入同一缓存时内层绕过缓存直接调用；`cache_clear()` 在键回调期间有校验保护。不要依赖缓存条目在异常/重入期间的部分写入。
5. **`partial` 嵌套与属性**：`partial` 不扁平化嵌套 `partial`（`func` 是内层 partial，`args` 只含当前层绑定参数）；`func`/`args`/`keywords` 为只读属性，赋值抛 `AttributeError`（当前错误文案可能不标准）；`repr` 含函数对象地址，不保证稳定。
6. **`cmp_to_key`**：比较函数必须返回负数/0/正数；返回其他类型或违反全序会导致排序/比较异常；键对象用于排序，不适合作为持久化数据。
7. **`singledispatch` 方法限制**：实例方法上的 `_Dispatch.__get__` 将 `self` 作为第一实参，导致按 `self` 类型分派而非业务参数（`o.m(1)`/`o.m('x')` 可能都走默认实现）；没有 `singledispatchmethod`；没有 `.dispatch()` 方法；无参 `@register` 要求首参数注解；只做单分派，无多分派。
8. **`total_ordering`**：至少需要一个 `__lt__`/`__le__`/`__gt__`/`__ge__` 根方法，否则 `ValueError`；不检查 `__eq__` 是否实现；不改变已有方法；对 `NotImplemented` 原样返回。
9. **`cached_property`**：非数据描述符，无 `__set__`/`__delete__`，无线程锁；首次访问缓存到实例 `__dict__`，之后直接实例字典遮蔽；实例无 `__dict__` 时访问抛 `TypeError`；同一个 `cached_property` 实例绑定到两个名字抛 `TypeError`；给同名实例属性赋值会覆盖缓存。
10. **线程与共享**：`lru_cache`、`partial`、`singledispatch` 注册表、`cached_property` 缓存都归属创建 VM/实例，不能跨 `threads` VM 共享；`lru_cache` 无跨 VM 锁；跨 VM 共享数据请用 `thread_shared`。

---

## 6. 相关文档

- [collections 模块](collections.md)
- [itertools 模块](itertools.md)
- [typing 类型化系统设计及使用说明](../typing类型化系统设计及使用说明.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)
- [嵌入指南](../嵌入指南.md)
- [子模块文档索引](README.md)

# weakref 弱引用模块设计与使用说明

> 模块名：`weakref`（公开原生模块，启动期注册）
> 源码：`src/core/gc.cpp`（`WeakRef` 类型与清理/回调 drain）、`src/runtime/stdlib_sys.cpp`（`ref` 入口）
> 脚本扩展：`stdlib/_prelude.pyl`（`WeakKeyDictionary` / `WeakValueDictionary` / `finalize`）
> 相关：[gc](gc.md)、[GC内存管理机制](../GC内存管理机制.md)

## 1. 定位与设计

`weakref` 提供不延长对象寿命的引用，用于缓存、观察者、父子关系等场景。实现要点：

- **仅堆对象可弱引用**：标量（`int`/`float`/`None`/`bool` 等）没有堆身份，`weakref.ref(42)` 抛 `TypeError`；`GCObject` 实例/容器/函数等可弱引用。
- **弱引用对象**：`T_WEAKREF` 原生对象，持 `referent` 与可选 `callback`；GC 遍历时**不追踪 referent**（弱语义），因此不保活目标。
- **调用语义**：`w()` 返回 referent；referent 已被回收后返回 `None`。
- **回调时机与参数（重要偏差）**：referent 被回收时，回调进入待 drain 队列；在 GC 后的安全点（`gc_check`/`gc_full` 入口）执行。**本仓回调参数是“正在死亡的 referent 对象”，不是 weakref 对象本身**（与 CPython 的 `callback(weakref)` 不同）；referent 会被保活到回调 drain 完成，回调内可安全读取其属性。回调抛出的异常会被忽略/记录，不破坏 GC 流程。
- **drain 防重入**：`weak_drain_depth` 限制嵌套深度（上限 32）；drain 使用 `mm::RootScope` 批量钉住队列项，不冻结 GC，允许回调内分配。
- **OOM 路径**：回调入队扩容失败时丢弃回调并清空槽，避免留下陈旧 callback 白保活一轮。
- **弱键/弱值字典与 finalize** 在 `_prelude.pyl` 脚本层实现：`WeakKeyDictionary`、`WeakValueDictionary`、`weakref.finalize`（含 `atexit` 注册与 `_run_exitfuncs` 倒序执行）。

## 2. 接口

### 2.1 原生模块

| 接口 | 说明 |
|---|---|
| `ref(obj[, callback])` | 创建弱引用；`callback` 可为位置第 2 参或 `callback=` 关键字；非堆对象抛 `TypeError` |

返回的 `ReferenceType` 对象可调用：`r()` → referent 或 `None`。

### 2.2 脚本层扩展（`_prelude.pyl`）

| 接口 | 说明 |
|---|---|
| `weakref.WeakKeyDictionary` | 弱键字典；键死亡后自动清理条目 |
| `weakref.WeakValueDictionary` | 弱值字典；值死亡后自动清理条目 |
| `weakref.finalize(obj, func, *args, **kwargs)` | 对象死亡或进程退出时调用 `func(*args, **kwargs)`；支持 `alive`/`peek`/`detach`/`atexit`、`__call__` 手动触发、`_run_exitfuncs()` |
| `weakref._run_exitfuncs()` | 执行仍存活的 `atexit=True` finalize（CLI 退出钩子调用） |

## 3. 使用示例

```python
import weakref
import gc

class Box:
    def __init__(self, v):
        self.v = v

# 1) 活/死 deref
keep = []
def make():
    b = Box(7)
    keep.append(b)
    return weakref.ref(b)

r = make()
print(r() is not None, r().v)
keep.clear()
gc.collect()
print(r() is None)

# 2) 回调：本仓回调收到的是 referent 对象
log = []
def make_cb():
    b = Box(9)
    w = weakref.ref(b, lambda obj: log.append(obj.v))
    del b
    return w

w = make_cb()
gc.collect()
gc.collect()
print(w() is None, log)

# 3) 弱值字典
class Heavy:
    def __init__(self, k):
        self.k = k

wvd = weakref.WeakValueDictionary()
h = Heavy('a')
wvd['a'] = h
print(wvd['a'].k)
del h
gc.collect()
print('a' in wvd)

# 4) finalize
events = []
f = weakref.finalize(Box(1), lambda: events.append('done'))
print(f.alive)
gc.collect()
gc.collect()
print(f.alive, events)
```

预期输出：

```
True 7
True
True [9]
a
False
True
False ['done']
```

## 4. 限制与注意事项

- **回调参数与 CPython 不同**：本仓 `callback(referent)`；CPython 为 `callback(weakref)`。移植代码若依赖 `callback` 参数调用 `wr()` 或读取 `wr.__callback__`，需要改为直接使用传入对象或调整逻辑。
- **回调是异步/延迟的**：对象被 GC 标记死亡后，回调在后续安全点 drain；不要假设 `gc.collect()` 返回时回调一定已执行（可能需要再次 `gc.collect()` 或进入下一次 safepoint）。
- **弱引用本身不保活**：`w = weakref.ref(obj)` 后若没有其他强根，对象可在下一个安全点被回收；测试/缓存中需显式保留强引用（如示例中的 `keep`）。
- **`WeakKeyDictionary` 键需可哈希**：与 CPython 同型；键对象死亡后的清理依赖 GC 与弱引用回调。
- **`finalize` 不保证进程退出时全部执行**：`atexit=True` 的 finalize 在 CLI 退出钩子执行；嵌入宿主需自行调用 `weakref._run_exitfuncs()` 或 `pyl_atexit` 等价钩子；`atexit=False` 只响应对象回收/手动调用。
- **回调异常**：回调内异常不会向外传播，不应依赖它做关键清理；需要确定性清理请用 `try/finally` 或上下文管理器。
- **线程**：弱引用对象属于创建它的 VM；不要跨 VM 线程传 `Value`/弱引用对象；跨线程缓存请用 `thread_shared` 或序列化。

## 5. 相关文档

- [gc 模块](gc.md)
- [GC 内存管理机制](../GC内存管理机制.md)
- [标准库说明](../标准库说明.md)
- [已知问题](../已知问题.md)

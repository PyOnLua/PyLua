# gc 模块设计与使用说明

> 模块名：`gc`（公开原生模块，启动期注册）
> 源码：`src/core/gc.cpp`、`src/runtime/stdlib_sys.cpp`
> 详细机制：[GC内存管理机制](../GC内存管理机制.md)、[GC配置](../GC配置.md)

## 1. 定位与设计

`gc` 暴露 PyOnLua 的**移动式分代 GC** 控制面与观测面。当前 GC 基于 `mm::Heap`：

- **年轻代（young）**：Immix 可搬区，minor GC 采用 STW 复制/晋升；对象地址会变化；
- **老年代（old）**：非搬 `OldSpace`，major GC 使用增量三色标记 + 增量清扫；
- **根**：精确根 + 显式 safepoint；分配本身不触发 GC，GC 只在显式 safepoint/阈值检查点发生；
- **OOM**：分配失败走零分配 `MemoryError` 单例，不构造新异常对象。

`gc` 模块本身只做**参数转换 + 调用 `mm::Heap`/`VM` 状态**，不直接实现回收算法。`collect()` 是完整 major 回收，`collect_minor()` 只做年轻代回收（搬迁）。`stats()` 返回快照字典，字段名稳定，便于监控/回归对比。`paused()` 是项目扩展的上下文管理器（CPython 无此 API），窗口内禁用 GC、退出时恢复进入前状态；它不等价于 `disable()` 的粘性开关，窗口内手动 `disable()`/`enable()` 的净效果会被对齐到进入前状态（详见 `_prelude.pyl` 的 `_GcPaused`）。

## 2. 接口概览

### 2.1 回收与开关

| 接口 | 说明 |
|---|---|
| `collect()` | 触发一次完整（major）回收 |
| `collect_minor()` | 只做年轻代回收（搬迁） |
| `disable()` / `enable()` / `isenabled()` | 禁用/启用/查询 GC；禁用期间仍可显式 `collect` |
| `paused()` | 上下文管理器：窗口内暂停 GC，退出恢复 |
| `stress_on()` / `stress_minor_on()` / `stress_off()` | 压力模式：每次分配触发 major / 只触发 minor / 关闭 |

### 2.2 阈值与调参

| 接口 | 说明 |
|---|---|
| `set_threshold(t0, t1)` / `get_threshold()` | 兼容 CPython 的阈值接口（映射到本仓触发参数） |
| `set_young(n)` / `get_young()` | 年轻代容量/规模参数（软配置，运行时安全判定优先） |
| `set_young_fill(pct)` / `get_young_fill()` | 年轻代填充触发比例 |
| `set_old_limit(bytes)` / `get_old_limit()` | 老年代软上限 |
| `set_major_threshold(bytes)` / `get_major_threshold()` | major 触发阈值 |
| `set_young_auto(flag)` / `get_young_auto()` | 年轻代自动调节开关 |

### 2.3 统计

`stats()` 返回字典，主要字段：

- 规模/相位：`objects`、`young_objects`、`phase`、`gray`；
- 年轻代/老年代：`young_capacity`、`young_used`、`old_used`、`old_limit` 等；
- 触发/比例：`young_fill_pct`、`minor_frac_pct`、`stepmul_pct`、`major_growth_pct` 等；
- 暂停/周期：minor/major 暂停次数与耗时、周期耗时；
- 吞吐：`alloc_bytes_total`、`reclaim_bytes_total`、`copy_bytes_total`、`promote_bytes_total`、`gc_pause_ns_total`、`gc_pause_pct`。

具体键集合随版本可能扩展，消费方应按“存在即读”的方式使用。

## 3. 使用示例

```python
import gc

st = gc.stats()
print('objects' in st, 'young_objects' in st, 'phase' in st)
print(gc.isenabled())

gc.collect_minor()
gc.collect()

gc.disable()
print(gc.isenabled())
gc.enable()
print(gc.isenabled())

with gc.paused():
    x = [i for i in range(100)]
    print('inside paused:', gc.isenabled())
print('after paused:', gc.isenabled())

gc.stress_minor_on()
gc.stress_off()
print('stress toggled')
```

预期输出：

```
True True True
True
False
True
inside paused: False
after paused: True
stress toggled
```

## 4. 限制与注意事项

- **软配置语义**：`set_young`/`set_old_limit`/`set_major_threshold` 等按“请求值”处理，运行时安全判定优先，生效值可能落后于请求值且可通过 `stats()` 观测；不要假设设置后立即精确等于目标值。详见 [GC 软配置口径](../GC配置.md)。
- **压力模式仅用于调试/回归**：`stress_on()` 每次分配都触发 GC，性能极差；测试结束务必 `stress_off()`。
- **`disable()` 不阻止显式回收**：禁用的是自动触发，不是 `collect()`；在原生扩展/关键区可用 `gc.disable()` 或 C++ `NoGCGuard`/`GcPause`，但必须配对恢复。
- **`stats()` 的数值是快照**：并发线程各自有独立 VM/GC；一个 VM 的统计不包含其他 VM。
- **不要依赖 `collect()` 的即时对象回收来释放 OS 资源**：终结器/弱引用回调在 GC 后的安全点 drain；需要确定性释放请用上下文管理器/`finally`/`weakref.finalize`。
- **与 CPython 的差异**：没有引用计数、没有分代 0/1/2 阈值语义；`get_threshold/set_threshold` 为兼容映射；`gc.paused()` 为项目扩展。
- **原生 C++ 侧**：与 `gc` 模块对应的 RAII 守卫（`GcPause`/`NoGCGuard`/`Root`/`Handle` 等）见 [GC内存管理机制](../GC内存管理机制.md)。

## 5. 相关文档

- [GC 内存管理机制](../GC内存管理机制.md)
- [GC 配置](../GC配置.md)
- [VM 整体架构与程序流程](../VM整体架构与程序流程.md)
- [weakref 模块](weakref_弱引用.md)
- [标准库说明](../标准库说明.md)

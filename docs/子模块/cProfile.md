# cProfile 模块（原生内核 `_cProfile` + 脚本前端 `cProfile`/`pstats`）设计与使用说明

> 原生内核：`_cProfile`，源码 `src/runtime/stdlib_sys.cpp`（`ProfState`/采样器），启动期注册
> 脚本前端：`stdlib/cProfile.pyl`、`stdlib/pstats.pyl`
> 相关：[性能对比报告（2026-12-28）](../性能对比_CPython3.15.2_2026-12-28.md)、[调试说明](../pdb_bdb调试使用说明.md)

## 1. 定位与设计

`cProfile` 是 PyOnLua 的**安全点采样剖析器**，不是 CPython 的确定性插桩 profiler：

- **原生内核 `_cProfile`**：
  - 在 VM 的 `gc_check` 安全点采样当前顶帧 `Proto` 名，维护 `name -> 样本数` 直方图与总样本数；
  - 采样间隔固定为每 64 次 `gc_check` 调用（`countdown=64`），由 `prof_sample(vm)` 在安全点触发；
  - 模块函数：`enable()`、`disable()`、`reset()`、`counts()`（返回当前直方图字典的副本/快照）；
  - 状态挂在 `vm.prof`（每 VM 独立），`vm_destroy` 时 `prof_destroy` 释放；不新增 GC 对象；
  - 由于只采样顶帧函数名，**没有调用次数、调用者/被调用者、单次耗时、内置函数细分**；`Profile(timer=..., subcalls=..., builtins=...)` 参数仅兼容占位。
- **`cProfile` 脚本前端**：
  - 转出 `enable/disable/reset/counts`；
  - `Profile` 类：`enable/disable/getstats/create_stats/snapshot_stats/dump_stats/print_stats/run/runctx/runcall/__enter__/__exit__`；
  - `dump_stats(filename)` 以 JSON 写直方图（不是 CPython marshal 格式，文件不互通）；
  - 模块级便捷函数（如 `print_stats`）与 `pstats.Stats` 渲染。
- **`pstats`**：把 `{函数名: 样本数}` 渲染成表格，支持 `sort_stats`（按名称/样本数等排序）与 `print_stats`；列含义与 CPython 不同（无 `ncalls/tottime/cumtime` 真实计时）。

## 2. 接口概览

### 2.1 原生 `_cProfile`

| 接口 | 说明 |
|---|---|
| `enable()` | 开启采样 |
| `disable()` | 关闭采样 |
| `reset()` | 清空直方图与总数 |
| `counts()` | 返回 `{函数名: 样本数}` 字典 |

### 2.2 脚本 `cProfile` / `pstats`

| 接口 | 说明 |
|---|---|
| `Profile(timer=None, timeunit=None, subcalls=True, builtins=True)` | 剖析器对象（参数兼容占位） |
| `Profile.enable/disable/getstats/create_stats/snapshot_stats/dump_stats/print_stats` | 控制与输出 |
| `Profile.run(cmd)` / `runctx(cmd, globals, locals)` / `runcall(func, *args, **kw)` | 运行并收集 |
| `Profile.__enter__/__exit__` | 上下文管理 |
| `pstats.Stats(counts).sort_stats(...).print_stats()` | 报表渲染 |

## 3. 使用示例

```python
import cProfile

def work(n):
    s = 0
    for i in range(n):
        s += i
    return s

p = cProfile.Profile()
p.enable()
for _ in range(3):
    work(20000)
p.disable()

stats = p.getstats()
print(isinstance(stats, dict))
print(len(stats) >= 0)

# 模块级接口
cProfile.reset()
cProfile.enable()
work(10000)
cProfile.disable()
print(isinstance(cProfile.counts(), dict))

# 上下文管理
with cProfile.Profile() as p2:
    work(10000)
print(isinstance(p2.getstats(), dict))
```

预期输出（采样结果取决于执行路径，仅结构断言）：

```
True
True
True
True
```

## 4. 限制与注意事项

- **采样而非插桩**：样本只在 `gc_check` 安全点每 64 次调用取一次；短函数/纯原生调用可能采不到；统计是近似值，不适合精确计费/逐调用分析。
- **只有函数名计数**：没有调用次数、调用关系、累计耗时、内置函数条目；`pstats` 的列与 CPython 不同，不能直接对比 CPython profile 结果。
- **`Profile` 构造参数**：`timer/timeunit/subcalls/builtins` 仅兼容占位；不能传自定义计时器，也不支持 `builtins=True` 细分。
- **`dump_stats` 格式**：输出 JSON 直方图，不是 CPython marshal 格式；`pstats.Stats` 读取本仓格式，不能与 CPython profile 文件互读。
- **`runctx` 的 `locals`**：本仓 `exec` 无独立 locals 形参，前端用 globals 副本 + locals 覆盖近似，再把结果回写；与 CPython 精确 locals 语义有偏差。
- **开销**：开启采样会在安全点做一次哈希表更新（每 64 次 `gc_check`），有轻微开销；生产环境不要长期开启。
- **线程/多 VM**：剖析状态属于每个 VM；worker VM 的采样不汇总到源 VM；需要跨线程分析请在各 VM 内分别采集。
- **嵌套/重入**：`enable/disable` 为全局每 VM 状态；嵌套启用/关闭需自行配对，`disable()` 直接关闭而非引用计数。

## 5. 相关文档

- [标准库说明](../标准库说明.md)
- [性能对比报告（2026-12-28）](../性能对比_CPython3.15.2_2026-12-28.md)
- [pdb/bdb 调试使用说明](../pdb_bdb调试使用说明.md)
- [已知问题](../已知问题.md)

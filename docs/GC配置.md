# GC 配置（新生代 / 老年代 / 触发比例 / 自动调节）

> 适用分支：`newgc`（可移动 semispace 年轻代 + 非移动老年代）。
> 设计背景见 [移动式分代GC_2026-12-06](移动式分代GC_2026-12-06.md)。

## 1. 配置入口与优先级

同一参数可以经环境变量、CLI、宿主 API、脚本 `gc` 模块设置。优先级（后写者胜）：

1. 脚本运行时 `gc.set_*`（最高）
2. 宿主运行时 `pyl_gc_set_*` / `Engine::set_gc_*`
3. CLI `--gc-*`
4. 环境变量 `PYLUA_GC_*`（在 `vm_create` 读取）
5. 编译期默认

环境变量和 CLI 使用 **KiB**；脚本/宿主 API 使用 **字节**。所有尺寸按 64 KiB 对齐，semispace 每侧夹紧 **64 KiB–64 MiB**。

## 2. 配置表

| 配置项 | 环境变量 | CLI | 脚本 API | 宿主 API | 默认 |
|---|---|---|---|---|---|
| 新生代每侧大小 | `PYLUA_GC_NURSERY_KB` | `--gc-nursery=KB` | `gc.set_nursery(bytes)` / `gc.get_nursery()` | `pyl_gc_set_nursery` / `pyl_gc_get_nursery` | 256 KiB；`0`=请求关闭 |
| semispace 填充触发比 | `PYLUA_GC_FILL_PCT` | `--gc-fill-pct=N` | `gc.set_nursery_fill(pct)` / `gc.get_nursery_fill()` | `pyl_gc_set_nursery_fill` | 90% |
| minor 触发比 | `PYLUA_GC_MINOR_PCT` | `--gc-minor-pct=N` | `gc.set_threshold(t0)` / `gc.get_threshold()` | `pyl_gc_set_minor_pct` | 25% |
| major 增量步进倍率 | `PYLUA_GC_STEPMUL_PCT` | `--gc-stepmul-pct=N` | `gc.set_threshold(_, t1)` / `gc.get_threshold()` | `pyl_gc_set_stepmul_pct` | 50% |
| 老年代软上限 | `PYLUA_GC_OLD_LIMIT_KB` | `--gc-old-limit=KB` | `gc.set_old_limit(bytes)` / `gc.get_old_limit()` | `pyl_gc_set_old_limit` | `0`=不限 |
| major 增长比 | `PYLUA_GC_MAJOR_GROWTH_PCT` | `--gc-major-growth-pct=N` | `gc.set_major_threshold(...)` / `gc.get_major_threshold()` | `pyl_gc_set_major_policy` | 200（2× 存活） |
| major 最小 minor 数 | `PYLUA_GC_MAJOR_MIN_MINORS` | `--gc-major-minors=N` | 同上 | 同上 | 16 |
| major 最小字节 | `PYLUA_GC_MAJOR_MIN_KB` | `--gc-major-min-kb=KB` | 同上 | 同上 | 1024 KiB |
| 自动扩缩新生代 | `PYLUA_GC_NURSERY_AUTO` | `--gc-nursery-auto=0/1` | `gc.set_nursery_auto(bool)` / `gc.get_nursery_auto()` | `pyl_gc_set_nursery_auto` | 0（关） |

补充：

- `gc.set_threshold(t0, t1)` 沿用本项目既有语义：`t0` 是 minor 触发百分比（占 `total_bytes`），`t1` 是增量 major 的步进倍率；**不是** CPython 的分配计数三元组。
- `gc.get_threshold()` 返回 `(minor_frac_pct, stepmul_pct)`。
- `gc.set_major_threshold(growth_pct[, min_minors[, min_bytes]])` 后两个参数可省略（保留当前值）。

## 3. 触发公式

### 3.1 minor

满足任一条件即触发：

```
young_bytes > max(total_bytes × minor_frac_pct / 100, 256 KiB)
nursery_used >= nrs_cap × nursery_fill_pct / 100
```

- `minor_frac_pct` 默认 25，范围 1–10000。
- `nursery_fill_pct` 默认 90，范围 1–100；用于避免 semispace 满后新对象静默落到非移动年轻代。

### 3.2 major

minor 之后满足任一条件即启动增量 major（非整程 STW）：

```
total_bytes > live_bytes_last_major × major_growth_pct / 100
minor_since_major >= major_min_minors && total_bytes > major_min_bytes
```

默认 200%（2 倍存活）、16 次 minor、1 MiB 下限。

### 3.3 老年代软上限

`old_limit_bytes > 0` 时，在 GC 安全点检查：

- `old_bytes >= old_limit_bytes` 且处于 `PAUSE`、软上限已武装 → 启动一次增量 major，`old_limit_hits++`；
- 触发后进入冷却：老年代回落到上限的 7/8 以下，或又发生一次 minor，才重新武装；
- 回收后仍超限也**不抛错、不阻断分配**；只在 `gc.stats()` 中体现。

> 这是“软上限”，不是 Java `-Xmx` 式硬上限。分配点不触发 GC 是本引擎的既有契约，因此无法在分配瞬间可靠拦截。

### 3.4 大对象阈值

进入 semispace 的单对象上限随新生代尺寸联动：

```
large_obj_max = clamp(nursery_size / 16, 4 KiB, 16 KiB)
```

超过阈值的对象直接走非移动年轻代/老年代，避免整块复制。

## 4. 软设置：请求值 vs 生效值

所有配置都是**请求值**。运行时安全判定优先，生效值可以落后：

- **硬约束不可覆盖**：`PYLUA_NO_MOVE=1`、自定义分配器、`PYLUA_NO_POOL`、故障注入下 nursery 硬禁用；脚本 `gc.set_nursery` 报 `RuntimeError`，宿主 setter 返回 `false`。
- **扩容**：新容量必然 ≥ 当前已分配字节，下一次 minor 复制进新空间。
- **缩容**：仅当 `pending_cap >= nrs_used[active]`（当前已分配对象上界，含死对象）才应用；否则保持旧尺寸，`resize_status="deferred"`，下一次 minor 在更小的 used 上再试。
- **关闭（`set_nursery(0)`）**：仅当 nursery 为空时落地；否则 deferred，等 `gc.collect()` 把存活者全部晋升、nursery 清空后再关闭。
- **分配失败**：保持旧 pair，状态 `oom`；脚本显式 `set_nursery` 在预分配失败时抛 `MemoryError`。
- **不做强制 promote_all 缩容**：装不下就原地不动，GC 正确性不依赖配置被满足。

`gc.get_nursery()` 返回**生效值**（当前每侧容量）；请求值看 `gc.stats()['nursery_requested']`。

## 5. 自动调节

默认关闭；`gc.set_nursery_auto(True)` / `PYLUA_GC_NURSERY_AUTO=1` / `--gc-nursery-auto=1` 开启。

每次非 full、非 promote_all 的 minor 收尾且 `phase == PAUSE` 时评估：

- `survivor_bytes` = 本轮复制到 to-space 的字节（不含直接晋升）；
- `survivor_bytes > cap/2` 且未到 64 MiB → 请求 2×；
- `survivor_bytes < cap/8` 连续 8 个 minor 且未到 64 KiB → 请求 ½；
- 两次调整至少间隔 4 个 minor；`freeze` / `user_pause` / `phase != PAUSE` 不调整；
- 自动请求同样走软判定；缩容被 deferred 时保留请求，下次再试；
- 显式 `gc.set_nursery` 覆盖一次并重置连续计数；`gc.set_nursery_auto(False)` 关闭自动。

## 6. `gc.stats()` 字段

在原有 `objects_bytes/objects/nursery_bytes/nursery_size/nursery_objects/phase/gray/roots` 之外新增：

| 字段 | 含义 |
|---|---|
| `nursery_used` | 当前 active 片 bump 用量（含对齐填充） |
| `nursery_requested` | 请求的每侧容量（0=请求关闭） |
| `nursery_pending_size` | 已预分配、等待切换的每侧容量 |
| `nursery_peak` | 单侧 used 历史峰值 |
| `nursery_auto` | 自动调节是否开启 |
| `resize_status` | `idle/pending/applied/deferred/rejected/oom` |
| `resize_count` | 成功安装 pending pair 的次数 |
| `last_resize_reason` | `none/manual/grow/shrink/off/deferred/oom` |
| `survivor_bytes` | 上一轮复制到 to-space 的字节 |
| `minor_count` / `moved` / `promoted` | 累计 minor 次数 / 复制字节 / 晋升字节 |
| `remembered` | 记忆集条目数（t1 + t2） |
| `payload_bytes` / `payload_peak` | 容器载荷记账字节 / 峰值（list items、dict entries+index、bytearray/array、instance slots、shape edges、lru slots） |
| `pool_outstanding` / `pool_slabs` | payload 块池在用的块数 / 已分配 slab 数 |
| `co_scanned` / `co_skipped` / `co_stack_bytes` | 本轮扫描/跳过的协程数、登记协程栈总字节（脏位跳扫见 [内存管理](内存管理.md) §2.2） |
| `minor_threshold` / `nursery_trigger` | safepoint 快判缓存的两个阈值（`young_threshold` 与 `minor_threshold` 同源） |
| `old_bytes` | 老年代字节（两次 major 之间含已死未清扫对象，是上界） |
| `old_limit` / `old_limit_hits` | 软上限与触发次数 |
| `minor_frac_pct` / `stepmul_pct` / `nursery_fill_pct` | 当前触发参数 |
| `young_threshold` | 当前 minor 字节阈值（floor 256 KiB） |
| `major_growth_pct` / `major_min_minors` / `major_min_bytes` | major 触发参数 |
| `minor_since_major` / `live_bytes_last_major` | major 调度状态 |
| `large_obj_max` | 当前大对象阈值 |

## 7. 示例

环境变量：

```bash
# Windows cmd
set "PYLUA_GC_NURSERY_KB=512"
set "PYLUA_GC_FILL_PCT=80"
set "PYLUA_GC_OLD_LIMIT_KB=65536"
set "PYLUA_GC_NURSERY_AUTO=1"
pylua app.pyl
```

CLI（覆盖环境变量）：

```bash
pylua --gc-nursery=128 --gc-old-limit=1024 --gc-minor-pct=10 app.pyl
```

脚本：

```python
import gc

gc.set_nursery(512 * 1024)      # 请求每侧 512 KiB；下一次 minor/collect 软应用
gc.set_nursery_fill(80)         # semispace 用到 80% 触发 minor
gc.set_threshold(10, 20)        # minor 占堆 10%，major 步进 20%
gc.set_old_limit(64 * 1024 * 1024)
gc.set_major_threshold(150, 8, 2 * 1024 * 1024)
gc.set_nursery_auto(True)

s = gc.stats()
print(s['nursery_size'], s['nursery_requested'], s['resize_status'])
```

宿主 C++：

```cpp
pylua::Engine eng;
eng.set_gc_nursery(512 * 1024);
eng.set_gc_old_limit(64 * 1024 * 1024);
eng.set_gc_major_policy(150, 8, 2 * 1024 * 1024);
eng.set_gc_nursery_auto(true);
```

## 8. 与 Java 参数的对应关系

| Java | PyLua | 说明 |
|---|---|---|
| `-Xmn`（年轻代大小） | `PYLUA_GC_NURSERY_KB` / `gc.set_nursery` | semispace 每侧大小；总年轻代约为 2× |
| `-Xmx`（最大堆） | `PYLUA_GC_OLD_LIMIT_KB` / `gc.set_old_limit` | **软上限**：只触发 major，不 OOM |
| `-XX:NewRatio` | `minor_frac_pct` / `nursery_fill_pct` | 用最小触发比例代替固定分代比例 |
| `-XX:MaxTenuringThreshold` | 固定 2 次 minor 晋升 | 当前不开放配置 |
| `-XX:InitiatingHeapOccupancyPercent` | `old_limit` + `major_growth_pct` | 老年代占用触发并发 major |
| G1 自适应年轻代 | `gc.set_nursery_auto(True)` | 按存活率扩缩，默认关闭 |

## 9. 已知边界

- 老年代上限是软上限，回收后仍超限不会抛 `MemoryError`。
- `old_bytes` 在两次 major 之间包含已死未清扫对象，触发会偏早；`sweep_full` 后精确重算。
- 缩容/关闭可能长期 `deferred`（存活集大于目标或 nursery 一直非空），这是“运行态优先”的预期行为。
- `PYLUA_GC_NURSERY_KB=0` 的语义是“请求关闭”（软），不是“使用默认值”。
- 本页参数只影响 GC 调度与 semispace 尺寸，不改变对象模型、根协议或 ABI。

## 10. Immix 年轻代（默认）

年轻代默认使用 Immix（Block 32 KiB / Line 128 B）；`PYLUA_IMMIX=0` 回退 semispace，`PYLUA_NO_MOVE=1` 恒关闭 Immix。所有可搬类型（含 LIST/DICT/INSTANCE/BYTEARRAY/ARRAY/MEMVIEW）都在 Immix 里；外置 payload 的死亡释放由 sweep 逐对象完成，终结器复活与 MemView 导出计数走 Immix 专用路径。semispace 参数不再影响 Immix 空间；`nrs_target` 仍决定 Immix 的 Block 上限（`cap / 32 KiB`）。

保守 C 栈扫描会把仅被栈字定位的对象原址钉住（pin-only），该对象及其子图会持续存活到栈字消失为止；因此依赖“对象立刻可回收”的计数类测试需要先解除容器引用再采样。

| 配置项 | 环境变量 | 默认 | 夹紧 |
|---|---|---|---|
| BlockArena 区段大小 | `PYLUA_IMMIX_CHUNK`（KiB） | 4 MiB | 64 KiB–16 MiB，向下取整到 32 KiB 整数倍 |

- 区段只决定“每次向分配器申请多少”，不是年轻代总上限；Immix 按需增长，实际驻留 ≈ 已增长 Block 数 × 32 KiB（单个区段内部可能有余量）。
- 区段大小在 Immix 空间创建时固定，之后不再变化；小堆建议 64–256 KiB，大堆再放大以摊薄分配器调用。
- `PYLUA_IMMIX_CHUNK=0` 或未设置 = 4 MiB；非法/超范围值被夹紧而非报错。
- 该开关不改变对象布局与 ABI，只影响 Immix 扩块粒度。

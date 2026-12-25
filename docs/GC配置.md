# GC 配置（Immix 年轻代 / 老年代 / 触发比例 / 增量步进）

> 适用分支：`mm_heap`（`mm::Heap` 唯一收集器：可移动 Immix 年轻代 + 非移动老年代 + 三色 + 增量 major）。
> 运行机制见 [内存管理](内存管理.md)；历史设计稿 [移动式分代GC_2026-12-06](移动式分代GC_2026-12-06.md) 仅作背景。

## 1. 配置入口与优先级

同一参数可以经环境变量、宿主 API、脚本 `gc` 模块设置。优先级（后写者胜）：

1. 脚本运行时 `gc.set_*`（最高）
2. 宿主运行时 `pyl_gc_set_*` / `Engine::set_gc_*`
3. 环境变量 `PYLUA_*`（在 `vm_create` 读取）
4. 编译期默认

环境变量尺寸用 **KiB**；脚本/宿主 API 用 **字节**。**没有 `--gc-*` CLI 参数**（历史文档中的 CLI 表已退役）。

## 2. 配置表

| 配置项 | 环境变量 | 脚本 API | 宿主 API | 默认 |
|---|---|---|---|---|
| 年轻代增长上限 | 无（只有 `PYLUA_IMMIX_CHUNK` 控制申请粒度） | `gc.set_young(bytes)` / `gc.get_young()` | `pyl_gc_set_young` / `pyl_gc_get_young` | `0`（=内核默认，上限 4096 Block） |
| 年轻代填充触发比 | `PYLUA_GC_FILL_PCT` | `gc.set_young_fill(pct)` / `gc.get_young_fill()` | `pyl_gc_set_young_fill` | 90% |
| minor 触发比 | `PYLUA_GC_MINOR_PCT` | `gc.set_threshold(t0)` / `gc.get_threshold()` | `pyl_gc_set_minor_pct` | 25% |
| major 增量步进倍率 | `PYLUA_GC_STEPMUL_PCT` | `gc.set_threshold(_, t1)` / `gc.get_threshold()` | `pyl_gc_set_stepmul_pct` | 150% |
| 老年代软上限 | `PYLUA_GC_OLD_LIMIT_KB` | `gc.set_old_limit(bytes)` / `gc.get_old_limit()` | `pyl_gc_set_old_limit` | `0`=不限 |
| major 增长比 | `PYLUA_GC_MAJOR_GROWTH_PCT` | `gc.set_major_threshold(...)` / `gc.get_major_threshold()` | `pyl_gc_set_major_policy` | 200（2× 存活） |
| major 最小 minor 数 | `PYLUA_GC_MAJOR_MIN_MINORS` | 同上 | 同上 | 16 |
| major 最小字节 | `PYLUA_GC_MAJOR_MIN_KB` | 同上 | 同上 | 1024 KiB |
| Immix 区段大小 | `PYLUA_IMMIX_CHUNK`（KiB） | 无 | 无（`HeapConfig::chunk_bytes`） | 4 MiB |

补充：

- `gc.set_threshold(t0, t1)` 沿用本项目既有语义：`t0` 是 minor 触发百分比（占 `total_bytes`），`t1` 是增量 major 的步进倍率；**不是** CPython 的分配计数三元组。
- `gc.get_threshold()` 返回 `(minor_frac_pct, stepmul_pct)`。
- `gc.set_major_threshold(growth_pct[, min_minors[, min_bytes]])` 后两个参数可省略（保留当前值）。
- **已退役**：`PYLUA_GC_YOUNG_KB`、`--gc-*` CLI、`PYLUA_GC_YOUNG_AUTO` / 自动扩缩年轻代（`gc.set_young_auto` 保留占位：写入原样读回，不改变回收）。`PYLUA_NO_MOVE` 已随旧引擎删除；需要“全部对象非移动/每次分配都经 alloc_fn”的场景用自定义分配器或 `PYLUA_NO_POOL=1`（二者都会关闭年轻代）。

## 3. 触发公式

### 3.1 minor

```
minor_threshold = max(total_bytes × minor_frac_pct / 100,
                      2 × young_used 快照,
                      256 KiB)
young_trigger   = max(young_cap × young_fill_pct / 100, minor_threshold)
```

到期判据（`gc_check`）：`Heap::young_used() > minor_threshold` 或 `young_used >= young_trigger` 或 `payload_bytes > payload_trigger`。

- `minor_frac_pct` 默认 25，范围 1–10000。
- `young_fill_pct` 默认 90，范围 1–100。
- `payload_trigger = max(payload_bytes + payload_bytes × minor_frac_pct / 100, 1 MiB)`，随每次阈值重算滚动——固定 1 MiB 会让大载荷程序每个安全点都判定到期。

### 3.2 major

启动增量 major（非整程 STW）：

```
old_limit_bytes > 0 && armed && old_bytes >= old_limit_bytes
total_bytes + payload_bytes > (live_bytes_last_major + live_payload_last_major) × major_growth_pct / 100
minor_since_major >= major_min_minors && total_bytes >= major_min_bytes
```

默认 200%（2 倍存活）、16 次 minor、1 MiB 下限。`live_*_last_major` 在每次 minor / major 收尾刷新，**基线包含年轻代存活量**（只记老年代会让“major 刚结束”就被增长判据误判）。

`start_major` 入口先做一轮 STW full-minor（`promote_all`），随后按分配债预算分步推进：

```
budget = max(step_debt × stepmul_pct / 100 + 1024, 64 KiB)
```

### 3.3 老年代软上限

`old_limit_bytes > 0` 时，在 GC 安全点检查：

- `old_bytes >= old_limit_bytes` 且已武装 → 启动一次增量 major，`old_limit_hits++`，随后 **disarm**；
- 老年代回落到上限的 7/8 以下再重新武装（防“刚收完仍超限”在每个安全点反复全量回收）；
- 回收后仍超限也**不抛错、不阻断分配**；只在 `gc.stats()` 中体现。

> 这是“软上限”，不是 Java `-Xmx` 式硬上限。分配点不触发 GC 是本引擎的既有契约，因此无法在分配瞬间可靠拦截。

### 3.4 大对象阈值

超过 `kLargeObjectThreshold`（2026-12-25 起为 `kMaxSmallObjectBytes`，约 31 KiB）的对象直接进老年代大页，不进 Immix、不参与复制；`kTypeNonMoving`/`kTypeLargeOnly` 类型同样直接老年代。死大对象页在 major 清扫后进入 OldSpace 复用池（默认上限 128 页 / 16 MiB），重复分配同量级大对象无需每次 malloc/建页表；`direct_alloc_`（自定义分配器/故障注入/`PYLUA_NO_POOL`）下禁用复用池，保证每次分配都经 `alloc_fn`。

## 4. 软设置：请求值 vs 生效值

所有配置都是**请求值**。运行时安全判定优先，生效值可以落后：

- **硬约束不可覆盖**：自定义分配器、`PYLUA_NO_POOL=1`、`PYLUA_ALLOC_FAIL_HARD/NTH` 下年轻代硬禁用（`disable_young=true`，所有对象走 alloc_fn）。
- **`gc.set_young(bytes)`**：映射为 Immix **Block 上限**（`blocks = clamp(bytes / 32 KiB, 1, 4096)`），只限制后续增长；已分配 Block 不回收、不重建。`set_young(0)` 恢复内核默认上限 4096 Block。
- **读取口径**：`gc.get_young()` 与 `gc.stats()['young_cap']` 回读**请求值**；实际 Immix 容量看 `gc.stats()['young_cap_effective']`。
- **分配失败**：保持现有空间；不发生强制 promote_all 缩容。

## 5. 自动调节（已退役）

旧引擎的“按存活率自动扩缩年轻代”已删除。`gc.set_young_auto(True/False)`、`gc.get_young_auto()` 与 `gc.stats()['young_auto']` 仅保留兼容占位：写入原样读回，不影响回收。老年代软上限 + 增长比 + 最小 minor 数就是当前的调度面。

## 6. `gc.stats()` 字段

| 字段 | 含义 |
|---|---|
| `objects_bytes` | 对象字节总量（young + old） |
| `objects` / `young_objects` | 全堆对象数 / 其中年轻代对象数（Heap 维护增量计数，O(1) 读取） |
| `alloc_bytes_total` / `reclaim_bytes_total` | 用户对象分配累计字节 / 真死对象回收累计字节（不含 GC 搬迁副本） |
| `copy_bytes_total` / `promote_bytes_total` | GC 搬迁复制累计字节（含晋升） / 晋升到老年代累计字节 |
| `heap_uptime_ns` | Heap 创建至今墙钟时间（纳秒，用于吞吐/暂停占比计算） |
| `young_used` | Immix 当前分配字节（安全点快照；收口后=存活字节） |
| `young_cap` / `young_requested` | 请求的年轻代预算（`young_target` 优先，否则阈值） |
| `young_cap_effective` / `young_peak` | 内核实际 Immix 容量 |
| `young_auto` | 占位（自动调节已退役） |
| `resize_status` | `idle/applied/rejected/oom` |
| `resize_count` | `gc.set_young` 生效次数 |
| `last_resize_reason` | `none/manual/grow/shrink/off/oom` |
| `survivor_bytes` / `promoted` | 晋升字节（`HeapStats::promoted_bytes`） |
| `moved` | 复制/搬迁字节（`HeapStats::moved_bytes`） |
| `old_bytes` | 老年代字节（两次 major 之间含已死未清扫对象，是上界） |
| `old_limit` / `old_limit_hits` | 软上限与触发次数 |
| `minor_count` / `major_count` | 内核累计回收次数 |
| `minor_pause_ns_total` / `_last` / `_max` | minor 暂停耗时累计/最近/峰值（纳秒；不含终结器与后置回调） |
| `major_step_count` | 增量 major 步进次数 |
| `major_step_ns_total` / `_last` / `_max` | 单步 major 耗时累计/最近/峰值（纳秒；不含终结器与后置回调） |
| `major_cycle_ns_total` / `_last` / `_max` | 完整 major 周期跨度累计/最近/峰值（纳秒；`start_major` 到周期完成，含步进之间的 mutator 时间） |
| `gc_pause_ns_total` / `gc_pause_pct` | minor + major 单步暂停累计纳秒 / 占 `heap_uptime_ns` 的百分比（派生字段） |
| `barrier_checks` | 开启 `PYLUA_GC_VERIFY_BARRIERS=1` 时校验过的老年代 holder 累计数（关闭时保持 0） |
| `remembered` | 唯一记忆集当前条目数（major 收尾清空） |
| `gray` | 标记灰栈当前长度 |
| `payload_bytes` / `payload_peak` | 容器载荷记账字节 / 峰值（list items、dict entries+index、bytearray/array、instance slots、shape edges、lru slots） |
| `pool_outstanding` / `pool_slabs` | payload 块池在用块数 / 已分配 slab 数 |
| `co_scanned` / `co_skipped` / `co_stack_bytes` | 本轮扫描/跳过的协程数、登记协程栈总字节 |
| `minor_threshold` / `young_threshold` / `young_trigger` | safepoint 快判缓存的两个阈值（前两者同源） |
| `minor_frac_pct` / `stepmul_pct` / `young_fill_pct` | 当前触发参数 |
| `major_growth_pct` / `major_min_minors` / `major_min_bytes` | major 触发参数 |
| `minor_since_major` / `live_bytes_last_major` | major 调度状态（基线含年轻代） |
| `large_obj_max` | 大对象阈值上限（报告值 8192） |
| `phase` | 镜像 `Heap::Phase`：0=Idle，2=MajorPropagate，3=MajorAtomic，4=MajorSweep |
| `roots` | 当前显式根栈占用 |

## 7. 示例

环境变量：

```bash
# Windows cmd（注意 set "VAR=value" 引号，避免尾随空格）
set "PYLUA_GC_FILL_PCT=80"
set "PYLUA_GC_MINOR_PCT=20"
set "PYLUA_GC_STEPMUL_PCT=100"
set "PYLUA_GC_OLD_LIMIT_KB=65536"
set "PYLUA_IMMIX_CHUNK=256"
pylua app.pyl
```

脚本：

```python
import gc

gc.set_young(512 * 1024)         # 请求 512 KiB（映射为 16 个 Immix Block 的增长上限）
gc.set_young_fill(80)            # 分配量到预算 80% 触发 minor
gc.set_threshold(10, 20)         # minor 占堆 10%，major 步进 20%
gc.set_old_limit(64 * 1024 * 1024)
gc.set_major_threshold(150, 8, 2 * 1024 * 1024)

s = gc.stats()
print(s['young_cap'], s['young_cap_effective'], s['resize_status'])
```

宿主 C++：

```cpp
pylua::Engine eng;
eng.set_gc_young(512 * 1024);
eng.set_gc_old_limit(64 * 1024 * 1024);
eng.set_gc_major_policy(150, 8, 2 * 1024 * 1024);
```

## 8. 与 Java 参数的对应关系

| Java | PyLua | 说明 |
|---|---|---|
| `-Xmn`（年轻代大小） | `gc.set_young` / `young_fill_pct` | Immix Block 上限（软限制，已分配 Block 不回收） |
| `-Xmx`（最大堆） | `PYLUA_GC_OLD_LIMIT_KB` / `gc.set_old_limit` | **软上限**：只触发 major，不 OOM |
| `-XX:NewRatio` | `minor_frac_pct` / `young_fill_pct` | 用最小触发比例代替固定分代比例 |
| `-XX:MaxTenuringThreshold` | `promote_after_minors`（编译期常量） | 当前不开放脚本配置 |
| `-XX:InitiatingHeapOccupancyPercent` | `old_limit` + `major_growth_pct` | 老年代占用触发增量 major |
| `-XX:GCTimeRatio`（≈ CMS 的 stepmul） | `stepmul_pct` | 每次安全点的推进预算倍率 |
| G1 自适应年轻代 | 无（已退役） | 占位 API 不生效 |

## 9. 已知边界

- 老年代上限是软上限，回收后仍超限不会抛 `MemoryError`。
- `old_bytes` 在两次 major 之间包含已死未清扫对象，触发会偏早；增量清扫完成后精确。
- `set_young` 只降低 Block 上限，不回收已分配 Block；内存回落发生在 VM 销毁/空间重建时。
- `PYLUA_GC_YOUNG_KB`、`--gc-*`、`PYLUA_GC_YOUNG_AUTO`、`PYLUA_NO_MOVE` 均已退役，设置后无效果。
- 本页参数只影响 GC 调度与年轻代预算，不改变对象模型、根协议或 ABI。

## 10. Immix 年轻代（默认）

年轻代固定使用 Immix（Block 32 KiB / Line 128 B）。所有可搬类型（含 LIST/DICT/INSTANCE/BYTEARRAY/ARRAY/MEMVIEW 等）都在 Immix 里；非移动类型、字符串族、大对象直接进老年代。minor 默认复制晋升；`MoveFreeze` / `exec_depth > 1`（native 重入）窗口内改为原址 mark-sweep。外置 payload 的死亡释放由 sweep 逐对象完成，终结器复活与 MemView 导出计数走 `before_sweep` + 转发指针解析。

| 配置项 | 环境变量 | 默认 | 夹紧 |
|---|---|---|---|
| BlockArena 区段大小 | `PYLUA_IMMIX_CHUNK`（KiB） | 4 MiB | 64 KiB–16 MiB，向下取整到 32 KiB 整数倍 |

- 区段只决定“每次向分配器申请多少”，不是年轻代总上限；Immix 按需增长，实际驻留 ≈ 已增长 Block 数 × 32 KiB（单个区段内部可能有余量）。
- 区段大小在 Immix 空间创建时固定，之后不再变化；小堆建议 64–256 KiB，大堆再放大以摊薄分配器调用。
- `PYLUA_IMMIX_CHUNK=0` 或未设置 = 4 MiB；非法/超范围值被夹紧而非报错。
- 该开关不改变对象布局与 ABI，只影响 Immix 扩块粒度。
- 调试开关：`PYLUA_GC_STRESS=1`（每个安全点完整回收，走 major）、`PYLUA_GC_STRESS_MINOR=1`（每个安全点仅做一次年轻代回收/搬迁，不触发 major；用于覆盖"挂起 Fiber/协程 × 年轻代搬迁"的组合，两者同时设置时前者优先）、`PYLUA_GC_VERIFY_BARRIERS=1`（每次 minor 收尾全老扫描校验写屏障：含年轻子对象的老对象必须置 `OBJ_REMEMBERED` 且在记忆集中，违例打印 `FATAL: GC barrier violation` 并 `abort`；仅调试用，开销为 O(老年代)）、`PYLUA_GC_MOVE_CHECK=1`（APICHECK 陈旧指针检查）、`PYLUA_NO_POOL=1`（关闭 payload 池与年轻代）、`PYLUA_ALLOC_FAIL_HARD/NTH`（分配故障注入，同样关闭年轻代）。

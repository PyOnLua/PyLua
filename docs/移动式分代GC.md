# 移动式分代 GC 设计（2026-12-06）

> **历史文档（已被取代）**：本文描述的是 semispace nursery 方案；当前实现是
> `mm::Heap`（Immix 年轻代 + OldSpace 非移动老年代）。配置与触发见 `docs/GC配置.md`，
> 处理逻辑与审核见 `docs/虚拟机GC处理逻辑说明与审核_2026-12-14.md`。
>
> 状态：阶段 1–3 与 ABI v8 句柄层已实施；分支 `newgc`，实施结果见 §14。
> 目标：年轻代改为 semispace 复制式收集（对象真正搬移），老年代保持非移动 mark-sweep。
> 前置条件：精确根 / 显式 safepoint（`4c58699` 起）；ABI v8 已把插件/宿主可见值改为句柄，native/插件执行期允许搬迁。
> 目标范围包含字符串/字节；当前实际启用 `T_BIGINT/T_INT64/T_DICT/T_TUPLE`（list/set 与字符串仍待审计，见 §14.5/§14.6）。

## 1. 背景与现状

当前堆是**显式非移动**的三色标记-清扫分代 GC（`src/core/gc.cpp`）：

- `Value` 直接编码 48 位对象地址（`src/pyl.h:36-66`），没有句柄间接层。
- 所有对象由 `gc_alloc` 从 size-class slab 池或 `alloc_fn` 分配，永不搬移（`src/pyl.h:532-535`、`src/core/gc.cpp:1038`）。
- `gc_minor` 是对幼年对象的 STW 标记-清扫；`gc_full` / 增量 major 是对老年代的标记-清扫。
- 大量裸指针字段（`Proto*`、`Type*`、`Upvalue*`、`CallInfo*`、内联缓存 key 等）和地址键缓存依赖“地址恒稳”。

设计文档 `docs/虚拟机架构优化分析_2026-12-05.md` 把移动式分代 GC 列为 P3，前置的根管理重构已完成，但明确指出：native 代码跨分配点持有裸 `GCObject*`、没有 handle/stack map 时搬对象会 UAF。

本轮要解决的是**短命对象回收成本与年轻代碎片**，不是全堆压缩；老年代仍非移动，因此 `Proto/Type/Coroutine` 等长期裸指针的稳定性保持。

## 2. 范围（本轮定案）

### 2.1 可搬类型（nursery）

`T_LIST、T_TUPLE、T_DICT、T_SET、T_INSTANCE、T_FUNCTION、T_BOUND、T_WRAPPER、T_ITER、T_NATITER、T_SUPER、T_DICTVIEW、T_MAPPINGPROXY、T_BIGINT、T_INT64、T_RANGE、T_SLICE、T_BYTEARRAY、T_ARRAY、T_MEMVIEW、T_STR、T_BYTES、T_U32STR`。

这些类型的 payload 只包含 `Value`、GC 对象指针、外部数据缓冲区指针，或 `Str/Bytes/U32Str` 的内联标量/字节数据；搬迁时通过可写槽协议与少量 self-relative fixup 即可完整更新。字符串/字节的内联 `data` 意味着所有借用指针在搬迁后失效，因此额外受 §8.6 的驻留表重定位、借用指针纪律与 MemView 偏移刷新约束；大对象按 §3.1 阈值直接进老年代。

> **实施状态（2026-12-06，阶段 3）**：搬迁引擎已通用落地。搬迁只在
> `exec_depth<=1` 且无 native 帧的 `OP_SAFEPOINT` 发生；用户回调/native/插件期自动降级为
> “nursery 原址标记 + 非移动幼年清扫”。当前白名单为 `T_BIGINT / T_INT64`（端到端复制/
> 晋升已验证）。容器/实例/字符串虽已具备 IC/attr epoch、可写槽等设施，但审计发现仍有
> 未覆盖的裸指针窗口（`dict_set` 跨用户 hash/eq、threads 跨 VM 状态、stdlib/Type 长期缓存等），
> 在逐点修复前不启用以避免 UAF。详见 §14.5/§14.6。

### 2.2 非移动年轻代（仍按 minor 回收，只是不搬）

> 注：`T_STR/T_BYTES/T_U32STR` 与容器/实例等目标可搬类型当前因审计未启用，实际仍走本节的非移动幼年路径（见 §14.2）。

`T_UPVAL、T_TYPE、T_PROTO、T_MODULE、T_COROUTINE、T_NATIVE、T_PLUGIN、T_FILE、T_REGEX、T_REMATCH、T_DECIMAL、T_DECCTX、T_CSV*、T_CHANNEL、T_THREAD、T_WEAKREF、T_FRAME、T_MONITOR、T_LRU`。

原因：

- 原生句柄类持有 `FILE*`、正则编译产物、`mpd_t*`、协程栈等外部资源，或本身就是 VM/监控基础设施，地址被裸指针/外部注册表长期引用；
- 这些对象留在现有 mark-sweep 年轻代即可保留当前语义，后续轮再评估放开。

### 2.3 降级

- `PYLUA_NO_MOVE=1`：整个 VM 退回现有非移动路径（用于对照/排障）。
- `PYLUA_NO_MOVE_STR=1`：只把字符串/字节留在非移动年轻代（便于二分定位与回滚），其余可搬类型仍启用。
- 未升级到 ABI v8 的 v7 插件：加载时探测到只读 `mark` 钩子且无 `mark_slots`，先执行一次全量晋升（此时插件尚未存值），然后置 `vm.gc.no_move=1`，该 VM 生命周期退回非移动 GC。

## 3. 堆分区

`GC`（`src/pyl.h:565`）调整：

- `objects`：**只放老年代对象**（AGE_OLD / AGE_TOUCHED），晋升对象链入此处。
- `young`：非移动幼年对象链（原 `objects` 的幼年段），minor 后仍由 `sweep_young` 标记、衰老、晋升。
- nursery：两个 semispace：
  - `uint8_t* nrs[2]`、`size_t nrs_cap`、`uint8_t nrs_active`、`uint8_t* nrs_cur`；
  - 对象 16B 对齐 bump 分配；`GCObject.next` 在 nursery 内不用于链，只在复制时存转发地址；
  - from-space 对象可按 bump 顺序线性遍历（读 `size` 前进），不需要额外对象链；
- `ncopy`：复制/晋升后的扫描工作队列；避免递归扫描深层对象图。
- `nrs_moved` / `nrs_promoted` / `nrs_bytes`：统计与阈值。
- `no_move`：降级位。
- `ic_epoch`：IC 失效代际（uint8，0 保留）。
- 身份表：可搬对象的稳定 `id()` / identity hash。

`gc_in_nursery(o)` 是 active 空间地址区间判断；复制期间额外区分 from/to 空间，槽里指向 to-space 的对象直接跳过（本周期已处理）。

### 3.1 semispace 大小配置

> **实施状态（2026-12-07）**：已落地。环境变量、CLI、脚本 `gc.set_nursery`、宿主 `pyl_gc_set_nursery` 全部可用；运行时切换按“软设置”执行（见下）。完整配置面见 [GC配置](GC配置.md)。

默认每侧 **256 KiB**（两片共 512 KiB），范围 **64 KiB–64 MiB**，按 64 KiB 对齐；`0` 表示请求关闭 nursery（分配退回非移动年轻代，等价于只保留现有 mark-sweep 路径）。

配置来源与优先级（高 → 低）：

1. 脚本 `gc.set_nursery(bytes)` / `gc.get_nursery()`；
2. 宿主 `pyl_gc_set_nursery(VM*, size_t)` / `Engine::set_gc_nursery(size_t)`；
3. CLI `--gc-nursery=KB`；
4. 环境变量 `PYLUA_GC_NURSERY_KB`；
5. 编译期默认 `PYLUA_DEFAULT_NURSERY_KB`。

语义：

- `gc.set_nursery` **立即预分配**一对新 semispace（失败抛 `MemoryError` 并保持旧尺寸），记录为 pending；真正切换在下一个 minor 的安全点执行。
- 扩容与收缩都走 pending 切换；只有 `pending_cap >= nrs_used[active]`（当前已分配对象上界）时才复制到新空间。缩容装不下时**保持旧尺寸**并标记 `deferred`，下一次 minor 在更小的 used 上再试；**不做强制 promote_all**。
- 关闭请求（`0`）仅在 nursery 为空时落地；否则 deferred，等 `gc.collect()` 把存活者全部晋升后关闭。
- 切换前旧 semispace 仍可分配；切换后旧块归还 `alloc_fn`。
- `gc.stats()` 增加 `nursery_size`（每侧字节）、`nursery_used`、`nursery_pending_size`、`nursery_peak`。
- 大对象阈值随尺寸联动：`large_threshold = clamp(nursery_size / 16, 4 KiB, 16 KiB)`，每次切换后重算。
- 环境变量/CLI 在 `vm_create` 读取并夹紧；非法值回退默认并打印一次警告。
- `gc.disable()` / `gc.freeze` 期间 pending 不切换；`gc.collect()` 会先应用 pending 再回收。

### 3.2 动态调整模式

> **实施状态（2026-12-07）**：已落地，默认关闭。自动请求同样走“软设置”判定：缩容装不下时保持旧尺寸并 `deferred`，不强制 promote_all。

支持两种模式：

- **固定尺寸（默认）**：`PYLUA_GC_NURSERY_AUTO=0`；可用 `gc.set_nursery` 手动改，仍在下一个 minor 生效。
- **自动调整**：`PYLUA_GC_NURSERY_AUTO=1` 或 `gc.set_nursery_auto(True)`；控制器在每次 minor 收尾、`phase == PAUSE` 时评估，结果作为 pending 在下一个 minor 切换。

自动策略（带滞回，避免抖动）：

- `survivor_bytes` = 本轮复制到 to-space 的字节（不含直接晋升），即下一轮必须容纳的年轻存活量。
- `survivor_bytes > nrs_cap / 2` 且未到上限 → 目标翻倍（2×，夹到 64 MiB）。
- `survivor_bytes < nrs_cap / 8` 连续 `N = 8` 个 minor 且未到下限 → 目标减半（夹到 64 KiB）。
- 两次调整之间至少间隔 `M = 4` 个 minor；`freeze` / `user_pause` / `phase != PAUSE` 时不调整。
- 预分配失败保持原尺寸，下一轮再试；OOM 期间只允许收缩，不允许扩张。
- `gc.set_nursery(...)` 显式设置会临时覆盖自动控制器一次；`gc.set_nursery_auto(False)` 恢复固定模式。
- 统计：`nursery_target`、`nursery_auto`、`resize_count`、`last_resize_reason`（grow / shrink / manual / oom）。
- 自动模式仍遵守“下个 minor 安全点切换”：绝不在复制/标记过程中改尺寸。

## 4. 可写槽协议（最关键的底层改造）

把 `gc_mark_value(VM&, Value)` 改为：

```cpp
void gc_mark_value(VM& vm, Value* slot);
void gc_mark_obj(VM& vm, GCObject** slot);   // 裸对象指针字段
```

所有 `g_gc_trav[]` 遍历钩子改为传字段地址；代表性位置：

- `List.items[i]`、`Dict.entries[i].k/v`、`Tuple.items[i]`、`Slice.start/stop/step`；
- `Instance.attrs/type/host_type/payload`；
- `Function.defaults/kw_defaults/attrs/slots/upvals`；
- `Set.items`、`Module.globals`、`Type.dict/subclasses_wrefs/attr_cache[].value`；
- `Proto.k[]/ics[].val`、`Coroutine.stack[]/roots[]/gen_func`；
- `FrameObj.func/code/globals/trace`、`PluginObj.attrs/type`；
- `DecCtx.flags/traps/saved`、`Upvalue.closed`、`Regex.pattern`、`ReMatch.subject`、`LruSlot.key/val`。

根枚举 `gc_mark_roots` 同样传槽：

- `main_co.stack[]`、`roots[]`、`compile_roots[]`、`weak_pending[]`、`finals[]`；
- `vm.builtins/modules/method_tables/prim_types/exc_types/plugin_types/mon/open_upvals/weak_head/err/last_exc/mem_err` 等。

### 4.1 minor 下的槽语义

1. 指向 from-space 且未转发 → 复制/晋升，写回新地址；
2. 已转发 → 写回转发地址；
3. 指向 to-space → 跳过；
4. 指向非移动幼年对象 → 置灰（现有标记路径）；
5. 指向老年代 → 跳过。

### 4.2 major 下

恢复现有三色标记。major 前 nursery 应已清空/晋升；若 OOM 残留，按普通对象标记，`sweep_full` 不回收 nursery（见 §7）。

## 5. 复制 / 转发 / 晋升

### 5.1 转发

- `GCObject.marked` 新增 `GC_FORWARDED = 1 << 11`；
- 转发地址写入 `next`；
- from-space 对象线性遍历，读 `size` 前进，不需要对象链。

### 5.2 复制

- `memcpy(size)` 到 to-space 或老年代；
- 保留 `GC_ASCII / GC_INTERNED / GC_HASH_OK` 等位，重置颜色与龄位：
  - to-space → `AGE_SURVIVAL`；
  - 老年代 → `AGE_OLD`（若仍持年轻引用则 `AGE_TOUCHED` + remembered 登记）。
- `Str/Bytes/U32Str` 无自相对指针，`memcpy` 后仅需 strtab 重定位（§8.6）；超过大对象阈值的直接走老年代。

### 5.3 self-relative 修正

新增 `GcFixupFn` 注册表，复制后修正：

- `List`：`items == &inline_items` 时按对象内偏移重算；
- `Function`：`upvals` 指向对象尾部数组时按偏移重算；
- `MemView`：`data` 是基缓冲区的裸快照，复制时按“相对 owner 数据区基址的偏移”重算；owner 为可搬 `Bytes` 时先解析 owner 的转发地址再取新基址，嵌套 MemView 递归取根缓冲。

`Tuple/BigInt/Str/Bytes/U32Str/NatIter` 的尾部数组按固定偏移访问，无需登记。

### 5.4 晋升

- `AGE_SURVIVAL` 的幸存者第二次 minor 尝试晋升到老年代；
- 晋升分配失败**不抛错**：退回 to-space 继续当年轻对象，下次重试；
- 保证了 GC 过程中 OOM 不破坏可达性。

### 5.5 扫描

- 复制/晋升后对象进 `ncopy`；
- 工作队列逐个调用 `traverse_obj` 扫描子槽；
- 避免递归爆栈，并保证子对象按自身龄位决定复制到 to-space 还是晋升。

## 6. minor 流程

`gc_minor`：

1. `no_move`：走现有非移动实现（遍历 `young` 链）。
2. 增量 major 进行中 → 升级 `gc_full`（保持现语义）。
3. `in_minor = 1`；根扫描（可写槽，按 §4.1 语义）。
4. 重扫协程（栈/roots 槽）；旧插件强制重扫（ABI 可写槽）。
5. remembered t2/t1 双缓冲：遍历老/TOUCHED 容器，更新槽并复制 from-space 子对象；保持现有 TOUCHED→OLD 老化规则。
6. `propagate_all(vm, true)` 扫非移动幼年对象；其槽同样可复制 nursery 子对象。
7. 弱引用：
   - 新增 `gc_weak_relocate`，遍历 `vm.weak_head`，把指向已转发对象的 referent 更新到新地址；
   - 随后 `gc_clear_weakrefs` 按“未转发 = 死”清理。
8. `gc_prepare_finalizers(minor)`：
   - 对未转发且带 `__del__` 的 nursery 实例，先晋升/复制并加入 `finals`（复活），再 propagate；
   - 语义与现有 B1 预扫一致。
9. `sweep_young`：只扫 `young` 链，非移动幼年对象照旧标记/衰老/晋升。
10. 线性遍历 from-space：
    - 未转发对象 `gc_free_payload`；
    - 已转发对象跳过（payload 所有权已转给副本）；
    - 交换 semispace、重置 bump、清空 `ncopy`。
11. 重置 `young_bytes / nursery_bytes`，`minor_count++`，drain finalizers / weak callbacks；
    APICHECK 下校验“无老对象仍指向已重置的 from 区间”。

## 7. major 集成

### 7.1 `gc_full`

1. drain finalizers / weak callbacks；
2. 若增量周期在跑，先收口；
3. `gc_nursery_collect(promote_all=1)`：所有可达 nursery 对象晋升，死对象回收；
4. 现有 `major_start → propagate → major_atomic → sweep_full`；
5. `gc.collect()` 在 `gc.disable()` 下也走这条路径，不受 `user_pause` 影响。

### 7.2 增量 `major_atomic`

1. 先 `propagate_all(false)` 清空灰栈（防止灰栈残留 from-space 指针）；
2. `gc_nursery_collect(promote_all=1)`；
3. 重扫根、重扫协程、propagate；
4. 翻白 / 清弱引用 / 终结器 / `sweep_young` / `sweep_full`。

晋升对象必须显式入灰：它可能只被已黑的 old 容器引用，根重扫不会触达。`gc_nursery_collect` 记录 promoted 列表，major 模式下逐个 `mark_obj_gray`。

### 7.3 OOM 残留

- 晋升失败导致部分对象留在 to-space：不重置该空间；
- major 后重置其颜色/龄位；
- `major_finish` 若 nursery 非空，重建 remembered（扫描老对象里的年轻引用，仅 OOM 罕见路径）。

## 8. 地址敏感设施

### 8.1 内联缓存（IC）

- `vm.ic_epoch`（uint8，0 保留）；
- `ICSlot.valid` 改为存当前 epoch（0 = 无效），所有 IC 快路径比较 `valid == vm.ic_epoch`；
- 发生搬迁的 minor/晋升后递增；
- `gc_trav_proto` 只标记 `val` 当 epoch 匹配；陈旧缓存不再当根，避免悬垂标记；
- 覆盖 `vm.cpp` 的 GETGLOBAL / GETFIELD / SETFIELD / SELF / CALL 全部槽。

### 8.2 属性缓存

- 搬迁时 `vm.type_dict_epoch++`；
- `gc_trav_type` 跳过 epoch 不匹配的缓存项（陈旧值不再标记）；
- 读写路径已有的 epoch 校验自然失效，避免逐 Type 清理。

### 8.3 稳定身份

- `Instance` 尾部新增 `uint64_t ident_hash`（0 = 未分配）；
- `pyl_hash` 的默认实例哈希、`id()` 使用单调身份号；
- 其他可搬类型用 per-VM 开放寻址身份表（`key → id`）：
  - minor 时把 key 从 from 更新为转发地址；
  - free 时删除，避免地址复用导致身份串号；
- 保证对象存活期内 `id()` 恒定、dict/set 键语义不变。

### 8.4 长期存活容器预晋升

以下容器用新的 `gc_alloc_old` / `pyl_new_dict_old` 直接落老年代（非移动）：

- `vm.builtins`、`vm.modules`、模块 globals；
- 类命名空间 / `Type.dict`；
- `vm.method_tables[]`；
- `Engine::env_ / roots_`。

目的：让 `ClassBinder`、`Engine`、`FrameObj` 里的裸 `Dict*` 恒稳。需审计并补齐这些老容器所有写入路径的 `gc_barrier`（复用 `dict_set` 已有屏障）。

### 8.5 监控缓存

`vm.mon` 是根，但 minor 会跳过 OLD；每轮显式 `traverse_obj(vm.mon, false)` 更新 `FrameObj.func/globals/code` 等槽（FrameObj 自身保持非移动）。

### 8.6 字符串 / 字节搬迁专项

字符串/字节进入 nursery 后，所有“地址恒稳”假设都必须显式处理。

**驻留表 `vm.strtab`**

- `Str**` 键按指针身份；搬迁时对每个 `GC_INTERNED` 串执行 `strtab_remove(old) + strtab_insert(new)`（同 hash、同内容），STW 内不产生重复。
- 死亡驻留串在 from-space 重置前按旧指针摘除；已转发串只更新键，不再二次摘除。
- APICHECK 不变式：每个 `GC_INTERNED` 串恰在表中一次；表内无指向已重置 from-space 的键；无同名重复项。
- `small_int_strs[]`、`reserved[]`、`del_str`、`diag_cache_path` 改为可写根槽，GC 后就地更新。

**裸 `Str*` / `Bytes*` 字段写回**

- 以下字段由按值标记改为 `gc_mark_obj` 可写槽：`Proto.name/source/module_name/doc/qualname/annot`、`Proto.upvals[].name`、`param_names`、`kwonly_names`、`varnames`；`Type.name/qualname`、`attr_cache[].name`；`Module.name`；`Native.name`；`File.enc/errs/name/mode_s`；`CsvDialect.lineterminator`。
- 这些宿主对象本身不搬，但持有可搬字符串时必须在 minor 被扫到（年轻或在 remembered）；晚赋值路径补 `gc_barrier`。
- `Str/Bytes/U32Str` 自身无自相对指针，复制后无需 fixup；保留 `hash/len/GC_ASCII/GC_INTERNED/GC_HASH_OK`。

**地址键缓存**

- IC `key2`（`Str*` 名称）：字符串搬迁后所有槽失效；`valid` 存 epoch，命中前校验；`gc_trav_proto` 对过期槽不再标记 `val`。
- `Type.attr_cache[].name` 按 `Str*` 指针身份：搬迁时 `vm.type_dict_epoch++`，遍历跳过过期项，读写路径自然失效；不得解引用过期 `name`。
- 驻留串的“指针相等即相等”仍成立，但前提是 strtab 与所有裸字段已同步完成；STW 保证窗口内无线程观察。

**借用数据指针**

- `pyl_str_data` / `bytes_data` / `v_bl_data` / `pyl_buffer_view` 返回内部地址；契约收紧为“只在当前无 safepoint 的调用窗口内有效”，跨重入/分配必须重新获取或复制。
- 全量审计仓内 C/C++ 与 `src/ext` 的 `const char*` 生命周期；插件/宿主不得缓存 `char*`（ABI v8 `mark_slots` 只能搬 `pyl_value`，搬不了裸指针）。
- `MemView.data` 改为按“owner 数据区偏移”重算；owner 为 `Bytes` 时随其搬迁更新，owner 为 `ByteArray/Array` 时数据缓冲本就外置，偏移不变。
- 若审计发现难以消除的跨点持有，可把 `Bytes` 数据外置成独立缓冲（头部可搬、数据地址稳定），或对暴露对象做“晋升/不搬”的保守处理。

**身份与哈希**

- `Str/Bytes` 用内容哈希，搬迁不影响；`id()` 走稳定身份表；驻留串的指针身份以 strtab 为准。

## 9. ABI v8 与插件 / 宿主

### 9.1 新钩子

`src/host/pylua_ext.h` 的 `pyl_obj_hooks` 追加：

```c
void (*mark_slots)(pyl_vm* vm, void* self,
                   void (*cb)(void* ud, pyl_value* slot), void* ud);
```

- `PYL_ABI_VERSION` 升到 8；
- v7 旧表按 `hooks` 结构大小探测。

### 9.2 仓内迁移

- `src/ext/psycopg/psycopg_conn.c`：notice/notify handler 字段改为可写槽；
- `src/ext/ctypes/ctypes_core.c`：`CtClo.callable / wrapper / box` 暴露为槽，补 `mark_slots`；
- `src/ext/expat/expat_core.c`：`ParseCtx.handlers` 暴露为槽；
- `src/core/aio.cpp`：`pyl_aio_mark_posts` 回调改为接收 `Value*` 并原地改写；`ReadyWatch.owner_obj` 因插件对象非移动无需变。

### 9.3 v7 降级

- 加载时探测不到 v8 入口 → 先执行一次 `promote_all`（插件尚未存值），然后置 `vm.gc.no_move = 1`；
- 该 VM 生命周期退回非移动 GC，保证旧插件二进制安全。

### 9.4 宿主

- `Engine` / `ClassBinder` 的裸 `Dict*` 由 §8.4 预晋升解决；
- `Rooted` / `PinGuard` 本就是 Value 槽，无需句柄间接层；
- `Conv<const char*>` 的借用指针只在当前无 safepoint 的调用窗口有效；字符串/字节搬迁后，跨重入缓存 `char*` 会悬垂，宿主代码需重新获取。

## 10. 文件改动（代表）

- `src/pyl.h`：`GC_FORWARDED`、`GC` 分区字段、`Instance.ident_hash`、新 API 声明；修正“非移动”绝对表述。
- `src/core/gc.cpp`：分配分流、nursery 复制/晋升、槽协议、全部 traverse 改写、minor/major 集成、弱引用/终结器、统计、OOM 降级、`no_move` 旧路径。
- `src/core/gc_forensic.cpp`：guard/validate/统计遍历 `objects + young + nursery`。
- `src/core/object.cpp`：实例 identity hash、老容器创建、List inline fixup、MemView 偏移刷新、`pyl_buffer_view` 借用窗口。
- `src/core/string.cpp`：`strtab_relocate/insert/remove`、驻留串搬迁与死亡摘除、`Str/Bytes` 分配分流（大对象阈值）。
- `src/vm/vm.cpp`：IC 快路径 epoch、Function 尾部 upvals 布局、栈/根槽扫描、major 调用点。
- `src/runtime/runtime.cpp`：VM 初始化/销毁 semispace、`id()` 稳定身份、预晋升内置 dict。
- `src/runtime/stdlib.cpp`：`gc.stats()` 增加 `nursery_bytes/young_bytes/moved/promoted` 与 `nursery_size/nursery_used/nursery_pending_size/nursery_peak/nursery_target/nursery_auto/resize_count/last_resize_reason`；新增 `gc.set_nursery(bytes)` / `gc.get_nursery()` / `gc.set_nursery_auto(bool)`；`gc.set_threshold` 语义不变。
- `src/runtime/loadlib.cpp`、`src/host/pylua_ext.h/.hpp`、`pylua_api.h`：ABI v8、mark_slots、no_move 探测、宿主根槽、`pyl_gc_set_nursery` / `Engine::set_gc_nursery`。
- `cli/pylua_main.cpp`：`--gc-nursery=KB` 解析、夹紧与优先级处理。
- `src/core/aio.cpp`：可写队列槽。
- `src/ext/{psycopg,ctypes,expat}`：mark_slots 迁移。
- `docs/内存管理.md`、`docs/精确根与safepoint.md`、新增 `docs/ABI-v8-可写mark槽_2026-12-06.md`。

## 11. 实施顺序（每阶段单独提交、跑门禁）

1. **可写槽 + 双链拆分**：改遍历/根枚举签名，`objects` 只放老年代、`young` 放非移动幼年；movable 表为空，行为与现在等价。跑全量门禁后提交。
2. **ABI v8 + 插件/宿主/aio 迁移 + no_move 探测**：此时尚无对象搬迁，插件迁移可独立验证。提交。
3. **semispace 容器搬迁**：启用容器 movable 表、复制/转发/晋升、minor 集成、nursery 统计、semispace 尺寸配置（env/CLI/API/pending 切换）；实例/函数仍非移动。提交。
4. **实例/函数/绑定/迭代器搬迁**：稳定身份、IC/attr epoch、终结器/弱引用、监控强制遍历、预晋升长期 dict。提交。
5. **字符串/字节搬迁**：strtab 重定位、裸 `Str*`/`Bytes*` 字段写回、MemView 偏移、借用指针审计与 `PYLUA_NO_MOVE_STR` 回滚开关。提交。
6. **major 集成 + OOM 降级 + stress 模式 + stats/文档**：`PYLUA_GC_MOVE=1`（每个 safepoint 强制 minor）、`PYLUA_NO_MOVE=1` 对照、OOM 注入测试、自动调整控制器与滞回/冷却参数。提交。
7. 基准与收尾：对比 minor 延迟/吞吐（分配抖动、容器/实例/字符串密集脚本），更新架构评审 P3 状态。

## 12. 验证

- 构建门禁：`build.sh`（含 `safepoint_check.py`）、release 与 `PYLUA_APICHECK` 两档；
  `tools/check_ptr_hygiene.py`、`tools/trav_check.py`、ext gate、vmcycle、MIMALLOC 档。
- 回归：`build/tests`、`build/pylua --test-suite tests/suite`；
  以当前 HEAD 全绿基线（suite 452/0、tests 34020/0）为门槛。
- semispace 配置用例：默认值、环境变量/CLI/脚本 API/宿主 API 的优先级、64 KiB 下限与 64 MiB 上限夹紧、`0` 关闭、扩容/收缩的 pending 切换、收缩时 `promote_all`、预分配失败保持旧尺寸、`gc.stats()` 新字段、大对象阈值随尺寸重算。
- 自动调整用例：高存活率扩容、低存活率连续 N 轮缩容、冷却期不连续调整、`gc.set_nursery` 覆盖一次、`set_nursery_auto(False)` 恢复固定、OOM 期间只缩不扩、`freeze/user_pause` 不调整、`resize_count/last_resize_reason` 正确。
- 字符串/字节用例：驻留串回收与重定位（313）、ASCII 快路径（654）、memoryview（442–445）、字符串/字节 dict 键与哈希（639）、小整数串/RID 串指针身份、跨 `gc.collect` 的 `str_data/bytes_data`、`PYLUA_NO_MOVE_STR=1` 对照。
- 新 C++ 用例（`tests/test_all.cpp`）：
  - nursery 地址改变且根/容器槽更新；
  - 父子链转发；
  - 两次 minor 晋升；
  - major 中途搬迁；
  - IC/attr cache epoch；
  - `id()`/实例哈希跨 minor 稳定；
  - nursery 终结器复活；
  - OOM 晋升失败不死锁；
  - v7 no_move 降级；
  - 插件 mark_slots 跨搬迁；
  - 驻留串搬迁后 strtab 无重复/无悬垂、`small_int_strs/reserved` 指针身份正确；
  - `Str/Bytes` 地址改变后 `str_data/bytes_data` 的借用窗口、MemView 偏移刷新、dict 键查找正确。
- 新 suite：`656_nursery_move.pyl`、`657_gc_identity.pyl`、`658_gc_ext_slots.pyl`、`659_gc_nursery_caches.pyl`、`660_str_move.pyl`、`661_bytes_move.pyl`（均配 `.out`；遵循 suite stderr 同缓冲约定）。
- 压测：
  - `PYLUA_GC_STRESS=1`
  - `PYLUA_GC_MOVE=1`
  - `PYLUA_GC_GUARD=1`
  - `PYLUA_GC_POISON=1`
  - `PYLUA_NO_MOVE=1`
  - `PYLUA_NO_MOVE_STR=1`（仅字符串/字节不搬，用于二分回滚）
  各跑 suite + tests；重点覆盖 290/291/313/456/564/582/583/641/649/653/655 等既有 GC 用例。

## 13. 风险与已知限制

- 字符串/字节搬迁后，最大风险是裸 `char*` 跨 safepoint 使用：`str_data/bytes_data/pyl_buffer_view` 的借用窗口必须严格执行；插件/宿主缓存 `char*` 不受 ABI 保护。
- **容器/实例搬移的前置审计**：`dict_set/dict_find/dict_del`、`list` 的 `contains/index/remove/sort`、`set` 运算、属性描述符等会在持有裸 `Dict*/List*/Instance*` 的 VM 帧里回调用户代码；`threads` 在 C 侧保存跨 VM 结果/异常句柄；stdlib/Type 还有长期裸缓存。实测这些窗口会令容器搬迁后悬垂，故当前只启用 BigInt/int64；逐点改为 `GcPause`/“从根槽重新取址”后才可放开。
- 驻留表重定位错误会造成同名串重复、指针身份失效或 dict 键错乱；需 APICHECK 不变式与 313 类用例兜底。
- 字符串/字节复制量大，需依赖大对象阈值、驻留串年龄策略与自动 semispace 调整；否则 minor 复制量可能抵消收益。
- 第三方 v7 插件会使该 VM 自动退回非移动 GC（正确性优先）。
- 搬迁会改变可搬对象的实际地址；`id()` 用稳定身份号保持生命周期内恒定（对象死亡后身份可复用计数器新值）。
- minor 后 IC 失效、attr cache 整代失效，属性/方法密集代码会有一次重填成本；基准中量化，必要时后续改为“只失效指向 nursery 的槽”。
- 晋升分配失败走“留在 to-space 继续年轻”的降级路径，不抛 MemoryError；`gc.collect()` 仍尽力收集死对象。
- 现有注释/文档中“对象永不搬移”的绝对表述必须同步改写，避免后续代码重新依赖地址稳定性。
- semispace 尺寸切换是“下个 minor 生效”的 pending 操作；`gc.disable()`/`gc.freeze` 期间不会应用。缩容会把存活者全部晋升，可能瞬时推高老年代与后续 major 频率。
- 预分配一对新 semispace 会带来短暂的双份内存占用（切换完成后旧块才归还）；上限 64 MiB/侧 应在宿主侧按需收紧。
- 自动调整默认关闭；开启后若滞回/冷却参数不当，可能在高存活与低存活交替的负载上抖动，需用基准校准 N/M 阈值。

## 14. 实施结果（2026-12-06）

### 14.1 提交

分支 `newgc`（基于 `newvm` 工作树）：

- `955e518` docs(gc): add moving generational GC design
- `752c61f` feat(gc): writable traversal slots and ABI mark_slots groundwork
- `87479a5` feat(gc): semispace nursery engine with safe movable subset
- `2c617d9` feat(gc): depth-gated nursery relocation and major-cycle safety
- `a39404d` feat(abi): v8 handle table for relocatable plugin values
- `04bc3dd` feat(gc): permit relocation during native execution; root dict/run env across moves
- `8b9d80d` test(abi): cover handle relocation across GC; re-fetch dict pop self

### 14.2 当前启用范围

**已启用搬迁**：`T_BIGINT`、`T_INT64`、`T_DICT`、`T_TUPLE`（2026-12-06 epoch 修复后）、`T_LIST`、`T_SET`、`T_INSTANCE`（2026-12-07，见下方两处根因修复）、`T_RANGE`、`T_SLICE`、`T_ITER`、`T_NATITER`、`T_SUPER`、`T_DICTVIEW`、`T_MAPPINGPROXY`、`T_BYTEARRAY`、`T_ARRAY`、`T_MEMVIEW`、`T_FUNCTION`、`T_BOUND`、`T_WRAPPER`（2026-12-07）。

**未启用（有意留在非移动年轻代/老年代）**：`T_STR/T_BYTES/T_U32STR`，以及全部原生句柄类。

字符串/字节族**不再搬迁**是有意决定，不是待办：
1. 三者都是**内联载荷**（`char data[]` 紧贴对象头），对象一搬，所有 `Str*->data` 借用即悬垂；仓内该类借用点 751 处，其中大量在 native 函数体内跨 GC 点（格式化、错误消息、repr、正则/JSON、path 处理），逐点审计的收益远小于风险。
2. `vm.strtab` 是以**地址为键**的驻留哈希集（`Str**` 槽），不带搬迁修正；`pyl_str_c` 的等值判断直接读 `s->data`。要让字符串可搬，必须在每次复制时同步改写 strtab 槽（把 GC 与intern 表耦合），否则驻留串一搬就会在哈希探测里读已释放内存。
3. 不可变载荷对象不需要写屏障、不参与环，复制它们只是把字节抄一遍；年轻代对它们的 mark-sweep（非移动幼年）已足够，且天然保持地址稳定——`Proto::name/source`、`Type::name/qualname`、dict 键、格式化串都直接受益。
若将来确要放开，顺序必须是：①`gc_copy_nursery` 内按 `GC_INTERNED` 同步改写 strtab 槽；②`MemView` 对 `bytes` 视图改存 offset（现在存的是 Bytes 内联区的绝对地址）；③751 处 `->data` 借用按"是否跨 GC 点"逐点审计（MOVE_CHECK 对裸 `char*` 无能为力）。

引擎对类型是通用的（可搬白名单 + 可写槽 + 转发/晋升）；当前限制来自**裸指针持有窗口审计**，不是引擎能力。

**函数族搬迁（2026-12-07，T_FUNCTION/T_BOUND/T_WRAPPER）**：
- **`Function::upvals` 是自相对指针**（内联在对象尾部：`(Upvalue**)((char*)fn + sizeof(Function))`）——`gc_copy_nursery` 的 `memcpy` 会把旧地址抄给副本，必须像 `List::inline_items` 一样按新址重算；否则 `GETUPVAL` 读到 from-space 的 upvals 表（解释器段直接 AV）。
- **`bind_args` 的位置/仅关键字默认值循环**：默认值可以是 thunk，`pyl_call(thunk)` 会跑用户代码并搬走函数对象，`fn->defaults`/`fn->kw_defaults` 之后必须从**被调槽**（`co->stack[func_idx]`）重取。
- **`pyl_getattr` 的元类 `__getattr__` 兜底**：原 `keep_nonmoving(Function*)` 只保活不更新裸指针（旧前提"Function 结构非移动"已失效）——改根槽 + `scope.get()`。
- **native 侧把回调存进 C++ 结构**：`re.sub` 的 `repl`、`json` 的 `JCtx::deflt` 是 Value **副本**，回调调用后陈旧；分别用 `地址锚根`（地址挂链，GC 就地写回）修正。
- `jmp_buf` 型 MoveFreeze 窗口里长驻的 `Value` 副本一律用 `地址锚根`；`PinGuard` 只负责"值在槽里活着"。

**MOVE_CHECK 诊断设施（APICHECK，`PYLUA_GC_MOVE_CHECK=1` 开启）**：`gc_apicheck_value` 在 API/mark/barrier/GETFIELD 入口校验 `Value` 不是死半区地址；命中时打印当前脚本帧（fn/src/line/pc#）与 `pyl_call` 调用点（`gc_apicheck_note_caller`）。`type_find_attr` 的缓存/字典两条返回路径也挂了校验（`type_find_attr.cache`/`.dict`）。

**冻结全量回收的记忆集收尾（2026-12-07）**：`gc_full` 的"整程后全堆 AGE_OLD、无 OLD→幼年边"前提只在 nursery 成功收口时成立。`MoveFreeze`/`no_move` 窗口里脚本调 `gc.collect()` 时 nursery 原址保留，其对象仍是幼年且只能从老年代 holder 到达；`major_finish` 现在检测 `nrs_used[active] > 0` 并整段重新登记（`gc_register_all_old`），否则边丢失后下一轮复制式 minor 会收走子对象。

**可搬值在此批引入的三类窗口（2026-12-07，T_BYTEARRAY/T_ARRAY/T_MEMVIEW）**：
- **`ByteArray*`/`Array*` 裸指针跨迭代回调**：`bytes_ctor`/`bytearray_assign_slice` 的 `pin.rebind(v_ptrv(b))` 回填的仍是陈旧地址（rebind 只写槽，不更新 C 裸指针）；`m_ba_extend`/`m_ba_append` 直接用陈旧 `b` 写元素。改为 `PinGuard` + 每轮 `pb.get()`。
- **`Value self = MSELF` 跨 `__bool__` 陈旧**：`m_bl_splitlines` 先 `pyl_truthy`（`__bool__` 里可能 extend 搬走接收者）再 `v_bl_data(self)`，缓冲指针重取了、`self` 本身没重取。改 `地址锚根`；`m_bl_split` 把 `data/len` 取到参数求值之后。
- **array 方法族的 `Array*` 跨 `pyl_eq`/迭代**：`count/index/remove/extend/fromlist/insert/pop/frombytes` 与 `arr_assign_slice_impl`/`arr_del_slice_impl` 全部改 `PinGuard`/`Value` 入口 + `A()` 每轮重取（`arr_encode_elem` 的 `v_as_int64/v_as_double_chk` 实测不走 `__index__`，但 `pyl_eq` 与迭代器确实重入）。
- `T_MEMVIEW` 的 `data` 指向 owner 的**独立数据块**，视图或 owner 搬迁都不影响该指针；owner 变长被 `exports>0` 禁（BufferError）。唯一例外是 `bytes` 视图（指向 Bytes 内联数据）——`T_BYTES` 本就留在非移动代，故该绝对地址恒有效；这与"字符串/字节族不搬迁"的决定一致（见上）。


**实例搬迁配套（2026-12-07）**：
- `GCObject` 增 64 位 `uid`（分配时单调递增）；`id()` 与默认 identity hash 改用 `uid`，跨搬迁恒定（`663_instance_move`）。
- 终结器/弱引用的"复活"必须复制：`gc_resurrect_value` 对 from-space 可搬值调用 `gc_copy_nursery`；复活的 promoted 对象（OLD）子图遍历必须用 `propagate_all(vm, false)`（`minor_skip_old=false`）——否则 `GC_COPY_PROMOTE` 的幼年子对象不复制、from-space 收口后悬垂（`__del__` 子图丢属性）。
- 幼年可搬实例在 nursery 收口前单独预扫入队（`gc_prepare_finalizers_nursery`）；非移动幼年/老年代仍由 major 预扫处理，保持生成器 `close/__del__` 的兑现时机。
- `pyl_getattr`/`pyl_inst_setattr_generic`/`instance_cmp_chain`/`pyl_eq` 实例分支/`pyl_hash` 等回调窗口改为根槽重取；`n_divmod` 的商、`OP_SETFIELD` 慢路径的接收者同样改为槽内重取（`495_p0_regress`）。

**495 `__cause__` 悬垂的两处根因（2026-12-07）**：

1. **`OP_RAISE` 用陈旧本地值写 `__cause__`**（主因）。`raise E from cause` 先求值 cause，再调 `E()` 构造异常实例；用户 `__init__` 里的 `gc.collect()` 是搬迁 GC 点，`PinGuard` 根槽里的 cause 已被晋升/复制，而 `exc_link(..., "__cause__", cause)` 仍用 `pyl_call` 之前的本地 `Value` → 把 from-space 旧地址写进异常 attrs。之后该地址被后续 nursery 分配复用，表现为 `__cause__` 指向"已回收实例"（tt 垃圾 / 指进别的对象中部）。修法：`exc_link` 前一律 `pcause.get()` 重取（`src/vm/vm.cpp`），并新增 `665_raise_from_move` 回归（40 轮 + 堆搅动，stress 档亦过）。实例非移动时旧地址仍有效，故该缺陷只在实例可搬后暴露。
2. **记忆集 t2 出列过早**。原协议"两轮重扫后回归 OLD"默认两轮足以让幼年子对象晋升；但 `MoveFreeze`/禁搬轮（`copy_allowed=0`）不复制幼年对象，若第二圈落在禁搬轮里，holder 会带着仍是 SURVIVAL 的子对象离开记忆集，下一轮搬迁无人遍历它 → 子对象被 sweep、entry 悬垂（408/411 暴露）。修法：出列判据改为**本轮遍历后不再持幼年子对象**——`gc_mark_value`/`gc_mark_obj` 置 `GC.young_child`，t2 循环见位即重新登记回 t1（保持 `AGE_TOUCHED`），无幼年子对象才降 `AGE_OLD` 出列（`src/core/gc.cpp`）。

**LIST/SET 的裸指针窗口**：`csv_reader_next` 的重入检测改用序号（字段 List 会搬迁，地址比较会误判），输入迭代器每轮从 reader 字段重取；`m_list_sort`、集合的 `update/intersection_update/difference_update/symmetric_difference_update/union/intersection/difference/issubset/issuperset/isdisjoint`、切片赋值/删除等复杂算法用 `MoveFreeze`（只禁止复制、GC 仍回收，经 `CxxGuard` 保证 longjmp 撤销）；`list.index/count/remove/extend`、`pyl_contains`、`pyl_eq` 的 LIST/TUPLE/DICT 分支、`pyl_set_subset`、集合原位运算与 `frozenset` 哈希改为每轮回根槽重取。`test_rem_dedup` 等白盒用例改为从 pin 槽/容器内容重取地址。

### 14.3 已落地机制

- **两片 semispace**：bump 分配、复制到 to-space、两次 minor 后晋升老年代；`GC_FORWARDED` 转发位、`GC_COPY_PROMOTE` 子图跟随晋升；to-space 溢出/晋升失败回落。
- **可写槽**：`gc_mark_value(Value*)`、`gc_mark_obj(T**)` 覆盖全部 traverse/根；`Proto/Type/Instance/Function` 等裸对象指针字段统一写回。
- **执行期搬迁（ABI v8 起）**：`copy_allowed` 只受 `move_freeze` 与调试开关 `PYLUA_NO_MOVE` 约束；native/插件执行期的值经句柄表持有，指令体内 safepoint 与 native 回调不再全局禁搬。`exec_depth/native_block` 仅保留为诊断字段，不参与搬迁判定。
- **major 标记 epoch（2026-12-06）**：`GCObject.marked` 高 2 位存 1..3 的 epoch；`major_start` 直接递增 `gc.mark_epoch`（环形 3→1），不遍历全堆复位。`mark_obj_gray` 只把“颜色为灰/黑且 epoch 匹配”视为本轮已标记；旧 epoch 灰/黑一律重新入灰。`gc_is_dying(non-minor)` 只认“BLACK + 当前 epoch”，写屏障/灰栈补扫同样校验 epoch。解决增量 major 复用上一轮 BLACK 导致 live Dict 跳过遍历、OLD 字符串键被 sweep 的问题，同时避免 O(heap) STW 复位。
- **major/nursery 安全**（本轮实测修复）：
  1. full GC 的 minor 前置阶段结束后 `gc_reset_colors_for_major`，避免 minor 的 BLACK holder 让 major 跳过、OLD 子对象漏标被 sweep；
  2. `vm_create` 的 builtins/prelude 全程冻结 GC，避免 Type/Module 提前 OLD 而 dict/globals 仍在 nursery；
  3. `major_start` 入口强制晋升现存 nursery；增量 PROPAGATE 期 `gc_alloc` 的可搬类型直接 `gc_alloc_old`；
  4. `gc_full` 用 `force_move` 完成 nursery 收口；晋升失败保留 to-space，不抛 MemoryError。
- **地址键缓存**：`ICSlot.valid` 存 `vm.ic_epoch`，搬迁递增；wrap 时清全部 IC；attr_cache 搬迁后 `type_dict_epoch++`，`gc_trav_type` 跳过过期项。
- **长期裸缓存**：新增 `gc_alloc_old` / `pyl_new_dict_old`；Engine `env_/roots_` 预晋升老年代。
- **配置/统计**：`PYLUA_GC_NURSERY_KB`、`PYLUA_NO_MOVE`；`gc.stats()` 增加 nursery 字段；APICHECK 增加 leftover-GRAY 断言。
- **测试**：`gc_nursery_move`（地址改变→晋升→不再搬、值不变）、suite `657_gc_nursery`。

### 14.4 验证结果

> 下列数字是 **2026-12-06 首轮**基线；当轮最终态见 §14.8。

- release 与 APICHECK 两档：
  - `build/tests`：**34029 passed, 0 failed**
  - `build/pylua --test-suite tests/suite`：**457 passed, 0 failed**（15 helper 跳过；含 `658_handle_move`、`659_gc_epoch_major`、`660_tuple_move`）
- `build.sh check` 当时只有历史 R19/R20 红项（2026-12-08 已随规则退役清零）；R16/R17 无新增。

### 14.5 历史排障结论（2026-12-06，已修复或已定案）

当时启用容器搬迁后的确定性失败（`PYLUA_NO_MOVE=1` 后全绿）按根因归档，逐次实验记录见 git 历史：

- **大字典丢键**：增量 major 复用了上一轮的 BLACK，live Dict 及其 OLD 字符串键漏标被 `sweep_full` 判死 → major 标记 epoch 修复（§14.3）。期间排除的假设：entries 写坏、`dict_rehash` 算法、字符串复用、根扫描漏扫（整段 entries 深拷贝也无效）。
- **csv / sort / set 原位运算**：native 持裸 `CsvReader*`/`List*`/items 指针跨 `pyl_iternext`、sort 回调 GC → 改根槽每轮重取 + `MoveFreeze`（§14.2）。
- **线程/宿主跨 VM 值**：无同步的裸值不可搬 → 该场景保持 no_move，插件侧走 v8 句柄。
- **字符串/字节族**：`strtab` 地址键 + 751 处 `->data` 借用 → 定为不搬（§14.2 三条理由）。

### 14.6 开启条件（已被 §14.2 / §14.8 取代）

容器/实例/函数/迭代器/视图/缓冲区已全部启用；字符串/字节按 §14.2 定为不做；线程/宿主走 v8 句柄。每阶段仍以 `PYLUA_NO_MOVE=1` 对照 + `PYLUA_GC_STRESS/POISON/GUARD` + release/APICHECK 双门禁验收。

### 14.7 ABI v8 句柄层（2026-12-06，无兼容）

旧 ABI v7 让插件在 C 结构体里保存裸 `pyl_value`（NaN-box 地址），无法在 native 执行期搬迁。v8 改为句柄：

- **表示**：`pyl_value` 仍是 64 位；立即数（None/bool/int48/double）直传，对象值编码为 `0x7FF9` 标签句柄：
  `[47] 持久/临时 | [46:32] 15 位代际 | [31:0] 槽号`。
- **临时句柄**：每次插件函数/钩子入口记 `abi_frame_mark`；API 返回的对象值分配在当前帧，返回/长跳落点截断。帧内 C 局部/结构体保存句柄均有效。
- **持久句柄**：`handle_retain` / `handle_retain_slot` 把临时句柄升级为跨调用句柄；`handle_release` 显式释放；插件对象字段在 `free` 钩子里释放自己的持久句柄。
- **GC 根**：`gc_mark_abi_handles` 扫描两张表并就地写回 `AbiHandle::v`；搬迁时插件 C 代码无需重取地址。
- **API**：新增 `handle_retain/retain_slot/release/same/identity`、`str_copy/bytes_copy`；`roots_mark/push/release` 保留为兼容计数（句柄本身已是根），`mark/mark_slots` 不再参与 GC；`PYL_ABI_VERSION=8`，旧 `.pil` 必须重编。
- **迁移**：`ctypes` 闭包三字段、`psycopg` notice/notify、`testext` MarkBox/PostProbe/`_clo_roots` 均改为持久句柄并在 free 释放。
- **验证**：`build/tests` 34030/0、suite **455/0**；新增 `658_handle_move.pyl` 覆盖 BigInt 句柄跨 `gc.collect`。
- **仍待**：宿主 `pylua_api.h` 的 `Rooted<T*>`/`PinGuard` 仍保存裸 `T*`/`Value`，容器/字符串开放搬迁前需改为根槽访问器；容器白名单实验在 minor 晋升大字典时仍出现键丢失，未启用。

### 14.8 本轮收口（2026-12-07）

**搬迁移交清单（最终态）**：见 §14.2。结构化容器 / 图节点（实例、函数、绑定、包装、迭代器、视图、super）/ 缓冲区对象全部可搬；仅 `T_STR/T_BYTES/T_U32STR` 与原生句柄类有意留在非移动代（三条理由见 §14.2）。

**提交链**（分支 `newgc`，未 push）：`955e518` 设计 → `f4ecf6d` 用例对齐+迭代内建 → `1a65ee9` LIST/SET → `84dd028` INSTANCE → `08a4c68` RANGE/SLICE → `a150453` 暂缓 INSTANCE（法证）→ `016ee22` `__cause__` 两处根因并重启 INSTANCE → `96080c4` 根槽纪律/地址锚根/APICHECK move_check → `42028bb`/`7290c10`/`16cc4b9`/`edd7797` 裸指针四轮清理 → `83ac628` 陈旧累加器返回 → `93d9984` BYTEARRAY/ARRAY/MEMVIEW → `fac3e93` FUNCTION/BOUND/WRAPPER → `757ae99` 文档。

**最终门禁（实测，全部通过）**：

| 档位 | suite | build/tests |
|---|---|---|
| release | 464 / 0 | 34030 / 0 |
| APICHECK | 464 / 0 | 34030 / 0 |
| APICHECK + `PYLUA_GC_MOVE_CHECK=1` | 464 / 0 | 34030 / 0 |
| `PYLUA_GC_STRESS=1`（并行 4 片） | 464 / 0（约 30 分钟） | — |
| `PYLUA_GC_POISON=1`（并行） | 464 / 0 | — |
| `PYLUA_GC_GUARD=1`（并行） | 464 / 0 | — |

`495_p0_regress` 连跑 20 次全过（`__cause__` 悬垂的原宿主）。`build.sh check` 当时有 R19/R20 共 512 项存量红（静态规则仍在检查已删除的 keep 表 API）；该两项规则已于 2026-12-08 退役，`build.sh check` 现已全绿。

**新增回归用例**：`661` native 迭代内建 / `662` LIST·SET / `663` 实例 identity / `664` range·slice·super / `665` raise-from 的 cause 搬迁 / `666` bytearray·array·memoryview / `667` 闭包·绑定方法·描述符包装。

**本轮新增的纪律与设施**（写搬迁移代码前先看）：

1. **`地址锚根` 必须在该帧任何重入点之前构造**——它只跟踪地址，注册前发生的搬迁补不回来（`test_all` 的 `kt_win_iter` 曾因此白挂一次）。
2. **`PinGuard::rebind` 只写槽，不更新 C 裸指针**：`rebind(v_ptrv(b)); bytearray_push(vm, b, …)` 等于把陈旧地址又写回槽。可搬类型一律 `guard.get()` 每轮重取。
3. **自相对指针字段**（`List::inline_items`、`Function::upvals`）在 `gc_copy_nursery` 里必须按新址重算。
4. **冻结全量回收**（MoveFreeze 窗口里的 `gc.collect()`）收尾必须补登记记忆集（`gc_register_all_old`）。
5. **APICHECK 两条不变式**：`gc_apicheck_no_fromspace_refs`（propagate 后活对象不得指 from-space）与 `gc_debug_validate` 的 O2Y 登记断言；`PYLUA_GC_MOVE_CHECK=1` 另在 API/mark/barrier/GETFIELD 入口校验 Value 是否落在死半区。命中会打印脚本帧（fn/src/line/pc#）与 `pyl_call` 调用点；反查方法：`nm -C build/(pylua|tests).exe | grep gc_apicheck_value` 取静态锚 → 换算 caller 的静态地址 → `addr2line -e <exe> <static>`（两个可执行的锚不同）。
6. **MoveFreeze 只禁复制、不禁回收**：窗口内长驻的对象仍须挂根（`RootScope::pin` / `PinGuard`），且"窗口内裸指针地址稳定"的结论不能外推到窗口之外。

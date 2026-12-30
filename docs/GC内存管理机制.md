# GC 内存管理机制与 C++ RAII 规范

本文以当前源码为准，整合说明 PyOnLua 的 GC 内存管理机制：值/对象布局、对象模型、堆空间与分配器、内存分配与回收、精确根与 safepoint 协议、C++ RAII 守卫、避免悬垂指针的硬性要求、已删除的历史机制以及性能优化方向。

> **历史机制说明**：早期文档中的 `setjmp/longjmp`、`JmpCleanup`、`CxxGuard` 清理链、`KeepTable`/keep 表、独立 `OP_SAFEPOINT` 以及旧 `pin/unpin`/`roots_*` ABI 均已从当前内核移除；当前异常通道是 C++ `PylThrown` + 标准 RAII，根模型是「`Coroutine::stack` + `Coroutine::roots` 精确根 + 显式 safepoint」，C 栈永不扫描。`src/host/pylua_ext.hpp` 中的 `CxxGuard` 只是**插件侧 placement-new 析构守卫**，与宿主内部清理链无关。

适用实现：`fiber` 分支，`src/mm/*`、`src/core/gc.cpp`、`src/pyl.h`、`src/vm/*`、`src/runtime/*`、`src/host/*`。相关文档：[GC配置](GC配置.md)、[VM整体架构与程序流程](VM整体架构与程序流程.md)、[编码规范](编码规范.md)、[c++与pyl的互操作规范](c++与pyl的互操作规范.md)、[str 字符串系统设计和使用说明](str字符串系统设计和使用说明.md)、[mimalloc 使用说明](子模块/mimalloc使用说明.md)、[悬垂指针，契约层约束](悬垂指针，契约层约束.md)、[插件开发](插件开发.md)。

---

## 0. 核心不变量（先记住这些）

1. **64 位 `Value` 按值传递**：NaN-Boxing 编码 `double`、`int48`、单例、`GCObject*`；标量零装箱、无引用计数。
2. **唯一收集器 `pyl::mm::Heap`**：Immix 可搬年轻代 + 非移动老年代 `OldSpace` + 原始块页；minor 为 STW 复制/晋升，major 为三色增量标记 + 增量清扫。
3. **精确根**：只有 `Coroutine::stack[0, stack_top)`、`Coroutine::roots[0, roots_n)`（以及全局根/句柄表/插件 mark 等）是临时根来源；**C 栈永不扫描**。
4. **分配点不是 GC 点**：`gc_alloc`/`pyl_new_*` 返回**未根对象**，不自动入根；GC 只在显式 safepoint 触发（handler 尾、回边 poll、调用点、`pyl_gc_poll`、`gc.collect`）。
5. **分配失败零分配抛 `MemoryError`**：置 `oom_pending`，下一安全点补做 `gc_full`。
6. **写回契约**：解释器每条指令的结果必须在下一个 safepoint 前写回 `base[...]`；native 跨重入点活值必须在根槽/句柄中。
7. **可搬对象地址不稳定**：年轻代对象在 minor 搬迁、旧副本头改写为 `T_FORWARD`；任何 `GCObject*` 及其派生指针（`Str::data`/`List::items`/`Dict::entries` 等）都不能跨可能重入/GC/`stack_grow` 的调用保留。
8. **非移动 ≠ 永生**：`Type`/`Proto`/`Module`/`Coroutine`/`Shape`/`PluginObj` 等非移动对象地址稳定，但未挂根仍会被回收。
9. **两句话模型**：**传出去的不归你管**（`pyl_call`/`pyl_pcall`/`pyl_resume` 入口先把函数与全部实参压栈成根）；**要留的放进作用域**（`Root<T>`/`Root<Value>`/`RootScope`/`IterGuard`/句柄）。
10. **所有 C++ 资源守卫都是标准 RAII**：异常展开自动析构；不存在手工清理链，也不需要用 `setjmp` 登记。

---

## 1. 值表示、对象布局与堆结构

### 1.1 `Value`（NaN-Boxing）

```text
高 16 位 tag │ 低 48 位 payload
─────────────┴───────────────────────────────
非 NaN double / ±Inf          → IEEE 754 double（含 -0.0）
0x7FF8 │ 全 0                 → 规范化 NaN
0x7FFC │ 48 位地址            → GCObject*
0x7FFD │ 48 位有符号整数       → int48（[-2^47, 2^47-1]）
0x7FFE │ 低 16 位枚举         → None / True / False / StopIteration / Undefined / NoSelf 等
```

- 算术产出的 NaN 统一规范化，防止外部浮点载荷污染 tag 空间。
- 整数三域：`int48` ↔ 堆 `Int64` ↔ 堆 `BigInt`（base 10⁹ 肢 + Karatsuba）；只有 `int48` 和单例完全无堆分配。
- GC 只追踪 `0x7FFC` 指针值；标量/单例不需要扫描。

### 1.2 `GCObject` 统一对象头

```cpp
struct GCObject {
  TypeTag tt;      // 1B：对象类型；T_FORWARD(0xFF) 表示搬迁后的转发条目
  uint8_t flags;   // UID、老年代终结、固定、脏跟踪等标志
  uint8_t marked;  // 三色/分代龄/OLD/INTERNED/FINALIZABLE/HASH_OK/ASCII/SIDE/PINNED/EPOCH
  uint32_t size;   // 分配字节数（含头，16 字节对齐）
};                 // 共 8 字节；对象整体 16 字节对齐，负载从偏移 8 起
```

- **转发条目**：年轻代对象被复制到新地址后，旧副本 8 字节头改写为 `tt == T_FORWARD`，其后 56 位是 Next 指针；任何可能读到旧副本的代码必须先判 `tt == T_FORWARD` 再访问其它字段。旧副本的 `size` 随头失效，需在改写前经 `ImmixSpace::note_forwarded(size)` 从年轻代账上扣除；`ImmixSpace::sweep` 对转发条目只清分配位，避免再次按旧 `size` 扣账。`marked` 位 11（原 `OBJ_FORWARDED`）自 ABI v11 起保留不复用。
- **`marked` 位域**（权威定义 `src/mm/value.h`）：`0–1` 三色（WHITE0/WHITE1/GRAY/BLACK）、`2–3` 分代龄（`AGE_NEW`→`AGE_SURVIVAL`→`AGE_OLD`）、`4` `OBJ_OLD`、`5` `OBJ_INTERNED`、`6` `OBJ_FINALIZABLE`、`7` `OBJ_FINALIZED`、`8` `OBJ_REMEMBERED`、`9` `OBJ_HASH_OK`、`10` `OBJ_ASCII`、`11` 保留、`12` `OBJ_STR_SIDE`、`13` `OBJ_PINNED`、`14–15` `OBJ_EPOCH`。`src/pyl.h` 的 `GC_*` 是 `OBJ_*` 的别名，权威定义在 `src/mm/value.h`。
- **对象大小/对齐**：对象按 16 字节对齐分配（负载只保证 8 字节对齐，不得假设 16）；`h.size` 是分配器实际字节数，List/Instance/ByteArray 的内联容量由 `h.size` 推出（见 1.5）。`alignof(GCObject)` 为 4，不能拿它判对象对齐（用 `mm::kObjectAlign`）。
- **老年代空闲链**：`OldSpace` 小页空闲槽的链指针 `old_free_link` 位于槽内偏移 8 的 4 字节，不碰 8 字节对象头——清扫后残留引用读到的头字段（`tt`/`marked` 等）保持完整，minor 判 OLD 即返回（2026-12-22 缩头曾因链指针占槽首覆盖头字段导致崩溃，详见 [编码规范](编码规范.md) §7）。
- **UID 侧表**：稳定身份不在随机对象头内联，`id()`/默认 `hash()`/`handle_identity` 首次请求时才在 `GC::uids` 开放寻址侧表（对象地址 → uid）登记并置位 `OBJ_FLAG_HAS_UID`；对象搬迁（`gc_uid_move`）与释放（`gc_uid_erase`）先按标志位 O(1) 短路，仅对有 uid 的对象查表更新/删除。uid 单调递增、永不复用、跨搬迁不变。IC 键改存对象地址 + `ic_addr_epoch`（搬迁/清扫释放后整批失效；`ic_epoch` 回绕时调用 `gc_clear_all_ics` 清空全堆 `Proto::ics`），命中路径不再查身份表。

### 1.3 对象类型：可搬 vs 非移动

`gc_type_movable(TypeTag)`（`src/core/gc.cpp`）当前可搬类型：

- `T_BIGINT`、`T_INT64`、`T_DICT`、`T_TUPLE`、`T_LIST`、`T_SET`、`T_INSTANCE`、`T_RANGE`、`T_SLICE`、`T_ITER`、`T_NATITER`、`T_SUPER`、`T_DICTVIEW`、`T_MAPPINGPROXY`、`T_BYTEARRAY`、`T_ARRAY`、`T_FUNCTION`、`T_BOUND`、`T_WRAPPER`、`T_STR`、`T_BYTES`。

非移动类型（`kTypeNonMoving`/`kTypeLargeOnly`，进老年代，地址稳定）：`Type`、`Proto`、`Module`、`Coroutine`、`FrameObj`、`MonitorState`、`File`、`Regex`、`ReMatch`、`Decimal`、`DecCtx`、`Channel`、`ThreadH`、`WeakRef`、`PluginObj`、`Shape`、`Native`、`Upvalue`、`LruCache`、`SharedObj` 等；`T_MEMVIEW` 亦为不可搬外部缓冲视图；`T_COROUTINE` 额外带 `kTypeRetraceAtomic`（协程栈/生成器槽由解释器直接写入，不走写屏障，major 原子阶段强制重扫）。

对象布局要点：

- **Str**：16 字节结构（8B 头 + `hash`/`len`）+ UTF-8 数据；非 ASCII 串在 NUL 后带 4 字节 `uint32` 码点长度槽（`len()` O(1)，不设独立存在标志位；`h.size` 覆盖槽，随对象搬迁）；ASCII 标志位；短串可驻留（`strtab`，非强根可回收）；`_enable_side_table` 显式启用的码点位置侧表（`VM::str_pos`，非 GC 根，条目 `offs` 走 `gc_block_*`、计入 `payload_bytes`，Str 死亡时删除；启用后对象 `pin_forever`）；`T_STR` 分配仅允许经 `string.cpp` / `vm_exec.cpp` CONCAT 链且大小必须经 `pyl_str_alloc_size`（门禁 R25）；完整布局/取值规则/侧表见 [str 字符串系统设计和使用说明](str字符串系统设计和使用说明.md)。
- **List**：`Value* items` + `size/cap` + 内联尾区；`ListStrat`（`EMPTY`/`INT48`/`DOUBLE`/`GENERIC`）存 `h.flags`；INT48/DOUBLE 时 GC 跳过逐元素扫描，JIT 可省略拆箱检查；小列表内联在对象内，超过容量转外置块（`gc_block_*`）。
- **Tuple**：定长不可变；空元组 `vm.empty_tuple` 老年代单例（裸指针稳定）。
- **Dict**：紧凑 `entries` + 开放寻址 `index` + 惰性哈希备注；`dict_get_str/dict_set_str/dict_del_str/dict_find_index_str/set_add_str` 为不重入字符串键变体；`Dict` 外置块可增长/重排，裸 `entries/index` 指针在重入后不可缓存。
- **Set/FrozenSet**、**Bytes**（不可变，`hash` 懒算）、**ByteArray**（可变，`exports` 计数保护）、**MemView**（owner 根 + 数据指针快照 + `released`）、**Array**（类型化连续数值，`exports` 保护）、**Range/Slice**。
- **Function/Native/Bound/Type/Instance/Wrapper**：`Instance` 用 Shape 槽数组（单向物化回退 `Dict`）；`Shape` 非移动、有 `stamp`/`edges`；`Type` 非移动、C3 MRO、`hook_epoch`。
- **Coroutine/FiberCore**：独立 `ValueStack` + 分页 `FrameStack` + `roots` + 调度/等待状态；生成器/async 无独立 C 栈，栈式 Fiber 有 `FiberContext`。

### 1.4 堆空间与两类内存

```text
mm::Heap
├── 年轻代 Immix（可搬）
│   ├── 32 KiB Block（Line 分配/标记）
│   ├── 小对象 bump 分配；minor 复制到目标区或晋升老年代
│   ├── no_move 模式（MoveFreeze）：原址 mark-sweep
│   └── young-large：符合条件的大对象页由 minor 管理
├── 老年代 OldSpace（非移动）
│   ├── 16 KiB OldPage（28 个尺寸分箱，从 256 KiB OldArena 切出）
│   ├── 大对象独立页（大页复用池）
│   ├── 小页空闲链存在槽内偏移 8（不碰对象头）
│   └── 仅 major 回收；finish_sweep 回收完全空闲 Arena（至少留 1 个）
└── 原始块页（raw block pages）
    ├── ≤512 B 裸块（List.items、Dict.entries/index、ByteArray.data、Proto 侧表、StrBuf、异常回溯等）
    ├── 页打 is_raw 标记；不进对象扫描/对象计数/old_bytes
    └── 生命周期仅由 gc_block_alloc/free/grow 管理
```

- **对象本体 vs 裸资源载荷**：对象本体由 `gc_alloc`/`gc_alloc_old` 分配并受 GC 管理；裸载荷由对象 `free` 钩子在 sweep 期释放，或由 `gc_block_*` 管理。`free` 钩子只释放自有资源，禁止触碰 VM 或解引用其他可能已回收的 `GCObject*`（`MemView`/`Coroutine` 等有特定顺序不变式的除外）。
- **全堆遍历**：两代之外不再有“全堆单链”；需要遍历全堆的代码（统计/监控状态维护）走 `Heap::for_each_object`，同时覆盖 Immix、老年代 `pages_` 与增量清扫期待扫页集合 `sweep_pages_`。
- **payload 记账**：容器外置块（`List.items`、`Dict.entries`/`index`、`ByteArray`/`Array` 数据、`Instance` slots、shape edges、lru slots 等）计入 `gc.payload_bytes`（`gc_payload_add/sub`），参与 minor/major 触发判定；`gc.stats()` 暴露 `payload_bytes/payload_peak`；major 增长判据使用 `total_bytes + payload_bytes`，`major_finish` 按存活对象重算兜底。
- **导出保护（`memoryview` / `array`）**：`MemView` 持 owner 的 `Value` 根与底层数据指针快照；`exports > 0` 期间基对象禁止改变长度/重分配（`BufferError`），`memoryview.release()` 或 GC 回收视图归还计数（`released` 标志保证互斥）。搬迁 GC 下 `gc_free_memview` 先解析转发条目再归还 owner 计数；死亡视图由 `before_sweep` 钩子在清扫前 detach（`owner=VAL_NONE`）并归还 exports，避免 owner 先死导致 UAF/计数泄漏；`GC::memview_count == 0` 时 `gc_before_sweep` 直接跳过全堆扫描。

### 1.5 原始块页、内联容量与 VM 内部缓冲

- **原始块页（≤512 B 裸块）**：`gc_block_alloc/free/grow` → `Heap::try_alloc_block/free_block` 走 `mm::OldSpace` 的原始块页；与老年代对象共用 16 B 步长尺寸分箱、256 KiB arena 与页表，页打 `is_raw` 标记、每类一条空闲页链，空闲链指针占块首 4 B（裸块无对象头）。原始块不是 GC 对象，不进 `old_bytes`/对象计数，不被对象清扫/遍历/保守扫描命中，生命周期只由 `alloc_block`/`free_block` 决定。页一空即转入 `OldSpace` 通用空页链供任意类复用；内存回落靠 major 收尾回收空 arena（整 arena 空闲才归还，至少留 1 个）；`pool_off`（自定义分配器/故障注入/`PYLUA_NO_POOL`）禁用池并通常关闭年轻代，池外块保持原 `realloc` 语义。块是否在池内按地址查页表（`Heap::owns_block`）；`gc.stats` 的 `pool_outstanding`/`pool_slabs` 对应在外块与仍挂着块的原始块页数；APICHECK 在 major 收尾对拍每页 `live_count == 位图计数` 与汇总计数。
- **内联容量按 `h.size` 推出**：`List`、`Instance`、`ByteArray` 的容量 = `(h.size − 尾区偏移) / 元素大小`（`list_inline_cap`/`inst_inline_cap`/`bytearray_inline_cap`），默认构造各得 5 个 `Value`、5 槽、36 字节。已知元素数的构造点（`NEWLIST` 字面量、`list.copy`、重复/拼接、反序列化、宿主 `to_value`、带 `maxsplit` 的 rsplit 等）走 `pyl_new_list_n(n)`；总大小 ≤ 1 KiB 时整个对象单次分配并内联（容量 ≥ n），`pyl_new_bytearray(p, n)` 同理；超过上限回到“默认对象 + 外置块”。内联对象增长越过容量时照旧外置（新块 + 拷贝）；外置块落在池内（≤512 B）时容量取到尺寸类槽位大小（零头给容量）。结构体定义与 `sizeof` 不变，访问尾区一律经 `items`/`slots`/`data` 指针；`sys.getsizeof` 对列表只在外置时另算 `cap × 8`。
- **`StrBuf` 尺寸类对齐**：字符串构建器（repr、f-string、`%`/`format`、编解码、traceback 文本）的缓冲经 `gc_block_grow/free` 走同一裸块入口：首块取容得下当前需求且不小于 64 B 的尺寸类（下限 64 避免 17–64 B 串多一次增长，实测 repr/格式化快 8–30%），之后取 `max(2 × 旧容量, 需求)` 再取整到尺寸类（`gc_block_usable_size`），`cap` 即块大小、类内零头归缓冲；超过 512 B 回落 `alloc_fn`（同样按 `max(2 × 旧容量, 需求)`，不再凑 2 的幂）；`pool_off`/自定义分配器/故障注入下保持 `realloc` 语义（64 B 下限仍作用于请求值）。`finish()` 产出 Str 后清空缓冲，`free_buf` 幂等，`SbGuard` 负责异常出口释放。
- **VM 内部小块缓冲**：str 码点侧表（`vm.str_pos` 表本体与每串 `offs`）、Proto 的 quickening/IC 侧表（`quick_state`/`ic_map`/`ics`）、异常回溯帧（`vm.tb_frames`/`InstanceExt.tb_frames`）、协程初栈与 `gc_pin` 根数组（`Coroutine::vs.slots` 首块 512 B、`Coroutine::roots`）、监控 `ProtoMon`/`dis` 位图、yyjson 分配回调、Windows 转码与 `str_to_double` 临时缓冲、zip 条目/模块文件读入、zlib 压缩缓冲、`.plc` 反序列化读入等同样走 `gc_block_*`；无尺寸释放传 `gc_block_free(vm, p, 0)`（池块按页记录的槽位大小归还，非池块交 `alloc_fn(p, 0, 0)`）。
- **释放顺序与跨线程例外**：挂在 VM 上的块缓冲（`vm.tb`/`tb_frames`/`main_co.roots`/`diag_cache_buf` 等）在 `vm_destroy` 中先于 `gc_free_all` 释放（池内块不能在堆销毁后再按地址归还）；`gc_free_all` 先清 str 侧表再销毁对象（`gc_note_dead` 在销毁时逐串归还 `offs`）。只跨线程/跨 VM 的缓冲（channel 消息 `MsgBuf`、`pyl_ser_dumps_buf` 返回值、fiber 栈）与无 VM 上下文的边界转换（`pyl_u8_to_wide` 等）留在原生堆。

---

## 2. 内存分配机制

### 2.1 分配入口

| API | 语义 | 清零 | 备注 |
| --- | --- | --- | --- |
| `gc_alloc(vm, tt, size)` | 从 Heap 分配对象；失败走 `gc_alloc_oom_slow` 抛 `MemoryError` | 是（`Heap::try_allocate` 默认 zero） | **返回未根对象**；产物必须立即写入扫描区/根槽/GC 可见容器 |
| `gc_alloc_tmp(vm, tt, size)` | 与 `gc_alloc` 等价；`_tmp` 仅表达“立即写回”的调用点意图 | 是 | 不是不同的根语义；门禁 R5 用它检查构造窗 |
| `gc_alloc_nozero(vm, tt, size)` | 不清零分配（构造器负责写全字段） | 否 | 用于立即 `memcpy`/逐字段填充的对象；构造期间不得出现 safepoint |
| `gc_alloc_old(vm, tt, size)` | 直接在非移动老年代出生 | 是 | 长期裸指针缓存/非移动对象；**未根仍会被回收** |
| `gc_alloc_slow` | `T_MEMVIEW` 或 OOM 慢路径 | — | 登记 memoryview 列表/抛 OOM |
| `pyl_new_list/dict/set/tuple/str/bytes...` | 语言对象构造入口 | 按类型 | 同样是未根返回；不要假设自动保活 |
| `pyl_realloc_checked` | 载荷检查型扩容 | — | 失败置 `oom_pending` 并抛 `MemoryError` |

分配器：

- `VM::alloc_fn/alloc_ud` 统一承担 malloc/realloc/free；缺省 `realloc/free`；release 默认 mimalloc 3.7.2 全进程覆盖（`MIMALLOC=0` 关闭）；自定义 `vm_create(alloc_fn, ud)` 优先。
- **mimalloc 覆盖细节**（见 [mimalloc 使用说明](子模块/mimalloc使用说明.md)）：release 以独立静态库 `build/libmimalloc.a` 链接 vendored mimalloc 3.7.2（`MIMALLOC=0 ./build.sh release` 关闭；其它档与 CMake 默认关，`MIMALLOC=1`/`-DPYL_USE_MIMALLOC=ON` 开启）；链接该库的模块内 `malloc/calloc/realloc/free/strdup` 与 C++ `operator new/delete`（含 aligned 版本）全部转 mimalloc；GC 对象/容器载荷走 `vm.alloc_fn`（默认即 mimalloc），宿主自定义 `vm_create(alloc_fn, ud)` 仍优先。系统 DLL 内部堆自洽；CRT 产出的内存（`_getcwd(NULL)`/`_fullpath(NULL)`/`_strdup` 等）经全局 `free` 时按 `mi_is_in_heap_region` 回落 CRT 释放；插件 `.pil` 为独立 DLL，不继承覆盖。回归用例 `allocator_backend` 仅在链接覆盖库时执行，验证 `malloc`/`new[]`/`std::vector`/`std::string`/`strdup` 与 VM 初栈指针位于 mi heap，并覆盖 `std::filesystem::current_path` 的 CRT 回落路径。
- `gc_block_alloc/free/grow`（checked 版）管理裸块：≤512 B 走 OldSpace 原始块页（尺寸类复用、页空闲链），>512 B 回落 `alloc_fn`；`pool_off`（自定义分配器/故障注入/`PYLUA_NO_POOL`）禁用池并通常关闭年轻代；`gc_block_usable_size` 返回槽位实际可用字节。原始块页/内联容量/`StrBuf`/VM 临时缓冲细节见 §1.5。
- **分配清零**：分配入口按对齐后的 `size` 整体清零（`ImmixSpace::allocate_in`/`OldSpace::allocate` 默认 `zero=true`；搬迁路径 `zero=false` 后紧跟 `memcpy` 覆写），`T_STR` 尾部码点槽与对齐填充恒为 0。构造函数仍须在下一次可失败分配前写好所有引用字段（规则 R11），不得依赖清零契约省略。
- **GC 内部队列 OOM**：`Heap` 的灰栈/记忆集/弱槽/终结队列使用 `std::vector` + `push_or_abort`/`reserve_or_abort`，OOM 为 fail-stop（`abort`）；引擎侧 `uids`/`weak_pending`/`co_roots`/`strtab`/`str_pos` 扩容失败按路径安全降级或抛 `MemoryError`（`weak_pending` 扩容失败丢弃本轮弱回调，避免陈旧 callback 与白保活）。
- **分配失败**：`Heap::try_allocate` 失败不触发 GC，`gc_alloc_oom_slow` 置 `oom_pending` 并抛预置 `MemoryError` 单例；下一安全点 `gc_check` 发现 `oom_pending` 走 `gc_full` 补救。`Heap` 内部灰栈/记忆集/弱槽等 `std::vector` 扩容失败为 fail-stop（abort）。

### 2.2 分配与根化的安全顺序

```cpp
// ✅ 正确：分配后立即写入根槽/可见容器，再做可能分配/重入的工作
Root<List> out(vm, pyl_new_list(vm));          // 1) 分配并立即挂根
for (uint32_t i = 0; i < n; i++) {
    if ((i & 1023) == 0) pyl_gc_poll(vm);      // 长循环显式安全点
    Value elem = ...;                          // 2) 可分配/可重入求值
    Root<Value> pelem(vm, elem);               // 3) 跨后续分配保活当前元素
    list_push(vm, out, pelem.get());           // 4) 入容器后由 out 可达，pelem 可析构
}

// ✅ 正确：只作为调用实参传出，调用返回后不再使用 → 无需设根（传不钉）
Value r = pyl_call(vm, fn, &arg, 1);           // pyl_call 入口先压栈成根再可能 GC

// ❌ 错误：分配产物跨下一次分配/重入未挂根
List *bad = pyl_new_list(vm);                  // 未根
Value elem = make_something(vm);               // 内部可能 safepoint/GC → bad 可能被回收/搬迁
list_push(vm, bad, elem);                      // UAF / 写已回收/旧地址
```

**构造窗纪律**：

- `gc_alloc` 返回后、到下一个 safepoint 之前，对象必须已写入 `stack`/`roots` 或 GC 可见容器；否则会被回收。
- 半建对象必须在下一次可能分配/重入前把所有 GC 可见引用字段初始化/清空（`gc_alloc` 已清零；`gc_alloc_nozero` 需构造器自己保证）；构造期间不得调用用户代码/触发 safepoint。
- `T_STR` 只能经 `string.cpp`/CONCAT 链分配且大小必须经 `pyl_str_alloc_size`（`may_non_ascii` 决定尾部 4B 码点槽；门禁 R25）。
- 容器外置块/`StrBuf` 增长可能重新分配数据缓冲：不要跨增长持有 `items/entries/data` 裸指针；`Root<List>::raw(ng)` 只用于无 GC 的短窗口。

---

## 3. 内存回收机制（GC）

### 3.1 触发与 `gc_check` 流程

GC 入口只有 `gc_check`（`gc_safepoint`/`pyl_gc_poll` 下游）与显式 `gc_full`/`gc_minor`：

- **解释器**：重入/分配 handler 尾部 `gc_safepoint_blocked`（`CALL`/`CALL_LIST`/`TAILCALL`/`NEWLIST`/`NEWTUPLE`/`NEWDICT`/`NEWSET`/`LIST_APPEND`/`DICT_INSERT`/`SET_INSERT`/`CLOSURE`/`CONCAT`）；回边 `JMP(back)/JMPF/JMPT/FORLOOP` 的 `gc_due` 单字快判（`eval_breaker` + `minor_used >= backedge_young_limit`）；`precall` 的生成器/类型构造分支保留 `gc_safepoint`。
- **native/宿主**：长循环每 N 次迭代调用 `pyl_gc_poll(vm)`（插件侧 `api->gc_poll`，Host `Engine::gc_poll()` 为便捷入口），语义等同 `gc_safepoint`。
- **显式**：`gc.collect()` 直接 `gc_full`（不受 `gc.disable()`/`user_pause` 影响，但受 `gc.freeze` 冻结影响）；`gc.disable()/enable()/paused()` 通过 `gc.user_pause` 计数影响自动触发。
- **独立 `OP_SAFEPOINT` 已删除**：GC 轮询折入上述重入/分配 handler 尾部的 `gc_safepoint_blocked`，每实例一次；旧二进制 `.plc` 若仍携带已删除的操作码不得执行，须按当前 `.plc` 版本清理旧缓存重新生成（见 [字节码规范](字节码规范.md) §5）。
- **JIT**：每 64 次迭代检查 `pyl_jit_backedge_due`（`gc_backedge_due`），到期 bail 回解释器循环头处理。

`gc_check` 概览：

```text
gc_check(vm)
  1. 若中断标志置位：take_interrupt → raise KeyboardInterrupt（即使 freeze/user_pause 也响应）
  2. freeze>0 / user_pause>0 / 无 heap → 返回
  3. 初始化 del_str 并扫描旧实例终结候选（一次）
  4. oom_pending 或 stress==1 → gc_full
  5. stress==2（仅 minor 压力）→ gc_minor
  6. 增量 major 进行中：
       年轻代到阈值 → gc_minor（含搬迁/晋升）
       major_step(budget)（分配债 × stepmul%，垃圾主导轮 ≥300%）
       更新 IC epoch/统计/弱回调 drain
  7. 否则按 major 判据（老年代软上限/增长比/min_minors+min_bytes）启动 start_major；
     否则年轻代/payload 到期 → gc_minor；否则仅 drain 弱回调
  8. 重算阈值/水位/breaker（gc_update_thresholds / GcBreakerGuard）
```

### 3.2 年轻代 minor（STW）

- `Heap::collect_minor(promote_all, no_move)`：
  - 默认复制式：根（见 3.4）与记忆集扫描存活年轻对象 → 复制到目标区/晋升老年代；旧副本头改写为 `T_FORWARD`；`on_object_moved` 更新 uid 侧表键、IC 地址 epoch 等；`SlotVisitor` 就地写回根槽/容器槽。
  - `no_move`（`MoveFreeze` 非零或 `gc_full` 的 no_move）：原址 mark-sweep（不搬迁）。
  - `promote_all`（major 入口）：所有存活年轻对象直接晋升老年代，保证老年代标记期不再引用 Immix。
- **协程跳扫**：`Coroutine.may_young` 在新建/resume 时置 1；仅 `SUSPENDED/CO_NEW` 且上轮确认无幼年引用时可跳扫栈（运行中协程永不跳扫）；挂起协程是非移动老对象，minor 前由 `gc_rescan_coroutines_minor` 显式重扫其栈/roots/`gen_*`。
- **栈收缩**：minor/full/major 收尾对非运行协程 `stack_shrink_memory`；主协程用 OS 虚拟地址预留按页 commit，非主协程堆栈按需倍增。
- **young-large**：符合条件的大对象页由 minor 的 `sweep_large_young` 清扫/晋升；major 清扫跳过 `young_large` 页。
- 收尾更新阈值、drain 弱回调；`ic_young_epoch` 递增使年轻代地址键 IC 失效（`on_collection_end` 钩子保证失败/异常路径也不跳过）。

### 3.3 老年代 major（增量三色标记 + 增量清扫）

- **启动**：`start_major` 先做一轮 STW full-minor（`promote_all`），翻 epoch/白、根置灰进入 `MajorPropagate`。
- **传播**：`major_step(budget)` 按分配债分片弹灰栈；`budget = max(step_debt × stepmul_pct% + 1024, 16KiB)`，垃圾主导轮（增长/软上限触发）至少 300%；无分配空转保底 64KiB 步长。
- **Steele 前向三色屏障**：增量标记期间黑色容器写入白色子对象时，`gc_barrier` 直接把子对象置灰入栈（`Heap::write_barrier_value`）；`MajorSweep` 阶段跳过屏障。
- **原子阶段 `MajorAtomic`**：重扫根/记忆集、处理弱槽、复活终结器；仅对 `kTypeRetraceAtomic` 类型（协程）强制重扫（其栈/生成器槽由解释器直接写，不走屏障）；其余容器/实例/类/监控写路径都走屏障。
- **增量清扫 `MajorSweep`**：`OldSpace::begin_sweep/sweep_step` 按预算逐对象保留/释放；`MajorSweep` 期间新分配只进年轻代，不进入本轮待扫链；大对象/原始块页按页回收/复用；`finish_sweep` 回收完全空闲 Arena。
- **IC epoch**：major 清扫释放地址后递增 `ic_addr_epoch`（必要时 `ic_epoch` 回绕清空全堆 IC）；年轻代搬迁递增 `ic_young_epoch`。
- **`gc_full` 安全性**：若增量周期进行中，先跑完当前周期，再从空闲态重起一轮完整标记清扫；显式回收必须看到调用点可达性。

### 3.4 根集（GC 扫描什么）

`gc_mark_roots` / 协程遍历扫描：

1. 主协程与 `vm.co`/`prev` 链：每个协程的 `stack[0, stack_top)`、`roots[0, roots_n)`、`open_upvals`、`gen_*`、`may_young` 相关槽；可达协程对象在 `gc_trav_coroutine` 扫描。
2. 全局根：`vm.builtins/modules/prim_types/method_tables/exc_types/reserved[]/...`、`vm.compile_roots`、`vm.err/last_exc/mem_err/not_impl/meta_call_skip/mon/dec_ctx/dec_exc`、小整数/单字符表、`diag_cache_path`、`gc.del_str`、`vm.weak_pending`。
3. `mm::Heap::roots_`（低层 `mm::Root`/`mm::RootScope` 根栈）与 `HeapHooks::trace_extra_roots`。
4. ABI 句柄表（临时 + 持久句柄本身即根；搬迁就地更新 `AbiHandle::v`）。
5. 插件 `T_PLUGIN` 的 `mark` 钩子枚举的脚本值；`aio_post` 队列 payload 由 `pyl_aio_mark_posts` 在标记期枚举。
6. **不扫描**：C 栈、旧 `keep` 表（已删除）、`strtab`（驻留串表）/`co_roots`（协程登记表）不作为强根（未引用的驻留串/协程随 sweep 释放；`co_roots` 通过 `Coroutine::co_roots_idx` 实现 O(1) swap-and-pop 摘除）。挂起协程是非移动老对象，minor 前由 `gc_rescan_coroutines_minor` 显式重扫其栈/roots/`gen_*`（`may_young` 为假只跳过栈扫描，仍扫描生成器槽）；挂起生成器被回收时走终结队列执行 close（注入 `GeneratorExit`、运行 `finally`、异常静默）。
7. **寄存器死槽**：每条语句结束 codegen 对临时寄存器区 `[base, session)` 发 `LOADNIL`（`B=count` 区间清零；`return`/`break`/`continue`/`raise` 与 `Block` 尾部不重复发射），只清分配器水位之上的临时区，不动 locals/外层构造状态；丢弃的对象/生成器最多被钉住一条语句，帧返回整窗释放（回归锁 suite 583）。

### 3.5 写屏障与记忆集

- `gc_barrier(vm, holder, Value v)`（内联快判）：
  - 若 holder 年轻且非 marking → 直接返回（年轻代总被 minor 扫描）；
  - marking 期：Steele 屏障把白色子对象置灰入栈；
  - 非 marking：老年代 holder 写入年轻 child 时，若未置 `OBJ_REMEMBERED` 则置位并登记唯一记忆集 `Heap::remembered_`。
- `gc_barrier_chunk`：按 64 元素块记录脏块，供大容器批量写；`gc_barrier_holder`：整容器结构变更（重排/移位/批量复制）后全块标脏并入记忆集。
- 批量填充判定：`gc_fill_barrier_needed(vm, o)` 返回 `!young(o) || major_marking()`；禁止裸用 `!young` 跳过屏障（已发布年轻容器可能已标黑）。
- 记忆集在 minor 扫描，major 收尾清空 `OBJ_REMEMBERED` 位与记忆集（防止只增不减）；结构边（类 dict/mro、模块 globals、半建对象等）由 minor 前兜底登记覆盖。
- `OBJ_REMEMBERED` 与 `OBJ_FLAG_DIRTY_TRACKED` 位配合脏块跟踪；`gc_barrier` 是唯一写堆引用路径（解释器、native、JIT 均走它）。
- **字符串键与重入**：键静态为 `Str*` 时优先调用不重入字符串键变体 `dict_get_str`/`dict_set_str`/`dict_del_str`/`dict_find_index_str`/`set_add_str`（仅匹配 `str` 键，不调 `__eq__`）；`Dict` 对实例/元组/`frozenset`/`Decimal` 等通用键启用惰性哈希备注区，避免 `rehash` 过程重入脚本。

### 3.6 弱引用、终结器与异常路径

- `OBJ_FINALIZABLE/FINALIZED`：按类 MRO 判定 `__del__`；GC 内核（`collect_minor`/`major_step`/`collect_full`）仅将不可达可终结对象入队 `final_queue_`，**不在 GC 状态机内直接执行用户 `__del__` 回调**；引擎层在 safepoint 处通过 `gc_drain_finalizers_outside_gc`（`phase == Idle` 且在弱回调 drain 之前）统一排空执行；`gc_drain_weak_callbacks` 用 `mm::RootScope` 批量钉住队列并限制 `weak_drain_depth`（防嵌套打穿 C 栈），回调执行期间不再冻结 GC。
- 弱引用：`T_WEAKREF` 标记 `kTypeWeak`；弱槽在原子阶段处理；`weak_pending` 在 `gc_check/gc_full` 入口先 drain（drain 前无回收窗口）。
- 生成器/协程：挂起生成器被回收时走终结队列执行 close（注入 `GeneratorExit`，运行 `finally`，异常静默）。
- 异常安全：`PylThrown` 是 C++ 异常，标准 RAII 析构自动释放局部根/缓冲/守卫；`pyl_land_recover` 按入口水位恢复 `roots_n`/`addr_roots`/`vm.co`/`ci`/栈顶并关闭被抛弃帧的 open upvalue；不存在 `longjmp` 跳过的析构。

### 3.7 地址敏感设施与搬迁

- **IC 与属性缓存**：年轻代搬迁递增 `ic_young_epoch`，清扫释放递增 `ic_addr_epoch`（必要时 `ic_epoch` 回绕清空全堆 IC）；`gc_trav_proto` 只标记 epoch 匹配的 IC 值，陈旧缓存不再作为根。类型属性/描述符缓存按 `type_dict_epoch`/`dunder_epoch` 等代际校验，过期项在遍历/访问时跳过，不标记陈旧值。
- **稳定身份**：`id()`/默认实例哈希/插件 `handle_identity` 使用 `GC::uids` 稳定 uid（跨搬迁不变、死亡后不复用；搬迁/释放先用 `OBJ_FLAG_HAS_UID` 短路）。
- **长期存活容器**：`builtins`/`modules`/模块 globals/`Type.dict`/`method_tables`/`Engine` 根等长期对象通过 `gc_alloc_old`/`pyl_new_dict_old` 直接落老年代，保持裸 `Dict*` 地址稳定；写入路径仍需 `gc_barrier`。
- **监控与驻留表**：`vm.mon` 是根，但 minor 只扫年轻对象/重扫挂起协程，监控对象持有的可搬引用由根/遍历钩子更新；`strtab`（驻留串表）与 `str_pos`（码点位置侧表）不是强根/GC 根，随参照对象存活，死亡对象在 sweep/`gc_note_dead` 时摘除对应条目并归还 `offs`。

---

## 4. 精确根与 Safepoint 协议

### 4.1 根来源

1. **`Coroutine::stack[0, stack_top)`**：解释器寄存器/实参/局部/表达式临时值；`dead_wm` 维护 `[dead_wm, stacksize)` 恒 `VAL_NONE`。
2. **`Coroutine::roots[0, roots_n)`**：`RootScope`/`Root<T>`/`Handle<T>`/`IterGuard` 的显式根槽（`gc_pin` 压入，必要时经 `pyl_realloc_checked` 扩容；`gc_unpin_at` 释放；`RootScope` 用 `roots_n` 水位批量截断，O(1) 批量释放）。根栈属于创建时的协程：`pyl_resume`/内联 resume 切换 `vm.co` 时根区随协程走；跨协程持久值用宿主 `Engine::hold`/插件持久句柄。
3. **地址锚根**：`Root<Value>(RootLocalTag{}, vm, local)` 把 `&局部Value` 挂入 `vm.addr_roots` 侵入链；GC 搬迁就地写回局部变量；`pyl_addr_root_land` 在落点按水位批量摘除被抛弃帧节点。
4. **`mm::Heap::roots_`**：`mm::Root`/`mm::RootScope` 的根栈（低层 GC/弱回调等使用），与 `Coroutine::roots` 是两套独立根栈，均被扫描。
5. **全局根/句柄表/插件 mark/Aio posts**：见 3.4。

### 4.2 栈协议

- **抬升 `stack_raise_top(co, new_top, cleared_from)`**：活窗 `[0, stack_top)` 恒为已初始化值；`[max(old_top, cleared_from), new_top)` 统一清 `VAL_NONE` 后抬升；`[old_top, cleared_from)` 是调用方已写实参区，不清但只抬不降 `dead_wm`。
- **收缩 `stack_shrink_top(co, new_top)`**：`[new_top, old_top)` 清 `VAL_NONE`（槽死亡契约：不清则死值在后续深调用落入根扫描区 → 标记已回收对象 UAF）。
- **扩容 `stack_grow`**：主协程使用 OS 虚拟地址预留按页 commit；非主协程（生成器/async 协程）初始栈走 64 `Value` 堆分配并按需倍增；堆分配栈扩容时通过 `stack_translate` 按偏移修正 `CallInfo.base`/`func` 与本协程私有 `co->open_upvals` 链的 `slot`；`CallInfo` 统一经 `vm.alloc_fn` 分配/释放、地址恒稳（`Frame` 地址经分页 FrameStack 恒稳）。
- `stack_ensure` / `stack_reserve` / `stack_release` 管理容量；APICHECK 校验抬升/收缩/水位契约。

### 4.3 根纪律（两句话模型）

1. **传出去的不归你管**：`pyl_call`/`pyl_pcall`/`pyl_resume` 入口先将函数与全部实参压栈成根，再发生 GC；仅作为实参传出、返回后不再使用的 `Value` 无需设根。注意 `dict_set`/`pyl_hash`/`pyl_strvalue` 等内核原语**不替调用方保活实参**。
2. **要留的放进作用域**：跨重入点仍需使用的旧对象/跨轮值按场景使用 RAII 守卫（第 5 节）。

### 4.4 已删除的旧机制

| 旧机制 | 现行替代 |
|---|---|
| `VM::keep*` / `gc_keep_*` / `keep_mark` / `keep_trim` / `gc_check_tail` / `KeepRelease` | 精确根 `Coroutine::roots` + `RootScope`/`Root<T>`/`IterGuard` + `pyl_gc_poll` |
| 独立指令 `OP_SAFEPOINT` | 重入/分配 handler 尾部 `gc_safepoint_blocked` + 回边 `gc_due` |
| `setjmp`/`longjmp`、`JmpCleanup`、宿主 `CxxGuard` 清理链 | C++ `PylThrown` 异常 + 标准 RAII；落点 `pyl_land_recover` 按水位恢复根/栈 |
| ABI v7 `pin/unpin`、`roots_mark`/`roots_push`/`roots_release` | 插件 `pyl_value` 句柄（v8 起，句柄本身即根；临时/持久句柄 + `handle_retain`/`handle_release`/`handle_retain_slot`） |
| `gc_alloc`/`pyl_new_*` 自动入根 | 未根返回；调用方立即写入 `stack`/`roots`/GC 可见容器 |

- 旧 `.pil`（低于当前 ABI 版本）加载期拒绝，必须按当前头重建；旧 `.plc` 缓存若版本不符会按当前版本规则拒收/重新编译。
- `src/host/pylua_ext.hpp` 的 `CxxGuard` 仅用于插件侧 placement-new 析构守卫，不接入宿主异常/清理链。

---

## 5. C++ RAII 使用规范

> 当前内核所有资源守卫都是**标准 C++ RAII**（析构在正常返回和 `PylThrown` 异常展开时都会执行）。没有 `setjmp/longjmp`，也没有手工清理链；`CxxGuard` 仅存在于插件 C++ 封装 `src/host/pylua_ext.hpp`（placement-new 析构守卫），不是宿主内部机制。

### 5.1 守卫选型总表

| 守卫 | 定义位置 | 作用 | 适用场景 |
| --- | --- | --- | --- |
| `Root<T>` | `src/pyl.h` | 占一个精确根槽（`Coroutine::roots`），析构退回；`value()/set()/rebind()/handle()`；`raw(NoGCGuard)` 取裸指针；`operator->` 仅单表达式代理；不可拷贝 | 单个可搬对象跨重入/GC 的 owning 根（`Root<List>`/`Root<Str>`/`Root<Dict>` 等） |
| `Root<Value>` | `src/pyl.h` | 未定型 `Value` 根；根槽态 `Root(vm, v)` 或地址锚态 `Root(RootLocalTag{}, vm, local)`；`get()/set()/rebind()/dismiss()` | 局部 `Value` 跨 GC/重入；需要直接写回局部变量时用地址锚态 |
| `Handle<T>` | `src/pyl.h` | 只读索引视图，只能由 `Root<T>` 构造；`value()`/`raw(NoGCGuard)`；不可从裸指针构造 | native/宿主函数参数；`root_arg(vm, p)` 把裸指针临时根化后传入 |
| `RootScope` | `src/pyl.h` | 记录 `roots_n` 水位，析构截断回水位（清槽）；`pin(v)`、`slot(v)/set/get`、`keep_nonmoving(T*)`；不可拷贝 | 多值、变长数量、多退出路径、累加器/当前元素；LIFO 作用域 |
| `RootScope::Slot` | `src/pyl.h` | `RootScope` 内的可变根槽下标（`slot(v)` 创建、`set/get` 换值/取值） | 跨轮会替换的根（迭代当前元素、累加器、best/cur）；**不可传出作用域** |
| `IterGuard` | `src/pyl.h` | 同时钉住迭代器与当前元素；`next(Value*)` 每轮刷新元素槽；析构回收两槽 | 迭代同时可能调用 `__next__`/`__eq__`/`__str__` 等重入脚本的循环 |
| `NoGCGuard` | `src/pyl.h` | **解包裸指针的令牌**；Release 为空类，APICHECK 维护 `vm.no_gc_depth` 并在 GC/重入入口断言为 0 | `Root<T>::raw(ng)`/`Handle<T>::raw(ng)` 的短无 GC/无重入窗口；`list_push(vm, Root<List>, v)` 内部使用 |
| `GcPause` | `src/pyl.h` | 构造时 `gc.user_pause++`/`pause_n++`，析构恢复进入前值；禁止自动 GC（`gc_check`/`gc_minor` 直接返回） | 有界批量构造期临时禁自动 GC；**不阻止显式 `gc.collect()`/`gc_full`**；不得用于无界/消费型循环或跨重入 |
| `MoveFreeze` | `src/pyl.h` | 构造 `gc.move_freeze++`，析构递减；minor/full 以 no_move 模式运行（只回收不搬迁） | 复杂 native 算法持裸对象指针/缓冲、不能拆成 Root 时；**GC 仍回收**，活值仍须挂根；作用域须覆盖整个持裸指针区间 |
| `SbGuard` | `src/pyl.h` | 析构 `StrBuf::free_buf(vm)`（幂等） | 局部 `StrBuf` 跨可能抛错/多出口自动释放 |
| `RawBufOwner` | `src/pyl.h` | `char* p` + `VM* vm`；析构 `gc_block_free(vm,p,0)`（vm 非空）或 `free(p)`（vm 空） | 裸缓冲属主（`pyl_read_file`/zip/OS 路径等）；正常出口先释放再置空 `p`（防二次释放） |
| `CallDepthGuard` / `ReentryGuard` | `src/pyl.h` | 维护 `vm.call_depth`/`vm.reentry_depth`，超 512 或 C 栈余量不足抛 `RecursionError`；析构递减 | 调用入口/重入入口（`pyl_call_kw`/`pyl_pcall`/`pyl_resume`/插件桥/dunder/描述符） |
| `NoSwitchGuard` | `src/pyl.h` | 维护当前 `Coroutine::no_switch_depth`；禁止 Fiber 切换/抢占；不隐含禁 GC | 原生回调边界/不可切换窗口 |
| `ExecDepthGuard` / `NativeDepthGuard` | `src/vm/vm_internal.h` | 维护 `gc.exec_depth`/`vm.native_depth` | 解释器执行/原生调用嵌套计数（非根/非资源释放） |
| `mm::Root<T>` / `mm::Handle<T>` / `mm::RootScope` / `mm::NoGCGuard` | `src/mm/gc.h` | 低层 `Heap::roots_` 根栈的 RAII；`mm::RootScope` 用于 GC/弱回调等低层 | **仅 GC/mm 内部**（如 `gc_drain_weak_callbacks`）；普通引擎/native 用 `pyl::Root`/`RootScope` |
| 插件 `pylua::IterGuard` / `TempScope` / `PermHandle` / `DictCursor` / `BufferView` / `SharedView` / `RawBufOwner` / `CxxGuard` / `MallocPtr` / `new_object_protected` / `blocking_call` / `ext_entry` | `src/host/pylua_ext.hpp` | 插件侧辅助：句柄迭代/持久所有权/水位、零拷贝缓冲与共享区视图、字典游标、阻塞卸载、`extern "C"` 异常兜底与 `new_object` 保护 | `.pil` C++ 封装；插件值是句柄（临时/持久），不是 `pyl::Root` |

### 5.2 `Root<T>` / `Handle<T>` 用法

```cpp
// ✅ 根槽持有容器，跨填装/重入保活；每次取裸指针都从根槽重读
Root<List> out(vm, pyl_new_list(vm));
Value elem = make_elem(vm);            // 可能分配/GC
Root<Value> pelem(vm, elem);           // elem 跨下一次入容器/分配保活
{
    NoGCGuard ng(vm);                  // 仅用于这一小段无 GC 的写入
    list_push(vm, out.raw(ng), pelem.get());
}

// ✅ 只读访问：operator-> 每次从根槽重取当前地址（单表达式内使用）
size_t n = out->size;                  // 仅用于单次表达式；不要把 &out->items 保存下来

// ✅ 传给接受 Handle<T> 的 API：root_arg 把裸指针临时根化（覆盖整条调用表达式）
dict_set(vm, root_arg(vm, dict), key, val);

// ✅ 需要保存裸指针时显式出示 NoGCGuard；窗口内不得有 GC/重入
{
    NoGCGuard ng(vm);
    Str *s = rstr.raw(ng);
    // 仅纯计算/无分配/无用户回调；结束后不得把 s 带出窗口
}

// ❌ 错误：裸指针跨重入/GC 保存
List *bad = out.raw(NoGCGuard(vm));    // 临时 NoGCGuard 立即析构（且只证明调用点）
Value x = make_something(vm);          // GC 可能搬迁 out → bad 悬垂
```

约束：

- `Root<T>`/`Handle<T>` 不可拷贝构造/赋值（`Handle` 可拷贝但只是只读视图）；`Handle(T*)` 被删除，必须先有 `Root<T>`。
- `Root<T>::raw(NoGCGuard&&)` 被删除：必须持有具名 `NoGCGuard` 变量，不能传临时对象。
- `Root<T>::operator->` 返回代理，不暴露可落盘的 `T*`；需要保存裸指针时只能 `raw(NoGCGuard)`。
- APICHECK 下 `Root`/`Handle` 校验 `vm.co` 归属（协程切换后使用原槽会 abort）；Release 保持轻量。
- `Root<Value>` 地址锚态析构自动 `addr_root_detach`；`dismiss()` 用于落点已按水位批量作废槽时放弃本根，避免析构误操作陈旧槽。
- `root_arg(vm, T*)` 返回临时 `Root<T>`，生命周期覆盖整条调用表达式；不要把结果存成 `Handle` 跨语句使用（临时 Root 已析构）。

### 5.3 `RootScope` / `Slot` / `IterGuard` 用法

```cpp
// 多值/变长/多出口：作用域析构按水位批量释放
RootScope scope(vm);
RootScope::Slot it = scope.slot(pyl_getiter(vm, ARG(1)));
RootScope::Slot cur = scope.slot(VAL_NONE);
RootScope::Slot best = scope.slot(VAL_NONE);
Root<List> out(vm, pyl_new_list(vm));
Value v = VAL_NONE;
for (int i = 0;; i++) {
    if ((i & 1023) == 0) pyl_gc_poll(vm);       // 长循环显式安全点
    if (!pyl_iternext(vm, scope.get(it), &v)) break;
    scope.set(cur, v);                          // 当前元素换值不换槽
    Value carg = scope.get(cur);
    Value r = pyl_call(vm, pred, &carg, 1);     // 实参在入口压栈成根
    if (pyl_truthy(vm, r)) {
        list_push(vm, out, scope.get(cur));     // 入容器后由 out 可达
        scope.set(best, scope.get(cur));
    }
}

// 迭代 + 构建结果：IterGuard 同时钉住迭代器与当前元素
IterGuard ig(vm, src);
Value item = VAL_NONE;
while (ig.next(&item)) {                        // 每轮刷新当前元素根槽
    // item 跨后续可能重入调用仍安全（ig 持有当前元素根）
    list_push(vm, out, ig.pelem.get());
}
```

约束：

- `RootScope` 必须**后建先毁**（LIFO），禁止拷贝，禁止把 `RootScope::Slot` 传出作用域/跨函数保存；`set(slot, v)` 换值不换槽，`slot` 本身不可作为长期句柄。
- `RootScope::keep_nonmoving(T*)` 仅接受结构性非移动类型（`Type`/`Proto`/`Module`/`Coroutine`/`Shape`/`PluginObj` 等），返回原指针；可搬类型没有重载（误用编译失败）。非移动对象仍会被回收，必须由该根保持可达。
- 长循环：每轮值写入 `Slot` 或在入容器后丢弃，每 N 次迭代 `pyl_gc_poll(vm)`；跨轮保留值放外层 `RootScope`/`Root`；不要用未挂根的 C++ 局部 `Value` 接收跨轮对象。
- `IterGuard` 构造即 `pyl_getiter`（可能失败/抛异常）；`next()` 内 `pyl_iternext` 可重入脚本；析构释放两槽。

### 5.4 `NoGCGuard` / `GcPause` / `MoveFreeze` / `NoSwitchGuard` 的区别

| 守卫 | 阻止 GC？ | 阻止搬迁？ | 阻止 Fiber 切换？ | 用途 |
| --- | --- | --- | --- | --- |
| `NoGCGuard` | 仅 APICHECK 断言（Release 为空类） | 否 | 否 | 标记“此处解包裸指针，窗口内无 GC/重入”；不是语义上的禁 GC |
| `GcPause` | 阻止自动 GC（`gc_check`/`gc_minor` 跳过）；**不阻止显式 `gc_full`/`gc.collect`** | 否 | 否 | 有界批量构造期临时禁自动 GC；不得跨重入/无界循环 |
| `MoveFreeze` | 否（仍回收） | 是（minor/full no_move，不搬迁） | 否 | 持裸对象指针/缓冲的复杂 native 算法；活值仍需挂根 |
| `NoSwitchGuard` | 否 | 否 | 是 | 原生回调/不可切换窗口；与 GC 无关 |

```cpp
// GcPause：有界批量构造，期间不跑自动 GC（但不要在其中调用脚本/用户代码）
{
    GcPause pause(vm);
    // 批量构造一批对象；活值仍需挂根/入容器；结束后自动恢复 user_pause/pause_n
}

// MoveFreeze：算法持裸指针/外置缓冲，禁止 minor 搬迁（GC 仍会回收未根对象）
{
    MoveFreeze mf(vm);
    // 必须覆盖整个持裸指针区间；内部所有活值仍须 Root/RootScope 保活
    // 不要全局/长时间持有：no_move minor 退化为 mark-sweep，吞吐与碎片更差
}
```

### 5.5 `SbGuard` / `RawBufOwner` / 插件辅助

```cpp
// StrBuf：构造即登记析构释放；正常 finish 后 p 清空，free_buf 幂等
StrBuf sb;
sb.init();
SbGuard gsb(vm, sb);
sb.put(vm, "hello", 5);
Str *s = sb.finish(vm);        // 产出 Str（未根！需立即写入根槽/栈/容器）

// RawBufOwner：裸缓冲属主（vm 非空走 gc_block_free；vm 空走 free）
RawBufOwner bo;
bo.vm = &vm;
bo.p = (char *)gc_block_alloc(vm, n);
if (!bo.p) pyl_error(vm, EXC_MEMORY, "out of memory");
// ... 使用/构造 Str 等可能抛错的操作 ...
gc_block_free(vm, bo.p, 0);
bo.p = nullptr;                // 正常出口：先释放再置空，析构不再二次释放
```

插件侧（`src/host/pylua_ext.hpp`）提供：

- `pylua::IterGuard`：基于 `temp_mark/temp_release` 的句柄迭代守卫（逐轮释放临时句柄，返回前需 `handle_retain` 持久化）；
- `pylua::RawBufOwner` / `MallocPtr<T>` / `realloc_owned`：malloc 属主；
- `pylua::CxxGuard<T>`：**placement-new 对象的析构守卫**（不是宿主清理链，也不管理 VM 根）；
- `pylua::new_object_protected`：受保护创建插件对象并把 self 所有权移交宿主（失败时 owner 仍持有 self）。

插件 ABI 值是**句柄**（立即数或 per-VM 句柄表槽）：临时句柄属于当前 native/插件调用帧，返回/落点截断；跨调用保存用 `handle_retain`/`handle_retain_slot` 升级持久句柄，结束 `handle_release`；句柄本身即根，搬迁时就地更新；代际位防 ABA。不要把 `pyl::Root`/`Coroutine::roots` 与插件句柄混用。

---

## 6. 如何避免悬垂指针（硬性要求）

### 6.1 哪些指针会失效

| 指针/数据 | 是否可搬/可变 | 何时失效 |
| --- | --- | --- |
| 可搬 `GCObject*`（`List*`/`Dict*`/`Str*`/`Bytes*`/`Instance*`/`Function*`/`Tuple*`/`Array*`/`ByteArray*` 等） | 可搬 | minor 复制/晋升后旧地址变成 `T_FORWARD` 转发条目；对象被回收后地址可复用 |
| `Str::data`、`List::items`、`Dict::entries/index`、`Instance::slots`、`ByteArray::data`、`Array` 外置数据 | 可搬对象/可重分配缓冲 | 所属对象搬迁/回收；容器扩容/重排/删除后旧缓冲被释放或替换 |
| `Frame*`/`ci->base`/`Value*` 栈槽 | 栈可增长平移；`ci` 稳定但 `base` 可随 `stack_grow` 变 | 跨 `pyl_call`/重入/GC/`VM_BREAK` 后旧 `base`/裸槽指针失效；用 `ci`/`dst` 槽下标重取 |
| 非移动对象 `GCObject*`（`Type*`/`Proto*`/`Module*`/`Shape*`/`Coroutine*`/`PluginObj*` 等） | 地址稳定 | **未挂根仍会被 GC 回收**；不能因“非移动”就裸存不根 |
| `T_FORWARD` 旧副本 | 转发条目 | 只能用于解析新地址；不得当原对象读字段 |
| `MemView` 数据指针 | 外部缓冲 | owner 被回收或视图 `release()` 后失效；`exports>0` 期间 owner 禁止改长度 |
| `RootScope::Slot` / `Handle` 根槽 | 槽随作用域/协程 | `RootScope` 析构后槽失效；协程切换后原槽归属变化（APICHECK abort） |
| ABI 临时句柄 | 帧内句柄槽 | 调用返回/落点截断后失效；跨调用需持久句柄 |
| `thread_shared` region/共享区指针 | 进程级 malloc | 最后一个句柄/名字引用释放后 region 释放；跨 VM 只能传 id/name |

### 6.2 避免悬垂指针的规则

1. **默认持有 `Value` 或 `Root<T>`/`Handle<T>`，不持有裸 `GCObject*`**：
   - 跨任何可能分配/GC/重入/调用脚本的语句，活值放 `Root<T>`/`Root<Value>`/`RootScope::Slot`/`IterGuard`/ABI 句柄。
   - 每次使用从根槽取当前值：`root.get()`/`root.value()`/`root.raw(ng)`；不要缓存 `T*` 到下一次重入之后。
2. **不跨重入点缓存派生指针**：`Str::data`、`List::items`、`Dict::entries/index`、`Instance::slots`、`ByteArray::data`、`Array` 数据、`Value* base` 一律不跨 `pyl_call`/`pyl_pcall`/`pyl_hash`/`pyl_eq`/`pyl_strvalue`/`dict_set`/`pyl_import_module`/`pyl_resume` 等可能重入的调用保存。需要时在短 `NoGCGuard` 窗口内使用，或重新从根槽取。
3. **跨重入后重取帧/栈**：`pyl_call`/`pyl_pcall` 可能 `stack_grow`/切换协程/重入 `pylV_execute`；写回结果用 `Frame`/`dst` 槽下标或 `VM_BREAK` 重取 `ci/base/proto`，不要保存 `Value* base` 跨调用。
4. **不跨 safepoint 持有未根对象**：`gc_alloc`/`pyl_new_*` 返回值在写入栈/根槽/GC 可见容器前不得进入下一个 safepoint；`_tmp` 不改变这一点。
5. **构造窗不留半建对象**：`gc_alloc_nozero` 必须在下一次分配/重入前写全 GC 可见字段；半建对象字段先清零/置 `VAL_NONE`；构造期不调用用户代码（不重入、不 GC）；`gc_alloc` 默认清零但不依赖它作为唯一初始化。
6. **使用 `NoGCGuard` 只做短窗口**：`NoGCGuard` 内禁止分配、调用脚本/用户回调、可能 GC 的原生 API（APICHECK 会在 `gc_assert_allowed` 断言）；它不阻止 Fiber 切换（需要时叠加 `NoSwitchGuard`）；Release 下是空类，靠静态门禁与代码审查保证不误用。
7. **`MoveFreeze` 不是“免根”**：它只禁止搬迁，GC 仍回收未根对象；持裸指针的算法仍需把活对象挂根；不要长时间/全局持有，避免 no_move minor 退化与碎片。
8. **`GcPause` 不是万能保护**：只阻止自动 GC（`gc_check`/`gc_minor`），不阻止显式 `gc.collect()`/`gc_full`；只能用于有界批量构造，严禁跨重入/无界循环/调用脚本；析构恢复进入前 `user_pause`/`pause_n`。
9. **注意 `RootScope` 生命周期/协程归属**：`RootScope`/`Root<T>` 后建先毁；`Slot` 不传出作用域；`RootScope` 属于创建时的 `Coroutine`，跨 `pyl_resume`/Fiber 切换不能沿用原槽；跨协程持久值用宿主 `Engine::hold`/插件持久句柄。
10. **内存视图/导出**：`memoryview(bytearray/array)` 存活期间（`exports>0`）禁止改变长度/重分配；视图 owner 保活基对象；`release()` 后不得再访问视图数据；不要跨 `release()`/GC 保存 `MemView.data`。
11. **非移动 ≠ 不回收**：`Type`/`Proto`/`Shape`/`Module`/`Coroutine` 等虽不搬，但仍须由根/全局/容器保持可达；`gc_alloc_old` 也需挂根。
12. **插件句柄**：跨调用保存 `pyl_value` 必须 `handle_retain*` 升级持久句柄；临时句柄不得带出当前调用帧；`handle_release` 配对；不要混用宿主 `Root` 与插件句柄表。
13. **跨线程边界**：不跨 VM 传 `GCObject*`/`Root`/`Handle`/`MemView`；跨线程用 `threads.channel`（serialize v4 拷贝）或 `thread_shared` 的 id/name（仅原生字节/标量/同步对象）；`thread_shared` region 生命周期由引用计数/`unlink` 管理。
14. **JIT/解释器写屏障**：任何写堆引用的路径都必须走 `gc_barrier`/`gc_barrier_chunk`/`gc_barrier_holder`（JIT 经 `pyl_jit_write_barrier_chunk`）；不要绕过屏障把指针写入老年代容器/实例槽（会漏标/丢年轻对象）。
15. **UID/IC 地址键**：对象搬迁后地址变化，但 `uid` 侧表更新、IC 地址 epoch 递增使旧地址键失效；不要自己缓存对象地址做长期键；需要稳定身份用 `id()`/uid。

### 6.3 静态门禁与动态验证

**静态门禁（`./build.sh check`）**：

| 工具 | 覆盖 |
| --- | --- |
| `tools/trav_check.py` | R1–R25：GC 遍历覆盖、`_tmp` 构造窗、`StrBuf` 登记、OP 体裸 `base` 写、`pyl_new_tuple`、摘根后使用、半建窗清字段、指针置空、冗余 pin、未用 `_str` 变体、裸 pin 白名单、只传不留、调用入口前序、native `nargs`、异常落点恢复、重入闭包、`T_STR` 分配门禁（R25）等 |
| `tools/reentry_ptr_check.py` | 重入/裸指针纪律（跨重入缓存裸指针检查） |
| `tools/safepoint_check.py` | `gc_check(` 只允许出现在 `src/core/gc.cpp`；`gc_safepoint(` 只允许出现在 `gc.cpp`/`vm.cpp`；`pyl_gc_poll(` 允许任意 native/host 代码 |
| `tools/check_ptr_hygiene.py` | 指针悬垂/重分配/判空 |
| `tools/r16_r17_controls.py` / `tools/r26_barrier_controls.py` | 门禁阳性/阴性对照、屏障控制 |
| `tools/reentry_map.py` | 基于调用图闭包判定函数是否可能重入脚本（`--why <fn>`）；键恒为 `Str*` 的字典/集合操作优先使用 `dict_*_str`/`set_add_str` 等不重入变体（R15） |

**动态验证**（以当前源码实际读取的开关为准）：

- `PYLUA_GC_STRESS=1`：每个安全点完整回收（major）；`PYLUA_GC_STRESS_MINOR=1`：每安全点年轻代搬迁/回收（不触发 major），覆盖挂起 Fiber × 搬迁组合。
- `PYLUA_GC_MOVE_CHECK=1` / `PYLUA_GC_FORCE_MOVE=1`：APICHECK 陈旧指针检查/强制搬迁；`PYLUA_GC_VERIFY_BARRIERS=1`：minor 收尾后全老扫描校验写屏障（O(老年代) 开销，违例 abort）。
- `./build.sh apicheck`：`NoGCGuard` 深度、根水位/LIFO、栈协议、协程归属、GC 不变式断言。
- `PYLUA_ALLOC_FAIL_NTH` / `PYLUA_ALLOC_FAIL_HARD`：按 `alloc_fn` 调用次数注入 OOM；年轻代对象从 chunk 切、池内块按页取，都不逐个经过 `alloc_fn`，内联小对象更不计；要让脚本走到第 N 次分配，循环体需分配超过池上限的外置块或开启 `pool_off`（见 §1.5/§2.1）。
- `PYLUA_CRASH_DUMP`：崩溃小型转储；`build/tests`、`tests/suite` 全量回归。
- 说明：历史文档中的 `PYLUA_GC_POISON` / `PYLUA_GC_GUARD` 在当前源码中已无 `getenv` 读取（旧 `stack_poison_old` 为空函数/已退役）；不要依赖它们做当前门禁。

### 6.4 常见错误速查

| 错误 | 后果 | 修正 |
| --- | --- | --- |
| `Str* s = ...; pyl_call(...); s->data` | minor 搬迁/回收 → UAF/脏读 | `Root<Str>`/`Root<Value>` 并在调用后重取 |
| `Value* base = ci->base; ... call/alloc ...; base[A]` | `stack_grow`/重入平移栈 | 用 `ci`/`dst` 槽写回，重取 `ci->base` |
| 分配后未挂根就继续分配 | 对象在下一 safepoint 被回收 | 立即写栈/`Root`/容器 |
| `NoGCGuard` 内调用 `pyl_call`/`pyl_hash`/分配 | APICHECK abort；Release 下可能 UAF | 退出 `NoGCGuard` 后调用；用 `RootScope` |
| `GcPause` 内调用脚本/显式 `gc.collect` | 显式 full 仍回收；重入破坏假设 | `GcPause` 仅纯 C++ 有界构造；不要跨重入 |
| `MoveFreeze` 内对象未挂根 | GC 仍回收未根对象 | 活值仍 `Root`/`RootScope` |
| 跨 `RootScope` 析构保存 `Slot`/`Handle` | 根槽被截断/复用 | 作用域内使用；跨作用域用持久根/`Engine::hold` |
| 把裸 `GCObject*` 存进全局 C++ 容器跨 GC | 地址失效/对象回收 | 存 `Value`/`Root`/`Handle`，或 `Engine::hold`/插件持久句柄 |
| 绕过 `gc_barrier` 写老年代容器/槽 | 漏标年轻子对象 → 被回收 UAF | 统一走 `gc_barrier`/`gc_barrier_chunk`/`gc_barrier_holder` |
| 把 `MemView.data`/容器 `items` 跨扩容/重入保存 | 缓冲 realloc/对象搬迁 → 悬垂 | 不缓存派生指针；需要时重新取/短 `NoGCGuard` |
| 认为 `gc_alloc_old`/非移动对象无需根 | 未根仍被回收 | 一律挂根/入可见容器 |
| 在插件中保存临时 `pyl_value` | 帧结束句柄失效 | `handle_retain` 持久句柄 + `handle_release` |

---

## 7. 生命周期与销毁

- **对象生命周期**：分配（未根）→ 写入栈/根/容器（可达）→ minor 复制/晋升或 major 保留 → 不可达后在 sweep 释放（执行 `free` 钩子释放裸载荷、`gc_note_dead` 清 uid/驻留表/str 侧表）→ 地址可复用。
- **根/守卫生命周期**：`Root<T>`/`Root<Value>`/`RootScope`/`IterGuard` 构造即占槽，析构/异常展开释放；`RootScope` 按水位批量截断；地址锚根析构摘链，异常落点按 `addr_root_n` 水位兜底摘除。
- **`vm_destroy` 顺序**（`rt_lifecycle.cpp`）：`STOPPING`（threads note → executor destroy → aio destroy）→ `CANCELLING`（script_dir/weak_pending/prof/zip/mon）→ `DRAINING`（blocking destroy → VM 自有块缓冲 → `gc_free_all` → `gc_heap_destroy` → fiber green/event/fiber_ctx）→ `DESTROYING`（插件状态/类型缓存/ABI 句柄/main 栈/strtab/co_roots/memviews/帧页）→ `STOPPED` → `free(VM)`。
  - 关键顺序：`T_PLUGIN` free 钩子随 `gc_free_all` 执行，插件私有状态 `pyl_vm_state_destroy` 在其**之后**（free 钩子需状态仍有效）；`aio_destroy` 在事件/插件销毁前并先置 `closed`；VM 自有块缓冲先于 `gc_heap_destroy` 释放（池内块不能再按地址归还）；`gc_free_all` 先清 str 侧表再销毁对象。
- **进程退出**：`pyl_threads_shutdown(true)` 停止/join 非守护线程、detach 守护线程、停止 VM 池；子 VM `vm_destroy` 独立释放各自 Heap/根/插件状态。

---

## 8. 性能优化方向（内存/GC 相关）

1. **减少分配与拷贝**：对象内联容量（List/Instance/ByteArray 由 `h.size` 推出，默认 5 槽/36B）、小容器 `pyl_new_list_n` 单次分配、`StrBuf` 尺寸类对齐、复用临时缓冲、避免在热循环中构造临时容器/字符串；大块数据走 `memoryview`/`thread_shared`。
2. **降低 GC 扫描/停顿**：`ListStrat` INT48/DOUBLE 跳过标量扫描；语句边界 `LOADNIL` 清临时寄存器死槽；`stack_shrink_top` 清死槽；`Coroutine.may_young` 跳扫无幼年引用的挂起协程；`strtab`/`co_roots` 非强根；弱回调/终结器批量 drain；大对象页复用。
3. **GC 参数调优（软设置，见 [GC配置](GC配置.md)）**：`gc.set_young`/`set_young_fill`/`set_threshold(minor%, stepmul%)`/`set_old_limit`/`set_major_threshold` 与 `PYLUA_GC_*`；用 `gc.stats()` 观察 `minor_pause_ns_*`/`major_step_ns_*`/`gc_pause_pct`/`alloc_bytes_total`/`reclaim_bytes_total`/`copy_bytes_total`/`promote_bytes_total`/`objects`/`old_bytes`/`payload_bytes`，按停顿/吞吐目标调整。
4. **减少写屏障成本**：批量填充后 `gc_barrier_holder` 一次标脏；避免大量老→幼边；容器/实例结构尽量不可变或批量构建后发布；`gc_fill_barrier_needed` 正确判定 marking/old；JIT 写屏障桩按块。
5. **减少搬迁/碎片**：不要全局 `MoveFreeze`；长寿命且需稳定裸指针的对象考虑 `gc_alloc_old`/非移动类型（仍需根）；短命小对象留在 Immix；避免大量大对象反复分配（大页复用池）；major 收尾回收空 Arena。
6. **减少根操作**：`RootScope` 水位批量管理优于逐个 `gc_pin`/`gc_unpin`；`Root<Value>` 地址锚态直接写回局部变量；避免长循环逐轮泄漏临时句柄（插件 `IterGuard` 每轮 `temp_release`）。
7. **字符串/容器快路径**：`Str` ASCII 标志 + 码点长度槽 + 可选侧表；`Dict` 字符串键 `_str` 变体/IC/SwissTable；`List` 同质策略；`StrBuf` 块分配；`bytes`/`memoryview` 导出计数；`SIMD` 批量扫描（见 [SIMD 文档](子模块/simd向量库性能优化使用说明与示例.md)）。
8. **分配器**：release 默认 mimalloc；自定义 `alloc_fn` 场景注意 `pool_off`/年轻代硬禁用；避免跨堆释放（CRT/插件 DLL 边界）。
9. **验证优先**：任何内存/GC 优化必须通过 `APICHECK`、`PYLUA_GC_STRESS`（含 `PYLUA_GC_STRESS_MINOR`）、`PYLUA_GC_MOVE_CHECK`/`FORCE_MOVE`、`PYLUA_GC_VERIFY_BARRIERS`、`tests`/`suite` 与 `build.sh check`；性能收益用 `gc.stats()`/benchmark 量化，不能以削弱根纪律换速度。

---

## 9. 参考与索引

- 源码：
  - `src/pyl.h`：`Value`、`GCObject`、`GC` 配置/状态、`RawBufOwner`、`SbGuard`、`RootScope`、`NoGCGuard`、`Root<T>`、`Root<Value>`（地址锚）、`Handle<T>`、`IterGuard`、`GcPause`、`MoveFreeze`、`CallDepthGuard`/`ReentryGuard`/`NoSwitchGuard`、`gc_pin/gc_unpin`、`gc_barrier*`、`gc_safepoint/pyl_gc_poll`。
  - `src/core/gc.cpp`：GC façade、类型注册/可搬判定、分配/OOM、`gc_minor/gc_full/gc_check`、根扫描、写屏障、终结/弱回调、`gc_block_*`、`gc_free_all`。
  - `src/mm/gc.h/.cpp`、`immix.cpp`、`old_space.cpp`、`roots.h/.cpp`：`Heap`、Immix、OldSpace、原始块页、增量 major、`mm::Root`/`RootScope`。
  - `src/core/string.cpp`、`obj_containers.cpp`、`obj_memview.cpp`：`Str`/容器/`MemView` 分配与导出保护。
  - `src/vm/vm_coro.cpp`、`vm_call.cpp`、`vm_exec.cpp`：栈协议、`pyl_call_status`/`pyl_land_recover`、根水位、`VM_BREAK`。
  - `src/host/pylua_ext.hpp`、`pylua_ext.h`、`pylua_api.h`：插件句柄/辅助守卫/宿主 API。
- 文档：
  - [GC配置](GC配置.md) · [VM整体架构与程序流程](VM整体架构与程序流程.md) · [编码规范](编码规范.md) · [c++与pyl的互操作规范](c++与pyl的互操作规范.md) · [插件开发](插件开发.md)
  - [str 字符串系统设计和使用说明](str字符串系统设计和使用说明.md) · [mimalloc 使用说明](子模块/mimalloc使用说明.md) · [悬垂指针，契约层约束](悬垂指针，契约层约束.md)
- 测试/门禁：`build/tests`、`tests/suite/`（GC/根/Fiber/thread_shared/JIT/SIMD 等）、`./build.sh apicheck`、`./build.sh check`、`PYLUA_GC_STRESS=1`、`PYLUA_GC_STRESS_MINOR=1`、`PYLUA_GC_MOVE_CHECK=1`、`PYLUA_GC_VERIFY_BARRIERS=1`、`PYLUA_ALLOC_FAIL_NTH`。

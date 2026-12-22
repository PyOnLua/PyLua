# `GCObject` 8 字节头与 `Str` 码点长度槽设计

- 日期：2026-12-22
- 状态：**已实施并提交**（代码提交 `7ad08e0b`，2026-12-22；阶段 A/B/C 合并为一次提交，与设计稿的差异与门禁数据见 §10）。**§2.3 的 `OBJ_FLAG_STR_CPLEN` 存在标志未采用**（用户裁定：不加标志位，非 ASCII 即带槽）；**§2.2 的“转发地址存负载首字”在实施当日被用户改为“指针类型 tag + 头内 56 位 Next 指针”**（见 §2.2 开头的实施裁定）。
- 基线：分支 `fiber`，HEAD `51d705f7`
- 范围：`GCObject` 头从 16 字节缩到 8 字节；搬迁转发地址改存旧副本（设计稿为负载首字，实施时改为指针类型 tag + 头内 56 位 Next 指针）；`Str` 的非 ASCII 串尾部增加码点长度槽
- 相关文档：[内存管理](内存管理.md)、[移动式分代GC_2026-12-06](移动式分代GC_2026-12-06.md)、[str侧表优化设计_2026-12-10](str侧表优化设计_2026-12-10.md)、[精确根与safepoint](精确根与safepoint.md)

---

## 1. 背景与目标

### 1.1 现状

对象头（`src/mm/value.h:85-103`）：

```cpp
struct GCObject {
    GCObject *next;  // 偏移 0：对象链 / GC 转发地址
    uint32_t  size;  // 偏移 8：对象总字节数（含头）
    uint8_t   tt;    // 偏移 12
    uint8_t   flags; // 偏移 13（已用到 0x08，高 4 位空闲）
    uint16_t  marked;// 偏移 14（16 位全部分配）
};
```

- `next` 的全部用途是搬迁转发地址，没有“对象链”用途。全仓只有 13 处访问：
  - 写入 2 处：`src/mm/gc.cpp:747`、`:784`（`obj->next = dst`）。
  - 读取 6 处：`src/mm/gc.cpp:584`、`:613`、`:678`、`:1148`；`src/core/gc.cpp:1394`、`:1445`。都先判 `OBJ_FORWARDED`。
  - 清零 5 处：分配时 `src/mm/immix.cpp:508`、`src/mm/old_space.cpp:440`、`:457`；搬迁后 `src/mm/gc.cpp:714`、`:771`。
  - 没有撤销转发的路径：空间不够时在复制前原地钉住（`src/mm/gc.cpp:704-710`）。
- `Str`（`src/pyl.h:292-297`）：`GCObject h + uint32_t hash + uint32_t len`，24 字节。`len` 是 UTF-8 字节长度；分配大小恒为 `sizeof(Str) + n + 1`，`+1` 是 NUL 终止符（插件 ABI 依赖）。
- 非 ASCII 串没有码点长度缓存：`len(s)` 走 `str_cplen_slow` 全串解码（`src/core/obj_primitives.cpp:84-106`）。码点位置侧表是显式 opt-in，切片等操作的结果不带。
- 分配按 16 字节对齐（`kObjectAlign`，`src/mm/mm_config.h:60`），最小 16 字节；老年代 256 字节以内也是 16 字节一档（`src/mm/old_space.cpp:24-26`）。

### 1.2 目标

1. 对象头 16 → 8 字节，所有对象省内存。
2. 去掉专用的转发地址字段。
3. 非 ASCII `str` 的码点长度 O(1) 可得，GC 搬迁后仍然有效。

### 1.3 非目标

- 不改 UTF-8 表示，不改 NaN-boxing 的 `Value`。
- 不改 GC 算法（Immix、分代、增量 major）。
- 不新增 `TypeTag`，不改 `.plc` 格式与 VM 版本。（实施后：`T_FORWARD` 是类型表之外的指针类型 tag，不占 `TypeTag` 编号；`.plc` 与 VM 版本均未变。）
- 不替代码点位置侧表：下标 → 字节偏移仍然需要 `offs`，本设计只解决“码点个数”。

---

## 2. 设计

### 2.1 新的对象头

```cpp
struct GCObject {
    uint8_t  tt;     // 偏移 0：类型 id（TypeTag）
    uint8_t  flags;  // 偏移 1：独立对象标志位
    uint16_t marked; // 偏移 2：三色/年龄/驻留/转发/epoch 位
    uint32_t size;   // 偏移 4：对象总字节数（含 8 B 头）
};
```

- `marked` 与 `flags` 的位布局不变（位 11 `OBJ_FORWARDED` 随 §2.2 的实施裁定退役、恒 0）。
- 断言改为 `sizeof(GCObject) == 8`，`tt`/`flags`/`marked`/`size` 的偏移分别是 0/1/2/4（替换 `src/mm/value.h:101-103`）。
- `alignof(GCObject)` 从 8 降为 4。对象本身仍 16 字节对齐，负载从偏移 8 开始，保持 8 字节对齐。已核查：GC 对象类型上没有 `alignas` 声明，`src` 下没有 `_mm_load_si128`/`_mm256_load_si256` 这类对齐加载，缩头不破坏现有假设。
- 头之后紧跟负载的结构体（`Str`、`Bytes` 等）随编译自动前移 8 字节。全仓对头大小的引用都是符号写法（`sizeof(GCObject)` 共 23 行，`memset` 清负载、分配下限、APICHECK 校验），没有硬编码的偏移。

### 2.2 转发地址：存旧副本的负载首字

> **实施裁定（2026-12-22，用户指定）：转发地址改存对象头本身。** `TypeTag` 之外新增一个**指针类型 tag** `T_FORWARD`（0xFF，不在 `[0, T_COUNT)` 内、不进类型表）：搬迁后旧副本的整个 8 字节头改写为一条**转发条目**——`tt = T_FORWARD`，`tt` 之后的 56 位（偏移 1..7，小端逐字节）是 **Next 指针**（新副本地址）。`hb_set_forward`/`hb_is_forwarded`/`hb_get_forward` 的接口不变，判定从 `marked & OBJ_FORWARDED` 变为 `tt == T_FORWARD`；`OBJ_FORWARDED` 位（位 11）退役保留。
> 代价是本节下面列出的 5 处读取点必须**改为先判 `tt`**（已全部改完：`mark_value`/`mark_object_slot`/`evacuate`/`try_pin_conservative`/`process_weak_slots`/`propagate`/`trace_object`/`finalizer_scan_cb`/`filter_remembered`/`verify_barriers`、`ImmixSpace::sweep`、引擎 `gc_free_memview`/`gc_before_sweep`），并且旧副本的 `size` 随头一起失效——改为在搬迁时经 `ImmixSpace::note_forwarded(size)` 先从年轻代账上扣除，sweep 对转发条目只清分配位。收益是旧副本的负载首字不再被占用，头字段语义单一（“不是对象就是指针”）。下文保留负载首字方案的分析作为背景；现行实现以本段为准。
>
> 同日另一个独立缺陷（缩头引入）：老年代小页空闲链的链指针原先存**槽首 4 字节**，缩头后那里是 `tt/flags/marked`——清扫回收的槽位被残留引用读到时 `tt` 变成链下标、OLD 位丢失，minor 把已释放槽当年轻对象压灰并按垃圾 `tt` 遍历（`400_numovf_th` 并行负载下偶发崩在 `gc_trav_coroutine`）。链指针已改存槽内偏移 8（`old_free_link`），头字段保持完整。

**存法。** 已转发的旧副本在偏移 `sizeof(GCObject)`（缩头后为 8）处存新地址，头本身完全不动。检测仍然是 `marked` 的 `OBJ_FORWARDED` 位。

```cpp
// src/mm/object.h
// 前置条件：obj->marked & OBJ_FORWARDED，且 obj 是旧副本。
inline void hb_set_forward(GCObject *obj, GCObject *dst) noexcept {
    std::memcpy(reinterpret_cast<char *>(obj) + sizeof(GCObject), &dst, sizeof(dst));
}
inline GCObject *hb_get_forward(const GCObject *obj) noexcept {
    GCObject *dst;
    std::memcpy(&dst, reinterpret_cast<const char *>(obj) + sizeof(GCObject), sizeof(dst));
    return dst;
}
```

**为什么一定在分配范围内。** 三个分配入口都先把大小补到 `sizeof(GCObject)` 再按 16 对齐（`src/mm/immix.cpp:525-529`、`:645-649`，`src/mm/old_space.cpp:406-410`），所以每个对象至少 16 字节，偏移 8–15 一定是它自己的负载或填充。搬迁源只会是年轻代对象，老年代只作目的地。

**为什么不覆盖头。** “`tt` 改成指针类型、其余 56 位放地址”的做法会让旧副本的 `marked`/`flags`/`size` 变成地址字节，而现有 GC 在判转发之前就读这些字段：

- `mark_value`：先 `hb_is_old(obj)`（`src/mm/gc.cpp:575`），后判转发（`:583`）。地址字节的 bit 4 有一半概率是 1，对象会被当成老年代直接返回，引用槽不改写，清扫后悬垂。
- `mark_object_slot`：同样的顺序（`:604` → `:612`）。
- `evacuate`：先读 `PINNED` 和 `FIXED`（`:673`），后判转发（`:677`）。
- `try_pin_conservative`（`:651-656`）：直接 `marked |= PINNED`，不判转发，会改坏地址位。
- sweep：对已转发的旧副本读 `obj->size` 扣账（`src/mm/immix.cpp:849-850`）。

负载首字的方案下，旧副本的头保持有效，这些读取点一行都不用改。其余只读 `marked` 的转发判定点（`propagate` `:860`、`filter_remembered` `:1017`、`verify_barriers` `:1044`、`finalizer_scan_cb` `:1073`）也不受影响。

**调用顺序。** 写转发地址必须在 `relocate_fixup` 和 `on_object_moved` 之后，这两个钩子会读旧副本的负载。现有顺序已满足（`src/mm/gc.cpp:741-747`、`:778-784`）。

**改动点。**

| 位置 | 现在 | 改为 |
|---|---|---|
| `src/mm/gc.cpp:747`、`:784` | `obj->next = dst` | `hb_set_forward(obj, dst)` |
| `src/mm/gc.cpp:714`、`:771`；`src/mm/immix.cpp:508`；`src/mm/old_space.cpp:440`、`:457` | `…->next = nullptr` | 删除 |
| `src/mm/gc.cpp:584`、`:1148` | `v_ptrv(obj->next)` | `v_ptrv(hb_get_forward(obj))` |
| `src/mm/gc.cpp:613`、`:678`；`src/core/gc.cpp:1394`、`:1445` | `static_cast<GCObject *>(…->next)` | `hb_get_forward(…)` |
| `src/mm/gc.cpp:634-657` `try_pin_conservative` | 不判转发 | 命中的对象已转发时，先取新地址再钉住和标记 |

最后一项是加固，不是纠错。保守扫描是 minor 的第 1 步（`src/mm/gc.cpp:1449-1454`），早于任何搬迁，今天走不到这条路径；`propagate` 也会跳过已转发的灰对象（`:860`）。加上之后，这条路径不再依赖“扫描先于搬迁”的顺序，也不会把旧副本所在的行标成 LIVE。

删除 `next` 成员后，漏改的访问点全部编译失败，不需要额外的 grep 门禁。

### 2.3 `Str` 的码点长度槽

**布局。** `Str` 结构体不变，仍是 `h + hash + len`，随头缩到 16 字节，`data` 从偏移 16 开始。变化在分配大小：

| 串 | 分配大小 | 槽 |
|---|---|---|
| ASCII | `sizeof(Str) + n + 1` | 无，码点数就是 `len` |
| 非 ASCII | `sizeof(Str) + n + 1 + 4` | `data[n+1..n+4]`，一个 `uint32` |

- `data[n]` 仍是 NUL。
- 槽在对象内、`h.size` 覆盖范围内，GC 按 `h.size` 复制，槽随对象走。
- 槽的地址可能未对齐，读写一律经 `memcpy`。

**存在标志。** 新增 `flags` 位 `OBJ_FLAG_STR_CPLEN = 0x10`（`src/mm/value.h`），置位表示尾部带槽。

> **实施裁定（2026-12-22）：不加该标志位。** 是否带槽只由分配时的 `may_non_ascii` 决定，运行时以 `GC_ASCII` 判定（非 ASCII ⇒ 带槽）。原指望标志位兜住的风险改由三层承担（详见 §10）：分配点集中 + 门禁 R25；`pyl_str_has_cp_slot` 的对象大小防御；APICHECK 的 I4/I5 校验与两段式违约中止。下文凡按“标志位置位 ⇒ 带槽”表述的取值规则，按“非 ASCII ⇒ 带槽”理解。

“非 ASCII 就有槽”要求每个分配点都把大小算对。漏一处的后果是读到相邻对象的字节，`len()` 静默出错。有标志位后，漏掉的串退回慢路径而不是读垃圾；APICHECK 再断言“非 ASCII ⇒ 置位”。

**取值规则**（`pyl_str_cplen_vm`，签名不变）：

```
ASCII              → len
带槽且槽值非 0     → 槽值
否则               → str_cplen_slow；带槽则写回
```

`str_cplen_slow` 是纯循环，不分配、不过安全点，所以计算和写槽之间 `s` 不会失效，也不需要写屏障。仓库里没有静态分配的 `Str`，写槽总是落在可写内存。

**分配时必须先定 ASCII 与否。** 分配后改不了大小，所以两段式构造的分配入口增加一个参数：

```cpp
Str *pyl_str_alloc(VM &vm, uint32_t n, bool may_non_ascii);
```

规则：`may_non_ascii = false` 只在输入能证明结果是 ASCII 时使用（所有操作数带 `GC_ASCII`，或映射表本身只产 ASCII）。拿不准就分配槽；结果若是 ASCII，`pyl_str_finalize` 照旧置 `GC_ASCII`，槽空着不用，最多浪费 4 字节。

**改动点。**

- 直接分配共 6 处，统一改走一个算大小的辅助函数，并且先判 ASCII 再分配：
  - `src/core/string.cpp:152`（驻留）、`:170`（`pyl_str_new`）、`:186`（`pyl_str_alloc`）、`:234`（`pyl_str_raw`）：现在是先分配再 `str_bytes_are_ascii`，需要调换顺序。
  - `src/core/u32str.cpp:147`：已经先算 `ascii`，只改大小。（`u32str` 已于同日删除，此分配点随之消失。）
  - `src/vm/vm_exec.cpp:3906`（CONCAT 链快路径）：现在是复制时才汇总 `ascii`（`:3909-3914`），改为先扫一遍操作数的 `GC_ASCII` 再分配。
- 两段式构造 8 个调用点加第三个参数：

  | 调用点 | 现在 `ascii` 的来源 | 处理 |
  |---|---|---|
  | `src/core/obj_proto.cpp:1556` | 恒 `true` | `may_non_ascii = false` |
  | `src/core/obj_proto.cpp:1586` | 填完后 `str_bytes_are_ascii(out->data, w)`（`:1597`） | `may_non_ascii = true` |
  | `src/core/obj_proto.cpp:1627` | 填完后判定（`:1639`） | `may_non_ascii = true` |
  | `src/runtime/methods_misc.cpp:971` | 恒 `true` | `false` |
  | `src/runtime/methods_str.cpp:113` | 恒 `true` | `false` |
  | `src/runtime/methods_str.cpp:528` | 各段的 `GC_ASCII`，分配前已汇总（`:486-502`） | `!all_ascii` |
  | `src/vm/vm_arith.cpp:592` | 操作数的 `GC_ASCII` | `!ascii` |
  | `src/vm/vm_arith.cpp:813` | 分配后才由操作数算（`:818`） | 把计算挪到分配前，传 `!ascii` |

- 门禁：`gc_alloc(…, T_STR, …)` 与 `gc_alloc_old(…, T_STR, …)` 只允许出现在 `src/core/string.cpp`。

**顺手填值的路径**（阶段 C 的一部分）。能从输入推出码点数的构造点直接写槽，省掉首次 `len()` 的全串解码：拼接 = 各段码点数之和，repeat = 码点数 × 次数，join = 各段之和，步长切片 = 实际拷入的码点个数，`u32str` 转 `str` = `u->len`，decode = 解码器的计数。从裸字节建的串留 0，首次用到再算。（实施后：`u32str` 已删除；decode 产物不预填，连续切片也预填，见 §10.2。）

**连带修改。**

- `sys.getsizeof`（`src/runtime/stdlib_sys.cpp:86`）：带槽时多算 4 字节。
- 侧表（`src/core/obj_primitives.cpp:231`、`:324-336`）：`pyl_str_pos_enable` 改用 `pyl_str_cplen_vm` 取码点数；`pyl_str_cplen_vm` 不再需要查侧表。条目里的 `cplen` 保留，APICHECK 校验它与槽一致。
- `tests/test_all.cpp:6998`（`sizeof(GCObject) == 16`）和 `:7002`（`sizeof(Str) == 24`）改为 8 和 16。

### 2.4 不变量

- **I1** 头是 8 字节；对象 16 字节对齐，`h.size` 是对齐后的总字节数。
- **I2**（实施后口径）`tt == T_FORWARD` 的 8 字节是转发条目：只出现在年轻代的旧副本上，其后 56 位是存活副本的地址（< 2^56）；清扫后不再存在。原口径“`OBJ_FORWARDED` 只出现在旧副本上；置位时偏移 8 处是存活副本的地址”已随 §2.2 的实施裁定作废。
- **I3**（实施后口径）活对象偏移 8 处是它自己的负载首字；老年代**空闲槽**的偏移 8 处是空闲链指针（`old_free_link`），头字段保持完整。GC 之外没有任何代码把偏移 8 处当指针。
- **I4**（实施后口径）`T_STR`：ASCII 串的码点数等于 `len`；非 ASCII 串必带槽（没有存在标志位），即 `h.size >= sizeof(Str) + len + 1 + 4`。原口径“非 ASCII 串必带 `OBJ_FLAG_STR_CPLEN`”随 §2.3 的实施裁定作废。
- **I5** 槽值为 0 或等于实际码点数（按容错解码口径）。
- **I6** 计算码点数并写槽期间不得引入分配或安全点。

### 2.5 备选方案与否决理由

| 方案 | 结论 | 理由 |
|---|---|---|
| 覆盖头：`tt` 设为指针类型，其余位放地址 | 设计稿不采用；**实施时用户指定采用** | 旧副本的头失效，§2.2 列出的 5 处读取点全部要重排，且以后新增的读头代码都要遵守“先判 `tt`”；换来负载首字不被占用（见 §2.2 实施裁定与 §10） |
| 外置转发表 | 不采用 | 每搬一个对象多一次表插入、每改一个引用槽多一次探测；头缩小的收益与负载首字相同 |
| `Str` 直接加 `uint32_t cplen` 字段 | 不采用 | 所有串都多 4 字节；用户裁定只有非 ASCII 串才保存 |
| 所有串都预留槽 | 不采用 | 同上 |

---

## 3. ABI 与重建

- `PYL_ABI_VERSION` 和 `PYL_ABI_MIN_VERSION` 从 10 升到 11（`src/host/pylua_ext.h:31`、`:34`）。加载器按区间拒绝旧插件（`src/runtime/import.cpp:334`、`src/runtime/loadlib.cpp:1931`）。
- `pyl.h` 里有内联函数直接读对象字段（如 `str_hash_lazy`、`str_eq`，`src/pyl.h:2084-2104`），对象布局会编进同源编译的 `.pil`。必须用 `PIL=all` 全量重建，不能依赖增量。
- `.plc` 不含对象布局，不需要重新生成。

---

## 4. 分阶段实施

每个阶段单独提交；改完整轮再统一编译测试。

> **实际实施（2026-12-22）**：按用户指示三阶段代码一次改完，再统一 `PIL=all` 重建 `.pil` 并测试，合并为一个提交 `7ad08e0b`。阶段 A 的转发表示与阶段 C 第 1 步的标志位以 §2.2、§2.3 的实施裁定为准，落点见 §10.1；下文保留原计划。

### 阶段 A：转发地址搬家（头仍是 16 字节）

1. `src/mm/object.h` 增加 `hb_set_forward` / `hb_get_forward`。
2. 按 §2.2 的表改 `src/mm/gc.cpp`、`src/mm/immix.cpp`、`src/mm/old_space.cpp`、`src/core/gc.cpp`。
3. `try_pin_conservative` 加转发解析。
4. APICHECK：收集结束后没有活对象带 `OBJ_FORWARDED`；已转发对象的偏移 `sizeof(GCObject)` 处是合法堆地址。（实施后改为 `Heap::verify_forwarding` 校验转发条目，见 §10.1。）

这一步只有 GC 语义变化，没有布局变化，出问题时容易定位。

### 阶段 B：头缩到 8 字节

1. 改 `src/mm/value.h` 的结构体和断言。
2. 删除 `next` 成员（阶段 A 之后已无引用）。
3. ABI 升 11，`PIL=all` 重建全部 `.pil`。
4. `tests/test_all.cpp:6998` 改断言。
5. `gc_apicheck_value` 的对齐检查（`src/core/gc.cpp:2486`）现在用 `alignof(GCObject)`，缩头后退化成只查 4 字节对齐，改为显式的 16 字节常量。

这一步是纯布局变化，漏改的点由编译器报出来。

### 阶段 C：`Str` 码点槽

1. `pyl_str_alloc` 新参数、算大小的辅助函数、槽访问器（原列的 `OBJ_FLAG_STR_CPLEN` 未采用）。
2. 改 6 处直接分配和 8 个两段式调用点，加 T_STR 分配门禁。
3. `pyl_str_cplen_vm` 接槽；`getsizeof`、侧表同步。
4. `tests/test_all.cpp:7002` 改断言；新增回归用例（§5）。
5. 顺手填值的路径。
6. 文档同步（§8）。

`LEN_STR` 快路径目前只认 ASCII（`src/vm/vm_exec.cpp:3872-3885`）。带槽的非 ASCII 串也可以走 O(1) 快路径，但要动 quickening 的 opcode 表，建议另开一轮，不混在本次重构里。

---

## 5. 测试与门禁

### 5.1 回归用例

C++（`tests/test_all.cpp`）：

- 布局：`sizeof(GCObject) == 8`、`sizeof(Str) == 16`、`sizeof(Bytes) == 16`，以及四个字段的偏移。
- 转发：触发 `gc_minor` 搬迁后，旧副本的 `tt`/`marked`/`size` 不变、偏移 8 处等于新地址；对已转发对象调用 `try_pin_conservative`，结果是存活副本被标记、旧副本的行不被标 LIVE。（实施后改为：转发条目读写可逆、可覆盖写，最小对象 Int64 搬迁后值不变，见 §10.3。）
- 码点槽：
  - 非 ASCII 串 `len()` 首次与再次一致；搬迁后仍一致。
  - 拼接、repeat、join、切片、大小写映射结果的 `len()` 正确。
  - 两段式构造 `may_non_ascii` 取 true / false 两种情况结果都正确；结果实际是 ASCII 时槽空置。
  - 非法 UTF-8（`U+FFFD` 容错口径）下槽值与 `str_cplen_slow` 一致。
  - `sys.getsizeof` 带槽多 4。
  - 侧表启用前后 `len()` 一致。

脚本（`tests/suite/`）：CJK 文本的 `len()`、切片、步长切片、迭代与 CPython 对拍；编号实施时取当前最大号之后。

### 5.2 APICHECK 新增

- 对象遍历（`Heap::for_each_object`，`src/mm/gc.h:290`）校验 I4：`T_STR` 且非 ASCII ⇒ `h.size` 足够（无存在标志位，见 §10.1）；抽样校验槽值等于 `str_cplen_slow`（I5）。挂在 `pyl_str_pos_check` 之后，与现有的收集后检查同处。

### 5.3 门禁

- `./build.sh release`：tests 与并行 suite，基线以实施前的实测为准。
- `./build.sh apicheck`：全量 tests。
- `./build.sh check`。
- `PYLUA_GC_STRESS=1`：新增脚本与 `742_str_side_table`。
- MIMALLOC 档跑一次。
- 性能：`benchmarks/vs_cpython/run_compare.py --filter str`，重点看侧表报告里的 `cjk_slice`、`cjk_step`、`cjk_reverse`、`cjk_index`（开与不开侧表各一组）；内存对比 `sys.getsizeof` 与 GC 统计的存活字节。

---

## 6. 内存与性能预期

### 6.1 内存

| 对象 | 现在 | 之后 |
|---|---|---|
| 空串 | 32 字节 | 32 字节 |
| ASCII 串（一般） | `align16(25 + n)` | `align16(17 + n)`，一半的长度省 16 字节 |
| ASCII 串 8–15 字节 | 48 字节 | 32 字节 |
| 非 ASCII 串 | `align16(25 + n)` | `align16(21 + n)`，四分之一的长度省 16 字节，其余不变 |
| `Int64` | 32 字节 | 16 字节 |

非 ASCII 串的槽在多数长度上落在对齐填充里，不多占内存。

### 6.2 性能

- 非 ASCII 串的 `len()`：全串解码变成一次槽读。侧表报告里 3 万字节切片结果的 `len()` 解码约 11 µs。
- `cjk_slice.10k`（开侧表）16.69 µs 中约 11 µs 是这次解码，预期降到 5–6 µs 量级。这是估算，以实测为准。
- GC 搬迁每个对象少复制 8 字节。

---

## 7. 风险

| 风险 | 应对 |
|---|---|
| 漏改某个 `T_STR` 分配点 | 原指望存在标志位让漏掉的串退回慢路径（实施后无标志位）：改为 T_STR 分配集中并加门禁 R25、取值端按对象大小防御、APICHECK 断言 I4/I5，见 §10.1 |
| 转发地址写得早于钩子 | 现有顺序已满足；在两处写入点加注释说明顺序要求；APICHECK 校验 I2 |
| `.pil` 增量构建漏重建 | `PIL=all`；旧插件由 ABI 区间拒绝 |
| 负载对齐从 16 降为 8 | 当前无冲突；在编码规范里注明“GC 对象负载只保证 8 字节对齐” |
| 懒计算写槽的重入 | `str_cplen_slow` 是纯循环；约定 I6 |
| 与进行中的 quickening 工作叠加 | `LEN_STR` 快路径扩展另开一轮 |

---

## 8. 文档同步（随阶段 B、C）

- `docs/内存管理.md:54`：头布局描述。
- `docs/虚拟机GC处理逻辑说明与审核_2026-12-14.md:45-48`、`:165`、`:287`：历史审核记录，加注说明布局已变。
- `docs/str侧表优化设计_2026-12-10.md`：顶部状态补一句，§1.1 的布局代码已过时；码点个数改由槽提供。
- `docs/使用说明.md`、`docs/已知问题.md`：ABI 版本与 `sys.getsizeof` 口径（如有提及）。
- 本文档：实施后改状态。

---

## 9. 待确认

1. 转发地址采用“负载首字”（§2.2）。（实施裁定：改用指针类型 tag + 头内 56 位 Next 指针。）
2. 是否加 `OBJ_FLAG_STR_CPLEN` 存在标志（§2.3）。不加也能工作，但漏改分配点会静默读垃圾。（实施裁定：不加；漏改的后果由 §10.1 的三层防线承担。）
3. ABI 随阶段 B 升到 11。
4. “顺手填值”放进阶段 C；`LEN_STR` 快路径扩展另开一轮。
5. 从 `fiber` 拉新分支实施，分支名待定。

---

## 10. 实施记录（2026-12-22）

**裁定结果**（对应 §9）：1 先按“负载首字”实施，当日改为**指针类型 tag + 头内 56 位 Next 指针**（用户指定，§2.2 实施裁定）；2 **不加标志位**；3 ABI 升到 11；4 采纳；5 未拉新分支，直接在 `fiber` 分支实施，代码提交 `7ad08e0b`（三阶段合并为一次提交）。同日先行删除了 `u32str` 类型并单独验证（`PIL=all` 构建、tests 40671/0/26、suite 686/0/21、check PASS）。

### 10.1 落点

| 阶段 | 改动 |
|---|---|
| A | **指针类型转发条目**：`src/mm/value.h` 定义 `kTagForward = 0xFF`；`src/mm/object.h` 定义 `T_FORWARD` 与 `hb_set_forward`（头字 = `tt` + 其后 56 位小端 Next 指针，APICHECK 断言地址 < 2^56）/`hb_is_forwarded`（`tt == T_FORWARD`）/`hb_get_forward`；`src/pyl.h` 导出 `T_FORWARD` 别名。`src/mm/gc.cpp` 全部可能读到旧副本的入口改为**先判转发**：`mark_value`/`mark_object_slot`/`evacuate`/`resurrect_finalizer`/`try_pin_conservative`/`process_weak_slots`/`propagate`/`trace_object`/`finalizer_scan_cb`/`filter_remembered`/`verify_barriers`；两处写入点保持“在 `relocate_fixup`/`on_object_moved` 之后”，并在改写头之前 `young_.note_forwarded(size)` 扣账；`ImmixSpace::sweep` 对转发条目只清分配位；`src/core/gc.cpp` MemView 导出计数的 2 处改 `hb_is_forwarded`/`hb_get_forward`。`OBJ_FORWARDED` 位（位 11）与 `GC_FORWARDED` 别名退役，各清位掩码去掉该位。删除 `immix.cpp`/`old_space.cpp` 的 `obj->next = nullptr` |
| A′ | **老年代空闲链指针搬家**（缩头引入的缺陷，见 §10.2）：`src/mm/old_space.cpp` 新增 `old_free_link()`，链指针从槽首 4 字节改存槽内偏移 `sizeof(GCObject)` 的 4 字节 |
| B | `src/mm/value.h` 新布局 + 5 条 `static_assert`（`sizeof==8`，偏移 0/1/2/4）；`PYL_ABI_VERSION`/`PYL_ABI_MIN_VERSION` 10→11；`gc_apicheck_value` 对齐检查改 `mm::kObjectAlign`；`tests/test_all.cpp`/suite 803 断言同步 |
| C | `src/pyl.h`：`kStrCpSlotBytes`、`pyl_str_alloc_size`、`pyl_str_has_cp_slot`、`pyl_str_cp_slot_get/set`、`pyl_str_cp_hint`；`pyl_str_alloc(n, may_non_ascii)`、`pyl_str_finalize(..., cplen_hint=0)`；`src/core/string.cpp` 三个直接分配点改为先判 ASCII 再分配；`vm_exec.cpp` CONCAT 链按操作数 `GC_ASCII` 汇总后分配；8 个两段式调用点补第三参数；`pyl_str_cplen_vm` 接槽；`pyl_str_pos_enable` 改取槽值；`sys.getsizeof` 带槽 +4 |

**不加标志位后的三层防线**（替代 §2.3 的 `OBJ_FLAG_STR_CPLEN`）：

1. **分配点集中 + 门禁 R25**（`tools/trav_check.py::check_str_alloc_gate`，对照在 `tools/r16_r17_controls.py`）：`gc_alloc*(.., T_STR, ..)` 只允许出现在 `src/core/string.cpp` 与 `vm_exec.cpp`，且大小表达式必须经 `pyl_str_alloc_size`。
2. **取值端的大小防御**：`pyl_str_has_cp_slot(s)` = 非 ASCII 且 `h.size >= sizeof(Str)+len+1+4`。即使某分配点漏了槽，`pyl_str_cplen_vm` 也只会读到本对象内的对齐填充（分配清零 ⇒ 0 ⇒ 慢路径，且写回不越界），不会读到相邻对象的字节。热路径多一次头字段比较。
3. **APICHECK**：每次回收后遍历全部 `T_STR`——I4（非 ASCII ⇒ `h.size` 容得下槽；短串的对齐填充可能掩盖漏分配，这一条只能抓到约 1/4 的长度）与 I5（槽值为 0 或等于 `str_cplen_slow`）；两段式建串另有精确拦截：`pyl_str_alloc(n, false)` 在 APICHECK 构建里给半建对象打 `STR_DBG_NO_CP_SLOT`（`flags` 空闲高位 0x80，仅调试），`pyl_str_finalize` 时结果非 ASCII 即中止。转发不变量由 `Heap::verify_forwarding` 校验：年轻代清扫前（每条转发条目的 Next 是合法对象地址、不指向自己、目标不再是转发条目）与 minor/major 清扫后（无残留转发条目）。

### 10.2 与设计稿的差异

- **转发地址改存对象头（指针类型 tag）**：设计稿 §2.2 选“负载首字”是为了不重排读头顺序；实施当日用户指定改为“`tt` 增加一个指针类型，表明剩下 56 位是 Next 指针”，读头顺序按 §2.2 实施裁定全部重排，旧副本的 `size` 改在搬迁时扣账。
- **缩头引入的缺陷（已修）**：`OldSpace` 小页空闲链的链指针原存槽首 4 字节——旧布局里是 `next` 的低半截（无人读），缩头后正好是 `tt/flags/marked`。清扫回收的槽位若被残留引用读到，`tt` 变成链下标的低字节、`marked` 的高位被清（OLD 位丢失），minor 把已释放槽当年轻对象压灰并按垃圾 `tt` 遍历：并行 suite 的 `400_numovf_th`（8 个线程 VM）偶发崩在 `gc_trav_coroutine`，APICHECK 档稳定复现。链指针改存槽内偏移 8 后头字段保持完整，残留读取回到缩头前的形态（minor 判 OLD 直接返回）。
- **不加 `OBJ_FLAG_STR_CPLEN`**（用户裁定），见上。
- **decode 产物不顺手填值**：各解码器（`codec.cpp` 9 处 `pyl_str_raw(sb.p, sb.len)`）不计数，槽留 0、首次 `len()` 再算；功能等价，只少一次预填。
- **顺手填值多覆盖了连续切片**（`s[a:b]` 的码点数 = `hi-lo`，含侧表路径），设计稿只列了步长切片。
- **实施中发现并修复的既有缺口**：`str.join` 的通用路径（生成器等不可随机访问的序列）没有把片段的 ASCII 性累计进 `all_ascii`——“ASCII 分隔符 + 非 ASCII 片段”会被判成全 ASCII。原来只是多扫一遍结果字节，加上槽之后会导致无槽的非 ASCII 串，已补上累计。
- **`gc_apicheck_value` 的对齐检查**按 §4 阶段 B 第 5 条改为 `mm::kObjectAlign`（16），不再用 `alignof(GCObject)`（缩头后降为 4）。
- `docs/内存管理.md` 与 `docs/编码规范.md` 里“`gc_alloc` 不清零对象体”的旧说法顺带更正：mm::Heap 接管后分配入口按对齐后的 `size` 整体清零（槽与填充恒为 0 正是依赖这一点）。

### 10.3 测试

- `tests/test_all.cpp`：`test_gcobj_header_layout`（布局、指针类型转发条目的读写可逆与覆盖写、最小对象 Int64 搬迁后值不变）、`test_str_cp_slot`（裸字节/驻留路径的槽、首次与再次取值、挂根搬迁后槽值保持、非法 UTF-8 容错口径、侧表启用前后一致）、`test_str_cp_slot_paths`（CONCAT 链 / `pyl_arith` 拼接 / repeat / join / 连续与步长切片 / 侧表路径建完槽即终值、ASCII 结果无槽、decode 产物槽为 0、`getsizeof` +4）；`test_str_alloc_finalize` 扩展两种 `may_non_ascii`；`tests/mm_smoke.cpp` 的转发判定改 `hb_is_forwarded`。
- `tests/suite/872_str_cp_slot.pyl`：CJK / 混排 / emoji 的建串路径先 `gc.collect()` 再取 `len()` 与逐码点对拍（CPython 3.15.2 实跑通过，仅 `getsizeof` 段为引擎口径）、`len()` 幂等、容错解码、侧表交互。

### 10.4 门禁数据

2026-12-22 实测（阶段 A 改为指针类型转发条目、空闲链指针搬家之后的状态，即代码提交 `7ad08e0b`）：

| 门禁 | 结果 |
|---|---|
| `PIL=all ./build.sh release` | OK（构建横幅含 mimalloc 3.7.2——release 默认开启，下列 release 数据即 MIMALLOC 档） |
| `./build.sh mm` / `./build.sh mm-apicheck` | `mm smoke: all ok`（`tests/mm_smoke.cpp` 第 8 项按 8 字节头调整：`Box` 现为 16 B） |
| `./build/tests.exe`（release） | **40773 passed / 0 failed / 26 skipped**（基线 40696 → 删 u32str 后 40671 → 本轮 +102） |
| `tools/run_suite_parallel.sh`（release，连跑 2 次） | **687 passed / 0 failed / 21 helpers**（基线 688：−2 为删除的 324/683，+1 为新增 872） |
| APICHECK（仓库外副本 `./build.sh apicheck`） | tests **40765 / 0 / 27**；并行 suite **687 / 0 / 21**；各 shard 日志无 `[apicheck]`、`[pyl::mm]`、`CRASH` |
| `./build.sh check` | PASS（含新门禁 R25 与 `r16_r17_controls.py` 里的 6 条阳性/阴性对照） |
| `PYLUA_GC_STRESS=1`；`PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 PYLUA_GC_GUARD=1` | 872 / 742 / 871 / 870 / 869 / 400 / 867 全过（两种各一遍） |

排查记录：头内转发之前（转发地址还在负载首字、空闲链指针仍在槽首 4 字节）的那一版，并行 suite 的 shard 1 与逐用例扫描各崩过一次（`400_numovf_th`，8 个线程各建 VM），APICHECK 档可稳定复现；符号化回溯为 `collect_minor → propagate → trace_object → gc_trav_coroutine`，根因见 §10.2“缩头引入的缺陷”。修复后 release 两轮、APICHECK 一轮、GC 压力两轮均无崩溃。

未做：§5.3 的性能对比（`benchmarks/vs_cpython/run_compare.py --filter str`）与 `sys.getsizeof`/GC 统计的内存对比没有跑，§6 的数字仍是估算。

# str 码点位置侧表与 `_enable_side_table()` 设计

- 日期：2026-12-10（2026-12-14 侧表实现；2026-12-15 四项相邻优化实现）
- 状态：**已实现**；§3 的 `mark_flags` 新字段方案已废弃——当前 `GCObject` 已有保留字节 `flags`，实现改为复用 `marked` 位 12（`OBJ_STR_SIDE`，原未使用的 `COPY_PROMOTE` 位，持久保留）
- **2026-12-22 加注**（[GCObject头与Str码点槽设计_2026-12-22](GCObject头与Str码点槽设计_2026-12-22.md)）：
  - `GCObject` 头缩为 8 B（`tt/flags/marked/size`，`next` 已删除），`Str` 为 16 B、`data` 从偏移 16 起——§1.1 与 §3.1 的布局代码和偏移均已过时，现行布局见 [内存管理](内存管理.md) §1.2。
  - **非 ASCII 串尾部带码点长度槽**：`len(s)` 改为首次解码后写槽、之后 O(1)（`pyl_str_cplen_vm`），不再依赖本侧表的 `cplen`；本侧表只负责“码点下标 → 字节偏移”（索引/切片/查找窗口）。`pyl_str_pos_enable` 的码点数改取自槽，条目 `cplen` 保留作 APICHECK 对账。
  - `u32str` 类型已于 2026-12-22 删除：本文所有“转 `u32str`”的建议（§1.1 末段、§1.3、§7 的取舍）不再适用；非 ASCII 串的 `len()` 已是 O(1)，密集随机访问用本侧表。§6.1 `len(s)` 的取值路径也随之改为“先看尾部槽，侧表 `cplen` 只作对账”。
- 范围：`str` 的按对象显式 opt-in 码点位置侧表
- 相关文档：[语言规范](语言规范.md)、[已知问题](已知问题.md)、[内存管理](内存管理.md)、[移动式分代GC_2026-12-06](移动式分代GC_2026-12-06.md)

---

## 1. 背景与目标

### 1.1 现状

`str` 的内部表示是 UTF-8：

```cpp
// src/pyl.h:195-201
struct GCObject { GCObject* next; uint32_t size; uint8_t tt; uint16_t marked; };
struct Str       { GCObject h; uint32_t hash; uint32_t len; char data[]; };
```

> **2026-12-22 加注**：以上是设计时的布局。现状为 8 B 头 `{ tt; flags; marked; size; }`，`sizeof(Str) == 16`；
> 非 ASCII 串在 NUL 后带 4 字节码点长度槽。下面“`len(s)` 每次全串解码”一条已不成立（槽 O(1)），
> 其余（索引/切片/步长切片要先定位）仍是侧表要解决的问题。

- `Str.len` 是 **UTF-8 字节长度**，不是码点数。
- 唯一的码点缓存是 `marked` 里的 `GC_ASCII` 位（`src/pyl.h:672-674`）：全 ASCII 时字节偏移等于码点偏移，`len`/索引/切片可直接走字节路径。
- 非 ASCII 串没有码点长度缓存，也没有码点→字节偏移缓存：
  - `len(s)`：`str_cplen` 每次全串解码（`src/core/object.cpp:91-111`）；
  - `s[i]`：先 `str_cplen` 扫一遍，再从头解码到第 i 个码点（`pyl_getitem` `object.cpp:5125-5145`；`pyl_trygetitem` `object.cpp:3408-3428`）；
  - `s[a:b]`：`slice_container` 从字节 0 扫到 b（`object.cpp:4826-4841`）；
  - `s[a:b:step]`（`step != 1`）：分配 `cplen * (sizeof(char*) + sizeof(uint32_t))` 的临时偏移表并解码整串（`object.cpp:4843-4861`）。

对长非 ASCII 串做 `for i in range(len(s)): s[i]` 会退化为 O(N²)；按码点计的切片、带 start/end 的查找同样要先扫描。现有建议是整体转成 `u32str`（`docs/语言规范.md:28-29`），但 `u32str` 需要一次完整转换，且在 `getattr` 名、kwargs 键、`import`/`open` 路径、`re`/`json`/`eval` 等边界要显式 `str(u)`。

### 1.2 目标

给单个 `str` 对象增加一个显式 opt-in 的侧表：

```python
s = "很长的非 ASCII 文本……"
s._enable_side_table()   # True
len(s)                   # O(1)
s[12345]                 # O(1) 查表 + 结果串分配
s[100:2000]              # O(结果字节数) 拷贝
s[100:2000:3]            # O(结果字节数) 拷贝，不再建 12*cplen 临时表
```

侧表记录：

1. `cplen`：码点数量（即 `len(s)`）；
2. `offs[cplen + 1]`：第 i 个码点的实际字节偏移；`offs[cplen] == s->len`。

### 1.3 非目标

- **不修改 `Str` 布局**：不加 `cplen` 字段、不加缓存指针、不把 UTF-8 改成 UTF-16/UTF-32。
- **不自动为所有字符串建表**：必须脚本显式调用 `_enable_side_table()`。
- **不改变任何语义**：`len`/索引/切片的码点口径、越界错误、负下标、负步长、非法 UTF-8 的处理与现状一致。
- **不新增 ABI 槽、不升 PLC 版本、不新增 TypeTag**。
- **不替代 `u32str`**：`u32str` 仍是整串密集码点操作的首选；侧表适合“保留原 `str`、只对个别热点串按需付费”。

---

## 2. API

### 2.1 签名与返回值

```python
str._enable_side_table() -> bool
```

方法名以单下划线开头，表示引擎专有、非 CPython 可移植 API（与 `byte_len`、`insert_boundaries` 同类，但用下划线明确“私有/引擎扩展”）。

行为：

| 接收者/状态 | 返回值 | 说明 |
|---|---|---|
| 非 ASCII、`s->len >= 64`、首次调用 | `True` | 建表成功，置 `MARKF_STR_SIDE` |
| 已启用（`MARKF_STR_SIDE` 已置） | `True` | 幂等；不重建、不重复分配 |
| ASCII（`GC_ASCII` 或全部字节 < 0x80） | `False` | 字节偏移==码点偏移，已 O(1)，无需侧表 |
| `s->len < 64` | `False` | 短串扫描比查表更快，避免 4B/码点的内存开销 |
| 非 `str` 接收者 | `TypeError` | `as_str` 文案：`_enable_side_table: expected str, got '...'` |
| 传入多余实参 | `TypeError` | `_enable_side_table() takes no arguments (N given)` |
| 分配失败 | `MemoryError` | 不置位、不插入半成品条目 |

`str` 子类：`method_trampoline`（`src/runtime/methods.cpp:3520-3538`）会通过 `payload_self` 把接收者换成载荷 `Str`，因此 `class S(str): pass; S("…")._enable_side_table()` 作用于实例内部的 `Str` 载荷，返回布尔值。

### 2.2 为什么阈值是 64 字节

- 64 字节以内的非 ASCII 串最多几十个码点，线性扫描的常数成本低于一次哈希探测 + 查表；
- 64 字节是 `str_ident_like` 的既有长度边界（`src/core/string.cpp:90-101`），沿用同一数量级；
- 阈值只是**建表策略**。热路径由 `mark_flags` 位守卫，未启用串不会因为阈值判断多付查表成本（见 §6.1）。

阈值定义为常量 `STR_POS_MIN_BYTES = 64`，首版不提供运行时开关。

### 2.3 示例

```python
s = "中文🙂abc" * 1000
assert len(s.encode("utf-8")) > 64

assert s._enable_side_table() is True
assert s._enable_side_table() is True      # 幂等

n = len(s)
for i in range(0, n, 997):
    assert s[i] == s[i]                    # 与未启用路径结果一致

assert s[100:2000] == s[100:2000]          # 结果不变
assert s[100:2000:3] == s[100:2000:3]

assert "abc"._enable_side_table() is False # ASCII
assert "中"._enable_side_table() is False  # 3 字节 < 64
assert ("中" * 22)._enable_side_table() is True  # 66 字节
```

### 2.4 可见性

方法表查找是按名查找，`dir(s)` 会枚举整个方法表（`src/runtime/runtime.cpp:3278,3291`），因此 `_enable_side_table` 会出现在 `dir(s)` 中。单下划线只是命名约定，不做隐藏；`from m import *` 跳过 `_` 前缀的规则只作用于模块导入，与类型方法无关。

---

## 3. `GCObject` 头部扩展：`mark_flags`

### 3.1 新布局（仍然 16B）

当前 `GCObject` 的字段偏移是：

```
offset 0..7   GCObject* next
offset 8..11  uint32_t size
offset 12     uint8_t tt
offset 13     (1B 填充)
offset 14..15 uint16_t marked
sizeof = 16
```

`uint16_t marked` 需要 2 字节对齐，因此 `tt` 与 `marked` 之间天然有 1 字节填充。新增的 `uint8_t mark_flags` 正好放进这个填充字节：

```cpp
// src/pyl.h:195-203（实现时修改）
// 16B 对象头：next/size/tt/mark_flags/marked。
// marked 仍是三色/年龄/内置标志；mark_flags 是第二组持久辅助标志字节，
// 不参与颜色/年龄状态，bit0 = MARKF_STR_SIDE（str 已启用码点位置侧表）。
struct GCObject {
  GCObject* next;     // 0..7
  uint32_t size;      // 8..11
  uint8_t tt;         // 12
  uint8_t mark_flags; // 13  ← 新字段，占用原填充字节
  uint16_t marked;    // 14..15
};
static_assert(sizeof(GCObject) == 16, "GCObject 必须保持 16B");
```

关键点：

- `offsetof(GCObject, tt) == 12`、`offsetof(GCObject, mark_flags) == 13`、`offsetof(GCObject, marked) == 14`，均不变（`marked` 偏移未变）。
- `sizeof(GCObject)` 仍为 16B，`Str`/`Bytes`/`U32Str` 的 `data[]` 偏移不变，`sizeof(Str) == 24` 不变。
- 不暴露给插件 ABI（`src/host/pylua_ext.h` 不包含 `GCObject`），`.plc` 不序列化对象头，**无 ABI/PLC 版本变更**。
- 实现前用全仓搜索确认没有 `GCObject` 的位置化聚合初始化或 `offsetof` 依赖；任何位置初始化会在编译期报错，`static_assert` 锁定 16B。

### 3.2 `mark_flags` 的位分配

```cpp
// 第二组对象标志（持久；不属于三色/年龄）
constexpr uint8_t MARKF_STR_SIDE = 1u << 0;  // 该 Str 已启用码点位置侧表
constexpr uint8_t MARKF_RESERVED = 0xFEu;    // bits 1..7 保留，默认必须为 0
```

- `MARKF_STR_SIDE` 是唯一的有效位；其余 7 位预留给未来的对象级持久标志。
- 与 `marked` 的关系：
  - `marked` 负责三色（`GC_WHITE0/1/GRAY/BLACK`）、年龄（`AGE_NEW/SURVIVAL/OLD/TOUCHED`）以及 `GC_INTERNED/GC_SEEN/GC_FINALIZED/GC_REM_T1/GC_HASH_OK/GC_ASCII/GC_FORWARDED/GC_COPY_PROMOTE/GC_NRS_TRACKED/GC_EPOCH_MASK`（`src/pyl.h:630-682`，16 位已满）。
  - `mark_flags` 负责不随 GC 周期复位的持久标志；`MARKF_STR_SIDE` 在字符串存活期间一直保持。

### 3.3 初始化与保活规则

| 路径 | `mark_flags` 行为 |
|---|---|
| `gc_alloc_tmp` 的 nursery bump 分配 | `memset(o, 0, size)` 后置字段，`mark_flags = 0`（`gc.cpp:3452`） |
| `gc_alloc_tmp` 的非 nursery 池/`alloc_fn` 路径 | `memset(o, 0, size)`（`gc.cpp:3483`），`mark_flags = 0` |
| `gc_alloc_old_nothrow` | `memset(o, 0, size)`（`gc.cpp:481`），`mark_flags = 0` |
| `gc_copy_nursery` | 整对象 `memcpy(nw, o, o->size)`，`mark_flags` 随头部复制 |
| 颜色/年龄复位：`gc_nursery_finish`、`gc_nursery_reset_colors`、`sweep_survive_major` | 只重写 `marked`，**不得触碰 `mark_flags`** |
| `pyl_str_new` / `pyl_str_raw` / `u32str_to_str` / VM CONCAT 快路径 | 依赖分配路径的零初始化，`mark_flags = 0` |

因此：

- 新建字符串默认 `mark_flags == 0`；
- 侧表建好后 `mark_flags |= MARKF_STR_SIDE`；
- 字符串跨 minor/major、晋升、驻留池复活，`mark_flags` 保持不变；
- 对象释放后地址被 size-class 池复用，新对象经 `memset` 得到 `mark_flags == 0`，不会继承旧标记。

### 3.4 不变量与地址复用

**核心不变量：**

```
(s->h.mark_flags & MARKF_STR_SIDE) != 0  ⇔  per-VM 侧表存在键为 s 的活条目
```

维持方式：

1. `_enable_side_table` 只在条目插入成功后置位；分配失败时不置位。
2. 字符串死亡时 `sweep_release` 调用 `pyl_str_pos_erase` 删除条目；对象随后释放，无需清位。
3. `vm_destroy` 的 `gc_free_all` 整体清空侧表，所有对象同时释放。
4. 地址复用：新对象 `mark_flags == 0`，即使表里残留旧地址条目，热路径也不会查询它；若新对象之后调用 `_enable_side_table`，发现同地址旧条目的 `uid` 不同，释放旧 `offs` 后重建。

`uid`（`gc_obj_uid`，`src/pyl.h:1076`）用于 APICHECK 校验和上述同地址替换路径；热路径只比较 `Str*` 键（见 §6.1）。

### 3.5 为什么不用 `marked` 的空闲位

`marked` 的 16 位已经全部占用（`src/pyl.h:630-682`），没有空闲位可借。扩展 `Str` 结构（+4B `cplen`）会影响每个字符串，且用户已明确不修改 `Str` 布局。`mark_flags` 利用现成填充字节，零体积增长，是本次选择的方案。

---

## 4. 侧表数据结构

### 4.1 条目

```cpp
// 侧表条目（per-VM；非 GC 对象，由 vm.alloc_fn 管理）
struct StrPosEnt {
  Str* s;          // 键：T_STR 不搬迁，地址在存活期内稳定
  uint64_t uid;    // 建表时的 gc_obj_uid；APICHECK/地址复用防御
  uint32_t cplen;  // 码点数 == len(s)
  uint32_t* offs;  // cplen+1 个字节偏移；offs[0]==0，offs[cplen]==s->len
};
```

- `offs[cplen]` 冗余存 `s->len`，换取索引时无需分支。
- 每个条目额外 8B 对齐开销；`offs` 是唯一的大块内存。
- `uid` 不参与热路径比较，原因见 §6.1。

### 4.2 VM 字段

放在 `VM` 冷区尾部（`src/pyl.h:1025` 之后，`small_char_strs` 附近），避免挤占热字段 cache line：

```cpp
// ---- str 码点位置侧表（_enable_side_table 显式启用）----
StrPosEnt* str_pos;        // 开放寻址表；nullptr=未分配
uint32_t str_pos_cap;      // 2 的幂；0=空
uint32_t str_pos_n;        // 活条目数
uint32_t str_pos_tomb;     // 墓碑数
size_t   str_pos_bytes;    // 所有 offs 数组的字节数（payload 记账/统计）
```

表本身和 `offs` 都通过 `vm.alloc_fn` 分配；`vm_destroy`/`gc_free_all` 释放。

### 4.3 开放寻址与墓碑

直接复用 `GC::uids` 的成熟实现模式（`src/core/gc.cpp:247-422`）：

- 哈希：`hash = (uintptr_t)s >> 4` 乘以 64 位混合常量；
- 槽空 = `s == nullptr`；墓碑 = `(Str*)1`；
- 查找返回“命中项”或“首个可写槽（优先墓碑）”；
- 负载（活 + 墓碑）超过 50% 时扩容/整理；
- 墓碑过多、活项不足 1/4 时同容量重哈希（只在 `_enable_side_table` 入口做，**不在 sweep 中分配**）；
- `cap` 是 2 的幂；扩容 2×；上限守卫防止 `0x40000000` 倍增回绕。

### 4.4 建表算法

```cpp
bool pyl_str_pos_enable(VM& vm, Str* s) {
  if (s->h.mark_flags & MARKF_STR_SIDE) return true;       // 幂等
  if (str_is_ascii(s) || str_bytes_are_ascii(s->data, s->len)) return false;
  if (s->len < STR_POS_MIN_BYTES) return false;

  uint32_t cplen = str_cplen_slow(s);                      // 现有 utf8_decode 口径
  size_t bytes = ((size_t)cplen + 1) * sizeof(uint32_t);
  if (bytes / sizeof(uint32_t) != (size_t)cplen + 1) {     // 防御性溢出检查
    pyl_throw_oom(vm, bytes);
  }

  uint64_t uid = gc_obj_uid(vm, (GCObject*)s);             // 可能 OOM；此时未分配 offs
  str_pos_make_room(vm, 1);                                // 可能 OOM；此时未分配 offs

  uint32_t* offs = (uint32_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, bytes);
  if (!offs) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, bytes);                              // 不插入、不置位
  }
  const char* p = s->data;
  const char* e = s->data + s->len;
  for (uint32_t i = 0; i < cplen; i++) {
    offs[i] = (uint32_t)(p - s->data);
    uint32_t adv;
    utf8_decode(p, e, &adv);                               // 与 str_cplen_slow 同一解码器
    p += adv;
  }
  offs[cplen] = s->len;

  str_pos_insert(vm, s, uid, cplen, offs);                 // 容量已预留，不分配
  s->h.mark_flags |= MARKF_STR_SIDE;
  gc_payload_add(vm, bytes);
  vm.str_pos_bytes += bytes;
  return true;
}
```

要点：

- **两遍扫描**：第一遍只数码点，第二遍填偏移。虽然多一次解码，但建表是一次性成本，且避免按 `s->len` 预留（最坏 4× 字节数）造成的临时内存峰值。
- **失败原子性**：`uid` 与表扩容都在 `offs` 分配之前；`offs` 分配失败直接抛 `MemoryError`；插入阶段容量已保证，不会失败。任何失败都不会留下“置位但无条目”或“有 offs 但无条目”的状态。
- **解码器一致**：`str_cplen_slow` 与建表都使用 `object.cpp` 现有的 `utf8_decode`（见 §4.6）。

### 4.5 内存成本

每条目：

- `offs`：`4 * (cplen + 1)` 字节；
- 表项与对齐：约 32B/条目；
- 被 `gc.payload_bytes` 记账的只有 `offs`（`str_pos_bytes`）；表项开销作为小常数不记账。

示例：

| 串内容 | UTF-8 字节 | 码点 | offs | 相对原串 |
|---|---:|---:|---:|---:|
| CJK（3B/码点） | 3N | N | 4N | +133% |
| Latin-1（2B/码点） | 2N | N | 4N | +200% |
| emoji（4B/码点） | 4N | N | 4N | +100% |
| ASCII | N | N | 不建表 | 0 |

内存只在显式调用后产生；不调用 `_enable_side_table` 的串零额外成本。

### 4.6 解码口径（重要）

2026-12-15 起容错 UTF-8 解码统一为唯一实现 `pyl.h::pyl_utf8_decode_tolerant`：

- `object.cpp` 的 `utf8_decode`（供侧表建表、`pyl_str_cplen_vm`、索引/切片/迭代）与 `codec.cpp` 的 `pyl_utf8_get`（供 codec/方法/`format`/`find` 等）均为其薄包装；
- 口径：非法/截断/坏续字节/孤立续字节/`0xF5..0xFF` 前导 → `U+FFFD` 且 `adv=1`；超长编码（含 `0xC0/0xC1` 前导）/代理项/`>U+10FFFF` → `U+FFFD` 且 `adv=need`（按整序列前进）；
- 严格解码 `utf8_next`（bytes `decode` strict 路径）仍保持独立的严格校验，不属于容错口径；
- 侧表 `offs` 与 `pyl_str_cplen_vm`/`pyl_str_cp_to_byte`/`sf_utf8_step` 等共享该口径；旧 `pyl_str_cplen(Str*)` 已移除，所有调用点迁移到 `pyl_str_cplen_vm(VM&, Str*)`。

因此，侧表实现仍位于 `src/core/object.cpp`（紧邻 `utf8_decode`/`str_cplen_slow`）。

### 4.7 拒绝的替代方案

| 方案 | 拒绝原因 |
|---|---|
| 给 `Str` 加 `cplen` 字段 | 每个字符串 +4B；`marked` 已满；用户已裁定不改 `Str` 布局 |
| PEP 393 / UTF-32 存储 | 全仓 700+ 处 `->data` UTF-8 假设；内存/波及面大；已有 `u32str` |
| 固定直映射 512 槽缓存 | 冲突会静默驱逐、`offs` 大数组滞留到被覆盖；不满足“该对象持续启用”的语义 |
| 自动惰性建表（首次 `len` 触发） | 所有长非 ASCII 串都被动付费；无法表达“只优化热点串” |
| 把 `offs` 做成 GC 对象 | 侧表不能是根，否则字符串被保活；弱引用/生命周期管理更复杂 |

---

## 5. GC 生命周期

### 5.1 字符串不搬迁

`T_STR` 不在 semispace 搬迁白名单（`src/core/gc.cpp:4068-4090`），`gc_alloc_tmp` 对非搬迁类型走 `g.objects`/`gc_alloc_old`（`gc.cpp:3429-3512`）。因此：

- `Str*` 从分配到 `sweep_release` 地址稳定；
- `offs` 中的字节偏移是相对 `s->data` 的，字符串不搬，偏移恒有效；
- 不需要在 `gc_copy_nursery` 加键改址逻辑。**未来若把 `T_STR` 加入搬迁白名单**，必须在 `gc_copy_nursery`（`gc.cpp:488-549`）中像 `gc_uid_move`（`gc.cpp:346-357`）一样迁移侧表键，并同步 `offs` 语义（偏移仍相对新 `data`，内容不变，只需改键）。

### 5.2 死亡删除

所有非 nursery 死亡路径汇合到 `sweep_release`（`src/core/gc.cpp:1552-1636`）：

- `sweep_young`（`gc.cpp:1672-1721`）释放年轻非搬对象；
- 增量 major 的 `gc_sweep_step`/`gc_sweep_complete`（`gc.cpp:1934-1969`）释放老年代对象。

在 `sweep_release` 中、对象释放之前加：

```cpp
if (o->tt == T_STR && (o->marked & GC_INTERNED)) strtab_remove(vm, (Str*)o);  // 现有 :1592
if (o->tt == T_STR) pyl_str_pos_erase(vm, (Str*)o);                          // 新增
...
gc_uid_erase(vm, o);                                                        // 现有 :1633
gc_object_free(vm, o);                                                      // 现有 :1635
```

`pyl_str_pos_erase` 的契约：

- 查找条目；未找到直接返回（幂等）；
- 释放 `offs`（`vm.alloc_fn`）；
- `gc_payload_sub(vm, bytes)`，`vm.str_pos_bytes -= bytes`；
- 槽位置墓碑，`str_pos_n--`，`str_pos_tomb++`；
- **不分配、不抛错**（sweep 可能在 OOM/压力下运行）；
- 不修改 `s->h.mark_flags`（对象即将释放；若未来有“删除但对象存活”的路径，必须同时清位）。

不应在 mark/SWEEP 早期清理：`gc_revive_interned_str`（`gc.cpp:426-432`）可能在增量清扫窗口把垂死驻留串原地标黑复活；删除必须只发生在 `sweep_release`。

### 5.3 VM 销毁

`vm_destroy` 走 `gc_free_all`（`gc.cpp:3569-3602`），它不逐对象调用 `sweep_release`。在 `gc_uid_clear(vm)`（`gc.cpp:3601`）旁加：

```cpp
gc_uid_clear(vm);
pyl_str_pos_clear(vm);   // 遍历活条目释放 offs，释放表数组，计数归零
```

`pyl_str_pos_clear` 只释放 `offs`/表，**不解引用任何 `Str*` 键**，因此可以放在对象链释放之后；与 uid 表同一生命周期策略。

### 5.4 不是根、不参与遍历

- 侧表条目不是 GC 根，不能在 `gc_mark_roots` 中标记 `Str*`；否则字符串会被侧表保活，语义错误。
- 不在任何 `gc_trav_*` 中遍历；`T_STR` 仍是 `gc_trav_none`（`gc.cpp:4021`）。
- `Str` 死亡后条目立即删除；表不会延长任何字符串寿命。

### 5.5 payload 记账

`offs` 是外置内存，必须计入 `vm.gc.payload_bytes`，否则大量启用侧表的长串可以绕过 GC 触发线：

- `pyl_str_pos_enable`：`gc_payload_add(vm, bytes)`；
- `pyl_str_pos_erase`：`gc_payload_sub(vm, bytes)`；
- `gc_recount_payload`（`gc.cpp:1837-1856`）在扫描完 `g.objects` 与 nursery 后加：

```cpp
n += vm.str_pos_bytes;  // 侧表 offs 不计入任何 GCObject::size
```

`vm.str_pos_bytes` 只统计活条目的 `offs`；表数组本身（约 32B/条目）不计，作为小常数记录在文档中。

### 5.6 APICHECK

新增 `pyl_str_pos_check(VM&)`，挂在 `gc_debug_validate`（`gc.cpp:2913-2919`、`2946-2948`、`2962` 附近的 APICHECK 段）之后，校验：

1. 每个活条目：`e->s != nullptr`、`e->s->h.tt == T_STR`、`(e->s->h.mark_flags & MARKF_STR_SIDE) != 0`；
2. 每个置位的 `Str`：表中有且仅有一个对应条目（flag ⇔ entry）；
3. `e->uid == gc_obj_uid_peek(vm, (GCObject*)e->s)` 且非 0；
4. `e->cplen == str_cplen_slow(e->s)`；
5. `e->offs[0] == 0`、`e->offs[e->cplen] == e->s->len`、`offs[i] < offs[i+1]`；
6. 每个 `offs[i]` 是合法 UTF-8 码点边界（按 `utf8_decode` 走一遍，adv 与 `offs[i+1]-offs[i]` 一致）；
7. 表结构不变式：`str_pos_n + str_pos_tomb <= str_pos_cap / 2`、`cap` 为 2 的幂、无重复键。

第 6 项是 O(总码点) 的，只在 APICHECK 档执行；release 不跑。

---

## 6. 热路径接入

### 6.1 `len(s)`

新增：

```cpp
uint32_t pyl_str_cplen_vm(VM& vm, Str* s) {
  if (!(s->h.mark_flags & MARKF_STR_SIDE))
    return str_cplen_slow(s);                 // 现有 object.cpp:91-111 的主体
  StrPosEnt* e = str_pos_find(vm, s);         // 置位 ⇒ 条目必须存在
  if (e) return e->cplen;
#ifdef PYLUA_APICHECK
  abort();                                    // 不变量破
#endif
  return str_cplen_slow(s);                   // release 防御性回退
}
```

- 未启用串：一次 `mark_flags` 位测试，**不查表**；
- 启用串：一次哈希探测；
- `pyl_len`（`object.cpp:5793-5797`）的 `case T_STR` 改为 `pyl_str_cplen_vm(vm, (Str*)o)`。

> **2026-12-22 加注**：现行实现不再查侧表——`pyl_str_cplen_vm` 的取值顺序是
> “ASCII → `len`；尾部码点长度槽非 0 → 槽值；否则 `str_cplen_slow` 算好写回”。
> 启用串与未启用串同为 O(1)（首次 `len()` 之后），启用串也省掉了那次哈希探测。

### 6.2 索引

`pyl_getitem`（`object.cpp:5125-5145`）与 `pyl_trygetitem`（`object.cpp:3408-3428`）的 T_STR 分支：

1. `cplen = pyl_str_cplen_vm(vm, s)`；
2. 负下标归一、越界检查（现有逻辑不变）；
3. 若 `s->h.mark_flags & MARKF_STR_SIDE`：
   ```cpp
   const uint32_t* offs = pyl_str_pos_offsets(vm, s);  // 不变量：非空
   uint32_t b0 = offs[idx], b1 = offs[idx + 1];
   return v_ptrv(pyl_str_new(vm, s->data + b0, b1 - b0, false));
   ```
4. 否则保持现有 ASCII 快路径 / 从头解码逻辑。

索引结果仍是新 `Str`（`mark_flags == 0`，未启用），符合“侧表不自动继承”的语义。

### 6.3 切片

`slice_container`（`object.cpp:4791`）的 T_STR 分支（`4826-4875`）：

1. `cplen = pyl_str_cplen_vm(vm, s)`，`slice_bounds(vm, cplen, sl, &lo, &hi, &st)`；
2. 若 `MARKF_STR_SIDE` 置位：
   - `st == 1`：
     - `hi <= lo` → 空串（现有 `pyl_str_new(vm, "", 0, false)`）；
     - 否则 `pyl_str_new(vm, s->data + offs[lo], offs[hi] - offs[lo], false)`；一次分配 + 一次 `memcpy`；
   - `st != 1`：
     - `scnt = slice_count(lo, hi, st)`；
     - 计算总字节 `total = Σ (offs[i+1] - offs[i])`，`i = lo + k*st`；
     - 一次性分配结果 `Str`（`sizeof(Str) + total + 1`），逐码点 `memcpy`；
     - 空结果走空串；
     - 负步长：`i` 从 `lo` 递减到 `hi`，偏移区间仍是 `offs[i]..offs[i+1]`，结果按递减顺序拼接；
     - 不再分配 `cplen * (sizeof(char*) + sizeof(uint32_t))` 的临时表，也不再解码整串。
3. 未置位：保持现有 ASCII 直达 / 从 0 扫到 `lo`/`hi` / 步长临时表逻辑。

### 6.4 方法注册

`src/runtime/methods.cpp`：

```cpp
// 扩展：为该字符串启用码点位置侧表（引擎专有）
static Value m_str_enable_side_table(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1)
    pyl_error(vm, EXC_TYPE, "_enable_side_table() takes no arguments (%d given)", nargs - 1);
  Str* s = as_str(vm, MSELF, "_enable_side_table");
  return pyl_str_pos_enable(vm, s) ? VAL_TRUE : VAL_FALSE;
}
```

在 `rt_register_methods` 的 `PK_STR` 区（`methods.cpp:3753-3791`）加：

```cpp
reg_method(vm, PK_STR, "_enable_side_table", m_str_enable_side_table);
```

`rt_register_methods` 末尾的 `rt_register_payload_types(vm)`（`methods.cpp:3951`）会为方法表里的每个名字生成 trampoline，`str` 子类与 `dir()` 自动可见。

### 6.5 文件/函数清单

| 文件 | 改动 |
|---|---|
| `src/pyl.h` | `GCObject.mark_flags` + `static_assert`；`MARKF_STR_SIDE`；`StrPosEnt`；VM 字段；`pyl_str_cplen_vm`/`pyl_str_pos_*` 声明 |
| `src/core/object.cpp` | 侧表实现（开放寻址/建/删/清/查/check）；`str_cplen` 改名 `str_cplen_slow`；`pyl_str_cplen_vm`；4 个调用点改 `_vm`；索引/切片快路径 |
| `src/core/gc.cpp` | `sweep_release` 删除条目；`gc_free_all` 整体清空；`gc_recount_payload` 加 `str_pos_bytes`；APICHECK 调用 |
| `src/runtime/methods.cpp` | `m_str_enable_side_table` + `reg_method` |
| `tests/suite/718_str_side_table.pyl` / `.out` | 新增脚本回归 |
| `tests/test_all.cpp` | 新增布局/侧表/GC 用例 |
| `docs/语言规范.md`、`docs/已知问题.md`、`docs/使用说明.md`、`docs/内存管理.md` | 实现时同步更新（见 §9） |

---

## 7. 复杂度与内存对照

设 N = 码点数，B = UTF-8 字节数，R = 切片结果码点数。

| 操作 | 未启用 | 已启用 |
|---|---|---|
| `_enable_side_table()` | — | O(B) 两遍扫描 + O(N) 内存 |
| `len(s)` | O(N)（ASCII O(1)） | O(1) 哈希探测 |
| `s[i]` | O(N + i)（ASCII O(1)） | O(1) + 结果串分配 |
| `s[a:b]` | O(b) 扫描（ASCII O(1)） | O(1) 查表 + O(b-a) 拷贝 |
| `s[a:b:st]` | O(N) + O(N) 临时表 | O(1) 查表 + O(R) 拷贝，无临时表 |
| 迭代 `for ch in s` | O(N) 顺序解码 | 不变（不走侧表；顺序解码已是 O(N)） |
| `find`/`count` 等 | 字节级 Two-Way | 不变（不读侧表） |
| 内存 | 0 | `4*(N+1)` 字节 + 表项 |

未启用串在 `len`/索引/切片热路径只多一次 `mark_flags` 位测试（`test` + 分支），没有哈希探测；这是把“是否启用”放在对象头而不是查表判断的主要收益。

与 `u32str` 的取舍：

- `u32str`：整串转 UTF-32，`len`/索引 O(1)、切片 O(结果)，数据 4B/码点；边界处要 `str(u)`。
- 侧表：保留原 `str`（UTF-8 3B/码点 + offs 4B/码点 ≈ 7B/码点 for CJK），只对显式启用的串付费，无类型边界转换。
- 建议：整串密集随机访问优先 `u32str`；只对少数热点 `str` 做 `_enable_side_table()`。

---

## 8. 测试计划（实现时执行）

### 8.1 脚本回归 `tests/suite/718_str_side_table.pyl`

- 返回语义：长非 ASCII → `True`；ASCII/短串/空串 → `False`；重复调用 → `True`。
- 64 字节边界：63/64/65 字节的非 ASCII 串分别 `False/True/True`（用不同字节数的字符构造）。
- 全码点对拍：先在不启用状态下生成 `ref = [s[i] for i in range(len(s))]`，启用后逐个比较；负下标 `-1`、`-len(s)`。
- 切片对拍：`s[a:b]`、`s[a:b:c]` 矩阵（含负 a/b/c、越界钳位、空区间），与启用前结果逐字节一致。
- 错误：`s[len(s)]` 仍 `IndexError`；非 `str` 接收者/多余实参 `TypeError`。
- `str` 子类：`class S(str)` 实例启用后方法与结果正常。
- GC：临时串启用后丢弃，`gc.collect()` 不崩溃；存活串跨 `gc.collect()` 后 `len`/索引/切片不变。
- 驻留串：`"中"*100` 启用后多次 `gc.collect()` 仍可用。
- 地址复用：循环创建/启用/丢弃短命长串，再启用新串，结果正确（覆盖旧条目替换路径）。
- 输出只打印摘要行（如 `enable`, `index`, `slice`, `gc` 的计数），避免 `.out` 过大；期望输出用 `./build/pylua tests/suite/718_str_side_table.pyl > 718_str_side_table.out` 生成（注意：需要错误/traceback 的用例按 runner 的 stdout/stderr 合并口径生成）。

### 8.2 C++ 单元测试 `tests/test_all.cpp`

新增 `test_str_side_table()`（放在 `test_str_fastsearch`/`test_str_slice_bounds` 附近，`test_all.cpp:4518-4605`），注册到 `T[]`（`test_all.cpp:6005-6006` 附近）：

- 布局：`sizeof(GCObject) == 16`、`offsetof(GCObject, tt) == 12`、`offsetof(GCObject, mark_flags) == 13`、`offsetof(GCObject, marked) == 14`；`sizeof(Str) == 24`。
- `pyl_str_pos_enable` 幂等；置位后再调用不新增条目。
- `pyl_str_cplen_vm(vm, s) == pyl_str_cplen(s)`（合法 UTF-8）。
- `offs` 不变式：`offs[0]==0`、`offs[cplen]==s->len`、严格递增。
- `gc_full(*vm)` 后不可达字符串的条目被删除：`vm->str_pos_n == 0`、`vm->str_pos_bytes == 0`。
- 存活字符串跨 `gc_minor`/`gc_full` 后 `mark_flags` 仍置位、`len` 正确。
- 地址复用循环：创建→启用→丢弃→`gc_full`，重复 100 次，`str_pos_n` 始终归零。
- 非法 UTF-8：用 `pyl_str_new` 构造含 `0xF5..0xFF` 的字节串，启用后 `pyl_str_cplen_vm` 与 `str_cplen_slow` 一致（按 `utf8_decode` 口径）。
- APICHECK 档：`pyl_str_pos_check` 全部通过。

### 8.3 门禁、压测与基准

实现阶段每轮：

```bash
./build.sh release
./build/tests
JOBS=4 tools/run_suite_parallel.sh
./build.sh check        # APICHECK / MOVE_CHECK
```

GC 相关再跑：

```bash
PYLUA_GC_STRESS=1 ./build/pylua --test-suite tests/suite
PYLUA_GC_POISON=1 ./build/pylua --test-suite tests/suite
```

基准：以 `benchmarks/bench_u32str.pyl` 的口径构造 1MB 级 CJK 串，比较启用前后的 `len`、随机 `s[i]`、`s[1000:5000]`、`s[::2]`。A/B 可用 `python -X utf8 tools/perf_ab.py base=<旧exe> new=build/pylua.exe --runs 8`；`_enable_side_table` 是运行时开关，更简单的做法是在同一脚本内分别计时启用前后。

---

## 9. 风险与缓解

| 风险 | 缓解 |
|---|---|
| 漏删条目 → `offs` 泄漏 / 地址复用假命中 | 唯一删除点 `sweep_release`；`gc_free_all` 整体清空；`mark_flags` 守卫使新对象不会查旧条目；APICHECK flag⇔entry/uid/offs 校验 |
| 热路径回归 | 未启用串只多一次 `mark_flags` 位测试；`len < 64` 不建表；基准覆盖未启用长串 |
| 内存膨胀 | opt-in；`4*(cplen+1)` 字节；payload 记账纳入 GC 触发；文档给出成本表 |
| `GCObject` 重排/字段顺序 | `mark_flags` 插入原填充字节，`sizeof/offsetof` 静态断言；全仓搜索位置化初始化；编译器捕获 |
| 未来 `T_STR` 可搬迁 | 在 `gc_copy_nursery` 加键迁移（`gc_uid_move` 同型）；`offs` 仍相对 `data`，只需改键 |
| 非法 UTF-8 口径不一致 | 侧表与 `pyl_str_cplen_vm` 使用现有 `utf8_decode`；`pyl_str_cplen` 不动；两套解码器统一另立任务 |
| OOM 半成品 | uid/表扩容先于 `offs` 分配；插入前容量已保证；失败不置位、不插入 |
| `mark_flags` 被颜色复位误清 | 颜色/年龄函数只写 `marked`；代码审查 + APICHECK 断言 |
| 侧表被误当根 | 不在 `gc_mark_roots`/`gc_trav_*` 中引用；文档明确“非根” |

实现时需要同步更新的现有文档：

- `src/pyl.h:195-197` 的“16B 对象头”注释；
- `docs/内存管理.md`（对象头/侧表/uid 表相关段落，agent 标注约 `:50`、`:111`）；
- `docs/语言规范.md:28-29`（复杂度弱点与建议）与 `:100`（方法列表）；
- `docs/已知问题.md:54`（字符串 O(N²) 描述）；
- `docs/使用说明.md:152`（`str` 弱点与 `u32str` 建议）；
- 必要时 `技术方案.md:95`（`Str`/`u32str` 架构概述）。

---

## 10. 实施阶段（未来）

| 阶段 | 内容 | 验收 |
|---|---|---|
| P0 | `GCObject.mark_flags` + `static_assert`；`StrPosEnt`/VM 字段；`pyl_str_pos_enable/erase/clear/offsets`；`_enable_side_table` 注册 | 布局静态断言；suite 718 的返回语义/边界；C++ 布局用例 |
| P1 | `pyl_str_cplen_vm`；`pyl_len`/`pyl_getitem`/`pyl_trygetitem`/`slice_container` 接入 | 全码点/切片对拍；未启用路径回归 |
| P2 | payload 记账 + `gc_recount_payload`；APICHECK `pyl_str_pos_check` | APICHECK 全绿；GC 压力/投毒 |
| P3 | suite/C++ 用例补齐；文档同步；基准 | 全量门禁 + 性能对比 |

每个阶段一个提交；按仓库习惯，阶段内集中改完再 `build.sh release` + tests + suite + check；GC 相关阶段额外跑 `PYLUA_GC_STRESS=1` / `PYLUA_GC_POISON=1`。

---

## 11. 相邻优化（2026-12-15 已实施四项）

以下侧表同族优化已于 2026-12-15 实施：

- `pyl_str_cplen` 全量改为 VM 感知：所有调用点迁移到 `pyl_str_cplen_vm(VM&, Str*)`（含 `center/ljust/rjust/zfill`、`format`、`u32str`、`csv`、`regex` 等），旧 `pyl_str_cplen(Str*)` 已移除；
- `find`/`rfind`/`index`/`count`/`startswith`/`endswith` 窗口（`find_window`）启用侧表时直接用 `cplen`/`offs` 换算字节区间；
- `format` 字符串精度截断（`str.format`/`format()` 与 `%s`/`%r`）启用侧表时直接取 `offs[prec]`；
- 两套 UTF-8 解码器统一为 `pyl_utf8_decode_tolerant`（`utf8_decode`/`pyl_utf8_get` 同一实现）；
- 追加：`pyl_str_cp_to_byte_vm`（码点→字节 O(1)）、`regex` 的 `re_bounds_units`/`match_span_unit`（`pos/endpos` 与 match span 单位换算）、`str.insert_boundaries` 直接按 `offs` 迭代码点边界。

以下仍不在本轮范围：

- 迭代 `for ch in s` 使用偏移表（顺序解码已是 O(N)，收益有限）；
- 侧表统计暴露到 `gc.stats()`（当前只记 `str_pos_bytes`，不新增公开字段）；
- 未来 `T_STR` 搬迁白名单化后的键迁移与地址代际方案。

---

## 12. 本轮改动声明

本轮只新增本文档：

- 不修改 `src/`、`tests/`、`stdlib/`、`build.sh`、ABI 头或现有文档；
- 不构建、不跑门禁；
- 实现检查单见 §10，API/数据结构/GC 契约以本文为准。

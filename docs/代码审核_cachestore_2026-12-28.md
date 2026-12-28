# 代码审核：`_cachestore` 模块（2026-12-28）

- **范围**：内置原生模块 `_cachestore`（`src/runtime/cachestore_mod.h`、`src/runtime/cachestore_mod.cpp`），含注册入口（`src/runtime/rt_lifecycle.cpp:868`）、`MISS` 哨兵驻留串（`src/core/string.cpp:90`）、脚本前端 `stdlib/cache.pyl` 与原生接口的契约边界，以及设计/实现说明 `docs/缓存注解使用说明.md §13.3`（原设计文档已合并）。
- **基线**：分支 `fiber`，HEAD `fb6efedd`；工作区干净。
- **方式**：只读代码审核；复现探针写在仓库外 `C:\Temp\p_cs_audit.pyl` / `p_cs_audit2.pyl` / `p_cs_audit3.pyl`，用仓库现有 `build/pylua.exe` 运行。
- **结论**：**无 FATAL / HIGH**（未发现越界读写、GC 根悬垂或原生重入漏防；所有 `cs_set`/`cs_unlink` 目标均有尺寸校验，`RootScope` + 忙守卫 + 回调后重取纪律完整）。发现 **MEDIUM 1 项、LOW 6 项、PERF 2 项、DOC 1 项、INFO 2 项**。

---

## 1. 覆盖度（如实声明）

### 1.1 已通读

| 文件/材料 | 说明 |
|---|---|
| `src/runtime/cachestore_mod.cpp` | 全文件 650 行逐行通读：store/node 布局、`CsBusyGuard`、`cs_as_store`/`cs_node_in_store`、`cs_get`/`cs_put`/`cs_evict`/`cs_purge_expired`/`cs_clear`/`cs_new`/`cs_info` 及注册入口 |
| `src/runtime/cachestore_mod.h` | 注册声明 |
| `src/runtime/rt_lifecycle.cpp` | `_cachestore` 注册表项 |
| `src/core/string.cpp`、`src/pyl.h` | `RID_CS_MISS` 驻留哨兵；`RootScope`/`Root`/`Handle`/`list_push`/`dict_*`/`gc_alloc`/`gc_safepoint` 契约 |
| `src/core/obj_dict.cpp`、`src/core/obj_primitives.cpp`、`src/core/obj_containers.cpp`、`src/mm/gc.cpp` | 核对 `dict_get/dict_set/dict_del/dict_del_at/dict_clear`、`v_as_int64/v_as_double_chk`、分配是否产 GC 点、写屏障行为 |
| `stdlib/cache.pyl` | 仅核对与原生接口的调用契约（`new/get/put/evict/info/purge_expired/MISS`、参数域、注册表生命周期），未做前端装饰器逻辑的全量复审 |
| `tests/suite/750_cachestore_reentry.pyl`、`758_cachestore_validate.pyl`、`765_audit_cache_more.pyl` | 现有回归覆盖点 |
| `docs/缓存注解使用说明.md §13.3` | 设计契约核对（原设计文档已合并） |

### 1.2 未覆盖

- 未运行全量 `tests` / `suite` / `build.sh check` 门禁（本次为模块级只读审核，仅运行探针与 `758` 现有用例）。
- 未审计 `stdlib/cache.pyl` 的完整装饰器/异步 single-flight/注册表逻辑（只核对了它传给 `_cachestore` 的参数与返回值使用）。
- 未做性能基准测量，PERF 项为静态代码观察。

---

## 2. MEDIUM

### M-01 `cs_touch` 与 `cs_purge_expired` 摘链前缺少 `cs_node_in_store` 成员校验（H27 加固遗漏）

**位置**
- `src/runtime/cachestore_mod.cpp:203-208` `cs_touch`（内部调用 `cs_unlink`，无成员校验）
- `src/runtime/cachestore_mod.cpp:353` `cs_get` 命中路径 `cs_touch(vm, st, node)`
- `src/runtime/cachestore_mod.cpp:396` `cs_put` 命中路径 `cs_touch(vm, st, node)`
- `src/runtime/cachestore_mod.cpp:578-579` `cs_purge_expired`：`dict_del_at(...)` 后直接 `cs_unlink(vm, st, node)`

**对照**
H27 已给 `cs_drop_node`（`:215,226`）、`cs_put` 淘汰循环（`:424`）、`cs_evict`（`:494`）都加了 `cs_node_in_store(st, node)` 校验，但 `cs_touch` 路径与 `cs_purge_expired` 没有加。

**机理**
- `cs_is_node_val` 只校验“`T_LIST` 且 `size == 5`”。map 中的值若是一个合法形状但**不在 LRU 链上**的节点（脚本篡改 `store[0][k] = [k, v, expire, None, None]`；或下方 L-01 的异常键导致 map/链分叉后残留的节点），`cs_touch` / `cs_unlink` 会把 `prev/next == None` 解释为“链表唯一节点”，于是 `cs_unlink` 把 `store[CS_HEAD]` / `store[CS_TAIL]` 直接写成 `None`，**静默清空整条 LRU 链**，而 map 仍保留全部条目。
- 后果：链表与 map 分裂；之后 `put` 的淘汰循环从 `head` 开始，遇到 `head == None` 立即 `break`（`:409-411`），有界缓存不再淘汰任何“失链”条目，`currsize` 可长期超过 `maxsize`；后续 `get` 又会把单个节点重新挂成唯一头尾，LRU 顺序彻底失真。
- 无内存越界（所有写点尺寸已校验），属于 H27 同类的“错链摘除”不变量破坏。

**探针**（`C:\Temp\p_cs_audit.pyl` probe1、`p_cs_audit3.pyl` probe7/probe8）

```text
# probe1: 伪造过期节点后 purge_expired
before (0, 0, 10, 2) head a tail b
removed 1 head None tail None
info (0, 0, 10, 2)

# probe7: get 命中伪造节点
before head a tail b info (0, 0, 10, 3)
get y -> v
after head y tail y info (1, 0, 10, 3)

# probe8: maxsize=2 失链后继续 put，currsize 保持 3 不再淘汰
after wipe head y tail y info (1, 0, 2, 3)
after put c info (1, 0, 2, 3) head c
after put d info (1, 0, 2, 3) head d
```

**修复建议**
- `cs_touch` 入口先做 `if (!cs_node_in_store(st, node)) return;`（或返回 bool 让调用方决定是否按未命中处理）。
- `cs_purge_expired` 在 `cs_unlink` 前加 `if (cs_node_in_store(st, node))`（map 条目仍照删，避免残留）；与 `cs_drop_node`/`cs_evict` 对齐。
- 回归用例建议：在 `758_cachestore_validate.pyl` 风格下新增“合法 5 元伪造节点 + get/put 命中/purge_expired”用例，断言 `store[1]/store[2]` 不被清空、`info().currsize` 与 `maxsize` 约束保持。

---

## 3. LOW

### L-01 `dict_del` 返回值被忽略：异常哈希键导致 map 与 LRU 链分叉

**位置**
- `src/runtime/cachestore_mod.cpp:421`（`cs_put` 淘汰循环）、`:491`（`cs_evict`）、`:222`（`cs_drop_node`）

**机理**
- `cs_evict` 先 `dict_get(key)` 命中，再 `dict_del(key)`，但忽略 `dict_del` 的 bool 返回值；`cs_drop_node` 与淘汰循环同样忽略。若键的 `__hash__`/`__eq__` 有状态或抛错模式变化（如 `dict_get` 时哈希命中、`dict_del` 时哈希值变化/查找失败），`dict_del` 返回 false 不删 map，但后续仍把节点从链表摘除（`cs_node_in_store` 为真时）。
- 结果：map 保留条目而节点不在链上；`elive` 不下降，`get` 该键会反复走过期/命中路径，`purge_expired` 还可能触发 M-01 的清链后果。`cs_evict` 还返回 `True`（实际 map 未删）。
- 注：`cs_evict` 用调用方 `s_key` 做 `dict_del`，`cs_drop_node` 用 `node->items[ND_KEY]`，两处键来源不一致，状态键下行为也会不同。

**探针**（`C:\Temp\p_cs_audit.pyl` probe5）

```text
after put info (0, 0, 10, 2)
evict returned True info (0, 0, 10, 2)
head n tail n
```

**修复建议**
- 只在 `dict_del(...) == true` 后摘链；返回 false 时保留链上节点（或按 `node->items[ND_KEY]` 重试并校验）。
- `cs_evict` 返回值按实际删除结果返回。
- 正常键（str/int/稳定哈希）不受影响；属于异常键鲁棒性项。

### L-02 `purge_expired(store, limit<=0)` 在 store 校验与忙守卫之前提前返回

**位置**：`src/runtime/cachestore_mod.cpp:538-543`

**机理**：`limit` 解析后 `if (limit <= 0) return pyl_int(vm, 0);` 位于 `RootScope`/`cs_as_store`/`cs_check_idle` 之前。
- 非法 store：`_cachestore.purge_expired(123, 0)` 返回 `0`，`limit=1` 才抛 `TypeError`，参数校验不一致。
- 忙窗口内重入：在用户 `__hash__` 回调里调用 `purge_expired(store, 0)` 会静默返回 `0`，绕过 `CsBusyGuard` 的重入拒绝（`limit>0` 才报 `reentrant ...`）。

**探针**（`C:\Temp\p_cs_audit.pyl` probe2）

```text
bad store limit=0 returned 0
bad store limit=-5 returned 0
bad store limit=1 raised TypeError cachestore: purge_expired expects a cache store
```

**修复建议**：把 `limit <= 0` 的提前返回移到 `cs_as_store` + `cs_check_idle`（或至少 store 校验）之后；或先统一校验参数再进临界段。

### L-03 `maxsize` / `purge_expired` 的 `limit` 不接受 BigInt，与脚本前端 `int` 口径不一致

**位置**
- `src/runtime/cachestore_mod.cpp:262`（`new` 的 `v_as_int64(ARG(0), &maxsize)`）
- `src/runtime/cachestore_mod.cpp:539`（`purge_expired` 的 `v_as_int64(ARG(1), &limit)`）
- 前端 `stdlib/cache.pyl:28-35` `_norm_maxsize` 只检查 `isinstance(maxsize, int)`

**机理**：`v_as_int64` 对 BigInt 恒返回 false（`src/core/obj_primitives.cpp:21-40`）。前端 `@Cacheable(maxsize=1 << 80)` 在装饰期通过校验，首次调用 `_cachestore.new(1<<80, ttl)` 时抛 `TypeError: cachestore: maxsize must be an int or None`；`cache_purge(limit=1<<80)` 同理。

**探针**（`C:\Temp\p_cs_audit.pyl` probe4、`p_cs_audit2.pyl` probe4c）

```text
big maxsize err TypeError cachestore: maxsize must be an int or None
f raised TypeError cachestore: maxsize must be an int or None
```

**修复建议**：原生侧对 BigInt 走饱和/范围处理（超出 int64 的 maxsize 视为无界或报明确 `OverflowError`/`ValueError`），或前端 `_norm_maxsize` 限制在 int64 范围并报一致错误。

### L-04 原生 `new` 未校验 `ttl` 值域，直接调用与前端语义不一致

**位置**：`src/runtime/cachestore_mod.cpp:267-273`

**机理**：`v_as_double_chk` 接受负数、`NaN`、`inf`，`v_as_int64` 接受 bool。
- `ttl=NaN`：`expire = now + NaN = NaN`，`exp >= 0.0 && now >= exp` 恒 false，条目永不过期（`purge_expired` 也删不掉）。
- `ttl<0`：`put` 仍建节点但 `get` 立即判过期返回 `MISS`。
- `new(True)` 被当作 `maxsize=1`，`new(10, True)` 被当作 `ttl=1.0`；前端 `cache.pyl` 明确拒绝 bool / 负数 / NaN。
- 由于 `_cachestore` 是私有模块且前端已做校验，实际风险局限于直接调用或未来新增调用方；属于契约收紧项。

**探针**（`C:\Temp\p_cs_audit.pyl` probe4）

```text
nan ttl get 1
neg ttl get __pylua_cachestore_MISS_sentinel_v1__
bool maxsize info (0, 0, 1, 0)
bool ttl get 1
```

**修复建议**：原生 `new` 与前端对齐：拒绝 bool、负数与非有限 ttl（`ttl != ttl || ttl < 0 || ttl == inf`），或在设计文档明确原生层不校验、由前端负责。

### L-05 `cs_put` 在 `dict_set` 失败前已执行淘汰，失败的 put 会留下部分写入副作用

**位置**：`src/runtime/cachestore_mod.cpp:384`（先 `dict_get`）、`:400-430`（淘汰循环）、`:451`（`dict_set`）

**机理**：新键路径先按 `maxsize` 淘汰旧条目，再创建节点并 `dict_set`。常见失败（不可哈希键）会在前面的 `dict_get` 就抛错（无副作用）；但若 `dict_get` 成功而 `dict_set` 抛错（如键的 `__hash__` 第一次正常、第二次抛错，或 `__eq__` 抛错，或插入 rehash/`dict_make_generic` 时 OOM），被淘汰的条目已经丢失，而 `put` 最终抛异常。

**探针**（`C:\Temp\p_cs_audit2.pyl` probe3b）

```text
before (0, 0, 2, 2)
put raised RuntimeError hash boom
after (0, 0, 2, 1) get a __pylua_cachestore_MISS_sentinel_v1__ get b 2
```

**修复建议**：可在淘汰前预检键（至少先调用一次 `pyl_hash` 或构造节点/`dict_set` 顺序调整），或接受为文档化行为（私有模块、异常键场景）。若调整顺序，注意保持“先 map 后链”的现有重入一致性纪律。

### L-06 `cs_inc` 的 `n + 1` 在 `hits/misses` 被篡改为 `INT64_MAX` 时有符号溢出 UB

**位置**：`src/runtime/cachestore_mod.cpp:162-168`（`n + 1` 在 `:165`）

**机理**：store 是普通 list，脚本可写 `store[3] = 2**63 - 1`（Int64 对象，`cs_int_field` 接受）。下一次命中/未命中执行 `n + 1`，C++ 有符号溢出为未定义行为（通常回绕为 `INT64_MIN`）。正常调用不可能达到该量级，属健壮性项。

**修复建议**：`if (n == INT64_MAX) nv = pyl_int(vm, n); else nv = pyl_int(vm, n + 1);` 或先转 uint64/饱和处理。

---

## 4. PERF

### PERF-01 热路径重复结构校验与重复根槽操作

- `cs_get` 命中路径每调用一次约执行 **6 次 `cs_as_store`**（`:308/:314/:320/:347` + `cs_inc` 内 `:163/:166`），每次都要做类型检查与 30 字节 `memcmp`（`cs_is_magic`）；`cs_put`/`cs_evict` 同样多处重复校验。
- `cs_int_field`（`:128-134`）每次调用外层 `root_arg<List>` 临时根 + 函数内再建 `Root<List>`，一次统计递增做 2 次 pin/unpin；`cs_get` 命中路径至少 1 次 `cs_inc`。
- `cs_new` 用 `pyl_new_list_tmp` + 10 次 `list_push` 构造 10 元素 store（`:275-294`），触发一次 8→16 扩容；可用 `pyl_new_list_n(10)` 或预留容量。
- 建议：在确认中间无用户回调/GC 点的段落（如 `cs_touch` 后到 `cs_inc` 前）复用已校验的 `st`；把 `cs_int_field` 改为直接接收 `List*` + 已存在的根，减少重复 pin 与 `memcmp`。需保持 H27 的“跨回调后重取重验”语义不变。

### PERF-02 `cs_node_in_store` 线性扫描使 `evict` / 过期 `get` 为 O(n)

- `cs_node_in_store`（`:110-126`）从 `head` 线性遍历；`cs_evict`（`:494`）、`cs_drop_node`（`:226`）对任意键节点调用它，因此 `evict(key)` 与“命中过期条目后的 get”在长链下是 O(n)（`cs_put` 淘汰头部时首节点即命中，为 O(1)）。
- 默认 `maxsize=128` 影响有限；无界 store 或大 maxsize 下每次 `evict` 成本线性增长。若需优化，可在节点上加“是否在链上”标记位或维护代际/双链校验，而非全链扫描。

---

## 5. DOC

### DOC-01 原设计文档 §4.2 的 store 布局未包含 `CS_BUSY` 字段与忙守卫语义（已在合并后的使用说明 §13.3 同步）

- 原设计文档写的布局是 9 个槽：`[map, head, tail, hits, misses, maxsize, ttl, magic, scan_pos]`；合并后的 `docs/缓存注解使用说明.md §13.3` 已同步为 10 槽（含 `busy`）。
- 实现自 `f3935a88` 起为 10 个槽（`src/runtime/cachestore_mod.cpp:18-30`），末尾增加 `CS_BUSY = 9`（`busy` 标志）与 `CsBusyGuard`（原生更新窗口内拒绝同一 store 重入，抛 `RuntimeError: cachestore: reentrant ... during native update`）。设计文档 §4.2 未同步该字段与重入行为说明；`docs/标准库说明.md` 的 API 表也未提及忙守卫。
- 建议更新设计文档布局与“根与重入纪律”小节，避免后续维护者按 9 槽布局理解或误删字段。

---

## 6. INFO

### INFO-01 `magic` 可从 `store[7]` 复制，结构校验不是身份认证

- `cs_as_store`（`:85-100`）校验 size==10、magic 字符串内容、map 为 dict、head/tail 为 None 或 5 元 list；`cs_is_node_val` 校验节点 size==5。脚本可读取 `store[7]` 构造同形状伪造 store。
- 但所有写入点都按校验后的 size 下标访问（`cs_set` 仅写 0..9 或 0..4，`prev/next` 写前校验节点形状），因此伪造 store 最多造成逻辑异常，不会越界读写。属可接受的设计取舍，记录备查。

### INFO-02 `get(..., refresh)` 的真值判断在忙窗口内执行

- `cs_get` 在 `CsBusyGuard` 构造后执行 `pyl_truthy(vm, ARG(2))`（`:310-313`）。若 `refresh` 实参对象的 `__bool__`/`__len__` 回调里调用同一 store 的 `_cachestore` API，会命中忙守卫抛 `RuntimeError: reentrant ...`；与“原生更新窗口拒绝重入”的设计一致，非缺陷，记录其可观察行为。

---

## 7. 建议回归用例（修复时配套）

1. **合法 5 元伪造节点 + `get`/`put` 命中 + `purge_expired`**（对应 M-01）：断言 `store[1]/store[2]` 未被清空，`info().currsize` 与 maxsize 淘汰行为保持。
2. **`purge_expired(非法 store, 0/-1)`**（对应 L-02）：断言抛 `TypeError`；以及忙窗口内 `purge_expired(store, 0)` 抛 `RuntimeError`。
3. **`@Cacheable(maxsize=1<<80)` 首次调用**（对应 L-03）：断言与前端校验口径一致（不再从原生抛 `TypeError: maxsize must be an int or None`，或前端装饰期即报错）。
4. **`_cachestore.new(10, float('nan'))` / `new(10, -1)` / `new(True)`**（对应 L-04）：按修复后的契约断言拒绝或明确语义。
5. **有状态 `__hash__` 键的 `put`/`evict`/`purge_expired`**（对应 L-01、L-05）：断言 map 与链一致、失败 put 不误删旧条目。

---

## 8. 总评

`_cachestore` 的原生实现整体纪律较好：store/node 全用 GC 托管 list/dict，无新 GC 类型；跨 `__hash__`/`__eq__` 回调的根槽与指针重取覆盖完整；忙守卫（`CS_BUSY`）阻止了同一 store 的原生窗口重入；所有写点均有形状/尺寸校验，未发现内存安全问题。主要遗留是 H27 加固在 `cs_touch` 与 `purge_expired` 两处摘链点的遗漏（M-01），以及若干参数校验/异常键一致性/文档同步的 LOW 项。

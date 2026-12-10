## Context

`str` 内部是 UTF-8，`Str.len` 只缓存字节数；唯一已有码点缓存是 `GC_ASCII` 位。非 ASCII 串目前 `len(s)` 每次全串解码，`s[i]` 先扫 cplen 再从头解码，`s[a:b]` 要扫到 b，`step != 1` 还要分配 `12 * cplen` 的临时偏移表。

用户要求：新增 `_enable_side_table()` 方法为单个字符串显式启用侧表，缓存码点长度与每个码点的字节位置；同时给 `GCObject` 增加一个 `uint8_t` 标记字节（作为第二组 marked 标志），其中一位作为「该 str 已启用侧表」的标记。已确认：
- **本轮只产出计划/设计文档，零源码改动**；
- 方法名 `_enable_side_table()`，返回 bool；
- 仅非 ASCII 且 `len >= 64` 字节的串实际建表；
- `GCObject` 布局采用 **next / size / tt / marked2 / marked**，`marked2` 占用 offset 13 的原填充字节，`sizeof(GCObject)` 保持 16B。

## 交付物

新建 [`docs/str侧表优化设计_2026-12-10.md`](D:\RSocket\PyOnLua\docs\str侧表优化设计_2026-12-10.md)，中文，风格对齐 `缓存注解设计_2026-12-09.md` / `ORM兼容架构设计_2026-12-09.md`。本轮不修改源码、测试或现有文档。

## 文档结构

### 1. 背景与目标 / 非目标
- 现有复杂度与热点；目标：启用后 `len` O(1)、`s[i]` O(1)+结果分配、连续切片 O(结果长度)、步长切片不再建 12×cplen 临时表。
- 非目标：不改 `Str` 布局、不为所有串自动建表、不改语义、不新增 ABI、不替代 `u32str`。

### 2. API 语义
- `s._enable_side_table() -> bool`：
  - 非 ASCII 且 `s->len >= 64`：建表、置 `GC2_STR_SIDE`、返回 `True`；重复调用返回 `True`；
  - ASCII（`GC_ASCII` 或全字节 < 0x80）：`False`；
  - `< 64` 字节：`False`；
  - 非 `str` 接收者/多余实参：`TypeError`；分配失败：`MemoryError` 且不置位、不留条目；
  - `str` 子类经 `method_trampoline` 的 `payload_self`（methods.cpp:3520-3538）作用到载荷 `Str`。
- 示例、错误/边界表；说明是引擎专有方法（非 CPython），与 `byte_len`/`insert_boundaries` 同类。

### 3. `GCObject` 头部扩展（本次新增重点）
- 新布局与偏移图：
  ```cpp
  struct GCObject {
    GCObject* next;   // 0..7
    uint32_t size;    // 8..11
    uint8_t tt;       // 12
    uint8_t marked2;  // 13  ← 新字段，占用原 tt/marked 之间的 1B 填充
    uint16_t marked;  // 14..15
  };
  static_assert(sizeof(GCObject) == 16, "对象头必须保持 16B");
  ```
  `marked` 偏移仍为 14、`tt` 仍为 12；`Str`/`Bytes`/`U32Str` 的 `data[]` 偏移全部不变。
- `marked2` 是**持久辅助标志字节**，不属于三色/年龄状态：
  - `GC2_STR_SIDE = 1u << 0`：该 `Str` 已启用码点位置侧表；bits 1..7 保留（默认必须为 0）；
  - 颜色/年龄复位函数（`gc_nursery_finish`、`gc_nursery_reset_colors`、`sweep_survive_major` 等）只重写 `marked`，不得触碰 `marked2`；
  - 分配路径（`gc_alloc_tmp`/`gc_alloc`/`gc_alloc_old_nothrow`）均 `memset` 整对象，`marked2` 初始为 0；`gc_copy_nursery` 的整对象 `memcpy` 会随头部复制（T_STR 当前不搬迁）；
  - 不进入 `.plc` 序列化、不暴露给插件 ABI，无 PLC 版本/ABI 变更。
- 不变量：`marked2 & GC2_STR_SIDE` ⇔ 侧表存在该 `Str*` 的活条目。`_enable_side_table` 只在插入成功后置位；对象死亡由 `sweep_release` 删除条目（无需清位，对象即将释放）；池地址复用后新对象 `marked2=0`，天然不会误命中旧条目。
- 实现前检查：全仓确认没有 `GCObject` 位置化聚合初始化/`offsetof` 依赖；用 `static_assert` 锁 16B；`tests/suite/716_gcobject16_uid.pyl` 继续覆盖 16B 前提，新增布局/标志断言用例。

### 4. 侧表数据结构
- per-VM 开放寻址表（模板照抄 `GC::uids`，gc.cpp:247-422）：
  `StrPosEnt { Str* s; uint64_t uid; uint32_t cplen; uint32_t* offs; }`；`offs[cplen+1]`，`offs[0]=0`、`offs[cplen]=s->len`；`uid` 用于 APICHECK/地址复用防御。
- VM 冷区（pyl.h:1013 后）加 `str_pos/str_pos_cap/str_pos_n/str_pos_tomb/str_pos_bytes`；懒分配、50% 负载、墓碑；`erase` 只打墓碑不分配，整理只在 `_enable_side_table` 入口。
- 建表两遍：先 `pyl_utf8_get`（pyl.h:1591，string.cpp 的 `pyl_str_cplen` 同源解码器）数码点，再分配 `4*(cplen+1)` 填偏移；保证非法 UTF-8 口径与现有 `pyl_str_cplen` 一致（注意 object.cpp 现有 `utf8_decode` 对 0xF5..0xFF 的处理与 `pyl_utf8_get` 不同，热路径统一走 `_vm` 版本）。
- 内存示例（CJK 3B/码点 → 4B/码点开销）；拒绝方案：给 `Str` 加 cplen 字段、PEP 393/UTF-32、固定直映射 512 槽、自动惰性缓存。

### 5. GC 生命周期
- T_STR 不在搬迁白名单（gc.cpp:4067-4089），`Str*` 从分配到 `sweep_release` 稳定。
- 唯一释放点 `sweep_release`（gc.cpp:1552）：在 1592 行驻留串摘除旁/1633 行 `gc_uid_erase` 旁调 `pyl_str_pos_erase`，释放 offs 并 `gc_payload_sub`；erase 不得分配/抛错。
- `gc_free_all`（gc.cpp:3569-3602）绕过 per-object sweep：在 3601 行 `gc_uid_clear` 旁整体 `pyl_str_pos_clear`（只释放 offs/表，不解引用已死 `Str*`）。
- 侧表不是根、不参与 mark/trav；不得在 mark 期清理（`gc_revive_interned_str` 可复活垂死驻留串，gc.cpp:426-432）。
- payload 记账：建表 `gc_payload_add`、erase `gc_payload_sub`；`gc_recount_payload`（gc.cpp:1837-1855）末尾加 `n += vm.str_pos_bytes`。
- APICHECK：`pyl_str_pos_check` 校验「flag ⇔ 条目」「uid 匹配」「cplen 与慢扫一致」「offs 单调且末项==len」「无重复键」；挂在 `gc_debug_validate` 之后。

### 6. 热路径接入点
- `string.cpp`：拆 `str_count_cp`；`pyl_str_cplen(Str*)` 保留为无表慢路径；新增 `pyl_str_cplen_vm(VM&, Str*)`（先测 `marked2` 位）；新增 `pyl_str_pos_enable/offsets/erase/clear/bytes/check`。
- `object.cpp`：删除静态 `str_cplen`，4 个调用点改 `pyl_str_cplen_vm`：`pyl_trygetitem`:3411、`slice_container`:4828、`pyl_getitem`:5128、`pyl_len`:5797。
- 索引：`pyl_getitem`/`pyl_trygetitem` 的 T_STR 分支在边界检查后，若 `marked2 & GC2_STR_SIDE`，直接用 `offs[idx]..offs[idx+1]` 建结果串。
- 切片：`slice_container` T_STR 分支（4826-4875）若标志置位：
  - `step==1`：`offs[lo]..offs[hi]` 一次 `pyl_str_new`/memcpy；
  - `step!=1`：按选中码点总字节一次分配结果串并逐段 memcpy，不再分配 8+4 字节/码点的临时表、不再解码整串。
- `methods.cpp`：`m_str_enable_side_table` 放 3746 的 `m_str_byte_len` 旁；3791 行注册 `reg_method(vm, PK_STR, "_enable_side_table", ...)`；`rt_register_methods` 末尾的 `rt_register_payload_types`（3951）自动建 trampoline。
- `gc.cpp`：`sweep_release`、`gc_free_all`、`gc_recount_payload` 三处；不新增 TypeTag。
- 不在本轮做：`pyl_str_cplen` 全量签名改造、`find` 窗口的 `sf_cplen`/`sf_cp_to_byte`、迭代、format 精度——列为后续可选项。

### 7. 复杂度与内存对照表
- `len`、`s[i]`、`s[a:b]`、`s[a:b:st]` 建表前后；建表 O(n)、`4*(cplen+1)` 字节 + 表项；ASCII/短串零成本；未启用串热路径只多一次 `marked2` 位测试（无表查找）。
- 与 `u32str` 的取舍：侧表保留 UTF-8 原串、按对象付费、无类型边界转换；`u32str` 适合整串密集操作。

### 8. 测试计划（写进文档，未来实现时执行）
- 新增 `tests/suite/718_str_side_table.pyl` + `.out`：返回语义、幂等、ASCII/短串/64B 边界、全码点索引对拍、负索引、连续/步长/负步长/越界切片对拍、`str` 子类、临时串 `gc.collect()` 后无崩溃、驻留串存活、GC 前后标志/结果稳定。
- `tests/test_all.cpp` 加 C++ 用例：`sizeof(GCObject)==16`、`offsetof(marked)==14`、`offsetof(marked2)==13`；`pyl_str_pos_enable` 幂等；offs 不变式；`pyl_str_cplen_vm == pyl_str_cplen`；`gc_full` 后 `vm->str_pos_n/bytes` 归零；地址复用循环；非法 UTF-8；APICHECK 档全绿。
- 门禁：`./build.sh release`、`build/tests.exe`、`JOBS=4 tools/run_suite_parallel.sh`、`./build.sh check`（含 APICHECK/MOVE_CHECK）；GC 相关再跑 `PYLUA_GC_STRESS=1`、`PYLUA_GC_POISON=1`。
- 基准：`benchmarks/bench_u32str.pyl` 口径的 1MB 级 CJK 串 `len`/随机 `s[i]`/`s[1000:5000]`/`s[::2]` 建表前后对比。

### 9. 风险与缓解、实施阶段
- 风险：漏删 → APICHECK flag⇔entry/uid/offs 校验；热路径回归 → 仅 `marked2` 位测试；内存膨胀 → opt-in + payload 记账；`GCObject` 重排 → `static_assert` + 编译器暴露位置初始化；未来 T_STR 可搬迁 → 在 `gc_copy_nursery` 加 `gc_uid_move` 式改键钩子。
- 阶段：P0 `GCObject.marked2` + 表/建/删/清 + 方法；P1 len+索引+切片；P2 记账+APICHECK；P3 测试/文档/基准；每阶段一提交、统一跑门禁。
- 实现时需同步更新的文档：`src/pyl.h:184` 的 16B 头注释、`docs/内存管理.md` 的对象头/侧表描述、`docs/语言规范.md:28-29`/`:100`、`docs/已知问题.md:54`、`docs/使用说明.md:152`。

## Verification

- 写完后逐条核对文档中的 `file:line` 锚点与当前 HEAD 一致。
- `git status --short` 仅出现新增的 `docs/str侧表优化设计_2026-12-10.md`，确认零源码改动。
- 本轮不构建；实现检查单给出未来门禁命令。
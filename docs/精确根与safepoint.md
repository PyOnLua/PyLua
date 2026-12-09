# 精确根与显式 Safepoint

> 分支：`newgc`（2026-12-05 起；2026-12-08 复核）
> 状态：已实现；旧 keep 表与相关水位 API 已删除。插件 ABI 当前为 **v8**（`pyl_value` = 立即数或句柄，句柄即根）。
> 相关：[内存管理](内存管理.md) · [技术方案](../技术方案.md) · [字节码规范](字节码规范.md)

---

## 1. 结论

PyLua 的根模型从“**栈即根 + 保活表兜底**”改为“**精确根 + 显式 safepoint**”：

- **解释器寄存器/实参栈**与**协程 handle 根区**是仅有的临时根来源；C 栈永不扫描。
- `gc_alloc` **不再自动入根**；分配产物必须立即写入扫描区或 `HandleScope`。
- GC **只在显式 safepoint** 发生：解释器重入/分配 handler 尾部的 `gc_safepoint_blocked`、回边 poll、调用点 poll、旧字节码 `OP_SAFEPOINT`（2026-12-09 起新 codegen 不发射）、native `pyl_gc_poll`、显式 `gc.collect()`。
- 旧 `keep` 表、`keep_mark` 水位、`keep_trim`、`gc_check_tail`、`KeepRelease`、`gc_keep_host_flush` **全部删除**。

---

## 2. 数据结构

### 2.1 Coroutine

```cpp
struct Coroutine {
  Value* stack; uint32_t stacksize, stack_top, dead_wm;  // 解释器寄存器/实参（精确扫描窗）
  Value* roots; uint32_t roots_n, roots_cap;             // native/host HandleScope 根槽
  ...
};
```

- `stack[0, stack_top)`：所有槽都是合法 `Value`；`dead_wm` 保证 `[dead_wm, stacksize)` 恒 `VAL_NONE`。
- `roots[0, roots_n)`：`Handle` 是槽下标（数组扩容不失效）；GC 与解释器栈同等扫描。
- 根区归属协程：`pyl_resume`/内联 resume 切换 `vm.co` 时根区随协程走；跨协程持有值必须 `Engine::hold`。

### 2.2 Handle / HandleScope

```cpp
struct Handle { uint32_t idx; Value get(const VM&) const; void set(VM&, Value) const; };
using HandleScope = RootScope;   // roots_n 水位 + LIFO 收口
```

- `RootScope`/`PinGuard`/`Rooted<T>`/`IterGuard` 全部改为操作 `Coroutine::roots`。
- 正常出口析构恢复 `roots_n`；longjmp 落点按 `setjmp` 前快照恢复。
- `RootFrame`/`HandleScope` 是 `RootScope` 的显式命名别名。

### 2.3 GC 扫描

`gc_mark_roots` 与 `gc_trav_coroutine` 扫描：

1. `main_co.stack` / `main_co.roots`；
2. `vm.co` 及 `co->prev` 链的每个协程的 `stack`/`roots`；
3. 可达协程对象（`gc_trav_coroutine`）的 `stack`/`roots`；
4. 全局根、open upvalue、weak/final 队列、插件 mark 钩子；
5. 不再扫描 keep 表。

---

## 3. Safepoint 契约

### 3.1 字节码层

- `OP_SAFEPOINT`（操作码 84；当前 `OP_COUNT` = 88），无操作数，**仅旧 `.plc` 兼容**。
- **2026-12-09 起新 `codegen` 不再发射 `OP_SAFEPOINT`**：GC 轮询折入解释器各重入/分配 handler 尾部的 `gc_safepoint_blocked`（`CALL`/`CALL_LIST`/`TAILCALL`/`NEWLIST`/`NEWTUPLE`/`NEWDICT`/`NEWSET`/`LIST_APPEND`/`DICT_INSERT`/`SET_INSERT`/`CLOSURE`/`CONCAT`），每实例一次与旧前置 safepoint 频率一致；旧 `.plc` 中的 `OP_SAFEPOINT` 仍由 VM 执行。
- **回边 poll** 是 `JMP(back)` / `FORLOOP` 的指令属性：解释器只在 `gc_due(vm)` 为真时调 `gc_safepoint`——判定用 GC 侧缓存的 `minor_threshold`/`nursery_trigger`（`young_bytes`、semispace 填充、增量周期、stress/OOM、终结队列、老年代软上限等），热路径不重算阈值。

### 3.2 解释器

- 各重入/分配 handler 尾部调用 `gc_safepoint_blocked(vm)` 后经 `VM_BREAK` 重取 `ci/base/proto`（finalizer/weak 回调可重入）；旧字节码的 `OP_SAFEPOINT` 命中后同样 `VM_BREAK`。
- 原 `gc_check_tail`/`keep_trim` 全部删除；调用点/批量分配点由 handler 尾 safepoint 覆盖。
- `precall` 的生成器创建/类型构造分支保留 `gc_safepoint`（native 经 `pyl_call_kw` 进入时没有字节码 safepoint）。

### 3.3 native / 宿主

- `pyl_gc_poll(VM&)`：native/宿主长循环每 N 次迭代调用一次。
- `.pil` ABI 当前 **v8**（`PYL_ABI_VERSION 8`，共 70 个函数槽）：`pyl_value` 改为“立即数或句柄”，对象值一律经 per-VM 句柄表，**句柄本身即根**、搬迁时就地更新；临时句柄属于当前 native/插件调用帧，跨调用保存用 `handle_retain` / `handle_retain_slot` 升级为持久句柄，`handle_release` 释放；`roots_mark/roots_push/roots_release` 自 v8 起保留为 no-op（旧调用点可继续编译）。另有 `handle_same` / `handle_identity` / `str_copy` / `bytes_copy`。加载期只按 `pyl_abi_version` 把关（`> 宿主版本` 拒绝），旧 `.pil` 必须按 v8 头重编。
- 插件分发入口（`ext_trampoline` / `pyl_ext_plugin_call` / `invoke_ext_cb`）在进入前把 `VM::ext_roots_floor` 置为当前 `roots_n`，正常与 longjmp 落点恢复；`roots_release` 把 mark 双向夹紧到 `[ext_roots_floor, roots_n]`（v8 下为 no-op，阈值契约仍保留给旧插件）。
- `aio_post` 队列 payload 由 `pyl_aio_mark_posts` 在 GC 标记期枚举（持 `AioWake::m`，回调只 `gc_mark_value`，禁分配/禁 VM API）；drain 弹出时 `invoke_ext_cb` 先把 payload 压栈成根。
- `src/host/pylua_ext.hpp` 提供 C++ `RootFrame`（= `RootScope`）、`PinGuard`/`RootScope`/`IterGuard` 与句柄封装；都不接入宿主 longjmp 清理链。
- `Engine::gc_poll()` 作为宿主便捷入口。

### 3.4 静态门禁

`tools/safepoint_check.py`：

- `gc_check(` 只允许出现在 `src/core/gc.cpp`；
- `gc_safepoint(` 只允许出现在 `gc.cpp` / `vm.cpp`；
- `pyl_gc_poll(` 允许任意 native/host 代码；
- `./build.sh check` 已接入。

---

## 4. 写回与守卫规则

1. **写回规则**：解释器每条指令的结果必须在到达下一个 safepoint 前写回 `base[...]`。
2. **handle 规则**：native 代码跨 `pyl_call`/`pyl_hash`/`pyl_eq`/`pyl_strvalue`/`dict_set` 等可能重入的点，必须用 `Handle`/`PinGuard`/`Rooted`/`RootScope`；裸 `GCObject*` 只允许在“确定无 safepoint”的窗口内使用。
3. **重入原语自保**：`dict_set`/`pyl_hash`/`pyl_eq` 等内部按需挂根参数；调用方不为“传进去的参数”额外挂根。
4. **构造器**：`gc_alloc` 不清零；构造期间不得出现 safepoint（不得调用用户代码），或由构造器自行保证 GC 可见字段已初始化。
5. **协程**：handle 属于创建它的协程；`RootScope` 析构断言 `vm.co == co`；跨协程持久值走 `hold`。
6. **longjmp**：`pylV_execute`/`pyl_pcall`/`pyl_pcall_native`/`mon_py_resume_guarded`/宿主保护帧在 `setjmp` 前保存 `roots_n`，落点恢复；被抛弃帧的 `HandleScope` 不析构也不会泄漏。

---

## 5. 已删除的旧机制

| 旧机制 | 状态 |
|---|---|
| `VM::keep` / `keep_n` / `keep_cap` / `keep_mark` | 删除 |
| `gc_keep_push` / `gc_keep_mark` / `gc_keep_release` / `gc_keep_host_flush` | 删除 |
| `keep_trim` / `gc_check_tail` | 删除 |
| `KeepRelease` | 删除（长循环改用显式 `roots_push`/`gc_pin` + `pyl_gc_poll`） |
| `VM::exec_depth` / `host_calls` | 删除 |
| `gc_alloc` 自动入根 | 改为未根分配 |
| `pyl_new_list`/`pyl_new_dict`/`pyl_new_set` 自动保活 | 改为未根返回 |

---

## 6. 迁移注意事项

- `gc_alloc`/`pyl_new_*` 返回后，若在下一个 safepoint 前没有写入 `stack`/`roots`，对象可能被回收。
- 长循环 native 代码必须显式 `pyl_gc_poll`；否则内存只增不减（不再有 keep 表的隐式回收窗口）。
- 旧 `.plc` 若携带 `OP_SAFEPOINT`（v18/v19 缓存）仍可加载并照常执行；新 codegen 产出的字节码不含该指令，GC 轮询由 handler 尾承接——两者可混合运行，无需重编缓存。
- 旧 `.pil`（ABI < 8）不再兼容；插件需按当前 v8 头重新编译，长循环调用 `api->gc_poll`，跨调用保存的对象值改用持久句柄。加载期只按 `pyl_abi_version`（`> 宿主版本` 拒绝）把关，不引入布局签名。

---

## 7. 迁移记录（2026-12-05 全仓；2026-12-08 复核，细节见 git 历史）

- `src/core/`、`src/runtime/`、`src/vm/`、`src/compiler/`、`src/host/` 与 `src/ext/` 全部外置插件已按新契约迁移/复核；模块入口的 `pin(module)` 全部删除。v8 句柄层落地后，插件持有的对象值一律为句柄（持久化用 `handle_retain_slot`），`roots_*` 仅为旧插件保留 no-op。
- 本轮补的根安全点（现行代码仍在）：`str_format_core` 的 `!r/!s` 产物跨 `format_value`；`pyl_getattr`/`pyl_setattr` 插件分支的 `name` 跨 hook；`__code__` 分支的 `name` 跨 `pyl_code_from_proto`；`type_setattr_default` 的 `name` 跨 `type_slot_write`；`n_generic_base`/`n_class_getitem`/`n_type_or`/`n_type_ror`/`sy_breakpointhook` 的导入名跨 `pyl_import_module`；`m_str_splitlines`/`m_bl_splitlines`/`m_u32_splitlines`/`m_arr_tolist`/`mm_group`/`json_from_yy(ARR)` 的结果容器用 `Rooted`。
- 审计口径：函数内“分配 + 可重入入口”同时出现时，活值必须显式根化或证明到使用点之间无 safepoint；剩余静态检查报出的项均为“无活值跨 safepoint”的误报（如只把新值作为 `pyl_call` 实参、命中后立即返回、或纯注册/构造窗）。

---

## 8. 验证建议

1. `python -X utf8 tools/safepoint_check.py`
2. `./build.sh apicheck`：根水位/LIFO/死区断言。
3. `PYLUA_GC_STRESS=1` + `PYLUA_GC_POISON=1` 跑套件；重点覆盖：native 分配后回调脚本、生成器切换、异常展开、插件 mark、宿主 hold。
4. 长循环基准（`bench_gc_churn`/`bench_keep`/`bench_oldfill`）观察峰值内存与暂停。

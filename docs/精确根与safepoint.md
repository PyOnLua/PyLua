# 精确根与显式 Safepoint

> 分支：`newgc`（2026-12-05 起；2026-12-08 复核）
> 状态：已实现；旧 keep 表与相关水位 API 已删除。插件 ABI 当前为 **v9**（`pyl_value` = 立即数或句柄，句柄即根）。
> 相关：[内存管理](内存管理.md) · [技术方案](../技术方案.md) · [字节码规范](字节码规范.md)

---

## 1. 结论

PyLua 的根模型从“**栈即根 + 保活表兜底**”改为“**精确根 + 显式 safepoint**”：

- **解释器寄存器/实参栈**与**协程 handle 根区**是仅有的临时根来源；C 栈永不扫描。
- `gc_alloc` **不再自动入根**；分配产物必须立即写入扫描区或 `RootScope`。
- GC **只在显式 safepoint** 发生：解释器重入/分配 handler 尾部的 `gc_safepoint_blocked`、回边 poll、调用点 poll、native `pyl_gc_poll`、显式 `gc.collect()`。
- 旧 `keep` 表、`keep_mark` 水位、`keep_trim`、`gc_check_tail`、`KeepRelease`、`gc_keep_host_flush` **全部删除**。

---

## 2. 数据结构

### 2.1 Coroutine

```cpp
struct Coroutine {
  Value* stack; uint32_t stacksize, stack_top, dead_wm;  // 解释器寄存器/实参（精确扫描窗）
  Value* roots; uint32_t roots_n, roots_cap;             // native/host RootScope 根槽
  ...
};
```

- `stack[0, stack_top)`：所有槽都是合法 `Value`；`dead_wm` 保证 `[dead_wm, stacksize)` 恒 `VAL_NONE`。
- `roots[0, roots_n)`：`Handle` 是槽下标（数组扩容不失效）；GC 与解释器栈同等扫描。
- 根区归属协程：`pyl_resume`/内联 resume 切换 `vm.co` 时根区随协程走；跨协程持有值必须 `Engine::hold`。

### 2.2 Handle、Root 与 RootScope

```cpp
// Root<T>：占一个精确根槽（Coroutine::roots[idx_]），析构退回；operator-> 仅作单表达式 Arrow 代理。
// Handle<T>：Root<T> 的只读索引视图；仅凭 NoGCGuard 经 raw(ng) 取裸指针。
// Root<Value>：根槽态 Root(VM&, Value) 或地址锚态 Root(RootLocalTag{}, VM&, Value& local)（GC 写回局部变量）。
// RootScope：构造记 roots_n 水位，析构/异常落点截回该水位（LIFO）；Slot 为可变根槽句柄。
```

- `Root<T>`/`Handle<T>`/`RootScope`/`RootScope::Slot`/地址锚根 `Root<Value>(RootLocalTag{}, ...)`/`IterGuard` 构成精确根管理表面；`pyl::NoGCGuard` 在 `APICHECK` 下同步维护 `vm.no_gc_depth` 与 `mm::Heap::enter_no_gc`/`leave_no_gc`。
- 正常出口与 C++ 异常展开均由标准 C++ RAII 自动析构恢复局部资源与根槽；`pylV_execute`/`pyl_pcall` 等落点同时按进入时的快照兜底恢复 `roots_n` 与 `addr_roots` 水位（已不再使用 `jmp_buf` / `JmpCleanup`）。

### 2.3 GC 扫描

`gc_mark_roots` 与 `gc_trav_coroutine` 扫描：

1. `main_co.stack` / `main_co.roots`；
2. `vm.co` 及 `co->prev` 链的每个协程的 `stack`/`roots`；
3. 可达协程对象（`gc_trav_coroutine`）的 `stack`/`roots`；
4. 全局根、per-`Coroutine` `open_upvals`（`main_co.open_upvals` 在 `gc_mark_roots` 扫描，其余协程在 `gc_trav_coroutine` 扫描）、weak/final 队列、插件 mark 钩子；
5. 不再扫描 keep 表。

---

## 3. Safepoint 契约

### 3.1 字节码层

- 独立指令 `OP_SAFEPOINT` 已删除（当前 `OP_COUNT` = 122）：
GC 轮询折入解释器各重入/分配 handler 尾部的 `gc_safepoint_blocked`（`CALL`/`CALL_LIST`/`TAILCALL`/`NEWLIST`/`NEWTUPLE`/`NEWDICT`/`NEWSET`/`LIST_APPEND`/`DICT_INSERT`/`SET_INSERT`/`CLOSURE`/`CONCAT`），每实例一次。
- **回边 poll** 是 `JMP(back)` / `JMPF(back)` / `JMPT(back)` / `FORLOOP` 的指令属性：解释器只在 `gc_due(vm)` 为真时调 `gc_safepoint`——判定用 GC 侧缓存的 `minor_threshold`/`young_trigger`（`Heap::young_used()`、增量周期、stress/OOM、终结队列、老年代软上限等），热路径不重算阈值。

### 3.2 解释器

- 各重入/分配 handler 尾部调用 `gc_safepoint_blocked(vm)` 后经 `VM_BREAK` 重取 `ci/base/proto`（finalizer/weak 回调可重入）。
- 原 `gc_check_tail`/`keep_trim` 全部删除；调用点/批量分配点由 handler 尾 safepoint 覆盖。
- `precall` 的生成器创建/类型构造分支保留 `gc_safepoint`（native 经 `pyl_call_kw` 进入时没有字节码 safepoint）。

### 3.3 native / 宿主

- `pyl_gc_poll(VM&)`：native/宿主长循环每 N 次迭代调用一次。
- `.pil` ABI 当前 **v9**（`PYL_ABI_VERSION 9`，共 70 个函数槽）：`pyl_value` 改为“立即数或句柄”，对象值一律经 per-VM 句柄表，**句柄本身即根**、搬迁时就地更新；临时句柄属于当前 native/插件调用帧，跨调用保存用 `handle_retain` / `handle_retain_slot` 升级为持久句柄，`handle_release` 释放；v7 的 `roots_mark/roots_push/roots_release` 已删除。另有 `handle_same` / `handle_identity` / `str_copy` / `bytes_copy`。加载期只按 `pyl_abi_version` 把关（`> 宿主版本` 拒绝），旧 `.pil` 必须按 v9 头重编。
- 插件分发入口（`ext_trampoline` / `pyl_ext_plugin_call` / `invoke_ext_cb`）不再维护根水位：插件值是句柄（本身即根），临时句柄按调用帧截断。
- `aio_post` 队列 payload 由 `pyl_aio_mark_posts` 在 GC 标记期枚举（持 `AioWake::m`，回调只 `gc_mark_value`，禁分配/禁 VM API）；drain 弹出时 `invoke_ext_cb` 先把 payload 压栈成根。
- `src/host/pylua_ext.hpp` 提供插件侧 C++ `IterGuard` 与缓冲/析构守卫（不提供根守卫：插件值是句柄，本身即根）；都不接入宿主保护帧清理链。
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
2. **handle 规则**：native 代码跨 `pyl_call`/`pyl_hash`/`pyl_eq`/`pyl_strvalue`/`dict_set` 等可能重入的点，必须用 `Handle<T>`/`Root<T>`/`RootScope`（含 `Slot`）/`IterGuard`/地址锚根 `Root<Value>(RootLocalTag{}, ...)`；`Root<T>`/`Handle<T>` 只提供 `value()`、单表达式 `Arrow` 与 `raw(const NoGCGuard&)`，裸 `GCObject*` 只允许在“确定无 safepoint”的 `NoGCGuard` 窗口内使用。
3. **重入原语自保**：`dict_set`/`pyl_hash`/`pyl_eq` 等内部按需挂根参数；调用方不为“传进去的参数”额外挂根。
4. **构造器**：`gc_alloc` 不清零；构造期间不得出现 safepoint（不得调用用户代码），或由构造器自行保证 GC 可见字段已初始化。
5. **协程**：handle 属于创建它的协程；`RootScope` 析构断言 `vm.co == co`；跨协程持久值走 `hold`。
6. **异常展开**：`pylV_execute`/`pyl_pcall`/`pyl_pcall_native`/`mon_py_resume_guarded`/宿主保护帧在进入时保存 `roots_n`，C++ 展开落点恢复；被抛弃帧的 `RootScope` 不析构也不会泄漏。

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
- 旧 `.plc` 若携带 `OP_SAFEPOINT`（旧二进制生成的 v18/v19 缓存）**不能再执行**——该操作码已删除而 `.plc` 版本号未变，加载期检不出；须清掉全部 `.plc` 缓存重新生成。
- 旧 `.pil`（ABI < 9）不再兼容；插件需按当前 v9 头重新编译，长循环调用 `api->gc_poll`，跨调用保存的对象值改用持久句柄。加载期只按 `pyl_abi_version`（`> 宿主版本` 拒绝）把关，不引入布局签名。

---

## 7. 迁移记录（2026-12-05 全仓；2026-12-08 复核，细节见 git 历史）

- `src/core/`、`src/runtime/`、`src/vm/`、`src/compiler/`、`src/host/` 与 `src/ext/` 全部外置插件已按新契约迁移/复核；模块入口的 `pin(module)` 全部删除。v9 句柄层落地后，插件持有的对象值一律为句柄（持久化用 `handle_retain_slot`），v7 的 `roots_*` 槽随后删除。
- 本轮补的根安全点（现行代码仍在）：`str_format_core` 的 `!r/!s` 产物跨 `format_value`；`pyl_getattr`/`pyl_setattr` 插件分支的 `name` 跨 hook；`__code__` 分支的 `name` 跨 `pyl_code_from_proto`；`type_setattr_default`/`type_delattr_default` 的 `name` 经 `NAME()` 跨重入重取；`n_generic_base`/`n_class_getitem`/`n_type_or`/`n_type_ror`/`sy_breakpointhook` 的导入名跨 `pyl_import_module`；`m_str_splitlines`/`m_bl_splitlines`/`m_u32_splitlines`/`m_arr_tolist`/`mm_group`/`json_from_yy(ARR)` 的结果容器用 `Root<List>`；2026-12-19 另全量修复建类/print/json/import/translate/os.remove 等跨重入裸指针（详见 `docs/str可搬迁后，高风险问题.md`）。
- 审计口径：函数内“分配 + 可重入入口”同时出现时，活值必须显式根化或证明到使用点之间无 safepoint；剩余静态检查报出的项均为“无活值跨 safepoint”的误报（如只把新值作为 `pyl_call` 实参、命中后立即返回、或纯注册/构造窗）。

---

## 8. 验证建议

1. `python -X utf8 tools/safepoint_check.py`
2. `./build.sh apicheck`：根水位/LIFO/死区断言。
3. `PYLUA_GC_STRESS=1` + `PYLUA_GC_POISON=1` 跑套件；重点覆盖：native 分配后回调脚本、生成器切换、异常展开、插件 mark、宿主 hold。
4. 长循环基准（`bench_gc_churn`/`bench_keep`/`bench_oldfill`）观察峰值内存与暂停。


# 精确根与显式 Safepoint

> 分支：`newvm`（2026-12-05）
> 状态：已按“无兼容负担”实现；旧 keep 表与相关水位 API 已删除。
> 相关：[内存管理](内存管理.md) · [技术方案](../技术方案.md) · [字节码规范](字节码规范.md)

---

## 1. 结论

PyLua 的根模型从“**栈即根 + 保活表兜底**”改为“**精确根 + 显式 safepoint**”：

- **解释器寄存器/实参栈**与**协程 handle 根区**是仅有的临时根来源；C 栈永不扫描。
- `gc_alloc` **不再自动入根**；分配产物必须立即写入扫描区或 `HandleScope`。
- GC **只在显式 safepoint** 发生：字节码 `OP_SAFEPOINT`、回边 poll、调用点 poll、native `pyl_gc_poll`、显式 `gc.collect()`。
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

- 新增 `OP_SAFEPOINT`（`OP_COUNT` 85），无操作数。
- `codegen` 在**调用点/批量分配点**自动发射：
  `CALL` / `CALL_LIST` / `TAILCALL`、`NEWLIST` / `NEWTUPLE` / `NEWDICT` / `NEWSET`、
  `LIST_APPEND` / `DICT_INSERT` / `SET_INSERT` / `SETKWDEF`、`CLOSURE`、`CONCAT`。
- **回边 poll** 是 `JMP(back)` / `FORLOOP` 的指令属性：解释器只在 `oom_pending || stress || young_bytes > 256KB` 时调 `gc_safepoint`。

### 3.2 解释器

- `OP_SAFEPOINT` 是唯一直接调用 `gc_safepoint` 的字节码指令；命中后必须 `VM_BREAK` 重取 `ci/base/proto`（finalizer/weak 回调可重入）。
- 原 `gc_check_tail`/`keep_trim` 全部删除；调用点/批量分配点由 `OP_SAFEPOINT` 覆盖。
- `precall` 的生成器创建/类型构造分支保留 `gc_safepoint`（native 经 `pyl_call_kw` 进入时没有字节码 safepoint）。

### 3.3 native / 宿主

- `pyl_gc_poll(VM&)`：native/宿主长循环每 N 次迭代调用一次。
- `.pil` ABI v7 新增 `api->gc_poll(pyl_vm*)`；表尾为 `api->roots_mark(vm)` / `api->roots_push(vm, v)` / `api->roots_release(vm, mark)`（栈式根作用域；v7 最终布局已删除旧 pin/unpin 两槽，全部槽前移 2 位，旧 .pil 须重编）。
- 插件分发入口（`ext_trampoline` / `pyl_ext_plugin_call` / `invoke_ext_cb`）在进入前把 `VM::ext_roots_floor` 置为当前 `roots_n`，正常与 longjmp 落点恢复；`roots_release` 把 mark 双向夹紧到 `[ext_roots_floor, roots_n]`，插件无法释放宿主入口以下的根。
- `aio_post` 队列 payload 由 `pyl_aio_mark_posts` 在 GC 标记期枚举（持 `AioWake::m`，回调只 `gc_mark_value`，禁分配/禁 VM API）；drain 弹出时 `invoke_ext_cb` 先把 payload 压栈成根。
- `src/host/pylua_ext.hpp` 提供 C++ `RootFrame`（= `RootScope`，基于 roots_mark/push/release）以及 `PinGuard`/`RootScope`/`IterGuard`；都不接入宿主 longjmp 清理链。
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
- 旧 `.plc`（指令 0–83）仍可加载，但调用/批量分配前没有 `OP_SAFEPOINT`，只依赖解释器兜底检查；按新契约应重新编译以携带显式 safepoint（本分支无兼容负担）。
- 旧 `.pil`（ABI v6 以及 ABI v7 删除 pin/unpin 之前的布局）不再兼容；插件需按当前 v7 头重新编译，长循环调用 `api->gc_poll`。加载期只按 `pyl_abi_version`（`> 宿主版本` 拒绝）把关，不引入布局签名。

---

## 7. 迁移记录（2026-12-05，全仓）

已按新契约迁移：

- `src/core/`、`src/runtime/`、`src/vm/`、`src/compiler/`、`src/host/`；
- `src/ext/` 全部外置插件已按 v7 最终契约迁移/复核（ctypes、socket、expat、mariadb、psycopg、sqlite3、ssl、complex、hashlib、aes_gcm_siv）。
  - 模块入口的 `pin(module)` 全部删除（入口只做 `new_*`/`module_set`，无 safepoint）；
  - ctypes/socket：临时值一律 `roots_mark/roots_push/roots_release`，socket 批量路径只挂顶层容器并每 256 条 `gc_poll`；
  - expat：`get_handler` 的查找键与 `call_handler` 的实参无需挂根（dict 查找无用户代码；`pcall` 入口把实参压栈成根）；
  - mariadb：行组装的逐列值用 `roots_push` 后一次 `roots_release` 收口；模块值不再缓存裸 `pyl_value`（改按 `sys.modules`/`find_global` 现查）；
  - psycopg：`finish_query`/`conn_get_result` 重排为“先 deliver_notices 再包盒”，删除盒的临时 pin；描述项用单项根作用域；
  - sqlite3：绑定循环里 `kv` 跨 `getitem`（脚本侧可重载）挂根，行构造无 safepoint 窗口，去掉逐行 pin；
  - ssl/complex/hashlib/aes_gcm_siv：审计确认无活值跨 safepoint（构造期只调 `new_*`，或输出立即返回），无需额外根。

本轮补的根安全点：

- `str_format_core`：`!r/!s` 转换产物 `v` 用 `PinGuard` 跨 `format_value(__format__)`。
- `pyl_getattr` / `pyl_setattr` 插件分支：`name` 用 `PinGuard` 跨插件 hook（hook 可经 API 分配/GC）。
- `pyl_getattr` 函数 `__code__` 分支：`name` 跨 `pyl_code_from_proto`。
- `type_setattr_default`：`name` 跨 `type_slot_write`（property setter）。
- `n_generic_base` / `n_class_getitem` / `n_type_or` / `n_type_ror` / `sy_breakpointhook`：导入名 `Str*` 跨 `pyl_import_module`。
- `m_str_splitlines` / `m_bl_splitlines` / `m_u32_splitlines` / `m_arr_tolist` / `mm_group` / `json_from_yy(ARR)`：结果容器改 `Rooted`。
- 插件 API `api->new_*` / `pcall` / `getattr` / `getitem` / `getiter` / `iternext` / `kwargs` / `repr` 的返回值**不自动入根**；插件跨 API 调用继续使用某个值时，必须显式 `roots_push`，作用域末 `roots_release`。跨 native 返回的长期值放 GC 可见容器（插件对象 `mark` 钩子 / 模块容器）。全部外置插件已按此复核：批量根用 `roots_mark/push/release` 收口，长循环调用 `api->gc_poll`（间隔 256/1024）。
- 旧 `nokeep` 注释统一改为 `nogc` / “不产根”，不再引用保活表。

审计口径：函数内“分配 + 可重入入口”同时出现时，活值必须显式根化或证明到使用点之间无 safepoint；已逐项核对，剩余脚本报出的项均为“无活值跨 safepoint”的误报（如只把新值作为 `pyl_call` 实参、命中后立即返回、或纯注册/构造窗）。

---

## 8. 验证建议

1. `python -X utf8 tools/safepoint_check.py`
2. `./build.sh apicheck`：根水位/LIFO/死区断言。
3. `PYLUA_GC_STRESS=1` + `PYLUA_GC_POISON=1` 跑套件；重点覆盖：native 分配后回调脚本、生成器切换、异常展开、插件 mark、宿主 hold。
4. 长循环基准（`bench_gc_churn`/`bench_keep`/`bench_oldfill`）观察峰值内存与暂停。

# ABI v7：移除 pin/unpin 清理方案

- 日期：2026-12-05
- 状态：**已实施，并已被 ABI v8 取代**（2026-12-06：`pyl_value` 改为“立即数或句柄”，`roots_mark/push/release` 保留为 no-op，新增 `handle_retain/retain_slot/release/same/identity`、`str_copy`/`bytes_copy`，当前 70 槽；见 [移动式分代GC](移动式分代GC_2026-12-06.md) §14.7 与 [插件开发](插件开发.md) §2）
- 约束（当时）：`PYL_ABI_VERSION` 保持 **7**；直接删除 `pin/unpin` 两槽；不保留旧布局、不做任何兼容；只采用最干净的根模型。

---

## 1. 背景

当前 ABI 的 `api->pin/unpin` 是一张 **VM 级持久根表**（`VM::pins`、`pin_free`），native 返回时不截断；`api->roots_mark/roots_release` 只是这张表的“批量 unpin 作用域”（`VM::pin_scope`）。

问题：

1. 这是第二套根机制，与 v7 精确根/协程根栈语义重复。
2. `pyl_land_recover` 只恢复 `roots_n`，不清理 `pin_scope`/`pins`；longjmp 后根槽和对象会泄漏到 VM 销毁。
3. 插件忘记 `unpin` 即永久保活；没有 generation，陈旧句柄可误清新根。
4. `roots_mark/release` 本身不添加根，删掉 pin 后不能单独承担临时根。
5. 文档与实现已经矛盾（`pylua_ext.hpp` 说 roots_mark 管协程 HandleScope，`loadlib.cpp` 实际是 pin 作用域）。

目标：**临时值只走协程根栈；长期值只走 GC 可见容器（插件对象 `mark`/模块容器）；跨线程 payload 由 aio 队列自持有根。** 彻底删除 `pin/unpin`、`VM::pins`、`pin_scope`，并重排 API 表。

因为版本号仍是 7、布局却变了，删除和重建原有的旧 `.pil`，因为本版本只内部使用，未开放使用。

---

## 2. 新 ABI 布局

### 2.1 表结构

`pyl_ApiV1`：

- 删除 `pin`/`unpin` 两个函数槽。
- v2–v6 的所有槽整体前移 2 位。
- v7 表尾的根 API 组调整为：

```c
// v7 根作用域
uint32_t (*roots_mark)(pyl_vm*);              // 当前协程 roots_n 水位
void     (*roots_push)(pyl_vm*, pyl_value);   // 压入一个临时根
void     (*roots_release)(pyl_vm*, uint32_t mark); // 截回 mark（带 floor 夹紧）
void     (*gc_poll)(pyl_vm*);                 // 保持不变
```

最终布局（函数槽 62 个；原 63 − 2 + 1）：

- 表首：`int abi_version`。
- v1：`arg` … `raise`（28 个函数槽，不含 pin/unpin）。
- v2–v6：原顺序整体前移 2。
- v7 尾：`gc_poll`、`roots_mark`、`roots_push`、`roots_release`。

不再保留“v1=30 / v6=60 / 只能尾加”的历史段注释；头文件按当前布局重写说明。

### 2.2 布局签名（裁定不引入）

---

## 3. 根语义（宿主实现）

- `x_roots_mark`：返回 `vm.co->roots_n`（不再使用 `pin_scope`）。
- `x_roots_push`：调用 `gc_pin(vm, (Value)value)`；`PYL_UNDEF` 忽略。
- `x_roots_release`：
  - 把 `mark` 夹到 `[vm.ext_roots_floor, vm.co->roots_n]`；
  - 设置 `vm.co->roots_n = mark`；
  - 不做逐槽析构；GC 只扫描 `[0, roots_n)`。
- VM 新增 `uint32_t ext_roots_floor`：
  - 在 `ext_trampoline`、`pyl_ext_plugin_call`、`invoke_ext_cb` 进入插件前设为当前 `roots_n`；
  - 正常返回与异常落点都恢复旧值；
  - 防止插件用错误 mark 释放宿主入口以下的根。
- longjmp：`pyl_land_recover` 已按 `entry_roots_n` 恢复 `roots_n`，根作用域天然安全。
- native 返回：`precall` 仍截断 `roots_n`，跨调用长期持有必须用 mark/容器。

删除：

- `VM::pins`、`pins_n`、`pins_cap`、`pin_free`、`pin_free_n`、`pin_free_cap`。
- `VM::pin_scope`、`pin_scope_n`、`pin_scope_cap`、`pin_scope_depth`。
- `pin_grow_values`、`pin_grow_free`、`pin_scope_push`、`x_pin`、`x_unpin`。
- `gc_mark_roots` 中的 `vm.pins` 扫描。
- `vm_destroy` 中的 `pins`/`pin_free`/`pin_scope` 释放。

---

## 4. 插件迁移

### A 类：直接删（无 safepoint，或 API 实参自身入根）

- 模块入口的 `pin(m)`：
  - `src/ext/ctypes/ctypes_core.c`
  - `src/ext/complex/complex_core.c`
  - `src/ext/hashlib/hashlib_core.c`
  - `src/ext/aes_gcm_siv/aes_gcm_siv_core.c`
  - `src/ext/ssl/ssl_core.c`
  - `src/ext/socket/socket_core.c`
  - `src/ext/sqlite3/sqlite_core.c`
  - `src/ext/mariadb/mariadb_core.c`
  - `src/ext/expat/expat_core.c`
  - `tests/ext/testext.c`、`tests/ext/testcxx.cpp`
  - `examples/loadlib_demo/counter.c`（未进构建，仍同步）
- 无 GC 点的容器构造/拷贝：
  - socket：`f_recvfrom`、`name_of`、`f_gethostbyaddr`
  - sqlite：`cur_fetchmany`、`cur_fetchall`、`cur_description`
  - expat：`get_handler`、`call_handler`（`pcall` 入口把实参压栈成根）
  - testext：`f_make_list`、`f_kwtag`、`f_probe_after_error`、`f_err_reuse`、`f_stats`、`f_churn`、`f_v5_iter_count`、`f_v5_iter_errok`、`f_v5_mark_stats`
- expat 的 `roots_mark/release` 一并删除；socket `name_of`/`gethostbyaddr` 的 roots_mark/release 同样删除。

### B 类：改长期根（mark 钩子/容器）

- `tests/ext/testext.c` `PostProbe`：
  - 删除 `int pin`，改为 `int has`；
  - `pyl_obj_hooks.mark` 枚举 `cb`；
  - `set_cb` 写入 `cb` + `has=1` + `api->barrier`；
  - `watch_fire_cb`/`post_cb` 按 `has` 调用。
  - 这是 611/615 的关键路径。
- `ctypes` 闭包：
  - 长期 callable/wrapper 继续放模块根的 `_clo_roots`；
  - closure hooks 增加 `mark`（若 `_clo_roots` 已覆盖，则只删临时 pin）；
  - 临时 callback 值改根作用域。
- `psycopg`：
  - `finish_query`/`conn_get_result`：先 `deliver_notices`，再 `pg_result_wrap`，删除 box 临时 pin；
  - `psycopg_core.c` 模块入口 `m`：改根作用域或先注册再 `type_of`。
- `mariadb`：
  - `madb_value_decimal`：先取类型类，再建字符串并立即 `pcall`；
  - `MadbState.mod` 裸 `pyl_value`：改用 `find_global("_mariadb", attr)` 或带 mark 的持有对象（顺手修）。

### C 类：改用 `roots_mark/roots_push/roots_release`

- `ctypes`：
  - `f_make_struct`（offsets 列表）
  - `f_getfields_many`（结果 list）
  - `f_call_function`（argvs / 实参快照）
  - `ct_clo_run(_protected)`（回调实参/返回值/结果列表）
- `socket`：
  - `gai_build_cb`（addrinfo 结果 list）
  - `f_select`（三组结果 list）
- `mariadb`：
  - `row_build_cb`（逐列值）
  - `res_fetch_rows` / `stmt_fetch_rows`（行列表）
  - `madb_raise_errno`（异常及属性值；或重排为建一个设一个）
- `psycopg`：
  - `setattrs_fill_cb` 的 description 项
  - 模块入口 `m`（或重排）
- `sqlite`/其他保守站点：跨 `setattr`/脚本 `__setitem__` 的异常/容器。

### C++ 封装（`src/host/pylua_ext.hpp`）

删除所有 `api->pin/unpin` 依赖与句柄数组：

- `RootScope`：`roots_mark` + `roots_push` + `roots_release`；`RootFrame` 改为 `using RootFrame = RootScope`。
- `PinGuard`：
  - 构造：`mark_ = roots_mark(vm)`，`roots_push(v)`；
  - 析构：`roots_release(mark_)`；
  - `rebind`：`roots_release(mark_)` 后 `roots_push(v)`（LIFO 语义）。
- `IterGuard`：
  - 构造：`mark_it = roots_mark`，push 迭代器；`mark_elem = roots_mark`，push `PYL_NONE`；
  - `next`：先 `roots_release(mark_elem)`，再 push 新元素；
  - 析构：`roots_release(mark_it)`。
- 文件头/注释同步：删除“pin 由落点恢复”等旧说法；`self_value` 的“pin 长期持有”改为对象 `mark`。

---

## 5. aio_post

`AioPost.payload` 继续保留 `pyl_value`，由宿主队列自持有根：

- 新增 `pyl_aio_mark_posts(VM&, void (*cb)(void*, Value), void*)`：
  - 在 `AioWake::m` 锁内枚举 `posts`；
  - 跳过 `PYL_UNDEF`；
  - `gc_mark_roots` 调用它（回调只 `gc_mark_value`，不分配）。
- 释放路径：
  - `pyl_aio_drain_posts` 弹出即交回调（`invoke_ext_cb` 先把 payload 放协程栈）；
  - `pyl_aio_release_owner` 按 owner 丢弃；
  - `pyl_aio_destroy` 析构队列。
- 契约：
  - owner 线程 post 前用 `roots_push(value)` 保活，post 后即可 `roots_release`；队列接管到 drain；
  - 跨线程只允许 `PYL_NONE`/int token，真实脚本值放 owner 对象的 mark 槽。
- 同步更新 `pylua_ext.h` 的 `aio_post` 注释与 `docs/插件开发.md`。

---

## 6. 加载门与工具

- - `tools/reentry_map.py`：
  
  - R16 `RAW_PIN_ALLOW` 删除 `x_pin/x_unpin`，加入 `x_roots_push`；
  - R19 过期规则（仍要求 `KeepRelease`）另行清理/退役。

---

## 9. 风险与约束

- **OOM/longjmp**：`roots_push` 可 OOM longjmp；调用点须在 `pcall_native`/宿主落点内；作用域由落点恢复。
- **LIFO**：根作用域必须后进先出；`PinGuard.rebind`/`IterGuard` 已按 release+push 设计。
- **aio 队列锁**：GC 枚举 `posts` 与 `aio_post` 共用 `w->m`；mark 回调内不得分配。
- **插件迁移面大**：按 A/B/C 分批，先删 A 类，再改 B/C，每批跑 GC stress/poison。
- **不保留**：`pin/unpin`、`pin_scope`、`VM::pins`、旧布局、旧 `.pil` 兼容。

---

## 10. 关键机制问答（2026-12-08 压缩；v8 下 `roots_*` 已为 no-op）

**根 push 的 OOM/longjmp**（v7 时代）：`roots_push` 扩容走 `pyl_realloc_checked`，失败置 `oom_pending` 并 longjmp 到宿主保护窗落点；落点按 `entry_roots_n` 截断根栈、弹掉半压栈帧、执行 `GcPause`/`StrBuf`/`CxxGuard` 清理链，因此不需要显式 release。插件自持的 C 资源仍须放进 `pcall_native` 收口。v8 改句柄后这条路径只剩“句柄表扩容 OOM”，语义相同（表项按帧水位截断）。

**aio 队列锁与 GC 标记（现在仍适用）**：
- 同一把 `AioWake::m` 保护 `closed`/`posts`/唤醒状态；post（任意线程）、mark（owner GC）、drain/destroy 全在锁内，GC 只会看到完整入队或尚未入队。
- 持锁期间不调用任何 VM/GC/插件 API，唤醒只是非阻塞写；GC 等锁不会成环。
- `pyl_aio_mark_posts` 的回调只允许 `gc_mark_value`：不分配、不跑脚本、不读写队列结构，否则会出现 GC-in-GC / 自死锁。
- 门禁：APICHECK 断言标记相位不调 API；611/615 + 外部线程 post 与 `gc.collect()` 并发用例在 STRESS/POISON 下多轮跑。

**语言特性**：C++ 异常与普通 RAII 都不能替代显式清理（`-fno-exceptions` + C ABI + longjmp 跳过析构）；有效做法是“先预留后提交”（作用域构造时扩容、后续 push 不再分配）与 `pcall_native` 收口。

## 11. 实施记录（2026-12-05）

按 §2–§6 落地；“aio 双队列/去锁”属后续独立重构，未做（当时 `aio_post` 仍按 §5 保留 `pyl_value` + `AioWake::m` 锁，GC 标记期锁内纯枚举；v8 后 payload 为句柄，须先 `handle_retain`）。

- 宿主：`pyl_ApiV1` 62 槽；`VM::ext_roots_floor` 在 `ext_trampoline` / `pyl_ext_plugin_call` / `invoke_ext_cb` 进入插件前保存并置为入口 `roots_n`，正常返回与 longjmp 落点都恢复；`roots_release` 双向夹紧（floor ≤ mark ≤ roots_n）。
- 删除：`VM::pins/pins_n/pins_cap/pin_free/pin_scope/*`、`pin_grow_values/pin_grow_free/pin_scope_push/x_pin/x_unpin`、`gc_mark_roots` 的 pins 扫描、`vm_destroy` 的三块释放。
- aio：新增 `pyl_aio_mark_posts(VM&, cb, ud)`；`gc_mark_roots` 以只置灰回调枚举队列 payload。
- 插件：A 类直接删（各模块入口、socket/expat/sqlite 无 safepoint 构造）；B 类改 mark 钩子/容器（testext PostProbe、mariadb 模块值、ctypes 闭包仍走 `_clo_roots`）；C 类改 mark/push/release（ctypes 批量、socket gai/select、mariadb 行/异常、psycopg 描述项/入口）。
- 新增用例：`649_ext_roots`、`650_abi_layout_gate`（`tests/ext/badlayout.c`）；611/615 增加 `gc.collect()` 后送达验证。
- 验证：`./build.sh release` OK；`build/tests` 34013/0；`JOBS=4 tools/run_suite_parallel.sh` 447/0；`tests/ext` gate OK；28 个 ext 相关用例 `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1` 0 失败；R16 归零（R19/R20 为 keep 表时代的过期规则，另行退役）。

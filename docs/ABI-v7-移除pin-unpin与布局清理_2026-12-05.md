# ABI v7：移除 pin/unpin 清理方案

- 日期：2026-12-05
- 状态：**已实施**（2026-12-05；布局按 §2.1，不引入 `abi_layout`，见 §2.2）
- 约束：`PYL_ABI_VERSION` 保持 **7**；直接删除 `pin/unpin` 两槽；不保留旧布局、不做任何兼容；只采用最干净的根模型。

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

## 7. 关键文件

- ABI/宿主：
  - `src/host/pylua_ext.h`
  - `src/host/pylua_ext.hpp`
  - `src/pyl.h`
  - `src/core/gc.cpp`
  - `src/core/aio.cpp`
  - `src/runtime/loadlib.cpp`
  - `src/runtime/import.cpp`
  - `src/runtime/runtime.cpp`
- 插件：
  - `src/ext/ctypes/ctypes_core.c`
  - `src/ext/socket/socket_core.c`
  - `src/ext/expat/expat_core.c`
  - `src/ext/sqlite3/sqlite_core.c`
  - `src/ext/mariadb/{mariadb_conv,mariadb_result,mariadb_stmt,mariadb_core}.c`
  - `src/ext/psycopg/{psycopg_core,psycopg_conn,psycopg_result}.c`
  - `src/ext/ssl/ssl_core.c`
  - `src/ext/hashlib/hashlib_core.c`
  - `src/ext/aes_gcm_siv/aes_gcm_siv_core.c`
  - `src/ext/complex/complex_core.c`
- 测试：
  - `tests/ext/testext.c`
  - `tests/ext/testcxx.cpp`
  - 新增 `tests/ext/badlayout.c` 与 suite 用例
  - `tests/suite/611_asyncio_native_post.pyl`、`615_asyncio_watch_cb.pyl` 扩展
- 文档：
  - `docs/插件开发.md`
  - `docs/插件C++封装.md`
  - `docs/精确根与safepoint.md`
  - `docs/ABI-v6异步扩展计划.md`
  - `docs/内存管理.md`
  - `docs/代码审核与修改计划_2026-12-05.md`
  - `README.md`

---

## 8. 验证

1. `./build.sh release`：所有 `.pil` 重编；编译期暴露残留 `pin/unpin`。
2. `build/tests`：
   - 新增 `roots_mark/push/release` 用例；
   - longjmp 落点后水位恢复；
   - `roots_release` floor 保护（插件试图释放宿主根时被夹紧）。
3. `JOBS=4 tools/run_suite_parallel.sh`：全绿；611/615 在无 pin 下通过。
4. ext 门禁：
   `cd tests/ext && PYLUAPATH=../../build ../../build/pylua main.pyl`
5. `./build.sh apicheck` + `build/tests`：根水位/longjmp 断言。
7. 目标压力：
   `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1` 跑 ctypes/socket/ssl/expat/sqlite/mariadb/psycopg 相关 suite。
8. `findstr` 确认 `src/`、`tests/`、`examples/` 无 `api->pin`/`unpin`（历史 docs 只标注已过时）。
9. `./build.sh check`：R16 清单同步；R19 过期项单独记录。

---

## 9. 风险与约束

- **OOM/longjmp**：`roots_push` 可 OOM longjmp；调用点须在 `pcall_native`/宿主落点内；作用域由落点恢复。
- **LIFO**：根作用域必须后进先出；`PinGuard.rebind`/`IterGuard` 已按 release+push 设计。
- **aio 队列锁**：GC 枚举 `posts` 与 `aio_post` 共用 `w->m`；mark 回调内不得分配。
- **插件迁移面大**：按 A/B/C 分批，先删 A 类，再改 B/C，每批跑 GC stress/poison。
- **不保留**：`pin/unpin`、`pin_scope`、`VM::pins`、旧布局、旧 `.pil` 兼容。

---

## 10. 附：OOM/longjmp、aio 队列锁与单线程优化问答

### 10.1 `roots_push` 的 OOM/longjmp 如何保障

1. **失败路径是受控 longjmp，不是静默失败**
   - `roots_push` → `gc_pin` → 根槽数组满时 `pyl_realloc_checked` → 分配失败置 `vm.gc.oom_pending=1` 并 `pyl_throw_oom`（MemoryError 单例）→ `longjmp(vm.recover)`。
   - 不会返回半截状态；`roots_n` 仍是 push 前的值。

2. **必须有 recover 落点，且落点快照在 push 之前**
   - 插件调用本身已在宿主保护窗内：`ext_trampoline`、`pyl_ext_plugin_call`、`invoke_ext_cb`、`pyl_pcall`/`pyl_pcall_native` 都在进入插件前保存 `entry_roots_n`（以及 `entry_ci/top/pause_n/ext_self/ext_roots_floor`）。
   - OOM longjmp 到该落点后，`pyl_land_recover`：
     - `co->roots_n = entry_roots_n`：被抛弃作用域里所有 `roots_push` 的槽全部作废（GC 只扫描 `[0, roots_n)`）；
     - 弹掉半压栈帧、恢复栈顶；
     - 执行 `GcPause`/`StrBuf`/`CxxGuard` 清理链；
     - 恢复插件上下文与根地板。
   - `roots_push` 是栈式追加，longjmp 后不需要显式 `roots_release`；水位回退就是批量释放。

3. **插件自己的 C 资源仍需 `pcall_native` 收口**
   - 若插件在 `roots_push` 之前 malloc/打开文件/持有句柄，longjmp 会跳过 C 清理。规定：可能 OOM 的序列放进 `api->pcall_native`；其落点返回非 0 + 异常值，插件在落点里释放自己的 C 资源，再 `raise_value` 重抛，或吞掉。
   - 若插件自己 `setjmp`，OOM 会先落到插件落点；此时插件必须手动 `roots_release(mark)`（或恢复到自己的水位）后再重抛。宿主落点只保证“longjmp 穿过宿主保护窗”时自动收口。

4. **边界与纪律**
   - `roots_mark` 必须在任何 `roots_push` 之前调用；若在 push 之后取 mark，OOM 落点会保留这些根（泄漏）。
   - `roots_release` 有 `ext_roots_floor` 夹紧，防止插件误释放宿主入口以下的根。
   - 在无 `vm.recover` 的纯宿主/初始化窗口调用 `roots_push`，OOM 会落到 fatal anchor（CLI 退出）而不是插件可捕获的 MemoryError；因此插件 API 只应在宿主分发窗内使用。
   - 验证靠 `PYLUA_ALLOC_FAIL_NTH` 注入 + `build/tests` 的 longjmp/水位回归，以及 `PYLUA_GC_STRESS` 下的插件回调路径。

### 10.2 aio 队列锁与 mark 不分配如何保障

1. **同一把锁保护同一份队列**
   - `AioWake::m` 同时保护 `closed`、`posts`、唤醒通道状态。
   - `pyl_aio_post`（任意线程）在锁内 `posts.push_back` 并 `wake_post_locked`；`pyl_aio_mark_posts`（owner 线程 GC）在锁内遍历 `posts`；`pyl_aio_drain_posts`、`pyl_aio_release_owner`、`pyl_aio_destroy` 也在锁内弹出/清空/置 `closed`。
   - GC 看到的是“已完整入队”或“尚未入队”的队列，不会看到半写的 `AioPost`，也不会在队列销毁后继续遍历（`closed` 检查 + `AioWake` 引用计数保证生命周期）。

2. **锁序唯一，临界区极短**
   - 只存在 `w->m` 这一把锁；`pyl_aio_post` 持锁期间不调用任何 VM/GC/插件 API，`wake_post_locked` 只是非阻塞写唤醒 fd/IOCP。
   - GC 是 STW（owner 线程），外线程持锁时间只覆盖一次 deque push + 唤醒写；GC 等锁不会与其它锁形成环。
   - `pyl_aio_destroy`/`release_owner` 在锁内置 `closed`、摘队列，释放资源放在锁外，避免持锁回调/销毁 VM。

3. **mark 回调被限定为“纯枚举 + 置灰”**
   - `pyl_aio_mark_posts` 的回调签名只拿 `void*` + `Value`，不传 `pyl_ApiV1*`；实现里只调 `gc_mark_value`，不 `new_*`、不 `pcall`、不 `getattr/list_push/dict_set`，不读写 `posts` 结构，不分配 VM 对象。
   - 原因：此时在 STW 标记相位且持 `w->m`。任何分配都可能触发 GC 重入、跑插件 `mark`/终结器、再次抢 `w->m`，造成 GC-in-GC / 自死锁 / 队列结构变化；任何脚本调用还可能反过来 post，破坏遍历。
   - 灰栈扩容属于 GC 内部记账（不跑用户代码、不触发新的 GC），与“插件/业务分配”分开；回调层不暴露分配入口。

4. **门禁与回归**
   - `PYLUA_APICHECK` 可在插件面向的分配/调用入口断言 `vm.gc.phase` 不处于 mark 遍历态，发现“mark 里调 API”直接 abort。
   - 回归：611/615 + 新增“外部线程 post 与 owner 线程 `gc.collect()` 并发”用例，开 `PYLUA_GC_STRESS=1`/`PYLUA_GC_POISON=1` 跑多轮；观察 `posts` 不丢、payload 不悬垂、无死锁。
   - 代码审查点：`pyl_aio_mark_posts` 的 `lock_guard` 范围内只允许 `cb(ud, payload)`；`cb` 实现只允许 `gc_mark_value`；`pyl_aio_post` 持锁期间禁止任何 VM API。

剩余风险：`std::deque::push_back` 自身可能 OOM（发生在 `aio_post` 的发送线程，不在 GC 标记期；返回 0/异常需由插件处理），以及 GC 等锁的延迟（临界区已压到最小）。

### 10.3 语言特性能否缓解这两个问题

可以**缓解**，但不能单靠语言特性根除；根因是 `longjmp` 会跳过析构、以及 C ABI 不能安全传播 C++ 异常。

**对 `roots_push` 的 OOM/longjmp**

- 普通 RAII 不够：`PinGuard`/`lock_guard` 的析构在 longjmp 时被跳过，不能保证收口。仓库现有的 `JmpCleanup`/`CxxGuard` 是“RAII + 宿主清理链”的变体，能用，但必须显式登记，不是语言自动保障。
- C++ 异常不可行：核心是 `-fno-exceptions`，插件是 C ABI；让 `bad_alloc` 穿过 C 栈帧是 UB，不能作为局部缓解。
- 最有效的语言/API 组合：作用域构造时预扩容根槽（`roots_reserve(n)` 或 `RootScope` ctor 预留），把可能 OOM 的分配提前到“还没 push 任何值”的时刻；之后的 `roots_push` 变成 `noexcept`、不分配。失败就整段放弃，不会出现“push 了一半再 longjmp”。
- `std::expected`/错误码版 `roots_push` 可替代 longjmp，但调用方必须逐点检查，且值仍未挂根；只适合作为“预扩容失败”的返回，不适合常规路径。
- `std::optional`/`std::variant` 只能表达失败，不解决析构跳过。

**对 aio 队列锁 + mark 不分配**

- `std::lock_guard`/`std::unique_lock` 已经解决“正常异常/早退忘记解锁”，但 longjmp 在锁内仍会跳过解锁；所以真正的纪律是“锁内绝不 longjmp/分配/调 VM API”，语言特性只能保证正常路径。
- `noexcept` 标记回调 + 固定大小/就地遍历（`std::array`、侵入式链表）可把 mark 变成零分配；`std::deque` 的 push 分配发生在 `aio_post`，不在 mark 期，可接受。
- C++20 `std::atomic<std::shared_ptr<const Snapshot>>`（或 RCU 式不可变快照）能让 GC 在锁外遍历快照、零分配；代价是 `aio_post` 侧复制/发布快照（O(n) 或 O(1) 持久链），且发布分配失败要在 post 侧处理。这是最接近“用语言特性消除锁内 mark”的方案。
- `std::atomic` 引用计数 + `shared_ptr` 可保障 `AioWake` 生命周期，但不能替代队列结构一致性；`std::mutex` 仍是最简可靠解。
- `[[nodiscard]]`/`noexcept`/静态分析只能做纪律约束；真正兜底是 APICHECK 在分配入口断言“当前处于 mark 相位即 abort”。

**结论**：语言特性适合做正常路径的自动收口、失败表达、零分配约束、快照发布；但“longjmp 跳过析构”和“C ABI 不能抛异常”是硬约束，最终仍要靠：作用域入口预扩容、锁内/标记期禁止分配与重入、`pcall_native` 作为插件 C 资源的安全边界、不可变快照或侵入式队列减少锁内工作。

### 10.4 四项各自的解决方式

**1. 作用域入口预扩容（把 OOM 前移）**

- 增加 `roots_reserve(vm, n)`：作用域开始前一次性扩容，失败时还没 push，longjmp 干净。
- `RootScope`/`RootFrame` 构造函数接收容量（或默认预留 64），`roots_push` 变成 `noexcept`、只写槽不分配。
- 宿主在插件分发入口统一预留一个基线容量（如 64），覆盖绝大多数插件调用；超出时插件必须显式 `roots_reserve`。
- 循环/批量场景在循环入口预留上界，而不是每次 push 时扩容；无法预估时按块预留（如每 256 个）。
- 内部实现可保留一个固定大小的 per-call 根 slab，`roots_push` 只 bump 指针；slab 用尽即断言/返回错误，避免隐式 realloc。

**2. 锁内/标记期禁止分配与重入**

- 签名约束：mark 回调只收 `void* + Value`，不传 `pyl_ApiV1*`；回调声明 `noexcept`。
- 相位断言：在 `new_*`、`pcall`、`getattr`、`dict_set` 等会分配/重入的入口检查 `vm.gc.mark_phase`，开发档直接 abort。
- 静态门禁：扫描 mark 实现中是否出现 `api->`、`new_`、`pcall`、`malloc`、`push_back` 等；纳入 `trav_check`/专用 checker。
- 锁内纪律：`lock_guard` 只包住“纯遍历/纯 push”，不调用 VM API；`aio_post` 持锁期间禁止任何可 longjmp 的操作。
- 把“标记”与“锁”拆开：锁内只做快照/摘链，锁外做 `gc_mark_value`（见第 4 项）。
- 调试期用 `std::mutex::try_lock`/所有权标记检测重入；GC 期置全局 `mark_phase`，插件 API 入口统一检查。

**3. `pcall_native` 作为插件 C 资源的唯一安全边界**

- 规定所有可能 longjmp 的插件段必须包在 `api->pcall_native` 内：落点返回非 0，插件先释放 C 资源，再 `raise_value` 重抛或吞掉。
- 提供清理回调/RAII 桥：`pcall_native(vm, fn, ud, &err)` + `on_fail(ud)`，或注册到宿主的 `JmpCleanup`/`CxxGuard` 清理链。
- 入口检查：`raise`/`roots_push` 等可能 longjmp 的 API 在 `vm.recover == null` 时直接 abort/诊断，强制调用者先进入保护窗。
- 禁止插件自建 `setjmp`；若必须，落点内先 `roots_release(mark)`、释放资源，再重抛。
- C++ 插件用 `std::unique_ptr`/scope guard 持有资源，但必须在 `pcall_native` 落点内手动/清理链收口，不能依赖普通析构跨 longjmp。
- 文档 + 静态检查：插件入口/钩子内出现 `malloc`/`fopen`/`new` 且未包 `pcall_native` 的，列为审查项。

**4. 不可变快照或侵入式队列减少锁内工作**

- 原子不可变快照：`std::atomic<std::shared_ptr<const Snapshot>>`；`aio_post` 生成新快照并发布，GC/mark 只 load 快照，锁外零分配遍历。代价是 O(n) 复制或持久链 O(1) prepend。
- 持久不可变链：`shared_ptr<const Node>` 单链表，post 原子换头，mark 沿链遍历；drain 由 owner 独占摘链。无锁、无 mark 分配，节点在 post 时分配。
- 双缓冲/swap：post 在锁内追加 pending；owner 在 safepoint 前 `exchange` 到 mark 缓冲，GC 标记新缓冲，drain 后回收旧缓冲；锁只覆盖交换。
- 分块快照：锁内把至多 K 个 payload 拷到栈上固定数组，解锁后标记；循环处理剩余 K 个（每次短锁、标记在锁外），K 固定不分配。
- 侵入式 MPSC 队列：原子 `next` 链表 + hazard pointer/epoch 回收；GC 无锁遍历，drain 摘链；避免 mark 期分配，但需内存回收方案。
- 有界队列：限制 `posts` 上限，mark 在锁内就地遍历；因为队列有界、mark 纯置灰，临界区可预测（最简，但限制插件）。
- 选择：优先“锁内分块拷贝 + 锁外标记”或“原子不可变链”，前者改动最小，后者锁竞争最低。

### 10.5 单线程 VM 特性下的优化

前提：**VM 内核（GC、分配、roots、插件回调）是 owner-thread-only**；但 `aio_post`、`aio_wake`、`threads`/channel 是真实的跨线程边界。不能把整个运行时当纯单线程，但可以把跨线程面收缩到“只传 token/唤醒”。

1. **aio 双队列拆分（最大收益）**
   - owner 线程队列：存 `pyl_value`，只由 owner 线程 push/drain，无锁；GC mark 直接遍历，不需要 `w->m`。
   - 外部线程邮箱：只允许 `PYL_NONE`/int token，用 SPSC/MPSC 原子环或原子栈；GC 不扫描、不涉根。
   - 结果：`pyl_aio_mark_posts` 的锁和“锁内不得分配”问题同时消失；外部线程也不再需要（也无法）pin 脚本值。

2. **roots 去锁/去原子**
   - 每个 VM 一根栈，只有 owner 线程读写；`roots_push` 不需要任何同步。
   - 插件分发入口预扩容一个 per-call slab/基线容量，push 只 bump 指针，OOM 前移；单线程下无 ABA/竞态。

3. **多 VM 单线程**
   - 各 VM 独立 roots/GC/aio 队列，无需跨 VM 锁；避免任何静态可变全局（插件函数表保持只读）。
   - `threads` 的 worker VM 各归其线程，仍通过 channel 通信；GC 不共享。

4. **GC/标记路径简化**
   - 已是 STW owner-only，可去掉防御性原子/锁；mark 仍然禁分配、禁 API，但不再需要处理“外线程正在 push 队列”。
   - 插件 `mark` 钩子只在 owner 线程 GC 期调用，无需并发保护。

5. **仍需并发处理的少数点**
   - `aio_wake` 的跨线程信号（原子标志/管道/IOCP，不涉 GC）。
   - 外部邮箱的发布/消费（原子 head/tail 或短锁，不扫 `pyl_value`）。
   - `AioWake` 的 `closed`/refcount 生命周期（原子引用计数或短锁，锁外销毁）。
   - channel/threads 自己的等待/唤醒（已有锁，不属于 VM 根/GC）。

约束与代价：

- 必须收紧 `aio_post` 契约：外部线程只传 token/`PYL_NONE`；脚本值只能 owner 线程 post，或放在 owner 对象的 `mark` 槽里传 key。
- owner 队列必须严格 owner-thread-only；第三方插件从外线程调 VM API 仍是 UB，需文档/调试断言。
- `roots_push` 的 OOM 仍是 longjmp 问题，单线程不能消除；靠“入口预扩容 + `pcall_native`”解决，不靠锁。

一句话：按“VM 内单线程、跨线程只传 token/唤醒”重构，aio 队列锁和 roots 同步基本可以删掉；但线程边界不能假装不存在，必须把它压缩成无脚本值的原子邮箱。

---

## 11. 实施记录（2026-12-05）

按 §2–§6 落地；§10.5 的“aio 双队列/去锁”属后续独立重构（本轮 `aio_post` 仍按 §5 保留 `pyl_value` + `AioWake::m` 锁，GC 标记期锁内纯枚举）。

- 宿主：`pyl_ApiV1` 62 槽；`VM::ext_roots_floor` 在 `ext_trampoline` / `pyl_ext_plugin_call` / `invoke_ext_cb` 进入插件前保存并置为入口 `roots_n`，正常返回与 longjmp 落点都恢复；`roots_release` 双向夹紧（floor ≤ mark ≤ roots_n）。
- 删除：`VM::pins/pins_n/pins_cap/pin_free/pin_scope/*`、`pin_grow_values/pin_grow_free/pin_scope_push/x_pin/x_unpin`、`gc_mark_roots` 的 pins 扫描、`vm_destroy` 的三块释放。
- aio：新增 `pyl_aio_mark_posts(VM&, cb, ud)`；`gc_mark_roots` 以只置灰回调枚举队列 payload。
- 插件：A 类直接删（各模块入口、socket/expat/sqlite 无 safepoint 构造）；B 类改 mark 钩子/容器（testext PostProbe、mariadb 模块值、ctypes 闭包仍走 `_clo_roots`）；C 类改 mark/push/release（ctypes 批量、socket gai/select、mariadb 行/异常、psycopg 描述项/入口）。
- 新增用例：`649_ext_roots`、`650_abi_layout_gate`（`tests/ext/badlayout.c`）；611/615 增加 `gc.collect()` 后送达验证。
- 验证：`./build.sh release` OK；`build/tests` 34013/0；`JOBS=4 tools/run_suite_parallel.sh` 447/0；`tests/ext` gate OK；28 个 ext 相关用例 `PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1` 0 失败；R16 归零（R19/R20 为 keep 表时代的过期规则，另行退役）。

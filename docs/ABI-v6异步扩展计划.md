# ABI v6 实施计划：asyncio L1 事件桥 + 8 个通用槽

> **布局提示（2026-12-05）**：ABI v7 最终布局已删除 `pin/unpin`、把 v2–v6 全部槽前移 2 位（版本号仍 7，62 函数槽），并新增 `roots_mark/roots_push/roots_release`；本文中的“60 槽/17 槽”、`api->pin` 契约与 `v6_slots` 计数是当时状态。当前表结构与 aio 根契约见 [插件开发](插件开发.md) §2/§2.5、[精确根与safepoint](精确根与safepoint.md) §3.3。

> 状态：**已实施（2026-12-05）**，未提交。门禁：`build.sh release` OK；`--test-suite tests/suite` **414 通过 / 0 失败**（默认与 `MIMALLOC=1` 两档）；`build/tests` **34001 通过 / 0 失败**（`MIMALLOC=1` 档 34009/0）；`build.sh check` PASS；`tests/ext` 门禁 OK。
> 关联：[ABI-v5扩展计划.md](ABI-v5扩展计划.md)（表尾追加 / `struct_size` 探测范式）、[DB-API设计.md](DB-API设计.md)、[插件开发.md](插件开发.md)、[已知问题.md](已知问题.md)、psycopg 驱动轮（`.zcode/plans/plan-sess_0496fc63-*.md`）。
>
> **执行偏差（2026-12-05）**：①`aio_watch` 的 `int64 token` 在宿主内部按 `int` 截断（与 aio 事件 token 同域）；②Windows 后端 `WSAPoll` 需 `_WIN32_WINNT>=0x0601`（`aio.cpp` 顶部本地定义），首版仅 socket，混合模式（WSAPoll 与在途 IOCP）保留 2ms 上限；③未单列 `aio_wake_handle`——`aio_warm` 幂等（复用 `pyl_aio_warm`）；④新增宿主内建 `__aio_watch/__aio_unwatch/__aio_drain_posts/__aio_set_running`（脚本层接线用）；⑤asyncio 空转点的**纯定时器分支也改走 `__aio_poll_take`**——`time.sleep` 不可被跨线程唤醒，不改则 `aio_post` 要等定时器到期（计划外必需修复，见 611）；⑥`self_value` 的异常安全：新增 `VM.ext_self`，在 13 个 hooks 分发点保存/恢复，并在 `pyl_land_recover` 与协程首启落点清空；⑦R19/R21 门禁：`pyl_aio_drain_posts`/`pyl_aio_poll_take` 循环加 `KeepRelease`、落点首句 `pyl_gc_pause_land`，`x_kwargs` 循环加 `KeepRelease`；⑧测试插件并入 `tests/ext/testext.c`（未新建 `aioext.c`），复用既有 `testext.pil` 构建目标；⑨旧用例 584/587 的 golden 首行 `abi: 5`→`6`、`tests/ext/main.pyl` 断言改 6；⑩**修复轮（两处实施发现）**：A. 插件侧登记无消费者——`aio_watch` 无回调登记改为默认 one-shot（新增 `PYL_AIO_LEVEL`，脚本 `add_reader` 传 LEVEL 保持 asyncio 语义），B. 同版本表尾追加 `aio_watch_cb`（第 17 槽，43→60），就绪回调在循环线程执行，默认 LEVEL；用例 615；`v6_slots` 计 17。

---

## 1. 裁定结果（本轮固定）

| 项 | 裁定 |
|---|---|
| 实施范围 | **L1（事件桥）+ 通用 8 槽**；L2（原生 awaitable）、L3（原生让出）不做 |
| 版本 | `PYL_ABI_VERSION` **5 → 6**（可探测；v1–v5 布局与行为零变更） |
| 槽位 | **17 槽**（L1 事件桥 8 + 通用 8 + 就绪回调 1），43 → 60；**不预留** L2 槽位、不留空槽 |
| `pyl_obj_hooks` | **不变**。原稿的 `cancel` 钩子与 `PYL_OBJ_ASYNC` 位取消——取消语义仍在脚本侧（现状即如此，见 5.2） |
| 用例编号 | 610–612、615（602 归 psycopg 阶段 1；603–609 已被 psycopg 计划占用） |

> 相对上一版规划稿的偏差：①槽位从"7 槽 + 2 hooks"收敛为"8 槽 + 0 hooks"（`cancel` 降级为脚本侧，owner 清理改为显式传参 + `gc_free_plugin` 收口）；②`aio_wake_handle` 并入 `aio_warm`（`pyl_aio_warm` 本身幂等，重复查询返回同一句柄）；③追加 5 个与 asyncio 无关的通用槽（`self_value/find_global/pcall_kw/kwargs/repr_value`）；④再追加 3 个脚本世界互操作槽（`isinstance/plugin_self/type_name`）；⑤实施后修复"插件侧登记无消费者"的发现，同版本表尾再追加 `aio_watch_cb`（第 17 槽），14–17 均随版本 6 发布，不新开版本。

---

## 2. 目标与边界

**目标（L1）**：`.pil` 插件能把"外部就绪 / 完成"事件注入 asyncio 事件循环，且

- 循环可真正阻塞等待插件登记的 fd，不再 2ms 短轮询；
- 解除 63 fd 上限（`FD_SETSIZE`）与"Windows 仅 socket"限制（socket 首版）；
- 任意线程可把完成回调投递回循环线程并唤醒阻塞中的 poll；
- 插件对象被 GC 回收时，宿主自动注销其登记、丢弃其排队回调；
- `add_reader/add_writer/remove_*` 签名不变，driver 脚本层零改动。

**顺带交付（与 asyncio 无关，同版本发布）**：8 个通用槽补齐 ABI 日常缺口——`self_value`（插件取自身 `pyl_value`）、`find_global`（按名取任意对象）、`pcall_kw`（关键字调用）、`kwargs`（`**kwargs` 透传）、`repr_value`（安全格式化）、`isinstance`（类判定）、`plugin_self`（安全下转型）、`type_name`（类型名）。

**不做**：原生协程/原生让出；原生 awaitable（插件对象直接 `await`）；`cancel` ABI 钩子；管道（Windows）与非 socket HANDLE；io_uring；`__net_*` 语义调整。

---

## 3. 现状与缺口（已核实）

| # | 缺口 | 证据 |
|---|---|---|
| 1 | ABI 全是同步调用，无就绪/完成通道 | `src/host/pylua_ext.h:107-193`，43 槽均立即返回 |
| 2 | 插件对象不能被 await | `src/runtime/runtime.cpp:457-472`，`T_PLUGIN` 直接 TypeError（L2 才处理） |
| 3 | 原生 aio 底座不对插件开放 | `src/core/aio.cpp:769-854`、`src/pyl.h:1224-1240`；仅 `__net_*`/`__aio_poll_take` 可达 |
| 4 | 脚本就绪等待靠 select 轮询 | `stdlib/asyncio.pyl:18-22、220-304、329-353`：Windows 仅 socket、63 fd、`_FD_POLL_MS=2`、依赖 `_socket.pil` |

另两个会影响实现的细节：

- `free` 钩子禁触 VM/api（`pylua_ext.h:67`）→ 就绪登记与排队回调必须**宿主代管**，在 `gc_free_plugin`（`src/core/gc.cpp:1309`）收口。
- `pyl_aio_destroy` 在 `vm_destroy` 中早于 `gc_free_all`（`src/runtime/runtime.cpp:3966-3987`）→ 销毁顺序必须是"先摘登记/丢回调，再跑插件 free"；`AioWake` 的 `closed` 位与引用计数已经是现成的安全网。

---

## 4. 设计总览

```
插件线程 ──aio_post(handle, …)──▶ AioWake.posts (mutex+deque) ──wake──▶ 循环 poll 提前返回
                                                                          │
脚本循环 _run_once ── __aio_drain_posts() ────────────────────────────────┤
                    └─ __aio_poll_take(timeout) ──▶ (token,status=3/4,∅) ─┤
插件 ──aio_watch(owner,fd,mask,token)──▶ AioState.ready[fd] ──epoll/kqueue/WSAPoll──┘
脚本 add_reader ── __aio_watch(NULL,fd,…) ──▶ 同一张表
```

单一事件队列、单一 poll 点，脚本与插件共用同一套就绪设施；区别只在 `owner`（插件对象）与 token 的归属表。通用 8 槽不进这张图——它们与事件通道无关，只在 5.1.1 定义。

---

## 5. 详细设计

### 5.1 ABI 表面：表尾 17 槽（43 → 60）

```c
// 就绪位（aio_watch / aio_watch_cb 的 mask）
#define PYL_AIO_READ     1u
#define PYL_AIO_WRITE    2u
// 就绪登记 flags
#define PYL_AIO_ONESHOT  1u   // 触发一次后宿主自动摘除
#define PYL_AIO_LEVEL    2u   // 无回调登记保持登记（脚本 add_reader 用）

// ---- v6 表尾追加（asyncio 事件桥 8 槽；L2 不预留） ----
int   (*aio_watch)(pyl_vm*, void* owner, int fd, uint32_t mask,
                   int64_t token, uint32_t flags);
int   (*aio_unwatch)(pyl_vm*, void* owner, int fd, uint32_t mask, int64_t token);
void* (*aio_warm)(pyl_vm*);                       // owner 线程；幂等；返回唤醒/投递句柄
int   (*aio_wake)(void* handle);                  // 任意线程
void  (*aio_wake_ref)(void* handle);
void  (*aio_wake_unref)(void* handle);
int   (*aio_post)(void* handle, void* owner, pyl_cfun_t fn,
                  void* user, pyl_value payload, uint32_t flags);  // 任意线程
int   (*aio_running)(pyl_vm*);                    // 1 = 事件循环正在运行

// ---- v6 表尾追加（通用 8 槽；与 asyncio 无关，同版本发布） ----
pyl_value (*self_value)(pyl_vm*);   // 当前分发的插件对象；非钩子/函数调用期 → PYL_NONE
pyl_value (*find_global)(pyl_vm*, const char* module, const char* name, int* err);
pyl_value (*pcall_kw)(pyl_vm*, pyl_value fn, const pyl_value* args, int n,
                      pyl_value kwdict, int* err);
pyl_value (*kwargs)(pyl_vm*);       // 当前调用全部关键字 → 新 dict；无 → PYL_NONE
pyl_value (*repr_value)(pyl_vm*, pyl_value v, int* err);
int       (*isinstance)(pyl_vm*, pyl_value v, pyl_value cls, int* err);   // 1/0/-1(抛错)
int       (*plugin_self)(pyl_vm*, pyl_value v, const pyl_obj_hooks* hooks, void** out);
const char* (*type_name)(pyl_vm*, pyl_value v);   // 下次 API 调用前有效

// ---- v6 同版本表尾追加（1 槽）：就绪回调 ----
int (*aio_watch_cb)(pyl_vm*, void* owner, int fd, uint32_t mask, int64_t token,
                    uint32_t flags, pyl_cfun_t fn, void* user);
// 就绪时在循环线程调用 fn（arg(0)=token）；默认电平触发（回调内消费或 unwatch），
// PYL_AIO_ONESHOT 触发一次即摘
```

契约要点（写进 `pylua_ext.h` 注释与 `docs/插件开发.md`）：

- `aio_watch/aio_unwatch/aio_watch_cb` **只允许 owner 线程**；`owner` 必须是插件对象的 `self`（或 NULL），用于 GC 回收时宿主自动摘除。
- `aio_unwatch` 返回后保证该 `token` 不再产生事件（同线程同步语义）。
- **无回调登记默认 one-shot**（事件进脚本队列，插件侧没有消费者时避免空转）；`PYL_AIO_LEVEL` 保持登记（脚本 `add_reader` 传 LEVEL）。**有回调登记默认 LEVEL**（回调自行消费/unwatch）。
- 同一 `fd` 可登记多个 `(mask, token)`；同一 token 在一次 poll 内至多产生一个事件/回调。
- Windows：`fd` 必须是 socket（`WSAPoll` 语义）。非 socket 在 `aio_watch` 处直接返回 -1（**注册期失败**，不像现在静默到空转点）。
- `aio_warm` 在 owner 线程调用一次并保存句柄；`aio_wake_ref` 在把句柄交给线程前加引用，线程退出/对象 `vm_state` 释放时 `aio_wake_unref`。
- `aio_post` 任意线程可调；`payload` 由宿主 aio 队列自持有根（GC 标记期枚举，v7 起）。回调里 `api->arg(vm, 0)` 取得。owner 线程 post 前用 `roots_push` 保活、post 后即可 `roots_release`；跨线程只允许 `PYL_NONE` / int token，真实脚本值放 owner 对象的 `mark` 槽。
- `aio_post` 的 `owner` 用于对象回收时丢弃排队回调；`owner=NULL` 表示"不绑定对象"，回收期不再保证（由插件自行保证句柄有效）。
- 禁止从线程里调用其它任何 ABI 槽（与 `docs/插件开发.md:107,206` 既有契约一致）；`aio_post/aio_wake` 是唯一豁免通道。

#### 5.1.1 通用 8 槽契约与实现锚点

| 槽 | 契约 | 实现锚点 |
|---|---|---|
| `self_value` | 返回当前正在分发的插件对象的 `pyl_value`（`getattr/setattr/call/iter/next/len/getitem/contains/repr` 期间）；其余时刻 `PYL_NONE`。分发期间对象必活；需要长期持有自身时在对象 `mark` 钩子中登记——补掉 hooks 只有 `void* self` 的洞 | 新增 `VM.ext_self`（`PluginObj*`），在各 hooks 分发点进出置位/恢复：`src/core/object.cpp:2553/3520/4531/5509` 及同文件 iter/len/contains/setattr 分发、`src/core/repr.cpp:368`、`src/runtime/loadlib.cpp:615` |
| `find_global` | 按 `模块.名字` 取任意对象（类/常量/函数）。`module` 为 `NULL`/`""`/`"builtins"` → 内建；否则查 `sys.modules[module]`。缺失或取不到 → `*err=1` + `PYL_NONE`。**不触发 import** | 复用 `x_new_exception`（`src/runtime/loadlib.cpp:324`）已有的模块/属性查找；去掉"必须是异常类"的校验 |
| `pcall_kw` | 保护式关键字调用，等价脚本 `fn(*args, **kw)`；`kwdict` 为 `dict` 或 `PYL_NONE`。成功返回结果；失败 `*err=1`、返回异常值 | 内部 `pyl_call_kw`（`src/pyl.h:1112`）+ 本地 `setjmp`/`pyl_land_recover` 帧（照 `src/runtime/loadlib.cpp:29-60`） |
| `kwargs` | 当前插件函数/钩子调用收到的全部关键字实参 → **新 dict**（拷贝）；无关键字 → `PYL_NONE`。没有它插件无法实现 `**kwargs` 透传 | 拷贝 `vm.ext_kw`（该字段由 `ext_trampoline`/`pyl_ext_plugin_call` 维护：`src/runtime/loadlib.cpp:32-58、617-645`） |
| `repr_value` | 任意脚本值 → `str`（用于错误消息/日志）。**保护式**：`repr` 可执行用户代码，抛错 → `*err=1` + `PYL_NONE` | 内部 `pyl_repr`（`src/pyl.h:1107`）+ 保护帧 |
| `isinstance` | 类成员判定，等价脚本 `isinstance(v, cls)`。返回 1/0；判定过程抛错（`__instancecheck__`、非类第二参等）→ `*err=1`、返回 -1。用于把 `pcall` 带回的异常映射到 DB-API 类 | 复用 `isinstance` 内建 `n_isinstance`（`src/runtime/runtime.cpp:450`），照 `x_truth` 的 `prot_call` 范式（`src/runtime/loadlib.cpp:190`）加保护 |
| `plugin_self` | 安全下转型：`v` 是 `T_PLUGIN` 且 `hooks` 指针相同 → `*out = self`、返回 1；否则返回 0（`*out` 置 NULL）。hooks 按**指针同一性**匹配（静态常量表约定）。与 `self_value` 互为反向 | 两次字段比较（`PluginObj.hooks` / `PluginObj.self`，`src/pyl.h:329`） |
| `type_name` | 值 → 类型名 C 串（永不执行用户代码、不分配）：内建给 `"str"/"int"/…`，实例给类名，插件对象给 `hooks.type_name`/类型名。**返回值在下次 API 调用前有效**（scratch 缓冲，`pyl_type_name` 既有约定） | 直接包 `pyl_type_name`（`src/core/object.cpp:2080-2127`） |

边界：这 8 槽都不触碰生命周期与 GC 语义（`self_value`/`plugin_self` 只是取值，不改变 v5 的 mark/barrier 契约）；`find_global` 不引入 import 语义；`kwargs` 每次调用返回新 dict，修改它不影响原调用；`isinstance` 与 `repr_value` 是仅有的两个可能执行用户代码的通用槽，一律走保护帧。

### 5.2 为什么不需要 hooks 变更

- **取消**：L1 没有原生 Future，取消是脚本行为——`Task.cancel` → 脚本包装层移除 reader/writer → 调插件**已有的同步方法**（如 libpq `PQcancel`/`cancel_conn`）收口。ABI 不需要新钩子；插件侧没有"宿主帮我取消"的语义，也就没有钩子要加。L2 若落地再加。
- **owner 归属与 self 取值分开**：owner 仍由 `aio_watch/aio_post` 显式传 `self`，不在分发点做暗绑定（宿主只在 `gc_free_plugin` 查表）。`self_value` 虽然要在分发点维护 `VM.ext_self`，但只用于取值，不参与归属/清理决策——两件事不耦合。

### 5.3 内核变更（`src/core/aio.cpp`）

1. **就绪表**（新）：
   ```cpp
   struct ReadyWatch { int64_t token; uint32_t mask; uint32_t flags; void* owner; };
   // POSIX：并入 FdEntry（复用 fd_rearm 的 epoll/kqueue 注册）
   struct FdEntry { std::vector<Watcher*> rd, wr; std::vector<ReadyWatch> rdy; };
   // Windows：独立表
   std::map<int, std::vector<ReadyWatch>> ready;
   ```
   `fd_rearm`（`aio.cpp:238-259`）的兴趣位改为"操作 watcher 或就绪登记非空"；`watch_detach` 的"最后一个摘除即注销"同理考虑 `rdy`。
2. **事件格式**：沿用 `AioEvent{token,status,payload}`，新增 `status=3`（读就绪）/`4`（写就绪），`payload` 空。POSIX 在 `aio_poll` 完成操作分发后，按 `ready` 集合逐 fd 补推；Windows 走 `WSAPoll`。
3. **`aio_poll` 分支**：
   - POSIX：epoll/kqueue 一并返回就绪集合，无额外阻塞语义 → 直接出事件。
   - Windows：`WSAPoll` 与 `GQCS` 不能同时阻塞。纯就绪（无在途 IOCP 操作）→ `WSAPoll(timeout)` 真阻塞；混合场景 → 保留短上限（2ms）并记入已知问题。**驱动场景（libpq/MariaDB）是纯就绪，不降级。**
4. **`aio_pending`**：`pending.size() + Σ ready 条目数`，否则循环空转点会把"只有登记"误判成无可等待。
5. **邮箱**：`AioWake` 增 `std::deque<AioPost> posts`（与 `closed` 同一把锁）；`pyl_aio_post` 入队后立即 `pyl_aio_wake`（同锁内判断 `closed`）。新增 `pyl_aio_drain_posts(VM&)`：逐条出队 → owner 存活/未释放校验 → 设 `ext_args_base` 指向一个临时栈槽（`payload` 放在 `co->stack[ab]`，`nargs=1`）→ 调用 `fn`。每个回调按 `ext_trampoline`（`src/runtime/loadlib.cpp:29-60`）同型做 `setjmp`/`pyl_land_recover` 包裹，异常恢复 VM 上下文后重抛。
6. **owner 回收**：`pyl_aio_release_owner(VM&, void* owner)` —— 摘除该 owner 的全部 `ReadyWatch`、丢弃 `posts` 中同 owner 项；不调用任何插件代码。由 `gc_free_plugin` 在 `hooks->free` **之前**调用。
7. **销毁顺序**：`pyl_aio_destroy` 保持现状位置（`runtime.cpp:3974`）；其中清空 `ready`/`posts` 并把 `AioWake.closed=true`。之后 `gc_free_all` 里的插件 `free` 再跑，`pyl_aio_release_owner` 面对空表是无害 no-op。

### 5.4 Windows 范围：这里的"管道"指什么

- 这里的**管道**指**非 socket 的 HANDLE 类可等待对象**：`CreatePipe` 的匿名管道（典型是子进程 stdout/stderr）、命名管道（`\\.\pipe\…`）、控制台、串口。
- Windows 的 `select`/`WSAPoll` **只接受 Winsock 句柄**，因此现有 `add_reader` 与 `_fd_check`（`stdlib/asyncio.pyl:241-245`）对管道直接 OSError。
- CPython Proactor 的做法是对管道 HANDLE 发起**零字节重叠 `ReadFile`**，完成包进 IOCP，等价于"可读就绪"；写侧同型。它只对**自己创建/拥有**的管道这么做（零字节读会参与数据消费，第三方句柄可能干扰对方读取）。
- 本项目首版只做 socket：数据库/HTTP/自建服务端的连接都是 socket，覆盖驱动场景；管道（以及通用 HANDLE）二期按"零字节重叠读/写 + 仅限插件自有管道"的方案接入。
- 注意同名不同物：POSIX 唤醒用的 **self-pipe**（`aio.cpp:128-160` 的 `wake_fd/wake_wfd`）是宿主内部唤醒通道，与本条无关；文档与代码注释里出现"管道"时必须区分这两者。

### 5.5 脚本层（`stdlib/asyncio.pyl`）

- `add_reader/add_writer` → 本地表登记 + `__aio_watch(fd, mask, token, 0)`；`remove_*` → `__aio_unwatch`，返回值语义不变（True/False）。
- 新增 `_WATCH_REG[token] = (callback, args)`；`_aio_dispatch` 扩展：`status=3/4` → 查 `_WATCH_REG` → `call_soon(cb, *args)`（与 CPython 一致：回调入队而非就地重入）。
- 删除 `_FD_POLL_MS/_FD_RR/_fd_select/_fd_ready/_fd_prune` 与 `_fd_check` 的 select 探测；加入登记时若 `__aio_watch` 返回 -1 或抛 OSError → 直接抛 `OSError`（保留"注册期失败"的既有语义）。
- 空转点：`_watches` 或在途 aio 操作非空 → `__aio_poll_take(timeout)`；两者皆无 → 现有 `time.sleep` / deadlock 分支不变。
- `run_forever`/`run_until_complete` 入口调用 `__aio_set_running(1/0)`（宿主内建，单标志位），供 `aio_running` 读出。
- 移除对 `select`/`_socket.pil` 的依赖（`stdlib/select.pyl` 仍供其它模块使用，不改语义）。

### 5.6 生命周期时序（必须按此顺序）

```
GC 回收插件对象: gc_free_plugin → pyl_aio_release_owner(vm, self) → hooks->free(self)
vm_destroy:      ts_note_vm_destroy → pyl_aio_destroy(清 ready/posts, wake.closed=true)
                 → gc_free_all(插件 free) → pyl_vm_state_destroy(插件私有状态)
跨线程:          aio_wake/aio_post 在 closed=true 之后返回 0/-1，不触碰已释放的 IOCP/FD
```

---

## 6. 实施步骤（每步独立可验收）

| 步 | 内容 | 文件 | 验收 |
|---|---|---|---|
| A | ABI 头：版本 6、17 槽（8 aio + 8 通用 + aio_watch_cb）、`PYL_AIO_*` 宏；`pylua_ext.h` 注释写清线程/owner/pin 契约 | `src/host/pylua_ext.h` | 全量编译；旧 `.pil` 加载与套件不回归；`abi_version==6` |
| B | 内核就绪表 + 事件 status 3/4 + `aio_pending` 口径 + `pyl_aio_watch/unwatch/release_owner`；POSIX 入 `FdEntry`，Windows `WSAPoll` | `src/core/aio.cpp`、`src/pyl.h` | `build/tests` 全绿；POSIX/Windows 各手工探针（脚本直调内建） |
| C | `x_aio_*` 8 槽 + 通用 8 槽实现（含 `VM.ext_self` 分发点接线）+ 表尾挂齐；`__aio_watch/__aio_unwatch/__aio_set_running` 内建 | `src/runtime/loadlib.cpp`、`src/core/object.cpp`、`src/core/repr.cpp`、`src/runtime/runtime.cpp:3551-3560` 附近 | `tests/suite/602` 原样通过（add_reader 语义不变）+ 610；612 的 8 槽探针 |
| D | 邮箱 + 唤醒：`AioWake.posts`、`pyl_aio_post/drain_posts`、`__aio_drain_posts`；`_run_once` 顶部排空 | `src/core/aio.cpp`、`src/runtime/runtime.cpp`、`stdlib/asyncio.pyl` | 611（后台线程唤醒延迟 < 100ms；回调异常口径） |
| E | owner 收口：`gc_free_plugin` 调 `pyl_aio_release_owner`；销毁顺序回归 | `src/core/gc.cpp:1309` | 612（GC 后旧 fd 事件静默、`vm_destroy` 有在途登记不崩） |
| F | 文档 + 全量门禁 + MIMALLOC 两档 | `docs/*`、`build.sh check` | 见第 8 节 |

---

## 7. 版本与兼容

- `PYL_ABI_VERSION` = 6；`pyl_ApiV1` 只在表尾追加，v1–v5 结构体的偏移不变。
- 插件探测：`api->abi_version >= 6` 才可调用新槽；低版本宿主上访问越界 → 插件自己的责任，文档明确。
- `pyl_obj_hooks` 零变更（`struct_size` 探测逻辑不动）。
- 旧插件行为零变更；`__aio_pending` 口径变化只影响有就绪登记的场景（旧脚本无此概念）。

---

## 8. 测试

- `tests/ext/testext.c` 增补 v6 导出（未新建 `aioext.c`，见执行偏差⑧）：`v6_slots`（17 槽非空计数）、`v6_watch/v6_watch_flags/unwatch`、`v6_probe`（`arm` 就绪回调 + 真实线程 `aio_post`/`aio_wake`）、`v6_selfbox/is_mine/self_outside`、`v6_find/kwargs/call_kw/repr/isinstance/type_name`。
- `tests/suite/610_asyncio_native_watch`：读/写就绪触发、`remove_*` 后静默、与在途 `sock_recv` 并存、>63 fd、纯登记无定时器不报 deadlock、fd 被关后事件不崩。
- `tests/suite/611_asyncio_native_post`：后台线程唤醒 < 100ms（验证无 2ms 封顶）、回调 `arg(0)` 取到 payload、回调抛错按循环顶层口径、循环退出后到达的 post 被丢弃。
- `tests/suite/612_abi_v6_async`：`abi_version==6` 且 17 槽非空；watch 在对象 GC 后自动摘除；`vm_destroy` 时有在途登记/排队 post 不崩；`aio_watch` 对非 socket（Windows）返回 -1；8 个通用槽——`self_value` 钩子内非 None / 钩子外 None、`find_global` 取 builtins 与模块类及缺失语义、`kwargs` 透传、`pcall_kw` 关键字调用、`repr_value` 对抛错对象返回 `*err=1`、`isinstance` 命中/未命中与抛错、`plugin_self` 同 hooks 取到 self / 异 hooks 与普通值返回 0、`type_name` 对插件类型/实例/内建三种取值。
- `tests/suite/615_asyncio_watch_cb`（修复轮）：`aio_watch_cb` 回调在循环线程执行、token 经 `arg(0)` 送达、回调内 `aio_unwatch`；无回调登记默认 one-shot 自动摘除；`PYL_AIO_LEVEL` 保持登记；回调登记随 owner GC 自动摘除。
- 回归：`tests/suite` 全量、`build/tests` 计数不变、`build.sh check`、`MIMALLOC=1` 两档、`tests/ext` 手工跑。
- 既有约束：每个特性/修复都必须有入库用例；不可自动化项逐条说明原因（见 [已知问题.md](已知问题.md) 体例）。

---

## 9. 文档同步

- `docs/插件开发.md` §5：新增"asyncio 事件桥"小节（8 槽、owner 契约、pin 契约、唯一跨线程豁免）与"通用 8 槽"小节（`self_value/find_global/pcall_kw/kwargs/repr_value/isinstance/plugin_self/type_name`）。
- `docs/已知问题.md`：删"2ms 降级"条；改 `select` 边界条（aio 不再依赖 `_socket.pil` 的 select）；新增"Windows 管道/非 socket HANDLE 不支持"。
- `docs/标准库说明.md`：asyncio 就绪层依赖改为宿主内建。
- `docs/psycopg驱动设计.md`（若届时已落）：标注就绪层可选原生实现。
- 本文件：实施后补"执行偏差"段（照 `ABI-v5扩展计划.md` 首部体例）。

---

## 10. 工作量（估算）

| 项 | 量 |
|---|---|
| ABI 头 + 注释 | ~80 行 |
| 内核（POSIX 就绪表 + Windows WSAPoll + 邮箱 + owner + 销毁） | 650–900 行 C++ |
| `loadlib.cpp` 8 槽 + 内建 | ~180 行 |
| 通用 8 槽（`self_value` 分发点接线 + 7 个包装） | ~200 行（含 `object.cpp`/`repr.cpp`/`loadlib.cpp` 十余处置位） |
| `asyncio.pyl` | 净减 ~90 行 |
| 测试插件 + 3 个套件 | ~350 行 |
| 文档 | ~120 行 |

---

## 11. 风险与已知限制

1. **Windows 混合模式**（IOCP 在途 + 就绪登记并存）仍是短轮询；只在同时用 `__net_*` 与插件就绪时出现，记入已知问题。二期可加 poller 线程把就绪 post 进 IOCP。
2. **WSAPoll 的 `POLLNVAL`**（socket 已被对方关闭）→ 摘除该登记并发 `status=2` 错误事件，避免循环里空转报错。
3. **电平触发的事件量**：单次 poll 内去重是必须的，否则可读 fd 每轮生成事件、`_ready` 无界增长。
4. **跨线程契约**：`aio_post` 的 payload 由宿主队列自持有根；跨线程只传 `PYL_NONE`/int token；对象释放后才到达的 post/事件属插件契约违约（与 threads 模块同口径，文档写明）。
5. **SOCKET 宽度**：`fd` 沿用 `int`（与 `__net_*` 一致）；64 位 `SOCKET` 超 `INT_MAX` 的场景不做承诺。
6. **POSIX `select` 后备后端**（`AIO_BACKEND_SELECT`）：就绪表也受 `FD_SETSIZE` 限制；该后端本就只作兜底。

---

## 12. 与当前 psycopg 轮的关系

- psycopg 阶段 1 的纯脚本 `add_reader`（已落盘、602 已写）**照原计划先走**，v6 落地不阻塞它。
- v6 落地时只替换 `asyncio.pyl` 内部实现 + 加内建；`add_reader/add_writer` 签名与语义不变 → psycopg/MariaDB 脚本层零改动。
- 建议落地时机：psycopg 阶段 2–6 完成后再做本计划；若期间第二个驱动也需要异步，提前到该驱动开工前。

---

## 13. 不做项（备查）

- **L2 原生 awaitable**（插件对象直接 `await`、`new_future`/`call_soon`/`cancel` 钩子）：需要在 `runtime.cpp:457-472` 放开 `T_PLUGIN` 并引入宿主 Future 与"当前循环"引用；本轮不预留槽位，需要时另起 v7 规划。
- **L3 原生让出**：`pyl_cfun_t` 在 VM C 栈上直接调用，挂起需 fiber/ucontext 或显式状态机，与 longjmp / GC STW 冲突，成本远超收益。
- 取消钩子：见 5.2，脚本侧已能完成同一语义。

### 13.1 明确不做（评估过、价值低于成本）

| 项 | 理由 |
|---|---|
| `new_bytes_nocopy`（零拷贝字节） | 收益最大但动 `Bytes` 释放路径 + 分配器归属（mimalloc/CRT 混用陷阱），必须单独一轮评估 |
| `new_memoryview` | psycopg 已有脚本包装；等 memoryview 语义收紧再议 |
| `delitem` / `delattr` / `hash` / `eq` / `richcompare` 钩子 | v5 已裁定不做，驱动无需求 |
| `new_slice` / `new_bytearray` | 可用现有槽组合；价值低于槽位成本 |
| `import_module` | C 侧触发 import 会牵扯 `__import__` 与循环导入；脚本 import 后传参更可控 |
| 异常 cause/args 批量设置 | `raise_value` + `setattr` 已覆盖 |
| `callable` 预检 | 回调直接 `pcall`；实例 `__call__` 的预检价值低 |

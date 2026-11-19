# PyOnLua 多线程设计（v0.10）：Lua 式单线程多 Universe + 消息传递

## Context

多线程此前被明确裁剪（技术方案.md:25 D7"单线程 VM"；已知问题.md:265）。v0.9 交付 asyncio/aio 后，用户裁定：**采用 Lua 的单线程哲学**——VM/GC 核心保持严格单线程（零锁、零原子、零改动），真并行走「一进程多 universe」：每 OS 线程一个独立 `vm_create()` VM（现有架构天然支持：builtins/modules/GC/strtab 全部 per-VM，runtime.cpp:1152-1216），线程间只做**拷贝语义消息传递**（复用 v0.6 serialize 模块），不做 GIL、不做 threading 兼容层。本轮交付：设计文档 + 阶段一编码（核心+asyncio 闭环）。

## 设计总纲（写入技术方案.md，修订 D7）

1. **纪律**：一个 VM 任一时刻只归属一个 OS 线程；GC/IC/驻留池/事件循环零协调成本。GC stress 红灯是 per-VM 问题，不被多线程放大（非阻塞依赖）。
2. **隔离体**：`threads.spawn(func_ref, args)` → 新 OS 线程内 `vm_create + bootstrap + import + call + vm_destroy`；结果经 serialize 字节串回传。函数以 **module+qualname 引用**传递（multiprocessing pickle-by-reference 同型），不做函数体序列化。
3. **Channel**：点对点、单读者（阶段一约束，多读者留待）、可选有界容量；native 队列存 serialize 编码字节，GC 不可见 → 零 GC 协调。Channel 跨 VM 以 int 句柄经注册表还原。
4. **asyncio 闭环**：`await threads.arecv(ch)` / `await threads.join(t)`——等待时挂 Future，发送方/子线程结束时 wake 对端 VM 的 poll；每 VM 独立事件循环**零改动**成立（asyncio 是 per-VM pyl 模块，prelude.cpp:1386 的 `_running_loop` 自动每线程独立）。
5. **可传值边界**：serialize 支持的类型（int/float/str/bool/None/容器/带 `__getstate__` 实例，实例要求两侧 VM 均已 import 定义模块）；函数/生成器/socket fd/文件对象不可传。

## 实施步骤

### 阶段 1：底层——g_aio per-VM 化 + 跨线程唤醒原语
- `src/core/aio.cpp`：删除进程级 `AioState g_aio`（aio.cpp:98），状态挂到 VM（pyl.h 加 `void* aio_state` pimpl 字段，避免 pyl.h 引 winsock 头）；`pyl_aio_*` API 全部改为传 `VM&`；`vm_create/vm_destroy`（runtime.cpp:1152-1216）管理生命周期。
- WSAStartup 改进程级引用计数（native 层 mutex，不碰 VM 纪律）。
- 新增 `aio_wake(vm)`：任意线程可调，唤醒本 VM 阻塞中的 `__aio_poll_take`。Win=`PostQueuedCompletionStatus` 到本 VM 的 IOCP（自定义 key/OVERLAPPED 标记识别，GQCS 侧转合成事件返回）；Linux=eventfd、mac/BSD=pipe（注册进本 VM kqueue）、select 后备=self-pipe。队列持久性保证 wake 不丢失。
- 回归：`tests/suite/235_asyncnet.pyl` 必须全绿。

### 阶段 2：Channel + threads 模块
- 新文件 `src/core/channel.cpp`：`ChannelImpl{mutex+condvar+deque<string> q, cap, closed, wait_vm}` + 进程级 `std::map<int, shared_ptr<ChannelImpl>>` 注册表（mutex 保护）；`send` 持锁入队后 `aio_wake(wait_vm)`；单等待者竞态用「poll 前非阻塞 try_recv + 持锁登记 wait_vm」消除。
- `src/pyl.h`：新 TypeTag `T_CHANNEL`、`T_THREAD`（**尾部追加**，守 .plc 兼容纪律，pyl.h:128-135）；GC 释放只减引用计数/摘注册表，不碰队列内容。
- `src/runtime/runtime.cpp`：注册 native——`threads._spawn(module, qualname, args_ser, ch_ids)`（新 std::thread，线程体内建 VM 执行，sys.path 从主 VM 序列化继承）、`threads._channel(cap)`、`_send_raw/_recv_raw/_recv_raw_timeout/_close`、`_thread_join/_thread_is_alive/_thread_result`。
- `src/runtime/import.cpp:14`：`g_script_dir` 迁为 per-VM。
- `src/runtime/prelude.cpp`：新增 `threads` pyl 模块（spawn/join/is_alive/result/channel 包装，编解码组合 serialize.dumps/loads）。
- `cli/pylua_main.cpp`：进程退出钩子——join 所有未 join 线程（对齐 CPython 非守护语义），`daemon=True` 线程 detach（子 VM 随进程终止，文档注明）。

### 阶段 3：asyncio 集成（闭环）
- `src/runtime/prelude.cpp` ASYNCIO_SRC：`threads.arecv(ch)/ajoin(t)`——非阻塞 try 后挂 Future + native 登记 `{ch/t → token, wait_vm}`；`_run_once` 的 `__aio_poll_take`（prelude.cpp:1348）被 wake 提前返回后 drain 就绪项 set_result（复用 v0.9 token→Future 注入模式，宿主 demo asyncio_host_demo.cpp 已验证同型方案，内建化）。子线程结束/退出路径 `aio_wake(owner_vm)`。
- 约束写入文档：一个 channel 同时只允许一个 VM arecv（否则 RuntimeError）。

### 阶段 4：文档 + 测试
- `docs/技术方案.md`：新增「并发模型」章节（原则/架构/API/契约/限制），修订 D7 决策记录；`docs/已知问题.md` 裁剪清单移除"多线程"；`docs/使用说明.md` 增 threads 用法。
- 新增 `tests/suite/240_threads.pyl`（spawn/join/result、channel 往返/有界/超时/close；**手冻期望**——CPython 无同语义，不可对拍）+ `241_threads_asyncio.pyl`（arecv 闭环、gather 多 arecv、线程与协程并发 echo；手冻）。
- `tests/test_all.cpp`：channel native 单测（容量/超时/关闭/竞态）。
- 压测：`PYLUA_GC_STRESS=1` + 多线程消息风暴，验证 per-VM GC 隔离无串扰（红灯未关闭期间此压测仅观察记录，不作门禁）。

## 验证
1. `build.sh` 全量构建 + `pyltests`（122 断言）全绿。
2. `pylua --test-suite tests/suite` 全绿（含 235_asyncnet 回归 + 新 240/241）。
3. 手工：IOCP wake 时序（arecv 挂起 → 对端 send → 结果回传 <100ms）；GC stress 压测 100 轮无新增崩溃形态。
4. CPython 语义等价脚本：同逻辑「协程版 vs 线程版」输出一致。

## 关键风险与既有复用
- 复用：serialize 模块（prelude.cpp:962-1178）、token→Future 注入管线（prelude.cpp:1465-1482 + 宿主 demo）、`vm_create` 每 VM 独立性、TypeTag 尾加纪律、`__ptr` 句柄式 GC 对象模式（pylua_api.h:96-105）。
- 风险：① wake 与 poll 入间的竞态（持锁登记 + 队列持久性消解）；② 子 VM import 找不到用户模块（sys.path 序列化继承）；③ select 后备平台的 fd 预算；④ 未 join 线程的退出语义（join-all + daemon detach）。
- 明确不做（保持 Lua 纪律）：GIL、共享堆、threading 兼容层、跨 VM 传 fd/函数体、channel 多读者、线程池/to_thread 糖（全量工具箱留阶段二）。
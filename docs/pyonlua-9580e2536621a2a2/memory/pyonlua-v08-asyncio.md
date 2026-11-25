---
name: pyonlua-v08-asyncio
description: v0.8 async/await+asyncio
  的脱糖契约/send三态/Task驱动协议；m_gen_send吞错存量修复；libuv桥契约（Future化）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_aaebf5c1-2d6c-4541-ae80-99b1fa437a52
---

PyOnLua v0.8（2026-11-19）async/await + asyncio 脚本核心；**v0.8.1 修订（用户裁定）：asyncio 底层重构为 CPython 3.12 asyncio 结构（Handle/TimerHandle/loop-attached Future/Task.__step/_run_once/Runner 语义 run+get_running_loop；sleep 同构 _set_result_unless_cancelled）、明确无栈协程模型、彻底移除 libuv（third_party/uv 模块/168 套件全删，依赖仅剩 yyjson）——230 对拍逐行不变**。门禁 122 + **33/33 套件**（230=CPython asyncio 同脚本 13 项逐行一致）+ stress 33/33 + await 链 GC stress。

**核心契约（后续开发须遵守）：**
- **await 脱糖**（NK_Yield op=2，专用——不复用 yield-from 偏差路径）：`it=__await_iter(x); v=None; head: r=it.send(v); a=__co_alive(it); JMPF a→done; v=yield r; JMP head; done: 值=r`。send 透传 ✓ return 值捕获 ✓ 挂起值经链上浮 ✓
- **send 三态**：`r=coro.send(v)` 返回值 + `__co_alive(co)` 判别——alive→r 为 yield 值（挂起 Future）；!alive→r 为 **return 值**（现有 send 通道不区分两者，alive 补判别，零契约变更）
- **Task 驱动协议**：`_step(v)`=send→`_post(r)`；`_wakeup(fut)`=异常→throw→**同样走 _post**（注入后协程可捕获续跑/挂新 Future/return——三态收口，勿"保守再 send 一步"：死协程再 send 抛 StopIteration 会被误当 Task 异常）
- **async def 恒协程函数**：child FnState 强制 PF_GENERATOR（无 await 体也惰性产 coroutine；注意 flags 属 child 不是父——曾置错层）
- **无栈模型与 I/O 注入契约（v0.8.1 取代旧 libuv 桥契约）**：async 函数=生成器帧状态机（await=yield，协程间 send 值传递，无独立执行栈；VM 有栈协程仅为生成器载体）；asyncio 分层=3.12 结构（Handle/TimerHandle→loop-attached Future→Task.__step/__wakeup→_EventLoop._run_once→Runner run）；异步 I/O 由宿主经 Future.set_result/set_exception 注入，**零外部 I/O 依赖（libuv 已移除）**，脚本层不绑后端
- asyncio 实现细节：Task(Future) 继承；_EventLoop call_soon FIFO + _scheduled 定时器（线性取最小=heap 语义+插入序）；gather 首异常传播；run 每次新循环；run_forever/stop/get_running_loop
- **注入操作契约（examples/asyncio_host_demo.cpp 实证，双跑稳定）**：① token 表桥——native 返回 token，Future 脚本侧创建持有（`_pending[tok]=fut`，GC 安全，宿主不碰 GC 对象）；② 单线程纪律——工作线程只 push 完成队列，`_host_complete`（set_result/set_exception）仅 VM 线程经 eng.call 触发；③ **泵驱动勿用 run**（_run_once 在 _ready/_scheduled 皆空时抛死锁错）——逐帧 `drain→注入→_pump`，_pump 对空转帧返回 False 歇 1ms；④ 异常 is_exc→set_exception→await 点抛（demo `caught:boom:job-e` 全路径验证）。引擎绑定注意：`def_fn` 不收函数指针（用 `def`）；`call<void>` 无特化（脚本函数尾补 True 用 `call<bool>`）；指南=使用说明 §9i
- **I/O 模型裁定（用户问询 Windows 下 Selector/Proactor 时明确）**：当前**两者皆非**——_run_once 无任何 I/O 多路复用原语（就绪队列驱动：TimerHandle 到期迁移 + Handle FIFO + 空转 time.sleep 至最近到期），Windows/Linux 同一实现；I/O 归宿主（持有句柄/等事件，完成经 Future.set_result/set_exception 注入）。**维持宿主注入契约**：_run_once 结构与 Selector 同构（就绪回调入 _ready），将来无论宿主选 IOCP（完成型）还是 select（就绪型，Windows 64 句柄限制）脚本层零改动——符合 D9"非核心不进内核"与 D7 单线程简单性；不建议在语言内核背平台 I/O 子系统

**存量缺陷修复（重要）**：`m_gen_send` 丢弃 pyl_resume 的 errored 标志、**把异常值当返回值返回**（m_gen_throw 有 throw 而 send 没有；自 v0.x 起）——已补 `if (err) pyl_throw`。任何经 send 驱动协程的新路径都依赖此语义。

**排障教训：**
- **GETFIELD 得 Bound 方法后调用：self 已绑，实参不可再含 receiver**（await 脱糖首版 `send(it, v)` → 下游收到 generator 对象当 send 值——症状：下游 yield 表达式值为 generator）
- 嵌套协程链问题定位法：先单层直驱（手工 send），再双层委托链，反汇编核对寄存器布局——本轮两次根因（Bound 实参/吞错）都由此锁死

**Why:** asyncio 是后续一切 I/O 能力的脚本地基；send 三态/Task 协议是其正确性支点；宿主注入契约决定 I/O 后端可零改动替换。
**How to apply:** 动 yield/resume/协程通道前先读三态契约；新异步原语一律返回 asyncio.Future 并经 set_result/set_exception 注入；驱动协程用 _step/_post 模式勿直连 send；被问及 Windows I/O 模型时——当前无内置 I/O（宿主注入），勿虚构 Selector/Proactor 实现。相关：[[pyonlua-v07-core-cond-libuv]]、[[pyonlua-backlog-difficulty]]

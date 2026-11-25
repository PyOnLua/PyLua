---
name: pyonlua-v09-aio-embed
description: v0.9 内置 aio 底座与内嵌同源裁定；Engine::call_async 契约与 gc_pin 教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_da7fa300-542f-45c8-9a27-d6ec5ebdaaed
---

PyOnLua v0.9（2026-11-20，分支 pyasyncio）：async I/O 选型裁定走**路径 A——运行时内置 aio 底座**（src/core/aio.cpp：Win=IOCP / Linux,Android=epoll / macOS,iOS,BSD=kqueue / 其余 select；无后台线程，poll/完成全在 VM 线程）。[[pyonlua-backlog-difficulty]] 中 libuv 路线作废（v0.8.1 已移除 libuv）。

**内嵌同源**（用户裁定）：Engine 嵌入与 CLI 同用内置后端，宿主无需提供 I/O。落地为 `Engine::call_async/try_call_async(_of)`（pylua_api.h）= `asyncio.run(fn(args))` 阻塞驱动；示例 examples/asyncio_embed_demo.cpp。宿主 Future 注入契约（asyncio_host_demo.cpp，使用说明 §9i）保留为可选路径（自有事件模型），已重标注"勿用 asyncio.run"仅限注入场景。

**Why:** natives（`__net_*`/`__aio_poll_take`）注册于 builtins，vm_create→vm_bootstrap 即装载——内嵌天然同源，缺的只是宿主侧驱动入口。

**How to apply:**
- call_async 实现：先解析 asyncio.run（pyl_str_c 有分配点，**必须在创建协程之前**），再 pyl_call 取协程，`gc_pin` 挂临时根后才跨 `pyl_call(runf, coro)` 调用点（防安全点 GC 回收未挂根协程）；try 版两段 pyl_pcall，协程异常经 pyl_type_name+pyl_strvalue 组 last_error。
- `asyncio.run` 空转防护：无 ready/无 timer/无 aio 挂起 → RuntimeError（防死锁）——纯注入场景空转帧必须逐帧泵（_pump 模式），勿 run。
- 门禁：套件 34/34（含 235_asyncnet，Win IOCP 实测）+ 单测 122 + embed/host 双 demo 绿；**stress 红灯（偶发 T_LIST 悬挂，csv.format 触发）仍开放**，见已知问题 v0.9 节。

---
name: pyonlua-v09-aio
description: v0.9 平台最优 I/O 底座（IOCP/epoll/kqueue）契约、asyncio 融合、内嵌同源裁定；GC stress
  T_LIST 悬挂红灯定位数据
metadata:
  node_type: memory
  type: project
  originSessionId: sess_aaebf5c1-2d6c-4541-ae80-99b1fa437a52
---

PyOnLua v0.9（2026-11-20）路径 A 落地：独立运行时内置平台最优 I/O 底座 + asyncio 融合（用户裁定：**内嵌场景同用内置后端，无需宿主提供**——natives 在 builtins，Engine 即用；§8a 注入契约双路径并存）。套件 34/34（235=Win IOCP 实测三跑逐字节一致）；**非 stress 全绿；stress 存在偶发 T_LIST 悬挂缺陷（唯一红灯）**。

**aio.cpp 契约（后续开发须遵守）：**
- 平台矩阵（编译期）：Win=IOCP（ConnectEx 须前置 bind + 完成后 SO_UPDATE_CONNECT_CONTEXT；AcceptEx 预建 socket + SO_UPDATE_ACCEPT_CONTEXT + 重绑 IOCP；WSARecv/WSASend 全量重叠；GQCS 批取≤64；close→ABORTED 事件在 dispatch 因 token 已摘而静默丢弃——**Win 的 watcher 在 ABORTED 到达前不释放**，ov 指向才稳定）；Linux/Android=epoll、macOS/iOS/BSD=kqueue（LT；FdEntry 合并同 fd 读写关注；就绪后本层一次 syscall 归一完成）；其余=select
- 统一完成模型：挂起=Watcher(token)；`__aio_poll_take(timeout)→[(token,status,payload)]`（0 ok/1 eof/2 err）；无后台线程（D7）
- asyncio 融合：`_run_once` 空转点（无 ready/无 timer/`__aio_pending()>0`）→ poll(最近到期) → `_aio_dispatch`；`_AIO_REG` token 表脚本侧持 Future（GC 安全）；`start_server` 仅环回（安全默认）
- Win 细节坑：GQCS 失败码取 `GetLastError()`（完成型错误如 WSAECONNREFUSED）；ConnectEx/AcceptEx 经 SIO_GET_EXTENSION_FUNCTION_POINTER（可缓存一次）

**GC stress T_LIST 悬挂（唯一红灯，定位数据）：**
- 复现：`tests/gc_bug_repro.pyl`（toml 往返+csv.format，stress 下 ~1–3%）；单项不触发（组合依赖）
- 崩链：gc_check→gc_full→propagate→traverse_obj:51(T_LIST)→mark_obj_gray；宿主 size=2 cap=8（csv.format 内层行 list）；**item[1] 单字节 +1 污染（载荷 bit33 置位）= 内存踩踏**（排除漏标：stress 走 gc_full 无 OLD 跳过 + 上轮 sweep 后校验干净 + 污染非合法值形状）
- 工具链：pylua_main crash handler（rva+回溯，objdump ImageBase=0x140000000，addr2line 传 VMA=0x140001000+rva-0x1000）；gc_debug_validate 补 T_LIST/TUPLE 后常开可确定性捕获（已撤回 PYL_VM_TRACE 守卫）
- 暂停点（用户裁定）：za/zf/zg 对照——怀疑 **csv.format 输入内层 list（非 tuple）字面量**与 VM 指令交互；下一步：list-in-list vs tuple-in-list 高样本对照 + 逐语句精简 csv.format 定位写坏者

**Why:** aio 是 v0.9 后独立/内嵌统一的 I/O 地基；GC 红灯是唯一挡 stress 门禁项，定位工具链已全就绪。
**How to apply:** 加异步原语走 aio.cpp 提交接口+asyncio token 表模式；Win 重叠 I/O 注意 watcher 生命周期与 ABORTED；查 GC 悬挂先用 validate 常开（补 T_LIST 校验）+ crash handler 回溯。相关：[[pyonlua-v08-asyncio]]、[[pyonlua-v06-icslots-serialize]]

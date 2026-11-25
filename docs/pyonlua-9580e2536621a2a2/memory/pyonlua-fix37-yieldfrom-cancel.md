---
name: pyonlua-fix37-yieldfrom-cancel
description: ✅偏差详解#3#7修复轮(2026-11-21)：yield from
  await同型重写+asyncio取消基建(wait_for/shield/TaskGroup回调传播)；顺带修GETITER幂等存量bug；send耗尽三态为公开差异
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

**偏差详解 #3/#7 修复轮交付**（2026-11-21，用户按 已知偏差详解.md 优先级指令）：

**#3 yield from 全语义**（实际小件——比评估还小）：
- 脱糖整体重写为 **await 同型**（codegen op==1 换 `__yf_iter` + send 三态循环 + TryBlock 注入透传）：send 双向透传/return 值捕获/throw·close 注入透传全通；prelude 加 `__yf_wrap/__yf_iter`（hasattr send 分派，普通 iterable 壳归一）。**VM 零改动**——send 三态（返回值+alive 判别）协议 await 轮已备好，直接搬运。
- 🔴 **顺带挖出存量 VM bug**：`pyl_getiter` 对 T_ITER **不幂等**（误入容器分支再包 `Iter{src=旧Iter}` 坏壳、首轮即耗尽）——`iter(iter(x))` 裸用即炸、for 吃显式 `iter()` 实参必炸；此前被 for/next 的 GETITER(容器) 快路径掩盖。object.cpp 拆 `case T_ITER: return v;` 一行修。
- 🔴 **新公开差异记档**：`g.send(x)` 耗尽**返回 return 值不抛 `StopIteration(value)`**（v0.8 await 三态协议公开面）——完全对齐需 `__co_send` 内部通道+StopIteration.value+await/asyncio 全调用点替换（独立小轮候选）。suite 277 的 .out 为 pylua 手冻（标注此差异）。

**#7 asyncio 取消基建**（实际中件偏上——评估准确）：
- 纯脚本层零 VM 改动：`CancelledError(BaseException)`/`TimeoutError(OSError)`（builtins+asyncio re-export——**prelude 模块源码里 `CancelledError = CancelledError` 从 builtins 提升进模块命名空间**）；`Future.cancel/cancelled`（cancelled 态=_exc 持 CancelledError）；`Task.cancel` 三路径（挂起→取消 `_fut_waiter` 注入 await 点/就绪→`_must_cancel` throw 开场/挂起瞬间竞态→取消新挂目标）；**`__step/__wakeup` 必须补 CancelledError 先行分支**（⊂BaseException 不落 except Exception——缺失则穿透调度器炸 call_soon）；`wait_for`（赛跑以任务终态裁决+Handle.cancel 撤 timer）；`shield`（外层取消不传染）。
- 🔴 **TaskGroup 传播教训**：首版顺序 `await t` 逐个等——**后位任务失败要等前位跑完才感知**（280 实测白吃 10s 满额 sleep）。正解=**回调驱动**：done_callback 里首个失败立即 cancel 其余+计数归零 set fut；被传播取消的 CancelledError 不入 ExceptionGroup。
- 协程捕获 CancelledError 后 return=任务成功（CPython 同）；gather 取消传播记档不做。aio 在飞 watcher 取消语义=静默丢弃先例零改动。

**验收**：suite 79/79（新增 277_yieldfrom/280_cancel，编号被并发会话推至 278_gzip/279_zipfile 故 280）×常态+stress + 单测 147 + ext 门禁 + doc_audit。文档四处同步（已知偏差详解 #3/#7 摘牌、已知问题新节、语言规范 §3/§8a、使用说明 asyncio 行）。

相关：[[pyonlua-doc-audit-202611]]（偏差详解来源）、[[pyonlua-v011-asyncfix]]（throw 透传底座）、[[pyonlua-v012-stdlib-vmfixes]]（TaskGroup 首版无传播的原因即此基建缺席）。

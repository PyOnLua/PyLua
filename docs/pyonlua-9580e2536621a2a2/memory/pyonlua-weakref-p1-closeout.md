---
name: pyonlua-weakref-p1-closeout
description: ✅weakref P1
  红灯摘牌(2026-11-21)：三提交考古均无缺陷(坏构建误判前科再证)；新增对抗验收脚本；两测试假阳性模式勘误(寄存器保活/浮动垃圾合法)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

**weakref P1 红灯轮收官**（2026-11-21，用户指令处理 io 轮遗留 P1）：判定 **"SURVIVAL 容器漏标" 在任何提交点均不存在**，摘牌。

**证据链**：
1. 全档不可复现：weakref_survival_repro.pyl 在纯 poison / 纯 guard / 双开 / ×stress / 5×重复全过；四档 suite 73/73×4
2. 提交考古：`git checkout` 逐提交构建验证——dcce83d(增量分区GC)✓ / 6ca0975(基础类库,io+stdlib轮,P1 提交地)✓ / 9f8ece4(loadlib)✓——**P1 仅存在于 io 轮某未提交中间态**；"TOUCHED 双缓冲不充分"结论最可能取自坏/陈旧构建（与 [[pyonlua-gc-dualtrack-optimization]] "误立 UB 观察项实为坏构建证伪"同款前科第二次）
3. 对抗性轰击零命中：新增 `tests/weakref_adversarial.pyl`（50 轮×20 项 dict 跨 NEW→SURVIVAL→OLD 持新 WeakRef × gc.set_threshold 1..60 扫 minor 边界 × 全量触碰；半保活半死亡双断言）——poison/guard/stress 三档悬空零命中、清除/保活精确 500/500

**两个测试假阳性模式（勘误入 docs/已知问题.md，勿再踩）**：
- 🔴 **模块级寄存器保活**：模块级循环的变量与**匿名调用结果寄存器**（`d[i]()` 的落点，脚本侧无法显式清空）合法保活最后一份值——Lua 同型语义（CPython 值栈弹出故无此现象）。GC 回收验证的一切构造/触碰必须**函数作用域**（帧弹出清槽→真不可达）。此教训与 loadlib 轮 ext 门禁 freed=0 假阴性同根
- 🔴 **收集前浮动垃圾合法**：`w() is not None` ≠ 缺陷——referent 未被收集前 weakref 照常解析；等值断言只能压在 gc.collect() 之后

**验收**：四档 suite 73/73 + 单测 147/147 + ext 门禁 + 对抗脚本三档 + 原复现全档；后续 GC 改动的回归口径可加 `PYLUA_GC_POISON=1 ./build/pylua tests/weakref_adversarial.pyl` 一键。

相关：[[pyonlua-v012-io-file]]（P1 提出处，已同步摘牌）、[[pyonlua-v012-loadlib]]（同型假阳性教训）、[[pyonlua-gc-stack-holes]]。

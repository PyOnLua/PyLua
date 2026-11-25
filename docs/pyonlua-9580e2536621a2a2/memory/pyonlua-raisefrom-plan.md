---
name: pyonlua-raisefrom-plan
description: ✅raise
  from真语义已交付(v0.13)：cause/suppress/隐式context(PC区间法)/链式打印/__traceback__快照；.plc
  v6/7；🔴局部Value遮蔽指令变量inst与pyl_call后读R()两坑
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b2edfe1f-60a7-46d7-b35e-794d48762e60
---

# raise ... from 真语义（✅2026-11-21 交付，原方案档转终态）

**交付面**：`src/pyl.h`（TryBlock+hend）+ codegen（NK_Raise 求 n->b→`mk_iABCk(OP_RAISE,r,rc,k=1)`；gen_try 与 yield-from/await/async-for 四处 tryb 填 hend=RERAISE 后合并点）+ serial（**v4/5→v6/7**；读侧 ver>=6 条件读 hend，旧档置 0=区间空安全退化；hend>ncode 拒收）+ vm（`find_active_exc` 沿 ci 链 PC 区间法 + `pyl_throw` 单咽喉挂隐式 `__context__`（Instance+无既有链+ctx≠自身三守卫）+ RAISE k=1 cause/suppress + unwind 捕获快照 `__traceback__`（含同帧捕获补记捕获帧 File 行）+ `print_exc_chain` 旧段先打/分隔句两式/环防护+深度16）+ prelude（`BaseException.__getattr__` 三缺省 None/None/False）。suite 297_raisefrom（16 断言）+96/96+154/0+五门禁+v7 .plc 往返链式完整；CPython 3.10 链式打印人工对拍（分隔句逐字符一致）。pyluac 版本标签 v5→v7 顺带修。

**设计根基（成立关键）**：分发循环**每指令**执行 `ci->saved_pc = pc + 1`（vm.cpp 顶）→ 顶帧 saved_pc-1 恒新鲜（与 unwind_find 的 fault 同口径）→ pyl_error/pyl_throw 的 saved_pc 走链对 native 溢出/操作符错误全场景正确；跨帧（handler 活跃+深帧再抛）语义与 CPython"handler 活跃期内任何 raise 挂 context"一致。隐式 context 用 PC 区间法（`pc ∈ [handler,hend)` ⟺ handler 活跃）零新 opcode、天然免疫 return/break 穿出出口边。

**🔴 本轮两枚实踩坑（永久教训）：**
1. **局部 `Value inst` 遮蔽指令变量 `inst`**——RAISE T_TYPE 路径实例化局部命名 inst，`i_k(inst)/i_b(inst)` 在 Value 的位上取操作数（静默 garbage：症状=cause 变 float/None）。VM_CASE 内新增局部禁用 inst/name 等指令变量名。
2. **pyl_call 重入后读 R(x) 须先取操作数**——pyl_call→stack_grow 可 realloc 平移协程栈，execute 缓存的 base 失效（v0.12 REBASE 纪律同源的第二形态：不仅写回要 REBASE，**读**操作数也要在调用前取）。

**stress 归属判定**：交付版 stress 4 跑 2 炸 → stash 基线 6 跑 2 炸（33%）——**存量 flake**（审计轮 poison×294 栈残留族，10-30% 显影记档吻合），非本轮回归。判别法存档：stdout printf 缓冲在段错误下丢失 → 不能从 crash 日志定位用例，直接基线对照显影率。

**余留差异（已记档语言规范/已知问题）**：`__traceback__` 为 str 快照非对象；finally 展开期内 raise 不挂 context（区间外）；同对象异地重抛保持首链。旧 .plc（v5-）兼容=读侧 hend=0 退化（无隐式链、显式 cause 照常——指令 k 位 v5 文件恒 0 安全）。

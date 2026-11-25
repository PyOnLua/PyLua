---
name: pyonlua-plc-hardening-estimate
description: .plc反序列化加固(2026-11-21)：工作量评估(校验器4-6h,合计1.5-2天)+免做校验器
  的替代方案(Lua/CPython受信输入先例,缩为~2h)；用户问"是否可不做"——裁定权在用户
metadata:
  node_type: memory
  type: project
  originSessionId: sess_6bbf948b-05f7-4fd1-9952-c3e4539c2c83
---

.plc 反序列化加固工作量评估（2026-11-21 问答轮，**仅评估未实施**——父会话完整代码审核的修改项之一，用户问工作量）。

**审计发现**（src/compiler/serial.cpp `deser_proto`）：嵌套 Proto 递归无深度上限（:313，crafted 栈溢出）；指令流零校验（:381 注释自认"会让 VM 跳飞"）；try 表 `handler > ncode` 放行 handler==ncode（:386）。

**工作量裁定**：
- 深度上限：0.5h——加 depth 形参超 200 fail；
- handler==ncode 收紧（含 end 同查）：1h + 双档回归——写侧是否曾合法产出 handler==ncode 需 77×双档实证；
- 逐指令校验器（主体）：4-6h——~47 op（OP_COUNT, pyl.h:82-102）操作数分类 switch 表 ~150-200 行 `verify_code(Proto*)`，逐个对照 vm.cpp VM_CASE 体标注。

**已核实有利条件**：指令定宽 32bit 无伪指令（跳转只需界内）；操作数域 i_a/i_b/i_c/i_bx/i_sbx（pyl.h:106-111）；nk 上限 0x1FFFF 恰等于 Bx 17bit。易漏点：CALL/CALL_LIST/TAILCALL/CONCAT/NEWLIST 的寄存器**窗口段** <maxstack；Bx 双义（LOADK=常量索引/跳转=sBx/LOADI=立即数免检）；GETUPVAL B<nup、CLOSURE 子proto<nprotos、GETGLOBAL/GETFIELD/SELF 的 k 槽须 T_STR。

**测试**：2-4h——双档全量防误拒（唯一真实风险=窗口边界误算）+手造畸形 .plc 10-15 例（🔴改字节后须重算 CRC）；可选 mutator fuzzer+ASan 再 +1 天。合计 **1.5-2 工作日**。

**Why:** 审核批内标"最大单项"，此评估防重查指令编码细节。
**How to apply:** 若拍板实施，新 op 校验表须与"新Op三处同步"纪律（[[pyonlua-v012-tco-zescape]]）同挂——否则成下一个静默缺口。

---

**"不做逐指令校验器"替代方案（2026-11-21 追加，用户追问是否可省，已呈报待裁定）**：
- **可以不做**——业界同型先例：Lua `luaU_undump` 同样零校验（官方立场=二进制 chunk 只能来自受信来源）；CPython `.pyc`/marshal 同型免责。`.plc` 定位=与本地可执行文件同级的**受信输入**（防逆向 M6 场景本就是"自己的二进制发给自己的人"）。
- 替代交付缩为 **~2h**：①深度上限照做（crafted 嵌套 Proto=零成本远程 DoS，与信任模型无关必堵）；②handler==ncode 顺手收紧（若连这也豁免须已知问题记行）；③**文档契约**落 已知问题.md+嵌入指南.md："`.plc`=受信输入；不可信来源必须走 `.pyl` 源码→编译器路径"（编译器天然只产合法指令流=免费校验器）。
- **何时必须回来补**（触发条件）：①网络/第三方下发 `.plc`；②`.plz` 缓存落共享目录（POSIX `TMPDIR||/tmp` 未实测=本机他用户投毒经典 LPE 路径；桌面 Windows 单用户风险低）；③第三方 `.plc` 分发生态。
- 若采纳此方案，上面 4-6h 校验器要点留档备触发时直续。

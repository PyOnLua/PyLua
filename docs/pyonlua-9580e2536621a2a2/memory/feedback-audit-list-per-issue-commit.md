---
name: feedback-audit-list-per-issue-commit
description: 用户转来缺陷清单时的工作方式——逐条核实、每条一个提交、只做基础测试求快
metadata:
  node_type: memory
  type: feedback
  originSessionId: sess_dfd8969c-179f-4bed-86a4-88839d6934cb
---

用户 2026-11-25 转来外部审核报告清单（A:\ISO\问题修复.md）时的指令：按列表检查问题是否存在；每解决一条就提交一次 git；只做基础测试，测试时间不要太长，尽快修完。并说明：与 AI 连接中断要自动重连、到时限自动重试（系统有自动切换）。

**Why:** 清单有 70 多条，用户看重的是尽快逐条落地、每条可追溯，而不是每条都跑全套门禁。
**How to apply:** 每条 = 最小复现 → 修 → 定向复现 + 套件回归用例（旧二进制做阳性对照）→ 单独提交；全套重门禁（stress/POISON/NTH/性能）不主动跑，收尾或用户要求时再跑。"不成立"的条目不提交，在汇报里给出行号依据。长清单可以先派只读代理并行核实，自己同时按序修（我的做法，用户未评价）。配合 [[feedback-small-steps-visible-progress]]：每做完一条就一句话报结果。进行中的这一轮见 [[pyonlua-auditfix-round-20261125]]。

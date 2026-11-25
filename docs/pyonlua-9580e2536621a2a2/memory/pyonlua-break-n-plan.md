---
name: pyonlua-break-n-plan
description: break n/continue n
  带层级跳出：完整勘察+设计方案已备（2026-11-21，计划呈报后未获批准实施）；parser/codegen 锚点与 finally 机制结论齐
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

用户提出"实现类似 goto 功能的更 Python 味的 labeled break n"（2026-11-21）。勘察+设计方案已完成（plan 已呈报，ExitPlanMode 被拒/未实施——下轮可直接续）：

**语法裁定（设计）**：`break n` / `continue n`，n=1..255 **正整数字面量**（不收表达式，防 `break -1` 歧义）；裸 break = break 1；越层**编译期报错**（Python 味非运行时）；推导式不压 loops → 内不可用（同现状）。

**勘察锚点**（实现直用）：
- 解析：parser.h:203-204 的 NK_Break/NK_Continue 单行分支——仿 **return 的可选参数先例（parser.h:205-211）**：advance 后判 NEWLINE/EOF/SEMI 无参，否则收 `at(TK_INT)` 存 `t.ival`；AST 复用现成 `Node.ival`（ast.h:65，**须确认 nd() 清零，必要时显式置 1**）。现状 `break 2` 报 "expected newline"（硬错非静默）→ 改造点即此。
- 生成：codegen.cpp:1780-1792——`loops.back()` 改 `loops[loops.size()-n]` + n 越界校验；break 记入**目标层** break_pcs，continue 直接 `JMP → L.cont_pc - here() - 1`。数据结构 LoopCtx{cont_pc, break_pcs}（codegen.cpp:21-24）。
- **finally/with 多层穿越天然成立**（零改动）：emit_finally_chain（:1612）全栈内联 finally+__exit__ 副本（现场单次）；deferred_breaks/patch_breaks（:1964/:1977）按目标层 patch 自然工作——中间层 try 的 finally 不双跑（break 2 的 pc 在外层，内层 gen_try 尾的 flush 不触及）。**continue 无 deferred 机制**：continue n 穿越包裹目标循环的 try 时每迭代内联副本（与现状单层 continue 同款不对称，文档记录）。
- lexer：break/continue 关键字表 lexer.cpp:223；`2` 走 TK_INT/ival（lexer.cpp:244）零新 token。
- 文档：语言规范.md:31 语法摘要 + §3 条目 + :116 with 行多层语义。
- 测试：269_breakn 手冻 .out（**非 CPython 语法不可对拍**，253 手冻先例）——嵌套矩阵/while+for 混合/for-else 交互/try-finally 与 with 穿越执行序；越界用例不入 suite（编译错=FAIL）手动验。回归红线=040/060/120/150 既有 break/finally 用例。

**Why:** 深层循环跳出目前只能标志变量/异常；数字层级版比 Lua goto 更 Python 味且编译器改动极小（三点）。
**How to apply:** 下轮按上述锚点直接实施（半天）；验收=suite 全量+stress 10+guard×stress。相关：[[pyonlua-lua-syntax-candidates]]（goto 候选的替代形态）。

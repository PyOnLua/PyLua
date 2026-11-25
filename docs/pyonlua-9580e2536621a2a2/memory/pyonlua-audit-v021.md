---
name: pyonlua-audit-v021
description: v0.2.1 全量代码审核（2026-11-19）修复要点与遗留观察项
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 对 PyOnLua 做了全量代码审核（~10.6k 行），产出 v0.2.1：修复 20+ 缺陷，全部记录在 docs/已知问题.md「v0.2.1 全量代码审核」表。关键根因类记忆：

- **NaN-boxing 约定**：tagged 域 = 0x7FF9..0x7FFF；0x7FF8 高位是规范 NaN，必须留在 double 域（v_dblv 产出）。tests/test_all.cpp 断言已按新不变量更新。
- **pyl_cmp 返回值约定**：-1/0/1，2 = NaN 无序；VM 的 ISLT/ISLE/ISGT/ISGE 须把 2 判 False。
- **gen_with 寄存器契约**：异常寄存器 depth 必须高于全部 @w 隐藏局部（unwind 会清空 R[depth..maxstack)）；handler 内 reg() 前须先推 nregs 过 sup=depth+1。
- **open_upvals 是全局单链**：任何关闭/改址操作必须限定在当前协程栈区间内（跨堆块指针不可比）；gc_free_payload 释放协程栈前先关闭区间内 upvalue。
- **新增回归用例** tests/suite/080_review_fixes.pyl 覆盖全部审核修复项。

**遗留观察项**（低危，未修，续作可考虑）：pyl_call_kw 在 precall 抛错路径不回滚 stack_top（仅致 GC 多保留一轮）；REPL/宿主 strvalue __str__↔__repr__ 互递归无深度上限；`pylua::Engine::call` 在脚本函数抛错时 abort（宿主须保证不抛或自行 pcall）；round() 为非银行家舍入；json \u 代理对未合并。

**Why:** 跨会话续作时避免重新发现这些约定与遗留项。
**How to apply:** 改动 pyl.h 值表示 / codegen with / upvalue 机制前先对照上述契约；回归门禁 = build/tests(122) + --test-suite tests/suite(8) + PYLUA_GC_STRESS=1 套件 + embed_demo。关联 [[pyonlua-project-decisions]]。

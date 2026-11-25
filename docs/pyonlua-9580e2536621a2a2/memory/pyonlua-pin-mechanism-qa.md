---
name: pyonlua-pin-mechanism-qa
description: 2026-11-24 内存管理/gc_pin 机制问答轮+文档化(docs/内存管理.md)：当时的三条边界现均有结论（句柄0=约定无缺陷；gc_pin 扩容残留窗与 bigint freeze 泄漏=读码推断，已随 emergency 回收移除/窗删除而消失）；实施见 pyonlua-gc-safepoint-notneedpin-round
metadata:
  node_type: memory
  type: project
  originSessionId: sess_ab0e597f-7394-429a-8f8e-c5e218585931
---

2026-11-24 用户要求只读详解内存管理与 gc_pin/gc_unpin（"仅回答不改代码"），随后指令"记录到文档"→"放到 内存管理.md"，新建 `docs/内存管理.md`。README 文档索引当时未加链接；同日实施轮已补上。机制细节以该文档为准，不在此重复。

当时核实到的代码事实（基线 2026-11-24，实施前）：gc_check 全仓 17 处全在 vm.cpp 且全在操作之后（9 调用返回点+6 分配型指令+precall 2）；FORITER 无安全点；脚本层 gc 模块只有 collect/stats/stress_on/stress_off/set_threshold；全仓 pin 构造 537 处（注释显式"分配窗"原因 166、"重入"50、两者沾 134、无注释 187）；native 函数指针只有 4 个调用点，Native 无逐函数标志位。

三条边界的事后状态：

1. **句柄 0 哨兵歧义——约定，无缺陷**：全仓恰 8 处 `cond ? gc_pin(..) : 0` 写法，摘槽全部带 `if (p)`。
2. **gc_pin 自身扩容路径的残留窗**——读码推断，未实机复现；随 emergency 回收移除（分配失败不再就地回收）在结构上消失。
3. **bigint freeze 窗 OOM 泄漏**——读码推断，未实机复现；十个 freeze 窗已全部删除，单测 `bigint_oom` 锁死 `gc.freeze == 0`。

**Why:** 2、3 都落在用户长期追踪的"分配失败注入构造窗"缺陷族，且都由 emergency GC 的存在直接导致。
**How to apply:** 不要再把这三条当待确认缺陷提起；状态已定。实施细节见 [[pyonlua-gc-safepoint-notneedpin-round]]。用户习惯：机制类问题先要讲解，记录文档时文件名由用户指定。

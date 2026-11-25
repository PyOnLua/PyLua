---
name: pyonlua-v091-gc-stackresidue-fix
description: v0.9 GC stress 红灯定因修复——栈收缩残留死值×根扫描窗口错位；stack_shrink_top
  四点清槽；NaN-box 0x7FFC 教训与全套 TRACE 法证工具
metadata:
  node_type: memory
  type: project
  originSessionId: sess_2ca03d3e-f41e-46e6-9d49-748f1a3b8696
---

PyOnLua v0.9 唯一红灯（GC stress T_LIST 悬挂）于 2026-11-20 定因并修复：**真因不是内存踩踏，是栈收缩残留死值 × GC 根扫描窗口错位**——(1) RETURN/unwind/pyl_call_kw 还原四处收缩 stack_top 不清槽；(2) 残留槽在 top 之外时所指对象被正确回收；(3) 后续深调用把 top 推回覆盖该槽，死值落入 [0,top) 根扫描区，mark_obj_gray 写已 free 对象 marked = UAF；Windows heap 大块 decommit 即段错误，低负载下踩踏静默"成功"（表现成 items 悬挂/污染）。修复=`stack_shrink_top()`（pyl.h，"栈收缩=槽死亡"契约）替换四处收缩点。验证 3000+ 次 stress + 套件 34/34 + 单测 122 全绿。

**关键教训：**
- v0.9 的"+1 污染=踩踏、排除漏标"判定**是错的**：NaN-box 指针 tag=0x7FFC（pyl.h box::TAG_PTR），悬挂槽打印成 0x7ffc… 是**合法形状指针**，载荷位差异不是踩踏证据。**判 UAF 前先核 tag 语义**。
- 定位利器是"**时间线法证**"：LEAK-STACK（死时 top 之上）→ FREE → 跨 N 轮 → MARK-DEAD-PTR（REF-BY top 之内栈槽）= 窗口错位实锤。比从崩点回溯快一个量级。
- **PYL_VM_TRACE 版（-DPYL_VM_TRACE 编 debug）tools 已常驻**：validate T_LIST/TUPLE+at fn/pc、sweep LEAK-STACK/LEAK-PATH（活 holder 过滤，死→死级联是误报）、MARK-DEAD-PTR+全字段 REF-BY 反扫、[实验D] 指令级哨兵（T_DICT 尸体地址环形表×每指令栈扫，**地址复用需在 gc_alloc 摘除否则误报**）。
- -O0 全净 ≠ -O2 净（时序/布局差异）；"Exec format error"（连续出现）是 AV/映像加载瞬时异常**不是程序缺陷**；真段错误有 CRASH handler 输出可分辨。
- 遗留孤例：修复后某后台批次 16/500 真段错误（同窗口还有 suite 180/182 一次性 FAIL、160/185 一次性 stress-fail），其后同二进制 3000+ 次不复现——归因未定（疑似加载层竞态），如复发先看崩点是否仍为 mark_obj_gray。

**Why:** 这是 v0.9 stress 门禁的唯一障碍；栈收缩契约是后续任何改动（生成器 resume、异常 unwind、native 嵌套调用）必须维持的不变量。
**How to apply:** 新增 stack_top 收缩路径必须走 stack_shrink_top；查 GC 悬挂先编 TRACE 版用法证工具（docs/已知问题.md 顶部有完整流程）。相关：[[pyonlua-v09-aio]]、[[pyonlua-v08-asyncio]]、[[pyonlua-v06-icslots-serialize]]

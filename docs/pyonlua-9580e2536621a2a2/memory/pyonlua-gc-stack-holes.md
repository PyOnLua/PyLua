---
name: pyonlua-gc-stack-holes
description: 栈协议洞族（16:500孤例真身）已修复收官：P0 活窗初始化不变式（nil填充+stack_raise_top统一契约）+散点修复重排UB教训+法证工具链
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

GC 双轨③档轮（2026-11-20）显形、**v0.12 P0 轮（2026-11-21）修复收官**的栈协议洞族：

**根因**：GC 根扫描只信 `[0, stack_top)` 活窗，而栈协议在 **top 抬升侧**从无清槽契约（v0.9.1 只修了收缩侧）——未写槽圈进活窗 → 旧帧残留被当活根标记（崩溃/abort）或被读走（输出失配=值串槽型）→ 即"16:500 孤例"的概率性真身（多洞 × 残留内容轮盘 × codegen 敏感）。基线 stress 全绿是幸存者偏差（基线单跑 100_lang_v03 本就 10/10 失配）。

**三个法证定位的洞**：①kw 生成器首帧占位区（`pyl_new_coroutine` 初栈未初始化 malloc，kw 路径抬 top 圈进活窗）；②`bind_args` thunk 窗口（`[nargs..maxstack)` 尾清前经嵌套 pyl_call 的 gc_check 充当活根）；③调用 `+2/+3` 暂存槽残留（`[fi+1+nargs]` 越帧窗旧值）。**🔴调用约定关键事实：实参寄存器位于 maxstack 之外**（调用方先写 top 之上、bump 后入活窗——`class B:` 反汇编 maxstack=4 用 R4/R5 实证）——抬升段不能整清，清了即抹实参（曾炸出 "bases must be tuple" 全 suite 崩）。

**修复形态（v0.12 P0，系统化而非逐洞——对标 Lua luaD 纪律）**：
- P0-1 **新栈内存 nil 填充**：`pyl_new_coroutine` 初栈 64 槽 + `stack_grow` 扩容段 `[used, nsz)` ——洞①从构造上消灭
- P0-2 **抬升契约单一入口** `stack_raise_top(co, new_top, cleared_from)`（pyl.h）：cleared_from=合法写入终点，`[max(old_top, cleared_from), new_top)` 统一清 VAL_NONE——7 处抬升点全改造（push_pyframe/precall/生成器 kw/CALL IC×2/pyl_call_kw/m_gen_send 首启收缩）
- P0-3 审计确认 `stack_grow` 已有 CallInfo/open_upvals 指针平移（correctstack 同型）——无需补

**验收（2026-11-21）**：stress suite 20/20 + **poison×stress 10/10 零命中**（值串槽型=同根因被读走的呈现，统一清槽一并根治）+ guard/guard×stress 59/59 + 非 stress 全量。性能：非 stress 4.5s；stress 8.3-8.6s（suite 50→59 用例，归一开销个位数%）。（🔴勘误：原文"t100a/t240a 双复现各 20/20 绿"系缺 .out 恒 FAIL 被误读为全过——复现目录当时只拷了 .pyl；见 [[pyonlua-v012-gc-p1p4]] 勘误节，核心结论不受影响）

**🔴 散点修复重排 UB 教训（两轮实证）**：三洞逐个打补丁（任意组合）曾把 stress 显形率推至 12/12 全红；系统化不变式一次清零到 0/20——**栈协议类修复必须整族收敛，禁止逐洞分期落地**。

**法证工具链（常驻，下次红灯直接用）**：`PYLUA_GC_POISON=1`（sweep 前 tt=0xFF，滞后标记必响）；abort 内置法证 `gc_registry_abort_forensic`（全协程栈 REF-BY + CallInfo 帧链）；复现须走 `--test-suite` runner（pyl_run_function 包装形态，直跑不复现）；基线对照 ≥20 次。

**排障环境教训（Windows）**：`timeout` 杀不掉子进程——挂死 pylua 孤儿锁 build/pylua.exe → ld "Permission denied" 假构建；须 `Get-Process pylua | Stop-Process -Force` 后重建（"验证前确认 == OK"教训的又一形态）。

**Why:** 手写 GC 栈协议的系统性缺口；16:500 的概率性=多洞×残留轮盘，P0 不变式是终态解。
**How to apply:** 新增任何 top 抬升点必须走 `stack_raise_top`（新分配栈内存必须 nil 填充）；验证矩阵含 stress 20 次+poison 档。相关：[[pyonlua-gc-dualtrack-optimization]]、[[pyonlua-v091-gc-stackresidue-fix]]、[[pyonlua-v011-asyncfix]]。

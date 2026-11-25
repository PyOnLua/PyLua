---
name: pyonlua-coroutine-always-rescan-plan
description: ✅已交付 91acba3（2026-11-22，luagc 分支）：协程永续重扫结构化替三重补偿，
  本会话独立复现全门禁；后续批2驻留串可回收+批3 VM卸载见[[pyonlua-intern-reclaim-vmunload]]
metadata:
  node_type: memory
  type: project
  originSessionId: sess_c2cdad0e-51ce-4a5f-816c-d476872072aa
---

**✅ 终态（2026-11-22 晚）**：计划按原文交付为提交 **91acba3**（luagc 分支；另一并发会话提交，本会话同轮独立复现全门禁：235 默认 20/20+放大器 8/8+套件 112/112×3+stress+tests 95/95+apicheck 档 112/112）。原"side-chat ExitPlanMode 被拒未执行"状态作废——代码当时已落工作树。三件套后两批（驻留串可回收 d10f7f0 + VM 卸载契约 8c28a77）见 [[pyonlua-intern-reclaim-vmunload]]。

以下为原计划存档（与交付一致，含净删~70 行与全部退役项）：

## 背景（用户已认可的判定）

- 235 修复（[[pyonlua-audit-20261122-full]] 7620d5d）后现状=**三重补偿**：co_roots 黑亦强制重灰 + B3 挂起不晋升 + touch 去龄同清色——语义已等价 Lua 5.4 "线程每轮必重扫"（grayagain），但结构仍是事件驱动枚举+补丁叠补丁。
- 规范性：Lua 明显更规范（grayagain=闭式结构 vs 三机制咬合）；速度：本对机制同级（都每轮重扫协程栈），长程 Lua 胜（驻留串可回收消 O(strtab) 税）、平滑性 Lua 胜（增量 sweep）。

## 实施计划要点（净删 ~80-100 行，半天含验证）

1. **gc.cpp `gc_mark_roots` 两分支**：co_roots 环改为对非执行链协程直接 `traverse_obj(co, false)`（龄/色不再门控；链判重照抄 gc.cpp APICHECK 块写法）——核心唯一新规则，235 根因（龄反转破链头前缀不变式）结构上不可能。major 分支同改（atomic 全量重扫语义天然覆盖，touch 的周期中重灰变冗余）。
2. **删 B3 特例**（sweep_young 783-793）——挂起协程正常晋升 OLD。
3. **删 `gc_resume_touch`/`gc_suspend_touch`**（gc.cpp:1454-1486）+ 两调用点（vm.cpp:2395 OP_YIELD、:2502 pyl_resume，全仓仅此 2 处已核实）+ pyl.h:498-499 声明。
4. **删 gc_minor 的 off-chain-OLD APICHECK 断言**（887-901，枚举义务消失）。
5. 不改：mark_obj_gray 的 in_minor 龄跳过（非协程）、TOUCHED 记忆集（协程可为 TOUCHED holder，双保险无冲突）、barrier/sweep/终结器/死区清写。
6. 验证门禁：A/B stash ≥8、235 放大器+默认各 ≥20 连跑、套件常态+stress 112/112、tests 95/95、apicheck 档一轮；回滚=单提交 revert。

## 同轮 Q&A 硬结论（勿再重推）

- **"realloc 释放后清 0"不可能且无效**：free 后块不归你；对坐实的"复用后读取"形态，新租户写入覆盖任何 free 时标记（0xAA 判别实验已证）；且 0x0=合法 double 0.0 非哨兵，清零只会把类型漂移变静默数值腐坏。用户裁定：不加 quarantine/标毒检测（仅答疑）。
- **陈旧指针成因链**：协程栈=堆上动态数组→增长必须换块（连续性）→搬迁三步（新块/拷贝/旧块 free，free 是搬迁组成部分）→契约=一切指入者同步平移（stack_translate/correctstack）→名单外逃逸者即陈旧。
- **Lua 5.4 三重防护**：correctstack 封闭名单（findupval/tbclist 结构性强制入链）+ `ci->u.l.trap=1` 搬迁后强制解释器下一拍重取 base + C API 契约（栈指针仅下次调用前有效，跨点持有走 luaL_ref 注册表）。

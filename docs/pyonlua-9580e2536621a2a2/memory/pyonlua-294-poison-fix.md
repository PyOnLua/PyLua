---
name: pyonlua-294-poison-fix
description: ✅2026-11-22交付：poison×294栈残留家族根治（Lua5.4对照）——根因是weakref僵尸回调队列非栈协议洞；五修复+两教训（涨向bump在用勿清写；单跑会骗须统计A/B）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_1b1898a2-c0c2-4c75-9c17-01b22565b2d7
---

# poison×294 栈残留家族根治（2026-11-22，分支 pyasyncio，Lua 5.4.6 对照轮）

✅ 已交付。验收（终态水位版）：294 poison+stress 10/10（输出逐字节一致）+ poison×stress 套件 8×99/0 + 常规 stress 13×99/0 + 常态 99/0 + 单测 156/0；性能 A/B：常态 3.78→3.73s（-1.3% 无感）/ stress 15.26→15.71s（+3.0%）。v0.14 记档的"stress 2 早期崩"一并零复发。

**根因（TRACE 法证三层实锤，与"栈残留家族需死槽清写"的旧判断不同）**：① `gc_clear_weakrefs` 对**自身垂死的垃圾 weakref 也入队**且只 mark referent 不 mark cb（"队挂根"只在 mark_roots 时点生效，同轮入队条目无保护）→ cb 被同轮 sweep 释放；② 下轮 drain `pyl_pcall` 调用**僵尸函数**：垃圾 proto 建帧抬 frame_top → 执行必抛异常 → longjmp 越过 pyl_call_kw 出口收缩 → func 槽（持尸体）滞留活窗、top 滞留高位；③ 下轮根扫描 mark 悬垂 → poison 放大 traverse 硬断。REF-BY stack[18] + wvd_case base=4 frame_top=16 + gc.collect 入口 drain 的 pin×2/raise×2/[throw] 序列全程留档。

**修复**：(a) clear_weakrefs 跳过 gc_is_dying 的 weakref（CPython 同口径：不可达 weakref 不触发回调）；(b) 入队时 cb 补 mark_obj_gray（同轮 sweep 保护）；(c) drain 前 `tt>=T_COUNT` 廉价校验跳过（回归→跳过而非执行僵尸）；(d) Lua② 移植 `gc_clear_dead_stack_slices`（major_atomic/gc_minor，propagate 后）**增量清写形态**：Coroutine 新字段 `dead_wm` 清水位（不变式 `[wm,stacksize)` 恒 NONE；raise/pin/涨向 bump 三记账点 wm=新 top）只清 `[stack_top,wm)`——全量版常态 +8.4% 开销被消除至无感（3.78→3.73s）；配套 main_co 初栈 4096 槽补 nil 填充（runtime.cpp，此前未填靠抬升契约兜底）；(e) sweep_young 不晋升条件扩 CO_NEW（Lua⑥ 补漏）。

**🔴 硬教训**：
1. **`stack_shrink_top` 涨向 bump 分支实际在用——精确根因已静态定因（2026-11-22 追问轮）**：全仓唯一涨向落位点=`pyl_resume` 生成器首启非 kw 路径（vm.cpp:2341 `stack_shrink_top(co,1+n)`，新协程 top=0，唯一抬升点是 kw 暂驻）；区间 `[0,1+n)` 恰是 2331-2332 刚写的"先写后抬"暂存区（stack[0]=生成器 Function + stack[1..n]=实参）——**该 bump 是本路径的实参抬升收口（等价 precall 的 raise），非违规**。清写它后 2343-2344 又清空 gen_func/gen_args 字段 → stack[0] 成为 Function 的唯一 GC 根与唯一取值来源；主通道=**确定性空指针**：`v_ptr(VAL_NONE)=nullptr`（载荷位全 0，pyl.h:41/58）→ pc#0 CLOSURE 的 `parent->upvals[d->idx]`（vm.cpp:1796）近空指针解引用，**不需 GC 参与，10/10 必现的真正机理**（交付时"布局依赖 UAF"的叙述有误）；次级通道=首个安全点回收无根 Function→freed Proto 执行；另 bind_args 快路径收全 None 实参。kw 路径免疫（top=2+n 走收缩分支）；其余 4 收缩点（unwind 1321/1401、RETURN 2027、pyl_call_kw 2246）由不变式证明恒收缩方向（抛出到落 handler 之间无栈槽写入，逐行核过）。**"不常用"注释≠不可用；收紧存量路径前必全量勘察调用方+统计验证**。
2. **单跑会骗，结论须统计 A/B**：预修复版 294 单跑 3/15 全过、12/15 abort——"必断"是概率 80% 而非 100%（布局依赖）。所有二分结论以 ≥8 次统计定案（pristine 15 次/每变体 5-10 次，git stash 切换重建）。
3. **weakref 修复必须整族**：(b) 单独启用（无 (a)）时复活的垃圾回调真实执行 → 布局剧变 → 存量生成器链 UAF 15/15 显影——与"散点修复重排 UB"教训同型。
4. **O0 全过≠O2 净**（布局依赖 UAF 显影差异）；(b) 坏组合段错误栈=`pyl_iternext→pyl_resume→生成器 pc#0 CLOSURE`（16:500 家族可确定性显影入口，留档待查）。
5. **脚本化替换必须 assert**：二分轮 python str.replace 串不匹配静默 no-op，"启用A"实未生效，整套矩阵跑错配置，收尾 diff 审查才抓到——脚本改码必 `assert old in s`，关键开关做行为级复核（计时差异=激活指纹）。
6. **并发跑套件必撞夹具**（283_nargs_glob/300_plccache 等 glob/暂存类用例）——验证矩阵严格串行。

**Why:** 记档多轮的"死槽清写/帧水位收紧"根治路径实为次因；真正的 294 根因在 weakref 队列生命周期。死区清写保留为防御层。docs/已知问题.md 教训一已同步精确定位版（2026-11-22，替换"某收缩点"模糊表述）。

**家族双成员对账（2026-11-22 追认）**："poison×294 存量族=多独立洞集合"判断获验证——并发会话锁定**第二成员：编译期 bytes 常量无 GC 根**（NK_Bytes→pyl_new_bytes 仅存 FnState.k C++ 向量，codegen.cpp:310/45；字符串经 strtab 驻留免疫、bytes 唯一裸载体；235 确定性复现=ChainMap __delitem__ 形态，插桩即掩）。本人静态核验通过。与 weakref 僵尸成员互补不互斥；本人矩阵全绿合法（对方触发器在其 stash 不在树）。其修复（bytes_consts 根表）在 stash 中启动崩未解，对账与合并顺序见 [[pyonlua-borrow-round-ab]]。
**How to apply:** weakref 队列/GC 回调类改动，检查"入队时点 vs 根挂时点"窗口；验证矩阵=poison×stress ≥10 次统计 + stash A/B 性能；关联 [[pyonlua-audit-20261121]]（教训4摘牌）、[[pyonlua-gc-stack-holes]]、[[pyonlua-v012-stdlib-vmfixes]]。

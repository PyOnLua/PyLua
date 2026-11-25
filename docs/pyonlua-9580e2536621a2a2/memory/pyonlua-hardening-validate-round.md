---
name: pyonlua-hardening-validate-round
description: ✅2026-11-23防线强化轮(1ac041b)已交付勿重复：validate执法降级apicheck常驻首战抓获并修复三处存量真悬垂(晋升窗口洞/t2去重洞/holder=父对象洞)+trav核查工具+NTH窗口存量缺口记档
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b525835d-c03f-4a96-832c-6ed160d0b757
---

✅2026-11-23 防线强化轮（1ac041b，luagc 分支）已交付，勿重复实施。

**执法层（CPython Py_DEBUG/Lua 硬栈测试对照）**：gc_debug_validate 由 O(n²) 线性扫改地址快照+二分 O(n log n)，PYLUA_APICHECK 下 minor+full 尾常驻（此前仅 trace 档）；dict 分支补法证打印（bad_idx/k·v 侧判定/活键内容/payload 头 16B 含 tt 投毒位）。旧栈块投毒 stack_poison_old（vm.cpp，PYLUA_GC_POISON 门控 0xDD，旧栈释放前填——悬垂栈指针显影）。NTH per-VM 化（g_alloc_fail_nth→vm.gc.alloc_fail_nth，默认分配器 alloc_ud 强制指回 vm——单 VM 计数序列与旧实现逐字节一致）。pin 判据显性化（pyl.h gc_pin 契约块+嵌入指南 §5：跨可重入调用点一律 pin/纯填装可免须注释）。REBASE 死宏删除留注释锚。tools/trav_check.py（托管结构体 GC 引用字段 vs gc_trav_* 覆盖 diff=param_names 事故类检测；白名单四项带理由：Upvalue.next_open/WeakRef.next/WeakRef.referent 弱语义/Coroutine.prev 恢者链 co_roots 强保活；基线 PASS）。

**validate 首战三案（全部存量真悬垂，基线 HEAD 同复现；三修复全在 gc.cpp/object.cpp:1467/vm.cpp SETFIELD IC）**：
1. **晋升窗口洞**（270_tco 'wrap' 悬垂实证，tt=0xFF+死龄 SURVIVAL）：容器 SURVIVAL 期收的幼年子对象（插入时容器未老屏障 no-op）随容器晋升 OLD 失去 minor 遍历被扫。修复=sweep_young SURVIVAL→OLD 分支对 trav≠none 容器补登记记忆集（Lua G_OLD0+grayagain 同型；trav_none 标量免登记）。
2. **t2 窗口去重洞**（推演）：barrier 的 AGE_TOUCHED 去重令 t2 待消费期再插幼年值只余一次重扫→NEW→SURVIVAL 后裸奔。修复=撤去重无条件重登记（重复重扫幂等）。
3. **holder=父对象洞**（235_asyncnet Future._callbacks 悬垂实证，死龄 NEW）：SETFIELD IC 快路径与 pyl_setattr 覆写路径 barrier holder=Instance 而直接容器=attrs dict——OLD attrs 中转被 mark_obj_gray 的 minor 早退（in_minor+OLD→return）断链。修复=holder 改 in->attrs。**不变式：记忆集登记的必须是被写槽位的直接容器**。全仓 29 处 gc_barrier 审计其余全对。

**🔴存量缺口记档（独立小案待查，勿重查复现）**：NTH 触发点落在无 execute 保护帧的 native 窗口时应急不闭环——`-c "print(sum(range(5000)))"` NTH=2000 崩 0xc0000005/3000 fail-fast "throw outside execution"/500~1500 自愈正常。定位=找第 ~2000 次分配调用位。

**同日顺带**：regex re_vm_slot 进程级 static→thread_local（多 universe 竞态，[[pyonlua-process-shared-state-audit]] 遗留项归零）；Conv<const char*>::from 出借指针有效期标注。勘察误报教训：embed-kit 头件"滞后"实为 diff 为空、saved_recover setjmp 读取合规非缺陷（setjmp 前赋值未再改）。

验收：release 115/115×（常态+stress+poison+guard×poison）+tests 95/95；apicheck 115/115×（常态+stress+poison）VALIDATE FAIL 归零（修复前常态即 3 处真悬垂——**stress 档不显影（每分配全量 GC 掩盖分代洞），常态+validate 才是分代洞的显影位**）；A/B 交错×2 常态无回归 stress+1.6%（噪声带内）。工作树残留：build.sh 有用户自加 strip 备忘注释（非本仓轮次产物，未提交勿动）。

相关：[[pyonlua-audit-20261122-full]]（235族同病理前科）、[[pyonlua-lua-residual-verdicts]]（执法重于重构裁定）、[[pyonlua-tier1-emergency-apicheck]]（apicheck 档与 NTH 起源）。

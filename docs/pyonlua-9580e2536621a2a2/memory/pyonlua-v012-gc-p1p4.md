---
name: pyonlua-v012-gc-p1p4
description: v0.12 GC
  P1-P4（对标Lua5.4）交付：AGE龄化两轮晋升/分区清扫/co_roots/resume去龄/P3参数化/P4
  __del__无复活；P0轮复现目录误报勘误
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 GC P1-P4 轮（2026-11-21，用户范围裁定：P1-P4 全做 + weakref 分代特判 + **不实现复活语义**）：

**P1 AGE 龄化**：`marked` 扩 uint16_t（GCObject 尺寸不变——14→16 本就有 padding），bit2-4=龄（NEW→SURVIVAL→OLD **两轮晋升**，TOUCHED=OLD 持幼年引用即"记忆集在列"去重标记，取代 GC_OLD/GC_REMEMBERED 双位；GC_INTERNED 值不动）。**sweep_young 分区清扫**（Lua sweepgen 同型）：分配头插→幼年=链头段，幸存分区重链（幼年'→晋升'→旧区），minor 免走旧区；`old_bytes` 增量记账 + major 整程重算兜底；**major 幸存者统一升 OLD**（fullgc 后全老，去龄协程由此回归）。**co_roots 协程根链**（数组 realloc，🔴勿给 Coroutine 加字段——布局敏感）：roots 免每轮全堆捞 T_COROUTINE；sweep_release 摘除（swap-remove）。

**P1/P2 resume 去龄**：`gc_resume_touch`（pyl_resume 入口）——OLD 协程→SURVIVAL（挂起栈写无屏障，幼年引用只能经 minor 重扫；Lua lua_resume 同型）+ phase!=PAUSE 时重灰（grayagain 精确化）。**根除了"OLD 挂起协程+无屏障栈写"漏标窗口**（P0 轮识别的存量隐患）。

**P3**：`minor_frac_pct`(25)/`stepmul_pct`(50) 取代 total/4 与 debt/2 魔数（默认零漂移）；`gc.set_threshold(t0,t1)`（CPython 签名兼容，钳制 [1,1e4]/[1,1e5]）。

**P4 __del__ 无复活**：sweep 判死 T_INSTANCE → type_find_attr 查 __del__ → 分离转幸存（当前白+GC_FINALIZED+finals 队）→ gc 入口 drain（weak 后）pyl_pcall 调用（吞错）；再死即真死。语义：第一次 collect 分离、第二次 collect drain+释放——**测试写两次 collect 后 print（与 CPython 输出兼容）**；VM 销毁不执行终结器。

**weakref 分代**：gc_is_dying AGE 化天然覆盖（minor 只清幼年 dying referent），复活/drain 机制不变。

**验收**：非 stress 61/61（262_gc_tuning/263_del 新增）+ 147 单测 + guard 双档 + **stress 20/20 + poison 10/10** + t100a 真复现 0/10 + 双 repro。性能：非 stress 4.33s 持平略优；stress 9.8s（+15% 压测档专用）。

**🔴 P0 轮误报勘误（重要教训）**：P0 记忆/文档中"t100a/t240a 双复现各 20/20 绿"是**读反了**——复现目录只拷了 .pyl（缺 .out），runner 对缺 .out **恒 FAIL**（`ok = rc==0 && expect && ...`），"20/20"=20 次全失败；t240a 还缺 import 依赖（236_thmod.pyl）。**教训：复用测试目录必须连 .out+依赖一起拷；循环 echo "N/总数" 的 N 是失败数，读数先核对语义**。P0 核心结论（stress suite 20/20+poison 0/10）不受影响。

**Why:** Lua 5.4 分代模型的本仓适配终态：两轮晋升/分区清扫/去龄分别解决瞬时对象直通老年代、minor O(全堆)、挂起协程漏标三个结构性缺口。
**How to apply:** 新类型无须改 GC（注册表）；动分代逻辑时验收矩阵=stress 20+poison 10+guard 双档；复现目录模板=pyl+out+依赖模块齐全。相关：[[pyonlua-gc-stack-holes]]（P0 前置）、[[pyonlua-gc-dualtrack-optimization]]（注册表底座）。

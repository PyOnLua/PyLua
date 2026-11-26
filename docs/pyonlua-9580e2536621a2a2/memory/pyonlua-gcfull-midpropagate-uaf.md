---
name: pyonlua-gcfull-midpropagate-uaf
description: ✅2026-11-25 已修（44cfa3d，autopin 未推送）：增量标记途中被调用的 gc_full() 会再翻白 +
  丢灰栈、放掉活对象——审核报告坐实并确定性复现；修法 = 入口先把被打断的周期走完再起新整程；🔴门禁没跑全（用户确认修法后叫停）；🔴同族另一扇门
  gc_minor 入口同样冲灰栈，未动待裁定
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e435a077-005f-479b-a838-4c18fd277665
---

2026-11-25 用户转来一份代码审核报告（"脚本或 native 在 PROPAGATE 阶段直调 gc_full() → 二次翻白 + 丢灰栈 → 活对象 UAF"）问是否属实 → 属实，确定性复现 → 用户指令"修复 gc_full 问题" → 用户确认修法后说"提交文档及 git 即可"、叫停验证 → 已提交 **44cfa3d**（分支 `autopin`，未推送）。**勿重复。**

**机制**（`docs/内存管理.md` §3.4 是事实源）：原 `gc_full()` 不先把进行中的增量周期走完，直接 `major_start()`——再翻一次白、`gray_n = 0` 丢灰栈；`mark_obj_gray` 见灰 / 黑就返回。中断那一刻灰（已入栈未遍历）/ 黑（已遍历）的对象不再被遍历，而二次翻白后清扫判死认的"另一白"恰是本轮开始后新分配的对象 → 只经它们可达的新对象被放掉。

**修法**：`gc_full` 入口若 `phase != GCS_PAUSE`，先 `propagate_all` + `major_atomic`（major_step 见灰栈空时的那两步），再从 PAUSE 起新整程（Lua 5.3 `luaC_fullgc` 同型）。不能只走完不再起一轮——被打断那一轮里期间新分配的对象是当前白，收不掉。

**为什么容易撞上**：`gc_mark_roots` 最先扫主协程栈槽、灰栈后进先出 → `major_start` 那一刻栈上引用的对象（各帧局部变量）几乎整个标记阶段都是灰的。复现：`target = {}`（局部）；等 `gc.stats()['phase'] != 0`；`target['k'] = C(0)`；`gc.collect()`；读 `target['k'].tag`。默认参数首跑即中。脚本在 `build/tmp/gcfull_midprop.pyl`（参数 `prop 50 touch` / `pause 50 touch` 对照），未入库。

**触发口**（按调用图核过）：`gc.collect()`、`os.remove` / `os.rename`、native / 宿主直调 `gc_full(vm)`、OOM 补救（`gc_check` 入口，在相位判断之前）。**不是**：rem_overflow（`gc_minor` 只在空闲态被调，报告这条不准确）；stress 档。

**测试**：单测 `test_gc_full_midprop`（17 项，判据 = "对象还在堆链上"，不读已释放内存）；阳性对照：修复前 `gc.cpp` + 新单测 → 14 过 3 败。全量单测常态档 364 → **381**。

**补验（2026-11-25 稍后，审核清单修复轮里顺带做的，见 [[pyonlua-auditfix-round-20261125]]）**：含本修复的二进制已重建（增量快速构建，非正式 `./build.sh release`）；全量单测 381/381、套件 136/136、apicheck 档单测 381/381 + 套件 134/134。仍未做：check 档、正式 release 全量构建、stress / 投毒档全量单测。

**没做**（用户当时叫停）= check 档、正式 release 重建、stress / 投毒档全量单测。

**同族的另一扇门，未动（读码推断，未复现，待裁定）**：C 层在增量标记进行中直调 `gc_minor(vm)`，入口 `gray_n = 0` 同样冲掉 major 的灰栈。仓内无此调用点，但 `gc_minor` 是 `pyl.h` 公开接口；堵法 = 入口"不在空闲态直接返回"。

**教训**（`docs/编码规范.md` §13）：重启标记前先清点对象头上的颜色 / 灰栈 / 当前白；"随时可能被调用"的入口默认它会在最坏相位被调到；审核报告逐条对调用图和实验核（这份报告四条里一条不准）；涉及"周期进行中"的用例要白盒强制进入（stress 档进不了标记阶段、堆小时标记阶段只有几百个安全点）；判据别依赖读已释放内存。

**Why:** 用户拿审核报告来核对，随后指令修复；与写屏障轮（[[pyonlua-auto-root-nursery-qa]]，917e18f）无关、早就存在。

**How to apply:** 回答"gc.collect() 是直调还是推迟"：直调，修复后任何时刻都安全。新增直调 `gc_full` 的入口不必再设防；新增直调 `gc_minor` 的入口要避开标记阶段（那扇门没堵）。

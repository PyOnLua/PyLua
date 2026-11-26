---
name: pyonlua-auto-root-nursery-qa
description: ✅2026-11-25 保活表(afffb3a..1ff10b0)+GcPause(2d8e477)+写屏障两处根因修复(917e18f)，全部交付于分支 autopin 未推送，勿重复；🔴"修复前"数字须在两处都没修的二进制上实测；🔴读全局名内联缓存按全局字典版本号判命中=模块级循环每轮重填（未动待裁定）；🔴docs/pyonlua-9580e2536621a2a2/ 是用户入库的记忆历史
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e435a077-005f-479b-a838-4c18fd277665
---

2026-11-25：用户问"一线程一 VM 能否免去 gc_pin/gc_unpin，比如 new 的时候自动加入根" → 问答 → 指令"创建 KeepRelease 结构 + 文档 + 提交"（2e175c9）→ 批准五阶段计划 → 保活表交付 → "先做禁 GC 守卫，须配落点恢复，名称 GcPause。然后再查清并修 gc_barrier 的根因" → 两件都交付。**三件都已做完，续作不要重做；分支 `autopin`，全部未推送。**

## 三件交付的终态

- **保活表**（afffb3a..1ff10b0；事实源 `docs/内存管理.md` §5.7）：`gc_alloc` 创建即入表；`_tmp` 不入表；🔴不变式＝每条指令结束时表长等于本层水位（45 条 `keep_trim`，R20，APICHECK 循环顶断言）；`pyl_call_kw`/`pyl_resume` 保存恢复层水位并收养返回值；纯宿主层回收入口先清表；长循环 native `KeepRelease`（R19）。用户裁定：存量约 220 处守卫不删；验证只做基础档；每阶段提交。净开销多数 +0–5%，勿重测。
- **GcPause**（2d8e477；§9.1）：登记项放 VM 数组不读死栈帧；计数"恢复成构造时的值"；16 个 setjmp 落点全部接入（R21 执法）；饱和在 255。顺带修了"暂居返回值残值"。单测 `test_gc_pause`、`test_parked_return`。
- **写屏障两处根因**（917e18f；§3.6）：
  - ① 记忆集登记不去重 → 按在列标志 `GC_REM_T1`（marked 第 8 位）去重，不按 TOUCHED 龄（龄位分不开第一轮/第二轮，这正是 11-23 撤掉去重的原因）。`[str(i) for i in range(200000)]` 43 秒 → 0.046 秒。
  - ② 增量标记期间黑容器被反复重灰 → 改 Steele 式把子对象标灰，两种白色都要标。先 collect 再放 100 万个 16.2 秒 → 0.86 秒。
  - 单测 `test_rem_dedup`（19）、`test_inc_barrier`（22，stress 档跳过）。门禁全过：check、release 零告警、单测 364/332/332、套件 133×三档、APICHECK 档单测+套件。
  - A/B：`bench_str_dict` −66%/−62%、`bench_method` 方法调用项 −61%（语义改进）；其余 −4%..+1%；native 调用密集 +3~4% 是布局（垫字节变体 + 关回收对照 + 计数器三条证据）。

## 本轮查出来的事实（勿重查）

- 🔴 **内联缓存填表也是一条"老 ← 幼"边**：`GETGLOBAL` 的缓存槽存在 `Proto`（老年代）里，按全局字典版本号判命中；模块级循环每轮给某个全局名赋值，这个模块里所有读全局名的缓存每轮失效重填。`bench_str_dict` 960 万次分代屏障里 750 万次来自这里。未动，待裁定（见下）。
- 🔴 **bench_oldfill 的"只修①"数字是 14.24 / 1.78 / 5.08 秒，不是"两处都没修"**；两处都没修的版本三项单次是 2987 / 1054 / 1836 秒（并发各跑一次，明细在 `docs/已知问题.md` 三态表）——🔴别在那种版本上跑 bench_oldfill.pyl 本身，一轮 8 小时。我曾在提交说明草稿里把中间态写成"修复前"，被 A/B 卡死才发现。
- native 调用密集负载里屏障几乎不被调用（bar=3592），`gc_barrier` 不在调用点内联，改动只在 gc.cpp；同一份代码九个构建中位数相差 4%。
- `gc.collect()` 直接调 `gc_full`，无推迟机制，不受 disable/GcPause 约束；GcPause 窗口内 `KeepRelease` 可以取消（已答，勿重答）。
- 已答（2026-11-25，勿重答）：**`KeepRelease` 不清理对象、不触发回收**，只是析构时把保活表截回构造时的水位（把本轮入表对象从根集摘掉），对象等下一个 GC 点正常回收；防堆积原理＝native 窗内无指令边界不截表，循环里有重入时 GC 中途会跑、表里的全是根 → 浮动垃圾 O(n)，每轮截回后只剩"当前这一轮"；不重入的循环里 GC 中途不跑，只省表本身 8 字节/项。跨轮还要用的值放外层 RootScope（不拿 C++ 局部接）；水位须在取值之前（`while (true) { KeepRelease kr(vm); if (!pyl_iternext(...)) break; ... }`）。

## 待用户裁定（汇报时列过）

- 读全局名内联缓存的失效判据要不要做细（性能，不影响正确性）。
- `SbGuard` 同源缺口：落点清理只在调度循环落点和 `pcall_land` 两处（读码推断，未复现）。
- `m_list_sort` 写 key 不走屏障（被保活表掩护，根因未修）。
- 删存量守卫；剖析后降逐指令开销；第二批 `_tmp`。

## 教训（细则在 `docs/编码规范.md` §10 / §11 / §12）

"排除"和"归因"都要有对照：候选②曾被过早排除（规模太小）；方法调用项快 2.5 倍我曾归因于大整数，取模对照一跑就推翻。"修复前"的数字要在目标二进制上实跑。A/B 脚本必须 `--raw` 落盘（汇总崩过两次，各丢一轮）。三个老基准已是 §9 口径。垫字节变体比插空函数更能量出布局噪声带。

## 环境 / 工具事实

- `build/tmp/quick_build.sh`（与正式构建同旗标，全部源文件并行重编约 30 秒；`EXTRA_FLAGS` 可加宏）；`build/tmp/keep_perf_variants.sh` 建扰动变体；`build/tmp/pad_variants.sh` + `pad_perturb.py` 建垫字节变体（`gc_check` 前 16/64/256/1024 字节）；`build/tmp/pc_patch.py` + `pc_run.sh` 给 gc.cpp 加临时计数器（宏开关、陷阱还原）；`build/tmp/oldfill_item.pyl <list|dict|lists>` 单次测 bench_oldfill 的一项。这些都在 build/tmp，未入库。
- `tools/perf_ab.py`：`--raw 文件` 边跑边落盘、`--from-raw 文件` 重出表、`--selfcheck` 报分辨率、低于分辨率的项标 `n/r`。**A/B 一律带 `--raw`。**
- 中文用 python 处理；`cut -c` 截多字节会乱码。提交说明用 Write 写 UTF-8 文件再 `git commit -F`。`git checkout -- 文件` 会转成 CRLF，恢复用 `git show HEAD:路径 > 文件`。临时改源码的脚本必须 trap 还原并 `cmp` 核对。
- plan mode 拦 `git`、`date`、`awk`、`sed`、`for`、`$()`。

**Why:** 用户觉得 pin 心智负担大，在 [[pyonlua-pin-avoidance-patterns]] 的 RootScope 迁移之后继续追问能否彻底自动化；写屏障是随后指令的根因修复。

**How to apply:** 用户说"仅回答"时只答不做，答完停下等指令。不要重跑已记录的性能比对。改 GC 前先读 `docs/内存管理.md` §3.6 / §5.7 / §9；改屏障或记忆集的任何一处登记，先对上"标志为 1 ⟺ 在第一轮缓冲里"的另外两处。

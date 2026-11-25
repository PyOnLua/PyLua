---
name: pyonlua-bareptr-audit-round
description: 2026-11-23 静态审计修复轮全量交付：裸指针/悬垂收口+指针卫生基础防范；pin性能三条教训；pyl_str_c命中零分配判据
metadata:
  node_type: memory
  type: project
  originSessionId: sess_7586f59d-7786-442f-9913-b18f2d64cd1f
---

2026-11-23 裸指针/悬垂静态审计修复轮（四路并行审计+人工复核+全量四批交付，未提交时HEAD=b5a5d8c）。

**审计判据（防误报复发）**：GC 非搬移，悬垂⟺失根被sweep；常规GC点=gc_check（指令尾/pyl_call链内）；gc_alloc 仅 OOM 走 emergency gc_full（回收+stack_shrink_memory搬栈双破坏）；🔴`pyl_str_c` 命中驻留表**零分配**（string.cpp:79），miss 才 gc_alloc——"跨 pyl_str_c 分配窗"条目须先分真窗/仅首驻留窗/无窗三档（本轮据此撤销 ser_registry 假阳性、判 __name__族/codec_args/n_open 为无窗）。

**修复清单（全部已交付验证）**：
- 真高危3+卫生高危1：H1 CALL慢路径IC回填形状判定前移（callee 在 precall 内失根后不再解引用）；H2 precall T_TYPE 分支级钉 t 跨 __init__；A-2 json_to_yy list 分支每轮重取 items/size（__json__/default= 变异同list=确定性UAF无需GC）；script_dir alloc-first-swap。
- emergency 窗约24件+低族：TAILCALL la/CONCAT put窗/unpin后移三连/GETFIELD kind1+NEWTUPLE+NEWSET 恒稳ci写回/find_open_upval改收下标（分配后重取+重扫）/bytes_ctor/slice族/annotations/regex re_arg_pattern增pin_out出参七函数族/zn_stat/import __future__+.plc+相对名/loadlib四点/fromhex/wk_ref重排/compile-eval-exec三入口/sorted unpin后移/子进程raw跨decode/split-partition-unpack族/bigint freeze统一（pow/udivmod主路径/shift小n/bitwise单出口包装）。
- 计划外真发现：pyl_new_set 构造窗+trav_set 未判空化（半建 items 垃圾负载）；list_push grow 分支值操作数同钉（对齐 dict_set 双操作数口径）；n_ascii 原注释"StrBuf 无GC点"不实（put走realloc可emergency）。
- 指针卫生：json 桥 js_dumps/js_loads 移植 serial.cpp setjmp 清理范式（longjmp 前释放 doc 再 pyl_throw 重抛）；zip_extract 两错误路径补 free；codec/ci_alloc/pyl_new_coroutine 三处 malloc 判空→MemoryError；list_make_room 改 pyl_realloc_checked；Dict::version=0、Instance::attrs_version×2、RegexProg 重排（先 gc_alloc 宿主再 new 挂入）、fd close、Engine::env_/ClassBinder::cls_dict_ NSDMI。
- 批次4（用户裁定）：pyl_cmp 分支级 PinGuard 双操作数 + __bool__/__len__/__contains__/__format__ 内建 pin；unwind_find 隐式不变量注释（缩栈未启用+emergency屏蔽drain两条依赖）。

**门禁沉淀**：tools/check_ptr_hygiene.py（P1 释放后未置空仍引用→FAIL/P3 alloc_fn覆写旧指针→FAIL/P2 成员无NSDMI→信息级，--strict 可升级）已挂 build.sh check 档；trav_check R5 扩展识别 `ci->base[..]=/co->stack[..]=` B轨写栈形态为保护事件。

**🔴pin 性能三教训（A/B 实测，交错8次中位数）**：
1. 给 tagged 标量 pin = 纯开销无语义——list_push 无条件值钉曾致 ctor-mix **+916%**（json +98% 为GC连带）；一律 `v_is_ptr(v) ? gc_pin : 0` 守卫。
2. 每钩子调用内双 pin 在排序负载 +31%——改**分支级单次 PinGuard**（native层RAII合法）+gc_pin 内联快路径（`top<size 免跨TU调 stack_ensure`）后收敛 **+0.9%**。
3. gc_pin 快路径改动在 pyl.h → 必全清重建再测。

**验证矩阵**：suite 116/116（🔴比较须 shell 级 2>&1 合流保时间序，subprocess 分管道 concat 会假报 315；🔴CRLF假差异须规范化字节比较）；apicheck 档全过；PYLUA_GC_GUARD=1 零失败；stress+POISON 三阳性脚本（H1交替形状IC失效/H2表达式形态type()()/A-2 __json__自变异，存 build/tmp/pos_*.pyl）全过；NTH 扫描（标准100-6500+三脚本）零崩溃；A/B 终测 cmp+0.91%/call-1.9%/json-1.0%/ctor 0%。

基线对照法：`git worktree add ../PyOnLua-abbase HEAD` 构建（🔴vendored yyjson 会被 autocrlf 检出损坏，须从主树 cp 覆盖再建），测毕 `git worktree remove --force`。

**勘察方法论**：四路 Explore 并行（core窗口/全树卫生/runtime双向/vm+compiler窗口）+人工抽验关键发现（四路有分歧——一路报"高危0"漏了 CALL 慢路径，另一路抓到）；🔴派agent前先 ls 全目录树——按目录猜覆盖会漏 src/vm 这类高危核心文件。

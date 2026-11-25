---
name: pyonlua-v012-stdlib-vmfixes
description: v0.12 标准库九件套交付 + 三项存量 VM 灯修复（except 匹配/await 注入透传/重入 stale-base）+ GC 参数区清槽契约
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e2180e1a-aadc-48c2-91d5-b2f2f0bc09da
---

v0.12 轮（2026-11-21，用户裁定 9 项交付、__slots__ 延后单独轮）：

**交付**：argparse/pathlib/logging/socket(同步TCP)/TaskGroup+ExceptionGroup 五脚本库（prelude *_SRC）+ weakref（native T_WEAKREF）+ cProfile（native 采样器）+ random 补全（randrange/uniform/sample/getrandbits/seed() 无参）+ os 补全（getpid/walk/environ 快照/name/abspath）+ CLI sys.argv 填充 + sys.stdout/stderr（File.std 标志实流运行时解析）+ print(file=)。socket.listen 用户裁定放开任意地址（host=''=INADDR_ANY；asyncio 回环默认不变）。suite 50→59（254-261）双模式全绿+单测 147。

**三项存量 VM 灯修复（写库前必须知道的语义现状）**：
1. 🔴 except 匹配曾恒真：codegen 匹配跳转 JMPT 补丁目标=体首（顺次点）——FALSE 也落体内，首个子句吞一切（单子句+类型吻合并存故长期潜伏）。已改 JMPF 跳下一子句测试/RERAISE（codegen.cpp except 生成处）。
2. 🔴 await 注入异常不透传（已修）：挂起协程 YIELD 点被 throw 的异常原直落外层 handler，嵌套子协程 try 无感。修法=await 脱糖包内层 TryBlock，handler 内 `it.throw(exc)` 沿链转投；子协程死则 RERAISE。🔴教训：**handler 临时寄存器不得占用 depth 异常槽**（a+1==depth 会把异常槽覆写成协程对象）。
3. 🟡 重入指令 stale-base 家族（已修 REBASE 宏）：算术/比较/LEN/IN/CONCAT 经用户 dunder 重入 VM，stack_ensure realloc 协程栈后缓存 base 失效、结果写旧缓冲静默丢（生成器小栈 n+2+64 必现形——`yield p/'x'` 返左操作数）。CallInfo 节点 malloc 独立分配指针恒稳，只需重取 base。

**GC 参数区清槽契约（v0.12 补全）**：pyframe RETURN/unwind 弹帧清 `[base, entry_top)`（实参+调用临时即死；caller 活跃临时恒低于本帧 func 槽——实参自低向高累积）。此前残值滞留根扫描区保守保活——weakref 死亡判定受扰（函数内 del 后对象因首参残槽不回收，且**最后一个调用**的残槽决定生死观感，布局敏感）。

**weakref 关键设计**（gc.cpp）：清除点=gc_minor/major_atomic 的 propagate 后 sweep 前；死亡谓词与 sweep_one 共享 gc_is_dying（提取防漂移）；trav 只标 callback（referent 弱语义本体）；带回调 referent 复活一轮（mark_obj_gray+再 propagate，cb 需活对象且子图同活防 UAF）；cb(referent) 延迟 drain 于 gc_check/gc_full 入口（freeze 守卫；先清零计数防重入）。cProfile：采样挂 gc_check+FORITER 回边（**无分配热循环 gc_check 不达，回边是唯一安全点**——首版只挂 gc_check 时 3M 循环仅 1 样本）。

**存量 stress flaky 判定**：gc_trav_coroutine 标记 AV，HEAD（v0.11）同样复现（stash 验证），~10-30%/全量套件，新增模块加大分配量显影——与 [[pyonlua-gc-stack-holes]] 洞族同源候选（洞 1 kw 生成器首帧未初始化区被保守扫描）。相关教训链见 [[pyonlua-v031-re-callic]] [[pyonlua-v091-gc-stackresidue-fix]]。

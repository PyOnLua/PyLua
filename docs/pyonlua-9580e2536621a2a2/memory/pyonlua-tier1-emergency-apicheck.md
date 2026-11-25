---
name: pyonlua-tier1-emergency-apicheck
description: ✅2026-11-22交付：一档三项轮——Emergency
  GC/MemoryError+APICHECK断言族+栈搬迁五修复；🔴shrinkstack四层法证链挂起(启用前置=REBASE全族收口)；translate整块保留=存量丢参洞；性能门禁须同批交错A/B
metadata:
  node_type: memory
  type: project
  originSessionId: sess_1b1898a2-c0c2-4c75-9c17-01b22565b2d7
---

# 一档三项轮（2026-11-22，分支 pyasyncio，HEAD=cf66049 基准）

✅ 已交付。验收：**102/102 ×（常态+stress×3+poison×stress×10）** + 303 新用例 + 单测 156/0 + APICHECK 档三档全量断言零触发 + NTH 五点注入全自愈。性能与 HEAD 同批交错 A/B 持平（~13-14s）。

**交付**：(1) **Emergency GC**——gc_alloc/新 `pyl_realloc_checked`（五热径：list_push/dict_rehash×2/bytearray/StrBuf/stack_grow）失败→freeze 下 gc_full→重试→MemoryError（新 EXC_MEMORY+prelude 类+EXC_MAP；此前 abort；StrBuf 顺修指针覆盖丢失存量洞）；注入钩子 `PYLUA_ALLOC_FAIL_NTH`（一次性触发后自关）。(2) **APICHECK**（`build.sh apicheck`=-O1+断言族）：raise/shrink 边界、死区采样、活窗 tag、upvalue 链降序（🔴1 回归网）、off-chain 非 OLD。(3) **栈搬迁五修复**（见下）。

**🔴 shrinkstack 挂起（四层法证链，全部实锤）**：① translate 按 `min(top,旧容)` 截断丢 top 之上"先写后抬"实参→"bases must be tuple" 全 suite 崩（**修=整块保留 keep=min(新旧)，Lua realloc 同型；此为 4096 初容量掩盖的存量洞**）；② REBASE 家族九处指令 stale-base（GETTABLE/GETFIELD/SELF/TRYGET×2/GETITER/FORITER/NOT——值串位 `Counter`/`<class 'list'>` 形态实锤，**已修**，FORITER 为热点：生成器小栈首次迭代必触发）；③ 执行链协程被缩=自搬脚下（垃圾 fi：GROW 128→131072；"只缩非 main"不够，须跳过 vm.co→prev 整链）；④ asyncio/生成器交织域仍有一族持有者（Task._done 被 None 化——**待独立法证轮**）。启用前置=REBASE/raw-pointer 全族收口+④定位；机制代码已就绪（stack_shrink_memory+滞回 3×→2×+调用点注释预留）。

**🔴2 撤除待议**：sweep 期 gc_free_coroutine 补 barrier 会标记已扫对象（时序错）——正解=prepare 阶段复活子图，专项待做。

**🔴 硬教训**：
1. **性能门禁必须同批交错 A/B**：跨批次计时被机器负载漂移支配（本轮 3.28s/5.69s/13-14s 三种"基线"全是批次噪声；stash 交错对照才是真值=持平）。
2. 多轮二分定位形态：单用例最小化→分流 stderr（法证打点垃圾字节会污染合并流造成假"值串位"）→逐嫌疑撤除（别名/barrier/别名顺序）→特征值定位（垃圾 fi=stale base 家族）。
3. 并行会话环境：pyl.h/vm.cpp 反复"modified since read"——Edit 前必重读；python heredoc 的 `\\n` 经转义层变真换行坏 C 串——**插含转义的代码用 Edit 工具不用 python heredoc**。
4. 文档编辑失误两次同型：替换头块时吞掉下一节标题——old_string 含节标题时 new_string 必须补回。

**Why:** 一档三项中 shrinkstack 的启用条件（全族 REBASE 收口）本轮实证不足，强推必炸；emergency/APICHECK 独立成活。
**How to apply:** OOM 类改动配 NTH 注入扫描验证；新栈搬迁类改动先过 APICHECK 档三档；shrinkstack 重启时从④（asyncio 持有者法证）起步。关联 [[pyonlua-294-poison-fix]]、[[pyonlua-borrow-round2-wkd-del-upval]]、[[pyonlua-lua-systems-borrow-list]]。

**⚠️ 并发协调终态（2026-11-22 对账轮核实）**：交付物**全部未提交在工作区**（标记核验：EXC_MEMORY/pyl_realloc_checked/303_shrink_mem/MemoryError/REBASE×35 全在）；stash@{0}=并发"借鉴轮A+B"全部工作（23 文件+1204 行，含其 bytes_consts 崩溃现场）——**pop 必与未提交改动冲突**（同碰 gc.cpp/pyl.h）。合并顺序裁定待用户：①提交本轮 → ②对方 pop 解冲突 → ③重生成 309 .out+embed_stdlib gen → ④其续调 bytes_consts（落在本轮 emergency/APICHECK 基础上）。poison×294 家族双成员对账完成：weakref 僵尸（本轮已修）+编译期 bytes 无根（对方在修，见 [[pyonlua-borrow-round-ab]]）——本轮矩阵全绿合法（对方触发器 ChainMap __delitem__ 在其 stash 不在树）。

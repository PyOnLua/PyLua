---
name: pyonlua-lua-systems-borrow-list
description: 2026-11-22系统层Lua5.4借鉴清单三档（一档=shrinkstack⑤/emergency GC/APICHECK）+工作量估算轮：一档共~300净行/半天到一天；勘察证实VM_BREAK重取纪律使⑤比预想安全+发现两个存量悬垂洞（TAILCALL:1987/bind_args thunk base）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_1b1898a2-c0c2-4c75-9c17-01b22565b2d7
---

# Lua 5.4 系统层借鉴清单（2026-11-22 呈报+估算，未裁定未实施）

294 根治轮后的 advisory 轮产出。**已借鉴账本（勿再推荐）**：NaN-boxing、computed goto、寄存器帧+CallInfo（还有 Lua 没有的 freelist 池化 `vm.free_cis`——已核验 ci_alloc/ci_free——和内联缓存）、TCO 帧复用、AGE 两轮晋升、TOUCHED 双缓冲、分代 minor+增量 major+atomic 重扫、栈 raise/shrink 契约、traversethread 式死区清写（dead_wm 水位版）、weakref 单次回调、strtab 驻留。

**一档（推荐下一轮做 1+2+3 组合；估算轮已核事实+定实施序：APICHECK 先行→⑤带两洞修复→emergency 收尾；共 ~300 净行+十几处调用点，一个专注轮半天到一天含验证矩阵）**：
1. **luaD_shrinkstack（⑤，~60 净行/vm.cpp+gc.cpp，风险中低）**：atomic 时按 stackinuse=max(stack_top,各帧 frame_top) 判定，stacksize>3×inuse 缩到 2×inuse（滞回），dead_wm 夹紧，复用 stack_grow 平移段，挂 gc_clear_dead_stack_slices。**勘察证实比预想安全**：native ABI 全下标式+PinnedCallArgs=槽位下标+值拷贝（栈平移免疫）；VM 主循环 VM_BREAK 宏每指令边界整体重取 ci/base/proto（vm.cpp:1448）——缩容与今日 grow 同纪律不引入新风险类。
2. **Emergency GC（定向版 ~100-120 行/4-5 文件；全漏斗版翻倍）**：分配面=67 处 alloc_fn/10 文件+GC 内部缓冲走裸 libc 绕过；务实=只包 gc_alloc（今日 OOM=fprintf+abort，gc.cpp:1014）+stack_grow（**今日 alloc 返回未判空即 memcpy，vm.cpp:793 存量洞**）+7 处热载荷扩容（list/dict/bytes/StrBuf）；失败→freeze 内全量回收→重试→MemoryError；🔴必须配注入开关 PYLUA_ALLOC_FAIL_NTH 否则是不可验证死路径。
3. **APICHECK 断言族（~120-150 行/3 文件，零风险全 ifdef）**：独立 PYLUA_APICHECK 宏（勿搭 PYL_VM_TRACE 便车，太吵；应可 -O2 快跑）——raise/shrink 边界、entry_top≤top、off-chain 协程非 OLD、活窗 tag 有效性抽查（vtag∈0x7FF9-0x7FFF 或 double）、dead_wm≥top、upvalue 在窗内（已有）。

**🔴 估算勘察顺带发现两个存量悬垂洞（grow 时代即存在，与组合无关也该修，各 ~3-5 行 REBASE 补丁；⑤ 会提高其触发频率故为前置）**：
- **TAILCALL 帧复用 vm.cpp:1987**：gc_check 后裸 `continue` 回循环头未重取 base——17 处 gc_check 点中唯一没走 VM_BREAK 纪律者；
- **bind_args thunk 路径 vm.cpp:866→900/924**：`Value* base` 裸指针跨默认值 thunk 的 pyl_call 后仍按旧 base 写回（注释自认窗口含嵌套调用）。

**二档（语义完备性/长尾）**：4. ephemeron convergeephemerons（若将来做 WeakKeyDictionary，脚本层凑不出弱键语义）；5. 终结器稳定循环（finalize 反复分离至不动点，__del__ 内再造 __del__ 垃圾的边界）；6. find_open_upval 有序链（现为 VM 级线性 O(n)，闭包密集路径 CLOSURE 全扫）；7. OP_RETURN0/RETURN1 快路径（单值返回占绝大多数）。

**三档（大工程，压力显形再做）**：8. 不变式①逐指令 GC 点精确 top（现在 top 全程≥frame_top 保守保活=294 测试 sum([...]) 搅动 workaround 的根源；与"实参在 maxstack 外"调用约定深耦合，不建议近期）；9. 跨 native yield 的 k-续体（现显式禁止，async 生态撞墙再做）；10. 可回收驻留串（strtab 全表挂根=驻留串永生，动态属性名长驻进程缓慢累积，Lua sweepstrstep 分代清扫可借）。

**不建议借**：运行时 inc↔gen 切换（gen+增量 major 已定型）、Lua pause/stepmul 精确公式（已有等价参数化）。

背景注：16:500 = 症状标签非单一 bug——GC 悬垂读×概率显影的家族代称（v0.9.1 原始事件 16/500 次批跑段错误），成员逐个消灭（栈收缩残留/抬升三洞/weakref 僵尸回调），生成器链是否剩独立洞未定（见 [[pyonlua-294-poison-fix]] 遗留节）。

**How to apply:** 下轮选题时直接取一档三件；勿重提账本项与不建议项。关联 [[pyonlua-294-poison-fix]]、[[pyonlua-gc-stack-holes]]、[[pyonlua-lua-syntax-candidates]]（语言层，与本清单互补）。

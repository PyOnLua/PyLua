---
name: pyonlua-intern-reclaim-vmunload
description: ✅2026-11-22 三件套批2+批3（d10f7f0+8c28a77）：驻留串可回收（撤strtab根，
  🔴法证揪出param_names悬垂）+VM卸载契约（WSACleanup配对/dlclose先序文档）；🔴撤根审计教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_998a90d0-e8ef-442e-929e-23c358e0b48f
---

三件套收官（[[pyonlua-coroutine-always-rescan-plan]]=批1 91acba3；本条=批2 d10f7f0 + 批3 8c28a77，luagc 分支，2026-11-22）。

## 批2 驻留串可回收（d10f7f0）

- 改动=gc_mark_roots 撤 strtab 全量挂根环（回收通路本就在位：sweep_release→strtab_remove+Knuth R）；strtab_grow 裸 calloc→gc_realloc_fatal（非 static 导出 pyl.h）+memset 补 calloc 清零语义。
- **🔴 法证核心教训（param_names 悬垂）**：`Proto::param_names`（bind_args kw 匹配的裸 Str\*\* 数组）**不在 gc_trav_proto 遍历清单**——strtab 根时代靠"驻留恒活"隐形，撤根后参数名串被扫→kw 绑定全线崩（243/247/254/280/286-288 族 "unexpected keyword argument"，报错函数名是 p->name 恰好活着、被匹配的 param_name 已死）。**Why：撤任何"隐性保活根"前必须全量审计靠它隐形的裸指针持有——单 grep `Str\* ` 不够，`Str\*\*` 数组成员+结构体逐字段对照 trav 清单才是完整法。How：撤根类改动先跑全量套件（回归实测比静态审计先咬出漏网），再 POISON 压测兜底。**
- 显式根四件：gc.del_str（B1 零分配）/vm.diag_cache_path（借用 p->source，本轮新发现）/small_int_strs[8208]/param_names（trav 补环）。
- 安全面结论：编译全管线（lex→parse→codegen→deser）freeze 窗内常规+紧急 GC 均被挡（gc_alloc emergency 分支验 `!g.freeze`）→ lexer/parser 裸 Str\* token/节点零暴露，**无需扩 compile_roots**；dict 键径 pyl_eq→str_eq memcmp 回退（object.cpp:454 的裸 == 只是 entry 位稳定性复验非键比较）；运行期拼接走 pyl_str_raw **设计上不驻留**（写测试勿断言 concat is）。
- 增长曲线 A/B：旧 +20204/新 +3 对象（首轮 churn 2 万唯一驻留串）；suite 313 回归锁（判据+str(i) is 唯一实例+dict 键互通+回收重驻留往返）。套件 113/113×3+stress+POISON+tests95。

## 批3 VM 卸载契约（8c28a77）

- WSACleanup 配对：pyl_aio_destroy IOCP 分支 ↔ aio_init per-VM WSAStartup；ext_wake 永久保留路径+同步底座 net_ensure_init（magic-static）=进程寿命有意不配对。
- 文档两件：嵌入指南新 §6（vm_destroy 清偿清单/dlclose 先序契约①一切VM destroy②插件不再被调③此后不触 pyl 符号/pyl_threads_shutdown 时序/g_gc_trav 进程寿命）；插件开发 §6 补 pyl_ext_api_v1 指针生命周期（与库驻留绑定）。
- examples/vmcycle_demo.cpp 入 build.sh 门禁：51 轮 Engine→asyncio 环回 socket→析构，验收轮证明 WSA 引用未击穿。

## 批3 追问 Q&A：为什么"动态库永不 unload"+unload→reload 会怎样（2026-11-23 定论，勿再重推）

**四层理由**：①已分发的代码指针不可枚举不可撤销——loadlib 分发的 ExtFn `fn` 字段、T_PLUGIN 的 pyl_obj_hooks、插件注册进 method_tables 的函数全是裸代码段指针，而 **GC 只跟踪数据引用不跟踪代码引用**，对象语义里没有"函数已死"；②pyl_ext_api_v1 双向互指环形依赖（插件持 pylua.dll 代码/数据指针可终身缓存，pylua 持插件入口/hooks）——无单侧安全卸载序；③ABI v1 冻结表无 unload/fini 握手入口，插件无法被请求清理；④工业先例一致：Lua package.loadlib 无 unload API 且 lua_close 不 dlclose、CPython 扩展模块永不卸载（同病：静态状态/已分发函数指针/TLS）。

**unload→reload 死法三选一（皆不可归因）**：①旧 ExtFn/hooks 调用跳已 unmap 地址=SIGSEGV（Windows FreeLibrary 后页面待回收=间歇崩更阴）；②ASLR 下重载常落回同址=旧指针"复活"看似能跑，但插件 static 状态重置、新旧两代闭包共享归零计数器=**语义静默错乱**，进程级自注册还会重复登记；③宿主卸 pylua.dll 再 dlopen 时，仍存活的 .pil 缓存的旧 api 表指针指旧 .data 段=下次 api->raise 跳野指针。

**工程结论**：unload 收益≈0（64 位 VA 非稀缺；闲置代码页本就被 OS 换出），而"可安全 unload"在有 GC 移动/复活/weakref/finalizer 的运行时里**不可判定**——正确立场=进程存续期库驻留、回收交给进程退出（OS 兜底绝对正确）；宿主要"干净重来"=换进程（vmcycle_demo 的 create/destroy 循环安全而 dlclose 永不出现即此理）。dlclose 先序契约（嵌入指南 §6）是宿主执意卸载时唯一自证清白的操作序，非"让 unload 变安全"的保证。

## 三件套收官后对齐度评估（2026-11-22 用户问"分配/再分配/回收是否和 Lua 一致了"）

**结论=不变式级已一致，机制级四处有意分歧+一处挂起未启用。** 已对齐：对象分配（gc_alloc→vm.alloc_fn+出生白+注册表断言≈luaM_new；差异=GC 内部数组走 gc_realloc_fatal 不进 debt 记账）、栈 grow（translate 整块+REBASE≈correctstack）、dict_rehash（更近 CPython compact-dict）、标记（永续重扫=grayagain+统一后向屏障 gc.cpp:958=PROPAGATE 黑持白重灰+分代 TOUCHED 记忆集）、驻留串回收（批2）、分代、关停（vm_destroy≈lua_close+callallpendingfinalizers）、紧急路径（gcstopem 同型）。
**唯一未激活的 Lua 不变式=shrinkstack**（机制已移植挂起，启用前置=REBASE 全族收口+asyncio 持有者④定位）。**有意分歧勿再列待办**：真增量 sweep（2026-11-20 裁定原子终态）、__gc 复活（__del__ 从 CPython 口径）、native ephemeron（WKD 脚本层已交付）、长串不驻留（str_eq memcmp 回退兜底，PyLua 仅 ≤40B+标识符驻留）。**40B 阈值血统=Lua 非 Python**（同日 Q&A 定论）：出处在 Lua 5.3/5.4 `luaconf.h` 的 `LUAI_MAXSHORTLEN 40`（短串入表/长串独立实例二分）；CPython 驻留规则是**形状制**（identifier-like 串，无长度阈值）——PyOnLua 是杂交：阈值取 Lua、标识符强制驻留（lexer TK_NAME 走 intern=true，不限长）取 Python。40 是可调性价比拐点非语义边界。

## 分歧项意义评估裁定（2026-11-22 同日 Q&A：两问"实现的意义大吗"）

- **native ephemeron=意义中低，记档触发条件待命不实施**。正确性增益小：唯一语义增量=值持键回边成对死亡，但 **CPython 本身也无 native ephemeron**（WeakKeyDictionary 同款泄漏同款文档规避）——WKD 与 CPython 一致=对齐而非偏差。无仓内消费者（stdlib 不用弱表/宿主有 hold 强持/插件走注册表）。成本=动 gc_mark_roots/atomic 收敛环（法证最敏感区）。**触发三条件**（仿 .plc 校验器回补先例）：①真实"缓存值引用键"泄漏用例报告且文档约定管不住；②插件/宿主要求对象弱关联原生元数据（ConditionalWeakTable 同型，唯一能变现"潜在大"的场景）；③profiling 实证 WKD 每条目 weakref 包装是热点。
- **真增量 sweeplist=当前形态≈零、大堆交互式嵌入真实，维持记档待命**。唯一收益=major 清扫暂停 O(堆)→O(步预算)，CLI/批处理永感知不到；分代 minor 已有界兜底。成本全场最高危：重开前向屏障族（当年实测漏边才裁定原子化）+重开栈残留族窗口（poison×294 本质=垃圾区指针复活死对象，原子清扫窗口为零才根治，增量化拉长到整个 sweep 期且失败形态时序依赖更难法证）；批1 永续重扫救标记相位**对清扫相位同类窗口无救**（协程栈按设计无写屏障）。**触发三条件**：①≥100MB 级活集交互式/软实时嵌入消费者；②profiling 实证 major 原子清扫是可感暂停主因；③"sweep 期写入面"专项审计完成（现状底子比 11-20 裁定时好：294 已根治/REBASE 已修/屏障双白位已修，但该面从未专项扫过）。若触发建议**减配起步=仅老年代分区走增量步、幼年区维持原子**（屏障暴露面砍半）。
- **启用 shrinkstack=功能本体意义小，但前置工程有双重回报**（2026-11-22 第三问）。本体=纯资源归还无语义增益：受益负载（长驻+大量曾深水位后挂起的协程）当前不存在；量级小-中——CLI 深递归 main_co 1MB 即退无感、挂起生成器 8B×水位差需专门构造"深水位退栈再长挂"才可见、asyncio 无栈模型下单任务栈普遍浅（await 链跨协程对象分摊）；对比批2 的确定性滞留（+20204）不痛。机制层零新工程（stack_shrink_memory/translate 整块保留都在，grow 路径每天证明搬迁可靠），卡点全在 raw 指针纪律四层法证链：①②已修、③执行链生成器巨量垃圾 fi 未标已修、**④ asyncio 交织域持有者（Task._done 被 None 化）=未破案的损坏族**——带着它启用=赌博，且"先限非执行链协程"减配未必绕开（④恰在挂起生成器×asyncio 交织区）。**三项行动**：①先用数据裁决——gc.stats 或临时脚本统计 Σ(stacksize−top)/Σstacksize 跑典型负载，滞留 <1% 永久归档（三者中唯一能先便宜量化的）；②前置工程（④定位+REBASE 全族收口）**独立成案排期**——它同时是三档"跨 native yield 续体"的地基，回报不依赖 shrink 是否启用；③shrink 启用作为两者的免费副产品随缘落地。
- 三项共性框架：收益随负载画像翻转的特性，裁定姿势=记档触发条件原地待命，勿列待办勿主动重开。

---
name: pyonlua-audit-20261122-full
description: 2026-11-22 全量内存/对象管理重审（Lua5.4对照，gc-03/HEAD）：1个已实证P0崩溃+235/307毒根收窄+分三代审计发现清单
metadata:
  node_type: memory
  type: project
  originSessionId: sess_c41dc878-2ef0-4f17-8099-753983bc21a9
---

2026-11-22 对 HEAD=8523630(gc-03) 全量重审（参照 Lua 5.4 lgc/lstring/ldo/lfunc/lundump）。四路深审（vm/object/async-native/compiler）+自查 gc/string/repr/host+实证轴。

## 已实证的硬结果（可直接复现）

1. **P0 确定性崩溃（新发现）**：生成器缺参首启 `def g(a,b): yield a; it=g(1); next(it)` → 0xc0000005。根因=pyl_resume 首启 push_pyframe/bind_args 窗口无本地 setjmp，pyl_error longjmp 进**恢复者** recover，unwind 走错协程链 base_ci.prev==nullptr 空写。套件 109 测无此形态。修法=该窗口套 m_list_sort 式局部 setjmp 路由到错误死亡路径（Lua lua_resume 全程 rawrunprotected）。
2. **307 毒压根因命中（代理实证形状吻合）**：methods.cpp:812-826 `m_list_sort` keys/titem/tkey 裸 malloc 数组跨用户 key/pyl_cmp(__lt__) 调用零挂根；`l->items` 指针缓存跨 key 调用（keyf 变更列表→memcpy 写已释放缓冲）。307 单跑 stress 1/3 红、常态绿。修法=keys 建为 pinned T_LIST（或逐 key pin）+ 变更检测。
3. **235 族（仍开放，但收窄+有稳定放大器）**：默认单跑 0/20 过；`import gc; gc.set_threshold(25,100000)` 前缀 → 6/6 红（放大器）；`set_threshold(10000,1)`（minor/major 近停）→ 6/6 绿；stress 绿。**排除项**：gc_barrier 双白位洞（PROPAGATE 期黑持旧白子不重灰——Lua iswhite 双白位语义偏差；一行补丁实验后 235 仍 0/20，协议偏差真实但非 235 根因，实验后已还原）；aio native 层（零裸 Value/数据先拷贝）；B3/suspend_touch/resume_touch/协程死亡清栈（三路代理均验证完备）；OP_LIST_APPEND/DICT_INSERT/SET_INSERT（走 list_push/dict_set 共享屏障）。
4. **套件进程内崩溃复燃（今晨绿/午后起高频）**：--test-suite 全量+两半分片+去 async 子集（105 测）都崩、**全部 109 单测独立跑零崩** → 同进程多 VM 累计态触发、非单测、非网络端口（netstat 干净）。apicheck 档(-g)下也崩过一次且 **APICHECK 断言全程静默**；符号化（nm 最近符号法，rva+0x140000000）定案栈：**pyl_arith+0x4c8 ← pylV_execute+0x2840 ← pyl_resume+0x40b ← m_gen_send+0x65 ← execute ← pyl_call_kw ← pyl_pcall ← run_suite**——恢复中的协程内算术指令操作数悬垂即崩，与 235 单跑 `got` 漂移同族：**恢复协程帧的值级悬垂（协议/水位全对、APICHECK 不响）**。历史"套件三连全崩/偶过109/0"即此族。

## 其余高价值发现（按档）

- P1 object.cpp:372-393 dict `Entry&` 绑定跨 pyl_eq/pyl_hash 用户代码 → 同 dict rehash → 悬垂读写（dict_rehash:340 甚至在搬迁环内调 pyl_hash）；Lua equalkey 纯 raw 比较。
- P1 serial.cpp:446 deser 全程 freeze=0 零挂根，紧急 GC 扫走半建 Proto 树（一行修：deser_proto 外 freeze++/--）；import.cpp:506 相对导入名 >40 字符跨父包执行未挂根。
- P1 serialize.cpp:458/513 用户回调（__getstate__/__setstate__）raise → gc.freeze++ 泄漏 → 该 VM 永久禁 GC；codegen.cpp:2822 编译期 OOM longjmp 同样卡 freeze>0。codegen 序列化侧已有"先解冻再 pyl_error"纪律（serialize.cpp:226），编译侧漏。
- P1 string.cpp:72 ≤40B 强制驻留 × strtab 全量挂根 = 永生串（进料口：str 索引/迭代逐字符、split/partition/strip 产物、int/float 格式化）+每轮 minor O(strtab_cap) 扫描。Lua 短串驻留但可回收（luaS_sweep）——三档"可回收驻留串"的实证升级。strtab_grow 裸 calloc/free 绕过 alloc_fn 且无 OOM 防护。
- P2 家族：pyl_make_exc attrs 垃圾窗（OOM 急收 traverse）；OP_CLOSURE/make_module_fn upvals 尾部垃圾窗；pyl_new_coroutine 裸 alloc 无检；compile_roots **按 VM 生命周期累计从不清零**（注释承诺 256 并存，实为累计饱和后永久裸奔——修：pyl_compile 入口 compile_roots_n=0）；finish_proto 8 处 alloc 无空检；n_zip/divmod/dict_popitem/str_join/writelines/set 交差差集等 C 局部跨脚本执行未挂根（n_map 是模范纪律，照抄即可）；gc_alloc 紧急 gc_full 会跑 weak/__del__ 用户回调（Lua isemergency=1 跳过——pyl_realloc_checked 有 emergency 位，gc_alloc 路径没设）。
- P3：stack_shrink_memory 零调用者（Lua⑤ 挂起确认，见[[pyonlua-tier1-emergency-apicheck]]）；TAILCALL kw 槽裸 cast 无 B4 校验；partial module 失败仍留 sys.modules；GC_SWEEP 相位死代码但 gc.cpp:963 注释宣称前向屏障已实现（误导）；frozenset_type 未入 mark_roots（靠 builtins 间接根）。

## 修复轮已交付（154c6a1，2026-11-22 晚）

生成器首启P0（pyl_resume 首启窗本地 setjmp+死亡传播）/m_list_sort 四 pinned List+变更哨兵 ValueError（307 stress 1/3→6/6）/**pyl_cmp 实例反射补全（连带挖出存量 bug：仅 __lt__ 类 list.sort() 静默不排序、`>` 恒 False）**/dict 重入防御（重验+重启探测+rehash pinned List 快照双哨兵重试）/freeze 泄漏族统一入口 setjmp 落地解冻（serialize 回调+编译 OOM+deser 全程 freeze）/compile_roots 每次 compile 复位/gc_barrier 双白位（<=GC_WHITE1）/pyl_make_exc attrs 先置空。新增 suite 310/311/312；**suite 112/112×常态×3+stress+tests 95/95**。已知问题.md 已同步。

## 法证轮收官（7620d5d，2026-11-22 深夜）——235/套件崩族根因治愈 ✅

用户重开并指定"调试模式看调用堆栈"路线 → 仓内仪器化法证（无 gdb）：pyl_arith 操作数卫兵三分类（排除 resume 返回入口/排除非 GC 释放）→ sweep 释放账本（**释放者=minor**）→ 粘性 GC_SEEN 位铁证（受害者 vseen=0 从未灰化、引用协程 coseen=0/col=BLACK/age=SURVIVAL/挂起）。

**根因配方**：resume/yield 去龄事件**原地** OLD→SURVIVAL——龄反转破坏 sweep_young 的"幼年=链头前缀"不变式：协程物理位滞留老年代区，边界扫描（首个 gc_is_old 即停）永不到达 → 幸存者颜色复位（sweep_young 尾行）缺席 → **black 残留悬挂** → 下个 minor mark_obj_gray 见黑早退 → 挂起协程**整栈永不重扫** → 栈上新生值被 minor 清扫 → got 读已释放内存（''/'object' 漂移、段错误、套件进程崩三形态同源）。

**修复**（gc.cpp 三处，已提交 7620d5d）：co_roots **黑亦强制重灰**（minor+major 双分支，Lua grayagain/touched-list 同型）+ 去龄同清色。**验收：235 默认 20/20+放大器 8/8（修复前 1/20、0/8），suite 112/112×3 零崩+stress+tests 95/95。** 之前两次错判（atomic 黑跳过、touch 清色单修）皆因黑色可经"正常遍历→前缀外滞留→复位缺席"再生——位置不变式才是主犯。

🔴方法论教训：① black 残留类问题的判据=粘性位（GC_SEEN）而非环形账本（8192 槽被 strtab 每轮灰化驱逐出假阴性）；② "龄反转必须保位置不变式"——任何原地改 age 的操作都要审视 sweep 边界假设；③ 判别实验优先投"已释放内存"（0xAA/下标标记）再定位释放者（账本）再定标记侧（粘性位）；④ int 标记使腐坏合法化→控制流游走假死，探针单轮必须 timeout。

## 法证轮进展（235/套件崩，未完——用户叫停）

- apicheck+PYLUA_GC_POISON 符号化定栈：`type_find_attr+0x10 ← dunder_arith ← pyl_arith ← execute ← pyl_resume+0x614 ← m_gen_send`；**GC 毒全程不响**=非 sweep 释放（GC 尸体毒 0xFF 会被 gc_alloc 复用时覆写 tt）。
- **旧栈块投毒判别实验（决定性）**：stack_grow 释放旧 co->stack 前填 0xAA → 症状从崩溃/str 漂移变为 `TypeError: 'object'/'property' and 'bytes'`——陈旧读取命中的是**已释放旧栈数组（裸 realloc 释放、无毒——毒不响的完美解释）被复用后的内存**（复用分配覆写 0xAA）。坐实：**某处持有跨协程栈增长的陈旧栈指针/槽读**。
- 下标标记实验（旧栈逐槽 0x7FFD<<48|i）：探针抓到 `GOT-DRIFT-SLOT: <object>`（got 指向 repr default 分支对象=UPVAL/PROTO/WEAKREF 或垃圾 tt；用户观察到 tt 打印下 size 巨大=陈旧指针读已复用内存当 GCObject 头）。🔴副作用证据：int 标记使腐坏槽合法 → 控制流游走进事件循环**永久等待**（两次假死，8.7MB 稳定挂起）——**腐坏可命中控制槽（loop/token），非仅数据槽**。
- 收窄结论：缺口在**非 execute 路径的跨 stack_grow 陈旧指针**（execute 内 REBASE 9+处已经 agent 验证完整）——候选：pyl_call 传参地址跨增长、bind_args thunk 窗、native args 窗口持有、stack_translate 段外 upvalue、resume 链缓存。下轮建议：对 pyl_call/bind_args/native 层做"args Value* 跨可增长调用"专项审计；工具=/tmp/pylua_audit/235_probe.pyl（放大器+drift 打印+guard 防游走，**单轮必须 timeout**）+ 旧栈投毒法（先 0xAA 后下标标记）+ repr default tt 打印。实验改动全部已还原。

## 验证基线

2026-11-22 晚（154c6a1）：suite 112/112×常态+stress、tests 95/95；235 族仍开放（默认 1/20、放大器 0/6，与修复轮正交）。

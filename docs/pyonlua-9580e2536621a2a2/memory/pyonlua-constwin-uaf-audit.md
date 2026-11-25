---
name: pyonlua-constwin-uaf-audit
description: 2026-11-23 静态审计轮（只读报告未修复）：P1 实证"构造窗未挂根×元方法重入"UAF 族 6 例
  stress+poison 实锤 + P2 StrBuf 泄漏族 + P3 OOM 窗；P3 单点已裁定
metadata:
  node_type: memory
  type: project
  originSessionId: sess_16d81993-ff96-4b44-b6c4-4f3541952450
---

2026-11-23 全仓悬垂/野指针静态审计（用户指令"生成报告我来决定"，**未做任何修改**，复现脚本留 build/tmp_audit/）。既往 REBASE/B轨/内存审计覆盖面复核成立，以下全为新发现：

**P1（常态可触发 UAF，建议单独成案修）**：根因三环 = ①pyl_hash/pyl_eq/pyl_strvalue 对实例跑用户 __hash__/__eq__/__str__（object.cpp:545/739, repr.cpp:264）②重入用户代码中 gc_check 位触发 GC ③仅存 C++ 局部的新鲜 GC 对象（fresh 目标容器或 fresh T_ITER）无根即被扫。**动态实锤 6 例**（PYLUA_GC_STRESS=1 + PYLUA_GC_POISON=1 一击复现）：set(iterable) vm.cpp PK_SET:~1382 与 dict(pairs) PK_DICT:~1355（s/d 有 pin 但 `it` 无）、m_dict_copy methods.cpp:987 与 set_copy_of:1244（`out` 无 pin）、set_absorb:1174（s 有 pin `it` 无）、m_str_join:288（元素有 __str__ 时 `it` 无 pin）。症状两类：迭代器被扫→"TypeError: 'object' object is not an iterator"；结果容器被扫→GC traverse abort tt=255 尸体入栈。静态同族未逐个动态复现：pyl_arith set 四运算 out（vm.cpp:533-569，对照 dict|dict 路径 pin 齐全=明显漏网）、m_set_union/intersection/difference、三个 *_update 的 drop/add List。修法统一=对 fresh 容器与 fresh T_ITER 双 pin，仓内四个正面先例（pyl_contains 回退/pyl_dictview_as_set/json_from_yy/serialize 装载）可直接照抄。**NEWDICT n>0 循环形态=死代码**（反汇编实证 codegen 产 NEWDICT n=0 + 逐对 DICT_INSERT 单发有根安全），仅 crafted .plc 可达=加固项。list()/tuple()/bytes()/sorted 实测干净（循环体无可重入调用）。无 poison 时腐坏潜伏（Windows free 不投毒、块未复用前看似正常）——**单跑 stress 不加 POISON 会骗绿**。

**P2（异常路径泄漏）**：pyl_sb_register 登记链只覆盖 vm.cpp(5)/object.cpp(2)/serialize.cpp(1)；repr.cpp 8 处、methods.cpp ~12 处（join/format）、strconv 2、runtime 4、stdlib 3 未登记——循环体内用户 __str__/__repr__ 可抛→longjmp 穿越→半成品缓冲泄漏（codec.cpp 是 raise 前 free_buf 正面示范）。

**P3 OOM/emergency-GC 构造窗**（仅硬 OOM）：emergency gc_full 打破 v0.13"gc_alloc 从不回收"勘误前提——NEWLIST push 环/CLOSURE find_open_upval 环/precall 生成器 la/pyl_make_module_fn/ClassBinder args/import q->module_name 等半建对象 OOM 下被回收。**裁定（2026-11-23 用户问询后答，仅呈报未获批实施）=值得修但不单独成轮，与 P1 同轮搭车**：修法同款（构造环 pin）、多数位点不重叠但手法一致，分开两轮重复同一套审查；最坏路径=emergency GC 释放半建对象后**重试成功**→继续在已释放内存上构建（如 list_push 对已 free 的 l->items 再 realloc）="OOM 自愈成功+堆已腐坏"，违背 Emergency GC 轮"OOM→干净 MemoryError"设计目标。热点例外：NEWLIST 是最热构造指令（每个列表字面量），加 pin 可裁"仅 n>0 时 pin"或接受开销（gc_pin≈几次栈写）。若决定不修：至少已知问题文档记档一行"OOM 恢复路径构造窗腐坏面（五热径之外未收口）"，把接受变显式裁定。

**P3 单点裁定（2026-11-23 用户问询后答，仅呈报未获批实施）**：channel.cpp:130 thread_body pcall 产物未挂根 + repr.cpp:249 pyl_call 产物未挂根→**修，搭 P1 轮**（同族一行 pin）；prot_call pa[3] 无上界→**顺手加防御行**（现调用面恒≤3 契约性）；vm.cpp GLOBAL 命中陈旧 base 写→**不修记档**（触发面病态= globals 混实例键+__eq__ 重入+恰扩栈三条件叠加，改动落最热指令风险大于收益）；slice_container offs/advs OOM 泄漏→**不修**（硬 OOM 一次性小缓冲无法验证收益）。

良性确认免复查：vm_destroy 全字段释放完备；IOCP watcher 生命周期（ABORTED 出队后 delete）；serialize/json_from_yy/pylua_api.h 宿主层 pin 纪律完整；malloc/free 配对平衡（ExtFn/dylib=设计性 immortal）；bind_args 下标化/pyl_call_kw 别名校正现行成立；驻留串瞬态裸 Str* 依赖"消费先于重入"现网成立。

---
name: pyonlua-v011-asyncfix
description: async kw丢弃定因修复(kw驻协程栈)+bind_args必填顺序存量bug；勿给Coroutine加字段(布局敏感崩)；struct vs 栈驻裁定深解+回归工程量定论(窄口径30-50行/真成本在padding A/B门禁/长期意义小到中不主动排期=搭车项)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

PyOnLua v0.11 asyncfix 轮（2026-11-20，suite 49/49 + 单测 148/148）摘两牌：

**① async kw 丢弃（红灯）**：precall 生成器分支创建协程时只收位置实参、kw 整体丢弃（`await a2(1, y=2)` 的 y 落默认参）。**修复形态：kw 暂驻协程栈 `[1+n]`（`stack_top=2+n`——栈即根，GC 自动覆盖），pyl_resume 惰性首帧取出进 bind_args 后清槽**。
**🔴 关键教训：勿给 Coroutine struct 加 gen_kw 字段**——首版方案加字段后**布局敏感崩溃**（纯 kw 调用触发；值存 nullptr 也炸=与值无关，二分实证；debug 表现 rc=0 静默、release CRASH@unwind_find，fprintf 探针改变表现）——改"栈驻"（复用既有根机制）根治。struct 布局敏感的深层根因未究，见好就收。

**free1(gen_args) 越权释放存量隐患（本轮定性，未修）**：本仓 GC 双轨设计——对象块由 sweep 沿堆链统一回收，`gc_free_payload` 钩子只应释放**对象内部 malloc 的裸资源**（List->items / File->fp / Coroutine->stack + CallInfo 链）；而 gc.cpp ~771 在协程 free_payload 里 `free1(co->gen_args)`——**gen_args 是完整 GC 托管 List 对象**（pyl_new_list 建、自居堆链、sweep 会按对象回收），手工 free 它 = 越权，理论双重 free / 提前释放悬空。**潜伏未炸机理**：gen_args 在协程首启即置 nullptr，绝大多数死亡协程该字段为空（free1(nullptr) 无害）；仅"创建后从未 resume 就死且恰被 GC 回收"的生成器带非空走到——极罕见路径。**这就是"勿改 Coroutine 布局"判定的实质**：协程回收正确性不靠类型系统兜底，全靠散落手工语义维持——编译器只保证按名访问随新布局正确，不保证手工释放/遍历逻辑自动适配，故布局敏感崩溃的嫌疑面不可枚举、无法快速归因（动 Coroutine 前先理顺 free_payload）。

**struct vs 栈驻裁定（用户问询后正式定论）**：设计上 struct 更优（显式所有权/类型安全/可扩展——常规 GC 纪律代码库的正解）；本仓库此刻栈驻更优，理由：① 零新增 GC 面（栈驻搭"协程栈 [0,stack_top) 即根"的 8 版本验证不变量，struct 需手工 mark+回答 free_payload）；② 零每对象成本（struct 每协程永久 +8B，99% 生成器不收 kw）；③ 栈驻即 Lua 5.4 哲学（调用元数据驻栈帧），与本 VM 血统一致。栈驻的真实弱点：precall↔pyl_resume 之间"top==2+n 即有 kw"的位置契约（await_regs/for_exc 同族坑型，靠注释防碎）。**诚实备注**：struct 版崩溃簇相当部分实为 bind_args bug+unwind 下溢借新路径表达，struct+bind 修复组合可能本可通；唯"nullptr 字段仍静默"一点证明真实布局敏感残留——选栈驻是风险管理而非对 struct 终审判；**日后若根除布局依赖（理顺 free_payload），值得回归 struct 并消除位置契约**。

**裁定深解与回归通道坐标（2026-11-23 用户问询展开）**：两句话的本质是一个权衡模式——**设计债（隐性契约/魔法槽位 [1+n]/靠注释纪律）可承受；实施债（触发布局敏感崩/扩大 GC 挂根面——struct 字段漏 trav=param_names 同款悬垂）当场就要还**。选栈驻=把新状态放进已被 translate/永续重扫/bind_args 三重既有机制覆盖的容器，新增语义零新增机制。回归前置现状：B 轨收口（[[pyonlua-btrack-rebase-consolidation]] d61061d）已消灭布局依赖最大来源（C++ 缓存指针族），但布局敏感崩的完整机理当时未做专项法证——回归 struct 前仍需一轮排查；终态参照=CPython 完全体（方案②帧上堆），Coroutine 字段化（内嵌帧区/pending 状态显式化）是④/生成器交织域重构的自然第一步。

**回归 struct 工程量与长期意义裁定（2026-11-23 追问定论）**：窄口径（仅 kw 暂驻字段化——Coroutine 本已有 gen_func/gen_args/resume_arg/yield_value/pending_exc 五字段 trav 全覆盖，可字段化暂存状态只剩 kw 一件）机械改动**小**：~30-50 行=结构体+1 字段+trav+1 行（🔴param_names 同款漏挂根点）+写点×3（precall 生成器分支/OP_CALL IC 生成器路径/TAILCALL 生成器路径）+首启读点×1-2+**294 清写族净删除**（字段读后置 null，无栈水位耦合）；真成本在门禁（半天~一天）：全清重建+POISON+stress+apicheck+235 默认 20/20+放大器 8/8+生成器密集面+**布局抖动 A/B（padding 8 字节冗余字段版跑全门禁——绿即排除"地址漂移触发"假说，布局敏感性收口）**；布局敏感崩两种假说（真固定偏移依赖 vs 加字段→尺寸变→地址布局变→GC 时机变触发当年潜伏 bug——批1/批2/B 轨后触发面已大幅收缩，风险画像优于 v0.11）。**长期意义=小到中，不主动排期**：无解锁物（④是法证非结构问题/限悬挂 shrink 不需要/帧上堆若做会整体吸收它）、无活跃病灶（契约已文档化+门禁锁定）、无同族杠杆（身后再无可字段化件）；处置=**搭车项**（下次动协程/生成器域的工作顺手捎上，单独成提交隔离地址漂移噪声）+把 padding A/B 方法论并入下次大交付门禁；优先序列尾（④法证>限悬挂 shrink>增量 sweep>ephemeron>本项）。

**② bind_args 必填顺序存量 bug**：必填位置形参检查在 kw 匹配**之前**——**纯 kw 调用 `f(x=8)` 误报 missing 'x'（普通函数同炸！一直无套件覆盖被掩盖）**。修复：默认循环先填 VAL_UNDEF 哨兵（默认值照填），kw 匹配段后统一复查位置区+kwonly 区哨兵。**连带发现 unwind 边界隐患**：bind_args 抛错时帧已压未执行（saved_pc=code[0] → fault 下溢 -1）→ unwind_find 越界崩——主触发路径已断，thunk 抛错等残余场景待加固（已知问题观察项）。

**连带核验摘牌**：sock_accept 在 task 内实测正常（原"不恢复"疑为 kw 丢弃下游症状；suite 252 固化 task-accept + 全 kw 形态）；`for line in f` binary 迭代已由并发会话 251 轮统一，复核通过。

**排障方法论入库**：MinGW 下 SEH 回溯 rva 用 `nm`（0x140000000 基）+ rva 相加 bisect 符号化（addr2line 无效）；测试脚本生成勿经 bash printf/heredoc 转义通道（吃反斜杠注入真实换行，曾两度误判 pylua bug）。相关：[[pyonlua-v011-encio]]（红灯立档来源）、[[pyonlua-v011-serialize-native]]（O2 UB 排障同周）。

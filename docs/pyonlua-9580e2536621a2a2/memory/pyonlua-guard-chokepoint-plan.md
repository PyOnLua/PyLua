---
name: pyonlua-guard-chokepoint-plan
description: 2026-11-23防再发计划已批准未实施（守卫层+pyl_hash/pyl_eq咽喉点内置pin+trav_check静态执法）；含铁律原理/重复pin/性能/错配三态四项答疑定论与审计报告机制级收敛点教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_16d81993-ff96-4b44-b6c4-4f3541952450
---

**状态：计划经 ExitPlanMode 批准，实施被用户中断未开始**（用户先要求答疑铁律与重复 pin，"不要修改代码"）。续作时按本计划直续，勿重新勘察。

计划内容（承接 [[pyonlua-construct-window-fix]] 修复轮的防再发机制）：
- **第1层 pyl.h 守卫基建**（~120 行，置于 gc_pin/gc_unpin 后 ~899 处）：PinGuard（单值）/Rooted\<T\>（fresh 容器）/IterGuard（迭代器+元素双根，next 刷新元素槽、rebind 产物顶替）/SbGuard（StrBuf 登记，根治多路径漏摘类）+ `gc_pin_frame`/`gc_unpin_frame`（=stack_shrink_top 水位，零新机制）；PinnedCallArgs 补析构删 4 处手动 unpin。全禁拷贝。
- **第2层 咽喉点内置 pin**（object.cpp，用户裁定✅做）：pyl_hash T_INSTANCE 分支（~545）与 pyl_eq 三 __eq__ 调用点（~652/671/704）pyl_call 前后 pin 操作数——元素类保护全局收口，规则面缩为"fresh 容器+fresh 迭代器"两类。
- **第3层 试点族迁移**（裁定✅试点）：methods join/copy/set 族/writelines/dict_update、vm PK_SET/PK_DICT（prim_type_call 非OP体）、repr、channel/import/stdlib rd_choice、pylua_api ClassBinder/reg_on/roots/env；set 族用 pin_frame 水位式。
- **第4层 静态执法**（裁定✅独立档）：trav_check.py 新 R5-R8（构造窗/迭代器未pin、sb.init 未登记[codec.cpp白名单]、vm.cpp OP体重入后裸 base 写）+ build.sh `check` 档（不编译只跑检查）；不挂每次构建，交付轮门禁必跑。基线=当前 HEAD 全绿+三类植入缺陷各一阳性测试。
- 明确不做：OP 体守卫化/自动 nursery pin（多安全点构造环不收敛）/codec 迁移/全量迁移。
- 验证：release+apicheck+suite×2+stress+poison+tests95+探针 8/8+benchmarks 交错 A/B 8×2（±2%）。

**铁律原理答疑定论（勿重推）**：调度循环禁非平凡析构的本质=setjmp/longjmp 错误模型（-fno-exceptions 无展开表）下 longjmp 穿越"本应析构的自动对象"=**标准级 UB 且函数级污染整个 pylV_execute**；循环异常是同函数内捕获继续执行→半状态叠加+setjmp 局部值不定性；P1-2 StrBuf 泄漏即原型（解法=登记链非 RAII）。native 层可放宽：函数被穿越即终结、两类残留有自愈闭环（pin 槽一帧多保留[pyl.h:834 契约]、SbGuard 由恢复点 pyl_sb_cleanup 按 owner 定向消费）。

**重复 pin 裁定（仅答复）**：内置+手动重复 pin=安全冗余保守根——mark 幂等早退/槽位独立 LIFO 配对/无 double-free 类比/代价 1-2 栈槽+几次槽写；漏 unpin 落入自愈契约。咽喉点落地后元素 pin（IterGuard 元素槽）从必要降级为纵深防御（计划选择保留）。

**性能量级（仅答复，待 A/B 实证）**：pin 只加在 T_INSTANCE 分支内部→str/int 键（dict 主流）零新增指令；实例 __hash__/__eq__ 每次多 ~十几条指令，分母是 pyl_call（数百上千条）→≈1% 且仅实例键负载付费；验证=benchmarks 交错 A/B 8×2（B 轨参照 +1.4% 噪声持平）。

**错配三态裁定（仅答复，勿重推）**：先立封装边界——内置 pin 的槽位句柄不出函数域（异常路径漏 unpin=残留自愈），调用方"不清楚是否启用"只可能重复加根（安全）或保护面误解（以为内置 pin 连 fresh 容器/迭代器也护→漏 pin 自己的对象，靠文档措辞+R5/R6 防）。调用方自己槽位的三态：**多 unpin**（同槽二次）幂等无害，但 unpin 陈旧槽位下标而该下标已被后续 pin 复用=误清他人根→UAF 类（危险）；**漏 unpin**=过度保活一帧+top 抬高，pyl_call_kw 边界 shrink 清窗（良性自愈）；**凭空 unpin**：陈旧下标同误清危险，未初始化/野下标=release 档无边界检查的栈数组内任意位置写 VAL_NONE+可能拉低 top→清运行帧活变量/破活窗不变式（最危险）。体系安全方向刻意不对称：多 pin 零害<漏 unpin 良性<错/野 unpin 致命——守卫层正是把槽位簿记收编给编译器作用域规则以消灭这三类错配；LIFO 破坏由"守卫禁拷贝+作用域嵌套"结构性排除。

**为何修复轮未提内置 pin（复盘+可复用教训）**：三层原因——①修复轮纪律=照四先例止血（先例全是调用方侧 pin），机制级改动不属于该轮；②改最热两函数+需性能对拍的设计决策需单独授权（时机=用户追问"语言级接口避免"时）；③诚实成分：位点级思维（哪些位点漏 pin）先闭环，"元素类风险全汇聚经 pyl_hash/pyl_eq 两函数可收口"的机制级洞察晚了一步提炼（原料已在审计报告里）。**可复用教训：审计报告应显式加一节"机制级收敛点候选"（哪些风险类汇聚于少数咽喉函数、能否收口），让止血建议与防再发建议同报告分层呈报，不等二次追问。**

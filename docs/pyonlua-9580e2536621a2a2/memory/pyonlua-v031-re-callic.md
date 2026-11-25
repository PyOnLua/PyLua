---
name: pyonlua-v031-re-callic
description: v0.3.1（re 正则引擎 + CALL 点单态 IC）实现契约与对拍方法
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 v0.3.1 交付两项（用户指定）：**re 正则模块**（src/runtime/regex.cpp，~900 行自研回溯引擎）与 **CALL 点单态 IC**。

re 引擎契约：
- 编译管线：模式 → AST（RParser，bool 返回 + fail() 错误通道——**内核禁异常，不能用 try/catch**）→ 线性指令（code_op/code_x/code_y 平行数组，SPLIT/JMP 目标发射后回填，地址只增不移）。执行：递归回溯 rex_exec；**VM 引用经 re_vm_slot() 线程局部槽传递**（ReVmGuard 嵌套保存/恢复）。
- 类型：T_REGEX（GC 回收时经导出的 re_free_prog 释放 C++ RegexProg——类型不跨文件暴露）/ T_REMATCH（变长 spans 尾部数组）。**re.error 必须在 rt_run_prelude 之后注册**（基类 Exception 依赖）。
- 验收方法：**tests/re_ref.py 用 CPython 生成期望 → tests/suite/110_regex.out**，逐行 diff 一致。后续改 re 一律先跑 re_ref.py 再 diff。
- 未实现：反向引用/命名组/前后顾/内联 (?i)。病态回溯：步数 1e6/深度 8k 上限。

CALL IC 契约（vm.cpp OP_CALL）：
- Proto.ics kind=4：key1=被调者指针（T_BOUND 记**内层函数**指针）、key2=形状（1 函数 / 2 native / 3 绑定→函数 / 4 绑定→native）。命中校验 tt + 生成器标志（对象现值分派 → GC 地址复用安全）。生成器/类型/实例 __call__ 不缓存（valid=0）。
- **教训：绑定→native 快路径 args_base = fi+1（self 槽），首版写成 fi+2 导致 append 收到错 self**——绑定量纲的自测（str/list 方法调用）必须进回归。
- 配套：T_BOUND 参数搬移 memmove 化；bind_args 精确实参快路径（nargs==numparams 且无默认/vararg/kwonly → 零拷贝只清尾槽）。
- 实测收益（best-of-5）：fib 0.311→0.295s（+5%）；method/str 由其他因素主导无感。**CALL IC 属尾差优化，后续性能杠杆应转向 CALL_LIST/参数直写扩展或属性 inline slots。**

门禁全绿：单测 122、套件 11/11（含新增 110_regex）+ stress 11/11、embed、readme 示例、模块 fixtures。

v0.3.2 补全（2026-11-19）：反向引用（R_BACKREF；未参与组失败=CPython）、命名组（prog.names 表 + group('名')/groupdict()/Pattern.groupindex() 方法形）、前后顾（R_LOOK + prog.subs 独立子程序共享 caps；前顾成功保留捕获、失败/负向回滚快照恢复；变宽后顾=扩展）、内联标志（prescan 全局限开头=CPython 3.12 语义 + `(?i:…)` 作用域，I/S/M 烘焙全部移到解析期，发射器不再折）。对拍源 tests/re_ref2.py ↔ 套件 115_regex_adv。两个排障教训：**三元做越界判断写反**（`a||b ? false : c`）；**`&&` 构建链被 python 失败短路 → 新代码从未编译、旧二进制造成"修复无效"假象**（构建后必跑独立 build.sh 再验证）。门禁 122 + 12/12 + stress。

剩余项：bignum、`f"{x=}"`、`raise from`、嵌套星号目标、re 条件组/POSIX 类、CALL_LIST IC、属性 inline slots。

**Why:** re 引擎的"禁异常/回填发射/对拍验收"三约定与 CALL IC 的形状校验是后续改动的雷区。
**How to apply:** 改 re 后必跑 re_ref.py 对拍；改 CALL 路径后必跑 str/list 方法密集套件（020/030/110）。关联 [[pyonlua-v03-m6]]。

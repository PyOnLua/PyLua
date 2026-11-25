---
name: pyonlua-lua-syntax-candidates
description: Lua 语法借鉴候选清单+难度评估（2026-11-21，仅方案未裁定未实施）：repeat-until/受限goto/const/close属性/TCO(1-2天,entry_top继承雷)/多重返回值(3-5天建议否决)/省括号(半天)/\z(1小时)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_933ca7e9-fc5a-4862-b038-21b064aafe08
---

用户问"哪些 Lua 好语法可参考实现"（2026-11-21），给出的候选评估（**仅提案，未实施未裁定**；本仓扩展先例：`?.`/`??`/`|>`）：

**第一梯队**（填补 Python 真空、改动面小）：
1. `repeat ... until cond`——do-while，体先执行一次、cond 可见体内局部；复用 while 回边（**2026-11-21 grep 实证真空**：lexer/parser/语言规范均无 do-while/repeat/until 形态，现状 CPython 同款 `while True: ... if cond: break` 惯用法）
2. 受限 `goto`/标签（Lua 5.2 语义：禁跳入局部作用域）——嵌套循环 break/continue N 层、状态机；或裁定为更 Python 味的 `break 2`/labelled break（**2026-11-21 grep 实证真空**：lexer/parser/语言规范零 goto/label 形态，VM 的 JMP/JMPF 仅编译器内部用不外露；现状嵌套退出=标志位/提函数 return 惯用法）
3. `const` 局部（`x: const = 10`，对标 Lua 5.4 `<const>`）——编译期只读 + 常量折叠优化机会（IC/窥孔可吃）
4. `close` 局部（`f: close = open(...)`，对标 Lua 5.4 `<close>` To-be-closed）——with 的表达式化：作用域退出（含提前 return/异常）自动 `__close__/__exit__`，VM 侧复用 with 的 unwind 栈

**第二梯队**（强语义需裁定）：
- 保证尾调用：`return f(...)` 语言级 TCO 契约（与 CPython 栈保真相悖，本仓性能取向可裁定为扩展；precall 已能识别形态，改跳转不压帧）。**TCO 深化细节（同日讲解沉淀）**：识别=编译器窥孔融合 `CALL`+紧随 `RETURN(结果寄存器)` 为 `TAILCALL` 指令；执行=复用当前帧（`close_upvals_from(base)` 关本帧 open upvalue → func+args 写到本帧 func_idx → `push_pyframe(func_idx,...)` 原位重入，CallInfo 链长不变）——即 Lua OP_TAILCALL 三步（关 upvalue/实参下移/改写同枚 ci）；**P0 stack_raise_top 契约恰好兜住帧复用安全**（旧帧寄存器死值被清/覆盖，不滞留根扫描区）；生成器/yield 帧禁尾调用（挂起帧不可复用）、native 天然无需处理、CALL IC 形状缓存照常；代价=traceback 尾链截断（诊断可补 `…tail-called` 标记）+ 无穷尾递归变无限循环而非 RecursionError（安全网语义变化须文档化）；裁定口径建议=**仅对 `return f(...)` 语法形态承诺保证**（Lua/Scheme 口径，不做"优化器尽力"式模糊语义；proper tail calls 由 Scheme 首创入标准，Lua 手册明文 "return f(x) never grows the stack"；CPython 拒绝两理由=栈保真+递归深度安全网）
- 多重返回值：`return a, b` VM 级零装箱直传（NaN-boxing 契合）；与 Python tuple 语义需定优先级，可在 `return f(...)` 透传形态先做

**第三梯队**（糖）：调用省括号 `print "x"` / `f {a=1}`（仅限单字面量实参，DSL 友好）；`\z` 续行转义

**实现难度评估（2026-11-21 追加，用户问"这几个实现难度大吗"）**：
- `\z` 续行转义：**极小 ~1 小时**（lexer 三处转义分支加跳空白循环）
- 调用省括号：**小 半天-1 天**（parser 后缀处窥见 STR/`{` 即单字面量实参调用；语法无真歧义）
- **TCO：中 1-2 天**——识别建议 AST 层标 `return <call-expr>`（比窥孔稳）；🔴**最易埋雷点=新帧 `entry_top` 必须继承旧帧 entry_top 而非当前 top**（否则 unwind/RETURN 收缩链错位）；验收=10 万层互相尾递归压测 + stress 20 次 + poison 档（调用协议=本仓最高危区口径）
- **多重返回值：大 3-5 天+，建议明确否决**——非语法是**调用约定重写**（pyl_call→Value/native 签名/结果写 func 槽全链单 Value）；零装箱收益仅 `return g(...)` 透传与直接解包两处，一切 Python 可见边界仍物化 tuple——为窄收益动最高危区，性价比差
- goto/受限跳转（同日另问）：labeled break/continue **半天-1 天**（~150 行，操作循环栈）；Lua 式受限 goto **1-2 天**（~300-400 行，工作量在作用域合法性校验+报错）；基建三样现成=JMP 回填/CLOSE 指令/寄存器机无栈平衡；坑=goto 跳出 with 块需触发 `__exit__`（建议编译期禁止跳出 with 块，否则接 unwind 链 +1 天）；结论：嵌套循环出口做 labeled break 即够，完整 goto 等真需求

**2026-11-22 复评更新**（见[[pyonlua-lang-borrow-eval]]）：受限 goto 建议降级——continue 已有、剩余主用途≈嵌套跳出与"break n 永不实施"用户裁定有张力，去留待用户裁定；const 维持待裁定；close 与 with 功能重叠维持不推荐；多重返回值维持搁置。

**明确不建议搬**：`..` 连接（与 + 冲突）、table 构造器混合下标、隐式 self 冒号方法、`_ENV` 全环境重定向、`__gc` 终结器复活语义（已另案裁定不做）、**多重返回值（难度最高收益最窄，2026-11-21 难度评估后加入否决名单）**。

相关：[[pyonlua-v034-nullsafe]]、[[pyonlua-v035-swallow]]、[[pyonlua-v036-pipeline]]（本仓语法扩展先例与契约形态）。

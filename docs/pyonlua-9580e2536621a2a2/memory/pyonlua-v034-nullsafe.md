---
name: pyonlua-v034-nullsafe
description: v0.3.4 空值安全操作符（?. / ??）——PyLua 扩展语义与实现要点
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 v0.3.4（用户指定）：**空值安全操作符**，PyLua 语言扩展（非 CPython 语法，跨移植风险已在规范标注）。

语义（务必与文档一致）：
- `?.` 三形态：属性 `a?.b`、方法调用 `a?.m(kw=v)`（None 接收者 → None 且**实参不求值**；默认参/关键字照常）、下标 `a?.['k']`。**只防 None 接收者**——缺键仍 KeyError、缺属性仍 AttributeError（不是 try/except）；混合链 `a?.b.c?.d` 仅 `?.` 环节短路。逐链短路（每环独立判 None），无整表达式跳转。
- `??`：仅 None 触发（0/''/[]/False/{} 原样保留，区别 or）；右值惰性；优先级介于 or 与三元之间；无 `??=`。
- 赋值目标不接受 `?.`（store_target 默认报错，勿加支持）。

实现要点：
- OP_ISNONE 指令**尾部追加**（枚举尾，旧 .plc 兼容；opnames/disp 双表同步）。新指令一律尾加并验证三版本 .plc 回路。
- parser：parse_qq 层插在 parse_or 与 parse_ternary 之间；postfix `?.` 分支产 NK_OptAttr / NK_OptSub。
- codegen：NK_OptAttr/NK_OptSub 为 ISNONE+JMPF 条件取值；**方法调用形态在 gen_call 顶部特判**（条件 CALL，实参直写 callee+1..）——普通路径 exp(NK_OptAttr) 再 CALL 会把 None 当被调者。
- 测试无法 CPython 生成：套件 130_nullsafe 期望手工核验（30 行覆盖三形态/惰性/组合/异常保留/混合链）。

门禁：122 + 14/14 + stress 14/14 + embed + .plc（含 OP_ISNONE 加密回路）+ readme。

剩余项：bignum、`f"{x=}"`、`raise from`、嵌套星号目标、视图 .mapping/isdisjoint、CALL_LIST IC、属性 inline slots、traceback 对象、`??=`。

**后续设计咨询结论（2026-11-19，只读问答，未实施——若用户要求实现全吞语义按此执行）**：
- **实现路径**：用"不抛错的 try-取值指令"（OP_TRYGETFIELD/OP_TRYGETTABLE，尾加惯例），miss 写 VAL_NONE 后现有 `?.` 链式短路原样工作（codegen 只换 opcode）。**禁止 setjmp/pcall 包整个表达式**——窗口过宽会误吞方法体内的 KeyError + setjmp 性能差。实例 `__getattr__`/`__getitem__` 需 pyl_pcall + exc_is 精确判型（仅 KeyError/AttributeError/IndexError 归 None，其他照抛）。
- **全吞运算符选定 `??.`**：语义阶梯 `.`(抛)→`?.`(防None)→`??.`(None+缺键+缺属性全吞)→`??`(默认值)，问号数量=容忍度递增。三形态 `a??.b` / `a??.['k']` / `a??.m(args)`。词法：OPS 表 `"??.`" 排 `"??"` 前即无冲突（`?? .` 本是非法序列且无 `.5` 前导点浮点）；**下标形态必须带点**——`a??['k']` 与空值合并列表字面量 `a ?? ['k']` 正面冲突。落选：`.?`(镜像 footgun)、`?..`(撞 `...`)、后缀 `?`(Rust 语义负债)、try 前缀(撞语句关键字)。
- **吞异常边界原则**：只吞"不存在"语义（KeyError/AttributeError/IndexError），不吞"用法错误"（TypeError/ValueError）；窗口只覆盖查找一步，绝不含 CALL。
- **其他值得做的**：可选调用 `f?.(args)`（f 为 None→None 且实参不求值，JS 先例，家族真缺口，parser 在 `?.` 后识别 `(`）；**getattr 三参形式**（CPython 标准签名，~3 行，强烈建议）；库函数 maybe_int/maybe_float、try_open、try_import、deep_get、safe_div。**不做**：`f??.(args)` 吞 TypeError、`?name` 吞 NameError（拼写错误防线）、NameError 全局吞。

**Why:** 扩展语语的语义边界（None-only、异常保留、惰性）是后续维护与用户咨询的高频雷区；全吞版 `??.` 的设计拍板与禁止项避免重复论证。
**How to apply:** 改动 gen_call/parse_postfix 前先跑 130；新增指令遵循尾加+双表+plc 回路三步。关联 [[pyonlua-v033-dictview-with]]。

---
name: pyonlua-v036-pipeline
description: v0.3.6 管道操作符 |> 语义与实现契约
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 v0.3.6（用户指定）：**管道操作符 `|>`**（PyLua 扩展，F#/Elixir/Hack 风格）。

语义契约：
- **`x |> f(args)` ⟺ `f(x, args...)`**——管道值注入为右侧调用**首个位置实参**（不是最后一个！用户 JS 直觉示例易误导，套件 140 有语义等价对照行防回退）。裸名/任意表达式右侧 = 单实参调用。
- 方法调用 `'hey' |> g.shout('!!')` ⟺ `g.shout('hey', '!!')`（self 之后照常）；关键字/`*`/`**`/生成器附加全支持（生成器按 NK_Comp.star 惯例非展开）。
- **求值序：管道值 → 被调表达式 → 附加实参**（F# 惯例，套件有 order 断言）。
- 优先级：**比 `??` 更松**，介于 `??` 与三元之间（parse_pipe 层）；与算术混用需括号（F# 同）。链式左结合。
- 不支持管道进可选调用（`x |> f?.(1)` 编译期明确报错）；不可调用 TypeError 照抛。

实现：纯 codegen（NK_BinOp P_PIPE 分支；快路径 = MOVE 管道值到 callee+1 再直写附加实参；慢路径 = CALL_LIST 且 list 首元素为管道值，kw/star 镜像 gen_call）。**无新指令**。`str.strip` 类"类型上取未绑定内建方法"仍是存量空白（T_TYPE getattr 不查 method_tables，与本轮无关，记为候选）。

排障教训：快路径守卫初版漏 `has_dstar`（`f(**d)` 误走直写路径），冒烟即捕获——**新增调用形态时快路径守卫必须与慢路径触发条件互补核对**。

门禁：122 + 16/16 + stress 16/16 + embed/plc/readme。剩余项：bignum、`f"{x=}"`、`raise from`、嵌套星号、视图 .mapping、CALL_LIST IC、inline slots、traceback、`??=`、类型级未绑定内建方法。
**Why:** "首个实参"注入方向与求值序是管道语义的最高频混淆点；has_dstar 教训适用于一切快/慢双路径特性。
**How to apply:** 改 parse_pipe/codegen P_PIPE 后必跑 140（等价对照与 order 断言在内）。关联 [[pyonlua-v035-swallow]] [[pyonlua-v034-nullsafe]]。

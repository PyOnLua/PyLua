---
name: pyonlua-builtins-eval-round
description: 内建函数实施轮（✅2026-11-23 已交付，详见[[pyonlua-builtin-reflect-eval]]）：
  dir/globals/vars/object/assert_/ascii/aiter/anext + eval/exec/compile 族
metadata:
  node_type: memory
  type: project
  originSessionId: sess_d541ec98-fa03-4a51-8cc9-5974f747c360
---

2026-11-23 用户指令：实现内置函数 **dir、globals、aiter/anext、vars、object、assert(Lua)、ascii** + **eval/exec/compile 族**。注意：eval/exec/compile 此前在[[pyonlua-builtins-gap-qa]]里是"裁定排除(M6)"，本轮用户指令即为推翻裁定的新裁定，勿再以 M6 为由拒做。

**状态：✅ 同日已全量交付**（同会话主线程实施）——三裁定=assert 换名 `assert_`/eval·exec 不收 locals/compile 返零参函数且三参必填；suite 314/315 新增 115/115×（常态+stress）+tests 95/95；机制细节与教训（mro 容量预留、PK_BOUND 去重、零 pin 依据、nupvals==1 校验、315 手冻再生序、-c ANSI 陷阱）全部记录于 [[pyonlua-builtin-reflect-eval]]，勿重复实施。


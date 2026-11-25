---
name: pyonlua-v033-dictview-with
description: v0.3.3（dict 动态视图 + with 抑制边角）契约与对拍方法
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 v0.3.3 两项（用户指定"dict 视图、with 抑制边角"）：

dict 视图契约：
- T_DICTVIEW{d, kind}；m_dict_keys/values/items 返回视图（不再是 list 快照）；iter 持视图对象（GC 经视图标记源 dict），gen=d->gen 迭代失效同 dict；keys/items 集合运算/相等经 pyl_dictview_as_set 物化（**调用方必须 gc_pin 临时 set**）；**values 相等 = 恒等**（CPython dict_values 无 __eq__ 的 quirk，逐位对拍证实）。
- pyl_eq 有两个入口点都要覆盖：同类型 switch 的 T_DICTVIEW 分支 + 混合类型分支（视图 vs set 跨类型相等）。

with 契约（codegen with_item 递归）：
- `with A, B:` 逐管理器嵌套 = CPython 语义：内层抑制 → 外层 exit(None,None,None)；后续 __enter__ 失败 → 外层以异常退出（enter 处于外层 try 区内）。
- **finally 上下文（fs->finallies）必须先压栈再编译 body**——压晚了 body 内 break/continue/return 的内联链为空 → __exit__ 从不被调用（v0.1 起存量缺陷，此轮实测暴露；deferred_breaks 深度即压栈时点）。
- **__exit__ 三参化 (exc_type, exc_val, tb)**：exc_type 经运行时 type(exc) 调用取得（GETGLOBAL type + CALL）；tb 恒 None。宿主/存量脚本若定义单参 __exit__ 需迁移。
- 连带：hasattr 此前"定义未注册"；KeyError str = repr(参数)（CPython）；无参异常 str=''（prelude BaseException.__str__ 补 0 参分支）。

对拍方法：tests/re_ref3.py（CPython 3.12）↔ 套件 120_dictview_with；080 期望中 KeyError 相关两行已按 CPython 修正（其余行因 math.sqrt(-1) 差异不能整文件 CPython 重生成）。门禁 122 + 13/13 + stress。

剩余项：bignum、`f"{x=}"`、`raise from`、嵌套星号目标、视图 .mapping/isdisjoint、CALL_LIST IC、属性 inline slots、traceback 对象。

**Why:** with 嵌套结构/三参约定与视图物化挂根是后续改动雷区。
**How to apply:** 改 gen_with 前先跑套件 120 与 060/080；改视图后必跑 re_ref3.py 对拍。关联 [[pyonlua-v031-re-callic]]。

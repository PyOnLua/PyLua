---
name: pyonlua-v035-swallow
description: v0.3.5 全吞可选链 ??. / 可选调用 f?.() / getattr 三参——窗口原则与实现契约
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 v0.3.5（用户按第一档清单指定）：**`??.` 全吞可选链**、**`f?.(args)` 可选调用**、**`getattr` 三参**。

硬契约：
- **窗口原则**（全吞的立身之本）：吞的异常只来自"查找这一步"——TRYGETFIELD/TRYGETTABLE 内部，原生容器走免异常路径（dict_get bool/显式边界检查），实例 `__getattr__`/`__getitem__`/property fget 经 pyl_pcall + exc_is 判型（getattr 窗口=AttributeError；getitem 窗口=KeyError+IndexError），**非目标异常 pyl_throw 上抛**（方法体内的 KeyError 不可能被 `a??.m()` 吞到——CALL 在窗口外）。不可下标类型 → 按缺失（深链完整性，JS `5?.['b']`→undefined 同型）。
- 语义阶梯：`.`（抛）→ `?.`（防 None，缺键/缺属性照抛）→ `??.`（防 None+缺失）→ `??`（默认值）。`?.` 语义未动（135 有回归断言）。
- `f?.(args)`：None→None 且实参不求值；非可调用 TypeError 照抛；**仅位置实参**（kw/star 解析期报错）。
- getattr(obj,name,default) CPython 标准；hasattr 已改走 pyl_trygetattr（免异常构造）。
- NK_OptAttr/NK_OptSub 用 node.op=1 标记全吞（codegen 分叉：op==1 → 单条 TRYGET* 指令；否则 ISNONE+JMPF+GET* 三件套）；gen_call OptAttr 特判双模式（全吞版 ISNONE 判 **callee** 而非 obj）。
- 新指令尾加惯例照旧（TRYGETFIELD/TRYGETTABLE 在 OP_ISNONE 后；opnames/disp 双表同步；.plc 三版本回路验证）。

**连带修复的存量缺陷**：`__getattr__` 调用缺 self 绑定（pyl_getattr 与 try 版都只传了 name；自引入从未被发现——套件从未覆盖 `__getattr__`。修复：未绑定函数显式传 {obj, name}）。教训：**dunder 协议每条都必须有套件覆盖**。

门禁：122 + 15/15 + stress 15/15 + embed + plc（新指令）+ readme + mods。对拍：135 手工核验（CPython 无此语法）；getattr 三参部分与 CPython 兼容。

剩余项：bignum、`f"{x=}"`、`raise from`、嵌套星号目标、视图 .mapping/isdisjoint、CALL_LIST IC、属性 inline slots、traceback 对象、`??=`。

**Why:** 窗口原则与"?. 不动"是用户咨询与后续扩展（如 try-下标进 `?.`）的最高频混淆点。
**How to apply:** 改 pyl_trygetattr/trygetitem 后必跑 135（窗口原则断言在内）；加新 dunder 协议时同步加套件覆盖。关联 [[pyonlua-v034-nullsafe]]。

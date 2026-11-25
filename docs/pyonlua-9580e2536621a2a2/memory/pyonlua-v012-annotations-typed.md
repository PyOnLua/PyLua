---
name: pyonlua-v012-annotations-typed
description: v0.12 类型系统①+②交付：__annotations__源码串形态(PEP 563同型)+.plc
  v4/5+typing/@typed全脚本层；引号串化细节差与_snakeoil教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 类型系统轮（2026-11-21，用户组合裁定：①编译器侧源码串 + ②全脚本层，不碰调用协议与 GC）：

**① __annotations__ 源码串形态**：
- 链路：Token 加 `src_pos` → parser `cap_annot`（回切 [表达式首 token src_pos, 下一 token src_pos) 源码原文，**rtrim 尾随空白**）→ Node.annot（\x1f 分隔 name/src 对）→ FnState.annot → `Proto.annot`（**gc_trav_proto 挂根**）→ `f.__annotations__`（pyl_getattr T_FUNCTION 特判，解析建 dict **每次新建**；无注解=空 dict=CPython 同）+ `f.__name__`。
- **.plc 版本 2/3→4/5**：ser 尾追加段（1 字节标志+str）+ deser `v4body` 参数；**读序必须匹配写序（kwonly→annot）**——曾反序；旧 2/3 文件可读（annot=null）。
- **`from __future__ import annotations`**：哑模块特判（预置 10 个常见 future 名=True）——CPython 对拍通道（future 下两边都源码串，272 逐行一致）。
- **对拍细节差**：带引号注解 `q: "X"`——CPython future 串化归一单引号 `'X'`、我们保留原文 `"X"`（测试用裸名规避）；CPython 不加 future 时注解是求值对象（不可对拍）。

**② typing + @typed（TYPING_SRC 全脚本层）**：
- `_tnames(t)`：类型串→可接受名集合——**参数化外壳只验头**（List[int]→{List}，元素不校验）；Optional/Union/`|` 递归展开（Optional 加 None）；字面量引号剥壳（chr(34)/chr(39) 形式——prelude 源码里写引号字面量会转义地狱）。
- `_check` **集合语义=任一匹配即过**（Union 语义；曾误写全过——Optional(None) 必炸）；**未知/自定义类型名恒过**（_KNOWN 名单外宽松——自定义类校验列后续）。
- @typed wrapper：位置按形参序、kw 按名、返回 'return' 键；无注解直通原函数。
- bool≤int、int≤float、list≤Iterable/Sequence、set≤frozenset 族、tuple≤Iterable 等宽化。

**🔴 教训**：① heredoc+python 双层转义必吃 `\x1f`/`\t`——**C++ 源内嵌串用 chr(92) 构造或 Edit 工具**（曾三轮修复）；② codegen patch 锚文本在 thunk/函数体两处同文——**锚必须含唯一上下文**（曾把 `child.annot=e->annot` 打进无 e 的 thunk 处）。

**验收**：suite 70/70（272 CPython future 逐行一致 + 273 手冻）×常规+guard×stress、单测 147、stress 10/10、poison×stress 5/5、.plc v5 加密往返（注解保真）。

**Why:** 注解保留是类型生态地基（IDE/文档/校验），源码串形态零求值开销且 PEP 563 对齐；@typed 走 D9 脚本层零 native 维护面。
**How to apply:** 校验扩自定义类时改 _KNOWN 名单+_base_ok 的 isinstance 分支；.plc 再加字段照 v4 追加段模式（版本 bump+读写同序）。相关：[[pyonlua-type-system-assessment]]（评估分层——①②已交付勿再列）、[[pyonlua-v03-m6]]（.plc 版本契约先例）。

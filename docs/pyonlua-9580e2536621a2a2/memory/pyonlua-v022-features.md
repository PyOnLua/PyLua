---
name: pyonlua-v022-features
description: v0.2.2 功能轮（2026-11-19）交付内容、GC pin 契约与后续缺口
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 按用户拍板的推荐包实施 v0.2.2（不用 RSocket 方向）：**open 文件 I/O、set/frozenset、str 方法批（23 个）、脚本级 @property/@classmethod/@staticmethod、os.remove**。新增回归套件 `tests/suite/090_new_features.pyl`。

关键契约（改相关代码前必读）：
- **gc_pin/gc_unpin（pyl.h）**：native 内新建对象跨脚本执行点（pyl_call/生成器 resume/实例 `__next__`/`__eq__`）必须挂 stack_top 临时根，否则安全点 GC 回收（stress 必现）。已覆盖：prim_type_call 三构造、sorted/reversed/enumerate/zip/min/max/sum/any/all/unpack、set_absorb、pyl_contains 回退、json 编码。**新增同类 native 时必须沿用**。
- 新指令 NEWSET/SET_INSERT 追加在枚举尾部（指令编码即下标，保旧 .plc 兼容）；加指令必须同步 opnames 数组与 disp 标签表（均按序）。
- Set 复用 Dict 键空间（值恒 None）；frozenset 结果类型随左操作数；`vm.frozenset_type` 与 prim_types[PK_SET] 同为 PK_SET，type()/isinstance 按 frozen 分流。
- 装饰器脱糖为 `name = deco(...)(def/class)` 赋值（原裸 Call 语句实现从未生效）。

本轮连带修复：装饰器失效、traceback StrBuf 缺 NUL 终止符（重负载下乱码）、split/rsplit maxsplit 余段丢失、symmetric_difference_update 删后误加回。

回归门禁（全绿）：单测 122、套件 9/9、**PYLUA_GC_STRESS=1 套件 9/9**、embed_demo、.plc 回路（含新指令）、tests/mod。

剩余缺口（下轮候选，按价值序）：切片赋值/删除、`a, *rest` 星号解包、仅关键字参数、点分模块导入/`from x import *`、`yield from`、`str %`、`__le__/__ge__/__ne__`、M6 加密、CALL 点单态 IC、collections/itertools/functools、re、宿主 Engine::safe_call。

**Why:** 功能边界与 GC pin 新契约是后续所有 native 开发的硬约束。
**How to apply:** 写任何"迭代可迭代源/调用脚本函数"的 native 时先 gc_pin；回归必跑 stress 门禁。关联 [[pyonlua-project-decisions]] [[pyonlua-audit-v021]]。

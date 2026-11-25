---
name: pyonlua-v011-pickle
description: pickle①档当日交付又移除(用户裁定)——pylua序列化唯一正道serialize；协议知识教训存档；for红灯摘牌仍在
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

**🔴 状态：pickle 模块已于 2026-11-20 用户裁定移除**（交付当日）——pylua 内部序列化唯一正道 = serialize（native 化 952×、全类型含实例）；CPython 互操作无实际消费场景。移除面：pickle.cpp/PICKLE_SRC/PickleError/EXC_PICKLE/pyl_pickle_register/suite 250/test_pickle；for_exc_repro 第三形态改 json、for+try 防复活断言移植 suite 252。**②③档计划随之作废（勿再列待办）**。以下协议知识/教训存档供 native 编解码维护参考：

pickle 协议 2 自洽往返①档曾交付（suite 47/47 + 单测 146/146）。分档：① 自洽往返/② CPython 严格字节互操作/③ 自定义类实例 `__reduce__`。

**架构**：`src/core/pickle.cpp`（编码器+栈机解码器）→ builtins `__pyl_pickle_dumps/__pyl_pickle_loads`（`__sub_spawn` 同口径）→ prelude `PICKLE_SRC` 薄壳（pickle.dumps/loads + PickleError 系）。ExcKind 尾插 `EXC_PICKLE`。取值含 set（GLOBAL `__builtin__.set` + `([items])` + REDUCE，与 CPython 同形）；bytes 编码用协议 3 BINBYTES（自洽扩展），解码另支持 CPython 的 `_codecs.encode` latin1 舞步。实测常用值 dumps 与 CPython **逐字节一致**（含 memo 编号）。

**教训/契约**：
- REDUCE 的 set 语义是 `set(iterable)`——**迭代 args[0]**（曾把 args 元组逐项加入 → `{[1,2]}` 荒谬值）
- loads 大量分配 → `gc.freeze++` 包裹；`fail()` 必须先 `freeze--` 再 `pyl_error`（非返回 unwind，不能依赖析构）
- LONG1 整数是**最小有符号补码 LE**（非"符号位+幅值"）；bigint 往返走十进制串 ÷256（幅值 LE）
- 脚本模块内引用 prelude 异常类：`PickleError = PickleError`（builtins 回退解析后入模块命名空间），否则 `pickle.PickleError` AttributeError
- **与 serialize 的选型定论（2026-11-20 对比）**：跨 VM 消息/要还原实例 → serialize（classes 注册）；与 CPython 互通/生态 .pkl 文件 → pickle（native 快一个量级）；bytes 仅 pickle、frozenset 仅 serialize（真空带，详见 [[pyonlua-v06-icslots-serialize]]）；pickle 的 PickleError 不被 `except ValueError` 捕（EXC_PICKLE 独立通道）

**🔴 顺带发现的存量 VM 红灯（同日已摘牌）**：for 循环体内抛异常被 except 捕获后 FORNEXT 迭代器槽被异常实例覆盖（下轮 `TypeError: '<异常类>' object is not an iterator`）。**根因**：`gen_try`/`with_item` 的异常槽 `depth = locals.size()` 撞 for 的 it/val 临时槽（住 [locals, nregs) 区间），VM `unwind_find` 按设计清槽 `[depth, maxstack)` 后写异常 → 抹掉活跃迭代器。**修复**：两处 `depth = max(nregs, locals.size())`（活跃寄存器峰值，清槽区只含死值）。教训：**新增 unwind 类机制时，清槽/写入区起点必须取编译期活跃水位而非 locals 数**；for+try 形状已固化 suite 250。相关：[[pyonlua-v011-codecs]]（同日交付）、[[pyonlua-v091-gc-stackresidue-fix]]（清槽防死值同族设计）。

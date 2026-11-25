---
name: pyonlua-v011-serialize-full
description: v0.11 serialize全型补齐(A/R标记)+顺带修range属性/bytearray同族eq/range值hash三存量缺口
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

PyOnLua v0.11 serialize 全型补齐（2026-11-20，suite 47/47 + 单测 148/148）。serialize（v0.6 文本协议）新增 `A<len>:<hex>`（bytearray 保真——原与 bytes 同 `B` 还原丢类型，**行为变更**：242 套件期望已同步）与 `Ri<a>ei<b>ei<c>ee`（range 三元组）。至此现有数据类型全覆盖（含 bigint/实例/循环引用），threads 消息边界受益（bytes/bytearray/range 可传）。

**顺带修复三个存量缺口**（serialize 保真验证暴露，均为"落 default"静默错模式）：
1. `range` 无 `.start/.stop/.step` 属性 → pyl_getattr 补 T_RANGE 分支（serialize R 取数的前提）
2. **`bytearray == bytearray` 恒 False**：pyl_eq 同类型 switch 只写 `case T_BYTES` 漏 T_BYTEARRAY（跨族 556 行与 cmp 侧本就正确——同族反而漏，测试盲区）
3. **range 无 eq/值 hash**：pyl_eq 补三元组相等 + pyl_hash 补 tuple 同型 FNV——range 作 set/dict 键曾因 identity hash contains 恒 miss；修后 `range(3) in {range(0,3,1)}` 归一化命中

**教训**：① 协议双端（_enc/_dec）标记语义要对拍（R 曾编码漏容器终结 'e' 解码多要）；② "跨族比较已实现"不等于"同族已实现"——eq/cmp 的 tt 分支表要按类型对偶矩阵自查；③ 容器键语义 = hash+eq 双件套，只修 eq 不修 hash 会静默失效。相关：[[pyonlua-v011-pickle]]（同周交付，协议双端教训同源）、[[pyonlua-v010-bytes-datetime-gc]]（serialize 起点）。

**全型终态确认（2026-11-20 用户问询复核）**：serialize 现覆盖全部现有数据类型——None/bool/int(含 bigint)/float/str/bytes/bytearray/list/tuple/dict/set/frozenset/range/**自定义类实例**/循环引用。**自定义类契约**：dumps 侧实例须有 `__getstate__`（无则 `TypeError: cannot serialize <类名>`），loads 侧经 `classes` 注册表按类名还原（`loads(s, {'Point': Point})`）；**threads 跨 VM 通道实例机制在但 v0.10 传空表（实际不可传实例，放开需两侧注册）**。不可变类型（tuple/frozenset/range）不作 memo 环根——经其成环不支持（CPython 同语义）。有意排除：函数/闭包/生成器/协程/channel/thread 句柄/File/socket fd/正则 Pattern。三通道选型定论：跨 VM 消息/还原实例→serialize；CPython 生态互通→pickle；纯数据持久化两者皆可（pickle 快、serialize 文本可读）。

**native C++ 化评估（2026-11-20，用户问询后裁定口径，未开工）**：~700 行、1~1.5 天（编码 ~250 + 解码 ~280 + 实例回调 ~60 + 挂接 ~30 + 回归半天），可克隆 pickle.cpp 骨架（freeze/pin/StrBuf/memo）。**开工前须裁定两个口径**：① `s<len>:` 长度现为**字符数**（脚本版 len(v) 是字符级语义）——建议趁重写统一为字节长（协议 v2，无存量档承诺，185 手冻同步）；② 错误消息变 native 英文格式（185 四处错误用例期望更新）。实现要点：实例 `__getstate__`/classes 还原经 pyl_call 回调进脚本（先例 pyl_eq 的 __eq__），回调中 self/state 须 pin；`__setstate__` 还原序列须与脚本版 _dec 的 C 分支逐行为对齐。收益预期 5~15×（脚本版逐字符解释+海量临时切片分配全消），threads 消息热路径（spawn args/arecv）直接受益。挂接走 json 模式（new_module+mod_fn 直接替换）。

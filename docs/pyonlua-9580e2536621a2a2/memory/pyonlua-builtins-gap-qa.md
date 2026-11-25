---
name: pyonlua-builtins-gap-qa
description: 内置函数缺口对照QA快照（2026-11-23）：PyLua现有48 builtin+类型族 vs
  Python3.10+/Lua5.4 全表——真缺口清单+裁定排除口径+complex/memoryview实施代价定论
metadata:
  node_type: memory
  type: project
  originSessionId: sess_998a90d0-e8ef-442e-929e-23c358e0b48f
---

2026-11-23 Q&A 快照（实采 runtime.cpp 注册表）：PyLua 现有 builtin 48 函数 + 类型族（abs…zip 全集见语言规范 §10）。

## Python 3.10+ 缺口分类（勿整体重查，按此引用）

- **动态执行族**：eval/exec/compile——~~留档（M6 防逆向）~~ **已被 2026-11-23 用户指令推翻，随真缺口清单一并实施中**，见[[pyonlua-builtins-eval-round]]
- **内省族真缺口**：dir/globals/vars/object(根类型)/help(半截基建——docstring已留、函数属性承载缺)；**locals 硬约束做不了**（proto 无局部名表，编译期即弃）
- **类型缺口**：complex/memoryview（数值塔/缓冲视图裁定留档，见下）
- **异步小件**：aiter/anext——底层 dunder 已在（__anext__/__await_iter），仅缺 builtin 包装
- **小件**：ascii(repr转义变体)/breakpoint(无调试器基建)；quit/exit 有 sys.exit 等价非缺口；__import__ 机制性不需要（语法级+__import_star__内部件在）

## Lua 5.4 基础库对照

- 唯一真缺口 = **assert**（trivial）；load/loadfile/dofile 与 eval/compile 同簇同口径
- 有等价物：collectgarbage→gc 模块、error/pcall/xpcall→raise/try-except/pyl_pcall、pairs/ipairs/next/select→for-in/enumerate/iter·next/varargs+lambda、rawequal/rawlen/rawget/rawset→is/len/属性字典直达（无元表层 raw 语义天然成立）
- getmetatable/setmetatable 非缺口——元表范式永久裁定排除

## complex/memoryview 实施代价定论（2026-11-23 介绍轮）

- **complex**：T_COMPLEX 堆对象（16B 装不下 NaN-boxing→Int64 同型 tag 路）+ pyl_arith 全运算符扩档（int/float/complex 晋升阶梯）+ lexer j 后缀 + **ISLT 族需加"无序"类**（复数无全序 TypeError，tristate 再扩一档）+ cmath 另计。类型+算术 1-2 天。留档原因=消费者罕见非工程障碍。
- **memoryview**：T_MEMVIEW (owner:Value, offset, length, readonly)——**trav 必须 mark owner（Value 根非裸指针，param_names 同款教训第三起）** + bytearray resize 加导出计数卡点抛 BufferError + cast 对齐校验。1 天级，但**单独做无消费场景**——价值主张=零拷贝互通，当前 native ABI 传 bytes 全按值拷贝（Conv 白名单）无缓冲协议对端，须配 recv_into/readinto 才兑现。
- 共同口径：两者均加法型缺口（不阻塞不冲突），留档=消费者缺位。

**真缺口价值排序（若做）**：dir > globals > aiter/anext > vars > object > assert(Lua) > ascii，合计约一天，全部无范式障碍。

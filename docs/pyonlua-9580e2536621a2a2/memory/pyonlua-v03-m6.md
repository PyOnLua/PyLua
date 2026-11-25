---
name: pyonlua-v03-m6
description: v0.3（M6 加密 + 候选功能轮）交付、帧布局/序列化契约与剩余项
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

2026-11-19 v0.3 交付（用户指令：实现 M6 加密及候选功能，不用 RSocket）：**M6 .plc 加密（v3, XTEA-32+盐+带密标签）**、仅关键字参数、星号解包、`yield from`、切片赋值/删除、`str %`、比较 dunder 全序推导与 `__eq__` 反射、点分导入与 `from x import *`、itertools/functools/collections 脚本模块、宿主 `Engine::try_call`。`re` 正则与 CALL 点 IC 未做（独立大项）。

硬契约（改相关代码前必读）：
- **函数帧布局**：base[0..numparams) 位置 → [numparams] *args → [+1] **kw → 再后 kwonly。Proto.nkwonly/kwonly_names + Function.kw_defaults（list[0]=位掩码，位 j=第 j 个 kwonly 有默认，其后按序）；缺省哨兵是 **VAL_UNDEF**（VAL_NONE 是合法默认值 None——曾因此漏校验）。手工构造 Function 的每个点必须显式置 kw_defaults=nullptr（gc_alloc 不清零——本轮概率性启动崩溃的根因，MinGW stderr 重定向全缓冲会吃掉崩溃前输出，排障先 setvbuf(IONBF)）。
- **指令集追加**：OP_SETKWDEF 在枚举尾部；新指令必须同步 opnames 与 disp 表；`.plc` v1=旧明文旧布局 / v2=明文新布局（kwonly 段）/ v3=XTEA 加密（默认）；XTEA 解密 sum 减量必须发生在 v1 之后 v0 之前。
- **`str` 是类型对象**（不再有 n_str native）；同理新增类型构造器一律走 prim_type_call，勿 reg_native 同名覆盖 builtins（isinstance 会假）。
- 脚本标准库在 prelude.cpp 内嵌源码、独立模块 env 编译执行；新增 itertools 函数注意先把可迭代物化为迭代器（`iter(x)`），否则裸可迭代对象每次 `next` 从头开始。
- 本轮顺带修的存量缺陷：isinstance(x,str) 恒 False（v0.1 起）、dict(键值对序列) 不支持、dunder 假值比较误抛 TypeError。

回归门禁（全绿）：单测 122、套件 **10/10**（新增 100_lang_v03）、stress 10/10、embed+trycall、.plc v1/v2/v3 回路、防篡改拒载、模块 fixtures（tests/mod/pkg、expmod/usestar）、启动稳定 30 连。

剩余项（下轮）：re 正则、CALL 点单态 IC（性能）、bignum、`f"{x=}"`、`raise from`、嵌套星号目标。

补记：文档已于 v0.3 全量同步（语言规范 v0.3 重写、实施报告 0a/0b/0c 三节、README v0.3 状态+可执行示例 tests/readme_sample.pyl、技术方案 D3 标记 M6 已实施）。`os.remove` 前做 gc_full——Windows 下未回收的打开句柄会让 remove 失败（`open(f).read()` 临时文件场景）。

**Why:** 帧布局/序列化版本/构造器注册三处契约是后续编译器与序列化改动的雷区。
**How to apply:** 动 bind_args/Proto 字段/序列化前对照上述契约；回归必含 stress + .plc 三版本 + 30 连启动稳定。关联 [[pyonlua-v022-features]] [[pyonlua-audit-v021]]。

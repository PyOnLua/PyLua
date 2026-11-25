---
name: pyonlua-doc-audit-202611
description: ✅文档审计轮(2026-11-21)：四文档30+误报修正（已完成标待办的系统性漂移）；tests/doc_audit.pyl
  实证工具常驻；属实清单与误报清单备查
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

**文档审计轮**（2026-11-21，用户指令清理误报）：四份现状文档（已知问题/语言规范/使用说明/技术方案）30+ 处"待完成实已完成/描述与代码不符"全部修正；**实施报告.md 是逐版本历史档案不回改**（如同 git log）。实证工具 `tests/doc_audit.pyl` 常驻（逐条核验文档断言，改文档前先跑）。

**误报根因模式**（防再犯）：① 历史交付节（v0.2/v0.4/v0.8）内嵌"未实现"断言，后续版本交付后不回改——同文件自相矛盾；② 使用说明 §6 速查表滞后于交付节（datetime 行还停在 v0.4 最小集而 9k 节已写全集）；③ v0.2 偏差表从未随交付更新（open 三连/f-string=/嵌套星号/sys.argv 全是已交付项）。**纪律：交付轮必须同步改速查表与旧"未实现"行，不止写新节**。

**误报清单（已修）**：bigint"bignum 远期/乘法 O(n²)/Karatsuba 未做"（v0.5/v0.7/v0.11 交付）·open"x 不支持/encoding 仅 utf-8/f.name 未暴露"（v0.11/v0.12）·嵌套星号目标（v0.7）·f"{x=}"（v0.7）·sys.argv 恒空（v0.12）·注解解析后忽略（v0.12 源码串保留+typing.typed）·match 差异四条（v0.7 补齐）·re 条件组暂不实现（v0.7，技术方案 D10②同步）·asyncio"subprocess/streams 未实现"（v0.10/v0.11）·serialize"v0.6 脚本库"（v0.11 native）·json"实例退化为 str()"（v0.11 改 TypeError+default=）·"无内联缓存 0.1×"（v0.2-0.6 IC 全量）·Tab=8 列（v0.11 改 4 列）·"不支持 raise from"（语法接受、链不保留）·str.format 嵌套规格"透传"（实为抛 ValueError）·套件计数 59→73。

**属实清单（保留，勿再查）**：dict 视图无 mapping/isdisjoint · set`|=`与 bytes`+=`重绑 · yield from send 不透传 · **range 为 native 构造器覆盖**（runtime.cpp:1301 reg_native 后注册覆盖 prim_type——isinstance(x,range) 不可用，type(x) 绕行；其余类型对象均已暴露）· str 大小写 ASCII 语义（'éllo'.upper()→éLLO）· async with/for 不支持 · Task/Future cancel 与 wait_for/shield 无（Handle.cancel 有）· weakref 无 WeakValueDictionary · argparse 无 nargs · pathlib 无 resolve/glob · os 缺 popen/cpu_count/realpath/relpath/normpath/split · sys 缺 setrecursionlimit · 绑定层无 def_property · p.pattern 属性访问返回 bound method（比"方法形"更怪的 quirk）。

相关：[[pyonlua-v012-loadlib]]、[[pyonlua-weakref-p1-closeout]]（同日）、[[pyonlua-plugin-arch-stdlib-roadmap]]（stdlib 快照已过期——以使用说明 §6 修订版为准）。

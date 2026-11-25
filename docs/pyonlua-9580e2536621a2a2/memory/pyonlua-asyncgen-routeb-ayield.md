---
name: pyonlua-asyncgen-routeb-ayield
description: async生成器路线B（新OP_AYIELD）留作以后优化提醒——路线A值打标先行，profiling证实热点才启用
metadata:
  node_type: memory
  type: project
  originSessionId: sess_6c447085-47c9-490b-b020-da3241245860
---

2026-11-22 用户裁定：async 生成器+推导式采**路线A（值打标）**先行——用户 `yield x` 编译为 `yield __agv(x)`（prelude 标记类不导出），`__anext__` 泵协程剥壳/转发，零 VM 改动零新 Op。

**路线B（新 OP_AYIELD 指令）留作以后优化提醒**：语义最干净、免每次用户 yield 一次标记对象分配。启用条件=profiling 证实 `__agv` 分配成为热点；启用时须走 .plc 版本号升级+新 Op 三处同步纪律（枚举/opnames/computed-goto 表，漏表即无声段错误）。

相关：[[pyonlua-fix37-yieldfrom-cancel]]（yield from await 同型重写是路线A的哲学前身）、终局契约=loop.close 扫尾 aclose、无 GC hooks。

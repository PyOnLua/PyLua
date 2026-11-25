---
name: pyonlua-type-system-assessment
description: 类型系统加入难度分层评估（2026-11-21，仅评估未裁定未实施）：①注解保留1-2天(须codegen,PEP563源码串)/②opt-in校验2-3天(纯脚本层零native)/③静态检查器工程级/④注解特化研究级；①②好处与native需求已补
metadata:
  node_type: memory
  type: project
  originSessionId: sess_933ca7e9-fc5a-4862-b038-21b064aafe08
---

**现状**（语言规范.md:44，v0.4 兼容级）：类型注解 `def f(a: int, *args: tuple, **kw: dict) -> T` 解析后**忽略**（不求值/不校验/无 `__annotations__`/无 typing 模块；lambda 无注解同 Python）——目的是带注解 CPython 代码免改可跑。

**加入类型系统的难度分层（2026-11-21 评估）**：
- **①注解保留**（`__annotations__` def 时求值入 dict 或 PEP 563 存源码串）：小，1-2 天（parser 已解析，codegen 补存储）
- **②opt-in 运行时校验**（`@typed` 装饰器式按注解 isinstance 检查参数/返回）：小中，2-3 天，纯脚本层装饰器可实现；native 函数需另建签名表；性能自选不伤默认路径
- **③独立静态检查器**（mypy 式流敏感推断/泛型/Protocol）：大，数周-数月工程级——mypy 本体几十万行，实用子集也是独立项目，与 VM 路线正交
- **④注解驱动编译期特化**（类型窄化喂 codegen）：研究级——与 PEP 659 IC 扩面路线重叠，注解只是次要信息源（运行时 IC 反馈才是主源）

**①②的好处与 native 需求（2026-11-21 追问补充）**：
- **①好处**：框架兼容解锁（dataclasses/pydantic 式/get_type_hints 惯用法可跑）；本仓既有机制注解驱动化（serialize.register 类注册、装饰器按类型分派）；②的信息源；REPL/诊断可查。
- **①native 需求**：**必须动编译器（轻量）、VM 零改动**——注解现在解析后丢弃，脚本层拿不到；最省形态 = **PEP 563 式存源码串**（`FStrPart.expr` 存原文的现成先例，f-string 轮同型手法），`__annotations__` 惰性给字符串映射；无调用协议/语义变化，低危轮次。
- **②好处**：错误左移（调用边界即报，含函数名/参数名/期望/实际——比深处 AttributeError 清晰）；API 边界收紧安全网；opt-in 零默认成本；可与 serialize/threads 跨 VM 传参边界组合。
- **②native 需求**：**首选纯脚本层零 native**（prelude `@typed` 装饰器读 `__annotations__` + wrap 逐参 isinstance）；native 增益仅两场景可选项——(a) 覆盖内建/native 函数（无注解需签名表）、(b) 消热点包装开销（bind_args 内嵌）——opt-in 通常不在超热点，可永远不做。

**Why:** 难度断崖在③；①②是轮次级小活且不与语义冲突；①必须 codegen 侧改、②脚本层即可——两者都不碰调用协议与 GC。
**How to apply:** 推荐组合：①做源码串形态（1-2 天编译器侧）+ ②全脚本层（2-3 天 prelude）；③永久走外部工具路线（本仓注解语法已兼容 CPython，纯 Python 子集代码可直接丢 mypy/pyright 检查——零成本白嫖，勿自建）；④不因注解立项。相关：[[pyonlua-v04-diag-match-stdlib]]（注解兼容交付轮）、[[pyonlua-lua-syntax-candidates]]（同批扩展评估）。

---
name: pyonlua-attr-interception-qa
description: 属性拦截/代理能力面 QA（2026-11-21）：__getattr__
  等读钩子齐，__getattribute__/__setattr__/metaclass 是空白；str+数字 TypeError 无 coercion；闭包迟绑定实测确认
metadata:
  node_type: memory
  type: project
  originSessionId: sess_933ca7e9-fc5a-4862-b038-21b064aafe08
---

用户探测能力面（疑似规划信号），两问的核查结论（2026-11-21）：

**属性拦截/代理现状**（grep runtime.cpp/object.cpp/methods.cpp 核实）：
- **有**：`__getattr__`（缺属性回退拦截——v0.3.5 全吞链 `?.`/`??.` 建在其上）、`__call__`（precall T_INSTANCE 分支）、`__getitem__/__setitem__/__contains__/__len__/__iter__/__next__`、`__eq__/__hash__`/比较族/`__str__/__repr__`、`__enter__/__exit__`、`__match_args__`、`__getstate__/__setstate__`（serialize）、运算符重载（arith 慢路径回退）、`@property`+`@x.setter`（Wrapper a=fget/b=fset）
- **空白**：`__getattribute__`（拦截每一次属性读）与 `__setattr__`（写拦截）→ **审计型/写代理不可做**；metaclass/`__init_subclass__`/Lua 元表式 `__index/__newindex` 链 → **类工厂不可定制**（类创建=native `__create_class__(name, bases, dict)` 无用户可挂钩子；多继承+C3 MRO 有）
- **判定**：读代理/facade 可做（`__getattr__`+`__call__`+`__getitem__` 组合足够）

**str + 数字**：TypeError（`unsupported operand type(s) for +: 'str' and 'int'`），实测与 CPython 一致——无 JS 式隐式 coercion、无 Lua `..` 操作符；`+` 仅 str+str/bytes 族/数值/list/tuple 同族。

**闭包 = 迟绑定（late binding），实测三证**（2026-11-21，与 CPython/Lua 语义一致）：`[lambda: i for i in range(3)]` 全返 2；循环内 `append(lambda: i)` → `[2,2,2]`；定义后改外层变量 `c=20` 闭包可见。机制：upvalue 捕获的是**变量的存储槽**（开放期直指外层栈槽读写同格，外层返回才关闭定格），非定义时刻的值；早绑定写法同 CPython 默认参 `lambda i=i: i`。

**Why:** 能力面空白点（__getattribute__/__setattr__/metaclass）是潜在待办候选；代理可行性判定避免重查。
**How to apply:** 用户提"代理/元类/属性拦截"需求时直接引用本缺口清单；补齐时优先级看与 Python 兼容口径的裁定。相关：[[pyonlua-lua-syntax-candidates]]（同轮能力面探测）、[[pyonlua-v035-swallow]]（__getattr__ 现有用法）。

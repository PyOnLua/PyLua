# PyOnLua / PyLua

**语法像 Python、内核像 Lua 的轻量脚本语言**——Lua 5.5 风格的寄存器虚拟机，承载一套精简的 Python 语义。C++20 实现（`-fno-exceptions -fno-rtti`），单库 + CLI。

> 📖 **[使用说明](docs/使用说明.md)**（构建/CLI/REPL/import/标准库/FAQ）　|　[语言规范](docs/语言规范.md)　|　[实施报告](docs/实施报告.md)　|　[已知问题](docs/已知问题.md)

## 快速开始

```bash
bash build.sh                 # 构建 build/pylua build/pyluac build/tests（需 g++ 15+/clang 15+）

./build/pylua script.pyl      # 运行脚本
./build/pylua -c "print(1+2)" # 内联代码
./build/pylua                 # REPL
./build/pyluac -d script.pyl  # 反汇编字节码
./build/pylua --test-suite tests/suite   # 一致性测试
./build/tests                 # C++ 单元测试
```

## 语言示例

```python
class Shape:
    kind = 'shape'
    def __init__(self, name):
        self.name = name
    def area(self):
        return 0

class Circle(Shape):
    def __init__(self, r):
        self.name = 'circle'
        self.r = r
    def area(self):
        return 3 * self.r * self.r

def fib(n):
    return n if n < 2 else fib(n - 1) + fib(n - 2)

print(Circle(2).area(), fib(25))        # 12 75025
print([x * x for x in range(5)])        # [0, 1, 4, 9, 16]
print(f'{3.14159:.2f} {255:x}')         # 3.14 ff

import json, math
print(json.dumps({'a': [1, None, True]}))  # {"a":[1,null,true]}
print(math.sqrt(16))                       # 4.0

try:
    1 / 0
except ZeroDivisionError as e:
    print('caught:', e)

g = (x * x for x in range(4))
print(sum(g))                             # 14
```

## 架构（详见 [技术方案.md](技术方案.md)）

```
.pyl 源码 → Lexer(缩进敏感) → Parser(递归下降+Pratt) → AST
         → Resolver(LEGB/upvalue 捕获) → CodeGen → 寄存器字节码(Proto)
         → VM：computed-goto 调度循环 + 零开销异常表 + 有栈协程
```

- **值表示**：NaN-Boxing 64 位（int48 / double / 指针 / 单例），±2^47 整数零装箱
- **GC**：三色标记-清除（STW；分代/增量列入后续优化），字符串驻留池
- **指令集**：`op(7) A(8) k(1) B(8) C(8)`，Lua 5.4 同型；约 60 条指令
- **对象模型**：C3 多继承、魔术方法子集、@property/@classmethod/@staticmethod、f-string、推导式、生成器/协程
- **标准库**：math / time / random / sys / os(最小) / json / gc；import 跨文件模块

## 目录

| 路径 | 内容 |
|------|------|
| `src/pyl.h` | 统一内部头（值/指令/对象/GC/VM API） |
| `src/core/` | NaN-Boxing、GC、字符串驻留、容器、repr、数值转换 |
| `src/vm/` | 调度循环、调用协议、协程、异常表 |
| `src/compiler/` | lexer / parser / codegen |
| `src/runtime/` | 内置函数、方法表、prelude、标准库、import |
| `tests/suite/` | 一致性测试（期望输出由 CPython 生成） |
| `benchmarks/` | 基准脚本 |
| `docs/` | 技术方案、编码规范、语言规范、已知问题 |

## 状态（v0.2，2026-11-19）

- 一致性套件 7/7，C++ 单测 120/120，stress GC 全套件通过
- 基准（best-of-3，vs CPython 3.12）：fib(32) **0.64×** · 方法+属性 **0.39×** · 字符串+dict **0.23×** · 纯算术循环 **1.2×（反超）**
- v0.2 新增：GC 压测缺陷修复 + 分代 GC 恢复、GETFIELD/GETGLOBAL 内联缓存、`super()`、`.plc` 字节码序列化（`pyluac -o` / `pylua x.plc`）、生成器 `throw()/close()` GeneratorExit 语义、**C++ 宿主绑定层**（`src/host/pylua_api.h`，pybind11 式）
- 已知限制见 [docs/已知问题.md](docs/已知问题.md)

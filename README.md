# PyOnLua / PyLua

**语法像 Python、内核像 Lua 的轻量脚本语言**——Lua 5.5 风格的寄存器虚拟机，承载一套精简的 Python 语义。C++20 实现（`-fno-exceptions -fno-rtti`），单库 + CLI；第三方依赖：yyjson 0.13.0（json 底座）+ miniz 3.1.2（压缩与 .plz 归档底座）+ libmpdec 2.5.1（decimal 底座，均 vendored SHA256 锁定）。

> 📖 **[使用说明](docs/使用说明.md)**（构建/CLI/REPL/import/标准库/FAQ）　|　[语言规范](docs/语言规范.md)　|　[标准库说明](docs/标准库说明.md)　|　[字节码规范](docs/字节码规范.md)　|　[内存管理](docs/内存管理.md)（GC / pin / 函数重入判定）　|　[实施报告](docs/实施报告.md)　|　[已知问题](docs/已知问题.md)　|　[防再发机制实现计划](docs/防再发机制实现计划.md)

## 快速开始

```bash
bash build.sh                 # 构建 build/pylua build/pyluac build/tests（需 g++ 15+/clang 15+）

./build/pylua script.pyl      # 运行脚本（.py 兼容后缀同可用，同 .pyl 方言）
./build/pylua -c "print(1+2)" # 内联代码
./build/pylua                 # REPL
./build/pyluac -d script.pyl  # 反汇编字节码
./build/pylua --test-suite tests/suite   # 一致性测试
./build/tests                 # C++ 单元测试
bash build.sh asan            # ASan 内存检测档（🔴默认不跑，仅显式要求；须 MSYS2 ucrt64 工具链——见使用说明 §1）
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
    @property
    def diameter(self):
        return 2 * self.r
    def area(self):
        return 3 * self.r * self.r

def fib(n):
    return n if n < 2 else fib(n - 1) + fib(n - 2)

print(Circle(2).area(), Circle(2).diameter)  # 12 4
print([x * x for x in range(5)])             # [0, 1, 4, 9, 16]
print({x % 3 for x in range(6)})             # {0, 1, 2}
print(f'{3.14159:.2f} {255:x}', '%s=%d' % ('x', 42))

a, *rest = [1, 2, 3, 4]                      # 星号解包
nums = [3, 1, 2]
nums[0:2] = [9, 9]                           # 切片赋值

import itertools, functools                  # 脚本标准库
print(sum(itertools.takewhile(lambda x: x < 5, itertools.count())))
print(functools.reduce(lambda a, b: a + b, nums, 0))

with open('demo.txt', 'w') as f:             # 文件 I/O
    f.write('hello\n')
print(open('demo.txt').readline().strip())
import os
os.remove('demo.txt')

try:
    1 / 0
except ZeroDivisionError as e:
    print('caught:', e)

g = (x * x for x in range(4))
print(sum(g))                                # 14
```

## 架构（详见 [技术方案.md](技术方案.md)）

```
.pyl 源码 → Lexer(缩进敏感) → Parser(递归下降+Pratt) → AST
         → Resolver(LEGB/upvalue 捕获) → CodeGen → 寄存器字节码(Proto)
         → VM：computed-goto 调度循环 + 零开销异常表 + 有栈协程
```

- **值表示**：NaN-Boxing 64 位（int48 / double / 指针 / 单例），±2^47 整数零装箱
- **字符串**：`str`（UTF-8，字符级语义）+ `u32str`（UTF-32 码点串，2026-11-24——与 str 文本等价、`len`/索引 O(1)、`u32str(s)`/`str(u)` 互转；见 [使用说明 §9q](docs/使用说明.md)）
- **GC**：三色标记-清除 + 分代（minor/记忆集/OLD 晋升），字符串驻留池；`PYLUA_GC_STRESS=1` 压测模式。**GC 只在安全点发生**（2026-11-24：分配点不是 GC 点；内存不足时零分配直抛预置的 MemoryError 单例）；`gc.disable()/enable()` 关键区禁 GC；哪些内核函数可能跑用户代码由 `tools/reentry_map.py` 按调用图判定，不重入的对外函数带 `// notneedpin` 标记——见 [内存管理](docs/内存管理.md)
- **指令集**：`op(7) A(8) k(1) B(8) C(8)`，Lua 5.4 同型；63 条指令
- **对象模型**：C3 多继承、魔术方法子集（比较全序推导/`__eq__` 反射）、@property/@classmethod/@staticmethod、f-string、四种推导式、生成器/协程、`yield from`、仅关键字参数、星号解包、切片赋值
- **字节码分发**：`pyluac -o` 输出 **XTEA 加密 .plc**（防提取/防篡改；`--plain` 出调试明文）
- **标准库**：math / time / random / sys / os / json / gc / weakref / cProfile / zlib（v0.13，miniz 底座）/ ctypes（v0.15，libffi 底座）/ decimal（libmpdec 底座，`_decimal` 内置原生核心+decimal.pyl 前端）/ csv（`_csv` 内置原生内核+csv.pyl 前端，2026-11-24 重做）/ re·os·random·cProfile（`_re`/`_os`/`_random`/`_cProfile` 内核 + 脚本前端，2026-11-26）+ itertools / functools / collections / argparse / pathlib / logging / socket（同步 TCP）/ datetime / serialize / subprocess / codecs / gzip / zipfile / asyncio（含 TaskGroup）/ threads + 文件 I/O（`open`/`with`/行迭代；`sys.argv`/`stdout`/`stderr` CLI 全通）
- **第三方嵌入（v0.13）**：[嵌入指南](docs/嵌入指南.md)——Engine API（def/def_class/call/call_async + `Value` 透传与 `hold` 持久根）；`./build.sh` 一键产 `build/embed-kit/`（静态库 + 动态库 + 头件包），干净目录单命令编译链接
- **.plz 单文件分发（v0.13）**：zip 归档当 sys.path 库路径——源码 `.pyl`/`.py` / 藏源 `.plc` / 原生 `.pil` / 数据共容一档（`import` 多轮探测，源码恒先于字节码；超越 CPython zipimport——其 zip 内 `.pyd` 不可导）

## 目录

| 路径 | 内容 |
|------|------|
| `src/pyl.h` | 统一内部头（值/指令/对象/GC/VM API） |
| `src/core/` | NaN-Boxing、GC、字符串驻留、容器、repr、数值转换 |
| `src/vm/` | 调度循环、调用协议、协程、异常表 |
| `src/compiler/` | lexer / parser / codegen |
| `src/runtime/` | 内置函数、方法表、prelude 装载机制、native 标准库、import |
| `stdlib/` | **脚本标准库源头（v0.15，每模块一个 .pyl + _prelude.pyl）**——构建拷入 build/Lib 随可执行发现；内嵌须显式 `./build.sh <mode> embed`（tools/embed_stdlib.py） |
| `tests/suite/` | 一致性测试（期望输出由 CPython 生成） |
| `benchmarks/` | 基准脚本 |
| `docs/` | 技术方案、编码规范、语言规范、已知问题 |

## 状态（v0.9，2026-11-20）

- 一致性套件 **133/133**（常态 + stress 双档；多数期望输出由 CPython 生成或对拍——277-279 为 zlib/gzip/zipfile 对拍，280 为 .plz 导入特有口径手冻，286-296 为 2026-11-21 审核修复轮，324-325 为 2026-11-24 u32str 轮，326-328 为 2026-11-24 base64 / csv / gc.disable 轮，329-330 为 2026-11-25 线程 OOM 轮手冻，331-333 为 2026-11-25 保活表轮），C++ 单测 381/381（2026-11-25 现值）
- v0.9 新增：**async socket 底座**（路径 A：Windows=**IOCP** / Linux,Android=epoll / macOS,iOS,BSD=kqueue；`asyncio.open_connection/sock_recv/sock_sendall/sock_accept/start_server`——独立与内嵌同源，无需宿主提供）
- v0.3.6 新增：**管道操作符 `|>`**（`x |> f(args)` ⟺ `f(x, args...)`，流式数据清洗，PyLua 扩展）
- v0.3.5 新增：**全吞可选链 `??.`**（缺键/缺属性亦得 None，吞窗口只在查找步）、**可选调用 `f?.(args)`**、`getattr` 三参标准形式
- v0.3.4 新增：**空值安全操作符**（`?.` 可选链三形态 + `??` 空值合并，PyLua 扩展）
- v0.3.3 新增：**dict 动态视图**（keys/values/items 随源变动、集合运算）、with 语义对齐 CPython（逐管理器嵌套抑制、`__exit__` 三参、修复体内跳转不调用 exit）
- v0.3.2 新增：re 四项补全——**反向引用/命名组/前后顾/内联标志**（对拍 CPython 3.12 全一致）
- v0.3.1 新增：**re 正则模块**（自研回溯引擎，输出与 CPython 逐行对拍一致）、CALL 点单态 IC + bind_args 快路径（fib +5%）
- v0.3 新增：**M6 加密字节码**（.plc v3，XTEA + 盐 + 防篡改）、仅关键字参数、星号解包、`yield from`、切片赋值/删除、`str %`、比较 dunder 补全、点分导入与 `import *`、itertools/functools/collections、宿主 `try_call`
- v0.2.2 新增：`open()` 文件 I/O、set/frozenset、str 方法批（23 个）、脚本级装饰器（`@property`/`@classmethod`/`@staticmethod`）
- v0.2.1：全量代码审核，修复 26 项缺陷（NaN-boxing 根缺陷、with 异常路径、跨协程 upvalue 等）
- v0.2：分代 GC 恢复、内联缓存、`super()`、`.plc` 序列化、生成器完整语义、C++ 宿主绑定层（`src/host/pylua_api.h`）
- 已知限制见 [docs/已知问题.md](docs/已知问题.md)

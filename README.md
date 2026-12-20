# PyOnLua / PyLua

**语法像 Python、内核像 Lua 的轻量脚本语言**——以 Lua 5.4/5.5 风格的寄存器虚拟机承载精简的 Python 3 语义。C++20 实现（核心 `-fno-exceptions -fno-rtti`），当前版本 `0.14.0`。

**注意：这是个AI项目！！！**

- **内嵌三方依赖**（vendored SHA256 锁定）：`yyjson 0.13.0`（json）、`miniz 3.1.2`（zlib / `.plz` 归档）、`libmpdec 2.5.1`（decimal）、`libffi 3.4.8`（外置 `_ctypes.pil`）、`expat 2.x`（外置 `pyexpat.pil`，来源 CPython 3.15.2）；可选 `mimalloc 3.7.2`（全进程分配器覆盖，需显式开启）。`_ssl.pil` 在运行期动态加载 **OpenSSL 3.x**（Windows 运行库置于 `tools/openssl-win-3.5/`，构建时按架构复制到 `build/Lib/`）；`_mariadb.pil` / `_psycopg.pil` / `_sqlite3.pil` 同样在运行期动态加载 **MariaDB Connector/C** / **libpq** / **系统 SQLite**（Windows 运行库分别置于 `tools/mariadb-win/`、`tools/postgresql-win/`）。

> **[使用说明](docs/使用说明.md)** · [语言规范](docs/语言规范.md) · [标准库说明](docs/标准库说明.md) · [字节码规范](docs/字节码规范.md) · [内存管理](docs/内存管理.md) · [编码规范](docs/编码规范.md) · [嵌入指南](docs/嵌入指南.md) · [插件开发](docs/插件开发.md) · [已知问题](docs/已知问题.md)

## 快速开始

```bash
./build.sh                            # 发布构建（-O2）：pylua / pyluac / tests / embed-kit / _ctypes.pil
./build.sh check                      # 静态门禁（trav_check / ptr_hygiene / 对照 / env 转码）

./build/pylua script.pyl              # 运行脚本（兼容 .py 后缀）
./build/pylua -c "print(1 + 2)"       # 内联执行
./build/pylua                         # 交互式 REPL
./build/pyluac -d script.pyl          # 反汇编字节码
./build/pylua --test-suite tests/suite  # 一致性测试套件
./build/tests                         # C++ 内核单元测试
```

可选构建档位：`debug`、`apicheck`、`trace`；附加第二参数 `embed` 可生成内嵌标准库构建；`release` 默认启用全进程分配器覆盖 mimalloc 3.7.2（`MIMALLOC=0 ./build.sh release` 关闭，其它档位默认关闭、`MIMALLOC=1` 可显式开启；链接覆盖库后 malloc/free 与 C++ new/delete 全走 mimalloc）。外置 `.pil` 插件默认**增量生成**（已存在即跳过）；需要重生成时用 `PIL=all ./build.sh ...`，或只点名子集 `PIL=_ctypes,testext ./build.sh ...`（改了 `src/ext/` 或 ABI 头后必须点名，详见[使用说明](docs/使用说明.md#1-构建与档位)）。

## 语言示例

```python
class Circle:
    def __init__(self, r: float):
        self.r = r
    @property
    def area(self) -> float:
        return 3.14159 * self.r * self.r

def describe(shape):
    match shape:
        case Circle(r=0):
            return "point"
        case Circle(r=r) if r > 0:
            return f"Circle(area={shape.area:.2f})"
        case _:
            return "unknown"

user = {"profile": {"name": "PyLua"}}
name = user?.["profile"]?.["name"] ?? "guest"
print(name |> (lambda s: s.upper()), describe(Circle(2)))
```

## 核心架构

```
.pyl/.py 源码 → Lexer(缩进敏感) → Parser(递归下降+Pratt) → AST
              → Resolver(LEGB/闭包) → CodeGen → Proto(85 条 32 位寄存器指令)
              → VM：computed-goto 调度循环 + 内联缓存 + 零开销异常表 + 有栈协程
```

- **值表示**：64 位 NaN-Boxing（`double` / 堆指针 / `int48` / 单例），±2⁴⁷ 整数零装箱；超界自动升级 `bigint`。
- **字符串**：`str`（内部 UTF-8，字符级语义）与 `u32str`（UTF-32 码点串，O(1) 索引且与 `str` 文本/哈希等价）。
- **垃圾回收**：唯一收集器 `pyl::mm::Heap`（`src/mm`）——可移动 Immix 年轻代 + 非移动老年代、三色标记 + **增量 major 分步推进与增量清扫**、记忆集与 OLD 晋升、字符串驻留回收；**精确根 + 显式 safepoint**（回边 poll/`pyl_gc_poll`/`gc.collect()`；分配默认不入根，OOM 零分配直抛预置 `MemoryError`），native 用 `RootScope`/`PinGuard`/`Rooted<T>`，见[内存管理](docs/内存管理.md)与[精确根与safepoint](docs/精确根与safepoint.md)。
- **指令集与分发**：`op(7)+A(8)+k(1)+B(8)+C(8)`，共 **87 条指令**；支持尾调用优化、`pyluac -o` 输出 `.plc`（v18 明文 / v19 XTEA 加密）以及 `.plz` 归档单文件分发（源码 / `.plc` / `.pil` / 数据共容）。
- **对象与语法**：C3 多继承、`metaclass`、魔术方法、`@property`/`@classmethod`/`@staticmethod`、PEP 649 惰性注解、PEP 695 类型参数与类型别名、f-string、`match`/`case`、`async`/`await`（无栈事件循环 + 内置 IOCP/epoll/kqueue 异步 I/O）、多 VM 线程（`threads`）、`executor` 常驻 worker 任务执行器与通用 `greenthread.Future`（fiber 协作等待/回调/取消/asyncio await）、进程内零拷贝共享区（`thread_shared`：Buffer/Array/无锁 MPMC Queue/SharedMap + memoryview/原子与锁内数值操作）、以及空安全（`?.`/`??.`/`??`）与管道（`|>`）语法扩展。
- **标准库**：三层架构——原生模块/内核（`math` `time` `sys` `json` `gc` `serialize` `weakref` `zlib` `array` 及 `_os` `_re` `_random` `_decimal` `_base64` `_csv` `_locale` `_cProfile` `_functools` `_collections`）、`stdlib/` 懒载脚本模块（顶层模块 + `_prelude.pyl` + `email/html/http/urllib/xml/db/debugger` 包；数据库有 `sqlite3`、`dbapi`、对齐 PyPI 包 `mariadb` 接口的 `mariadb` 驱动，以及原生低层 `_psycopg`）、外置扩展插件 `_ctypes`/`_socket`/`_ssl`/`pyexpat`/`_sqlite3`/`_mariadb`/`_psycopg`/`_complex`/`_hashlib`/`_aes_gcm_siv`（均为 `.pil`，按需运行期加载）。
- **宿主嵌入与扩展**：`src/host/pylua_api.h` 提供 C++20 `pylua::Engine`（`def`/`def_class`/`try_call`/`call_async`/`hold`），`./build.sh` 自动产出 `build/embed-kit/`；二进制扩展插件走纯 C99 `pyl_ApiV1` ABI v9（`src/host/pylua_ext.h`，70 槽；`pyl_value` 为“立即数或句柄”，句柄即 GC 根，跨调用保存用 `handle_retain_slot`/`handle_release`；v7 的 `roots_*` 已删除，旧 .pil 须按 v9 头重编）。

## 仓库目录

| 路径 | 内容 |
|---|---|
| `src/pyl.h` | 统一内部头（NaN-Box Value、87 条指令、堆对象、GC façade、守卫与 VM API） |
| `src/mm/` | 内存管理内核：`Heap` 唯一收集器（Immix 年轻代 + 非移动老年代 + 三色 + 增量 major）、`SlotVisitor`、分配器 |
| `src/core/` | GC 引擎 façade（类型注册表/根枚举/uid 侧表/payload 池）、对象核心、字符串/`u32str`、`bigint`、`decimal`、编解码、序列化、异步 I/O、`.plz`/`.pil` 加载 |
| `src/vm/` | 调度循环（computed-goto / switch）、调用栈、协程、异常表 |
| `src/compiler/` | Lexer / Parser / CodeGen / `.plc` 序列化（v18/v19） |
| `src/runtime/` | 内置函数、类型方法表、bootstrap 装载、原生标准库模块、import |
| `src/host/` | C++20 宿主嵌入 API（`pylua_api.h`）与 `.pil` 插件 C ABI（`pylua_ext.h`） |
| `src/ext/ctypes/` | `_ctypes.pil` 插件源码（libffi 3.4.8） |
| `stdlib/` | 脚本标准库唯一源头（顶层模块 + `_prelude.pyl` + `email/html/http/urllib/xml` 镜像包 + `db/debugger` 扩展包） |
| `cli/` | `pylua`（运行/REPL/测试驱动）与 `pyluac`（编译/反汇编） |
| `tests/` | C++ 单元测试（`test_all.cpp` + 回归脚本 `regress_cases.inc`）、`.pyl` 一致性测试套件（`tests/suite/`，带 `.out` 的是用例、无 `.out` 的是辅助模块）、插件与构造测试 |
| `examples/` | C++ 宿主嵌入示例与 `.pil` 插件/`setuptools` 示例 |
| `benchmarks/` | 语言与运行时基准脚本 |
| `tools/` | 静态门禁（`trav_check.py` / `check_ptr_hygiene.py` / `reentry_map.py`）、对照与表生成工具 |
| `docs/` | 技术规范、使用说明、内存管理、语言/字节码/编码规范、嵌入与插件指南 |

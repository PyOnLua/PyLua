# PyOnLua / PyLua

> **请注意：这是个AI项目！！！**，代码99%以上由多个AI生成+人工监察修改，包括但不限于Google Gemini Neon、DeepSeek-4.1-Flash、GLM5.3/5.4等。基本是Neon做架构设计及解决难题、deepseek/glm做主力编码。（主要是用不起费用，时间大概一个月多点，AI费用应该未超过$100。）

## 核心特性

- **python脚本语言，完全从头实现的新内核**。尽量实现脚本语言级兼容，未调用python二进制接口的py文件，基本可以直接运行。内核采用基于寄存器的虚拟机，gc内存分配/回收，不采用引用计数及GIL锁。
- **单线程vm模式**。一个线程运行一个/多个vm虚拟机 ，vm实例之间相互隔离。提供多线程功能支持，线程/vm之间通过serialize序列化（通用类型）或thread_shared支持的数据类型，实现数据交互。**优势**是多个vm不会有统一的**stw**，而且vm及gc实现都要简化很多。**劣势**是启动新线程要创建vm，启动性能上受影响，线程间通讯也慢一些，可以通过池化多个工作线程解决。
- **可移动式分代GC**。新生代对象可移动/清理，老年代采用增量三色标记 + 增量清扫。提供gc.collect()主动清理。可移动式gc要注意指针的使用避免悬垂。gc参数可配置，也可运行时调整。
- **Fiber纤程底层实现**。一个线程可以并行运行很多个fiber线程，以及通过fiber event传递事件等。通过提供的封装类，主线程可以调用自身以及其它工作线程上fiber函数及取得结果。[纤程_语法糖_设计及使用文档](docs/纤程_语法糖_设计及使用文档.md) 、[多线程_语法糖_设计及使用文档](docs/多线程_语法糖_设计及使用文档.md)、[spawn fn语法 #7.5 语言层软关键字语法糖](docs/纤程_语法糖_设计及使用文档.md)、[跨线程执行 #示例 5.5 多纤程派发](docs/多线程_语法糖_设计及使用文档.md)
- **simd/jit的性能优化**。支持基本的SIMD向量计算（区分不同cpu）。大量功能采用了JIT技术做优化。python本身的性能经过诸多技术大佬的优化，在相同的动态语言规范下，基本上已经达到了性能极致。本项目通过功能取舍，采用simd/jit技术，基本上将性能提高到了python3.15.2同水平（见性能测试比较）。
- **asyncio异步支持**。基于fiber技术，同时支持`async def`（无栈协程）、`fiber.Fiber` / `GreenThread`（栈式纤程）。
- **内置缓存注解**。见 [缓存注解使用说明](docs/缓存注解使用说明.md)，@Cacheable / @CachePut / @CacheEvict 实现函数级结果缓存/清理。
- **内置调试功能及性能监测**。`sys.monitoring` 事件层与 Frame/Code 内省、非交互式调试器 bdb、交互式调试器 pdb 与采样剖析 cProfile。
- **表达式语法扩展**。海象赋值`:=`、空安全操作符`?./?.()/??./??`、管道操作符`|>`、显式延迟默认参数 `=>`（PEP 671 风格：缺参调用时求值，可变容器/对象每次新建不共享；`=` 保持与 CPython 一致的兼容语义）。
- **str字符串**。utf-8编码格式，\0结尾。~~u32str字符串（已删除，因空间大导致效率低，性能达不到预期）~~。内置常用CJK字符集。

## 概述

**语法像 Python、内核像 Lua 的轻量高性能脚本语言**——以 Lua 5.4/5.5 风格的寄存器虚拟机承载精简的 Python 3 语义。C++20 实现，当前版本 `0.14.0`。

- **内嵌三方依赖**（vendored，SHA256 锁定）：`yyjson 0.13.0`（JSON）、`miniz 3.1.2`（zlib / `.plz` 归档）、`libmpdec 2.5.1`（decimal）、`libffi 3.4.8`（`_ctypes.pil`）、`expat`（`pyexpat.pil`，源自 CPython 3.15.2）、`hashlib` 算法底座、`aes-gcm-siv 1.6.0`、`hiredis 1.5.1`；可选全进程分配器覆盖 `mimalloc 3.7.2`（见构建档位）。

- **运行期动态加载的运行库**：`_ssl.pil` 加载 OpenSSL 3.x；`_mariadb.pil` / `_psycopg.pil` / `_mysqlclient.pil` / `_sqlite3.pil` 分别加载 MariaDB Connector/C、libpq、MySQL 客户端库与系统 SQLite（Windows 运行库置于 `tools/`，构建时按架构复制到 `build/Lib/`）。

  

> **文档**：[**文档总索引**](docs/README.md)、[**子模块文档索引**](docs/子模块/README.md)。
>
> · [使用说明](docs/使用说明.md) · [语言规范](docs/语言规范.md) · [标准库说明](docs/标准库说明.md) · [子模块文档索引](docs/子模块/README.md) · [字节码规范](docs/字节码规范.md) · [GC内存管理机制](docs/GC内存管理机制.md) · [mimalloc 使用说明](docs/子模块/mimalloc使用说明.md) · [编码规范](docs/编码规范.md) · [嵌入指南](docs/嵌入指南.md) · [插件开发](docs/插件开发.md) · [内置调试功能支持](docs/内置调试功能支持.md) · [线程共享数据结构](docs/线程共享数据结构.md) · [Fiber 用户态纤程使用示例](docs/Fiber_用户态纤程_使用示例.md) · [PostgreSQL/psycopg3 驱动](docs/子模块/PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md) · [已知问题](docs/已知问题.md) · [性能对比](docs/性能对比_CPython3.15.2_2026-12-28.md)

## 快速开始

```bash
./build.sh                            # 发布构建（-O2，默认启用 mimalloc）
./build.sh debug                      # 调试构建（-O0 -g）
./build.sh apicheck                   # 栈协议 / 根栈 / GC 不变式断言档
./build.sh check                      # 静态门禁（见下方“质量与门禁”）

./build/pylua script.pyl              # 运行脚本（兼容 .py 后缀与 .plc 字节码）
./build/pylua -c "print(1 + 2)"       # 内联执行
./build/pylua                         # 交互式 REPL
./build/pylua --pdb script.pyl        # 在脚本首行进入调试器
./build/pyluac -d script.pyl          # 反汇编字节码
./build/pyluac -o out.plc script.pyl  # 编译加密 .plc（v29）
./build/pylua --test-suite tests/suite  # 一致性测试套件
./build/tests                         # C++ 内核单元测试
```

### LLVM / llvm-mingw 编译环境

- **Windows（推荐）**：使用 `llvm-mingw` UCRT Clang（验证版本 `llvm-mingw-20261215-ucrt-x86_64`，默认路径 `/d/Tools/llvm-mingw-20261215-ucrt-x86_64`），在 Git Bash / MSYS2 中执行 `build.sh`；除 Bash 外还需 `find`、`sha256sum`、`grep`、`sort` 等 POSIX 工具（Git Bash 自带）。
- **自动接入**：`build.sh` 在 `PATH` 中找不到 `clang++` 且 `$LLVM_MINGW_HOME/bin` 存在时，会自动把该目录前置到 `PATH`（存在 `cygpath` 时先做路径转换）。
- **工具链变量**：默认 `CXX=clang++`、`CC=clang`、`AR=llvm-ar`（找不到 `llvm-ar` 时回退 `ar`）；可显式覆盖：

```bash
# 指定 llvm-mingw 根目录（Git Bash 路径）
LLVM_MINGW_HOME=/d/Tools/llvm-mingw-20261215-ucrt-x86_64 ./build.sh release
# 或 PATH 中已有 LLVM 工具时直接指定
CXX=clang++ CC=clang AR=llvm-ar ./build.sh release
```

- **Linux / macOS**：安装 Clang 15+（或 GCC 12+）及 `llvm-ar`，同样用 `CXX=clang++ CC=clang AR=llvm-ar ./build.sh release`；POSIX 下使用系统 OpenSSL/libsqlite3/libmariadb/libpq。
- **注意**：不支持 MSVC 构建内核/CLI/库；`CXX` 为 Clang 时 `build.sh` 会清除 `C_INCLUDE_PATH`、`CPLUS_INCLUDE_PATH`、`CPATH`、`LIBRARY_PATH` 以免误收外部头/库路径，且不读取外部 `CXXFLAGS`/`CFLAGS`；`embed` 构建与 `check` 静态门禁需要 Python 3。完整依赖、平台库与 `.pil` 插件说明见 [build.sh 编译环境依赖、命令参数和使用说明](docs/build.sh编译环境依赖、命令参数和使用说明.md)。

构建档位可选 `release`、`debug`、`apicheck`、`trace`、`check`、`mm`、`mm-apicheck`；附加第二参数 `embed` 生成内嵌标准库构建。外置 `.pil` 插件默认**增量生成**（已存在即跳过），需要重生成时使用 `PIL=all ./build.sh ...`，或只点名子集 `PIL=_ctypes,testext ./build.sh ...`（修改 `src/ext/` 或 ABI 头后必须点名）。`MIMALLOC=0/1` 可覆盖默认分配器开关。详见[使用说明](docs/使用说明.md#1-构建与档位)。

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
.pyl/.py 源码 → Lexer(缩进敏感) → Parser(递归下降 + Pratt) → AST
              → Resolver(LEGB / 闭包 upvalue) → CodeGen → Proto(111 条 32 位寄存器指令)
              → VM：computed-goto / switch 调度 + 内联缓存 + 零开销异常表
              → Fiber / GreenThread 协作调度 + 无栈 asyncio
```

- **值表示**：64 位 NaN-Boxing（`double` / 堆指针 / `int48` / 单例），±2⁴⁷ 整数零装箱；超界自动升级为堆 `Int64` / `bigint`（base 10⁹ 肢 + Karatsuba 大乘）。
- **对象模型**：8 字节 `GCObject` 头（`tt / flags / marked / size`），16 字节对齐；`Instance` 采用 Shape 槽数组 + 单向物化回退 `Dict`；`List` 小容量内联、`Dict` 紧凑条目区 + 开放寻址索引；`str` 内部 UTF-8、字符级语义，支持可选码点位置侧表（`_enable_side_table`）。
- **内存管理**：唯一收集器 `pyl::mm::Heap`（`src/mm`）——可移动 Immix 年轻代 + 非移动老年代、三色标记、增量 major 分步标记与增量清扫、记忆集与 OLD 晋升、字符串驻留回收；**精确根 + 显式 safepoint**（回边 poll / `pyl_gc_poll` / `gc.collect()`，分配默认不入根）。native 使用 `RootScope` / `Root<T>` / `Handle<T>` / `LocalPin`，见[GC内存管理机制](docs/GC内存管理机制.md)与[悬垂指针，契约层约束](docs/悬垂指针，契约层约束.md)。
- **异常与执行**：内核统一 C++ 异常收口（`PylThrown` / `pyl_land_recover`），无 setjmp/longjmp；每个 OS 线程持有独立 VM 与原生 Fiber/GreenThread 协作调度器（优先级/aging、协作抢占、Timer、WaitQueue、外部事件唤醒），脚本层以 `greenthread` 提供 Fiber 协作原语与通用 `Future`。
- **指令集与分发**：`op(7)+A(8)+k(1)+B(8)+C(8)`，共 **111 条操作码**（含运行时 quickening 特化变体与窥孔常量变体）；支持尾调用优化、常量运算融合、切片专用指令；`pyluac -o` 输出 `.plc`（v28 明文 / v29 XTEA 加密）以及 `.plz` 归档单文件分发（源码 / `.plc` / `.pil` / 数据共容）。
- **并发与任务**：`asyncio` 无栈 `async`/`await`（内置 IOCP / epoll / kqueue / select 与 `aio_watch` 桥）；`threads` 每线程独立 VM + `Channel`；`thread_shared` 进程内零拷贝共享区（Buffer / Array / 无锁 MPMC Queue / SharedMap + 线程级同步原语）；`greenthread` Fiber 调度器 + 通用 `greenthread.Future` / `WaitSet` / `delay` / Channel Future 与 Fiber I/O 就绪等待；`executor` 常驻 worker 线程池 / 本线程 Fiber 任务执行器；`blocking` 原生阻塞任务经 FiberEvent / AioWake 唤醒 Future（零轮询）。
- **对象与语法**：C3 多继承、`metaclass`、魔术方法、描述符协议、`@property` / `@classmethod` / `@staticmethod`、PEP 649 惰性注解、PEP 695 类型参数与类型别名、f-string、`match`/`case`、空安全（`?.` / `??.` / `??`）、管道（`|>`）与显式延迟默认参数（`=>`）语法扩展。
- **SIMD 与 JIT**：`src/simd` 提供跨架构向量基础层（x86-64 SSE2/AVX2/AVX-512、AArch64 NEON/SVE/SVE2、标量回退），用于 UTF-8、字符串/字节查找、哈希、GC 批量扫描与空位图检测；`src/jit` + `src/vm/vm_jit.cpp` 提供单循环模板 JIT（当前以 int48 快路径为主，监控/剖析/APICHECK 下不进入，`PYLUA_JIT=0/1` 可覆盖；ARM64 后端尚未接入验证）。
- **标准库**：三层架构——原生模块/内核（`math` `sys` `gc` `serialize` `weakref` `zlib` `array`、`_json` / `_re` / `_os` / `_time` 等）、`stdlib/` 懒载脚本模块（顶层模块 + `_prelude.pyl` + `email`/`html`/`http`/`urllib`/`xml`/`db`/`debugger`/`redis` 包；`asyncio`、`threads`、`thread_shared`、`executor`、`greenthread` 等）、外置 `.pil` 扩展（`_ctypes` / `_socket` / `_ssl` / `_complex` / `_hashlib` / `_aes_gcm_siv` / `pyexpat` / `_sqlite3` / `_mariadb` / `_mysqlclient` / `_psycopg` / `_redis` / `_base64` / `_csv`，按需运行期加载）。
- **宿主嵌入与扩展**：`src/host/pylua_api.h` 提供 C++20 `pylua::Engine`（`def` / `def_class` / `try_call` / `call_async` / `hold`），`./build.sh` 自动产出 `build/embed-kit/`；二进制扩展插件走纯 C99 `pyl_ApiV1` **ABI v13**（`src/host/pylua_ext.h`，96 个函数槽 + 24 个 `pyl_obj_hooks` 协议钩子；`PYL_ABI_MIN_VERSION == PYL_ABI_VERSION == 13`，旧版 `.pil` 不兼容、必须按 v13 头重编）；`pyl_value` 为“立即数或句柄”，句柄即 GC 根（引用计数 + 17-bit 代际 + 30-bit 槽号，跨调用保存使用 `handle_retain` / `handle_retain_slot` / `handle_release`），`src/host/pylua_ext.hpp` 提供 `TempScope`/`PermHandle`/`DictCursor`/`BufferView`/`SharedView`/`blocking_call`/`ext_entry` 等 C++20 RAII 助手。

## 仓库目录

| 路径 | 内容 |
|---|---|
| `src/pyl.h` | 统一内部头（NaN-Box `Value`、111 条指令、堆对象、GC façade、Fiber/VM API、版本号） |
| `src/mm/` | 内存管理内核：`Heap` 唯一收集器（Immix 年轻代 + 非移动老年代 + 三色 + 增量 major）、`SlotVisitor`、分配器 |
| `src/core/` | GC 引擎 façade（类型注册表/根枚举/uid 侧表/payload 块入口）、对象核心、字符串、`bigint`、decimal、编解码、序列化、异步 I/O、Fiber 事件/线程共享区、`.plz` / `.pil` 加载 |
| `src/vm/` | 调度循环（computed-goto / switch）、调用栈、Fiber/协程上下文、异常处理、JIT 桥接 |
| `src/compiler/` | Lexer / Parser / Resolver / CodeGen / `.plc` 序列化（v28/v29） |
| `src/runtime/` | 内置函数、类型方法表、bootstrap 装载、原生标准库模块（`fiber` / `_thread_shared` / `_fiber_executor` / `_cachestore` 等）、`import`、调试事件层（`monitoring`） |
| `src/host/` | C++20 宿主嵌入 API（`pylua_api.h`）与 `.pil` 插件 C ABI（`pylua_ext.h` / `pylua_ext.hpp`） |
| `src/ext/` | 外置 `.pil` 插件源码（ctypes / socket / ssl / complex / hashlib / aes_gcm_siv / base64 / csv / expat / sqlite3 / mariadb / mysqlclient / psycopg / redis 等）与 mimalloc 覆盖适配 |
| `src/simd/` | 跨架构 SIMD 基础层（UTF-8 / 字节查找 / 哈希 / GC 批量扫描等原语） |
| `src/jit/` | 轻量 SSA IR、优化、寄存器分配与 x86-64 / ARM64 后端（实验性） |
| `stdlib/` | 脚本标准库唯一源头（顶层模块 + `_prelude.pyl` + `email`/`html`/`http`/`urllib`/`xml`/`db`/`debugger`/`redis` 等包） |
| `cli/` | `pylua`（运行/REPL/测试驱动）与 `pyluac`（编译/反汇编） |
| `tests/` | C++ 单元测试（`test_all.cpp` + 回归脚本 `regress_cases.inc`）、`.pyl` 一致性测试套件（`tests/suite/`：带 `.out` 是用例、无 `.out` 是辅助模块）、插件与构造测试 |
| `examples/` | C++ 宿主嵌入示例与 `.pil` 插件 / `setuptools` 示例 |
| `benchmarks/` | 语言与运行时基准脚本（含对比 CPython 的脚本与数据） |
| `tools/` | 静态门禁与对照工具（`trav_check.py` / `pin_check.py` / `reentry_ptr_check.py` / `safepoint_check.py` / `check_ptr_hygiene.py` / `r16_r17_controls.py` / `r26_barrier_controls.py`）、并行 suite 脚本与表生成工具 |
| `docs/` | 技术规范、使用说明、架构/GC/并发/调试专题、嵌入与插件指南、性能对比与子模块文档（总索引 `docs/README.md`，子模块索引 `docs/子模块/README.md`） |

## 质量与门禁

- **一致性套件**：`tests/suite/` 中约 **809** 个带 `.out` 的用例（连同辅助模块共 1600+ 文件），`./build/pylua --test-suite tests/suite` 运行；也可用 `tools/run_suite_parallel.sh` / `run_suite_180.py` 并行执行。
- **C++ 内核测试**：`./build/tests`（`tests/test_all.cpp` + `regress_cases.inc`）。
- **静态门禁**：`./build.sh check` 依次运行 `trav_check`、`pin_check`、`reentry_ptr_check`、`safepoint_check`、`check_ptr_hygiene`、`r16_r17_controls`、`r26_barrier_controls` 与环境变量中文转码检查。
- **运行期调试开关**（见[GC配置](docs/GC配置.md)与[GC内存管理机制](docs/GC内存管理机制.md)）：`PYLUA_GC_STRESS`、`PYLUA_GC_STRESS_MINOR`、对象毒化与守卫开关、`PYLUA_CRASH_DUMP` 小型转储等。

## 已知边界

- 不追求 100% CPython 兼容：以主要接口与常用语义对齐为目标，差异集中记录在[已知问题](docs/已知问题.md)，模块能力与限制见[子模块文档索引](docs/子模块/README.md)。
- 不实现 GIL / 共享堆多线程（每线程独立 VM，跨线程走 `threads`/`thread_shared`）；不实现 `__del__` 复活、`sys._getframe` 栈帧篡改；不做 CPython `.pyc` 兼容；无 JIT 全面启用承诺（当前为可选实验特性）。

## 记录

- 2027-01-01 使用语法分析，精确判断各函数是否重入，对代码中的挂根做了清理
- 2027-01-02 新增显式延迟默认参数 `=>`（PEP 671 风格）与只读 `<late-default>`（`inspect.LATE_DEFAULT`）占位单例；`=` 保持 CPython 定义期求值兼容

## 感想

- **梦想实现**。me是从Python1.5版本开始使用，然后是2、3版本。书籍《Python 源码剖析》都买了两本，可以说这个项目是圆梦想而为之。AI的发展终于给了这样一个途径，否则这辈子都不可能手搓一个python这么大体量的语言。2026/12/28为止的代码统计：c++代码17万行+，pyl脚本11万行+，文档doc4万行+。虽然用AI，但是这段时间盯着它改代码，从中学到的知识比过去一两年都多。开始只是想做个简单的虚拟机+脚本，做的过程中反复推翻架构重做。虚拟机如何执行OP代码、如何做执行期优化、GC内存如何高效回收管理、脚本语言为何如此设计、SIMD/JIT等一听就高大上的功能如何落地......。
- **AI智能**。ai的发展真是一日千里，感觉今年的某些时候，已是跨越了某个技术奇点。而我用的还只是二三流的大模型。国内的大模型，在算力充裕的时间（很大的智力差异，不够时极其弱智），解决具体问题也挺厉害的。有时的指针隐蔽异常问题，代码分析不出、测试用例能引发但检查不出原因，最后ai开启了二进制debug模式追踪，从某个八竿子打不着的地方找到了问题所在。这仅是一年的变化。拥抱新时代吧 :-)

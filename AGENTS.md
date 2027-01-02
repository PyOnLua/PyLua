# AGENTS.md — PyOnLua / PyLua 工程协作指南

本文件为在本仓库工作的 AI 编码代理与工程师提供项目结构、构建/测试命令及不可违背的内存/GC/ABI 约束。

---

## 1. 项目概览与核心架构

**PyOnLua (PyLua)** 是以 Lua 风格寄存器虚拟机承载精简 Python 3 语义的高性能脚本语言与嵌入式运行时（C++20 实现，当前版本 `0.14.0`）。

- **版本与兼容性定位**：当前为**开发版本，零前后兼容要求**（字节码格式、内部数据结构、宿主/插件 ABI 均可按需直接演进，无需保留历史兼容层）。

- **编译模型**：C++20（`-std=c++20 -fexceptions -fno-rtti`），无 `setjmp`/`longjmp`。内部错误通过 `ErrorState.pending` + `throw PylThrown{}` 传播，在 `pylV_execute` / `pyl_pcall` / ABI 边界统一 `catch` 收口并调用 `pyl_land_recover` 恢复状态；协程 `yield` 通过 `ExecOutcome` 返回。
- **值表示**：64 位 NaN-Boxing（`double` / 堆指针 / `int48` / 单例）；超 ±2⁴⁷ 整数自动升级为堆 `Int64` / `bigint`（Karatsuba）。
- **内存管理（`pyl::mm::Heap`）**：可移动 Immix 年轻代 + 非移动老年代（三色标记、增量 major 分步标记与增量清扫、精确根 + 显式 safepoint + 保守 C 栈扫描）。
- **并发与异步**：每 OS 线程独立 `VM`（无全局 STW/GIL），支持 `Channel`、`thread_shared` 零拷贝共享区、stackful `Fiber` / `GreenThread` 调度器与 stackless `async`/`await`（`asyncio`）。
- **性能层**：`src/simd`（SSE2 / AVX2 / AVX-512 / NEON / SVE / 标量回退）+ `src/jit`（x86-64 / ARM64 单循环模板 JIT）。
- **扩展与嵌入**：宿主接口位于 `src/host/pylua_api.h`（`pylua::Engine`）；外置 `.pil` 插件走纯 C99 `pyl_ApiV1` **ABI v13**（`src/host/pylua_ext.h`，96 槽 + 24 个 `pyl_obj_hooks` 钩子）。

---

## 2. 仓库目录约定

| 路径 | 职责与边界 |
|---|---|
| `src/pyl.h` | 统一内部头文件：NaN-Box `Value`、字节码操作码、堆对象、`Root<T>` / `Handle<T>`、GC/VM/Fiber API |
| `src/mm/` | 唯一收集器 `Heap`、Immix 年轻代、`OldSpace`、保守 C 栈扫描（`conservative.*`） |
| `src/core/` | GC 引擎 façade、核心对象（`Dict`/`List`/`Tuple`/`Instance`/`Str`/`Bytes`/`BigInt`/`Decimal`）、序列化、AIO、Fiber 事件、`.plz`/`.pil` 加载 |
| `src/vm/` | 字节码调度循环（`vm_exec.cpp`）、调用栈、Fiber/协程（`vm_coro.cpp`/`fiber_ctx.cpp`/`fiber_stack.cpp`）、JIT 桥接（`vm_jit.cpp`） |
| `src/compiler/` | Lexer、Parser、Resolver、CodeGen、窥孔优化（`cg_peephole.cpp`）、`.plc` 序列化与校验（`serial.cpp`） |
| `src/runtime/` | 内置函数（`rt_builtins.cpp`）、类型方法表、`import`、类创建（`rt_class.cpp`）、原生标准库与 `monitoring` |
| `src/host/` | C++20 宿主 API（`pylua_api.h`）与 `.pil` 插件 C ABI（`pylua_ext.h` / `pylua_ext.hpp`） |
| `src/capi/` | Python C-API 二进制兼容层（独立构建于 `src/capi/build_capi.sh`，**仅在专门说明进行 Python 二进制兼容功能时使用；通常的编译/优化/测试均不包含此目录**） |
| `src/jit/` | SSA IR 构建（`jit_frontend.cpp`）、IR 优化（`jit_opt.cpp`）、寄存器分配（`jit_regalloc.cpp`）、x86-64 与 ARM64 后端（`jit_x64.cpp` / `jit_arm64.cpp`） |
| `src/simd/` | 跨架构 SIMD 基础算子（`simd_x86.cpp` 等） |
| `src/ext/` | 内置 `.pil` 扩展插件（C++20 编译 + `extern "C"` C ABI 导出；含 `_socket`、`_ssl`、`_ctypes`、`_hashlib`、`_sqlite3`、`_mariadb`、`_mysqlclient`、`_psycopg`、`_redis`、`pyexpat`、`_aes_gcm_siv`、`_base64`、`_csv`、`_complex` 等） |
| `stdlib/` | Python 风格标准库脚本与 `_prelude.pyl` |
| `tests/` | C++ 内核单元测试（`tests/test_all.cpp`、`tests/*_smoke.cpp`）与脚本一致性套件（`tests/suite/`） |
| `tools/` | 静态门禁脚本（`trav_check.py`、`pin_check.py`、`reentry_ptr_check.py`、`safepoint_check.py`、`check_ptr_hygiene.py` 等）与平台运行时 DLL |
| `third_party/` | vendored 第三方库代码（`yyjson`、`miniz`、`libmpdec`、`mimalloc`、`libffi`、`hiredis` 等）——**一般不要改动，必须改动前需经过明确同意** |
| `docs/` | 架构、GC、字节码、编码规范与子模块设计文档 |

---

## 3. 构建、门禁与测试命令

在 Windows 上通过 **Git Bash** 执行 `build.sh`（默认工具链为 `llvm-mingw` UCRT x86_64，如 `/d/Tools/llvm-mingw-20261215-ucrt-x86_64`，**不支持 MSVC**）：

```bash
# 常用构建档位
./build.sh release                # -O2 发布构建（默认 MIMALLOC=1）
./build.sh debug                  # -O0 -g 调试构建
./build.sh apicheck               # 栈协议 / 根栈 / GC 不变式断言全开
./build.sh mm                     # 内存管理内核冒烟测试（须输出 mm smoke: all ok）
./build.sh check                  # 静态门禁（trav_check / pin_check / reentry_ptr_check / safepoint_check / ptr_hygiene 等）

# 外置 .pil 插件增量构建规则
# 默认已存在的 .pil 会跳过不重编；修改 src/ext/ 或 src/host/pylua_ext* 后必须显式指定：
PIL=all ./build.sh release        # 强制重编全部 .pil 插件
PIL=_redis,_ssl ./build.sh release
```

运行测试：

```powershell
# C++ 内核单元测试（Windows）
.\build\tests.exe
```

```bash
# 语言一致性测试套件
./build/pylua --test-suite tests/suite

# 涉及 GC 改动时叠加压力与毒化测试
PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1 ./build/tests
```

> **`src/capi/` 排除约定**：通常的编译、优化、静态门禁与测试均不包含 `src/capi/`；只有专门说明进行 Python 二进制兼容功能时，才涉及 `src/capi/` 目录及其独立构建脚本 `src/capi/build_capi.sh`。

---

## 4. 关键工程与 GC 纪律（修改代码前必读）

完整规范见 [docs/编码规范.md](docs/编码规范.md)，以下为核心硬性约束：

1. **移动式 GC 与精确根**
   - 分配默认不入根；跨 safepoint（`gc_safepoint` / `pyl_gc_poll` / `pyl_call` / `dict_get` 等可重入点）或可能触发 GC 的局部变量必须由 `Root<T>`、`Root<Value>`、`Handle<T>`、`RootScope`（`Slot`）或 `IterGuard` 持有。
   - **API 注意**：`pyl::Root<T>` 通过 `.value()` 取 `Value`、通过 `->` 或 `.raw(NoGCGuard&)` 取底层指针（没有 `.get()`）；`Root<Value>` 使用 `.get()`。
   - 禁止跨可搬迁点保存裸 `GCObject*` / `T*`；仅在可证明无 GC、无重入的局部窗口内通过 `NoGCGuard` 解包。
   - stackful Fiber 在执行字节码期间须挂载 `ConservativeStackRangeGuard` 覆盖当前 Fiber C 栈范围。

2. **写屏障与容器策略**
   - 向容器/实例/函数写入 GC 引用后必须补全写屏障（`gc_barrier` / `gc_barrier_chunk` / `gc_fill_barrier_needed`），不可仅凭 `!gc_is_young_object` 跳过（增量 major 标记期会漏标）。
   - `List` 异构写入时注意更新 `ListStrat`；`std::vector` / `std::string` 仅限编译器、CLI 与宿主接口层使用，VM 运行时 GC 堆对象内部统一使用 `vm.alloc_fn` / `pyl_realloc_checked`。

3. **异常安全与 RAII**
   - 所有局部资源（内存、文件、锁、句柄、`StrBuf`）默认必须使用 C++ RAII（`std::unique_ptr`、`RawBufOwner`、`SbGuard`、`GcPause`、`std::lock_guard`），严禁无故手工 `alloc/free` 配对或引入 `setjmp`/`longjmp`。
   - **性能豁免**：确因性能优化需要不使用 RAII 的路径，必须在代码中**明确注释说明原因**及异常安全/释放保障方式。
   - 受保护入口在 `catch` 落点统一调用 `pyl_land_recover` 恢复 `co` / `ci` / `stack_top` / `roots_n` / `pause_n`。
   - `NoGCGuard` 窗口内严禁调用可能触发分配/异常/用户重入的路径（如 `dict_del` 回退）。

4. **VM 与对象布局不变式**
   - **VM 重入 `dst` 写回（R8）**：在 `pylV_execute` 中跨重入调用不得缓存 `base` / `R(a)`，应先按值读取操作数并传下标 `dst` 给重入函数经 `PYL_WB` 写回。
   - **对象头与对齐**：`GCObject` 头为 8 字节（16 字节对齐，负载从偏移 8 起仅保证 8 字节对齐）。访问 young 副本前须先判 `hb_is_forwarded`。
   - **`T_STR` 分配（R25）**：只能通过 `pyl_str_new` / `pyl_str_raw` / `pyl_str_alloc` + `pyl_str_finalize` 分配，不可在其他位置手写 `sizeof(Str) + n + 1`。

5. **`.pil` 插件 C ABI v13 边界**
   - `src/ext/` 内部可使用 C++20 与 RAII（如 `pylua_ext.hpp` 的 `TempScope` / `PermHandle` / `ext_entry`），但导出入口（`pyl_module_*`、`pyl_abi_version`）必须 `extern "C"` 且只使用 `pylua_ext.h` C 类型。
   - 所有插件入口函数必须用 `try { ... } catch (const ExtFail &) { ... } catch (const std::bad_alloc &) { ... } catch (...) { ... }` 兜底，严禁 C++ 异常穿透 C ABI 边界或进入无 EH 表的第三方 C 回调。
   - 调用 `api->truth()` / `api->pcall_native()` 等失败路径返回 `PYL_UNDEF` 前，必须确保 `api->pending(vm)` 已置位异常。
   - per-VM 状态中持有的持久句柄（`handle_retain` / `handle_retain_slot`）必须在 `vm_state_set` 析构回调中配对 `handle_release`。

6. **源码格式与编码**
   - 全部源码与文档强制 **UTF-8（无 BOM）**；修改既有文件时保持原行尾风格（LF vs CRLF）。
   - `\` 续行宏体内禁止使用 `//` 行注释，改用 `/* ... */`。

---

## 5. 常用参考文档

- 编码与 GC/重入纪律：[docs/编码规范.md](docs/编码规范.md)
- GC 内存管理机制：[docs/GC内存管理机制.md](docs/GC内存管理机制.md)
- VM 架构与执行流程：[docs/VM整体架构与程序流程.md](docs/VM整体架构与程序流程.md)
- 字节码规范与校验：[docs/字节码规范.md](docs/字节码规范.md)
- 构建环境与参数说明：[docs/build.sh编译环境依赖、命令参数和使用说明.md](docs/build.sh编译环境依赖、命令参数和使用说明.md)
- 插件开发规范：[docs/插件开发.md](docs/插件开发.md)

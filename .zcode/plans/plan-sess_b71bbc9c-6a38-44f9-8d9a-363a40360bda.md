# 内存管理/GC 底层架构重写（建立代码）

## Context

按 `docs/longjmp解决方案.md` 建立全新内存管理/GC 底层代码，不追求旧兼容、本轮不要求编译通过：

- 淘汰 `setjmp/longjmp`：`Result<T>`/`Status` + `[[nodiscard]]`，低频错误用内部 `PylThrown`；异常载荷唯一存放在 `ErrorState`。
- `Root<T>`/`Handle<T>` 编译期隔离跨 GC 引用；`Handle<T>` 只能由 `Root<T>` 构造，裸指针解包必须持 `NoGCGuard`。
- 年轻代从 Semispace 升级为 Immix（Block 32 KiB / Line 128 B，line_mark + 对象起始位图），配合保守 C 栈扫描与 Pinning；老年代保持非移动 mark-sweep。
- 完全取消 longjmp：信号处理器只置原子 interrupted，安全点检查后走常规 `KeyboardInterrupt` 的 `PylThrown` 路径。

## 落地决策（问题未获答复，采用推荐默认）

- 新代码放 `src/mm/` 独立子系统；旧 `src/core`、`src/vm`、`src/pyl.h` 一行不改。
- 新目录从 CMakeLists.txt 与 build.sh 排除，旧构建保持可用；本轮新代码不参与编译。
- 明确不实现文档“一、数据结构层”：不引入分块句柄 arena，不替换 `LocalPin`/`PinNode`；新 `RootStack` 是一维 `Value` 槽数组 + 水位，按索引寻址，不是栈上侵入式链表。
- 可搬策略：所有 GC 类型默认可搬；原生句柄类显式注册 `kTypeNonMoving`；`Str/Bytes/U32Str` 可搬，内部指针靠位图回溯钉住，契约规定借用 `char*` 不得存进 GC 堆字段跨安全点。
- minor/full 先做 STW，不做增量 major。

## 新增文件

1. `src/mm/allocator.h/.cpp` — realloc 风格可替换分配器。
2. `src/mm/mm_config.h` — Block/Line 几何、对齐、阈值、`PYL_MM_*` 宏。
3. `src/mm/object.h` — Value NaN-boxing、16 B `GCObject`、新 flags、`TypeDescriptor`、`SlotVisitor`。
4. `src/mm/error.h/.cpp` — `Status`、`Result<T>`/`Result<void>`、`PylThrown`、`ErrorState`、`PYL_MM_TRY*`。
5. `src/mm/interrupt.h/.cpp` — 原子 interrupted 标志、SIGINT/SetConsoleCtrlHandler 安装；处理器零分配、无 longjmp。
6. `src/mm/roots.h` — `RootStack` 一维槽数组（push/set/truncate/trace）。
7. `src/mm/immix.h/.cpp` — `ImmixBlock`（alloc_bits[32]、line_mark[256]、cursor/limit/search_line）、`BlockArena`（4 MiB 区段、32 KiB 对齐）、`ImmixSpace`（分配/找洞/搬迁分配/内部指针回溯/mark_lines/sweep/统计）。
8. `src/mm/old_space.h/.cpp` — 非移动老年代单链分配与 mark-sweep。
9. `src/mm/gc.h` — `Heap`、`HeapConfig`、`HeapHooks`、`Root<T>`、`Handle<T>`、`NoGCGuard`、`RootScope`、APICHECK `assert_gc_allowed`。
10. `src/mm/gc.cpp` — 分配、`safepoint()`、`collect_minor/collect_full`、灰栈传播、搬迁/晋升、记忆集、弱引用/终结器、写屏障、OOM/KeyboardInterrupt 抛错。
11. `src/mm/conservative.h/.cpp` — 平台栈边界、寄存器捕获（内联汇编/RtlCaptureContext，不用 setjmp）、`no_sanitize_address` 扫描、`try_pin_conservative`。
12. `src/mm/boundary.h` — `ext_guard`/`ext_check_pending`，C 扩展边界把 `PylThrown` 转错误码、返回后重抛。
13. `src/mm/mm.h` — 伞头 + 架构总览注释。

## 关键接口

```cpp
// error.h
enum class Status : uint8_t { Ok, Error, NotFound, StopIteration, WouldBlock };
template <class T> class [[nodiscard]] Result { ok/err/is_ok/status/value/value_or };
struct PylThrown final {};
class ErrorState { set_pending/take_pending/peek_pending/clear };
[[noreturn]] void throw_pending(ErrorState&);

// gc.h
class Heap {
  GCObject* allocate(TypeTag, size_t);          // 不触发 GC；清零；OOM 抛 PylThrown
  void safepoint();                             // 先查 interrupted，再按阈值收集
  void collect_minor(bool promote_all=false);
  void collect_full();
  void write_barrier(GCObject* holder, Value* slot, Value v);
  uint32_t push_root(Value);
  void add_global_root(Value*);
  void add_conservative_range(void*, void*);
  ErrorState& errors();
  void raise_keyboard_interrupt();
};
template <class T> class Root { Root(Heap&, Value/T*); handle(); value(); set(); raw(NoGCGuard); };
template <class T> class Handle { Handle(const Root<T>&); value(); raw(const NoGCGuard&); }; // 无 T* 构造
class NoGCGuard { /* Release 空类；APICHECK 增减 no_gc_depth */ };
```

## 核心流程

- **分配**：小对象且 movable → Immix bump/hole；大对象、非移动、GC 期间 → OldSpace；失败置 MemoryError pending 后 `throw PylThrown{}`。
- **minor**：清 line_mark → 保守扫 C 栈（pinned + 标 LIVE + 入灰）→ 扫精确根/全局根/hooks → 扫记忆集 old holder → 传播灰栈（未钉对象搬迁/按年龄晋升，槽原地回写；钉住对象原址）→ 复活终结器 → sweep（死对象 free_payload、转发对象清位、pinned 保留、空块回收/部分存活块 recyclable）→ 清 PINNED/MARKED、年龄推进。
- **full**：先 minor(promote_all=true)，再老年代标记-清扫。
- **写屏障**：old holder 写入 young 值 → 登记 remembered（`GC_REMEMBERED` 去重）。
- **中断**：信号处理器只 `store(true)`；`safepoint()` 取走标志 → `raise_keyboard_interrupt()` → `throw PylThrown{}` → C++ 正常展开 → 脚本 `except KeyboardInterrupt`。
- **C 边界**：`.c` 插件不感知异常；`api->raise` 只登记 pending 并返回哨兵；跳板 `ext_check_pending` 在纯 C++ 帧里重抛。

## 必须守住的不变量

1. `src/mm` 内零 `setjmp`/`longjmp`/`jmp_buf`。
2. `PylThrown` 不穿越纯 C 栈帧。
3. `ErrorState.pending` 是唯一异常载荷；Result 与异常不在同一函数混用。
4. `Handle<T>` 只能由 `Root<T>` 构造；裸指针解包必须持 `NoGCGuard`。
5. 分配不自动入根；新对象必须写入根槽/字段槽后才可跨安全点。
6. 所有 GC 可见引用都是可写槽，搬迁时就地回写。
7. 保守扫描只 Pin、不搬迁、不改写 C 栈；pinned 下一轮可搬。
8. Immix 对象不跨 Block；line 0–7 是元数据；内部指针回溯必须校验 `p < obj + obj->size`。
9. 老年代非移动；old→young 边必须进记忆集。
10. 分配清零；OOM 置 MemoryError pending 后抛 `PylThrown`。

## 构建集成

- `CMakeLists.txt` 第 7 行 GLOB 之后：`list(FILTER PYL_SRC EXCLUDE REGEX "/src/mm/")`。
- `build.sh` 第 134 行：`find src -name '*.cpp' ! -name 'mimalloc_override.cpp' ! -path 'src/mm/*'`。

## 验证

1. `findstr /s /i /c:"setjmp" /c:"longjmp" /c:"jmp_buf" src\mm\*` 零命中。
2. 尽力语法检查（不阻塞）：`g++ -std=c++20 -fexceptions -fno-rtti -fsyntax-only -Isrc src/mm/*.cpp`。
3. 确认 CMake/build.sh 排除规则生效。
4. 后续接入 VM 的端到端用例：栈裸指针跨 safepoint 不搬、精确根跨 minor 回写、NoGCGuard 内 GC 断言、插件 raise 边界、SIGINT→KeyboardInterrupt、pinned 部分存活块复用、old→young 记忆集、大对象/非移动类型。

## 明确不做

不接入/修改 `src/vm`、`src/compiler`、`src/runtime`、`src/host`、`src/ext`；不改 ABI；不删除旧 semispace/LocalPin/setjmp 代码；不实现分块句柄 arena；不做增量 major、并行 GC、字符串驻留表重定位。
# VM 整体架构与程序流程

本文从整体视角说明 PyOnLua 虚拟机（VM）的架构、核心数据结构、编译与执行流程、内存/GC 协议、重入限制与性能优化方向。具体模块细节分别见 [技术方案](../技术方案.md)、[内存管理](内存管理.md)、[精确根与safepoint](精确根与safepoint.md)、[字节码规范](字节码规范.md)、[Fiber_用户态纤程_使用示例](Fiber_用户态纤程_使用示例.md)、[asyncio使用说明与示例](asyncio使用说明与示例.md)、[jit实时编译性能优化使用说明与参考示例](jit实时编译性能优化使用说明与参考示例.md)、[simd向量库性能优化使用说明与示例](simd向量库性能优化使用说明与示例.md)。

> 基线说明：`fiber` 分支当前实现；`OP_COUNT == 111`、`PYL_PLC_VER_PLAIN == 28` / `PYL_PLC_VER_CRYPT == 29`、`PYL_ABI_VERSION == 12`。部分设计文档中的旧数字（如 110 op / ABI v9 / PLC v25）为历史快照，以源码 `src/pyl.h` 为准。

---

## 1. 设计定位与关键取舍

### 1.1 目标与非目标

**目标**

1. **语法像 Python、内核像 Lua**：Python 程序员直觉语义（动态类型、LEGB、C3 多继承、描述符、异常表、生成器/`async`、模式匹配、PEP 649/695 等），执行内核采用 Lua 5.4/5.5 风格的**定长寄存器字节码 VM**。
2. **嵌入友好**：单库（`libpylua.a` / `pylua.dll` / `libpylua.so`）+ header-only C++20 宿主 API（`src/host/pylua_api.h`）+ 纯 C99 插件 ABI（`src/host/pylua_ext.h`，v12）。
3. **紧凑高效**：32 位定长指令、64 位 NaN-Boxing、内联缓存（IC）+ quickening、computed-goto 调度、跨架构 SIMD 基础层、Immix 分代 GC。
4. **模块化分发**：源码 `.pyl`/`.py`、加密/明文字节码 `.plc`（v28/v29）、C99 插件 `.pil`、统一归档 `.plz`。
5. **并发模型清晰**：每 OS 线程独立 VM（零锁内核、无 GIL）+ 原生 Fiber/GreenThread + 无栈 `asyncio` + `threads`/`executor`/`thread_shared`。
6. **内存安全可验证**：精确根 + 显式 safepoint + 静态门禁 + `APICHECK`/GC stress 工具链。

**明确不做（非目标）**

- 不承诺 100% CPython 兼容或 CPython `.pyc` 字节码兼容（标准库以接口级兼容为主，差异记入[已知问题](已知问题.md)）；
- 不做 GIL / 共享堆多线程；跨线程用独立 VM + 序列化/共享原生内存；
- 不做 `__del__` 复活、`sys._getframe` 栈帧篡改；
- 不把 JIT 作为默认执行路径（当前解释器为主，JIT 为可选/实验特性）；
- 不提供 `repeat-until`/`break n` 等非 Python 控制流语法。

### 1.2 关键架构取舍

| 决策 | 选择 | 收益 | 代价 / 约束 |
| --- | --- | --- | --- |
| 执行内核 | **32 位定长寄存器 VM**（Lua 风格） | 指令/操作数紧凑，减少栈顶搬运；便于寄存器分配与专门指令 | 字节码生成更复杂；A/B/C 8 位限制需 `EXTEND`/`MISC`/常量化变体；寄存器上界受 `maxstack`（uint8）与 `PYL_MAX_STACK` 约束 |
| 值表示 | **64 位 NaN-Boxing** | `int48`/`double`/单例零装箱、按值传递、无引用计数开销 | 整数域超出 ±2⁴⁷ 需堆 `Int64`/`BigInt`；NaN 必须规范化；指针限制 48 位；需要 GC 而非 refcount |
| 线程模型 | **每 OS 线程独立 VM** | 内核/GC 无锁；独立堆与调度；天然并行 | 无共享 Python 对象；跨线程必须 `serialize` 拷贝或 `thread_shared` 原生共享区；每 VM 有独立启动/内存成本 |
| 执行策略 | **解释器为主 + 可选 JIT** | 启动快、体积小、嵌入友好；JIT 针对热循环可选加速 | 峰值性能弱于纯 JIT；JIT 仅覆盖 x86-64 单循环子集，扩展/验证成本高 |
| 内存管理 | **Immix 可搬年轻代 + 非移动老年代 + 增量 major** | 分代低暂停、年轻代局部性好、老年代稳定地址、增量 major 控停顿 | 实现复杂；需要写屏障、记忆集、IC 地址 epoch；可搬对象不能跨 safepoint 裸指针持有 |
| 根模型 | **精确根 + 显式 safepoint** | C 栈不扫描、可搬对象安全、GC 时机确定；分配点不触发 GC | 原生代码必须严格使用 `Root`/`Handle`/`RootScope`；长 native 循环须显式 `pyl_gc_poll`；静态门禁约束多 |
| 异常传播 | **C++ `PylThrown` 内部通道**（无 `setjmp`/`longjmp`） | RAII 自动释放资源/根槽；与 C++ 对象兼容 | 不能穿越 C ABI/插件边界；边界需 `pyl_land_recover`/状态码；落点恢复帧/栈/根水位 |
| 协程模型 | **栈式 Fiber + 无栈生成器/async** 双轨 | 生成器/`async` 轻量；GreenThread 支持任意深度挂起 | 两套模型；原生回调边界不能切出；Fiber 独立 C 栈/状态隔离 |
| 动态优化 | **IC（14 类槽）+ 运行时 quickening** | 属性/全局/调用/迭代快路径；字节码不落盘特化可回退 | 需要 epoch 失效、IC 清理、特化饱和/去优化；额外侧表内存 |
| 模块体系 | **内建原生 + 脚本 stdlib + 外置 C99 插件 + `.plz`** | 启动可懒加载；扩展 ABI 稳定；脚本库可移植 | ABI 版本不兼容旧插件（当前 v12）；插件边界值经句柄表；需管理 DLL/动态库 |
| 插件值模型 | **`pyl_value` 立即数或句柄；句柄即根** | 插件/宿主执行期允许 GC 搬迁；避免 pin/unpin 泄漏 | 句柄表内存/代际防 ABA；跨调用需 `handle_retain`/`handle_release`；旧 v7 `roots_*`/v9 pin 已删除 |
| 兼容策略 | **主要接口兼容 + 明确差异** | 可控实现规模、优先语义完整度 | 不兼容 `.pyc`/完整 CPython 行为；部分 stdlib 为简化版/占位（如 `threading`） |

---

## 2. 总体架构与源码地图

```text
┌──────────────────────────────────────────────────────────────────────────┐
│ 输入 / 工具层：CLI(pylua/pyluac) · 宿主 C++ API · .plz/.pil 加载 · REPL     │
└───────────────────────────────┬──────────────────────────────────────────┘
                                │ 源码 / .plc / .pil / 宿主调用
┌───────────────────────────────▼──────────────────────────────────────────┐
│ 编译前端 src/compiler/                                                    │
│   Lexer（缩进敏感）→ Parser（递归下降+Pratt）→ AST → Resolver（LEGB/闭包）  │
│   → CodeGen（寄存器字节码）→ Peephole → Proto 树（常量/IC/异常表/行号）      │
│   serial.cpp：.plc v28(明文)/v29(加密) 序列化/反序列化                      │
└───────────────────────────────┬──────────────────────────────────────────┘
                                │ Proto / Function
┌───────────────────────────────▼──────────────────────────────────────────┐
│ 运行时与执行引擎 src/vm/ + src/runtime/                                   │
│   vm_exec.cpp：computed-goto/switch 调度循环、quickening、IC、异常表、JIT桥  │
│   vm_call.cpp：pyl_call/precall/参数绑定/原生调用/异常落点                  │
│   vm_coro.cpp：生成器/协程 resume/yield/栈管理                              │
│   vm_arith.cpp / vm_exc.cpp / vm_fiber.cpp / fiber_*.cpp                   │
│   runtime/：内建函数、类型方法表、bootstrap、import、原生模块、调试/监控      │
│   src/jit/：可选线性 SSA IR + 优化 + x86-64/ARM64 发射器（实验性）           │
└───────────────────────────────┬──────────────────────────────────────────┘
                                │ 对象/值/根/GC 接口
┌───────────────────────────────▼──────────────────────────────────────────┐
│ 对象、内存与 GC：src/mm/ + src/core/                                       │
│   mm/：mm::Heap（Immix 年轻代、OldSpace、原始块页、三色/增量 major）        │
│   core/：GC façade、对象/字符串/容器/Shape/Dict、bigint、codec、serialize、 │
│          aio、Fiber 事件、thread_shared、模块/插件装载、SIMD 接入           │
└───────────────────────────────┬──────────────────────────────────────────┘
                                │ 跨线程/异步/外部资源
┌───────────────────────────────▼──────────────────────────────────────────┐
│ 并发与扩展：threads/executor（每线程独立 VM） · thread_shared（共享原生区） │
│   greenthread/Fiber（同 VM 协作） · asyncio + core/aio.cpp（IOCP/epoll/…）  │
│   ext/*.pil（C99 插件） · src/host/pylua_api.h / pylua_ext.h               │
└──────────────────────────────────────────────────────────────────────────┘
```

源码目录职责（与 [技术方案](../技术方案.md) §2.2 对齐）：

| 路径 | 职责 |
| --- | --- |
| `src/pyl.h` | 统一内部头：`Value`、111 条 `Op`、`Proto`、对象布局、GC/守卫/版本号/平台常量 |
| `src/mm/` | 内存管理内核：`Heap` 唯一收集器、`SlotVisitor`、Immix/OldSpace/原始块页、分配器 |
| `src/core/` | GC façade、对象与字符串、容器、`bigint`/`decimal`、编解码、序列化、aio、Fiber 事件、`thread_shared`、`.plz`/`.pil` 装载 |
| `src/vm/` | 调度循环、调用/参数绑定、生成器/协程、Fiber、异常、JIT 桥接 |
| `src/compiler/` | Lexer/Parser/Resolver/CodeGen/Peephole、`.plc` 序列化/反序列化 |
| `src/runtime/` | 内建函数、类型方法表、bootstrap、`import`、原生标准库/内核模块、监控/调试 |
| `src/host/` | C++20 宿主 API `pylua_api.h`、C99 插件 ABI `pylua_ext.h`/`pylua_ext.hpp` |
| `src/ext/` | 外置 `.pil` 插件（ctypes/socket/ssl/complex/hashlib/base64/csv/expat/sqlite3/mariadb/mysqlclient/psycopg/redis 等）、mimalloc 覆盖 |
| `src/simd/` | 跨架构 SIMD 基础层（UTF-8/查找/哈希/GC 批量扫描/SwissTable/词法扫描） |
| `src/jit/` | 轻量 SSA IR、优化、寄存器分配、x86-64/ARM64 代码生成（实验性） |
| `stdlib/` | 脚本标准库唯一源头（`.pyl` + `_prelude.pyl` + 包） |
| `cli/` | `pylua`（脚本/REPL/套件）与 `pyluac`（编译/检查/反汇编） |

---

## 3. 核心数据结构

### 3.1 `Value`（64 位 NaN-Boxing）

```text
高 16 位 tag │ 低 48 位 payload
─────────────┴───────────────────────────────
非 NaN double / ±Inf          → IEEE 754 double（含 -0.0）
0x7FF8 │ 全 0                 → 规范化 NaN
0x7FFC │ 48 位地址            → GCObject*
0x7FFD │ 48 位有符号整数       → int48（[-2^47, 2^47-1]）
0x7FFE │ 低 16 位枚举         → None / True / False / StopIteration / Undefined / NoSelf 等单例
```

- 标量/单例按值传递，无引用计数、无堆分配；算术产生的 NaN 统一规范化，避免浮点载荷污染 tag 空间。
- 整数三域：`int48`（零装箱）↔ 堆 `Int64` ↔ 堆 `BigInt`（base 10⁹ 肢 + Karatsuba 大乘）；JIT/算术快路径优先 int48，越界回退。
- `GCObject*` 指针 48 位；GC 可搬对象搬迁时所有精确根/栈槽/容器槽就地写回。

### 3.2 对象模型与统一对象头

- 所有堆对象以 `GCObject { tt; flags; marked; size; }` 8 字节头开始（16 字节对齐，负载从偏移 8 起，8 字节对齐）；`tt == T_FORWARD` 的 8 字节是转发条目（其后 56 位为 Next 指针）。
- `marked` 承载三色、分代龄、`OBJ_OLD`、`OBJ_INTERNED`、`OBJ_FINALIZABLE/FINALIZED`、`OBJ_REMEMBERED`、`OBJ_HASH_OK`、`OBJ_ASCII`、`OBJ_STR_SIDE`、`OBJ_PINNED`、`OBJ_EPOCH` 等；`flags` 承载 UID、老年代终结、固定、脏跟踪等。位域权威定义在 `src/mm/value.h`。
- 主要对象类型：
  - **Str**：16 字节结构（头 + `hash`/`len`）+ UTF-8 数据；非 ASCII 串在 NUL 后带 4 字节 `uint32` 码点长度槽（`len()` O(1)）；短串驻留（`strtab`，可回收）；ASCII 标志位；可选码点位置侧表（`_enable_side_table` 显式 opt-in，复用 marked 位，GC 死亡删除）。
  - **List**：连续 `Value*`（小列表对象内联尾区）；`ListStrat`（EMPTY/INT48/DOUBLE/GENERIC）存对象 flags；GC 对 INT48/DOUBLE 跳过逐元素扫描；外置块走原始块页/分配器。
  - **Tuple**：定长不可变 `Value*`；空元组 `vm.empty_tuple` 单例（老年代不搬）。
  - **Dict**：紧凑 entries + 开放寻址索引 + 惰性哈希备注（generic 键）；`dict_get_str/dict_set_str/dict_del_str` 非重入字符串键变体；IC 缓存 `dict[str]` 槽（kind 10/11）。
  - **Set/FrozenSet**、**Bytes/ByteArray/MemView**（`exports` 计数保护，释放前禁止改长度/释放）、**Array**（类型化连续数值）、**Range**、**Slice**。
  - **Function**（Proto + upvals + defaults/kw_defaults + attrs/slots）、**Native**（`NativeFn` + `NativeFastId` + `NativeMode`）、**Bound**、**Type**（C3 MRO、metaclass、`hook_epoch`）、**Instance**（Shape 槽数组，单向物化回退 Dict）、**Wrapper**（property/classmethod/staticmethod）。
  - **Coroutine/FiberCore**：每协程独立值栈 `ValueStack` + 分页 `FrameStack` + 根栈 + 调度/等待状态。
  - **Proto**：见 3.3；**Module**、**PluginObj**、**File/Regex/Decimal/Code** 等运行时对象。
- 裸资源载荷（`List.items`、`Dict.entries/index`、`ByteArray.data`、`Proto.code`、`FILE*`、`mpd_t` 等）由对象 `free` 钩子释放；≤512 B 小裸块走 `mm::OldSpace` 原始块页（`gc_block_alloc/free/grow`，页打 `is_raw`，不进对象扫描/计数）。

### 3.3 `Proto`、`Function`、IC 与 quickening

`Proto` 是编译产物（字节码/常量/元数据），热字段压缩在结构前两条 cache line：

- 热字段：`code/ncode/nk/k`、`ics/ic_map/ic_n`（紧凑 IC 侧表，40B/槽，懒建）、`upvals`、参数/关键字名、`tryb/ntry`（异常表）、`protos`、`numparams/ndefaults/is_vararg/has_kwargs/maxstack/nposonly`、`flags`（PF_GENERATOR/CLASSBODY/VARARGS/ASYNC/ASYNCGEN）、`jit_data/jit_hot`。
- 冷字段：`name/source/module_name/lines/cols/doc/qualname/annot`、`varnames/localvars`（`.plc` v18+ 局部变量调试信息）、`mon_data`、`quick_state/quick_cap`、`arrays`（反序列化合并块）。
- `Function` 持有 `Proto*`、闭包 `Upvalue**`、默认参数、`attrs`/`slots` 字典。
- **IC 槽（`ICSlot`，40B）**：`key1/key2`、`val`/`aux` union、`ver1`、`ver2`、`addr`（地址 epoch/年轻代标志）、`valid`（`ic_epoch`）、`kind`。当前 kind 1–14 覆盖：`GETFIELD` 方法/值/实例槽、`GETGLOBAL` 值/槽/大 env 值、`SELF|GETFIELD` shape 槽/方法、`CALL` 被调者、`SETGLOBAL` 写槽、`GETTABLE/SETTABLE` dict[str] 槽、描述符 get/set 直调。
- **IC 失效**：`ic_epoch` 回绕清空全堆 IC；`ic_addr_epoch`（老年代/非指针键，major 清扫释放地址后递增）；`ic_young_epoch`（年轻代键，minor 搬迁/回收后递增）；`ic_sync_check_stamps` 预计算合并戳，命中路径一次 24 位比较。
- **Quickening**：`Proto::quick_state` 每指令 1B 饱和计数，慢侧调用把热点 `CALL` 改写为 `CALL_PY_EXACT`/`CALL_NATIVE_FAST`、`FORITER`/`FORLOOP` 改写为 `FORITER_LIST/TUPLE/BYTES/STR/BYTEARRAY/DICT*/RANGE`、`FORLOOP_II` 等；**特化变体不序列化进 `.plc`**，可随时回退泛型路径；监控/GC/异常等慢路径可去优化。
- **运行时统计**：`vm.ic_lookups/ic_hits/ic_fills/ic_alloc_failures/ic_epoch_resets/quicken_specializations/quicken_deopts/quicken_saturations`，`sys._ic_stats()` 可观测。

### 3.4 调用帧与栈

- **ValueStack（`Coroutine::stack`）**：所有调用帧共享的一条连续 `Value*` 协程栈；帧之间只滑动 `base`；`stack_raise_top` 抬升根扫描窗，`stack_shrink_top` 收缩并清槽；`stack_grow` 扩容时 `stack_translate` 平移所有帧/根指针；上限 `PYL_MAX_STACK = 1024 * 1024` 槽。
- **Frame（旧称 CallInfo）**：`func`（base-1）、`base`、`saved_pc`、`prev/next`、`proto`、`frame_top`、`entry_top`、`last_line`、`mon_id`（帧 id + `CI_INIT_RET` 位 + started 位）、`init_self`、`func_slot/base_slot/ret_slot`、`flags`（`CI_FLAG_FORITER_NEXT` 等）、`ret_active`。
- **FrameStack**：每协程独立帧栈；内联 1 个 `base` 哨兵 + `FramePage`（每页 24 帧）；**已分配 Frame 地址永不搬迁**（`entry_ci`/监控缓存/GC 链可持指针）；`spare` 页复用避免浅帧反复分配。
- **调用约定**：`func` 与实参连续驻栈（`func` 在 `R(A)`，实参 `R(A+1)..R(A+B-1)`），先写参再 `precall` 抬升 `stack_top` 切帧；窗口内无 GC 间隙；`RETURN` 关闭 `≥ base` 的 open upvalue、清零/收缩 `[base, entry_top)` 后写回返回值。

### 3.5 协程/Fiber

- `Coroutine` 并入 `FiberCore` 布局：`ValueStack`/`FrameStack`、`roots`/`roots_n`（精确根栈）、`prev`（调用者协程）、`status`（NEW/READY/RUNNING/SUSPENDED/WAITING/CLOSING/COMPLETED/FAILED/CANCELLED/DEAD）、`kind`（MAIN/GENERATOR/ASYNCGEN/FIBER/GREEN）、调度状态（priority/quantum/ready_since/run_count/preempt_count）、执行状态（`native_depth/call_depth/reentry_depth/no_switch_depth/cmp_depth/weak_drain_depth`）、`fiber_locals`、`event_mailbox`、`pending_event_flags`、`fiber_cleanup`、`fiber_ctx`（栈式 Fiber 的 C 栈上下文）等。
- **栈式 Fiber**（`fiber.Fiber`/`GreenThread`）：独立 C 栈 + `FiberContext` 切换；可任意脚本调用深度挂起；`NoSwitchGuard`/`fiber_check_can_suspend` 限制原生回调边界切出。
- **无栈生成器/`async` 协程**：无独立 C 栈；每次 `resume` 在调用方 C 栈执行一个 `pylV_execute` 片，`yield` 返回 `ExecOutcome{yielded=1}` 并把状态留在 `Coroutine`（`pc`/`ci`/`yield_value`）。
- **跨协程**：`vm.co` 指向当前协程；`RootScope` 属于创建它的协程；跨协程持久值经宿主 `hold`/插件持久句柄；`pyl_resume` 保存/恢复 `vm.co`、根水位、`last_exc`、监控回调掩码、`resume_top`。

### 3.6 `VM` 结构布局

`VM` 按访问频率分区，热字段放在结构前部以保持 cache line 局部性：

- **热区**：`alloc_fn/alloc_ud`；调试快判 `mon_active/mon_frames/mon_any`；IC epoch（`ic_epoch/ic_addr_epoch/ic_young_epoch/ic_check_old/ic_check_young`）与 `type_dict_epoch/builtins_epoch/jit_epoch`；`GC gc`；字符串驻留池 `strtab`；执行状态 `co`；错误通道 `err/err_pending`；`builtins/modules`；`reserved[]` 高频字面名；`prim_types[]/method_tables[]/exc_types[]`；`frozenset_type/object_type`；decimal context/异常；`out/errout/in`；`weak_pending`；`prof`；`resume_top/native_depth/cmp_depth`。
- **温区**：`main_co`；`aio_state`/`aio_loop_running`；插件调用上下文 `ext_self/ext_args_base/ext_nargs/ext_kw`；`script_dir`；traceback 缓冲 `tb/tb_frames/diag_cache`；`ic_scratch`；`mem_err/not_impl/meta_call_skip`；`reentry_seq`；`pause_n/no_gc_depth`；per-VM 状态 `rng_state/ext_states/green_rt/event_disp/blocking_rt/fiber_exec_rt/fiber_limits/fiber_live_count`；IC/quickening 观测计数；`shutdown_state/recursion_limit/call_depth/reentry_depth/c_stack_base/last_exc/exit_code/exit_requested`；监控 `mon/mon_*`；插件类型链；ABI 句柄表 `abi_temp/abi_perm`；地址锚根链 `addr_roots`；`str_intern_all`；`empty_tuple`。
- **冷区**：`compile_roots`、`small_int_strs[8208]`、`small_char_strs[128]`、`str_pos` 侧表与直映缓存（放在结构尾部避免挤占热 cache line）。

### 3.7 异常通道与预置单例

- 错误对象存 `VM::err`，挂起标志 `err_pending`；`EXC_*` 枚举覆盖 `BaseException` 层级（含 `EXC_RECURSION`、`EXC_SYSTEMEXIT`、`EXC_KEYBOARDINT`、`EXC_MEMORY` 等）。
- 内核统一用 `PylThrown` C++ 异常传播（`pyl_error`/`pyl_throw`/`pyl_prepare_throw`）；`pylV_execute`/`pyl_pcall`/`pyl_pcall_native` 等入口捕获并恢复。
- `vm.mem_err` 是 prelude 后建立的预置 `MemoryError` 单例：分配失败零分配直抛；`oom_pending` 在下一安全点触发 `gc_full` 补救。
- `vm.not_impl`/`vm.empty_tuple`/`small_int_strs`/`small_char_strs` 是常用单例/缓存（GC 根或专用表）。

---

## 4. 内存管理与 GC 架构

> 细节见 [内存管理](内存管理.md)、[精确根与safepoint](精确根与safepoint.md)、[GC配置](GC配置.md)。

### 4.1 唯一收集器 `mm::Heap`

- **年轻代（Immix，可搬）**：32 KiB Block 按 Line 分配；minor GC 为 STW，从根/记忆集/栈复制存活对象到目标区或晋升老年代；支持 no-move 窗口（原址 mark-sweep/pin）；字符串族（`T_STR`/`T_BYTES`/`T_U32STR`）可搬（驻留串出生老年代）。
- **老年代（OldSpace，非移动）**：晋升幸存者、大对象、`kTypeNonMoving`/`kTypeLargeOnly` 类型按 28 个尺寸分箱以 16 KiB 页管理（256 KiB Arena 切出）；小页空闲链存在槽内偏移 8，不破坏对象头；`finish_sweep` 回收完全空闲 Arena（至少留 1 个）。
- **原始块页**：≤512 B 裸块（容器外置块、`StrBuf`、Proto 侧表、异常回溯、协程初栈等）走 OldSpace 原始块页，页 `is_raw` 标记；按页表判断是否池内；不是 GC 对象，不参与扫描/计数。
- **major（三色标记 + 增量）**：翻 epoch/白 + 分配债预算分片步进 + Steele 前向三色屏障（黑持白时标灰子对象）+ 原子阶段（重扫根/记忆集、弱槽、终结器复活）+ 按预算逐对象清扫；`gc.stats()` 暴露 pause/throughput/bytes/object/block 统计。
- **分配不变量**：`gc_alloc` 未根分配（不清零的入口 `gc_alloc_nozero`；默认清零）；**分配点不是 GC 点**；OOM 直接抛预置 `MemoryError`；长 native 循环需 `pyl_gc_poll`；回收只在显式 safepoint 发生。
- **分配器**：`VM::alloc_fn` 可替换；release 默认 mimalloc 3.7.2 全进程覆盖（`MIMALLOC=0` 关闭），自定义分配器优先。

### 4.2 精确根与显式 safepoint

**仅有的临时根来源（C 栈永不扫描）**：

1. `Coroutine::stack[0, stack_top)`：解释器寄存器/实参/局部/表达式临时值；`dead_wm` 保证死区为 `VAL_NONE`。
2. `Coroutine::roots[0, roots_n)`：`RootScope`/`Root<T>`/`Handle<T>`/`IterGuard` 根槽；地址锚根 `Root<Value>(RootLocalTag{}, vm, local)` 把 `&局部Value` 挂链，GC 搬迁就地写回。
3. 全局根：`vm.builtins/modules/reserved/prim_types/method_tables/exc_types/...`、字符串驻留池、`empty_tuple`、小整数/单字符表、异常单例、插件类型链、ABI 句柄表（临时 + 持久）、`AioPost` 队列（GC 标记期枚举）等。
4. 协程可达链：`vm.co` 及 `prev` 链、`gc_trav_coroutine` 可达协程的 `stack/roots/open_upvals`。

**Safepoint 触发点**：

- 解释器各重入/分配 handler 尾部 `gc_safepoint_blocked`（`CALL`/`CALL_LIST`/`TAILCALL`/`NEWLIST`/`NEWTUPLE`/`NEWDICT`/`NEWSET`/`LIST_APPEND`/`DICT_INSERT`/`SET_INSERT`/`CLOSURE`/`CONCAT` 等）；
- 回边 poll（`JMP(back)`/`JMPF(back)`/`JMPT(back)`/`FORLOOP` 的 `gc_due` 属性；快路径只做单字 `eval_breaker` + 水位比较 `gc_backedge_state`）；
- 调用点 poll、生成器创建/类型构造分支的 `gc_safepoint`；
- native/宿主 `pyl_gc_poll(VM&)`（长循环每 N 次迭代调用）；
- 显式 `gc.collect()`；JIT 每 64 次迭代 `pyl_jit_backedge_due`。

**写回规则**：解释器每条指令的结果必须在到达下一个 safepoint 前写回 `base[...]`；跨 `pyl_call`/`pyl_hash`/`pyl_eq`/`pyl_strvalue`/`dict_set` 等可能重入点的 native 活值必须 `Root<T>`/`Handle<T>`/`RootScope`/`IterGuard`/地址锚根；`NoGCGuard` 窗口内才可持裸 `GCObject*`。

### 4.3 写屏障、记忆集与 IC epoch

- 老→幼指针写入调用 `gc_barrier`/`gc_barrier_chunk`（JIT 经 `pyl_jit_write_barrier_chunk`）；`OBJ_REMEMBERED` 位去重，记忆集在 minor 扫描、major 收尾清理。
- `ic_addr_epoch`/`ic_young_epoch` 在 minor/major 回收后递增，使按对象地址缓存的 IC 整批失效；`ic_epoch` 回绕时清空全堆 IC。
- `type_dict_epoch`（类属性/方法变更）、`builtins_epoch`（内建/全局环境变更）、`ic_epoch` 共同驱动描述符/全局/调用点/JIT 失效。

### 4.4 终结器、弱引用与异常安全

- `OBJ_FINALIZABLE/FINALIZED` 跟踪 `__del__`；终结队列在 safepoint 的原子/收尾阶段处理；`weak_pending` 在 `gc_check/gc_full` 入口先 drain（drain 前无回收窗口）。
- `GcPause` 禁 GC 临界区（RAII 维护 `vm.pause_n`，APICHECK 出口断言）；`NoGCGuard` 只禁 GC 不隐含禁 Fiber 切换；`NoSwitchGuard` 只禁 Fiber 切换不隐含禁 GC。
- `pyl_land_recover` 在异常落点按进入水位恢复 `roots_n`/`addr_roots`/`vm.co`/`ci`/栈顶，关闭被抛弃帧的 open upvalue，回收帧。

---

## 5. 编译与字节码

### 5.1 编译流水线

```text
.pyl/.py 源码
  → Lexer（缩进敏感，Tab=4 空格，UTF-8，\z 行续）
  → Parser（递归下降 + Pratt 表达式）
  → AST
  → Resolver（LEGB、global/nonlocal、Lua 风格 open/closed upvalue）
  → CodeGen（32 位寄存器字节码，当前 111 条指令）
  → Peephole（常量折叠、融合比较跳转、常量化、CALL_GLOBAL、死代码等）
  → Proto 树（常量池/子 Proto/异常表/行号/列/局部变量调试信息/IC 侧表懒建）
```

- `pyluac` 与 `pylua`/宿主库共用同一套编译器；`--plain` 输出明文 `.plc`，`--strip` 脱敏源码名/行号。
- 编译器与执行器分离：编译产物 `Proto` 可经 `serial.cpp` 序列化为 `.plc`（v28 明文 / v29 XTEA-32 + 盐值 + 完整性校验）；加载严格校验版本/CRC32/寄存器上界/upvalue 边界。
- 语言特性：`def`（`/`、`*`、仅关键字、默认值）、`class`（C3 多继承、metaclass、描述符、`__set_name__`）、`match/case`、海象、PEP 649/695、f-string、`yield from`、`try/with/finally`、`async/await`、PyLua 扩展 `?.`/`??`/`|>` 等；`async`/生成器编译为状态机（无栈协程）。

### 5.2 指令编码与指令集

```text
 31       24 23       16 15 14    7 6        0
┌───────────┬───────────┬──┬───────┬─────────┐
│  B (8)    │  C (8)    │k │ A (8) │ Op (7)  │
└───────────┴───────────┴──┴───────┴─────────┘
iABC：A/B/C + k 位；iABx：A + 17 位 Bx；iAsBx：A + 有符号 sBx；iJ：全宽 JMP
```

- 当前 `OP_COUNT == 111`（`src/pyl.h`），含加载/移动、全局/上值、属性/下标、容器构造、调用/返回/尾调用、算术/位运算/格式化、比较/融合跳转、迭代/`FORPREP`/`FORLOOP`、异常/协程、`SLICE_GET`、`UNPACK_SEQUENCE`、`TOSTR`/`TOREPR`、`CALL_KW`、`OP_MISC` 二级子操作码（`NEWSET`/`SET_INSERT`/`CLOSE`/`MISC_YIELD_FROM` 等）以及运行时特化变体（`FORITER_*`/`FORLOOP_*`/`CALL_PY_EXACT`/`CALL_NATIVE_FAST`，不落盘）。
- 寄存器窗口：每帧最多 `maxstack`（uint8）个寄存器；`EXTEND` 扩展属性名常量下标高位；`R(A)` 相对帧基址，`K(Bx)` 常量池，`Upval(n)` 闭包上值。
- **零开销异常表**：`TryBlock { start, end, handler, depth, hend }` 覆盖 `try/except/finally/with`；正常执行无指令开销；异常只存 `vm.err`/`err_pending` 或 `PylThrown`，展开时按表查 handler。
- **尾调用**：`return f(...)`（不在 `try`/`with`/生成器保护内）编译为 `OP_TAILCALL`，复用当前帧与帧槽。

### 5.3 IC、quickening 与去优化

- 字节码本身保持通用；IC 槽按 PC 懒建（`ic_map` 映射）；命中路径验证 `ic_slot_live`（`ic_epoch` + `addr` 代际）后直接取缓存值/槽位/函数。
- Quickening 把热点指令替换为特化变体（`CALL_PY_EXACT` 跳过绑定、`CALL_NATIVE_FAST` 走 `NativeFastId` 零帧分派、`FORITER_*` 按容器类型特化、`FORLOOP_II` range 快循环）；`quick_state` 饱和计数控制触发/放弃，慢路径可去优化回泛型。
- 运行时观测：`sys._ic_stats()` 返回 IC 命中/填充/失败/epoch 重置/特化/去优化/饱和计数。

### 5.4 模块与字节码装载

- `import` 依次查内建/已加载 `vm.modules`、脚本标准库/当前 `sys.path`（`script_dir` + `PYLUAPATH`）、`.plc` 缓存（邻位 `.plc`/`PYLUA_NO_PLC_CACHE`）、`.plz` 归档；`.pil` 插件经 `loadlib`/ABI 加载。
- 原生模块分两类：bootstrap 常驻核心模块（`math`/`time`/`sys`/`json`/`gc`/`serialize`/`weakref`/`zlib`/`array`/`builtins` 等）与**惰性注册**表（`_bisect`/`_heapq`/`_struct`/`_itertools`/`_datetime`/`_re`/`zlib`/`_decimal`/`_binascii`/`_cachestore`/`array`/`fiber`/`_blocking`/`_fiber_executor`/`_thread_shared`/`_os`/`_json`/`_time`/`math`/`_random` 等），首次 `import` 时在 GC freeze 保护下注册。
- 脚本标准库（`stdlib/`）在启动时装载 `_prelude.pyl` 与核心脚本模块（collections/itertools/functools 等），其余按需导入；embed 构建可把脚本库预编译进 `prelude_src.inc`。
- 模块对象 `Module { name, globals }` 登记到 `vm.modules`；模块顶层 `Proto` 经 `pyl_make_module_fn` 构造带 env 上值的闭包执行；`__main__` 模块登记到 `vm.modules`。

---

## 6. 程序执行流程

### 6.1 VM 创建与引导（`vm_create` / `vm_bootstrap`）

```text
vm_create(alloc_fn?, alloc_ud?)
  1. calloc VM；记录 c_stack_base（C 栈余量锚点）
  2. gc_registry_init()：GC 类型注册表一次性初始化
  3. 设置 alloc_fn/alloc_ud（默认 realloc/free 或 mimalloc；自定义分配器优先）
  4. 初始化 epoch（type_dict_epoch=1、ic_epoch/ic_addr/ic_young=1）、ic_check 戳、rng_state
  5. 读取 GC/调试环境变量（PYLUA_GC_*、PYLUA_IMMIX_CHUNK、PYLUA_NO_POOL、PYLUA_GC_STRESS…）
  6. gc_heap_create(vm, immix_chunk_bytes)：创建 mm::Heap（Immix 年轻代/OldSpace）
  7. 在 gc.freeze 保护下建立类型系统/builtins/modules/method_tables
  8. vm_bootstrap(vm)：
       rt_register_methods / rt_register_stdlib / rt_register_import / rt_register_loadlib
       → rt_run_prelude（异常类层级等）
       → rt_register_lru → rt_run_script_modules（collections/itertools/functools 等）
  9. pyl_event_register(vm, &vm.main_co)；gc.freeze--；返回 VM*
```

要点：bootstrap 全程冻结 GC（避免 Type/Module 等非移动对象提前晋升而持有 young movable dict 的未登记边）；`vm_create` 完成后 `main_co` 为主协程，`vm.co == &vm.main_co`。

### 6.2 从源码到执行（`pyl_run_source` / `pyl_run_proto` / `pyl_run_function`）

```text
pyl_run_source(src, len, chunkname, file?)
  1. pyl_compile(vm, src, len, chunkname, "__main__") → Proto*
       （失败返回 2；编译期可 GC，结果需 pin/RootScope）
  2. 新建模块 env（Dict），写 __name__="__main__"、可选 __file__
  3. register_main_module(vm, env)：建/登记 __main__ Module
  4. pyl_make_module_fn(vm, p, env)：建 Function + env Upvalue
  5. pyl_run_function(vm, f)：
       pyl_pcall(vm, f, ...) → 成功返回 0
       未捕获 SystemExit → exit_requested=1/exit_code，返回退出码
       未捕获异常 → 格式化 traceback（惰性帧此时才物化）、打印，返回 1
```

`pyl_run_proto` 用于 `.plc` 加载后的 Proto 执行；`pyl_run_source_env` 供 REPL 持久 env 复用。`pyl_compile` 失败或未捕获异常不破坏 VM，可继续下一次调用/REPL。

### 6.3 一次调用：`pyl_call_status` → `precall`/`push_pyframe` → `pylV_execute`

```text
pyl_call_kw(f, args, nargs, kw)
  └─ pyl_call_status：
       1. CallDepthGuard("pyl_call_kw") + ReentryGuard("pyl_call_kw", check_c_stack=false)
       2. 记 top/roots0；stack_grow 保证 func+args+余量
       3. 把 f 与 args 拷贝到 co->vs.slots[top..]（处理 args 别名栈内区间）
       4. stack_raise_top：实参成根（“传不钉”契约：此前不得重入/GC）
       5. NativeDepthGuard
       6. 纯脚本定参无 kw 且无监控 → push_pyframe 快路；否则 precall 分派
       7. 若为脚本帧：ExecDepthGuard + pylV_execute(pc, entry_ci)
          否则 native/bound/class/descriptor 等直接在 precall 内执行
       8. 收缩栈到 top、恢复/返回；PylThrown 捕获时弹到 entry、恢复 roots0、返回 1
```

`precall` 负责识别调用目标：Python 函数/生成器、native、Bound、Type 构造（含原地 `__init__` 帧）、描述符 `__get__`/`__set__`、元类 `__call__`、dunder 回退等；必要时调用 `pyl_call` 重入脚本（如描述符/元类）。`push_pyframe` 校验 `active_frames < PYL_MAX_FRAME_DEPTH`、计算 `frame_need = nargs + 2 + maxstack`、分配/绑定参数（位置、仅位置、默认值、仅关键字、`*args`/`**kwargs`）、写入 `Frame` 并更新 `co->ci/base/proto/pc`。

### 6.4 解释器主循环 `pylV_execute`

```text
pylV_execute(vm, pc0, entry_ci)
  ├─ 记录 pause_depth0 / entry_co / roots_n0 / addr_root_n0 / mon_cb0 / reentry_seq++
  ├─ 取 ci/base/proto/pc；ext=0；inject_pending=err_pending
  ├─ 调度：
  │   GCC/Clang computed-goto：disp[128] / disp_fast / disp_mon（按 mon_active 切换）
  │   其它：switch-case 标准路径
  ├─ 指令循环：
  │   DISPATCH_NEXT：取 inst/op，pc++，跳转
  │   SAVE_PC：只在可能抛错/重入/GC 慢路径写 ci->saved_pc
  │   快路径：寄存器数值/位运算/比较/跳转/常量/IC 命中
  │   慢路径：
  │     - 调用 precall/pyl_call（重入脚本/native/描述符/类构造）
  │     - 分配容器/字符串/闭包/迭代器
  │     - 属性/下标/全局 IC miss 填充/慢路径
  │     - 异常 raise/unwind（TryBlock 查 handler）
  │     - GC safepoint / 回边 poll / JIT try_run
  │     - 监控事件/quickening 特化
  │   VM_BREAK：重取 ci/base/proto（stack_grow/重入/GC 可能改变帧/栈）
  │   RETURN：关闭 open upvals、收缩栈、写回结果、弹帧；TAILCALL 复用帧
  │   OP_YIELD：保存 pc/状态，返回 ExecOutcome{yielded=1}
  └─ 异常：vm.err_pending 或 PylThrown 收口为 ExecOutcome；落点由调用方处理
```

关键点：

- **双调度表**：`disp_fast` 为普通解释路径，`disp_mon` 为监控/调试路径；`VM_BREAK` 在 `vm.mon_active` 变化时切换表，并在任何可能改变 `vm.co/ci/base/proto` 的慢路径后重新取局部变量。
- **IC 快路径**：属性读/写、全局读/写、下标 dict、方法 `SELF`、`CALL` 等在指令内先查 `ic_slot_live` 并验证 key/version/shape，命中直接取值/槽位/函数；miss 走通用 `pyl_getattr/pyl_setattr/...` 并回填 IC。
- **Quickening**：`CALL`/`FORITER`/`FORLOOP` 等慢侧按计数改写为特化变体；监控/GC/异常/类型变化时走泛型或去优化。
- **异常表**：`raise`/原生 `PylThrown` 落点查当前帧 `TryBlock`，匹配则恢复到 handler（栈收缩到 `depth`、`pc=handler`），否则弹帧继续向外；`finally`/`with` 通过 `TryBlock` 的 `hend` 合并点实现。
- **Safepoint**：分配/重入 handler 尾部调用 `gc_safepoint_blocked`；回边 `gc_due` 单字快判后进 `gc_safepoint`；GC 可能搬迁对象/重入终结器，之后必须 `VM_BREAK` 重取指针。
- **JIT 桥接**：负偏移 `OP_JMP` 回边满足条件时调用 `pyl_jit_try_run`；编译/进入 JIT 后生成代码返回 `next_pc`，VM 从该 PC 继续解释；JIT Guard bail 回解释器按快照重执行。
- **监控/调试**：`mon_active/mon_frames/mon_any` 热判；监控路径用独立调度表并派发 LINE/CALL/RETURN/EXCEPTION 等事件；未启用时开销接近零。

### 6.5 原生调用边界与异常落点

- 原生函数签名 `Value fn(VM&, uint32_t args_base, int nargs, Handle<Dict> kw)`；实参位于 `vm.co->vs.slots[args_base..]`，返回值直接返回；`NativeMode` 区分 `SYNC`/`COOPERATIVE`/`BLOCKING`；`NativeFastId` 为热内建提供零帧分派。
- `NativeDepthGuard` 记录 `vm.native_depth`，防止 native 跨层 yield/重入越界；`NoSwitchGuard` 禁止 Fiber 切换；`NoGCGuard`/`GcPause` 控制 GC 窗口。
- 原生调用脚本（dunder、descriptor、`pyl_call`、`pyl_call_kw`、`pyl_hash`、`pyl_eq`、`pyl_strvalue`、`dict_set`、`pyl_import_module` 等）可能**重入**、分配、触发 GC、抛 `PylThrown`、切换 Fiber；原生代码必须：
  1. 活值用 `Root<T>`/`Handle<T>`/`RootScope::Slot`/地址锚根；
  2. 不跨可能重入点缓存 `GCObject*`/`Value* base`/`Str*` 裸指针；
  3. 结果写回栈槽或根槽后再继续；
  4. 在长循环中调用 `pyl_gc_poll`；
  5. 不把 C++ 异常穿越 `pyl_*`/插件 ABI 边界；插件 ABI 用 `raise*` + `pending` 查询，宿主边界统一重抛。
- `pyl_pcall`/`pyl_pcall_native` 捕获 `PylThrown` 后调 `pyl_land_recover`：恢复 `roots_n`/`addr_roots` 水位、弹掉半压帧、关闭 upvalue、收缩栈顶、清 `errors()` 临时错误栈；再返回错误值/状态。`pyl_call_kw` 把 `pyl_call_status` 的错误转成 `pyl_prepare_throw` + `PylThrown` 抛给外层落点。

### 6.6 生成器、Fiber 与 async 切换流程

**栈式 Fiber（`fiber.Fiber`/`GreenThread`）**：

```text
pyl_resume(co, arg/throw?)
  ├─ CallDepthGuard/ReentryGuard
  ├─ 保存 caller 状态（vm.co、resume_top、根水位、last_exc、监控回调掩码）
  ├─ 切到 co 的 FiberContext（独立 C 栈）
  ├─ coroutine_entry_body：
  │    首次：惰性建帧（push_pyframe）→ pc=proto->code
  │    循环：pylV_execute(start_pc, frame_stack_base)
  │      ├─ yielded：保存 co->pc/ci/status/yield_value → 切回 caller
  │      ├─ err_pending：记录异常/结束
  │      └─ 正常返回：co 结束，执行 finally/cleanup/PEP479 处理
  └─ 切回 caller：恢复 vm.co/根/监控/异常状态；返回 yield_value 或抛异常
```

**无栈生成器/`async` 协程**：

- 无 `FiberContext`；`pyl_resume` 直接在当前 C 栈调用 `coroutine_entry_body`，每次 `pylV_execute` 执行到 `yield` 返回 `ExecOutcome{yielded=1}`，状态留在 `Coroutine`（`pc/ci/yield_value`）；下次 `resume` 从 `co->pc` 继续。
- `yield from` 编译为 `MISC_YIELD_FROM` 单指令/委托协议；`async def`/`async with`/`async for` 编译为生成器状态机，由 `asyncio` 的 Task/Future 驱动。
- 限制：原生回调边界不能切出（`fiber_check_can_suspend`/`NoSwitchGuard`）；主纤程不能 `yield_`；栈式生成器不能被调度器调度；Fiber 切换保存/恢复 SIMD/FPU 控制状态（MXCSR/FPCR）。

### 6.7 异常与 traceback 流程

```text
pyl_error(vm, EXC_*, msg) / 脚本 raise
  ├─ 设置 vm.err / err_pending（或抛 PylThrown）
  ├─ 解释器当前指令/慢路径捕获 → 查当前帧 TryBlock
  │    ├─ 命中 handler：收缩栈到 depth、pc=handler、清 err_pending → 继续
  │    └─ 未命中：弹帧、关闭 ≥base 的 open upvalue、恢复 caller 栈顶/根水位
  ├─ 到 native/宿主边界：pyl_call_status 返回 1 / pyl_pcall 捕获 PylThrown
  │    └─ pyl_land_recover 恢复 roots_n/addr_roots/ci/stack，返回异常值
  └─ 到顶层 pyl_run_function：
       ├─ SystemExit → exit_requested/exit_code
       └─ 其它：物化 tb_frames（行号/源码行/调用栈）→ 打印 → 返回 1
```

- traceback 采用**惰性物化**：unwind 期只追加 `TbFrame` 记录，不格式化/不读源码；捕获或顶层打印时才格式化，减少正常路径开销；递归打印 `cause/context` 可能执行用户 `__str__`，使用独立缓冲防 `vm.tb` 重入 UAF。
- 异常对象支持 `__cause__`/隐式 `__context__`/`__suppress_context__`/`add_note`；`RERAISE` 与 `with`/`finally` 通过异常表合并点处理。

### 6.8 GC 触发流程

```text
分配点 gc_alloc → Heap::try_allocate / try_allocate_nozero
  ├─ 成功：返回未根对象（调用方立即写栈/根槽）
  └─ 失败：零分配抛预置 MemoryError；置 oom_pending（下一安全点 gc_full）

安全点（handler 尾 / 回边 poll / 调用点 / pyl_gc_poll / gc.collect）
  ├─ gc_due 快判：eval_breaker 单字 + young_used 水位（gc_backedge_state）
  ├─ 到期 → gc_safepoint：
  │    ├─ 处理弱回调/终结器（先 drain weak_pending，防重入回收窗）
  │    ├─ minor：Immix 复制/晋升（写回根/记忆集/容器槽；IC young epoch++）
  │    ├─ major 增量：标记步进/三色屏障/记忆集/原子阶段/按预算清扫（IC addr epoch++）
  │    └─ 更新阈值/水位/breaker；GC 可能重入终结器 → VM_BREAK 重取 ci/base/proto
```

### 6.9 模块导入流程（简要）

```text
import name
  ├─ 已加载？返回 vm.modules[name]
  ├─ 内建/惰性原生模块？rt_lazy_register_native_module（freeze 保护）
  ├─ 查 sys.path / script_dir / PYLUAPATH：
  │    ├─ .pyl/.py：读源码 → pyl_compile → 可选写 .plc 缓存
  │    ├─ .plc：serial 反序列化（v28/v29 校验）
  │    ├─ .plz：zip 条目/内嵌 .plc/.pil
  │    └─ .pil：loadlib（ABI 版本/布局校验，句柄表）
  ├─ 创建 Module/env，登记 vm.modules[name]（循环 import 可见部分模块）
  ├─ 执行模块顶层 Proto（pyl_call）→ 绑定导出
  └─ 失败：清理半初始化模块/异常传播
```

### 6.10 VM 销毁流程（`vm_destroy`）

按依赖顺序收口（源码 `rt_lifecycle.cpp:766`）：

```text
shutdown_state = STOPPING
  → pyl_threads_note_vm_destroy（清除指向本 VM 的等待登记）
  → pyl_fiber_executor_destroy（先停/join executor worker，再销毁其事件/唤醒引用）
  → pyl_aio_destroy（per-VM aio 底座：closed 标志、停就绪线程、取消在途、关 pollfd/self-pipe）
shutdown_state = CANCELLING
  → free script_dir；释放 weak_pending；prof_destroy；pyl_zip_destroy；mon_destroy
shutdown_state = DRAINING
  → pyl_blocking_destroy；释放 VM 自有块缓冲（tb/tb_frames/main_co.roots/diag_cache）
  → gc_free_all（释放所有 GC 对象，执行 free 钩子；T_PLUGIN free 在插件状态销毁前）
  → gc_heap_destroy（Heap destroy_all/arena）
  → rt_fiber_green_destroy；pyl_event_unregister/destroy；pyl_fiber_ctx_destroy_main
shutdown_state = DESTROYING
  → pyl_vm_state_destroy（插件私有状态，在 gc_free_all 之后）
  → pyl_plugin_types_destroy；abi_handles_destroy；释放 main_co 栈/strtab/co_roots/memviews/帧页
shutdown_state = STOPPED → free(VM)
```

### 6.11 端到端流程总览

```text
CLI/宿主启动
  → vm_create：分配器/epoch/GC Heap/类型系统/bootstrap（prelude + 核心脚本模块）
  → pyl_compile / 加载 .plc：Lexer→Parser→Resolver→CodeGen→Peephole→Proto
  → 建 __main__ Module/env → Function(upval env)
  → pyl_run_function → pyl_pcall → pyl_call_status → precall/push_pyframe
  → pylV_execute：
      字节码解释（IC/quickening/computed-goto）
      调用/返回/尾调用/异常表/生成器/Fiber/async
      分配 → safepoint GC（Immix/OldSpace/增量 major）
      回边 → JIT 热循环编译/执行/Guard bail/Bridge
      回边 → GreenThread 抢占/事件/定时
  → 返回/未捕获异常/SystemExit → traceback/退出码
  → vm_destroy：停并发/IO → GC 全清 → 插件状态/句柄/栈/Heap → 释放 VM
```

---

## 7. 重入限制与安全边界

“重入”指 **C++/native 代码执行期间再次进入脚本执行**（dunder、描述符、迭代、插件回调、`pyl_call`、导入、排序 key、JSON default、正则 repl、生成器 resume 等），或**脚本/回调再次进入 C++ 执行层**。PyOnLua 用多层硬上限 + 精确根纪律 + 静态门禁控制重入风险。

### 7.1 三层深度硬上限

| 守卫 | 常量/默认 | 作用 | 越界行为 |
| --- | --- | --- | --- |
| Python 帧深度 | `PYL_MAX_FRAME_DEPTH = 10000` | 纯 Python 帧递归（`push_pyframe`/`active_frames` 检查） | 抛可捕获 `RecursionError`（`EXC_RECURSION`） |
| C++ 调用入口嵌套 | `PYL_MAX_CALL_DEPTH = 512`（`CallDepthGuard`） | `pyl_call_kw`/`pyl_pcall`/`pyl_resume`/插件桥/`precall` 等 C++ 调用入口 | 抛 `RecursionError`（"maximum recursion depth exceeded (...)"） |
| 重入深度 | `PYL_MAX_REENTRY_DEPTH = 512`（`ReentryGuard`） | dunder 算术、描述符 get/set/del、插件 trampoline、`pyl_call_kw`/`pyl_pcall` 等重入路径 | 抛 `RecursionError`（"maximum recursion depth exceeded in reentry (...)"） |
| C 栈余量 | `PYL_C_STACK_MARGIN = 256 KiB`；无线程栈边界查询时锚点回退 `PYL_C_STACK_BUDGET = 512 KiB` | 任何经 C++ 调用链展开的重入在撞 OS 栈前先拒绝 | 抛 `RecursionError` |
| VM 值栈 | `PYL_MAX_STACK = 1024 * 1024` 槽 | 单协程寄存器/实参栈硬上限 | 抛 `RecursionError`/栈溢出错误（`vm_coro.cpp`） |
| 用户 API 记录 | `sys.setrecursionlimit` 默认 1000 | 仅记录 API 值；**实际安全上限由上述硬守卫把守** | 不直接放宽硬上限 |

守卫均为 RAII（`CallDepthGuard`/`ReentryGuard`），异常展开自动递减；`sys.getrecursionlimit` 返回记录值，`sys.setrecursionlimit` 只改记录值（防止误以为可无限放大递归）。

### 7.2 会触发重入的入口（非穷举）

- 运算符 dunder：`__add__/__radd__/__sub__/__mul__/__truediv__/__floordiv__/__mod__/__pow__/__and__/__or__/__xor__/__lshift__/__rshift__/__neg__/__pos__/__invert__/__abs__/__eq__/__ne__/__lt__/__le__/__gt__/__ge__/__hash__` 等（`vm_arith.cpp` 有 `ReentryGuard("dunder_arith")`）。
- 描述符：`__get__/__set__/__delete__`、`property` getter/setter/deleter（`obj_attr.cpp` 有 `ReentryGuard`）。
- 容器/迭代协议：`__iter__/__next__/__len__/__getitem__/__setitem__/__contains__/__bool__/__str__/__repr__/__format__/__index__` 等。
- 类/类型：元类 `__call__`/`__new__`/`__init__`/`__init_subclass__`/`__set_name__`、类属性修改触发的 hook。
- 标准库回调：`sorted(key=...)`、`min/max(key=...)`、`json` default/object_hook、`re.sub(repl=...)`、`list.sort(key=...)`、`import` 钩子、`atexit`/weakref 回调、`gc` 终结器。
- 插件/宿主：`.pil` 回调、`loadlib` 的 `pcall`/trampoline、`ext_trampoline`/`pyl_ext_plugin_call`、Aio `aio_post` 回调、Fiber/executor 任务函数。
- 生成器/Fiber：`pyl_resume` 进入脚本帧、`throw/close`、`yield from` 委托。

### 7.3 重入安全规则

1. **根纪律（必须）**：跨任何可能重入/GC 的调用，活值必须放入：
   - `Root<T>`/`Handle<T>`/`RootScope::Slot`（`Coroutine::roots` 精确根槽）；
   - 地址锚根 `Root<Value>(RootLocalTag{}, vm, local)`（GC 搬迁就地写回局部 `Value`）；
   - `IterGuard`（迭代器跨 `pyl_call` 的根）；
   - 或插件 ABI 句柄（临时句柄属于当前调用帧，跨调用保存用 `handle_retain` 升级持久句柄）。
   禁止跨重入点持有裸 `GCObject*`/`Str*`/`List*`/`Dict*`（可搬对象会被 minor 搬迁/回收）。
2. **传不钉契约**：`pyl_call_status` 进入后到 `stack_raise_top` 之间不得有任何重入/GC；实参复制到栈后才成为根。native 代码调用 `pyl_call` 前把实参准备好，调用后从根槽/栈重取。
3. **写回与重取**：解释器结果在到达下一个 safepoint 前写回 `base[]`；重入/`stack_grow`/GC/`VM_BREAK` 后必须重取 `ci/base/proto/pc`；原生入口禁止跨调用缓存 `base` 裸指针，写回使用恒稳 `Frame`/`dst` 槽下标。
4. **根作用域 LIFO**：`RootScope` 构造记 `roots_n` 水位，析构/异常落点截回；`pyl_land_recover` 按进入水位兜底恢复被抛弃帧的根/地址锚链；不要跨 `pyl_call` 保留指向已析构 `Root` 槽的 `Handle`。
5. **协程归属**：`RootScope` 属于创建它的 `Coroutine`；`pyl_resume`/内联 resume 切换 `vm.co` 后根区随协程走；跨协程持久值用宿主 `Engine::hold`/插件持久句柄；不要在协程 A 创建 `RootScope` 却在协程 B 析构。
6. **禁止区守卫**：
   - `NoGCGuard`：确定不会触发 GC/重入的短窗口内才可持裸指针；不隐含禁 Fiber 切换；
   - `GcPause`：显式禁 GC 临界区（RAII 维护 `pause_n`，APICHECK 出口断言）；
   - `NoSwitchGuard`：禁止 Fiber 切换/抢占（不隐含禁 GC）；
   - `fiber_check_can_suspend`：原生回调边界（如 `sorted(key=...)`、`__repr__`/`__eq__`/`__hash__`、`NoSwitchGuard` 内）禁止 `yield_`/`sleep(>0)`/`wait_fd`，拒绝后 Fiber 以异常结束，不污染状态。
7. **C++ 异常边界**：内核 `PylThrown` 不穿越 `pyl_*` 公开边界/插件 C ABI；插件 ABI `raise*` 为非抛出语义 + `pending` 查询，宿主在 `ext_trampoline`/`pyl_ext_plugin_call` 边界统一重抛；`pyl_pcall`/`pyl_pcall_native` 落点恢复 VM 状态后返回错误。
8. **插件句柄**：`pyl_value` 对象值经 per-VM 句柄表（临时句柄帧内栈式截断、持久句柄显式 `handle_retain`/`handle_release`）；句柄本身是 GC 根，搬迁就地更新；代际位防 ABA；旧 v7 `roots_mark/push/release` 与 pin/unpin 已删除。
9. **长 native 循环**：必须周期性 `pyl_gc_poll(vm)`（含 `gc_safepoint`/事件派发），否则分配只增不减、事件/中断/抢占不响应；不要在长循环里持有裸 `GCObject*` 跨越 `pyl_gc_poll`。
10. **线程边界**：VM/对象/句柄均属单 OS 线程；跨线程只通过 `threads.channel`（serialize v4 拷贝）、`thread_shared` 原生共享区/同步对象、executor/blocking 完成表 + AioWake；不能跨 VM 传 `GCObject*`/`RootScope`/`Handle`。

### 7.4 静态门禁与动态验证

`build.sh check` 中的相关门禁：

| 门禁 | 作用 |
| --- | --- |
| `tools/trav_check.py` | R1–R25：GC 遍历覆盖、`_tmp` 构造窗、`StrBuf` 登记、OP 体裸 `base` 写、`pyl_new_tuple`、摘根后使用、半建窗清字段、指针置空、冗余 pin、未用 `_str` 变体、裸 pin 白名单、只传不留、调用入口前序、`setjmp` 恢复、native 下标 `nargs`、重入闭包交叉校验、`T_STR` 分配门禁等 |
| `tools/reentry_ptr_check.py` | 重入/裸指针纪律（OP 体/跨重入缓存裸指针检查） |
| `tools/safepoint_check.py` | `gc_check`/`gc_safepoint`/`pyl_gc_poll` 允许位置 |
| `tools/check_ptr_hygiene.py` | 指针悬垂/重分配/判空检查 |
| `tools/r16_r17_controls.py` / `tools/r26_barrier_controls.py` | 门禁规则阳性/阴性对照与屏障控制 |
| `tools/reentry_map.py` | 基于调用图闭包的函数重入判定（`--why <fn>` 查询） |

动态验证：`PYLUA_GC_STRESS=1` + `PYLUA_GC_POISON=1` + `PYLUA_GC_GUARD=1`、`./build.sh apicheck`（根水位/LIFO/死区/GC 不变式断言）、`PYLUA_ALLOC_FAIL_NTH`/`PYLUA_ALLOC_FAIL_HARD`（OOM 注入）、`PYLUA_CRASH_DUMP` 小型转储。

### 7.5 常见重入错误（反例）

| 反例 | 问题 | 正确做法 |
| --- | --- | --- |
| `Str* s = ...; pyl_call(...); use(s->data)` | `pyl_call` 可触发 GC/minor 搬迁，`s` 悬垂 | 用 `Root<Str>`/`Handle<Str>` 或 `Root<Value>`，调用后 `root.get()` 重取 |
| `Value* base = ci->base; ... 分配/调用 ...; base[A] = x` | `stack_grow`/重入可能平移栈/换帧 | 用 `ci`/`dst` 槽下标写回，重入后重取 `ci->base` |
| 在 `NoGCGuard` 内调用 `pyl_call`/用户回调 | 重入会违反禁 GC 窗口/触发断言 | 只在纯 C++ 无回调短窗口使用；回调前退出/改用 `RootScope` |
| 跨 `pyl_call` 持有 `RootScope::Slot` 指向的 `Handle` 在 `RootScope` 析构后使用 | 根槽已截断/复用 | 生命周期内使用或提升为持久根/句柄 |
| 在 `sorted(key=...)`/`__repr__` 回调里 `gt.sleep`/`yield_` | 原生回调边界禁止切出 | 改脚本层排序/显式状态机；或原生层返回后再协作等待 |
| 插件跨调用保存临时 `pyl_value` 不 retain | 临时句柄在调用返回时失效 | 用 `handle_retain`/`handle_retain_slot` 持久句柄，结束 `handle_release` |
| `dict_set` 处理 `Str*` 键未用 `dict_set_str` | 通用路径可能调用实例 `__hash__`/`__eq__` 重入，参数需自保 | 键静态为 `Str*` 用 `_str` 变体（不重入）；实例键用 `Root`/`Handle` |
| 长 native 循环不调 `pyl_gc_poll` | 内存不回收、事件/中断不响应 | 每 N 次迭代 `pyl_gc_poll`，循环内活值根化 |
| 跨 VM 线程传 `GCObject*`/`Handle`/`RootScope` | 每 VM 独立堆/句柄表，跨线程访问 UB | 用 `threads.channel`/`serialize` 或 `thread_shared` id/name |

---

## 8. 性能优化方向

### 8.1 解释器 / 字节码 / IC

- **调度循环**：GCC/Clang 下 `computed-goto` + `disp_fast`/`disp_mon` 双表；`DISPATCH_NEXT` 内联取指/跳转；`SAVE_PC` 只在慢路径写内存；`VM_BREAK` 仅在必要时重取帧/栈。可继续关注：热指令代码布局/分支预测、`OP_MISC` 二级分派冷热分离、减少每指令检查（如 `mon_any` 快判）。
- **Quickening 与 IC**：扩展/精细化 IC kind、提升命中率、降低 IC 槽内存/校验成本；热点 `CALL`/`FORITER`/`FORLOOP` 特化；`NativeFastId` 零帧分派；注意 epoch 失效/去优化与特化饱和策略，避免为低频路径付出填充成本。
- **字节码/编译器**：peephole 常量折叠、融合比较跳转、`ADDI/SUBI/MULI`/`IADDI` 等立即数算术、`TOSTR/TOREPR`、`UNPACK_SEQUENCE`、`SLICE_GET`、`CALL_KW`、`FORLOOP_II`；控制 `maxstack`/寄存器复用、减少 `EXTEND`/临时 `MOVE`；`TAILCALL` 复用帧；避免生成大而冷的 `MISC` 分支。
- **值表示快路径**：int48/double 零装箱、单例直接比较、`Value` 按值传递；减少 `pyl_call` 包装/`Handle` 根槽开销；小整数/单字符驻留缓存。

### 8.2 内存 / GC

- **分代与停顿**：Immix 年轻代复制/晋升、老年代非移动分箱、增量 major 分片/预算；`gc.stats()` 观测 `minor_pause/major_step/gc_pause_pct/alloc/reclaim/copy/promote`；通过 `PYLUA_GC_*` 调 young/old 阈值、步进倍率、major 增长参数（软配置运行时安全优先，见 [GC配置](GC配置.md)）。
- **减少分配与扫描**：小对象内联容量（List/Instance/ByteArray 由 `h.size` 推出）、原始块页（≤512 B 裸块池化/复用）、字符串 ASCII 标志/码点长度槽/可选侧表、驻留池、`StrBuf` 块分配对齐、`ListStrat` 跳过标量扫描、`T_STR` 可搬减少老年代碎片。
- **精确根/安全点**：分配点不触发 GC、C 栈不扫描；减少无谓 safepoint/根操作；native 长循环显式 `pyl_gc_poll`；避免跨 safepoint 裸指针导致的保守处理/悬垂。
- **大对象/峰值**：年轻代 `young-large` 直接晋升、老年代 arena 回收/保留策略、payload 记账；大块数据尽量走 `thread_shared`/`memoryview` 避免复制。
- **分配器**：release 默认 mimalloc；自定义 `alloc_fn` 可选；关注跨堆回落（CRT/插件）与 `mi_is_in_heap_region`。

### 8.3 编译器 / 标准库 / 原生快路径 / SIMD

- **编译期**：窥孔/常量折叠/死代码、quickening 特化、`.plc` 缓存与懒模块注册（减少子 VM/启动 bootstrap 成本）；embed 预编译 `prelude_src.inc`。
- **原生内核**：热点方法用 `NativeFastId` 零帧分派；`dict_get_str`/`dict_set_str` 等非重入变体；容器/字符串/迭代器专用内核（`_bisect`/`_heapq`/`_itertools`/`_datetime` 等）；减少 Python 回调次数，批量 C++ 循环。
- **SIMD 层**：`src/simd` 运行时分派（x86 SSE2/AVX2/AVX-512、ARM NEON/SVE/SVE2、Scalar）；用于 UTF-8 校验/计数、ASCII 大小写/字符类、字节/子串查找/计数、`bytes_equal`、`hash_bytes`、GC 批量扫描、Immix 位图、int48 求和、SwissTable 16B 匹配、词法 4 字符扫描；新增快路径按长度阈值/回退标量并覆盖全后端测试（见 [SIMD 文档](simd向量库性能优化使用说明与示例.md)）。
- **专项库快路径**：JSON（yyjson）、regex、base64（独立 AVX2）、zlib/CRC32、serialize v4、SQLite/DB 驱动、`hashlib` OpenSSL/SHA-NI；尽量把算法级多遍扫描/逐字符 `StrBuf` 改为单遍收集+定长直填。

### 8.4 JIT

- **现有能力**：热循环回边触发（32 次）、IR 管线（Peeling/GVN/LICM/intbounds/DCE、线性扫描 regalloc、虚拟元组、List 策略拆箱、Trace-time 内联、Guard/Bailout/Side-Exit Bridge、逃逸元组快路径分配）；旧版模板 JIT 回退；x86-64 运行时接入，ARM64 发射器仅单测（实验性）。
- **优化方向**：扩展 IR 前端指令/类型覆盖（更多 int 比较/循环形态/内联/容器操作，减少 `compile FAIL`）；提高 Guard/Bridge 命中与减少 bail；完善寄存器分配/溢出/PHI 移动；虚拟元组逃逸分析与分配快路径泛化；List/其他容器策略扩展；ARM64 运行时接入与真机验证；JIT 与 quickening/IC/GC 安全点协同；`PYLUA_JIT_DEBUG=1` 观测编译路径与失效原因（详见 [JIT 文档](jit实时编译性能优化使用说明与参考示例.md)）。
- **注意**：JIT 是可选实验特性，需保持 `PYLUA_JIT=0/1` 语义一致；不要把 JIT 当作所有循环的默认保证（当前仅部分形态成功编译）。

### 8.5 并发 / 异步 / 跨线程

- **每线程独立 VM**：内核零锁；`threads` 子 VM 池化复用（非守护、重置模块/GC 状态）；`executor` 常驻 worker 池；`blocking` 原生阻塞任务经 FiberEvent/AioWake 唤醒；`thread_shared` 共享 Buffer/Array/无锁 MPMC Queue/SharedMap/同步对象。
- **异步 I/O**：`core/aio.cpp` 平台最优后端（Win IOCP + WSAPoll 就绪线程 / Linux epoll / BSD kqueue / select 后备）；`asyncio` 单线程协作；`threads.arecv/ajoin`、`greenthread.Future` 完成源在 `_run_once` 顶部 drain，空闲 poll 阻塞，无轮询。
- **优化方向**：减少跨线程 `serialize` 拷贝（大块数据走 `thread_shared`）、合理选择 worker 数/队列容量、避免阻塞 VM 线程（`time.sleep`/阻塞锁会停住同 VM 所有 Fiber）、减少 Fiber 切换/事件唤醒开销、关注 AioWake 引用与事件队列容量、保持 `thread_shared` 区域生命周期正确。

### 8.6 嵌入 / 插件

- **宿主 API**：`pylua::Engine` 直接调用/`call_async`/STL 自动转换/`hold` 持久根；减少边界重复转换；长宿主回调中调 `gc_poll()`。
- **插件 ABI v12**：C99 71 槽 + `pyl_value` 句柄；批量数据用 `bytes_copy`/`str_copy`/缓冲视图减少拷贝；跨调用值用持久句柄；避免在插件热路径频繁创建/释放句柄；插件内长循环 `api->gc_poll`。
- **模块装载**：懒原生模块注册/脚本 stdlib 按需导入减少启动；`.plc` 缓存加速重复加载；`.plz` 打包分发。

### 8.7 测量与门禁

- **基准**：`benchmarks/vs_cpython/run_compare.py` 与 `docs/性能对比_*.md`；`benchmarks/bench_*.pyl`；同一机器/构建档/输入做 A/B；记录校验和确保语义一致。
- **正确性/压力**：`build/tests`、`tests/suite`（含 JIT/SIMD/GC/Fiber/asyncio/thread_shared 用例）、`PYLUA_GC_STRESS=1 PYLUA_GC_POISON=1`、`./build.sh apicheck`、`./build.sh check` 静态门禁、`PYLUA_ALLOC_FAIL_NTH` OOM 注入、`PYLUA_CRASH_DUMP`。
- **优化优先级建议**（按收益/风险）：先修热路径/算法级多遍扫描（单遍、预分配、避免 `StrBuf` 逐字符）与高频 IC/quickening 命中；再调 GC 参数/减少分配/内联容量；其次扩展 JIT/IR 与 SIMD 快路径；任何优化必须带回归/边界用例并通过 JIT on/off、GC stress 与 APICHECK，避免以语义偏差换性能。

---

## 9. 参考与索引

- 核心源码：
  - `src/pyl.h`：`Value`/`Op`/`Proto`/`Function`/`Frame`/`FrameStack`/`ValueStack`/`Coroutine`/`VM`/守卫/限制/ABI 声明。
  - `src/vm/vm_exec.cpp`：`pylV_execute` 调度循环、IC/quickening、异常表、JIT 触发。
  - `src/vm/vm_call.cpp`：`pyl_call`/`pyl_call_status`/`precall`/`push_pyframe`/`pyl_land_recover`。
  - `src/vm/vm_coro.cpp`：生成器/Fiber resume/yield/`pyl_run_*`。
  - `src/vm/vm_arith.cpp`、`vm_exc.cpp`、`vm_fiber.cpp`、`fiber_*.cpp`。
  - `src/runtime/rt_lifecycle.cpp`：`vm_create`/`vm_destroy`/`vm_bootstrap`/惰性原生模块。
  - `src/core/gc.cpp`、`src/mm/*`：GC façade、Heap/Immix/OldSpace/原始块页/精确根扫描。
  - `src/compiler/*`：Lexer/Parser/Resolver/CodeGen/Peephole/serial。
  - `src/core/strfind.h`、`obj_dict.cpp`、`obj_attr.cpp`、`obj_containers.cpp`、`methods_*.cpp`：快路径/IC/容器/字符串。
  - `src/jit/*`、`src/vm/vm_jit.cpp`：可选 JIT 管线与运行时。
  - `src/simd/*`：跨架构 SIMD 基础层。
- 文档：
  - [技术方案](../技术方案.md) · [内存管理](内存管理.md) · [精确根与safepoint](精确根与safepoint.md) · [字节码规范](字节码规范.md) · [语言规范](语言规范.md) · [GC配置](GC配置.md)
  - [Fiber_用户态纤程_使用示例](Fiber_用户态纤程_使用示例.md) · [asyncio使用说明与示例](asyncio使用说明与示例.md) · [多线程使用说明与示例](多线程使用说明与示例.md) · [executor使用说明与示例](executor使用说明与示例.md)
  - [jit实时编译性能优化使用说明与参考示例](jit实时编译性能优化使用说明与参考示例.md) · [simd向量库性能优化使用说明与示例](simd向量库性能优化使用说明与示例.md)
  - [插件开发](插件开发.md) · [嵌入指南](嵌入指南.md) · [已知问题](已知问题.md) · [代码审核_src_2026-12-28](代码审核_src_2026-12-28.md)
- 测试：`tests/test_all.cpp`、`tests/suite/`（语言/标准库/GC/Fiber/asyncio/JIT/SIMD/thread_shared 等）、`benchmarks/`。

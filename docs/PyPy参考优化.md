结合当前仓库的现状（[`src/vm/vm_jit.cpp`](file:///d:/RSocket/PyOnLua/src/vm/vm_jit.cpp) 已有 ~4000 行 x86-64 单循环模板 JIT，[`src/core/shape.cpp`](file:///d:/RSocket/PyOnLua/src/core/shape.cpp) 已有 Hidden Class/Shape，[`src/mm/`](file:///d:/RSocket/PyOnLua/src/mm) 已有可移动 Immix 年轻代 + 精确根 + 显式 Safepoint，且 [`docs/语言规范.md`](file:///d:/RSocket/PyOnLua/docs/语言规范.md) 明确**不承诺 100% CPython 兼容**），以下从 **PyPy 可借鉴的 JIT 优化**、**当前脚本功能可精简/限制项** 和 **分阶段实施计划** 三部分给出方案。

---

## 一、现状诊断：当前 `vm_jit.cpp` 与 PyPy 的核心差距

当前 [`vm_jit.cpp`](file:///d:/RSocket/PyOnLua/src/vm/vm_jit.cpp) 已经做对了三件事：**NaN-Boxing 零装箱数值**、**`compile_cached_impl` 数值寄存器常驻 + 冷路径 `BailStub` 写回**、**与精确 GC Safepoint 协同**。但距离 PyPy 的核心收益还有 5 个结构性差距：

1. **无中间表示（IR）与优化 Pass**：字节码 1:1 直译 x86-64，没有循环不变量外提（LICM）、冗余 Guard 消除、整数范围分析（每条算术都在循环内重复 `emit_fits48`）。
2. **无跨调用内联**：`supported()` 遇到任何 `OP_CALL` / 方法调用 / 属性 `@property` / dunder 直接拒编译，并把该循环永久打标 `0x80000000u` 放弃。
3. **无 Loop Peeling（首轮剥离）**：非 cached 模式下，`GETFIELD`/`SETFIELD`/`GETGLOBAL`/`FORLOOP_LIST` 每轮迭代都要重复检查 `ic_slot_live`、`kind`、`shape`、`mro_epoch`、`mro_stamp`、`slot_cap`、元素 tag。
4. **无逃逸分析（Virtuals）与 JIT 内分配/写屏障**：循环内只要出现临时 `Tuple`/`Instance`/`Iter` 就无法编译；`SETTABLE`/`SETFIELD` 遇到堆指针写入直接 bail（因为未内联写屏障）。
5. **无 Side-Exit 桥接（Bridge）与通用寄存器分配**：cached 模式硬编码 8 GPR + 4 XMM 且不支持 spill；任何 guard 失败都退回解释器，没有热分支桥接。

---

## 二、参考 PyPy：哪些 JIT 优化最值得借鉴（及不该照搬的）

> **先说不该照搬的**：不要照搬 PyPy 的 **RPython 元追踪（Meta-Tracing）**。PyOnLua 是手写 C++20 寄存器 VM，直接做 **Bytecode Trace / Region → 线性 SSA IR → 优化 Pass → x86-64/ARM64 后端**（融合 PyPy 优化器思想 + LuaJIT 轻量架构）工程复杂度低一个数量级，且编译延迟更小。

最值得引入的 6 项 PyPy 核心技术：

### 1. 线性 SSA IR + Loop Peeling（循环首轮剥离）——**性价比最高**
- **PyPy 做法**：将热循环展开一次作为 **Preamble（前导段）**，再接 **Loop Body（主循环体）**。所有循环不变的检查（变量类型、Shape、`List.items` 指针、`Type`、全局变量值、`mro_epoch`）留在 Preamble 中执行一次；主循环体里通过值编号（GVN/CSE）自动消除重复 Guard 和重复内存加载。
- **对 PyOnLua 的直接收益**：[`vm_jit.cpp`](file:///d:/RSocket/PyOnLua/src/vm/vm_jit.cpp#L1867-L1940) 中 `GETFIELD`/`SETFIELD` 每轮 15+ 条 Guard 指令可压缩到 1 条 `mov reg, [inst_slots + off]`；`FORLOOP_LIST` 可把 `Iter*`/`List*`/`items`/`size` 全部外提。

### 2. Trace-time 函数与方法内联（Function / Method Inlining）
- **PyPy 做法**：追踪执行时沿调用栈穿透 `OP_CALL`、绑定方法、`@property`、简单 dunder（`__add__`/`__getitem__`/`__len__`）以及内建函数（`len`/`abs`/`min`/`max`/`isinstance`），把小函数拍平进外层循环的同一条 IR 中，只保留一个 `guard_value(callee, expected_fn)`。
- **对 PyOnLua 的直接收益**：直接打破当前“有函数调用就放弃 JIT”的瓶颈，且能把 [`性能对比_CPython3.15.2_2026-12-25.md`](file:///d:/RSocket/PyOnLua/docs/性能对比_CPython3.15.2_2026-12-25.md#L62-L76) 中较慢的 **函数调用（1.35×）**、**类与对象（2.07×）**、**迭代器（2.02×）** 整体拉进 JIT。

### 3. 逃逸分析与虚拟对象（Allocation Removal / Virtuals）
- **PyPy 做法**：在优化 Pass 中，把循环内 `new_instance` / `new_tuple` / `new_iter` 标记为 **Virtual**（仅存在于编译器状态中，字段映射到 SSA 虚拟寄存器）。只要该对象不逃逸到堆/外部调用，就完全不分配内存；只在 **Guard 失败（Bailout）** 时，根据 **Resume Data（恢复快照）** 延迟在堆上物化并写回解释器栈。
- **对 PyOnLua 的直接收益**：消除 `for i, x in enumerate(a)`、`zip(a, b)`、临时 `Point(x, y)`、`super()`、绑定方法 `Bound`、小切片的多余堆分配与 GC 压力。

### 4. 整数范围分析（`intbounds`）消除 `fits48` 与数组越界检查
- **PyPy 做法**：对每个整数 SSA 值维护 `[min, max]` 区间，结合比较 Guard（如 `i < n`、`i >= 0`）收缩范围。
- **对 PyOnLua 的直接收益**：
  - 证明结果在 $[-2^{47}, 2^{47}-1]$ 内时，**彻底删除 `emit_fits48`**（当前每条 `ADD/SUB/ADDI/FORLOOP_II` 都要付 4–5 条指令）；
  - 证明 `0 <= i < len(lst)` 时，**删除负索引修正和越界检查**。

### 5. Promotion（值提升）+ Quasi-Immutable（准不可变）+ 热 Guard 桥接（Bridge）
- **Promotion & Quasi-Immutable**：将热路径上几乎不变的值（模块全局函数、类属性/方法、内建函数、`Type*`/`Shape*`）直接提升为 IR 常量，并将“每轮检查 `type_dict_epoch` / `Dict::version`”改为**写端失效（epoch 变更时主动使关联 JIT 代码失效并触发重编译）**。
- **Bridge Compilation**：为每个 Guard 记录失败计数；当某个分支（如 `if/else` 的另一侧、或双态类型 `int`/`float`）失败达阈值（如 32 次），从该 Guard 处编译一条 Bridge 接回循环头或目标 PC，不再永久退化回解释器。

### 6. 容器存储策略（List / Dict Strategies）+ JIT 内联写屏障与快路径分配
- **PyPy List/Dict Strategies**：给 `List` 增加内部存储态：`LIST_EMPTY` / `LIST_INT64` / `LIST_DOUBLE` / `LIST_GENERIC`（遇到异构元素单向退化为 `Value[]`）。
  - 收益：`list[int]`/`list[float]` 零 tag、零 GC 扫描、零写屏障，JIT 中 `a[i]` 直接 `mov rax, [items + i*8]`，且天然可接 [`src/simd/`](file:///d:/RSocket/PyOnLua/src/simd) 做循环向量化。
- **JIT 内联写屏障 + Immix 快路径分配**：PyOnLua 的年轻代已经是 Immix（支持 bump-pointer 分配），可在 JIT 内联轻量写屏障（`if (obj.is_old && val.is_ptr && val.is_young) call slow_barrier`），解决当前 [`vm_jit.cpp`](file:///d:/RSocket/PyOnLua/src/vm/vm_jit.cpp#L1844-L1848) 中 `SETTABLE`/`SETFIELD` 遇指针就 bail 的问题。

---

## 三、当前脚本功能：哪些可以精简或加以限制，以更好适配 JIT？

PyPy 最痛苦的地方在于必须 100% 兼容 CPython 的动态黑魔法，被迫付出大量 Guard 和反优化复杂度。PyLua 定位为轻量脚本语言，可以**主动收紧以下高成本、低收益的动态边界**：

| 优先级 | 当前功能 / 语义                                              | 建议精简或限制口径                                           | 对 JIT 的直接收益                                            |
| ------ | ------------------------------------------------------------ | ------------------------------------------------------------ | ------------------------------------------------------------ |
| **P0** | **`locals()` / `eval()` / `exec()` 改写外层局部变量**        | 明确规定 `locals()` 为**只读快照**；`eval`/`exec` 不允许在函数内隐式新增或修改外层局部槽（仅操作显式 dict 或 globals） | 函数局部寄存器集合编译期 100% 封闭，JIT 可放心寄存器常驻，无需与 dict 同步 |
| **P0** | **动态修改 `obj.__class__` 与 `Type.__bases__`**             | **禁止**运行期给普通实例重新赋值 `__class__`，禁止修改已有类的 `__bases__` / MRO | 实例的 `Type*` 终生不变；循环内类型 Guard 可完全外提、方法内联无需防类突变 |
| **P0** | **内建基础类型子类化（`int`/`float`/`str`/`bytes`）**        | 建议**禁止** `int`/`float`/`bool` 子类化（或明确：内建算术/容器快路径仅认精确内建类型，子类不进 JIT） | 保住 NaN-Boxing 零装箱不变式，算术与比较无需提防 `int` 子类覆写 `__add__` |
| **P0** | **动态访问 `__dict__` / `del obj.attr` 导致 Shape 退化**（[`shape.cpp`](file:///d:/RSocket/PyOnLua/src/core/shape.cpp#L74-L81)） | 1）提供/推广固定布局类（`__slots__` 或“类默认封闭布局”选项）；2）单实例触发 `vars()`/`delattr` 时**仅退化该实例**（或提供显式 `@dynamic` 标记），避免一个实例拖累整个类打上 `TF_MODEL_LIKE` 永久失去 Shape | 保住 `Instance::slots[]` 连续槽位，JIT `GETFIELD`/`SETFIELD` 保持单态零哈希 |
| **P1** | **运行期猴补丁类字典 / 动态注入描述符与 `__getattribute__`** | 禁止在类创建后动态注入 `__getattribute__`/`__setattr__`/`__delattr__`；类方法表默认视作 **Quasi-Immutable**（修改类属性会触发依赖该类的 JIT 片段整体失效，不鼓励热路径改类） | 去掉循环内 `mro_epoch`/`mro_stamp` 轮询检查，属性读与方法调用直接折叠为偏移/常量 |
| **P1** | **运行时覆写 `builtins`（如 `len = ...`、`range = ...`）**   | 限制或用全局单 bit `builtins_dirty` 门控：未覆写时编译器/JIT 直接将 `len`/`range`/`abs`/`min`/`max`/`int`/`float`/`isinstance` 视作内建原语 | 热循环内建函数调用直接内联为 1–3 条机器指令，省去 `GETGLOBAL` + `CALL` |
| **P1** | **运行时修改函数对象核心字段（`__code__` / `__closure__` / `__globals__`）** | **禁止**替换 `__code__`/`__closure__`/`__globals__`；`__defaults__` 变更触发该 `Proto` JIT 失效 | 内联后的函数体终生稳定，只需一次指针相等 Guard               |
| **P2** | **热循环内动态挂载逐行调试/监控（`sys.settrace` / `monitoring`）** | 保持现有策略（[`vm_exec.cpp:5141`](file:///d:/RSocket/PyOnLua/src/vm/vm_exec.cpp#L5141)）：开启调试/剖析时禁用 JIT；若在运行中途开启，仅在 Safepoint 退出 JIT 回到解释器 | JIT 主循环零调试分支开销                                     |
| **P2** | **高动态语法与 JIT 边界（`??.` 全吞链、PEP 562 模块 `__getattr__`、`async`/`yield from`）** | 无需删除语法，但明确边界：`??.` 涉及隐式异常吞并，不进数值 JIT；PEP 562 模块 `__getattr__` 仅在普通全局未命中时走慢路径；生成器/协程只编译不含 `yield` 的内层热循环 | 保持 JIT IR 干净，不为低频语法引入异常表复杂性               |
| **P2** | **（可选）数值热点定宽模式**                                 | 保持默认 Python 任意精度 `int`，但允许通过装饰器/类型标注（如 `@jit_int64` 或 `array('q')`）在纯数值算法里显式采用 64 位定宽语义 | 极端计算密集场景彻底消除 48 位溢出检查，达到接近 C/LuaJIT 水平 |

---

## 四、分阶段实施计划

建议分 **4 个阶段** 推进，每阶段独立可测、不破坏现有全量测试与静态门禁（`./build.sh check` + `tests` + `tests/suite` + `benchmarks/vs_cpython/run_compare.py`）：

### Phase 0：语言边界收紧与基础机制铺路（1–2 周）
1. **明确并落地 JIT 友好约束**（同步更新 [`docs/语言规范.md`](file:///d:/RSocket/PyOnLua/docs/语言规范.md) 与测试）：
   - 固化 `locals()` 只读、`eval`/`exec` 不改外层局部槽；
   - 禁止修改 `obj.__class__`、`Type.__bases__`、`fn.__code__`/`__closure__`；
   - 拆分 [`shape.cpp`](file:///d:/RSocket/PyOnLua/src/core/shape.cpp) 的 `TF_MODEL_LIKE` 策略：区分“单实例退化”与“高频退化才升级类标志”，避免偶发 `vars()` 误杀整个类的 Shape；
   - 增加 `vm.builtins_epoch` 与 **按依赖关系失效 JIT 代码（Deopt/Invalidate List）** 的最小基础设施（挂在 `Proto`/`Type`/`Dict` 上）。
2. **补齐当前 `vm_jit.cpp` 的低成本短板**：
   - 在 `SETFIELD`/`SETTABLE` 中内联写屏障快路径（不再遇指针就 bail）；
   - 增加 `Proto` 级全局函数/内建函数调用的快路径特化统计。
- **验收标准**：现有测试全绿，明确文档化的受限语义补齐单测。

### Phase 1：引入轻量线性 SSA IR + Loop Peeling + 范围分析（3–4 周）
1. **拆解 [`src/vm/vm_jit.cpp`](file:///d:/RSocket/PyOnLua/src/vm/vm_jit.cpp)** 为模块化目录 `src/jit/`：
   - `jit_ir.h`：扁平 SSA IR（数值、内存/槽访问、Guard、Snapshot/ResumeData、Call/Alloc）；
   - `jit_frontend.cpp`：从热循环（先单循环、后支持小范围多基本块）生成 IR，利用采样到的 `sample_base` 与 `ICSlot` 做类型特化；
   - `jit_opt.cpp`：
     1. **Loop Peeling**（拆出 Preamble + Loop Body）；
     2. **CSE / GVN + 冗余 Guard 消除 + LICM**（外提 `List.items`/`size`、`Shape`、`IC`、全局常量）；
     3. **`intbounds` 范围分析**（消除循环内 `fits48` 与数组越界检查）；
     4. **DCE（死代码消除）**。
   - `jit_regalloc.cpp`：反向线性扫描寄存器分配（支持全量可用 GPR/XMM + 溢出槽，解除 8+4 硬限制）；
   - `jit_x64.cpp`：从优化后的 IR 发射 x86-64 机器码与紧凑 ResumeData Bailout 桩。
- **验收标准**：数值 / `list` / `tuple` / `GETFIELD` 循环相对当前 JIT 再提速 1.5–3×；通过全量 `tests/suite` + `PYLUA_JIT=1` 压力测试。

### Phase 2：Trace-time 内联 + 虚拟对象（Escape Analysis）+ Bridge 桥接（4–6 周）
1. **函数/方法/内建内联**：
   - 支持在 IR 构建阶段内联单态 Python 函数、类方法、`@property`、常见 dunder（`__add__`/`__getitem__`/`__len__`）以及内建 `len`/`abs`/`min`/`max`/`isinstance`；
   - 用 `Quasi-Immutable` 失效机制保护内联目标（不再每轮检查 `type_dict_epoch`）。
2. **Virtuals（逃逸分析与分配消除）**：
   - 支持虚拟化循环内临时 `Instance`（Shape 模式）、`Tuple`（`enumerate`/`zip`/解包）、`Iter`、`Bound`；
   - 完善 Bailout 时的延迟物化路径（在解释器侧安全分配并恢复帧状态，保持精确 GC 零风险）。
3. **热 Guard 桥接（Side-Exit Bridge）**：
   - 给冷路径 Bailout 桩加计数器，热 Guard 触发 Bridge 编译并 patch 跳转，支持多分支循环与双态类型（如 `int`/`float` 混合）。
- **验收标准**：`类与对象`、`函数调用`、`迭代器` 三大滞后分组在 [`benchmarks/vs_cpython`](file:///d:/RSocket/PyOnLua/benchmarks/vs_cpython) 中从 1.35–2.07× 压到 **< 1.0×**（全面反超 CPython 3.15 解释器）。

### Phase 3：容器 Strategies + JIT 分配快路径 + 架构扩展（长期）
1. **List Strategies**（`src/core/obj_containers.cpp` + `src/jit/`）：
   - 实现 `List` 的 `int64` / `double` 同质底层存储与自动退化；
   - JIT 直接生成无 tag/无屏障的紧密内存读写，并与 [`src/simd/`](file:///d:/RSocket/PyOnLua/src/simd) 衔接（简单规约/逐元素循环可发 SSE2/AVX2）。
2. **Immix 年轻代 JIT 内联分配**：
   - 对确实逃逸出循环的小对象（如构造返回列表/实例），在 JIT 内联 bump-pointer 快路径分配，配轻量 GCMap。
3. **ARM64 后端**：基于 Phase 1 抽离出的 IR，新增 `jit_arm64.cpp`，避免像当前模板 JIT 一样把逻辑写死在 x86-64 上。

---

如果你希望，我可以进一步针对 **Phase 0（语言约束清单与 Shape/失效机制改造）** 或 **Phase 1（`src/jit/` 轻量 IR + Loop Peeling 的详细数据结构与接口设计）** 展开具体设计文档，或直接开始按阶段实施。

---

## 五、实施进度记录（branch `fiber`）

- **只读边界限制（已完成）**：`locals()`/`eval()`/`exec()` 禁止改写外层局部变量、`obj.__class__`/`Type.__bases__` 只读、`frame.f_builtins` 只读 `mappingproxy`、函数 `__code__`/`__closure__`/`__globals__` 只读（commit `13455e4f`）。
- **Phase 0（已完成）**：Shape 实体化阈值 `SHAPE_MODEL_LIKE_THRESHOLD = 16`、`VM::builtins_epoch`/`jit_epoch` 写端失效、`pyl_jit_write_barrier_chunk` 内联写屏障（commit `68715503`）。
- **Phase 1A / 1B（已完成）**：`src/jit/` 线性 SSA IR + 线性扫描溢出寄存器分配 + Loop Peeling + GVN/LICM + `__int128` `intbounds` 范围分析 + DCE（commits `40609028`、`8666470e`）。
- **Phase 2A / 2B / 2C（已完成）**：Trace-time 函数/方法/内建函数内联 + 虚拟元组（`IRT_VTUPLE`/`IR_VTUPLE`）逃逸分析与冷路径物化 + 分支追踪与热 Guard Side-Exit Bridge 桥接编译（commits `b3979ec4`、`28a1f463`、`184e6ac3`）。
- **Phase 3A / 3B / 3C（已完成）**：`List` 同质策略（`LIST_STRAT_INT48`/`DOUBLE`/`GENERIC`/`EMPTY`）+ GC 跳过标量扫描 + JIT `IR_GUARD_LIST_STRAT` 拆箱消除 + 逃逸元组 `IR_ALLOC_TUPLE` 快路径分配 + AArch64 后端 `src/jit/jit_arm64.cpp`。

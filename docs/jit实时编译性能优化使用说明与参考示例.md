# JIT 实时编译性能优化使用说明与参考示例

本文说明 PyOnLua 的轻量级实时编译（JIT）体系：它如何从热循环触发编译、两层 JIT 管线如何工作、如何通过 Guard/Bailout/Bridge 保持语义正确、怎样写出对 JIT 友好的 Python 代码，以及调试、基准与扩展参考示例。

> **定位**：JIT 是**可选/实验性**的运行时优化层，不是 Python 可调用的模块——脚本不能 `import jit`，也没有脚本级开关 API。控制方式只有环境变量（`PYLUA_JIT`、`PYLUA_JIT_DEBUG`）；Python 侧通过代码形态与数据结构影响 JIT 是否命中。当前运行时 JIT 仅在 **x86-64** 接入；AArch64 机器码后端已有发射器与单测，但 VM 运行时尚未接入验证（见 1.7）。

适用实现：`fiber` 分支，`src/jit/*`、`src/vm/vm_jit.cpp`、`src/vm/vm_exec.cpp`（回边触发）、`src/core/gc.cpp`（代码释放）、`src/core/obj_containers.cpp`（List 策略）。相关文档：[技术方案 §4.5](file:///D:/RSocket/PyOnLua/技术方案.md)、[VM 整体架构与程序流程](VM整体架构与程序流程.md)、[性能对比报告（2026-12-28）](性能对比_CPython3.15.2_2026-12-28.md)。

---

## 0. 一分钟速查

| 需求 / 现象 | 说明 / 操作 |
| --- | --- |
| 开启/关闭 JIT | `PYLUA_JIT=1` / `PYLUA_JIT=0`（进程启动前设置；release 默认开，debug/APICHECK 默认关） |
| 查看是否编译/走哪条路径 | `PYLUA_JIT_DEBUG=1`，看 stderr 的 `[jit] IR OK` / `cached OK` / `compile OK` / `compile FAIL` / `run ...` |
| 为什么循环没进 JIT | 回边未达 32 次、循环形态不支持、监控/剖析/green 模式、编译失败被永久放弃、debug/APICHECK 未开 `PYLUA_JIT=1` |
| 写出 JIT 友好代码 | 热点长循环、纯 int48/double 数值、同质 List、稳定 Shape/全局、少分支/少 Python 调用、避免动态改类/重绑 |
| 测 JIT 收益 | 同一脚本分别用 `PYLUA_JIT=0` 与 `PYLUA_JIT=1` 跑（不同进程），预热后取多次最小 |
| 引擎侧扩展 | 改 `src/jit`：IR/前端/优化/寄存器分配/x64+arm64 发射器 + `test_jit_*` 单测 |

---

## 1. 架构总览

### 1.1 两层 JIT 与代码结构

```text
Python 字节码（解释器 vm_exec）
        │ 负偏移 OP_JMP 回边（循环尾部）
        ▼
vm_exec JMP 处理：检查监控/剖析/green/错误/JIT 开关
        │ pyl_jit_try_run(vm, ci, proto, entry_pc, backedge_pc, &next_pc)
        ▼
vm_jit.cpp（x86-64 运行时 JIT 管理）
  1) 热循环表 ProtoJitTable（每 Proto 最多 8 个循环槽）
     - slot->hot++，达到 32 次才尝试编译
     - 失败置 bit31（永久放弃该循环；全部循环失败则 proto->jit_hot bit31）
     - 编译成功后缓存 ProtoJit（代码指针、区域 [H,B]、guard exits、依赖 epoch）
  2) 编译顺序：
     a. 先试 IR 管线 jit_ir_compile_loop（src/jit/）
          jit_frontend.cpp  字节码 [H,B] → 线性 SSA IRFunc（含类型采样、内联、虚拟元组、List 策略）
          jit_opt.cpp       Loop Peeling / GVN+CSE / Guard 消除 / LICM / intbounds / DCE
          jit_regalloc.cpp  线性扫描寄存器分配（GPR/XMM + 溢出槽）
          jit_x64.cpp       x86-64 机器码 + Snapshot Bailout + Guard Exit
          jit_arm64.cpp     AArch64 机器码（实验性，当前仅单测编码，运行时未接入）
     b. IR 不适用时回退旧版手写模板 JIT（vm_jit.cpp 内 X64 模板 + compile_cached_impl）
          纯数值/容器/分支/FORLOOP 快路径，寄存器缓存模式，Bailout 写回
  3) 运行：pyl_jit_exec 调用生成代码（uint32_t (*)(JitCtx*)）
        ├─ 正常返回 next_pc（区域出口/循环结束/break 等）
        ├─ Guard 失败：按 snapshot 写回 Frame::base[]，返回 bail_pc（解释器重执行该指令）
        ├─ Guard 失败累计 ≥16 次：尝试编译 Side-Exit Bridge，从 bail_pc 接回主循环
        ├─ IR_POLL / 模板 poll：每 64 次迭代检查 eval_breaker / pyl_jit_backedge_due
        │     到期（GC/抢占/事件）→ bail 回解释器循环头
        └─ 特殊返回码 0xFFFFFFFE：元组物化/分配 OOM → pyl_throw_oom
```

- **JIT 只编译单个热循环区域 `[H, B]`**（H=循环头，B=负偏移 JMP 回边），不做整函数/全程序 JIT；一个 Proto 最多跟踪 8 个循环槽。
- **两层共享**：热循环检测、`ProtoJit` 缓存、Guard/Bailout 语义、`pyl_jit_backedge_due` 安全点、写屏障桩、W^X 代码内存管理与释放。
- **代码缓存**：`Proto::jit_data` 指向 `ProtoJitTable`；`Proto` 被 GC 销毁时 `gc.cpp` 调用 `pyl_jit_free_proto(vm, p)` 释放所有 `ProtoJit`、Bridge、代码 slab；`p->jit_hot` bit31 用于跳过已判定不可编译的 Proto。
- **生成代码约束**：不执行任意 Python 调用/不抛出 Python 异常；不支持的操作/类型/Guard 失败一律 bail 回解释器按原指令重执行。IR 管线可在编译期内联简单函数/方法/内建，可做虚拟元组消除与逃逸元组快路径分配（见 1.3）。

### 1.2 触发条件与开关

| 条件 | 说明 |
| --- | --- |
| 触发点 | `vm_exec.cpp` 的 `OP_JMP` 分支：仅当 `off < 0`（负偏移回边）且循环头/回边构成 `[H,B]` 时尝试 `pyl_jit_try_run` |
| 运行时前置 | `!(proto->jit_hot & 0x80000000)`、`vm.mon_any == 0`、`vm.mon_active == 0`、`vm.prof == 0`、`!(vm.co && vm.co->green_mode)`、`vm.err_pending == 0`、`jit_enabled()` 为真 |
| 热度阈值 | 每个循环槽 `slot->hot` 在每次回边 `++`；`< 32` 直接解释执行；达到 32 才尝试编译 |
| 编译失败 | 置 `slot->hot |= 0x80000000` 永久放弃该循环；若该 Proto 的所有回边槽都失败，置 `proto->jit_hot |= 0x80000000` 后续完全跳过 |
| 开关（环境变量） | `PYLUA_JIT=0` 强制关闭；`PYLUA_JIT=1` 强制开启（debug/APICHECK 构建默认关，release 默认开）；`jit_enabled()` 首次调用后缓存，必须在启动进程前设置 |
| 调试输出 | `PYLUA_JIT_DEBUG=1` 打印编译/运行信息到 stderr（见第 3 节） |
| 禁用场景 | 监控/剖析/green 模式/错误挂起（`err_pending`）时触发器直接跳过；`PYLUA_DEBUG`/`PYLUA_APICHECK` 构建默认不启用 JIT |

> 注意：环境变量在 `jit_enabled()`/`jit_debug()` 首次调用时读取一次（`static const bool`），运行中修改环境变量无效，必须在新进程中设置。

### 1.3 正确性模型：Guard、Snapshot、Bailout、Bridge

JIT 不假设所有运行时值与采样时相同，而是用 **Guard** 保护每个假设：

1. **类型/形状/IC Guard**：`IR_GUARD_PTR_TT`（容器类型）、`IR_GUARD_SHAPE`（实例 Shape/stamp）、`IR_GUARD_LIST_STRAT`（List 同质策略）、`IR_GUARD_RANGE`（下标范围）、`IR_GUARD_VAL_EQ`（全局/函数/内建身份）、`IR_GUARD_ICMP/DCMP/TRUE/FALSE/NZ`（分支条件）、`IR_FITS48`（int48 范围）等。
2. **Snapshot（快照）**：每条可能失败的 IR 指令携带 `snap_id`，指向 `IRSnapshot { pc, entries[(bc_reg, IRRef)] }`；Bailout 时生成代码把当前寄存器/虚拟元组中的值写回 `Frame::base[bc_reg]`（按 NaN-box 编码），返回 `bail_pc`，解释器从该 PC 重执行原指令。因此 JIT 在 Guard 之前不能有不可回滚的副作用；前端/写屏障/数组存储通过 snapshot 与 store epoch 保证。
3. **虚拟元组物化**：`IRT_VTUPLE` 在正常路径不分配；Bailout 时若快照引用了虚拟元组，先按元素顺序物化为真实 `Tuple` 再写回 `base[]`（物化 OOM 返回 `0xFFFFFFFE`，由 `pyl_jit_exec` 转 `pyl_throw_oom`）。
4. **Side-Exit Bridge**：Guard 失败次数累计到 16 时，尝试从 `bail_pc` 编译一段 Bridge 代码接回主循环（`jit_ir_compile_bridge`）；成功则后续同分支走 Bridge（`pyl_jit_exec` 最多在主循环与 Bridge 间 hop 64 次），失败标记该 exit 为 dead。主循环最多记录 16 个 guard exit（`guard_exits.size() < 16`）。
5. **安全点轮询**：x86-64 的 IR `IR_POLL`/模板 `emit_poll` 每 64 次迭代检查 `vm.gc.eval_breaker` 与 `pyl_jit_backedge_due(&vm)`（`gc_backedge_due` 只读判定，不跑 GC、不抛异常）；到期/抢占/事件/GC 置位即 bail 回解释器循环头，由解释器在安全点处理。
6. **动态失效 epoch**：`ProtoJit` 记录它依赖的 `vm.type_dict_epoch`、`builtins` 版本、`ic_young_epoch`、`ic_addr_epoch`；`pyl_jit_try_run` 入口比较当前 epoch，不匹配则释放代码/slab、清零槽位 `hot`，重新累计 32 次回边后重编译。类属性修改、方法/全局重绑定等会触发失效。

### 1.4 GC、写屏障与代码内存

- **精确 GC**：所有 JIT 活跃值都在 `Frame::base[]`（快照可恢复）或寄存器中；JIT 不产生"GC 看不见"的堆引用。Bailout 前必须写回快照寄存器。
- **写屏障**：`IR_ARRAY_STORE`/`IR_SLOT_STORE` 写入堆指针时调用引擎写屏障桩 `pyl_jit_write_barrier_chunk(vm, holder, chunk, val)`（封装 `gc_barrier_chunk`）；旧版模板同样通过 `pyl_jit_write_barrier_chunk` 处理 `SETTABLE`/`SETFIELD`。
- **逃逸元组分配**：`IR_ALLOC_TUPLE` 走 `pyl_jit_alloc_tuple_fast`（`try_allocate_nozero` + 元素拷贝 + 必要时 barrier），OOM 返回 `VAL_UNDEF`/特殊返回码，由 `pyl_jit_exec` 转为 `pyl_throw_oom`，不跨 JIT 帧抛异常。
- **W^X 代码内存**：`vm_jit.cpp` 用 `mmap`/`VirtualAlloc` 分配 RW 页，写入机器码后 `mprotect`/`VirtualProtect` 改为 RX（Windows 额外 `FlushInstructionCache`）；全局可执行字节上限 `kMaxJitExecBytes = 64 MiB`；小代码按页放进 64 KiB slab，大代码单独页分配。
- **线程/VM 亲和**：`tl_jit_slab` 为 thread-local；当前 JIT 假设单线程 VM 亲和（同一线程编译/执行 Proto），不要把 Proto 跨 OS 线程迁移执行。`Proto` 销毁时释放其全部代码与 slab。

### 1.5 List 同质策略（Phase 3A）

`List` 在对象头 flags 中记录策略：

| 策略 | 含义 | 对 JIT/GC 的意义 |
| --- | --- | --- |
| `LIST_STRAT_EMPTY` | 空列表 | 首次写入晋升为 INT48/DOUBLE/GENERIC |
| `LIST_STRAT_INT48` | 全部元素为 int48 | GC 跳过逐元素标记；JIT 在 `IR_GUARD_LIST_STRAT` 保护下省略拆箱 tag 检查（`IRF_NO_CHECK`） |
| `LIST_STRAT_DOUBLE` | 全部元素为 double | 同上（double 快路径） |
| `LIST_STRAT_GENERIC` | 混合/对象元素 | 正常 GC 扫描；JIT 读取时走通用拆箱/bail |

`list_set_strat`/`list_update_strat` 在写入时自动维护：INT48/DOUBLE 被写入其他类型即降级为 GENERIC；JIT 的 `IR_GUARD_LIST_STRAT` 与快照保证降级后立即 bail 回解释器，不会用旧策略误读。

### 1.6 与旧版模板 JIT 的关系

- `src/jit` 的 IR 管线是模块化目标实现（线性 SSA IR、优化 Pass、线性扫描寄存器分配、x64/ARM64 发射器、虚拟元组/Bridge/List 策略）。
- `vm_jit.cpp` 仍保留旧版 **x86-64 手写模板 JIT**（`compile_cached_impl` + 模板编译器）：支持纯数值/分支/FORLOOP/FORITER/GETTABLE/SETTABLE/GETFIELD/SETFIELD/GETGLOBAL/LEN/CONCAT 等，缓存寄存器模式可把数值常驻寄存器、bail 时统一写回 `base[]`。
- 运行时 `compile()` **先尝试 IR 管线**；IR 构建失败时回退模板路径；两者最终都产出 `ProtoJit` 并进入同一套运行/失效/释放逻辑。`PYLUA_JIT_DEBUG=1` 可区分：IR 成功打印 `[jit] IR OK`，模板缓存成功打印 `[jit] cached OK`，最终成功打印 `[jit] compile OK`。

### 1.7 ARM64 状态

- `src/jit/jit_arm64.cpp` 实现 AArch64 机器码发射（GPR/FPR 分配、Guard/Bailout、写屏障/分配桩、Bridge），`tests/test_all.cpp::test_jit_phase3c_arm64_backend` 验证编码（如末尾 `RET` 字 `0xD65F03C0`、4 字节对齐、guard_exits 非空）。
- 但 `vm_jit.cpp` 的运行时实现整体位于 `#if defined(__x86_64__) || defined(_M_X64)`；在 ARM64 上 `pyl_jit_try_compile`/`pyl_jit_try_run` 直接返回 false/0，**运行时尚未接入 ARM64 JIT**。README 与 [技术方案](file:///D:/RSocket/PyOnLua/技术方案.md) 也注明"ARM64 后端尚未接入验证，当前发布构建不启用"。

---

## 2. 实时编译阶段（Phase 1A–3C）

| 阶段 | 内容 | 代码 / 测试 |
| --- | --- | --- |
| Phase 0 | Shape 实体化阈值、`VM::builtins_epoch`/`type_dict_epoch` 失效、JIT 写屏障桩 `pyl_jit_write_barrier_chunk` | `src/core/shape.cpp`、`vm_jit.cpp`、`tests/suite/934` |
| Phase 1A | 线性 SSA IR（`IRFunc`/`IROp`/`IRT_*`/`IRSnapshot`/`IRVTuple`）、线性扫描寄存器分配（8 GPR + 4 XMM + 溢出槽）、x86-64 发射器、Guard/Bailout | `jit_ir.h`、`jit_frontend.cpp`、`jit_regalloc.cpp`、`jit_x64.cpp`、`tests/suite/935` |
| Phase 1B | Loop Peeling（Preamble + `IR_LOOP` + Body）、GVN/CSE + 冗余 Guard 消除 + LICM（支配区域复用）、intbounds 范围分析（消除可证明不溢出的 `IR_FITS48`、`IR_GUARD_RANGE` 的 nonneg/upper 检查）、DCE | `jit_opt.cpp`、`tests/test_all.cpp::test_jit_ir_opt_passes`、`tests/suite/936` |
| Phase 2A | Trace-time 内联：简单 Python 函数/实例方法、内建 `len/abs/min/max`；条件包括 `ncode<=48`、无 generator/varargs/async/kwonly/defaults、末尾 RETURN、函数体直线无分支/副作用写；带 IC/Shape 守卫 | `jit_frontend.cpp`、`tests/suite/937` |
| Phase 2B | 虚拟元组（`IRT_VTUPLE`/`IR_VTUPLE`）：循环内打包/解包不逃逸时零堆分配；逃逸或 Bailout 时物化为真实 tuple | `jit_frontend.cpp`、`jit_x64.cpp`、`tests/suite/938`、`test_jit_ir_virtual_tuple` |
| Phase 2C | 分支追踪与热 Guard Side-Exit Bridge：主路径编译 + 最多 16 个 guard exit；失败 ≥16 次尝试从 `bail_pc` 编译 Bridge 接回主循环；`IRF_BRIDGE_GUARD`/`bridge_exit_snap` | `jit_frontend.cpp`、`vm_jit.cpp`、`tests/suite/939` |
| Phase 3A | List 同质策略（EMPTY/INT48/DOUBLE/GENERIC）+ GC 跳过标量扫描 + `IR_GUARD_LIST_STRAT` 下拆箱检查消除（`IRF_NO_CHECK`） | `obj_containers.cpp`、`jit_opt.cpp`、`tests/suite/940`、`test_jit_phase3a_list_strategy` |
| Phase 3B | 逃逸元组快路径分配：`IR_ALLOC_TUPLE` → `pyl_jit_alloc_tuple_fast`；写屏障；OOM 特殊返回码 | `vm_jit.cpp`、`jit_x64.cpp`、`tests/suite/941`、`test_jit_phase3b_alloc_fastpath` |
| Phase 3C | AArch64 机器码发射器（实验性；仅单测编码，运行时未接入） | `jit_arm64.cpp`、`test_jit_phase3c_arm64_backend` |

### 2.1 优化 Pass 细节（`jit_opt.cpp`）

`jit_ir_optimize(fn)` 顺序执行：

1. **Loop Peeling**：把首轮迭代剥离为 Preamble + `IR_LOOP` + Body，把循环不变量/首轮类型守卫移到循环外，减少循环体热开销。
2. **GVN / CSE + 冗余 Guard 消除 + LICM**：在支配区域（Preamble 支配 Body）复用等价指令/Guard；`IR_ARRAY_STORE` 递增 store epoch，避免跨写复用过时 List 策略；冗余 Guard 计数 `stats.peeled_guards`。
3. **List 策略拆箱消除**：`IR_GUARD_LIST_STRAT` 支配下，`IR_ARRAY_LOAD` 后的 `IR_UNBOX_INT/DBL` 若策略匹配则标记 `IRF_NO_CHECK`（`stats.elided_unbox`）；任意 `IR_ARRAY_STORE` 会清空已知策略。
4. **intbounds**：迭代 4 轮传播范围（`IR_KINT`/`IR_SLOAD_INT`/`IR_UNBOX_INT`/`IR_LIST_LEN`/`IR_PHI`/算术/位运算/`IMIN/IMAX` 等），再路径敏感收紧 `IR_GUARD_ICMP` 比较分支的范围；可证明在 int48 内的 `IR_FITS48` 改 NOP（`elided_fits48`），`IR_GUARD_RANGE` 标 `IRF_NONNEG_PROVEN`/`IRF_UPPER_PROVEN`（`elided_bounds`）。
5. **DCE**：从 Guard/带 snapshot 指令/数组/槽存储/Poll/Loop/Fits48/Bridge exit 快照出发标记活跃，其余置 NOP（`dead_ops`）。

### 2.2 寄存器分配（`jit_regalloc.cpp`）

- 线性扫描：GPR 池 8 个（RBX/RBP/RDI/R11/R12/R13/R14/R15），XMM 池 4 个（XMM2..XMM5）；活跃区间结束于最后使用点；超出则分配栈溢出槽（`is_spill/spill_off`，`num_spills`）。
- PHI 的初始值/回边值、Snapshot 引用的值、Loop 前定义并在循环内使用的值都延长活跃区间；`IR_ARRAY_STORE`/`IR_SLOT_STORE` 的 holder/val、虚拟元组元素都计入使用。
- 发射器支持 PHI 并行移动（循环依赖用 RAX/XMM0 破环）与溢出槽读写。

---

## 3. 控制开关、调试与观测

### 3.1 环境变量

| 变量 | 作用 | 默认 |
| --- | --- | --- |
| `PYLUA_JIT` | `0` 关闭、`1` 开启 | release：默认开启（除非 `0`）；`PYLUA_DEBUG`/`PYLUA_APICHECK`：默认关闭（需 `1`） |
| `PYLUA_JIT_DEBUG` | `1` 向 stderr 打印编译/运行调试信息 | 关闭 |

启动示例（Windows cmd；注意 `set "VAR=value"` 避免尾随空格）：

```bat
set "PYLUA_JIT_DEBUG=1"
build\pylua.exe script.pyl

set "PYLUA_JIT=0"
build\pylua.exe script.pyl
```

POSIX：

```bash
PYLUA_JIT_DEBUG=1 build/pylua script.pyl
PYLUA_JIT=0 build/pylua script.pyl
```

### 3.2 调试输出含义

| 输出 | 含义 |
| --- | --- |
| `[jit] IR OK entry=H end=B+1 bytes=N proto=name` | `src/jit` IR 管线成功编译主循环（`ProtoJit` 建立） |
| `[jit] cached OK entry=H end=... bytes=N cache_n=K proto=name` | 旧版模板 JIT 的缓存寄存器模式编译成功 |
| `[jit] compile OK entry=H end=... full=1 bytes=N proto=name` | 编译成功（IR 或模板最终结果；`full` 表示完整循环） |
| `[jit] compile FAIL entry=H back=B proto=name` | 该循环编译失败，已永久标记放弃（后续解释执行） |
| `[jit] run entry=H back=B -> next=P` | 进入 JIT 执行一次并返回下一个解释器 PC（前 20 条打印） |

本机一次实测输出（`PYLUA_JIT_DEBUG=1`，`sum_loop`/`float_loop`）：

```text
[jit] compile OK entry=6 end=13 full=1 bytes=900 proto=sum_loop
[jit] run entry=6 back=12 -> next=13
[jit] compile OK entry=6 end=16 full=1 bytes=1250 proto=float_loop
[jit] run entry=6 back=15 -> next=16
[jit] compile FAIL entry=8 back=38 proto=tuple_loop
```

> 上面示例中 `sum_loop`/`float_loop` 输出为 `compile OK`（未出现 `IR OK`/`cached OK`），说明当前构建走了模板回退路径；`tuple_loop` 的当前循环形态不被支持而 `compile FAIL`，之后回退解释执行。**判断某段循环实际是否 JIT 编译，应以 `PYLUA_JIT_DEBUG=1` 的输出为准，不能仅凭代码形态假设。**

### 3.3 运行期自动关闭条件

- `vm.mon_any` / `vm.mon_active`：启用 `sys.monitoring`/调试器事件时跳过 JIT 触发。
- `vm.prof`：`cProfile`/`sys.setprofile` 剖析时跳过。
- `vm.co->green_mode`：GreenThread 调度模式下跳过（保证协作调度/抢占语义）。
- `vm.err_pending`：有挂起异常时跳过。
- `proto->jit_hot & 0x80000000`：该 Proto 已全部编译失败时跳过。
- 若编译后依赖 epoch 失效，`pyl_jit_try_run` 会释放旧代码并重置热度，需重新累计 32 次回边再编译。

### 3.4 代码内存与释放

- 全局可执行代码上限 `64 MiB`（`kMaxJitExecBytes`）；分配失败时 `arena_publish` 返回 `nullptr`，该循环 `compile FAIL` 并回退解释器，不影响正确性。
- 小代码（≤ 半页 slab）复用一个线程本地的 64 KiB slab（`tl_jit_slab`）；slab 使用 W^X（写入时 RW，发布后 RX；更新已发布页时临时切 RW 再切回 RX）。
- `Proto` 释放时 `pyl_jit_free_proto` 释放其 `ProtoJitTable` 中所有 `ProtoJit`、Guard Exit Bridge、代码 slab/页；VM 销毁时随 `Proto` GC 完成。

---

## 4. 编写 JIT 友好代码与性能优化指南

### 4.1 热点循环要"足够热"

- 编译阈值是**回边 32 次**，且编译本身有一次性成本；短循环/一次性脚本不值得期待 JIT 收益。
- 基准测试要先预热（例如先跑几百/几千次或足够大 n 让循环跨过 32 次回边并进入稳态），再计时；不要用 n=5 的循环判断 JIT 效果。
- JIT 只优化循环体（`[H,B]`），函数调用框架/循环外代码仍走解释器；把热点计算放进循环，而不是把短循环拆成大量小函数调用。

### 4.2 数值快路径：int48 / double

- **int48 范围**：`[-2^47, 2^47 - 1]`（约 ±1.4e14）。超出范围（例如 `(1<<46)+(1<<46)`、大整数、乘法溢出）会触发 `IR_FITS48`/溢出 bail，回退解释器并按 BigInt/Int64 语义执行；结果正确但该轮失去 JIT 加速。
- **类型稳定**：循环内变量保持同类型（int 保持 int、float 保持 float），避免 int/float 混用或中途改类型；类型变化会触发 Guard bail/重新编译。
- **浮点**：double 使用 XMM 寄存器与 SSE2 算术；注意 JIT 对 NaN 结果做规范化（canonical NaN），与解释器语义对齐。
- **算术/位运算**：支持 `+ - * / // % & | ^ << >>`、负号/取反、abs/min/max、比较与分支；除法/取模含除零/负数 floor 语义的 Guard（非快路径会 bail）。
- **减少同时活跃变量**：IR 后端有 8 GPR + 4 XMM + 溢出槽；活跃变量过多会产生栈溢出访问，虽可运行但吞吐下降。把循环中不再需要的临时值及时合并/丢弃。

### 4.3 容器与对象：同质 List、稳定 Shape

- **同质 List 快**：`[int, ...]`（INT48）或 `[float, ...]`（DOUBLE）会触发 `LIST_STRAT_INT48`/`DOUBLE`，GC 跳过逐元素扫描，JIT 可省略拆箱 tag 检查。避免在热循环里往 int list 插入 `str`/`None`/float（一旦写入即降级 GENERIC，后续 Guard bail）。
- **List 访问用规范化下标**：`xs[i]` 的 `i` 为 int；`IR_GUARD_RANGE` 做下标/长度检查，intbounds 可消除部分检查；用 `n = len(xs)` 与 `while i < n` 的循环比反复调用 `len` 更稳定（`len(xs)` 本身也可内联为 `IR_LEN_VAL`/`IR_LIST_LEN`）。
- **实例属性访问**：`obj.attr` 依赖 `IR_GUARD_SHAPE`（Shape 指针 + stamp）与 `IR_GUARD_PTR_TT(T_INSTANCE)`；保持对象 Shape 稳定、不要在热循环中给实例动态加删属性。
- **类/全局不要热改**：修改类属性/方法、重绑定全局函数/内建会递增 `type_dict_epoch`/`builtins` 版本/IC epoch，使已编译代码整体失效并需要重新编译；把动态配置放到循环外。
- **全局/闭包读取**：`GETGLOBAL`/`GETUPVAL` 有 IC/epoch 守卫；稳定模块全局可被内联/缓存，频繁重绑全局会触发 Guard bail。
- **元组打包/解包**：非逃逸的局部元组（`t = (a, b); x, y = t`）在 IR 管线中可能被虚拟化为 `IR_VTUPLE` 零分配；逃逸到容器/实例的元组走 `IR_ALLOC_TUPLE` 快路径分配（`pyl_jit_alloc_tuple_fast`）。但**是否真的编译成功受当前 IR 支持范围限制**（见 5.6 实测：部分元组循环当前 `compile FAIL` 回退解释器），应以 debug 输出为准。
- **函数/方法内联**：IR 前端只内联简单直线函数（`ncode<=48`、无分支/副作用写、无默认参数/kwonly/varargs/kwargs、非 async/generator/varargs）；全局函数调用只在最外层 `depth==0` 尝试，且带全局/函数身份 Guard。带 `lambda`/闭包/可变参数/默认参数/async/生成器的调用通常不可内联，会令循环编译失败或回退。

### 4.4 分支与 Side-Exit

- 主循环按采样时的热路径编译，分支条件用 Guard 表达；不可预测/交替分支每次走 side exit 会 bail 回解释器，直到该 exit 失败 16 次后尝试编译 Bridge 接回主循环（最多 16 个 exit）。
- 把最常走的路径放在主分支；避免循环内大量不同的 `if/elif` 链、异常处理、`try/except`、`yield`、`await`、`with` 等复杂控制流；它们通常超出单循环 IR 能力，导致编译失败或频繁 bail。
- 简单 `if/else`、`break`/`continue` 在支持范围内可编译（见 `tests/suite/939`）；但过度分支仍可能超过 16 个 guard exit 或使 Bridge 编译失败。

### 4.5 分配、GC 与安全点

- JIT 内不执行任意 Python 调用；元组分配走 `pyl_jit_alloc_tuple_fast`，写堆指针走写屏障；大对象/列表扩容等会 bail 回解释器。
- 循环每 64 次迭代检查一次安全点（`eval_breaker`/`pyl_jit_backedge_due`）；如果循环内触发 GC、抢占、事件或 epoch 变化，会在检查点退回解释器循环头处理，然后可重新进入 JIT。
- 减少循环内对象分配/字符串拼接/容器扩容；这些通常不被 JIT 覆盖或会触发 bail，应尽量移到循环外或使用同质数值结构。

### 4.6 避免破坏 JIT 的模式（速查）

| 反模式 | 后果 | 建议 |
| --- | --- | --- |
| 循环内出现 `(1<<46)+(1<<46)` 等 int48 溢出 | `IR_FITS48`/溢出 bail，回退 BigInt | 控制在 int48 范围内，或把大数运算移出热循环 |
| int/float 混用、list 中途插入 `str`/`None` | Guard bail、List 降级 GENERIC | 保持类型/容器同质 |
| 热循环里修改类属性/重绑全局/方法 | epoch 失效，重编译/降级 | 循环外配置；热循环只读稳定形状 |
| 大量不同分支/异常/`try`/`with`/`yield`/`await` | 超出单循环 IR、compile FAIL | 拆分/简化热路径 |
| lambda/闭包/默认参数/可变参数/async 函数调用 | 不可内联，可能 compile FAIL | 改直线小函数/内联手写 |
| 短循环/一次性脚本 | 未达 32 回边或编译成本占比高 | 关注稳态大循环；基准先预热 |
| 监控/剖析/green 模式下期望 JIT | 触发被跳过 | 关闭监控/剖析；release 构建；debug/APICHECK 显式 `PYLUA_JIT=1` |
| 依赖 JIT 改变语义 | JIT 不改变语义，bail 回解释器 | 以 `PYLUA_JIT=0/1` 输出一致为准 |

### 4.7 基准测试方法

1. 同一脚本分别在独立进程中跑 `PYLUA_JIT=0` 与 `PYLUA_JIT=1`（环境变量启动前设置）。
2. 脚本内先预热（足够大的迭代/重复次数跨过 32 回边与编译），再 `time.monotonic()` 测多次取最小；固定输入与校验和（确保 JIT on/off 结果一致）。
3. 关注稳态循环（如 10 万次迭代的算术/列表访问/对象属性访问），避免把脚本启动/编译时间计入稳态；若要看编译成本，可单测首次进入。
4. 历史参考数据（2026-12-23 release，`bench_suite`，JIT off → on；仅作方向参考，实际随机器/版本变化）：

| 用例 | JIT off | JIT on | 加速 |
| --- | ---: | ---: | ---: |
| `int.add.100k` | 1.30 ms | 0.166 ms | ~7.9× |
| `int.mul.100k` | 1.55 ms | 0.176 ms | ~8.8× |
| `int.divmod.100k` | 2.47 ms | 0.458 ms | ~5.4× |
| `int.bitops.100k` | 1.78 ms | 0.189 ms | ~9.4× |

> 该表为早期模板 JIT 阶段的历史基准；后续版本增加 IR 管线/优化/安全加固，实际收益请用本机同脚本 A/B 复测，最新全量对照见 [性能对比报告（2026-12-28）](性能对比_CPython3.15.2_2026-12-28.md)。

---

## 5. 参考示例

### 5.1 Python：JIT 友好的数值循环与基准

```python
# jit_demo.py
import time


def sum_loop(n):
    s = 0
    for i in range(n):
        s = s + (i & 7)       # int48 纯数值循环
    return s


def float_loop(xs, n):
    s = 0.0
    for i in range(n):
        s = s + xs[i & 3] * 1.5   # 同质 float list + double 算术
    return int(s * 100)


def bench(fn, *args):
    # 预热：跨过 32 次回边 + 编译完成
    fn(*args)
    best = None
    for _ in range(5):
        t0 = time.monotonic()
        r = fn(*args)
        dt = time.monotonic() - t0
        if best is None or dt < best:
            best = dt
    return r, best


print('sum', bench(sum_loop, 200000))
print('float', bench(float_loop, [1.0, 2.0, 3.0, 4.0], 20000))
```

运行与对比：

```bat
set "PYLUA_JIT_DEBUG=1"
build\pylua.exe jit_demo.py
set "PYLUA_JIT=0"
build\pylua.exe jit_demo.py
```

本机实测（`PYLUA_JIT_DEBUG=1`）：

```text
[jit] compile OK entry=6 end=13 full=1 bytes=900 proto=sum_loop
[jit] run entry=6 back=12 -> next=13
[jit] compile OK entry=6 end=16 full=1 bytes=1250 proto=float_loop
[jit] run entry=6 back=15 -> next=16
```

### 5.2 Python：int48 溢出触发 bailout（语义正确）

```python
def int48_overflow_bailout():
    x = 1 << 46
    s = 0
    for i in range(100):
        if i == 80:
            s = x + x        # 2^47，超出 int48 上界 -> 必须 bail 回解释器按 BigInt/Int64 处理
        else:
            s = (s + (i & 7)) & 0xFFFF
    return s

print(int48_overflow_bailout())   # 62
```

JIT 编译成功后，`i == 80` 那一轮触发溢出 Guard bail，解释器按原语义继续，最终结果与 `PYLUA_JIT=0` 一致（见 `tests/suite/936_jit_ir_opt_peeling_bounds.pyl`）。

### 5.3 Python：同质 List 的 `while` 求和

```python
def sum_ints(xs):
    s = 0
    n = len(xs)
    i = 0
    while i < n:
        s += xs[i]           # 同质 INT48 List -> Guard + 可消除拆箱检查
        i += 1
    return s


def sum_floats(xs):
    s = 0.0
    n = len(xs)
    i = 0
    while i < n:
        s += xs[i]           # 同质 DOUBLE List
        i += 1
    return s

ints = [i * 2 + 1 for i in range(500)]
floats = [float(i) * 0.5 for i in range(500)]
print(sum_ints(ints), sum_floats(floats))
```

`tests/suite/940_jit_phase3a_list_strategy.pyl` 还验证了：循环中途把 `xs[0]` 写成 `"hello"` 会使 List 降级为 GENERIC，JIT 通过 `IR_GUARD_LIST_STRAT` bail，不会用旧策略误读。

### 5.4 Python：对象属性/全局读取与中途类型切换

```python
G_ADD = 3

class Acc:
    def __init__(self, x):
        self.x = x

def loop_obj_list(n, flip_at):
    acc = Acc(0)
    arr = [1, 2, 3, 4]
    for i in range(n):
        if i == flip_at:
            arr[0] = 1.5          # 中途写入 float：下轮 GETTABLE+IADD 触发 bail
        v = arr[i & 3]
        acc.x = acc.x + v + G_ADD
    return int(acc.x * 10)

print(loop_obj_list(100, -1))     # 5500
print(loop_obj_list(100, 60))     # 5550
```

`IR_GUARD_SHAPE` 保护 `acc` 的 Shape/stamp，`IR_GUARD_LIST_STRAT`/`IR_UNBOX_INT` 保护数组元素类型；类型/形状变化时快照恢复并退回解释器（见 `tests/suite/935_jit_ir_pipeline.pyl`）。

### 5.5 Python：分支与 side-exit

```python
def alt_if_else(n):
    a = 0
    b = 0
    for i in range(n):
        if i & 1:
            a = a + i
        else:
            b = b + i * 2
    return a, b

def elif_break(n, stop_at):
    s = 0
    for i in range(n):
        if i == stop_at:
            s = s + 1000
            break
        elif i & 3 == 0:
            s = s + 10
        elif i & 3 == 1:
            s = s + 20
        else:
            s = s + 1
    return s

print(alt_if_else(200))           # (10000, 19800)
print(elif_break(200, 123))       # 1991
print(elif_break(200, 999))       # 1600
```

`tests/suite/939_jit_phase2c_bridge.pyl` 覆盖交替分支触发 side-exit 与热 Guard Bridge 编译、`break` 退出路径。

### 5.6 Python：不可编译/compile FAIL 的反例（实测）

以下形态在当前构建中会 `compile FAIL` 并回退解释器（语义仍正确，只是没有 JIT 加速）：

```python
def tuple_simple(n):
    s = 0
    for i in range(n):
        t = (i, i + 1)        # 当前循环形态 IR/模板均未成功编译
        x, y = t
        s = s + x + y
    return s

def helper(x, y):
    return x * 2 + y

def inline_loop(n):
    s = 0
    for i in range(n):
        s = (s + helper(i, i + 1)) & 0xFFFF
    return s
```

`PYLUA_JIT_DEBUG=1` 输出示例：

```text
[jit] compile FAIL entry=6 back=18 proto=inline_loop
[jit] compile FAIL entry=6 back=25 proto=tuple_simple
```

说明：

- **不要假设某个循环一定会被 JIT 编译**：IR 前端/模板只覆盖有限指令与形态；编译失败后该循环槽被永久标记放弃，后续都走解释器（正确但无加速）。
- 若需要确认性能瓶颈，先看 `PYLUA_JIT_DEBUG=1` 是否 `compile OK`/`IR OK`；`compile FAIL` 时应改写循环形态（如用 `while` + 显式下标、同质数值 list、避免复杂调用/元组）或直接接受解释执行。
- 元组/内联/虚拟元组等能力由 Phase 2A/2B 代码与单测覆盖，但受具体字节码形态与采样类型影响；以当前构建实测 debug 输出为准，不要仅按测试名称推断。

### 5.7 引擎侧参考：IR 管线 API（C++）

引擎代码/单测可直接使用 `pyl::jit` 的模块化管线（参考 `tests/test_all.cpp::test_jit_ir_opt_passes`、`test_jit_phase3a_list_strategy`、`test_jit_phase3c_arm64_backend`）：

```cpp
#include "jit/jit_ir.h"

using namespace pyl;
using namespace pyl::jit;

// 1) 手工构造/或由 jit_ir_build_loop(vm, proto, sample_base, H, B, &fn) 从字节码构建
IRFunc fn;
fn.entry_pc = 10;
fn.backedge_pc = 20;
fn.exit_pc = 21;

IRRef s_obj = fn.emit(IR_SLOAD_VAL, IRT_VAL, IR_NONE, IR_NONE, 1, 0, 0);
IRRef s_idx = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 2, 0, 0);
fn.loop_pos = (uint32_t)fn.insns.size();
fn.emit(IR_LOOP, IRT_NONE);
IRRef phi = fn.emit(IR_PHI, IRT_INT, s_idx, s_idx, 2);
IRRef k3 = fn.emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 3);
IRRef masked = fn.emit(IR_IBAND, IRT_INT, phi, k3);
IRRef k1 = fn.emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 1);
IRRef next = fn.emit(IR_IADD, IRT_INT, masked, k1);
fn.emit(IR_FITS48, IRT_NONE, next, IR_NONE, 0, 0, 0);
fn.insns[phi].op2 = next;

// 2) 优化 + 寄存器分配
jit_ir_optimize(fn);                 // Peeling / GVN+LICM / List策略 / intbounds / DCE
RegAllocResult ra;
jit_ir_regalloc(fn, &ra);            // GPR/XMM + 溢出槽

// 3) 发射（x86-64 或 ARM64）
std::vector<uint8_t> code;
auto publish = [](void *ud, const uint8_t *src, size_t sz, void **out_slab) -> uint8_t * {
    auto *v = static_cast<std::vector<uint8_t> *>(ud);
    v->assign(src, src + sz);
    if (out_slab) *out_slab = nullptr;
    return v->data();
};
JitCompiledOut out;
#if defined(__x86_64__) || defined(_M_X64)
bool ok = jit_ir_emit_x64(*vm, fn, ra, publish, &code, &out);
#elif defined(__aarch64__) || defined(_M_ARM64)
bool ok = jit_ir_emit_arm64(*vm, fn, ra, publish, &code, &out);
#endif
// out.code / out.code_size / out.guard_exits / uses_*_epoch 供 ProtoJit 包装
```

运行时入口（由 `vm_exec.cpp` 调用，一般不需要业务代码直接调用）：

```cpp
// vm_jit.cpp 导出（pyl.h 声明）
bool pyl_jit_try_compile(VM &vm, Proto *p, uint32_t entry_pc, uint32_t backedge_pc);
uint32_t pyl_jit_run(VM &vm, Frame *ci, Proto *p);
bool pyl_jit_try_run(VM &vm, Frame *ci, Proto *p, uint32_t entry_pc,
                     uint32_t backedge_pc, uint32_t *next_pc);
void pyl_jit_free_proto(VM &vm, Proto *p);
```

`pyl_jit_try_compile` 的 `pyl_jit_try_compile_with_base` 变体会把 `ci->base` 作为 `sample_base` 传入，供前端做类型采样与 Guard 生成；`pyl_jit_free_proto` 在 `Proto` 销毁时释放 `ProtoJitTable`/代码/桥接。

### 5.8 调试排障命令清单

```bat
:: 1) 确认 JIT 是否编译了热点循环
set "PYLUA_JIT_DEBUG=1"
build\pylua.exe your_script.pyl

:: 2) 对比语义/性能（分别独立进程）
set "PYLUA_JIT=0"
build\pylua.exe your_script.pyl
set "PYLUA_JIT=1"
build\pylua.exe your_script.pyl

:: 3) 运行 JIT 相关单测（IR 优化/虚拟元组/List策略/分配/ARM64编码）
build\tests.exe jit_
```

---

## 6. 测试、验证与扩展

### 6.1 现有测试

`tests/suite/`：

| 用例 | 覆盖 |
| --- | --- |
| `933_jit_readonly_restrictions.pyl` | 只读限制（`eval/exec` locals、`f_locals`、`__class__`、`__bases__`、`f_builtins`、函数核心字段只读；JIT/引擎依赖这些不可变假设） |
| `934_phase0_shape_jit_barrier.pyl` | Shape 阈值/实例 `vars()` 不误杀、JIT 循环内 `SETTABLE`/`SETFIELD` 写堆指针 + 写屏障 + GC |
| `935_jit_ir_pipeline.pyl` | 多活跃变量寄存器溢出、混合 int/float + 中途类型切换 bail、List/字段/全局访问 + 中途 bail |
| `936_jit_ir_opt_peeling_bounds.pyl` | int48 溢出 bail、Loop Peeling+GVN+nonneg 索引+Shape 属性读、动态类属性 `type_dict_epoch` 失效重编译 |
| `937_jit_phase2a_inline.pyl` | 函数/方法/内建内联、全局重绑/方法覆写失效（语义回归） |
| `938_jit_phase2b_virtuals.pyl` | 虚拟元组打包/解包、内联返回元组、Bailout 延迟物化 |
| `939_jit_phase2c_bridge.pyl` | 分支追踪、交替 if/else side-exit、elif/break |
| `940_jit_phase3a_list_strategy.pyl` | List INT48/DOUBLE/GENERIC 策略、GC 跳过标量扫描、JIT 拆箱消除 |
| `941_jit_phase3b_alloc_fastpath.pyl` | 逃逸元组快路径分配（进 list/实例）+ GC |
| `897_opcode_slot_reclaim.pyl` | JIT 布尔载入（`LOADTRUE k=0/1`）路径 |

> 说明：`937/938/941` 等用例主要验证 IR 能力与语义正确性；当前构建中具体循环能否走 IR/模板 JIT 以 `PYLUA_JIT_DEBUG=1` 输出为准（部分形态会 `compile FAIL` 回退解释器，语义仍正确）。

C++ 单测（`tests/test_all.cpp`，`build/tests.exe jit_` 可过滤）：

- `test_jit_ir_opt_passes`：Loop Peeling、冗余 Guard、`IR_FITS48` 消除、nonneg 证明。
- `test_jit_ir_virtual_tuple`：虚拟元组 `elided_allocs`。
- `test_jit_phase3a_list_strategy`：List 策略状态机 + `IR_GUARD_LIST_STRAT`/拆箱消除。
- `test_jit_phase3b_alloc_fastpath`：`IR_ALLOC_TUPLE` 寄存器分配。
- `test_jit_phase3c_arm64_backend`：AArch64 发射器编码（`RET`、4 字节对齐、guard_exits）。

### 6.2 正确性验证口径

- **JIT on/off 语义一致**：同一 suite/脚本分别 `PYLUA_JIT=0` 与 `PYLUA_JIT=1` 输出一致；覆盖 BigInt/溢出、负数 floor div/mod、break/continue、嵌套循环、异常、局部写回、GC stress。
- **GC/写屏障**：JIT 循环内写堆指针必须走 `pyl_jit_write_barrier_chunk`；`GC_STRESS`/`GC_POISON` 下验证不崩、结果一致。
- **安全点/失效**：每 64 次迭代 poll，epoch 变化释放重编译；`tests/suite/936` 覆盖 `type_dict_epoch` 失效，`935` 覆盖类型切换 bail。
- **ARM64**：仅编码单测；真机运行时未接入，不做性能/语义承诺。

### 6.3 扩展新 JIT 能力的清单

1. **IR 定义**：`jit_ir.h` 增加 `IROp`/`IRType`/字段或 flag，保持 `IRInst`/`IRSnapshot` 语义清晰。
2. **前端**：`jit_frontend.cpp` 增加字节码 → IR 翻译（含类型推断、Guard、Snapshot、store epoch、IC/Shape 校验）；保持不支持指令返回 false 回退模板/解释器。
3. **优化**：`jit_opt.cpp` 新 Pass 注意支配关系、store epoch、Snapshot 引用（DCE/寄存器分配必须保留 snapshot 活跃值）。
4. **寄存器分配**：`jit_regalloc.cpp` 把新指令的操作数/snapshot/vtuple 元素计入 `mark_use`。
5. **发射器**：`jit_x64.cpp` 与 `jit_arm64.cpp` 同步实现，保持 NaN-box/溢出/Guard/Bailout/写屏障/分配语义一致；x64 注意 Win64/SysV 调用约定与 caller-saved 寄存器保存。
6. **测试**：`test_jit_*` 单测 + `tests/suite/93x` 语义用例；分别用 `PYLUA_JIT=0/1`、多类型/溢出/边界/GC stress 验证；确认 `build/tests.exe jit_`、全量 `build/tests`、suite 与 `build.sh check`。
7. **文档/基准**：更新本文与技术方案；用同脚本 A/B 记录收益，最新对照见 [性能对比报告（2026-12-28）](性能对比_CPython3.15.2_2026-12-28.md)。

### 6.4 设计取舍与后续方向（PyPy 借鉴）

- **不照搬 RPython Meta-Tracing**：PyOnLua 是手写 C++20 寄存器 VM，采用“热循环区域/字节码追踪 → 线性 SSA IR → 优化 Pass → x86-64/AArch64 后端”的轻量路线，工程复杂度和编译延迟低于元追踪；当前已落地 Loop Peeling、GVN/CSE/LICM、intbounds、DCE、线性扫描寄存器分配、Trace-time 内联、虚拟元组逃逸分析、Side-Exit Bridge、List 同质策略与逃逸元组快路径分配。
- **仍可借鉴的方向**：Dict/Set 等更多容器策略（当前仅 List 有 `INT48`/`DOUBLE`/`GENERIC`/`EMPTY` 策略）、更广的函数/方法/内建内联与虚拟对象覆盖、更完善的寄存器分配/PHI 移动与溢出处理、ARM64 运行时接入与真机 CI 验证、JIT 与 quickening/IC/GC 安全点的协同优化；`PYLUA_JIT_DEBUG=1` 用于观测 compile FAIL/bail 原因。
- **语义约束不变**：JIT 是可选优化层，任何优化都必须保持与解释器相同的 Python 语义与 GC/异常安全；语言边界（`locals()` 快照、`__class__`/`__bases__`/函数核心字段只读等）见[语言规范](语言规范.md)与[已知问题](已知问题.md)。

---

## 7. 参考与索引

- 源码：
  - `src/jit/jit_ir.h`：IR 类型/操作/快照/虚拟元组/编译接口。
  - `src/jit/jit_frontend.cpp`：热循环 `[H,B]` → 线性 SSA IR、类型采样、内联、虚拟元组、List 策略、Bridge。
  - `src/jit/jit_opt.cpp`：Loop Peeling、GVN/LICM、Guard 消除、List 策略拆箱、intbounds、DCE。
  - `src/jit/jit_regalloc.cpp`：线性扫描寄存器分配（GPR/XMM + spill）。
  - `src/jit/jit_x64.cpp`：x86-64 发射器（Guard/Bailout/Snapshot/写屏障/分配/Bridge）。
  - `src/jit/jit_arm64.cpp`：AArch64 发射器（实验性）。
  - `src/vm/vm_jit.cpp`：热循环表、编译缓存、旧版模板 JIT 回退、W^X 代码内存、运行时入口与释放。
  - `src/vm/vm_exec.cpp`：回边 `OP_JMP` 触发与 `pyl_jit_backedge_due`。
  - `src/core/obj_containers.cpp`、`src/core/gc.cpp`：List 策略、GC 跳过标量扫描、`pyl_jit_free_proto`。
- 文档：
  - [VM 整体架构与程序流程](VM整体架构与程序流程.md)（JIT 在整体架构中的位置与设计取舍）
  - [性能对比_CPython3.15.2_2026-12-28.md](性能对比_CPython3.15.2_2026-12-28.md)
  - [技术方案.md §4.5](file:///D:/RSocket/PyOnLua/技术方案.md)
  - [SIMD 向量库性能优化使用说明与参考示例](子模块/simd向量库性能优化使用说明与示例.md)
- 测试：`tests/suite/933`–`941`、`tests/test_all.cpp::test_jit_*`（`build/tests.exe jit_`）。

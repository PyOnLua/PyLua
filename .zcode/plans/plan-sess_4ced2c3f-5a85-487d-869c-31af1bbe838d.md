## Context（只处理 Round 2 后仍遗留的 6 项）

`docs/架构优化-20261217-3.md` 中 P0–P2 大部分已落地（`ac85063/7922887/b6e1a3c/23bd789` 等）。本计划**不重做已修复项**（OldSpace 清扫页复用、MemView 列表、O(coro) retrace、Immix Chunk 回收、`free_cis` 裁剪、IC 重排、`GETGLOBAL` gen、`OP_CALL` 去 IC、`InterruptSource` 引用计数等）。仅覆盖仍遗留的：
- P1：① `old_finalizable_` 独立候选列表；② 延迟 traceback + `pyl_pcall`/`pyl_iternext` 无二次 `throw`；③ Quickening 饱和计数防 ping-pong。
- P2：④ 协程切换扁平化到 `send()/next()/await/async for` 并解除 `exec_depth > 1` 禁搬迁；⑤ 增量 Major 期间允许 Minor、短命字符串/字节/`u32str` 进年轻代、大容器卡表；⑥ Rooting 原语收敛并收紧 `Handle<T>::operator->()`。

约定：每个工作流按可独立提交的批次推进；每批统一编译+全量测试+门禁，不改 `.plc` 格式、不引入新 opcode/版本号；每个修复配回归用例。

---

## W1 — `old_finalizable_` 独立候选列表（P1.1）

**现状**：`Heap::resurrect_old_finalizers()`（`src/mm/gc.cpp:671-689`）仍 `old_.for_each(...)` 全老年代扫描；仅 `old_weak_`/`remembered_` 有独立容器。老年代 `GCObject::next` 对存活对象当前恒空。

**改动**：
- `src/mm/value.h`：在 `GCObject::flags` 增加候选去重位（如 `OBJ_FLAG_OLD_FINALIZABLE = 0x02`；保留 `HAS_UID=0x01`，登记为仅存活老对象使用）。
- `src/mm/gc.h/.cpp`：Heap 增加 `std::vector<GCObject*> old_finalizable_`（ctor reserve、`destroy_all` clear）；新增 `register_old_finalizable(GCObject*)`（按 flags 去重，跳过 null/已 `OBJ_FINALIZED`）与 `scan_old_finalizable_candidates()`（类字典 `__del__` 变化时一次性 O(old) 补扫，稳态保持 O(候选数)）。
- 登记点：
  - `allocate_impl` 老路径 / `allocate_old` / `try_allocate_old`（`src/mm/gc.cpp:173-223`）：`marked & OBJ_FINALIZABLE` 或 `td.flags & kTypeFinalizable`；
  - `evacuate` 晋升分支（`:458-463`）：晋升后按同一谓词登记；
  - `resurrect_finalizer`（`:478-516`）已是 `FINALIZED`，无需再入候选表；
  - 引擎 `gc_note_instance_finalizable`（`src/core/gc.cpp:2029-2037`）置位后若对象为老年代即登记；
  - `pyl_new_coroutine_tmp`/`gc_track_coroutine` 登记所有协程（T_COROUTINE 出生即老，终结资格由 `gc_is_finalizable` 的 `CO_SUSPENDED` 在复活时求值）；
  - `type_setattr_default`/`type_delattr_default`（`src/core/object.cpp:4660-4729`）在 `__del__` 可见性变化时调 `scan_old_finalizable_candidates()`。
- `resurrect_old_finalizers` 改为遍历 `old_finalizable_`，保留完整谓词 `(marked & OBJ_FINALIZABLE) || (td.flags & kTypeFinalizable) || hooks_.is_finalizable(...)`，保留黑/epoch/`FINALIZABLE|FINALIZED`、灰栈、`final_queue_`、`register_remembered` 逻辑。
- `atomic_finish` 在第二趟弱处理 + `filter_remembered` 之后、`old_.begin_sweep()`（`src/mm/gc.cpp:1046-1056`）前压缩：保留 `is_marked_major(o) && !(o->marked & OBJ_FINALIZED)`，被剔除者清 flags 位；死对象在槽位复用前摘除；MajorSweep 期间新建候选不在 `sweep_pages_` 快照内天然安全，保留至下轮压缩。`OldSpace::sweep_step`/`finish_sweep` 无需改动。
- 测试：`tests/test_all.cpp` 新增用例覆盖老实例 `__del__`、类后加/删 `__del__`、晋升实例、挂起协程 GC close、Sweep 期间新候选、不重复复活；可加统计检查候选表规模/无全老扫描路径；跑现有 finalizer/weakref suite 与 `PYLUA_GC_STRESS/POISON`。

---

## W2 — 异常路径提速（P1.2）

拆 2 个提交：W2a 延迟 traceback，W2b 调用/迭代无二次 throw。

### W2a 延迟 traceback
- 现状：`unwind_find`（`src/vm/vm.cpp:2617-2757`）逐帧拼 `vm.tb`、首帧 `pyl_read_file` 读盘并回显源码，捕获时立即写 `__traceback__` str。
- 帧记录：`unwind_find` 只记录轻量帧 `{Proto* p; uint32_t fault;}`（`Proto` 非移动；保留 32000 字节估算上限/截断、`MemoryError` 跳过 `__traceback__`、`--strip` 的 `line ?` 等口径），展开期不拼字符串、不读盘、不写 dict。
- 存储（推荐，避免新 GC 类型）：扩展 `InstanceExt`（`src/pyl.h:350-353`，异常实例当前未用 ext）为惰性帧数组 `Proto** tb_protos; uint32_t* tb_faults; uint32_t tb_n; uint8_t tb_lazy;`，由 `vm.alloc_fn` 分配，`gc_trav_instance`（`src/core/gc.cpp:431-447`）逐个 `gc_mark_obj` 标记 `Proto*`，`inst_free_ext` 释放；捕获挂载时对老实例执行写屏障。若实现复杂可退化为在 `InstanceExt` 存专用 GC 对象，但优先方案 A。
- 物化：新增 `materialize_lazy_traceback(vm, Value exc)`（根化异常、调用 `StrBuf` 拼帧行及源码回显/caret、`dict_set_str_internal` 写 `__traceback__`、清 `tb_lazy`）。只在：
  - 显式属性读 `e.__traceback__` / `__dict__` / `vars(e)`（在 `inst_attr_get`、`pyl_getattr_impl`/`pyl_trygetattr` 的 `__dict__` 分支、`pyl_inst_materialize` 前触发；`GETFIELD` IC miss 自然回落慢路径）；
  - `sy_exc_info`（`src/runtime/stdlib.cpp:923-938`，先物化再取 `__traceback__`）；
  - `print_exc_chain`（`src/vm/vm.cpp:6009-6067`）与顶层 `pyl_run_function` 未捕获打印（从 vm 待物化帧列表构造，保留 `StrBuf` nofail 的 OOM 路径，OOM 时至少输出帧行）。
  - 赋值 `e.__traceback__ = ...`、替换/删除 `__dict__`、`del e.__traceback__` 均丢弃惰性帧数据；用户赋值覆盖。
- 断言：`__traceback__` 仍是 `str`；`vars(e)` 可见该键（触发物化）；`sys.exc_info()[2]` 行为不变；`MemoryError`/strip/30000 截断/链深度 16 行为保留。
- 测试：现有 `514_traceback_linecache.pyl`、`297_raisefrom.pyl`、`335_lazy_attrs_barrier.pyl`、`656`/`681`/`770`/`799`/`715`、`test_strbuf_nofail`、`test_oom_uncaught`；新增用例验证捕获后未读盘/未建 Str、首次访问/打印才物化、读写覆盖语义、GC 移动下物化安全。

### W2b 无二次 throw 快路径
- `src/vm/vm.cpp`：从 `pyl_throw` 拆出 `pyl_prepare_throw(VM&, Value)`（置 `err/pending`、保留隐式 `__context__` 链接、不抛）；`pyl_throw = prepare + throw PylThrown{}`。
- 新增内部 `pyl_call_status(...)`：抽 `pyl_call_kw` 主体（`precall` + `pylV_execute`），将 `vm.err_pending` / 捕获的 `PylThrown` 转成 `{error, exc}` 状态并清 `err_pending`；非 `PylThrown` 仍原样上抛。公开 `pyl_call`/`pyl_call_kw` 保持原语义（状态错误时 `pyl_prepare_throw + throw` 一次）。
- `pyl_pcall` 直接走 `pyl_call_status`：错误直接 `pcall_land` 返回 1，不再由 `pyl_call_kw:5652` 抛、再由 `pyl_pcall:5717` 接；移除 `:5716` 冗余 pending 检查。`pyl_pcall_native` 保留其“错误码后 pending→throw 一次”逻辑。
- 新增内部 `iternext_status(vm, iter, &out, &exc)`（`Got/Exhausted/Error`）：`T_COROUTINE` 分支（`src/core/object.cpp:7522-7535`）和 `T_INSTANCE.__next__`（`:7552-7561`）返回状态，不调用 `pyl_throw`；其他分支集中捕获 `PylThrown` 归一为 `Error`；公开 `pyl_iternext` 包装为 `Error` 时仅 `pyl_prepare_throw + throw` 一次（B 轨重载复用）。FORITER/FORLOOP 可继续调用公开包装（边界一次 throw）；生成器 `m_gen_send/close/throw`（`src/runtime/methods.cpp:2306-2389`）保持各自单次边界 throw。
- 测试：现有 StopIteration/生成器/throw/GeneratorExit 用例（`4264-4294`、`4539-4549`、`277_yieldfrom`、`644_generator_throw`、`409`、`771` 等）全绿；新增 APICHECK 统计/测试确认 `pyl_pcall` 与 `__next__` StopIteration 路径不再产生二次 `PylThrown` 捕获，`err_pending`/`__context__` 幂等、嵌套异常正常。

---

## W3 — Quickening 饱和计数（P1.3）

**现状**：`ADD/SUB/MUL` 首调即原地改 `Proto::code` 为 `_II/_FF`，失配立刻改回并回落泛型；`GETTABLE/SETTABLE_LIST_I` 同样；无阈值/饱和态。

**改动**：
- `src/pyl.h` Proto 增加惰性侧表（仿 `ics`）：`uint8_t* quick_state; uint32_t quick_cap;`；首次出现可 quicken 指令成功后按 `ncode` 字节分配，初始化/反序列化清零，释放挂到 Proto 释放钩子（`gc_free_proto` 等）；**不序列化**（`.plc` 已有写前还原泛型、读入拒绝 quickened opcode 的机制，`src/compiler/serial.cpp:180-191,645`）。
- 状态机（每 code 位置 1 字节）：命中计数（同类型连续成功次数）、失配/去优化计数、饱和位、类型位：
  - 泛型成功需连续 N 次（建议 4）同类操作才改写为特化；
  - 特化失配改回泛型并累计失配；达到 M 次（建议 4）置饱和位，之后永远走泛型不再特化（阻止 int/float 等交替 ping-pong）；未饱和时失配重置命中计数并要求重新连续命中 N 次。
- 应用到所有原地改写点：`src/vm/vm.cpp:4820-4929`（ADD/SUB/MUL 泛型↔II/FF）、`3830-3990`（GETTABLE/SETTABLE↔LIST_I）；保留 k 位/指令其他位不变。
- 测试：C++ 白盒用例（或扩展 `tests/test_all.cpp:test_quickening_ff_list`）验证阈值前置、饱和后不翻转；扩展/新增 suite 用例覆盖 int/float 抖动、list[int] 抖动、结果正确及 `.plc` 往返后状态全新；跑 `652_adaptive_spec.pyl` 及 IC/quickening 全套。

---

## W4 — Rooting 原语收敛（P2.3，先于解除禁搬迁）

**目标表面**：只保留 `RootScope`（含 `Slot`：pin/slot/set/get）+ `Root<T>`（唯一 owning 单根，`raw(const NoGCGuard&)`）+ `Handle<T>`（只读视图，仅 `raw(const NoGCGuard&)`/`value()`）；`IterGuard` 改写为 `RootScope` 槽或 `Root<T>` 组合；`NoGCGuard` 计数口径统一（`vm.no_gc_depth` 与 Heap 同步/单一权威）。**退役** `LocalPin`/`PinNode`/`pyl_localpin_land`/`localpin_n0` 链路、`PinGuard`、`Rooted<T>`；内部裸 `gc_pin` 仅留白名单内实现。
- `src/pyl.h`：删除 `LocalPin`/`PinNode`/`PinGuard`/`Rooted` 定义；收紧 `Handle<T>::operator->()`（删除该接口），迁移所有 `h->` 为 `{ NoGCGuard ng(vm); auto* p = h.raw(ng); ... }` 或 `value()`/`RootScope::Slot`；`Handle` 存 VM/协程归属，APICHECK 校验槽所属协程；`Root<T>`/`Handle<T>` 构造/root_arg 适配；`IterGuard` 重写。
- 迁移批次（每批编译+APICHECK+suite）：① `src/host/pylua_api.h`；② `src/runtime/runtime.cpp`、`stdlib.cpp` 等小模块；③ `src/runtime/methods.cpp`；④ `src/core/object.cpp`；⑤ `src/vm/vm.cpp`（含 `pyl_localpin_land` 调用点、catch 落点恢复改为 RootScope 水位语义）；⑥ 删除死定义/旧 land 水位参数。
- `src/mm/gc.h`/`roots.h` 双轨：把 `gc_drain_weak_callbacks` 的 `mm::RootScope` 迁移到 engine 根面；确认 mm_smoke 后移除不再使用的重复 `mm::Root`/`Handle`/`RootScope`（保留 Heap 必要 `RootStack` 前先对齐 NoGC 计数）；同步 `tools/pin_check.py`、`trav_check.py`、`reentry_ptr_check.py`、`reentry_map.py`、`r16_r17_controls.py` 的允许原语集合，新增对退役原语与 `Handle::operator->` 的静态禁用；修正 `docs/精确根与safepoint.md`/`编码规范.md`/`内存管理.md` 的陈旧示例。

---

## W5 — 协程扁平化切换 + 解除 `exec_depth > 1` 禁搬迁（P2.1）

### W5a 通用化 InlineResume 到 CALL 调用点
- 现状：`InlineResume`（`src/pyl.h:843-850`，`vm.cpp:2809-2853`）只服务 `FORITER/FORLOOP` 两出口（yield→`caller_pc+1`，耗尽→`caller_pc`）；`send()/next()/throw()/close()` 走 `m_gen_send` 等→`pyl_resume`→嵌套 `pylV_execute`，`await/yield from/async for` 又编译成 `.send()` 调用。
- 泛化：
  - `InlineResume` 增加模式（`FORITER` vs `CALL`）、`resume_pc`（CALL 下一指令）、`dst_reg`（相对 caller `ci->base`）、完成语义（yield/耗尽/错误各自的返回值或 StopIteration 动作），保存/重取 caller `CallInfo*`/协程；保持 FORITER 路径兼容。
  - 从 `pyl_resume:5891-5927` 拆出首帧懒启动 helper（设栈/参数/kw/`push_pyframe`/清 `gen_func`）供内联复用；若预检/绑定失败则回退完整 `pyl_resume`。
  - 在 CALL 边界识别可内联恢复：给内部 Native 加恢复标签（`m_gen_send`/`m_gen_close`/`m_gen_throw`、`n_next`）或探针，在 `OP_CALL`/`precall` 的 native/bound 快路径先判定 `T_COROUTINE` + 标签，直接走内联 `inl_resume_begin`；否则原路调用 native。不调用 `pyl_resume` 递归执行；无新 opcode、不改 `.plc`。`CALL_LIST`/`TAILCALL` 首阶段不强制内联。
  - 语义：`send` 设 `resume_arg`+barrier+`may_young=1`、状态检查/切换、yield 写 `dst_reg` 并续 `resume_pc`，耗尽按 `m_gen_send` 返回规则；`next`/`__next__` 耗尽走 StopIteration（iternext 路径返回 false）；`await/yield-from` 经 `.send` 自动覆盖；`async for/async with` 经 await/send 自动覆盖。
  - 异常/展开：泛化 `unwind_inline_resumes_to`、`unwind_find` 内联分支、`YIELD`/`RETURN` 的 `inl_resume_end`，保证 CALL 模式错误从生成器冒泡到调用方当前 `pc` 的 `tryb[]`/PEP479，并正确恢复 `roots_n`/`ci`/栈。
- 阶段：先覆盖已启动同步生成器的 `send()/next()/await/async for`；再允许 `gen_func` 首帧懒启动、`pending_exc` 的 `throw/close` 注入、去掉 `asyncgen` 门禁（测试 `_prelude.pyl` pump 与 asyncgen/async-for/async-with 用例）。测试现有生成器/async 套件 + 新用例验证执行深度不增长/内联生效（可加 APICHECK 计数）。

### W5b 强制搬移审计 + 移除 `exec_depth > 1` 禁搬迁
- 加测试开关（如 `PYLUA_GC_FORCE_MOVE=1` 或让现有 `move_check` 生效）使 `gc_minor/gc_full/gc_check` 在 `exec_depth > 1` 时仍 `no_move=false`，断言回调内 `moved_bytes > 0`。
- 按边界顺序审计跨 safepoint 的裸可移动指针（复用 W4 保留原语）：
  1) `object.cpp`/`methods.cpp`/`runtime.cpp`/`stdlib.cpp`/`csv_mod`/`serialize`/`monitoring` 的用户回调；
  2) GC 事件回调（`gc_drain_weak_callbacks`、finalizer drain、aio posts）；
  3) `pyl_resume`/生成器边界；
  4) 插件桥（`ext_trampoline`/`pyl_ext_plugin_call`/hook bridges）与宿主 `pylua_api.h`（Engine/thunks）。
- 扩展 `tools/reentry_ptr_check.py` 扫描到 `src/host`/`src/ext` 并补齐 `REENTRY_CALLS`；修复后删除 `src/core/gc.cpp:1816/1840/1935` 的 `|| (g.exec_depth > 1)`；保留显式 `MoveFreeze` 与 `native_depth` yield 守卫（可拆解 `CallExecDepthGuard`/`ExecDepthGuard` 职责）。
- 测试矩阵：forced-move + `PYLUA_GC_STRESS=1`/`POISON`/`GUARD`/APICHECK 下的 `__hash__/__eq__/__iter__/__next__/__str__/__del__`、sorted key、描述符、asyncio、host/plugin 示例；全量 suite 与 stress。

---

## W6 — GC 并发/内存长期项（P2.2）

拆 3 个子批次：6a 增量 Major 期间支持 Minor；6b 短命字符串/字节/`u32str` 进年轻代；6c 大容器卡表。

### W6a 增量 Major 期间允许 Minor 回收
- `src/mm/gc.h/.cpp`、`src/core/gc.cpp`、`src/pyl.h`：把单一 `Phase` 拆为正交状态（`major_phase_=Idle/Propagate/Atomic/Sweep` + minor 活动状态），分离 `gray_`/`weak_slots_`/`promoted_this_minor_` 的 minor/major 工作集，明确 `mark_epoch_`（major）与 minor 存活色/年龄的交互。
- 移除 `collect_minor` 的 `if (in_gc_ || phase_ != Phase::Idle) return false` 硬门（保留重入/嵌套锁与 `MinorMark` 自身互斥）。
- 关键不变式（逐项实现+断言）：
  - MajorPropagate/Atomic 期间 minor 搬迁/晋升：幸存 young 的 major 黑+epoch 标记随搬迁保留；晋升到老年代的对象必须带当前 major 黑+epoch（或入 major 灰栈传播），槽重写/写屏障/remembered 正确；
  - MajorSweep 期间 minor 晋升/新分配对象不在 `sweep_pages_` 快照内天然豁免，其子图由 minor 根/遍历保活；`old_.begin_sweep()` 前已存在的新老对象必须被 major 标记或屏障覆盖；
  - `weak_slots_`/终结器在 minor 与 major atomic 之间按各自谓词处理不互相清空；`young_.clear_marks` 在 major 收尾不得破坏 minor 后颜色。
- 调度：`gc_check`/`Heap::safepoint` 在 major active 时同时按阈值执行 minor（never inside `major_step`/atomic）；`collect_full`/`gc_full` 先收口再完整回收；统计/阈值/`gc_due` 同步。
- 测试：确定性小预算 `major_step` + 分配循环强制在 Propagate/Atomic/Sweep 各阶段多次 minor；断言 young 有界、无丢对象/重复、弱引用/终结器正确；现有 GC 套件 + stress/poison。

### W6b 短命字符串/字节/`u32str` 进年轻代
- `src/core/gc.cpp:1365-1386` 把 `T_STR`/`T_BYTES`/`T_U32STR` 纳入可搬类型并注册必要 `relocate_fixup`；`T_STR` 的 `OBJ_INTERNED`、`OBJ_STR_SIDE`、大对象（超阈值）强制老年代；`pyl_str_new(..., intern=true)` 用老年代分配；`pyl_str_raw`/拼接/切片/格式化等临时串走年轻代。
- 迁移 `strtab`（仅驻留串，已强制老）与 `pyl_str_pos` 侧表：若允许年轻串启用侧表则 move 时迁移键，否则使能时转老；`gc_note_dead`/sweep 清理路径保持。
- 审计跨 GC 的借用 `data` 指针：所有 `s->data`/`b->data`/`u->data` 不得跨 safepoint 持有，改为从已根化对象重取；验证 `vm.reserved`、`Proto::name/source`、`Type::name`、dict key 等均为 GC 遍历槽并能随搬迁更新；`gc_uid`/稳定 id/hash 行为保持。
- 测试：年轻代统计确认短命串入年轻代；forced minor 搬迁后字符串/哈希/驻留/侧表/切片/拼接正确；`PYLUA_GC_STRESS/POISON` + 字符串/bytes/u32str 全套；长运行临时串减少老年代增长。

### W6c 大容器卡表（dirty-chunk/card）
- `src/mm/gc.h/.cpp`、`src/pyl.h`、`src/core/object.cpp`/`methods.cpp`、`src/runtime/methods.cpp`：
  - 为超过阈值（建议 >512 槽）的老年代 `List`/`Dict`/`Set`（及外置 `Instance` 槽数组）维护分块脏位图（按槽块/范围；外置 payload 用容器内 chunk 位图，老年代页内联槽可用地址 card）；写入屏障扩展为带槽/范围的 `gc_barrier_slot(holder, Value* slot, value)` / `write_barrier_slot`，无槽旧 `gc_barrier` 退化为整容器标脏；
  - 更新 list/dict/set/instance 的热写路径（append、setitem、setattr、清理、扩容/rehash 时整表标脏）；minor 的 `trace_remembered` 对部分脏大容器只扫脏块，新生/晋升/整表变更全扫，扫后按是否仍有幼年引用清脏位并维护 remembered 过滤；
  - 小容器保持现有对象级 remembered 路径。
- 测试：10 万级老容器仅改 1 槽触发 minor，用诊断计数验证只扫脏块（非全表）；修改/扩容/rehash/删除/弱引用/跨 major+minor 正确；stress/poison/full suite。

---

## 执行顺序与验证

建议顺序：**W1 → W2 → W3**（P1 三项）→ **W4**（Rooting 收敛，为搬移安全铺路）→ **W5**（扁平化 + 解除禁搬迁）→ **W6**（GC 并发/年轻字符串/卡表）。W2/W5 各按子批次提交；W4 迁移按子系统分提交；W6 三个子批次独立提交。

每批完成后的验证门禁：
- `./build.sh apicheck && ./build/tests.exe`；`JOBS=4 ./tools/run_suite_parallel.sh tests/suite`；`./build.sh check`；涉及 `src/mm` 时补 `./build.sh mm-apicheck`；最终 `./build.sh release`。
- 回归加固：`PYLUA_GC_STRESS=1`、`PYLUA_GC_POISON=1`、`PYLUA_GC_GUARD=1`、`PYLUA_GC_MOVE_CHECK=1`（及新增 forced-move 开关）下跑 suite + 相关 host/ext 示例。
- 各工作流更新/新增对应 C++ `tests/test_all.cpp` 用例与 `tests/suite/` 编号用例，并同步受影响的静态门禁（`pin_check.py`/`trav_check.py`/`reentry_ptr_check.py` 等）与文档口径。

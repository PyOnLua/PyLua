# 重入调用点审计（RAII 封装 / 裸指针重取 / 多余 RAII）

> 依据：`reentry_functions.md`（2027-01-01 版）的 B1 确认重入（U）与 B2 条件重入（C）函数清单；
> 范围：`src/` 除 `src/ext/`；方法：基于 136 个 TU 的 LLVM IR 精确调用图（含 253 个间接调用点裁决结果），
> 在源码层做作用域/语句边界感知的活跃性扫描，再对候选逐条人工核对。未修改任何业务代码。

## 1. 统计

| 项 | 数量 |
|---|---|
| U 目标直接调用点（源码行） | 899 |
| C 目标直接调用点（源码行） | 1431 |
| 合计 U/C 调用点 | 2330 |
| 涉及调用方函数 | 883 |
| 不同 U/C 被调函数（mangled） | 442 |
| `root_arg(`（临时 Root → Handle 的标准 RAII 封装） | 805 处 |
| `Root<...>` 局部声明 | 997 处 |
| `RootScope` 声明 | 126 处 |
| 裸 `gc_pin(` 调用 | 10 处 |

## 2. 裸指针 / Value 跨重入未重取

自动扫描：对每个调用 U 或 C 目标的调用点，查找调用前定义/赋值、调用后（到重新赋值前）仍被使用的
`T *`（T ∈ GC 对象类型集合）与 `Value` 局部量；已过滤多行实参续行、同一语句、调用行即 `return/throw`、
块作用域外分支与直线上的 `return/break/continue/throw/goto` 屏障。

| 扫描 | 候选数（过滤后） | 人工核对结论 |
|---|---|---|
| GC 裸指针 × U 调用 | 29 | 全部安全（见 §2.1） |
| GC 裸指针 × C 调用 | 21 | 全部安全（同 §2.1） |
| Value 局部量 × U 调用 | 69 | 除 §2.2 外全部安全（结果赋值/不可达分支/anchored 根） |

### 2.1 为什么候选安全

- 类型本身**不可移动**（`src/core/gc.cpp:373 gc_type_movable` 白名单只含 `BIGINT/INT64/DICT/TUPLE/LIST/SET/INSTANCE/RANGE/SLICE/ITER/NATITER/SUPER/DICTVIEW/MAPPINGPROXY/BYTEARRAY/ARRAY/FUNCTION/BOUND/WRAPPER/STR/BYTES`）：
  `Type`、`Proto`、`Coroutine`、`DecCtx`、`StringIo`、`BytesIo`、`Partial`、`MonitorState`、`PluginObj`、`Module`、`Native`、`File` 等均为 `kTypeNonMoving`，
  因此 `Type *meta`、`Coroutine *co`、`Proto *proto`、`DecCtx *ctx`、`StringIo *io` 等裸指针跨重入不会变；
  `Frame *ci` 不是 GC 对象（帧栈内存，不随 GC 移动）。
- `src/core/serialize.cpp` 的 `SerEnc::enc` 等：入口 `vm.gc.freeze++`，窗口内禁止回收与搬迁（`serialize.cpp:1157/1186/1278`）。
- 其余命中为“调用返回结果赋给变量”或路径不可达（如 `pyl_truthy` 的 `pyl_call` 分支以 `pyl_error` 结束，后续行位于另一分支）。

### 2.2 发现的结构性隐患：pin 形式的 `Root<Value>` 后 `return` 原始局部量（5 处）

写法为 `Root<Value> p(vm, x);`（slot-pin，GC 搬迁只更新 `co->roots[idx_]`，**不回写局部量 `x`**），
在可能重入的 `dec_signal_check` 之后 `return x;` 而不是 `return p.get();`：

| 位置 | 函数 | 代码 |
|---|---|---|
| `src/core/decimal.cpp:344→346` | `dec_construct`（double 分支） | `Root<Value> pr(vm, r); dec_signal_check(...); return r;` |
| `src/core/decimal.cpp:973→975` | `dec_unary` | `Root<Value> pr(vm, rv); dec_signal_check(...); return rv;` |
| `src/core/decimal.cpp:985→987` | `dec_abs` | 同上 |
| `src/runtime/decimal_mod.cpp:117→119` | `dm_finish` | `Root<Value> p(vm, rv); dec_signal_check(...); return rv;` |
| `src/runtime/decimal_mod.cpp:545→547` | `dm_from_float` | `Root<Value> p(vm, r); dec_signal_check(...); return r;` |

- 现状**不构成 UAF**：`T_DECIMAL` 不在 `gc_type_movable` 白名单内（非移动），且 pin 根保证整个 `dec_signal_check`
  期间对象不被回收，所以返回的原始 `Value` 仍指向同一对象。
- 但与同函数内其它分支的 `return pr.get();`（如 `decimal.cpp:338`）不一致；若将来 `T_DECIMAL` 被加入
  `gc_type_movable`，这 5 处会立即变成返回指向 from-space 的悬垂 Value。建议改为 `return p.get();`。
- 对照：`Root<Value> x(RootLocalTag{}, vm, local)` 是地址锚定根（`addr_root_attach`，GC 直接回写 `local`），
  此类写法后 `return local;` 是正确的（例如 `decimal.cpp:577`、`rt_class.cpp:959`、`obj_attr_get.cpp:1626`、`methods_misc.cpp:792`）。

除上述 5 处外，未发现“GC 裸指针/Value 跨重入调用未重取”的实锤缺陷。

## 3. 调用点前是否有 RAII 封装

- 接收 `Handle<T>` 的 U/C 入口（`pyl_call*`、`pyl_pcall*`、`dict_get/set/del`、`pyl_getattr`、`pyl_eq`…）在源码层
  只能由 `Root`/`root_arg` 取得句柄；扫描确认这些调用点均以 `::pyl::root_arg(vm, ...)`（805 处）或具名 `Root<T>` 封装传入，
  符合 AGENTS.md 的精确根纪律。
- 以裸指针为参数的重入入口（如 `dec_signal_check(vm, DecCtx*)`、`pyl_ext_hook_*(vm, PluginObj*, ...)`）
  所指类型均为非移动类型，或由 `HookFrame` 等上层守卫保活；可移动类型一律经 `Root`/`Handle`/`IterGuard` 传递。
- 未发现“调用前缺少必要 RAII 封装”的调用点。

## 4. 多余的 RAII 封装

- 工程自带 R14（`python3 tools/reentry_map.py --pins`）：`冗余 0（函数级 0 / 窗口级 0；配对 0 / 守卫 0）；需保留 808；不判 27`。
  （该工具使用正则分类器，与本次 IR 清单口径不同，仅作参考。）
- 以本报告的 IR 判定为准做的扫描：
  - **A 类函数（全函数到不了任何重入原语）内仍有 194 处局部 `Root<...>`/`RootScope`/`gc_pin(` 声明**（约 57 个文件）。
    A 类函数内不会发生回收/搬迁，这些根对 GC 安全并非必需；但多数是用作向 `Handle<T>` 形参（或 `list_push(const Root<List>&)` 等重载）
    构造句柄的来源，或用于承载 `root_arg` 不可替代的值绑定；属“按 API 形态可以收敛、非纯冗余”的候选。
    主要分布：`fiber_sched.cpp nf_sched_timer_add`(10)、`rt_builtins.cpp n_open`(5)、
    `obj_attr_lookup.cpp pyl_lookup_attr`(4)、`obj_attr_lookup.cpp pyl_descr_cache_get`(3)、
    `ts_core.cpp n_ts_stats`(3)、`collections_native.cpp n_collections_most_common`(3)、`executor_mod.cpp ex_take_one`(3) 等
    （注：该扫描按 IR 行号界定函数范围，内联在结构体内的成员函数行号归属可能有偏差）。
  - **U/C 函数内“词法块中无任何 U/C 调用”的 `Root`/`RootScope` 窗口候选 216 处**；因部分间接/行内调用的 IR 行号缺失，
    该扫描存在假阳性，仅作人工复核线索（例如 `obj_compare.cpp` `pyl_hash` 的 `Root<Value> pt` 实际上其 `pyl_hash` 递归调用在该块内，
    但调用记录无行号而被误判为空窗）。未据此认定任何一处为真实冗余。
- 结论：**未发现确定可删的多余 RAII**；可收敛项集中在 A 类函数里仅用于构造 `Handle` 的具名 `Root`（可改用 `root_arg` 临时根）。

## 5. 附：扫描产物

- `/tmp/pyl_ir/ptr_hits2.json`（U 调用指针候选，29 条）
- `/tmp/pyl_ir/ptr_hits_C.json`（C 调用指针候选，21 条）
- `/tmp/pyl_ir/val_hits.json`（Value 局部量候选，69 条）
- `/tmp/pyl_ir/raii_A_local.json`（A 类函数内局部 Root/RootScope/gc_pin 候选，194 条）
- `/tmp/pyl_ir/raii_redundant.json`（U/C 函数空窗 Root 候选，216 条，含假阳性）

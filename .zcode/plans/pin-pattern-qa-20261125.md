# gc_pin / gc_unpin 去句柄化咨询记录（只读 · 2026-11-25）

性质：只读咨询的问答留档。本轮没有改任何代码；唯一的落盘改动是 `docs/嵌入指南.md` §5 第 1 条后面加了 5 个子项（未提交）。

时间线（均为 2026-11-25）：

1. 用户问：gc_pin / gc_unpin 的心智负担太大，太容易出问题，有什么模式可以避免使用吗？
2. 三路只读勘察（子智能体）返回，主回答见 §1。
3. 用户经选项裁定落地范围＝全量迁移；我提交实施计划（原文见 §2），**未获批**（ExitPlanMode 被拒），**未实施**。
4. 追问一：咽喉点函数上有没有 notneedpin 标记（§3）。
5. 追问二：介绍"宿主 C++ 异常不得穿越任何 pyl_* / Engine 边界"（§4）。该回答随后按用户指令并入 `docs/嵌入指南.md`，那是本轮唯一落盘的改动。
6. 用户要求把全部回答（含子智能体的回答）记成本文件：§5–§7 是三份勘察报告的全文。

## 0. 阅读须知

### 0.1 证据分级

本轮没有构建，没有跑任何测试、stress、POISON 或 NTH 扫描。文中的结论按可靠程度分三级：

| 级别 | 含义 | 包含哪些 |
|---|---|---|
| A | 我亲自读过代码核对过 | `gc_pin` / `gc_unpin` 定义（`src/pyl.h:1111-1125`）；`pyl_call_kw` 入口（`src/vm/vm.cpp:2800-2824`）；`pyl_pcall` 与 `pcall_land`；`pyl_resume` 入口的 `co->resume_arg = arg`；`pylV_execute` 的局部 `jmp_buf rec` 与 `vm.recover`；`object.cpp` 咽喉点实例分支（`pyl_hash`、`pyl_ne`、`pyl_truthy`、`pyl_len`、`pyl_contains`、`pyl_getiter`、`pyl_iternext`）；`pyl_cmp` 的两个 `PinGuard`；`repr.cpp`、`strconv.cpp` 的同类站点；`dict_get` / `dict_set` / `dict_find_index` / `dict_del`；咽喉点与通用字典函数定义行没有 `notneedpin` 标记；`csv_mod.cpp` 四个无句柄 pin；`stdlib.cpp` 的 `pin_o` / `pin_e` 全仓只剩两处引用；`throw_deliver`；`pylua_api.h` 的 `try_call` / `guarded_from` / `def_fn_sig`，以及头文件内 `try {` / `catch (` 零命中；全仓 `setjmp(` 使用点；两个现存残留 |
| B | 子智能体读码归类，我抽查过一部分 | "只传不留"约 60 处（我抽查了其中十来处，全部成立）；各场景的数量；R14 的盲区 |
| C | 子智能体的读码推断，没有任何一方验证 | 另有约 45 处疑似冗余（装载器、decimal 族等）；`Engine::env_` 不在根集；`gc.user_pause` 没有落点恢复；守卫构造不判空指针；文档数字漂移；trav_check 白名单注释与代码不符 |

### 0.2 计数口径

两份报告的数字略有出入，因为口径不同：

| 口径 | 报告三（现状普查） | 报告二（场景分类） | `docs/内存管理.md` §5.4 自报 |
|---|---|---|---|
| 裸 `gc_pin` | src 内 210 行；全仓 232 行（含 `tests/` 22 行） | 207 个调用站点，其中不留句柄 27 个 | 211 行 |
| 裸 `gc_unpin` | src 内 229 行；全仓 242 行 | 未计 | 230 行 |
| `Rooted<T>` | 30 处 | 30 处 | 30 处 |
| `PinGuard` | 28 处 | 28 处 | 33 处 |
| `IterGuard` | 25 处 | 25 处 | 31 处 |
| 帧级水位 | 10 处 | 10 处 | 11 处 |

文档自报的 PinGuard 33、IterGuard 31，两份报告都复现不出来。

### 0.3 并入本文件时做的处理，以及对我早期说法的更正

- **HTML 转义**：三份报告是从任务通知里转录的，通知里的 `&gt;` `&lt;` `&amp;` 已还原成 `>` `<` `&`。
- **标题层级**：报告内的标题整体降了两级（`#`→`###`、`##`→`####`、`###`→`#####`），以便挂在本文件的 §5–§7 下面。标题的文字没有改，正文一字未动。
- **源码路径**：我给子智能体的提示词把源码目录写成了 `runtime/` 和 `include/`，实际在 `src/` 下（`core` / `runtime` / `vm` / `host` / `compiler`）。报告一里已经更正。
- **suite 329/330**：我在给第二路的提示词里假设它们是"pin 漏了导致 UAF"的案例。报告二指出它们是 threads worker 的 OOM 路径回归，与 pin 无关。
- **"咽喉点约 23 处只传不留"**：这个数偏大。逐处核对时发现 `pyl_getiter`（`object.cpp:2608`）的回落分支和 `pyl_iternext` 的 CSVREADER 分支（`object.cpp:2737`）在调用之后仍然解引用操作数，不属于纯只传不留。§2 的计划里已改成"不删，改 `PinGuard`"。

## 1. 主回答：有什么模式可以避免使用 gc_pin / gc_unpin

结论先说：**有，而且不用换 GC。**

### 1.1 负担从哪来

三路只读勘察，关键点逐处读过代码核对：

- GC 非移动，`gc_alloc` 永不回收，回收只发生在 vm.cpp 的 17 个 `gc_check`。native 代码到得了 GC 点的唯一途径是重入脚本。
- `gc_pin` 就是往当前协程栈顶压一格，句柄是栈下标；`gc_unpin` 不做任何校验（`src/pyl.h:1111-1125`）。
- 现状：src 内裸 `gc_pin` 约 210 行、`gc_unpin` 约 229 行，另有守卫 83 处、帧级水位 10 处。
- 写代码的人要同时回答三件事：这次调用会不会跑用户代码；窗口每条出口都配对了吗；句柄还有效吗。历史上出的事故几乎全是后两问（槽被换值、提前 unpin、误删真 pin），而第一问大半是白问的。

### 1.2 模式：两句话

| | 规则 | 消掉什么 |
|---|---|---|
| 1 | **传出去的不归你管**。`pyl_call` / `pyl_pcall` / `pyl_resume` 入口都先把实参压栈，之后才有 GC 点（已核对） | 所有"围着调用保护实参"的 pin：咽喉点约 23 处、其它调用点约 39 处。排序热路径 `pyl_cmp` 里的两个 `PinGuard` 也在此列 |
| 2 | **要留的放进作用域**。新增 `RootScope`：构造记水位，析构清一段，作用域内的根不配对、不持句柄 | 出参句柄、变长数组、累加器回写、多出口配对。"错 unpin 致命"这一类从结构上消失 |

剩下真正需要根的只有一种：**回调返回值还要跨下一次重入继续用**。例如 `src/core/repr.cpp:272` 的 `PinGuard rp`，上轮被误删的三处正是这一类。这种躲不掉，但它是局部的，一眼能看出来。

（"咽喉点约 23 处"这个数偏大，见 §0.3 最后一条。）

### 1.3 不推荐的路

保守栈扫描（自动扫 C++ 栈找根）是唯一能做到零负担的办法，但不适合这个项目：

- 与可替换分配器、ASan 直通两条既定设计冲突。
- `List.items` / `Dict.entries` 是独立 malloc 的载荷，从指针映射不回持有者。
- 正确性要依赖编译器的寄存器分配，出错时无声。

### 1.4 顺带核实了两个现存残留

都是上轮清理 pin 留下的：

- `src/runtime/stdlib.cpp:848` 和 `:858` 的 POSIX 分支还在引用已删除的 `pin_o` / `pin_e`，POSIX 构建应该编译不过（本机是 Windows，编不到这段）。
- `src/runtime/csv_mod.cpp:913-919` 有四个无句柄的 `gc_pin` 从不回收，引导后主栈活窗永久多 4 格。无害，但说明漏摘没有任何东西会报。

### 1.5 需要说明的口径

- "约 39 处只传不留"是勘察 agent 读码归类、我抽查了其中十来处，没有跑 stress 验证。
- 另有约 45 处疑似冗余（装载器、decimal 族等）依赖"对象已被别处挂根"的全局推理，正是上轮工具误判的那类，这次我不打算动。

### 1.6 落地范围的选项与裁定

问：这套模式落地到什么范围？

| 选项 | 说明 |
|---|---|
| 全量迁移 (Recommended) | 两句话模型 + RootScope；src 内约 210 处裸 pin/unpin 全部迁成守卫或作用域，只留调度循环 NEWDICT 和插件 C ABI 两处。分阶段、每阶段独立门禁，可停在任一阶段。改动最大，但 src 里不再有裸 gc_unpin。 |
| 棘轮迁移 | 同样的规则和 RootScope，但只迁危险形态：传参 pin、出参句柄、变长数组、累加器回写、多出口配对（约 120 处）。其余简单配对保持现状，并用静态规则禁止新增裸 pin。风险小，但两种风格继续并存。 |
| 只立规则 | 不加 RootScope、不迁移存量。只删传参类冗余 pin（约 60 处）、文档改成两句话模型、修两个残留。最小改动，句柄类风险原样保留。 |

用户的选择：**全量迁移 (Recommended)**。

这是范围裁定，不等于批准实施。

## 2. 落地范围裁定后的实施计划（原文，未获批）

状态：计划经 ExitPlanMode 提交后被拒（Permission denied），**没有获批，没有实施**。之后为"新建本文档"和"并入嵌入指南"又各提交过一次计划：前者被拒，后者获批并已执行。

计划原文如下：

````markdown
# 去句柄化：把 gc_pin/gc_unpin 收成"两句话模型"

## Context

`gc_pin`/`gc_unpin` 的负担来自三问：这次调用会不会跑用户代码、每条出口配对了吗、句柄还有效吗。历史事故几乎全在后两问（槽被换值、提前 unpin、误删真 pin、句柄 0 哨兵），而第一问大半白问——`pyl_call_kw` / `pyl_pcall` / `pyl_resume` 入口都先把实参压栈，之后才有 GC 点（已逐处核对：`vm.cpp:2800-2824`、`2919-2938`）。

现状：src 内裸 `gc_pin` 约 210 行、`gc_unpin` 约 229 行，守卫 83 处，帧级水位 10 处。用户裁定：**全量迁移**。

目标终态：
1. **传出去的不归你管**——围着调用保护实参的 pin 全删，并用规则禁止回流。
2. **要留的放进作用域**——`RootScope` 记水位、析构清一段，根不配对、不持句柄。
3. src 内裸 `gc_unpin` 只剩三处例外（调度循环 NEWDICT、插件 C ABI、带本地 setjmp 的函数）。

## 新增 API（`src/pyl.h`，紧邻 PinGuard）

```cpp
struct RootScope {
  VM& vm; Coroutine* co; uint32_t wm;
  explicit RootScope(VM& vm_) : vm(vm_), co(vm_.co), wm(co->stack_top) {}
  ~RootScope() { stack_shrink_top(co, wm); }            // 清 [wm, top)
  void keep(Value v) { gc_pin(vm, v); }                 // 钉住即不管
  uint32_t slot(Value v) { return gc_pin(vm, v); }      // 可变槽
  void set(uint32_t s, Value v) { co->stack[s] = v; }   // 换值不换槽
  Value get(uint32_t s) const { return co->stack[s]; }
};
```

- 零新机制：就是现有 `gc_pin_frame` / `gc_unpin_frame` 的 RAII 外壳。
- 使用域同守卫：native 与宿主层。禁入 `pylV_execute` 和带本地 setjmp 且落点后继续执行的函数。
- longjmp 跳过析构时，槽位由既有三处收缩点清掉（`pyl_call_kw` 返回、`pcall_land`、unwind），与 `PinGuard` 同契约。
- APICHECK：析构断言 `vm.co == co && co->stack_top >= wm`。
- 现有 `Rooted<T>` / `PinGuard` / `IterGuard` / `SbGuard` 保留不动（已是 RAII，83 处不迁移）。

## 迁移规则

| 形态 | 现状 | 迁成 |
|---|---|---|
| 只传不留 | `pin` → `pyl_call(…,&v…)` → `unpin`，之后不再解引用 | **删除** |
| 单个 fresh 对象跨重入 | 裸 pin | `Rooted<T>` |
| 单值换持 | `pin` + `stack[pin] = v` | `PinGuard` + `rebind` |
| 迭代 | 裸 it/elem pin | `IterGuard` |
| 累加器 / lambda 复用槽 / 多出口 | 句柄 + 逐出口摘 | `RootScope` + `slot`/`set` |
| 变长数组（map/zip/worker/dialect/`PinnedCallArgs`） | alloca 句柄数组 | `RootScope` + `keep` |
| 出参句柄（`re_arg_pattern` / `coerce_setarg` / `dec_operand_or_null` / `OpSlots`） | `*pin_out` + `if (h) gc_unpin` | 按值返回，调用方 `Rooted`/`keep`；"0=未钉"哨兵消失 |
| 装载器帧级水位 | `gc_pin_frame` + 无句柄 pin | `RootScope` + `keep` |

**保命原则**：除"只传不留"外不重新论证任何 pin 的必要性——迁移只允许让根活得更久，不允许更短。上轮误删 3 处真 pin 就是重新论证出的祸。

**保持手工的例外**：`vm.cpp:2303` NEWDICT（调度循环禁 RAII）；`methods.cpp:1019` `m_list_sort`、`csv_mod.cpp` dialect 的 `vp[8]`、`stdlib.cpp` json dumps/loads、`serialize.cpp` dumps/loads（本地 setjmp）；`loadlib.cpp:396-402` `x_pin`/`x_unpin`（外部 C ABI）；`tests/test_all.cpp`。

## 实施步骤

**阶段 0 — 修两个现存残留**
- `src/runtime/stdlib.cpp:848,858`：POSIX 分支引用已删的 `pin_o`/`pin_e`，删这两行回写（Windows 分支 `:782` 已是同形）。
- `src/runtime/csv_mod.cpp:912-919`：四个无句柄 pin 永不回收，删除（实参由 `pyl_call` 入栈成根）。

**阶段 1 — 立"传不钉"契约并删只传不留**
- 运行期证明：`VM` 加 `reentry_seq` 计数（`pylV_execute` 入口、native 派发、drain 回调、显式 `gc_full` 处自增）；APICHECK 下 `pyl_call_kw` / `pyl_resume` 入口取快照、压栈后断言未变。
- 删除候选（逐处按规则核对后才删）：`object.cpp` 咽喉点约 20 处、`pyl_cmp:1071-1072` 两个 `PinGuard`（排序热路径）、`repr.cpp` 2 处（`PinGuard rp` 两处保留——上轮误删的那类）、`strconv.cpp:94-98,112-116`、`gc.cpp:1734-1739,1789-1794`、`loadlib.cpp:112-118`、`regex.cpp:1451-1460`、`channel.cpp:147-149`；`vm.cpp:502-509`、`import.cpp:139`、`methods.cpp:1175-1180`、`pylua_api.h:540,576` 读码后定。
- 调用后仍解引用操作数的（`pyl_getiter:2608` 回落分支、`pyl_iternext` 的 CSVREADER 分支）不删，改 `PinGuard`。
- 完整门禁。

**阶段 2 — `RootScope` 落地**
- 加结构体与 APICHECK 断言；`tests/test_all.cpp` 加单测：嵌套、累加器换值、变长 keep 跨 `pyl_call`（stress 下）、`try_call` 抛错后落点清槽、协程栈上的作用域。
- `tools/reentry_map.py` 的 `GUARD_RE` 认 `RootScope` 窗口，R14 开始判作用域内的冗余；`tools/trav_check.py` R5/R6 的保护事件加 `RootScope`/`keep`/`slot`。
- `reentry_map.py --apply` 刷新 `notneedpin` 标记。

**阶段 3 — 全量迁移**（按批，每批构建 + 套件常态 + 单测后一句话报结果）
- 3a 出参句柄退役：`regex.cpp:1034`、`methods.cpp:1394` 及 9 个调用方、`decimal.cpp:246` 及消费者、`decimal_mod.cpp:103-129`。
- 3b 变长：`runtime.cpp` `n_map`/`n_zip`、`channel.cpp:139-153`、`pylua_api.h:234-251`。
- 3c 累加器/复用槽/多出口：`runtime.cpp` reduce/sum/min/max/any/all/filter、`regex.cpp` finditer/sub/split、`import.cpp`、`stdlib.cpp` `json_to_yy`、`vm.cpp` 的 `pyl_arith`、inplace 族、precall T_TYPE、四个入口函数。
- 3d 装载器与集合运算：`import.cpp:270`、`prelude.cpp:165,219`、`zlib_mod.cpp:305`、`methods.cpp` 五处 `gc_pin_frame`。
- 3e 宿主层：`pylua_api.h` Conv 容器四处、`call_async`。
- 完整门禁。

**阶段 4 — 门禁与文档**
- R16：`src/` 内裸 `gc_pin`/`gc_unpin` 只许出现在例外清单，其余报错。
- R17：只传不留的 pin 报错。
- R18：`pyl_call_kw` 实参压栈前只许调 `stack_grow`；`pyl_resume` 的 `co->resume_arg = arg` 先于任何调用。
- `gc_unpin` 加 APICHECK 越界断言。
- 文档：`docs/内存管理.md` §5–§7 重写为两句话模型、`编码规范.md` §9、`嵌入指南.md` §5、`已知问题.md`、`防再发机制实现计划.md` 的非目标条目。

## 验证

- 静态：`./build.sh check`（R1–R18 + 指针卫生）零命中。
- 构建：改 `pyl.h` 后删二进制全量重建；release 与 apicheck 两档。
- 套件 130 × 常态 / stress / stress+POISON；单测 ×3 档；apicheck validate；六个嵌入示例；`tools/notneedpin_audit_run.sh`（阳性对照命中 + 正式零命中）。
- 新增 suite 用例（先查号，现至 330）：实例 `__hash__`/`__eq__`/`__lt__`/`__str__`/`__next__` 钩子里触发 GC，操作数只存 native 局部的形态——`dict(zip(生成器,…))`、`set(map(…))`、`sorted(实例, key=…)`、`join`、`re.sub` 函数替换、decimal 与 int 混算。
- NTH：富代码脚本本体步长 1 细扫叠 POISON（上轮留下的空档，正是拦"删多了"的手段）。
- 性能：`bench_nativecall` + 排序/哈希微基准，同批交错 A/B；预期持平或更好。
- POSIX 那两行本机编不到，只能靠对照 Windows 分支人工确认，交付时如实标注。

## 执行注意

- 小批推进，每批一句话报结果；长测试放后台。
- 套件在仓库根跑，`.out` 用 LF 归一，比较走 shell 级 `2>&1` 合流。
- 脚本一律 Write/Edit，不走 heredoc。
- 不提交，除非你要求。

## 不做的事

- 保守栈扫描：与可替换分配器、ASan 直通两条设计冲突，且 `List.items`/`Dict.entries` 是独立载荷映射不回持有者。
- `dict_set`/`set_add` 内部自保容器：调用方一行 `Rooted` 已有 R5 把关，不值得动核心热函数。
- 约 45 处依赖"对象已被别处挂根"的疑似冗余（装载器、decimal 族）：上轮工具误判的正是这类，不动。
- 插件 C ABI、测试代码不迁移。

## 本轮之外的发现

勘察时读码推断、未实机复现，建议单开：
- `Engine::env_` 是跨调用缓存的裸 `Dict*`，而 `__main__` 全局表不在根集里，宿主走非闭包路径到安全点时可能悬垂。
- `gc.user_pause` 没有落点恢复，宿主 `gc_disable()` 后被 longjmp 穿过会让 GC 永久停用。
````

## 3. 追问一：咽喉点函数上，注释了 notneedpin 标记了吗

**没有，也不该有。**

`pyl_hash:656`、`pyl_eq:764`、`pyl_ne:742`、`pyl_cmp:964`、`pyl_truthy:2361`、`pyl_len:2399`、`pyl_contains:2431`、`pyl_getiter:2569`、`pyl_iternext:2711`，以及 `dict_get/set/del/find_index`、`set_add/set_has` 的定义行都未标；只有 `_str` 变体（`dict_get_str:593`、`dict_set_str:604`、`set_has_str:647`）带标记。原因很直接：标记的含义是"整函数不重入"，而这些函数体内有 `pyl_call`，标了会被 R13 当过期标记报出来。"操作数由被调方自保"这条性质现在只写在注释里，标记系统表达不了。

核对所用的定义行（`src/core/object.cpp`）：

| 函数 | 行 | `// notneedpin` |
|---|---|---|
| `set_add` | 157 | 无 |
| `set_has` | 165 | 无 |
| `dict_get` | 456 | 无 |
| `dict_set` | 477 | 无 |
| `dict_find_index` | 519 | 无 |
| `dict_del` | 538 | 无 |
| `dict_get_str` | 593 | 有 |
| `dict_set_str` | 604 | 有 |
| `dict_del_str` | 627 | 有 |
| `set_has_str` | 647 | 有 |
| `pyl_hash` | 656 | 无 |
| `pyl_ne` | 742 | 无 |
| `pyl_eq` | 764 | 无 |
| `pyl_cmp` | 964 | 无 |
| `pyl_truthy` | 2361 | 无 |
| `pyl_len` | 2399 | 无 |
| `pyl_contains` | 2431 | 无 |
| `pyl_getiter` | 2569 | 无 |
| `pyl_iternext` | 2711 | 无 |
| `pyl_eq` / `pyl_ne` / `pyl_cmp` / `pyl_contains` / `pyl_truthy` / `pyl_len` / `pyl_getiter` / `pyl_iternext` 的 dst 尾参重载 | 2778–2837 | 无 |

其它文件里的同类入口也都没有标记：`src/core/repr.cpp` 的 `repr_impl`（69）、`pyl_repr`（284）、`pyl_strvalue`（286）；`src/core/strconv.cpp` 的 `format_value`（86）；`src/vm/vm.cpp` 的 `pyl_call`（2796）、`pyl_call_kw`（2800）、`pyl_pcall`（2849）、`pyl_pcall_native`（2872）、`pyl_resume`（2919）。

## 4. 追问二：介绍"宿主 C++ 异常不得穿越任何 pyl_* / Engine 边界"

这条是 `docs/嵌入指南.md` §5 第 1 条。一句话：内核和宿主用的是两套互不相通的错误通道，任何一套跑到对方地盘上，现场都没人收拾。

### 4.1 两套通道

| | 内核（`src/`） | 宿主 TU |
|---|---|---|
| 编译 | `-fno-exceptions -fno-rtti`（build.sh:73） | 可以开异常；`pylua_api.h` 是模板头，在宿主 TU 里展开 |
| 出错 | `pyl_error` → `pyl_throw` → longjmp 到 `vm.recover` | 普通 C++ `throw`（`std::string`、`std::vector`、`bad_alloc` 都可能抛） |

### 4.2 "边界"指两个方向

- **宿主调内核**：`eng.call(...)`、`eng.run_source(...)`、直接调 `pyl_*`。`Conv<T>::to/from` 也是宿主代码，在 `Engine::call` 系列里执行。
- **内核调宿主**：脚本执行到宿主注册的函数时，内核反过来调宿主的 lambda 和类方法。`def_fn_sig` 把 lambda 直接登记成 native 函数（`src/host/pylua_api.h:602-608`），头文件里没有任何 try/catch 包裹。

### 4.3 宿主异常穿过来会坏在哪

内核每个函数都假定"从这里出去只有正常返回和 longjmp 两条路"。C++ 异常走的是第三条路，路过的帧一行收尾代码都不跑：

1. **恢复点变成野指针**。`pylV_execute` 的 `jmp_buf rec` 是栈上局部变量，进来时 `vm.recover = &rec`，出去时才还原（`src/vm/vm.cpp:1950-1960`）。异常穿过这一帧，`vm.recover` 就指向一块已销毁的栈内存，下一次脚本出错会 longjmp 进去。
2. **VM 状态停在半途**。`pyl_call_kw` 靠 `vm.native_depth--` 和 `stack_shrink_top(co, top)` 收尾（vm.cpp:2800-2824），跳过就是计数永久多 1、协程栈上留半截帧。`pyl_resume` 已经切了 `vm.co` 并压了 `resume_top = &rf`（vm.cpp:2919-2938），跳过收尾后这两个都指向死帧。
3. **这条路本身没有保证**。内核帧是按"不会有异常经过"编译的；在有些工具链上可能碰巧能展开，测试全绿，换编译器或选项也可能直接 `std::terminate`。这一点我没有在本机实测，是按编译选项推的。

对照组是脚本出错时的路径：longjmp 落到落点后，`pcall_land`（vm.cpp:2828-2847）逐项复原，弹半压帧、水位回退、`vm.recover` 还原、清 StrBuf。C++ 异常不经过任何落点。

**并入嵌入指南时更正的一处**：上面第 2 点说 `pyl_resume` 跳过收尾后"`vm.co` 和 `resume_top` 都指向死帧"，不够准确。`vm.co` 指向的是被恢复的协程对象，问题在于切不回来；指向死帧的只有 `resume_top`（指向局部帧 `rf`）。嵌入指南里已按这个意思写。

### 4.4 反方向同理：脚本错误不是 C++ 异常

宿主写 `try { eng.call(...) } catch (...)` 永远接不到脚本的 `raise`。longjmp 会跳过宿主的 try 块，直接飞到最近的 `vm.recover`：

- **宿主正处于某个回调里**：落到调它的那层 VM 帧，回调里没析构的 C++ 对象被跳过。
- **宿主在栈顶、下面没有恢复点**：落 CLI 的致命锚，否则打印 `pylua internal: throw outside execution` 后 abort（vm.cpp:177-186，`throw_deliver`）。

### 4.5 宿主该怎么做

- **回调里**：try/catch 吞净再返回。要么返回兜底值，要么转成脚本异常（`def_native` 里 `pyl_error(vm, EXC_RUNTIME, ...)`）。
- **调脚本**：用 `try_call` / `try_call_async`。`try_call` 内部走 `pyl_pcall`，返回值转换另有 `guarded_from` 兜底（pylua_api.h:501-516、766-789）。错误变成 `false` + `last_error()`，宿主栈帧正常返回，宿主自己的 RAII 对象正常析构。

### 4.6 和 §2 那份计划的关系

`RootScope` 在两种通道下都成立：脚本出错时 longjmp 跳过析构，槽位由落点清掉；宿主异常在回调内部被接住时正常展开，析构照常跑。

现有的 `PinnedCallArgs` 有一条缝：它在构造函数的初始化列表里做转换，转换抛异常时对象没构造完，析构不跑，前面已钉的槽要等下一次调用边界才回收。迁到 `RootScope` 后这条缝消失。异常本身要不要接住，仍然是宿主的事。

计划内容不受这两问影响。

### 4.7 后续：并入嵌入指南（已执行）

用户指令：把这一问的回答添加到 `嵌入指南.md` 中。计划获批后执行，未提交。

- 位置：`docs/嵌入指南.md` §5 第 1 条。规则句原样保留，后面加 5 个缩进子项：为什么、"边界"指两个方向、穿越的后果、反方向同理、宿主做法。
- 与对话里这版回答的三处不同：引用代码一律写函数名、不写行号；第 4.3 节第 3 点标了"读码推断，未实测"；`pyl_resume` 那句按 §4.3 的更正写。
- 验证：`git diff --stat` 只有这一个文件，+5 行；按字节统计 CR 0、LF 197，行尾仍是纯 LF；第 2 条起原样衔接，编号没动。

## 5. 子智能体报告一：GC 模型与根来源勘察（全文）

### PyOnLua GC 模型与根来源勘察报告（只读）

全程只读，未改任何文件，未编译、未运行测试。所有结论来自读码；第 9 节里标“读码推断”的条目没有实机验证。

**路径约定**：仓库里没有 `runtime/`、`include/`、`runtime/gc*.h`、`runtime/vm*.cpp`，源码在 `src/` 下。下文短名对应：

| 短名 | 绝对路径 |
|---|---|
| `gc.cpp` | `D:\RSocket\PyOnLua\src\core\gc.cpp` |
| `pyl.h` | `D:\RSocket\PyOnLua\src\pyl.h` |
| `vm.cpp` | `D:\RSocket\PyOnLua\src\vm\vm.cpp` |
| `object.cpp` | `D:\RSocket\PyOnLua\src\core\object.cpp` |
| `runtime.cpp` / `stdlib.cpp` / `loadlib.cpp` / `import.cpp` / `prelude.cpp` | `D:\RSocket\PyOnLua\src\runtime\` 同名文件 |
| `channel.cpp` / `serialize.cpp` | `D:\RSocket\PyOnLua\src\core\` 同名文件 |
| `codegen.cpp` / `serial.cpp` | `D:\RSocket\PyOnLua\src\compiler\` 同名文件 |
| `pylua_api.h` / `pylua_ext.h` | `D:\RSocket\PyOnLua\src\host\` 同名文件 |
| `pylua_main.cpp` | `D:\RSocket\PyOnLua\cli\pylua_main.cpp` |
| `test_all.cpp` | `D:\RSocket\PyOnLua\tests\test_all.cpp` |
| `build.sh` / `CMakeLists.txt` | `D:\RSocket\PyOnLua\` 同名文件 |
| `内存管理.md` / `编码规范.md` / `嵌入指南.md` / `防再发机制实现计划.md` / `已知问题.md` | `D:\RSocket\PyOnLua\docs\` 同名文件 |
| `技术方案.md` | `D:\RSocket\PyOnLua\技术方案.md` |

**七个决定设计空间的事实**

1. GC 对象非移动，地址分配后到释放前不变。会搬走的只有两样：VM 栈缓冲区和容器载荷数组。
2. 分配点不是 GC 点。`gc_alloc` 永不回收，也永不清零。
3. 回收只发生在 17 处 `gc_check` 加 3 处 native 内显式 `gc_full`。
4. pin 不是对象头位，也不是 pin 表。pin 就是“把值压到当前协程栈顶槽并抬高 `stack_top`”，句柄是槽下标。
5. 根扫描窗是 `[0, stack_top)` 全部。`pyl_call` 按值返回并弹栈，返回值一出来就不在根集里。这是 native 需要 pin 的唯一根源。
6. `__main__` 全局表不是根（只在内嵌和 REPL 的持久 env 路径上）。
7. 调度循环内禁 RAII；native 和宿主层允许 RAII，但只许持有“可残留”资源。

#### 1. GC 的精确定义

##### 1.1 非移动

- 全程 mark-sweep，没有整理，没有任何对象搬迁代码。`内存管理.md:68` 明文：“对象不移动。全程 mark-sweep，没有整理。存在栈槽里的 Value 永远有效，pin 机制依赖这一点。” `编码规范.md:8` 也写着“当前非移动 GC”。
- 对象本体只经 `sweep_release` 释放（`gc.cpp:825-895`）：末行 `vm.alloc_fn(vm.alloc_ud, o, o->size, 0)`。
- 释放后地址可被复用，所以“地址当身份”的缓存都要复验类型。例：CALL 点 IC 只存 `uintptr_t` 键并“命中校验 tt”（`vm.cpp:2364-2365`）。

裸指针真正怕的三样：

| 会失效的东西 | 触发条件 | 证据 |
|---|---|---|
| 对象被回收 | 指针只存在于 C++ 局部，其间撞上 GC 点 | `pyl.h:1050-1064` |
| `Value* base`、`&co->stack[i]`、`Upvalue* slot` | `stack_grow` 搬栈（`gc_pin` 容量不足时也会触发） | `vm.cpp:1013-1072`；`内存管理.md:326` “pin 可能搬栈” |
| `&l->items[i]`、`Entry*` | `list_push` / `dict_set` 扩容 realloc 载荷，与 GC 无关 | `object.cpp:106-113` |

`CallInfo` 节点由 `malloc` 单独分配，地址恒稳（`vm.cpp:1102-1113`）。

##### 1.2 分代模型

- 龄在对象头 `marked` 的 bit2-4（`pyl.h:380-386`）：`AGE_NEW → AGE_SURVIVAL → AGE_OLD`，另有 `AGE_TOUCHED`（持幼年引用的 OLD）。`gc_is_old` 把 OLD 和 TOUCHED 都算老年代。
- 实际两代、两轮晋升（Lua 5.4 同型），没有第三龄。
- minor 只扫幼年链头段。链表头插，幼年恒为链头前缀，边界是第一个 OLD（`gc.cpp:961-962`）。minor 标记时跳过老年代子图：

```cpp
// gc.cpp:137-141
if (vm.gc.in_minor && gc_is_old(o)) return;  // 分代 minor：OLD/TOUCHED 子图不追（记忆集另行）
uint16_t c = o->marked & 0x3;
if (c == GC_GRAY || c == GC_BLACK) return;
o->marked = (o->marked & ~(uint16_t)0x3u) | GC_GRAY;
gray_push(vm, o);
```

- 晋升在 `sweep_young`（`gc.cpp:974-994`）：NEW 幸存一轮变 SURVIVAL，第二轮变 OLD；带子引用的晋升者置 TOUCHED 并补登记进记忆集，然后分区重链。major 幸存者一律升 OLD（`gc.cpp:899-904`）。
- major 是“增量标记 + 原子清扫”。`g.phase` 只被赋过 `GCS_PAUSE` 和 `GCS_PROPAGATE`（`gc.cpp:1020,1036`）；`GCS_ATOMIC` / `GCS_SWEEP` 从未被赋值，`sweep_cur` / `sweep_link` 字段无人使用。周期内不嵌 minor。

##### 1.3 freeze 窗

现状分三层：

- **`gc_alloc` 无条件不回收**，与 freeze 无关（`gc.cpp:1417-1453`）：

```cpp
void* gc_alloc(VM& vm, TypeTag tt, size_t size) {
  gc_ensure_registry();
  GC& g = vm.gc;
  GCObject* o = (GCObject*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, size);
  if (!o) {
    g.oom_pending = 1;
    pyl_throw_oom(vm, size);
  }
  // …LA57 地址检查…
  o->next = g.objects;
  g.objects = o;
  o->size = (uint32_t)size;
  o->tt = (uint8_t)tt;
  o->marked = g.white(vm) | AGE_NEW;
  g.total_bytes += size;
  g.young_bytes += size;
  return o;
}
```

- **`gc.freeze > 0`**：`gc_check`、`gc_minor`、`gc_full` 全部立即返回，显式 `gc.collect()` 也被挡，终结回调 drain 也被挡。
- **`gc.user_pause > 0`**（`gc.disable()` / `Engine::gc_disable()`）：只挡 `gc_check` 和 `gc_minor`；`gc_full` 不看它，`gc.collect()` 仍执行。

```cpp
// gc.cpp:1062   gc_full
if (g.freeze) return;
// gc.cpp:1112   gc_minor
if (g.freeze || g.user_pause) return;
// gc.cpp:1173   gc_check
if (g.freeze || g.user_pause) return;
```

现存 freeze 窗（`vm.gc.freeze++/--`，直接改字段，无封装无 RAII）：

| 窗 | 位置 |
|---|---|
| `vm_create` 引导段 | `runtime.cpp:1987-2061` |
| `pyl_compile` / `pyl_check_syntax` / `pyl_repl_is_expr` | `codegen.cpp:2783-2906` |
| serialize dumps / loads | `serialize.cpp:481-502`、`552-567` |
| 反序列化 | `serial.cpp:500-511` |
| weakref 回调 drain、`__del__` drain | `gc.cpp:1725-1743`、`1776-1798` |

bigint 的 10 个 freeze 窗已删（`bigint.cpp:186,706`；`已知问题.md:54`）。

##### 1.4 写屏障与记忆集

```cpp
// gc.cpp:1210-1238（注释从简）
void gc_barrier(VM& vm, GCObject* holder, Value v) {
  if (!v_is_ptr(v)) return;
  GC& g = vm.gc;
  GCObject* child = v_ptr(v);
  // 三色不变式：仅 PROPAGATE 阶段，黑持任意白 → holder 重灰入栈
  if (g.phase == GCS_PROPAGATE && (holder->marked & 0x3) == GC_BLACK &&
      (child->marked & 0x3) <= GC_WHITE1) {
    holder->marked = (uint16_t)((holder->marked & ~(uint16_t)0x3u) | GC_GRAY);
    gray_push(vm, holder);
  }
  // 分代屏障：老持幼 → holder 置 TOUCHED 并追加进记忆集
  if (gc_is_old(holder) && !gc_is_old(child)) {
    holder->marked = (holder->marked & ~GC_AGE_MASK) | AGE_TOUCHED;
    if (g.rem_n == g.rem_cap && !rem_grow(vm, &g.remembered, &g.rem_cap)) return;
    g.remembered[g.rem_n++] = holder;
  }
}
```

- **登记的是持有者对象指针**，不是槽位地址。minor 时整个持有者被重新遍历。
- **登记条件**：持有者 OLD/TOUCHED 且子对象非 OLD，任何阶段都登记。2026-11-23 起不做去重（`gc.cpp:1229-1232`）。
- **双缓冲**：t1（`remembered`）本轮重扫后搬进 t2（`remembered2`），t2 下轮再扫一次后回归 OLD（`gc.cpp:1130-1144`）。原因是要覆盖到子对象晋升为止。
- **登记失败**：置 `GC_F_REM_OVERFLOW`，下次 minor 改做全量（`gc.cpp:1115-1118`）。
- **VM 栈写无屏障**。寄存器写入、`MOVE`、`GETUPVAL`、调用结果都不调屏障。补偿办法是每轮无条件重扫所有协程栈，major 的 atomic 阶段再重扫根一次（`gc.cpp:1025`）。
- 调用点约 45 处，覆盖 `list_push`、`dict_set`、setattr、`SETUPVAL`、`SETDEF`、`SETKWDEF`、IC 回填、upvalue 关闭、协程五个值字段、csv、decimal、weakref 回调等。

##### 1.5 安全点全集

`gc_check` 共 17 处，全在 `vm.cpp`：

| 位置 | 场景 |
|---|---|
| 1606、1650 | `precall` 的生成器创建分支、类实例化分支 |
| 2284 / 2295 / 2314 / 2320 / 2356 | `NEWLIST` / `NEWTUPLE` / `NEWDICT` / `NEWSET` / `CLOSURE` 指令尾 |
| 2376、2385、2401、2412、2452 | `CALL`（四条 IC 命中路径 + 慢路径） |
| 2481 | `CALL_LIST` |
| 2509、2540、2564 | `TAILCALL`（native / py 帧 / 其它） |
| 2683 | `CONCAT` |

native 内显式 `gc_full` 共 3 处：`gc.collect()`（`stdlib.cpp:1334`）、`os.remove`（`stdlib.cpp:883`）、`os.rename`（`stdlib.cpp:1569`）。

要点：

- **`FORITER` 回边不是 GC 安全点**，只做 cProfile 采样（`vm.cpp:2719-2722`）。不分配的热循环永不触发 GC。
- **`pyl_call` 调纯 native 不经安全点**。`pyl_call_kw` 走完 `precall` 的 native 路径后直接读结果返回，不调 `gc_check`（`vm.cpp:2814-2821`）。
- **安全点会跑用户代码**：`gc_check` 入口 drain weakref 回调和 `__del__`。`vm.cpp:2541` 因此写着“gc_check 可经 drain 回调/缩容搬迁栈——裸 continue 前重取”。
- **`os.remove` / `os.rename` 不受 `gc.disable()` 约束**，且同样会 drain 回调。

```cpp
// gc.cpp:1171-1208（注释从简）
void gc_check(VM& vm) {
  GC& g = vm.gc;
  if (g.freeze || g.user_pause) return;
  if (g.oom_pending) gc_oom_recover(vm);
  gc_ensure_del_str(vm);
  gc_drain_weak_callbacks(vm);
  gc_drain_finalizers(vm);
  prof_sample(vm);
  if (g.stress) {
    gc_full(vm);
    return;
  }
  if (g.phase != GCS_PAUSE) {
    g.step_debt += (g.young_bytes - g.young_seen) + 1024;
    g.young_seen = g.young_bytes;
    size_t budget = g.step_debt * g.stepmul_pct / 100 + 16;
    g.step_debt = 0;
    major_step(vm, budget);
    if (g.phase == GCS_PAUSE) {
      size_t th = g.total_bytes * g.minor_frac_pct / 100;
      if (th < 256 * 1024) th = 256 * 1024;
      if (g.young_bytes > th) gc_minor(vm);
    }
    return;
  }
  size_t young_threshold = g.total_bytes * g.minor_frac_pct / 100;
  if (young_threshold < 256 * 1024) young_threshold = 256 * 1024;
  if (g.young_bytes > young_threshold) {
    gc_minor(vm);
    if (g.total_bytes > g.live_bytes_last_major * 2 ||
        (g.minor_count >= 16 && g.total_bytes > 1024 * 1024)) {
      major_start(vm);
    }
  }
}
```

- 默认阈值：幼年字节超过 `max(total×25%, 256KB)` 才回收。
- 压测：`PYLUA_GC_STRESS=1` 或 `gc.stress_on()` 时每个 `gc_check` 做全量。

##### 1.6 emergency GC 现状

**已移除，用户记忆属实。**

- 现行机制：分配失败置 `g.oom_pending = 1`，零分配直抛预置 `vm.mem_err` 单例（`gc.cpp:1423-1431`、`1459-1466`、`1167-1169`；`vm.cpp:217-228`）。下一个 `gc_check` 补一次 `gc_full`，回收真正做成才清标志（`gc.cpp:1069`）。
- 文档佐证：`已知问题.md:53`、`技术方案.md:174`。
- “gc_alloc 不清零”属实，双重成立：`gc_alloc` 只写 16 字节头；`default_alloc` 用 `realloc`（`runtime.cpp:52-65`）。
- “gc_alloc 从不回收”现在无条件成立。2026-11-22 到 11-24 之间它曾不成立（`已知问题.md:274` 是历史条目）。

#### 2. 根的全部来源

```cpp
// gc.cpp:537-623，TRACE 块与长注释从简
static void gc_mark_roots(VM& vm, bool minor) {
  for (uint32_t i = 0; i < vm.main_co.stack_top && i < vm.main_co.stacksize; i++)
    gc_mark_value(vm, vm.main_co.stack[i]);
  for (uint32_t i = 0; i < vm.gc.co_roots_n; i++) {
    GCObject* co = vm.gc.co_roots[i];
    mark_obj_gray(vm, co);        // 对象本体存活（幂等早退=已安全）
    traverse_obj(vm, co, false);  // 栈内容：每轮直接重扫（龄/色无关）
  }
  if (vm.builtins) gc_mark_value(vm, v_ptrv(vm.builtins));
  for (uint32_t i = 0; i < vm.compile_roots_n; i++)  // 编译期常量挂根（NK_Bytes 窗口）
    gc_mark_value(vm, vm.compile_roots[i]);
  if (vm.modules) gc_mark_value(vm, v_ptrv(vm.modules));
  for (int i = 0; i < PK_MAX; i++) {
    if (vm.prim_types[i]) gc_mark_value(vm, v_ptrv(vm.prim_types[i]));
    if (vm.method_tables[i]) gc_mark_value(vm, v_ptrv(vm.method_tables[i]));
  }
  for (int i = 0; i < EXC_KIND_COUNT; i++)
    if (vm.exc_types[i]) gc_mark_value(vm, v_ptrv(vm.exc_types[i]));
  if (v_is_decctx(vm.dec_ctx)) gc_mark_value(vm, vm.dec_ctx);
  for (int i = 0; i < 9; i++)
    if (v_is_ptr(vm.dec_exc[i]) && v_ptr(vm.dec_exc[i])->tt == T_TYPE)
      gc_mark_value(vm, vm.dec_exc[i]);
  for (Upvalue* u = vm.open_upvals; u; u = u->next_open) mark_obj_gray(vm, (GCObject*)u);
  if (vm.gc.del_str)
    mark_obj_gray(vm, (GCObject*)vm.gc.del_str);
  if (vm.diag_cache_path)
    mark_obj_gray(vm, (GCObject*)vm.diag_cache_path);
  for (int i = 0; i < 8208; i++)
    if (vm.small_int_strs[i]) mark_obj_gray(vm, (GCObject*)vm.small_int_strs[i]);
  gc_mark_value(vm, vm.err);
  if (v_is_ptr(vm.mem_err)) gc_mark_value(vm, vm.mem_err);
  for (uint32_t i = 0; i < vm.weak_pending_n * 2; i++)
    gc_mark_value(vm, vm.weak_pending[i]);
  for (uint32_t i = 0; i < vm.gc.finals_n; i++)
    gc_mark_value(vm, vm.gc.finals[i]);
}
```

形参 `minor` 在函数体内未使用，minor 语义由 `g.in_minor` 全局位承载。

| 根 | 行 | 说明 |
|---|---|---|
| 主协程栈 | 550-551 | `main_co.stack[0..stack_top)`，无条件全扫 |
| 协程根链 | 566-570 | 每个 `T_COROUTINE` 标本体并直接遍历；覆盖栈 `[0..stack_top)` 和五个值字段 `gen_func` / `gen_args` / `resume_arg` / `yield_value` / `pending_exc`（`gc_trav_coroutine`，`gc.cpp:384-393`） |
| 内建表 | 571 | `vm.builtins` |
| 编译常量 | 572-573 | `compile_roots[256]`，仅 codegen 的 bytes 字面量填（`codegen.cpp:323`），每次编译复位 |
| 模块表 | 574 | `vm.modules` |
| 基础类型与方法表 | 575-578 | `prim_types[PK_MAX]`、`method_tables[PK_MAX]` |
| 异常类 | 579-580 | `exc_types[EXC_KIND_COUNT]` |
| decimal | 583-586 | 当前 Context 与 9 个信号类 |
| 开放 upvalue | 587 | `open_upvals` 链 |
| 缓存 | 596-601 | `gc.del_str`、`vm.diag_cache_path`、`small_int_strs[8208]` |
| 当前异常 | 602 | `vm.err` |
| MemoryError 单例 | 604 | `vm.mem_err` |
| 终结队列 | 609-612 | `weak_pending`（回调、referent 对）和 `gc.finals` |

**不是根的东西**：

- strtab 驻留串池（`gc.cpp:588-595`）。
- `vm.weak_head` 链。WeakRef 对象是普通 GC 对象，referent 弱语义不追。
- `CallInfo.proto`。经栈上的函数对象间接可达。
- `vm.ic_scratch`。
- `vm.frozenset_type` / `vm.object_type`。经 builtins 间接可达，未显式挂。
- `__main__` 全局表。见第 9 节推断 A。

三个容易忽略的隐式根：

- **`vm.err` 兼作“最近一次异常”的根**。`pyl_throw` 写 `vm.err`（`vm.cpp:189`）；`pcall_land` 只清 `err_pending` 不清 `vm.err`（`vm.cpp:2844-2845`）。pcall 返回的异常对象其实是靠它活到下一次抛错。
- **`gc_pin` 残留**。异常跳过 unpin 后槽位留值，多保活一阵。
- **帧内死寄存器**。在扫描窗内就会被救活，属浮动垃圾。

#### 3. VM 栈作为根的协议

##### 3.1 何时算根

`[0, stack_top)` 内全部槽无条件算根，包括帧内已死的寄存器，不需要逐值登记。往 top 以上写值不算根，必须抬 top。

##### 3.2 三个函数的定义与契约

**没有 `stack_check` 这个函数（未找到）。** 现存的是：

- `stack_grow`（static，`vm.cpp:1056-1072`）：容量不足时倍增并搬栈。上限 `PYL_MAX_STACK` = 1M 槽（`vm.cpp:1006`），超限抛递归错误。
- `stack_ensure`（`vm.cpp:1075`）：`stack_grow` 的对外薄封装，就是 `gc_pin` 的扩容后端。它只保证 `need`，没有 Lua 那种额外余量。
- `stack_translate`（`vm.cpp:1013-1047`）：整块复制，修正 `CallInfo.func/base` 和开放 upvalue 的 `slot` 指针。
- `stack_shrink_memory`（`vm.cpp:1082-1100`）：已实现但未启用，调用点被注释（`gc.cpp:470-479`）。所以 GC 期间栈只涨不缩。

```cpp
// pyl.h:1076-1110（APICHECK 块与长注释从简）
inline void stack_shrink_top(Coroutine* co, uint32_t new_top) {
  uint32_t old = co->stack_top;
  if (new_top < old) {
    co->stack_top = new_top;
    for (uint32_t i = new_top; i < old; i++) co->stack[i] = VAL_NONE;
  } else if (new_top > old) {
    co->stack_top = new_top;  // 语义完整性：入帧 bump 仍允许（不常用）
    co->dead_wm = new_top;    // 未清写抬升：触及区间转"可能脏"（清水位记账）
  }
}
inline void stack_raise_top(Coroutine* co, uint32_t new_top, uint32_t cleared_from) {
  if (new_top <= co->stack_top) return;
  uint32_t from = cleared_from > co->stack_top ? cleared_from : co->stack_top;
  for (uint32_t i = from; i < new_top; i++) co->stack[i] = VAL_NONE;
  co->stack_top = new_top;
  co->dead_wm = new_top;  // [old_top, cleared_from) 为调用方实参区（已写=可能脏）
}
```

- **栈收缩清槽是硬规定**（“槽死亡契约”）。来历见 `已知问题.md:511-521`：不清时死值日后被 top 圈回，导致标记已释放对象。
- **抬升只能走 `stack_raise_top`**，它把实参区以外的槽清成 NONE。`cleared_from` 之前是调用方“先写后抬”的实参区，不清。
- **每轮 GC 原子阶段清死区**：`gc_clear_dead_stack_slices` 清 `[stack_top, dead_wm)` 后把水位降到 `stack_top`（`gc.cpp:427-436`）。不变式是 `[dead_wm, stacksize)` 恒为 NONE。

##### 3.3 死区是否受保护

不受保护，top 以上一律视为可被清、可被覆盖。只有两个约定俗成的例外窗口，里面都没有安全点：

- “先写后抬”的实参暂存（`vm.cpp:1014-1016`）。
- RETURN 时返回值暂居 `*done->func`，消费者紧随读取（`vm.cpp:2576-2584`）。

##### 3.4 Lua 机制对照

| Lua | PyOnLua 现状 |
|---|---|
| `lua_checkstack` | `stack_ensure`（无额外余量） |
| `lua_pushvalue` | `gc_pin`：压一槽并抬 top，返回槽下标 |
| `savestack` / `restorestack` | B 轨 `dst` 尾参重载：结果经恒稳的 `ci->base[dst]` 写回（`pyl.h:829-831`、`pyl.h:821-831`）；普遍的“传下标不传指针”纪律 |
| 调用结果留在栈上 | **没有**。`pyl_call` 按值返回并弹栈 |

##### 3.5 现成的临时根槽

有，就是 pin 一族：

```cpp
// pyl.h:1111-1125
inline uint32_t gc_pin(VM& vm, Value v) {
  Coroutine* co = vm.co;
  if (co->stack_top >= co->stacksize) stack_ensure(vm, co, co->stack_top + 1);
  uint32_t slot = co->stack_top++;
  co->stack[slot] = v;
  co->dead_wm = co->stack_top;
  return slot;
}
inline void gc_unpin(VM& vm, uint32_t slot) {
  Coroutine* co = vm.co;
  co->stack[slot] = VAL_NONE;
  if (co->stack_top == slot + 1) co->stack_top = slot;
}
```

- `gc_unpin` 在发布构建下**没有边界检查**。
- 非 LIFO 摘除只留一个 NONE 洞，`stack_top` 不回落。
- `gc_pin_frame` / `gc_unpin_frame` 是水位式批量 pin（`pyl.h:1199-1200`）。
- native 实参区 `[args_base, args_base+nargs)` 在 `precall` 抬 top 后整个调用期都有根（`vm.cpp:1563-1568`）。这是 native ABI 自带的根。其上的“+2 暂存槽”没有任何 native 通过 `args_base + nargs` 使用（grep 零命中）。
- 宿主实参在 `pyl_call` / `pyl_pcall` 入口复制入栈之前没有 GC 点，所以传 C 局部数组是安全的（`loadlib.cpp:375-378`）。

##### 3.6 调用与异常落点

```cpp
// vm.cpp:2800-2824（注释从简）
Value pyl_call_kw(VM& vm, Value f, Value* args, uint32_t nargs, Dict* kw) {
  Coroutine* co = vm.co;
  uint32_t top = co->stack_top;
  Value* old_blk = (args && args >= co->stack && args + nargs <= co->stack + co->stacksize)
                       ? co->stack : nullptr;
  stack_grow(vm, co, top + nargs + 2 + 64);
  if (old_blk) args += (co->stack - old_blk);
  co->stack[top] = f;
  for (uint32_t i = 0; i < nargs; i++) co->stack[top + 1 + i] = args[i];
  stack_raise_top(co, top + 1 + nargs, top + 1 + nargs);
  CallInfo* entry = co->ci;
  Value r;
  if (precall(vm, top, nargs, kw) == PRE_PY_FRAME) {
    vm.native_depth++;
    r = pylV_execute(vm, co->ci->proto->code, entry);
    vm.native_depth--;
  } else {
    r = co->stack[top];
  }
  stack_shrink_top(co, top);
  if (vm.err_pending) pyl_throw(vm, vm.err);
  return r;
}
```

- 调用窗一结束，函数和实参全部弹掉，`r` 只在 C++ 局部。
- 异常走 `setjmp` / `longjmp`。落点有三处：
  - `pylV_execute` 入口（`vm.cpp:1953-1959`）。
  - `pyl_pcall` / `pyl_pcall_native` 共用的 `pcall_land`（`vm.cpp:2828-2847`）：先 `pyl_sb_cleanup`，弹半压帧，`stack_shrink_top(co, entry_top)` 清掉全部残留 pin。
  - 无 `vm.recover` 时 `throw_deliver` 落装载期致命锚，否则 abort（`vm.cpp:177-186`）。
- 跨协程 yield 禁止穿过 native 边界（`vm.cpp:2762-2763`），所以 native 的 pin 不会跨 yield 残留。

#### 4. 对象头布局

```cpp
// pyl.h:164
struct GCObject { GCObject* next; uint32_t size; uint8_t tt; uint16_t marked; };
```

`marked` 是 `uint16_t`，只用低 8 位（`pyl.h:375-385`）：

| 位 | 含义 |
|---|---|
| 0-1 | 颜色：WHITE0 / WHITE1 / GRAY / BLACK |
| 2-4 | 龄：NEW / SURVIVAL / OLD / TOUCHED |
| 5 | `GC_INTERNED` |
| 6 | `GC_SEEN`（声明了，全仓未使用） |
| 7 | `GC_FINALIZED` |
| 8-15 | 完全未用 |

- **pin 不占任何头位，也没有 pin 表。** `GC` 结构体（`pyl.h:393-457`）里没有 pin 相关字段，全仓 grep `pin table|pin 表|pinned|PINNED` 零命中。
- **被 pin 的对象在标记阶段没有任何特殊处理。** pin 槽就是 `vm.co->stack[slot]`，落在 `[0, stack_top)` 内，由普通的栈根扫描标到。
- pin 落在 pin 时的当前协程上。之后切到别的协程它仍是根，因为所有协程栈每轮都重扫（`内存管理.md:355`）。
- 没有“永生对象”标志。`loadlib.cpp:29` 的 “immortal” 指一个永不释放的 malloc 盒，不是 GC 概念。
- 新分配即“当前白 + NEW”（`gc.cpp:1449`）。

#### 5. 嵌入 API

**没有 pybind11 式的 handle / object 类型区分，也没有 `luaL_ref` 式自动根。** `Value` 是裸 `uint64_t`。`pylua_api.h:212-218` 明文：

```cpp
// 异形结构经 raw()+pyl.h 组装，或直接 call<Value>/def_fn 收发；返回的 Value
// 跨调用点须配 Engine::hold 持久保活
template <> struct Conv<Value> {
  static Value to(VM&, Value v) { return v; }
  static Value from(VM&, Value v) { return v; }
};
```

宿主可用的保护手段：

| 手段 | 性质 | 证据 |
|---|---|---|
| `Engine::hold(v) → int64_t`、`held(h)`、`release(h)` | 持久根。整数键存进隐藏模块 `__embed_roots__` 的 globals，该模块挂在 `vm.modules` 上 | `pylua_api.h:702-732` |
| `gc_pin` / `gc_unpin` 及守卫 | 临时根，回调内用 | `pyl.h:1111-1200` |
| `PinnedCallArgs` | RAII。`call*` / `try_call*` 的实参转一个钉一个，析构统一 unpin | `pylua_api.h:234-251` |
| `Conv` 容器转换 | `to` 方向填装期 pin 目标容器和 dict 键；`from` 方向零分配不 pin | `pylua_api.h:77-206` |
| `Engine::gc_disable()` / `gc_enable()` | 嵌套计数，只挡自动回收 | `pylua_api.h:438-440` |
| `def_class<T>` 的 `__ptr` | 把 C++ 对象裸地址存成 int48 属性；对象生存期归 `Engine::objects_` | `pylua_api.h:636-652`、`271-280`、`735-738` |
| `Engine::raw()` | 逃生舱，宿主自理 | `pylua_api.h:422` |

需要在设计时留意的几点：

- `Engine::global()`、`call<Value>()`、`try_call` 的返回值都是未挂根的裸 `Value`。`嵌入指南.md:97` 把 `hold` 称为“复合值持久保活（必读）”。
- `Conv<const char*>::from` 是出借指针，有效期到下一次可能分配或重入的调用为止（`pylua_api.h:70-73`）。
- `Engine::call` 走裸 `pyl_call`，出错直接 longjmp（`pylua_api.h:79`、`嵌入指南.md:124`）。宿主栈顶无 execute 帧保护，只能用 `try_call`。
- `gc_disable` / `gc_enable` 没有配套 RAII 守卫，头文件注释写“异常安全由宿主自己保证”（`pylua_api.h:435-437`）。全仓 `pyl_gc_disable` 的调用者只有脚本 native 和 `Engine`，内核自己不用。

**插件 C ABI**（`pylua_ext.h`）的契约更成文：

- 规则 (a)：会跑脚本的 api 在执行前把全部参数送进协程栈或显式 pin，由宿主承诺（`pylua_ext.h:24-26`）。
- 规则 (b)：插件 C 局部跨“会跑脚本的 api 调用”持值，必须 `api->pin` / `api->unpin`（`pylua_ext.h:27-32`）。
- `api->pin` 返回的 `int handle` 就是栈槽下标，没有代际或校验（`loadlib.cpp:396-402`）。
- `T_PLUGIN` 对象的 `self` 禁止持 `pyl_value`，因为 GC 看不见它（`pylua_ext.h:102-106`）。

#### 6. 智能句柄先例

除 `Rooted<T>` / `PinGuard` / `IterGuard` 外：

| 先例 | 机制 | 证据 |
|---|---|---|
| `SbGuard` | RAII，登记 StrBuf 到 `vm.active_sbs` 链，owner 记为登记时的 `vm.recover`；析构摘除 | `pyl.h:1189-1195` |
| StrBuf 登记链 | longjmp 落点 `pyl_sb_cleanup` 按 owner 定向释放半成品缓冲，不依赖析构 | `vm.cpp:89-113`、`2831`、`1954` |
| `gc_pin_frame` / `gc_unpin_frame` | 水位式批量回收 | `pyl.h:1199-1200` |
| `PinnedCallArgs` | 宿主层 RAII | `pylua_api.h:234-251` |
| `Engine::hold` | 整数句柄 → 挂根字典 | `pylua_api.h:721-732` |
| `T_CHANNEL{cid}` / `T_THREAD{tid}` | **句柄表式间接层**：进程级 `std::map<int, ChanImpl*>` 加引用计数，GC 对象只持 int id，free 钩子减引用 | `channel.cpp:33-97`、`pyl.h:257-261` |
| `T_PLUGIN{hooks, self}` | 裸 C 指针加静态钩子表 | `pyl.h:268-274` |
| `ExtFn` 盒 | 永不释放的 malloc 盒 | `loadlib.cpp:29-33` |
| `WeakRef` | 弱引用，挂 per-VM 链，清除时先入队再清 | `pyl.h:262-267`、`gc.cpp:1689-1715` |
| IC 侧表 | kind4 不持 GC 引用，只存地址键并复验（`vm.cpp:2200`） | `pyl.h:196-208` |
| `compile_roots[256]` | 固定数组显式根 | `pyl.h:509-514` |
| 本地 `setjmp` 落地清理 | 冻结计数、缓冲等不可残留资源的 longjmp 安全释放：本地 `jmp_buf`，落地后先善后再重抛 | `serialize.cpp:481-493`、`serial.cpp:500-507`、`stdlib.cpp:1314-1320` |
| B 轨 `dst` 重载 | 结果写回恒稳 `ci->base[dst]`，OP 体不持跨调用指针 | `pyl.h:821-839` |
| 咽喉点内置 pin | `pyl_hash` / `pyl_eq` / `pyl_cmp` / `pyl_iternext` 实例分支内部 pin 操作数，调用方零责任 | `object.cpp:673-687`、`2742-2755`、`1071-1072` |

**未找到**：针对 GC 对象的代际安全句柄表；带校验的 pin 句柄；自动 nursery；对象级“钉住”标志。

项目明确把“自动 nursery pin”列为非目标（`防再发机制实现计划.md:38`）：“多安全点构造环不收敛，Lua 亦靠 API 契约而非自动机制”。

规模（`内存管理.md:280`，2026-11-25 口径）：

- `gc_pin(` 211 行，`gc_unpin(` 230 行。
- `Rooted` 30 处，`PinGuard` 33 处，`IterGuard` 31 处，帧级水位 11 处。
- `IterGuard` 31 处全部是跨 `__next__` 的真重入。
- 我按文件数含 `gc_pin(` 的行，`vm.cpp` 最多（35 行），因为调度循环内只能手工配对。

#### 7. 构建约束

- **禁用 C++ 异常与 RTTI**：`build.sh:73`

  ```
  CXXFLAGS="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra ... $OPT $SAN"
  ```
  同一组 flags 也用于 CLI 和 `examples/*.cpp`（`build.sh:157-159`、`287`）。CMake 在非 MSVC 下同样（`CMakeLists.txt:64`、`85`）。

- **错误通道**：`pyl_throw` / `pyl_error` 加 setjmp / longjmp。`pyl_error` 可构造带消息的异常，需要分配；`pyl_throw_oom` 零分配（`vm.cpp:188-228`）。文档佐证 `编码规范.md:4`。

- **“longjmp × 析构 = 函数级 UB”的原文**（`防再发机制实现计划.md:126-130`）：

  > C++ 标准：longjmp 路径上存在本应析构的自动对象 = UB（函数级，非块级）
  > 调度循环的异常在同函数内捕获并继续执行……问题从泄漏升级为读脏
  > native 层可放宽因：被 longjmp 穿越 = 函数终结不续跑；两类残留（pin 槽/登记项）均有既有自愈/消费机制闭环

  同义表述见 `pyl.h:1133-1147` 和 `内存管理.md:349`。

- **RAII 析构在 longjmp 路径上是否安全**，项目口径分两层：

  | 层 | 是否可用 RAII | 原因 |
  |---|---|---|
  | 调度循环 `pylV_execute` 的 OP 体 | 禁止。只许手工配对加 `dst` 重载 | 同函数内捕获后继续执行，半状态会被继续用 |
  | native 与宿主 | 允许，但守卫只许持有“可残留资源”（pin 槽、登记项） | 帧被抛弃不再续跑；析构不跑等于漏 unpin，良性 |

  裸 malloc 数组不在可残留之列，要么手工配对，要么走 `SbGuard` 或本地 `setjmp` 落地（`内存管理.md:345`）。

- **文档与代码的一处出入**：`编码规范.md:6` 说 `std::vector` / `std::string` “只允许出现在编译器与 CLI”。实际 `src/core` 和 `src/runtime` 多数文件都包含并使用标准容器（`channel.cpp:14-23`、`stdlib.cpp:11-16`、`serialize.cpp:24-26` 等）。真正的无 `std::` 区是 `vm.cpp`、`object.cpp`、`gc.cpp`、`repr.cpp`、`string.cpp`、`strconv.cpp`、`u32str.cpp`，这七个文件 grep `std::` 零命中。宿主头 `pylua_api.h` 也用了 `std::function` / `shared_ptr` / `vector` / `string`（`pylua_api.h:19-27`）。

- 禁异常的连带约束有实例：`-fno-exceptions` 下 `std::string` 分配失败只会 `std::terminate`，所以 threads worker 的结果文本改成了 malloc 缓冲（`channel.cpp:53-58`、`已知问题.md:24-26`）。

#### 8. 文档规则条目

##### 8.1 `编码规范.md`

| 编号 | 一句话内容 |
|---|---|
| §1 | C++20；`src/` 禁异常与 RTTI，错误走 `pyl_throw` / `pyl_error` 加 setjmp / longjmp；调度循环内不建非平凡析构局部对象；标准容器只许出现在编译器与 CLI（与代码有出入，见第 7 节） |
| §3 | `Value` 一律按值传递；GC 对象指针禁止长期裸存于 C++ 栈上跨可分配点（当前非移动 GC，但保持习惯） |
| §6 | 每个里程碑新增 `.pyl` 用例；GC 相关行为必须在 stress 模式下复测 |
| §7 | B 轨：VM 指令调用点传 `dst`，结果经恒稳 ci 写回，OP 体不得持跨调用指针；禁 `R(a) = f(...)` 表达式形态 |
| §8 | 指针置空纪律：创建即 nullptr，释放后置空；结构体指针成员构造期必须显式初始化，因为 `gc_alloc` 不清零；GC 托管对象指针不适用 |
| §9 | 重入判定与 `// notneedpin` 标记：GC 只在安全点发生，分配点不是 GC 点，pin 只在跨“会跑用户代码的调用”时需要 |

§9 下的子条目：

- **标记**：不重入函数定义行尾带 `// notneedpin`，没带的就是可能重入。
- **重跑**：改函数后 `./build.sh check` 的 R13 会拦过期标记。
- **字符串键变体**：native 里键恒为字符串的字典操作一律用 `dict_*_str` / `set_*_str`，整函数不重入。
- **pin 只跨重入调用**：纯分配序列之间不设 pin，R14 把活窗内没有 GC 点的 pin 当错误拦。
- **GC 内部数组禁止 abort**：扩容失败按 `内存管理.md` §3.9 逐数组降级。
- **动态核验**：`tools/notneedpin_audit_run.sh`。
- **检测手段要么报出问题，要么报出自己没跑起来**：不许静默通过，必须带阳性对照和 fail-closed。
- **“pin 删多了”靠静态核对和动态核验拦**：stress 拦不住。
- **判 pin 活窗时直接递归和本地 lambda 也是重入点**。
- **pin 句柄可能不只用来 unpin**：不能按普通配对机械删除。
- 其余四条是工程教训：降级哑对象不得再按下标索引、热路径小函数保持可内联、热结构体内嵌结构体加字段要小心、A/B 判读的注意事项。

##### 8.2 `内存管理.md`

| 编号 | 一句话内容 |
|---|---|
| §0 | 三部分：可替换分配器、不移动对象的三色标记-清扫分代 GC、“栈即根”的根模型；pin 不引入新 GC 结构 |
| §1.4 | `gc_alloc` 四条不变量：不清零、不触发回收、对象不移动、分配失败不在现场回收 |
| §1.5 | 分配失败统一走 `pyl_throw_oom`：零分配直抛单例，`oom_pending` 留给下个安全点补回收 |
| §2.1 | `gc_check` 全仓 17 处，全在 `vm.cpp`；native 里没有直接的 `gc_check` |
| §2.2 | 对写 native 的人，GC 点只有一类：重入脚本 |
| §2.3 | `gc_check` 流程六步与阈值 |
| §3.1 | 根集表（主栈、协程、开放 upvalue、运行世界、`compile_roots`、缓存、终结队列）；strtab 不是根；协程栈无屏障，靠每轮重扫 |
| §3.3 / §3.4 | minor 与 major 的流程 |
| §3.5 | 判死谓词与清扫 |
| §3.6 | 写屏障做两件事（三色、分代）；记忆集双缓冲 |
| §3.7 | weakref 与 `__del__` 的终结时序；drain 期间 `gc.freeze++`，窗内不得有可抛点 |
| §3.9 | GC 内部数组扩容失败逐数组降级表 |
| §4 | 栈协议：`stack_top` 既是已用槽位也是根扫描边界；`dead_wm` 不变式；抬升与降低的清槽规则；搬迁；缩栈未启用 |
| §5.3 | 何时必须 pin：只剩“跨会跑用户代码的调用仍持有的值或子对象指针”一条；标量不需要；门控写法的句柄 0 要带 `if` |
| §5.4 | 六种使用形态表：手工配对、`PinGuard`、`Rooted<T>`、`IterGuard`、`gc_pin_frame`、`SbGuard` |
| §5.6 | 异常路径：longjmp 跳过析构，pin 槽残留由三处收缩点清掉，是刻意接受的语义 |
| §6 | 使用约束七条（见下） |
| §7 | 静态执法 R1–R15 与指针卫生 P1–P4；动态手段表；验证 pin 改动必须 stress 叠 POISON |
| §8 / §8.1 | `tools/reentry_map.py` 按调用图判定重入；字符串键专用变体与惰性哈希备注 |
| §9 | `gc.disable` / `enable` / `isenabled`：只拦自动回收，嵌套计数，恢复由调用方负责 |
| §10 | 与 Lua 对照：做法相同（值留在栈上保活、相对量恢复指针）；有意分歧是分配失败不再就地回收 |

§6 的七条约束：

1. 调度循环内禁用 RAII 守卫。
2. 守卫禁拷贝。
3. pin 之后不要再用缓存的裸栈指针。
4. unpin 之后不要再解引用该对象。
5. 漏 unpin 良性，错 unpin 致命。
6. 不要用“pin 后从槽读回再强转”的写法取指针。
7. pin 落在当前运行协程的栈上。

##### 8.3 `嵌入指南.md` §5（原文编号顺序就是 1,2,3,4,5,7,8,9,6）

| 编号 | 一句话内容 |
|---|---|
| 1 | 宿主 C++ 异常不得穿越任何 `pyl_*` / Engine 边界 |
| 2 | **GC 根**：跨 `pyl_call` 执行点持脚本值的唯一合法形态是 `hold` / `held` / `release`；回调内临时对象用 `gc_pin` / `gc_unpin`；pin 判据为“只有跨会跑用户代码的调用才需要 pin” |
| 3 | 不可控脚本错误一律 `try_call` / `try_call_async`；`call` 系列走 longjmp |
| 7 | **构造窗守卫**：`PinGuard` / `Rooted<T>` / `IterGuard` / `SbGuard` 与水位 API 仅 native 和宿主域可用，守卫禁拷贝 |
| 8 | 哪些调用需要 pin：看 `// notneedpin` 标记，没有标记的就是可能重入 |
| 9 | 关键区禁 GC：`eng.gc_disable()` / `gc_enable()`，异常安全由宿主自己保证 |
| 6 | dst 尾参重载是 VM 内部纪律接口，宿主和 native 一律用原签名 |

##### 8.4 `防再发机制实现计划.md`

- **§2 非目标**：不做调度循环守卫化、自动 nursery pin、codec.cpp 迁移、全量存量迁移。
- **§3**：调用方责任面缩到 fresh 容器、fresh 迭代器、单值临时根；元素操作数保护收口到咽喉点。
- **§5.1**：调度循环禁非平凡析构的四条理由。
- **§5.2**：重复 pin 安全（保守根而非所有权）。
- **§5.4**：错配三形态。多 unpin 在槽位被复用后是误清他人根；漏 unpin 良性；无 pin 凭空 unpin 最危险。

#### 9. 核实出的偏差与读码推断

**已核实的过时表述**（代码或文档仍按 emergency 时代在写）：

- `gc.cpp:1080-1087` 注释仍以 “gc_alloc 的 emergency 重试对象” 为由解释 `gc_full` 尾部的全堆 TOUCHED 补登记。该补登记块（`gc.cpp:1088-1096`）仍在。增量 major 路径 `major_atomic` 没有这一步。
- `serial.cpp:494-496` 注释仍写“任一分配失败触发的紧急 gc_full”。
- `内存管理.md:149` 仍写 `gc_full` 是 “stress、`gc.collect()`、emergency 共用”。
- `内存管理.md:87` “native 代码里没有直接的 `gc_check`” 属实，但 §2 全节没提 `os.remove` / `os.rename` / `gc.collect` 这三个 native 内的显式 `gc_full`。
- `内存管理.md` 里的行号普遍滞后。例如它写 `gc.cpp:518`（`gc_mark_roots`，实际 537）、`gc.cpp:1129`（`gc_barrier`，实际 1210）、`pyl.h:1057`（`gc_pin`，实际 1111）。文档自己声明“定位以函数名为准”。

**以下三条是读码推断，未实机复现**：

**推断 A：`__main__` 全局表不是根，`Engine::env_` 是跨调用缓存的裸 `Dict*`。**

- `Engine::env()` 用 `pyl_new_dict` 建 dict，只设 `__name__`，不注册进 `vm.modules`（`pylua_api.h:423-432`）。全仓没有把 `__main__` 登记进 `vm.modules` 的代码。
- `pyl_run_source_env` 只在本次运行期间 pin 它，返回即摘（`vm.cpp:3153-3165`）。
- 运行结束后，它只被 `__main__` 顶层定义的闭包引用，而这些闭包又存在它自己里面，是纯环。
- 它平时不死，靠两件事：宿主调用之间没有 GC 点；`eng.call` 期间被调闭包在栈上，顺带拉住它。
- 触发条件草图：`__main__` 里没有会闭包引用 env 的 `def` / `class`，宿主再经 `call_of("其它模块", fn)` 或调用一个非闭包的 `__main__` 全局走到安全点。此时 env 可被回收，`env_` 悬垂。下一次 `run_source` 会 `gc_pin` 一个悬垂指针。
- 旁证：单测自己注释“C 层直接调 gc_*：env 须自行挂根”（`test_all.cpp:849`）。
- CLI REPL 的局部 `env` 是同一形态（`pylua_main.cpp:126,160`），但所有 GC 点都在 `pyl_run_source_env` 的 pin 窗内，我没想到触发路径。
- 对替代方案的含义：不能把根放进 `__main__` globals。`Engine::hold` 用挂了根的隐藏模块正是绕开这一点。

**推断 B：`gc_unpin` 句柄是裸槽下标，无代际、无校验。**

- 陈旧句柄会静默清掉别人的根，极端情况下越界写（`pyl.h:1121-1125`；`防再发机制实现计划.md:146-148`）。
- 任何“少写 unpin”的替代设计都必须先解决句柄失效判定。

**推断 C：`user_pause` 和 `freeze` 都不是异常安全的计数器。**

- `pyl_gc_disable` 之后若被 longjmp 穿过宿主帧，`gc_enable` 不执行，GC 永久停用。
- freeze 窗的同类隐患已逐点用本地 `setjmp` 落地修掉（`codegen.cpp:2862-2871`、`serialize.cpp:482-493`）；`user_pause` 没有对应保护，且 `gc.collect()` / `os.remove` 不受它约束。

#### 10. 明确“未找到”的项

- 目录 `runtime/`、`include/`、`runtime/gc*.h`、`runtime/vm*.cpp`。
- 函数 `stack_check`、`savestack` / `restorestack`、`lua_checkstack` 的同名物（等价物见 3.2、3.4）。
- pin 表、对象头 pin 位、永生对象标志。
- GC 对象的句柄表式间接层（只有 `Channel` / `Thread` 的 native 实体注册表，以及 `Engine::hold` 的整数键挂根字典）。
- pybind11 式 handle / object 区分，或 `luaL_ref` 式自动根。
- 现存的 emergency GC 代码路径（已移除，仅余过时注释）。
- bigint freeze 窗（已删除）。
- 给 `gc_disable` / `gc_enable` 用的 RAII 守卫。
- `GCS_ATOMIC` / `GCS_SWEEP` 相位的实际使用，以及 `GC_SEEN` 位的任何读写。

## 6. 子智能体报告二：pin 使用场景勘察（全文）

### gc_pin / gc_unpin 使用场景勘察报告（只读）

未改任何文件。plan 模式拦了 `git log` 和 `python tools/reentry_map.py --pins`，所以提交历史没看，项目自带的 pin 活窗报告也没拿到。下面的数量是我用 grep 加逐站点人工归类得到的；“实际冗余”的判断是按仓内文档判据读码推出来的，没有构建或跑 stress/POISON 验证。

#### 0. 先看这几条

1. **`gc_pin` 本身就是压栈。** 它把值写进 `co->stack[stack_top++]`，没有独立的 pin 表；句柄就是栈下标。所以问题不是“pin 换成压栈”，而是“谁来记得出栈”。
2. **判据已经收敛过一次。** 2026-11-24 起“GC 只在安全点发生，分配点不是 GC 点”，只有跨“会跑用户代码的调用”才需要 pin。2026-11-25 清掉了 237 处只跨分配的 pin，并用 R14 拦新增。
3. **规模。** `src/` 内裸 `gc_pin` 调用站点 207 个，守卫 83 处（`Rooted` 30、`PinGuard` 28、`IterGuard` 25），帧级水位 10 处。`tests/test_all.cpp` 另有 22 个。
4. **“调度循环禁 RAII”这条铁律只解释 1 处裸 pin。** `pylV_execute`（vm.cpp:1942–2791）里唯一的裸 pin 是 NEWDICT（vm.cpp:2303）。vm.cpp 其余 34 处都在独立函数里，按头文件规定那里允许用守卫。
5. **E（跨线程/跨 VM）不存在；F（全局根）不用 pin；`cli/`、`src/compiler/`、codec/aio/zip/base64、ext/ctypes 都是 0 处。**
6. **suite 329/330 不是 pin 漏的案例。** 它们是 threads worker 的 OOM 路径回归（见 Q4 末尾）。
7. **R14 是窗口级判定，不是数据流判定。** pin 行到 unpin 行之间只要出现重入闭包里的任何调用就算“需保留”，不管被钉对象在那一刻是否已经有根。这是剩余 pin 里仍有大量“实际不保护任何东西”的原因（见 Q2）。

#### 1. 机制底座

`D:\RSocket\PyOnLua\src\pyl.h:1111-1125`：

```cpp
inline uint32_t gc_pin(VM& vm, Value v) {  // notneedpin
  Coroutine* co = vm.co;
  // 快路径：容量足时免跨 TU 调 stack_ensure——钩子咽喉点每调用双 pin，开销可测
  if (co->stack_top >= co->stacksize) stack_ensure(vm, co, co->stack_top + 1);
  uint32_t slot = co->stack_top++;
  co->stack[slot] = v;
  co->dead_wm = co->stack_top;  // pin 槽已写=可能脏（清水位记账）
  return slot;
}
inline void gc_unpin(VM& vm, uint32_t slot) {  // notneedpin
  Coroutine* co = vm.co;
  co->stack[slot] = VAL_NONE;
  if (co->stack_top == slot + 1) co->stack_top = slot;
}
```

- **安全点**：`gc_check` 只在 `src/vm/vm.cpp` 里调（文档称 17 处）。`gc_alloc` 不再就地回收（`D:\RSocket\PyOnLua\src\core\gc.cpp:1417-1431`）。native 里的 GC 点只有一类：重入脚本。
- **根集**（`gc.cpp:537-612`）：`main_co` 栈 `[0, stack_top)`、所有协程栈每轮重扫、`vm.builtins`、`vm.modules`、`compile_roots[256]`、`prim_types[]`、`method_tables[]`、`exc_types[]`、`dec_ctx`、`dec_exc[]`、open upvalues、`del_str`、`diag_cache_path`、`small_int_strs[8208]`、`vm.err`、`vm.mem_err`、weak/finals 队列。
- **自愈契约**（pyl.h:1054-1055、1139-1147）：longjmp 跳过 unpin 时槽里留着活对象，只是多保留一阵。三个收缩点：`pyl_call_kw` 返回处（vm.cpp:2821）、`pcall_land`（vm.cpp:2842）、unwind（vm.cpp:1692、1778）。
- **出错不对称**（`D:\RSocket\PyOnLua\docs\防再发机制实现计划.md:142-150`）：多 pin 无害，漏 unpin 自愈，错 unpin 或野句柄 unpin 致命。
- **判据原文**（pyl.h:1056-1064）：“跨‘会跑用户代码的调用’仍持有的 Value/子对象指针 → 一律 pin……纯分配序列之间不会有回收，仅为此设的 pin 是冗余的”。

#### 2. 规模总表

| 文件（`D:\RSocket\PyOnLua\src\` 下） | 裸 gc_pin 站点 | 其中不留句柄 | Rooted | PinGuard | IterGuard | pin_frame |
|---|---|---|---|---|---|---|
| vm\vm.cpp | 35 | 0 | 2 | 0 | 5 | 0 |
| core\object.cpp | 23 | 0 | 1 | 3 | 3 | 0 |
| runtime\runtime.cpp | 32 | 0 | 2 | 0 | 6 | 0 |
| runtime\methods.cpp | 19 | 9 | 7 | 0 | 6 | 6 |
| runtime\import.cpp | 13 | 7 | 0 | 1 | 0 | 1 |
| runtime\regex.cpp | 12 | 0 | 2 | 0 | 0 | 0 |
| core\decimal.cpp | 12 | 0 | 9 | 0 | 0 | 0 |
| runtime\decimal_mod.cpp | 10 | 0 | 0 | 0 | 0 | 0 |
| runtime\stdlib.cpp | 9 | 0 | 2 | 0 | 2 | 0 |
| host\pylua_api.h | 8 | 0 | 0 | 0 | 0 | 0 |
| runtime\csv_mod.cpp | 6 | 4 | 2 | 7 | 2 | 0 |
| runtime\prelude.cpp | 6 | 6 | 0 | 1 | 0 | 2 |
| core\strconv.cpp | 5 | 0 | 0 | 0 | 0 | 0 |
| runtime\loadlib.cpp | 5 | 0 | 0 | 0 | 0 | 0 |
| core\gc.cpp | 4 | 0 | 0 | 0 | 0 | 0 |
| core\channel.cpp | 3 | 0 | 0 | 2 | 0 | 0 |
| core\repr.cpp | 2 | 0 | 0 | 3 | 0 | 0 |
| runtime\zlib_mod.cpp | 2 | 1 | 0 | 0 | 0 | 1 |
| runtime\u32str_methods.cpp | 1 | 0 | 3 | 2 | 1 | 0 |
| core\serialize.cpp | 0 | 0 | 0 | 8 | 0 | 0 |
| core\u32str.cpp | 0 | 0 | 0 | 1 | 0 | 0 |
| **合计 src** | **207** | 27 | **30** | **28** | **25** | **10** |
| tests\test_all.cpp | 22 | 0 | 0 | 0 | 0 | 0 |

`D:\RSocket\PyOnLua\docs\内存管理.md:280` 自报的数字是 `gc_pin(` 211 行、Rooted 30、PinGuard 33、IterGuard 31、帧级 11，和我的 grep 略有出入。下文每个场景的站点数是人工归类，一个站点可以同时属于多类。

#### 3. 场景分类

##### A. 构造窗（成立，最大的一类）

**描述**：fresh 容器只存在于 C 局部，填充它的调用（`dict_set`/`dict_get`/`set_add` 遇到实例键，或 `pyl_iternext` 遇到用户 `__next__`）会跑用户代码。

**数量**：裸约 36，守卫约 28（多数 `Rooted<T>`）。与 B 重叠约 20 处。

**例 1** `D:\RSocket\PyOnLua\src\vm\vm.cpp:629-668`（`pyl_arith` 集合运算分支，最典型的形态）：

```cpp
    Set* x = (Set*)v_ptr(a), * y = (Set*)v_ptr(b);
    Set* out = pyl_new_set(vm, x->frozen != 0);
    uint32_t po = gc_pin(vm, v_ptrv(out));  // 构造窗挂根（2026-11-23）：dict_set 实例键
    Value vo;                                // __hash__/__eq__ 重入可触发 GC，out 仅存 C 局部即被收
    switch (op) {
      case OP_BOR:
        for (uint32_t i = 0; i < x->items->esize; i++)
          if (x->items->entries[i].k != VAL_UNDEF) dict_set(vm, out->items, x->items->entries[i].k, VAL_NONE);
        for (uint32_t i = 0; i < y->items->esize; i++)
          if (y->items->entries[i].k != VAL_UNDEF) dict_set(vm, out->items, y->items->entries[i].k, VAL_NONE);
        break;
      case OP_BAND:
        for (uint32_t i = 0; i < x->items->esize; i++) {
          Value k = x->items->entries[i].k;
          if (k != VAL_UNDEF && dict_get(vm, y->items, k, &vo)) dict_set(vm, out->items, k, VAL_NONE);
        }
        break;
      // OP_SUB / OP_BXOR 同型
    }
    gc_unpin(vm, po);
    return v_ptrv(out);
```

**例 2** `D:\RSocket\PyOnLua\src\runtime\methods.cpp:1195-1204`（同一场景的守卫形态）：

```cpp
static Value m_dict_copy(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Dict* d = as_dict(vm, MSELF, "copy");
  Rooted<Dict*> out(vm, pyl_new_dict(vm));  // L3：构造窗挂根（实例键 __hash__/__eq__ 重入）
  for (uint32_t i = 0; i < d->esize; i++) {
    if (d->entries[i].k == VAL_UNDEF) continue;
    dict_set(vm, out, d->entries[i].k, d->entries[i].v);
  }
  return v_ptrv(out);
}
```

**例 3** `D:\RSocket\PyOnLua\src\vm\vm.cpp:2298-2316`（调度循环里唯一的裸 pin）：

```cpp
    VM_CASE(NEWDICT) {
      Dict* d = pyl_new_dict(vm);
      uint32_t n = i_b(inst);
      if (n) {  // 源码恒产 n=0+DICT_INSERT 单发——本循环形态仅 crafted .plc 可达
        uint32_t pin = gc_pin(vm, v_ptrv(d));
        for (uint32_t i = 0; i < n; i++) {  // B 轨：操作数经恒稳 ci 重取（重入可搬栈）
          Value k = ci->base[i_a(inst) + 1 + i * 2];
          Value v = ci->base[i_a(inst) + 2 + i * 2];
          dict_set(vm, d, k, v);
        }
        gc_unpin(vm, pin);
        ci->base[i_a(inst)] = v_ptrv(d);
      } else {
        R(i_a(inst)) = v_ptrv(d);
      }
      gc_check(vm);
      VM_BREAK();
    }
```

**例 4** `D:\RSocket\PyOnLua\src\core\object.cpp:1996-2040`（裸 pin 与 `IterGuard` 混用，同一函数两种风格）：

```cpp
static void list_assign_slice(VM& vm, List* l, Slice* sl, Value val) {
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)l->size, sl, &lo, &hi, &st);
  List* vals = pyl_new_list(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(vals));
  {
    IterGuard ig(vm, val);
    Value out;
    while (ig.next(&out)) list_push(vm, vals, out);
  }
  uint32_t n = l->size;
  if (st == 1) {  // 连续区间替换：长度可变
    // 扩容 + 尾段平移 + 回拷 vals->items[i]，并逐项 gc_barrier
    l->size = need;
    gc_unpin(vm, pin);
    return;
  }
  // 步长切片：槽数必须与值数一致，否则 pyl_error
  for (uint64_t k = 0; k < slots; k++) {
    uint64_t idx = (uint64_t)(lo + (int64_t)k * st);
    l->items[idx] = vals->items[k];
    gc_barrier(vm, (GCObject*)l, vals->items[k]);
  }
  gc_unpin(vm, pin);
}
```

**对照（免 pin 的直线构造）** `vm.cpp:594-600`、`2278-2286`：`list + list` 和 NEWLIST 直接构造后写回，注释写明“构造到写回之间只有 push 扩容，不是 GC 点”。

##### B. 迭代中持引用（成立）

**描述**：迭代器是 `pyl_getiter` 现造的（T_ITER 或用户 `__iter__` 返回的生成器），只在 C 局部；每轮 `pyl_iternext` 可能跑用户 `__next__`，所以要保住迭代器和当前元素。

**数量**：裸迭代器 pin 约 15，裸元素/累加槽约 13，`IterGuard` 25（每处占两个槽）。

**例 1** `D:\RSocket\PyOnLua\src\vm\vm.cpp:328-339`：

```cpp
static void inplace_list_iadd(VM& vm, List* l, Value b) {
  // 物化吸收（防 l += l 自吸收）
  List* tmp = pyl_new_list(vm);
  uint32_t pt = gc_pin(vm, v_ptrv(tmp));
  Value it = pyl_getiter(vm, b);
  uint32_t pi = gc_pin(vm, it);
  Value v;
  while (pyl_iternext(vm, it, &v)) list_push(vm, tmp, v);
  gc_unpin(vm, pi);
  for (uint32_t i = 0; i < tmp->size; i++) list_push(vm, l, tmp->items[i]);
  gc_unpin(vm, pt);
}
```

同型的还有 `inplace_set_ior`（vm.cpp:364-370）和 `inplace_dict_ior`（vm.cpp:434-458），后者两个分支各 pin 一次迭代器。

**例 2** `D:\RSocket\PyOnLua\src\runtime\runtime.cpp:690-715`（一个函数四个 pin）：

```cpp
static Value n_filter(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NARGC(nargs, 2);
  Value pred = ARG(0);
  Value it = pyl_getiter(vm, ARG(1));
  uint32_t pi = gc_pin(vm, it);
  List* out = pyl_new_list(vm);
  uint32_t pl = gc_pin(vm, v_ptrv(out));
  Value v;
  while (pyl_iternext(vm, it, &v)) {
    uint32_t pv = gc_pin(vm, v);  // truthy 判定可重入 __bool__
    bool keep;
    if (pred == VAL_NONE) {
      keep = pyl_truthy(vm, v);
    } else {
      Value r = pyl_call(vm, pred, &v, 1);
      uint32_t pr = gc_pin(vm, r);
      keep = pyl_truthy(vm, r);
      gc_unpin(vm, pr);
    }
    if (keep) list_push(vm, out, v);
    gc_unpin(vm, pv);
  }
  gc_unpin(vm, pl);
  gc_unpin(vm, pi);
  return v_ptrv(out);
}
```

**例 3** `D:\RSocket\PyOnLua\src\runtime\methods.cpp:320-337`（守卫形态，`rebind` 让产物顶替元素槽）：

```cpp
static Value m_str_join(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  Str* s = as_str(vm, MSELF, "join");
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // 多路径出口自动摘登记
  IterGuard ig(vm, MARG(1));  // 迭代器+元素双根
  bool first = true;
  Value out;
  while (ig.next(&out)) {
    if (!first) sb.put(vm, s->data, s->len);
    first = false;
    Str* piece = pyl_strvalue(vm, out);
    ig.rebind(v_ptrv(piece));  // piece 顶替元素入根
    sb.put(vm, piece->data, piece->len);
  }
  return v_ptrv(sb.finish(vm, false));
}
```

**例 4** `D:\RSocket\PyOnLua\src\runtime\runtime.cpp:1343-1373`（变长：迭代器数组，见 H）：

```cpp
static Value n_zip(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs == 0) return v_ptrv(pyl_new_list(vm));
  Value* iters = (Value*)alloca(nargs * sizeof(Value));
  uint32_t* ip = (uint32_t*)alloca(nargs * sizeof(uint32_t));
  // 逐个即 pin：getiter 可跑用户 __iter__——后位迭代器创建窗会收走前位
  for (int i = 0; i < nargs; i++) {
    iters[i] = pyl_getiter(vm, ARG(i));
    ip[i] = gc_pin(vm, iters[i]);
  }
  List* out = pyl_new_list(vm);
  uint32_t pin_l = gc_pin(vm, v_ptrv(out));
  Value* vals = (Value*)alloca(nargs * sizeof(Value));
  uint32_t* vp = (uint32_t*)alloca(nargs * sizeof(uint32_t));
  while (true) {
    int got = 0;
    for (; got < nargs; got++) {
      if (!pyl_iternext(vm, iters[got], &vals[got])) break;
      vp[got] = gc_pin(vm, vals[got]);
    }
    if (got < nargs) {
      for (int k = 0; k < got; k++) gc_unpin(vm, vp[k]);
      break;
    }
    list_push(vm, out, v_ptrv(pyl_new_tuple(vm, vals, (uint32_t)nargs)));
    for (int k = 0; k < nargs; k++) gc_unpin(vm, vp[k]);
  }
  for (int i = 0; i < nargs; i++) gc_unpin(vm, ip[i]);
  gc_unpin(vm, pin_l);
  return v_ptrv(out);
}
```

##### C. 跨回调持引用（成立）

**描述**：对象指针跨一次用户代码回调，回调返回后还要用，而它只存在于 C 局部。

**数量**：咽喉点操作数 23 处裸 pin 加 2 处 `PinGuard`；其余裸约 50，`PinGuard` 约 17。合计约 90，是最大的一类。

**C1 咽喉点内置 pin（L2）**：内核在可能跑 dunder 的入口内部 pin 操作数，调用方不用再管元素。

`D:\RSocket\PyOnLua\src\core\object.cpp:673-687`：

```cpp
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__hash__"));
      if (v_is_ptr(f) && v_ptr(f)->tt != T_WRAPPER) {
        // 咽喉点内置 pin：__hash__ 重入可触发 GC，操作数仅存调用方 C 局部时无根即被扫
        uint32_t p = gc_pin(vm, v);
        Value r = pyl_call(vm, f, &v, 1);
        gc_unpin(vm, p);
        int64_t i;
        if (v_as_int64(vm, r, &i)) return mix64((uint64_t)i);
      }
      return mix64((uintptr_t)o);
    }
```

同型 17 处在 object.cpp：`pyl_hash`:680、`pyl_ne`:752-753、`pyl_eq` 三个 lambda:813-814/837-838/920-921、`pyl_truthy`:2379/2386、`pyl_len`:2417、`pyl_contains`:2546-2547、`pyl_getiter`:2608、`pyl_iternext`:2737/2748。repr.cpp:272/302 和 strconv.cpp:94-95/112-113 照抄了这个口径。

同一族里的 `pyl_cmp` 用的是守卫（`object.cpp:1067-1082`）：

```cpp
        // 分支级单次钉：双操作数跨下方全条 dunder 链（≤6 次钩子调用）挂根
        // 每钩子内钉曾在排序负载 +31%，分支级降为每比较一次。
        PinGuard cpa(vm, a);
        PinGuard cpb(vm, b);
        auto try_dunder = [&](Value self, Value other, const char* name, Value* rv) -> bool {
          Instance* i2 = (Instance*)v_ptr(self);
          Value f = type_find_attr(vm, i2->type, pyl_str_c(vm, name));
          if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
            Value args[2] = {self, other};
            *rv = pyl_call(vm, f, args, 2);
            return true;
          }
          return false;
        };
```

**C2 唯一栈根被覆盖** `D:\RSocket\PyOnLua\src\vm\vm.cpp:1619-1653`（precall 的 T_TYPE 分支）：

```cpp
    case T_TYPE: {
      Type* t = (Type*)o;
      if (t->prim_kind != 0xFF) {
        co->stack[func_idx] = prim_type_call(vm, t, func_idx + 1, (int)nargs, kw);
        return PRE_NATIVE_DONE;
      }
      // UAF 修复（2026-11-23）：下方 stack[func_idx]=instv 会摘除 Type 的唯一栈根
      //（type('X',(),{})() 直调时 callee 槽即全部引用），随后 __init__ 内用户代码回收 t
      uint32_t pt = gc_pin(vm, v_ptrv(t));
      Instance* in = (Instance*)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
      in->type = t;
      in->attrs_version = 0;
      in->attrs = nullptr;
      Value instv = v_ptrv(in);
      co->stack[func_idx] = instv;
      Value init = type_find_attr(vm, t, pyl_str_c(vm, "__init__"));
      if (init != VAL_UNDEF) {
        stack_grow(vm, co, func_idx + nargs + 3);
        for (uint32_t i = nargs; i >= 1; i--)
          co->stack[func_idx + 1 + i] = co->stack[func_idx + i];
        co->stack[func_idx + 1] = instv;
        if (kw) pyl_call_kw(vm, init, co->stack + func_idx + 1, nargs + 1, kw);
        else pyl_call(vm, init, co->stack + func_idx + 1, nargs + 1);
      } else if (nargs > 0) {
        pyl_error(vm, EXC_TYPE, "%s() takes no arguments", t->name ? t->name->data : "type");
      }
      gc_check(vm);
      gc_unpin(vm, pt);
      return PRE_NATIVE_DONE;
    }
```

**C3 回调产物跨递归** `D:\RSocket\PyOnLua\src\runtime\stdlib.cpp:1178-1211`（`json_to_yy` 的实例分支，pin 槽回写加产物 pin）：

```cpp
    default: {  // 实例/set/bytes 等
      if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Value hj = type_find_attr(vm, ((Instance*)v_ptr(v))->type, pyl_str_c(vm, "__json__"));
        if (hj != VAL_UNDEF) {
          Value r = pyl_call(vm, hj, &v, 1);
          vm.co->stack[pin] = v;  // 钩子可触发 GC——回写保活槽
          if (r == v) {
            gc_unpin(vm, pin);
            pyl_error(vm, EXC_VALUE, "__json__() returned self (infinite recursion)");
          }
          uint32_t pr = gc_pin(vm, r);  // r 跨递归 json_to_yy 保活
          out = json_to_yy(vm, doc, r, depth + 1, ctx);
          gc_unpin(vm, pr);
          break;
        }
      }
      if (ctx.has_default) {
        Value dv = pyl_call(vm, ctx.deflt, &v, 1);
        vm.co->stack[pin] = v;
        ctx.has_default = false;
        out = json_to_yy(vm, doc, dv, depth + 1, ctx);
        ctx.has_default = true;
        break;
      }
      gc_unpin(vm, pin);
      pyl_error(vm, EXC_TYPE, "Object of type %s is not JSON serializable", pyl_type_name(vm, v));
```

同函数里这条 `pr` 是 2026-11-25 清理时被误删又补回的 3 处之一（见 Q4）。

**C4 GC 自己的回调 drain** `D:\RSocket\PyOnLua\src\core\gc.cpp:1719-1744`：

```cpp
void gc_drain_weak_callbacks(VM& vm) {
  if (!vm.weak_pending_n || vm.gc.freeze) return;
  // 窗外先备好 pin 槽容量：freeze++ 内的 gc_pin 若触发 stack_ensure 扩容失败
  // 会 longjmp 跳过 freeze--（GC 永久冻结）
  stack_ensure(vm, vm.co, vm.co->stack_top + 2);
  vm.gc.freeze++;
  uint32_t n = vm.weak_pending_n;
  Value* q = vm.weak_pending;
  vm.weak_pending_n = 0;
  vm.weak_pending = nullptr;
  vm.weak_pending_cap = 0;
  for (uint32_t i = 0; i < n; i++) {
    Value cb = q[i * 2], ref = q[i * 2 + 1];
    if (!v_is_ptr(cb) || v_ptr(cb)->tt >= T_COUNT) continue;
    uint32_t p1 = gc_pin(vm, cb);
    uint32_t p2 = gc_pin(vm, ref);
    Value out;
    pyl_pcall(vm, cb, &ref, 1, &out);
    gc_unpin(vm, p2);
    gc_unpin(vm, p1);
  }
  vm.alloc_fn(vm.alloc_ud, q, 0, 0);
  q = nullptr;
  vm.gc.freeze--;
}
```

`gc_drain_finalizers`（gc.cpp:1772-1799）同型。

##### D. 异常路径（成立，心智负担最重的一类）

**描述**：错误走 setjmp/longjmp，每个早返回和 `pyl_error`（noreturn）之前都要记得手工摘根；还有“被调方 pin、调用方 unpin”的出参句柄。

**数量**：涉及多出口配对的站点约 77。帧级 10 处（含 23 个不留句柄 pin）、decimal 族 22、regex 12、`coerce_setarg` 调用方 10、`n_import_rel` 3、map/zip/filter 3、gc.cpp 4。

**例 1** `D:\RSocket\PyOnLua\src\core\decimal.cpp:246-260` 与 `523-556`（出参句柄加 7 次早退摘根）：

```cpp
// 非数值 → nullptr；Decimal/int 系/float → 精确 mpd
Value dec_operand_or_null(VM& vm, Value v, uint32_t* pin) {
  *pin = 0;
  if (v_is_decimal(v)) return v;
  if (v_is_int_kind(vm, v) || v_is_bigint(v)) {
    Value tv = dec_from_int_exact(vm, v);
    *pin = gc_pin(vm, tv);
    return tv;
  }
  if (v_is_double(v)) {
    Value tv = dec_from_double_exact(vm, v_dbl(v));
    *pin = gc_pin(vm, tv);
    return tv;
  }
  return VAL_UNDEF;
}

bool dec_eq_values(VM& vm, Value a, Value b) {
  uint32_t pa = 0, pb = 0;
  Value va = dec_operand_or_null(vm, a, &pa);
  Value vb = dec_operand_or_null(vm, b, &pb);
  if (va == VAL_UNDEF || vb == VAL_UNDEF) {
    if (pa) gc_unpin(vm, pa);
    if (pb) gc_unpin(vm, pb);
    return false;
  }
  const mpd_t* A = dec_ptr(va);
  const mpd_t* B = dec_ptr(vb);
  if (mpd_issnan(A) || mpd_issnan(B)) {
    uint32_t st = 0;
    // qcheck_nans
    if (pa) gc_unpin(vm, pa);
    if (pb) gc_unpin(vm, pb);
    dec_signal_check(vm, nullptr, st);
    return false;
  }
  if (mpd_isnan(A) || mpd_isnan(B)) {
    if (pa) gc_unpin(vm, pa);
    if (pb) gc_unpin(vm, pb);
    return false;
  }
  uint32_t status = 0;
  int cr = mpd_qcmp(A, B, &status);
  if (pa) gc_unpin(vm, pa);
  if (pb) gc_unpin(vm, pb);
  dec_signal_check(vm, nullptr, status);
  return cr == 0;
}
```

decimal.cpp 共 12 个 pin 对 32 行 unpin，不对称就是这样来的。

**例 2** `D:\RSocket\PyOnLua\src\runtime\decimal_mod.cpp:102-129`（句柄存在按值返回的结构体数组里，守卫用不上）：

```cpp
// x[, y[, z]] 操作数 → 精确 mpd（pin 记入局部 pin 数组；调用方统一 unpin）
struct OpSlots {
  Value v[3];
  uint32_t pin[3];
  mpd_t* m[3];
  int n = 0;
};
OpSlots dm_ops(VM& vm, uint32_t ab, int na, int count, bool allow_float) {
  OpSlots s{};
  for (int i = 0; i < count; i++) {
    if (na <= i + 1) break;
    Value ov = dm_operand(vm, ab, na, i + 1, allow_float);
    if (ov == VAL_UNDEF) break;
    s.v[i] = dec_operand_or_null(vm, ov, &s.pin[i]);
    if (s.v[i] == VAL_UNDEF) {
      for (int k = 0; k < i; k++)
        if (s.pin[k]) gc_unpin(vm, s.pin[k]);
      pyl_error(vm, EXC_TYPE, "cannot convert operand to decimal");
    }
    s.m[i] = dec_ptr(s.v[i]);
    s.n++;
  }
  return s;
}
void dm_ops_unpin(VM& vm, const OpSlots& s) {  // notneedpin
  for (int i = 0; i < s.n; i++)
    if (s.pin[i]) gc_unpin(vm, s.pin[i]);
}
```

**例 3** `D:\RSocket\PyOnLua\src\runtime\regex.cpp:1137-1198`（`rn_sub`：出参句柄加两个返回出口，StrBuf 登记对也是同样的坑）：

```cpp
static Value rn_sub(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), 0, &pin_re);
  Value repl = ARG(1);
  bool fn_repl = !((v_is_ptr(repl) && v_ptr(repl)->tt == T_STR) || v_is_byteslike(repl));
  // subj_check_mix / subj_view ...
  StrBuf sb;
  sb.init();
  pyl_sb_register(vm, &sb);  // put 的 OOM/用户异常窗——longjmp 出口兜底
  uint32_t last = 0, done = 0;
  uint32_t pin_s = gc_pin(vm, subj);
  uint32_t pin_m = gc_pin(vm, VAL_NONE);
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t ng) {
    sb.put(vm, sv.p + last, (uint32_t)caps[0] - last);
    Value m = make_match(vm, re, subj, caps);
    vm.co->stack[pin_m] = m;
    if (fn_repl) {
      Value r = pyl_call(vm, repl, &m, 1);
      SubjV rs = subj_view(vm, r, "repl callback result");
      sb.put(vm, rs.p, rs.n);
    } else {
      // 字面 repl 展开 \0..\9
    }
    done++;
    last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
  });
  if (sv.n > last) sb.put(vm, sv.p + last, sv.n - last);
  gc_unpin(vm, pin_m);
  gc_unpin(vm, pin_s);
  if (sv.is_b) {  // bytes 模式：缓冲直转 bytes
    Bytes* b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    pyl_sb_unregister(vm, &sb);  // bytes 分支提前 return——先摘登记防死栈帧滞留活动链
    if (pin_re) gc_unpin(vm, pin_re);
    return v_ptrv(b);
  }
  Value _sb_r = v_ptrv(sb.finish(vm, false));
  pyl_sb_unregister(vm, &sb);
  if (pin_re) gc_unpin(vm, pin_re);
  return _sb_r;
}
```

`re_arg_pattern`（regex.cpp:1034-1042）是句柄生产者，7 个调用方都要 `if (pin_re) gc_unpin`。

**例 4** `D:\RSocket\PyOnLua\src\runtime\import.cpp:583-631`（`n_import_rel`：三个句柄、两条出口）：

```cpp
static Value n_import_rel(VM& vm, uint32_t args_base, int nargs, Dict*) {
  // 类型检查
  Str* dots = (Str*)v_ptr(vm.co->stack[args_base]);
  Str* item = (Str*)v_ptr(vm.co->stack[args_base + 1]);
  uint32_t pin = gc_pin(vm, v_ptrv(item));
  std::string di(dots->data, dots->len);
  di.append(item->data, item->len);
  Str* rel = pyl_str_new(vm, di.data(), (uint32_t)di.size(), false);
  Str* full = pyl_resolve_import(vm, rel);
  uint32_t fpin = gc_pin(vm, v_ptrv(full));
  Value fnv;
  if (dict_get_str(vm, vm.builtins, pyl_str_c(vm, "__import__"), &fnv)) {
    Value args[1] = {v_ptrv(full)};
    Value out;
    if (pyl_pcall(vm, fnv, args, 1, &out) == 0 &&
        v_is_ptr(out) && v_ptr(out)->tt == T_MODULE) {
      gc_unpin(vm, fpin);
      gc_unpin(vm, pin);
      return out;
    }
  }
  gc_unpin(vm, fpin);
  Str* base = pyl_resolve_import(vm, pyl_str_new(vm, dots->data, dots->len, false));
  uint32_t bpin = gc_pin(vm, v_ptrv(base));
  Module* bm = nullptr;
  // 先查缓存 → __import__ → ensure_package
  gc_unpin(vm, bpin);
  Value attr = pyl_getattr(vm, v_ptrv(bm), item);
  gc_unpin(vm, pin);
  return attr;
}
```

**例 5** 这类问题的既有解法：帧级水位加本地 setjmp，`D:\RSocket\PyOnLua\src\runtime\methods.cpp:1011-1087`（`m_list_sort`）：

```cpp
  // 【审计 P0 2026-11-22】键缓存+归并缓冲全数改 pinned GC List：key 函数与比较器
  // __lt__ 在指令边界打 gc_check，裸 malloc 数组里的 Value 无根即被收（307
  // cmp_to_key 压测崩真因）
  // 【2026-11-23 水位化】四 pin 句柄收编为单水位：分配前取 frame、逐个 gc_pin 不留句柄，
  // unpin_frame 一次清 [pf, top)——setjmp 异常路径的手工摘除簿记整体退役
  uint32_t pf = gc_pin_frame(vm);
  List* snap = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(snap));
  List* keys_l = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(keys_l));
  List* ti = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(ti));
  List* tk = pyl_new_list(vm);
  gc_pin(vm, v_ptrv(tk));
  // 预填占位、快照
  jmp_buf sort_jb;
  jmp_buf* volatile saved_recover = vm.recover;
  Value pending_exc = VAL_NONE;
  if (setjmp(sort_jb)) {
    vm.recover = saved_recover;
    pending_exc = vm.err;
  } else {
    vm.recover = &sort_jb;
    for (uint32_t i = 0; i < sz; i++) {
      keys[i] = keyf == VAL_NONE ? items[i] : pyl_call(vm, keyf, &items[i], 1);
      if (l->size != sz) pyl_error(vm, EXC_VALUE, "list modified during sort");
    }
    // 归并：pyl_cmp(vm, src_k[i], src_k[j])
    memcpy(l->items, src_i, sz * sizeof(Value));
    vm.recover = saved_recover;
  }
  gc_unpin_frame(vm, pf);  // 正常/异常两路统一退水位
  if (pending_exc != VAL_NONE) pyl_throw(vm, pending_exc);
  return VAL_NONE;
```

**另一个坑**：`gc_pin` 自己会 longjmp（`stack_ensure` 扩容失败）。所以 gc.cpp:1724-1725 要在 `freeze++` 之前先把容量备好。

##### E. 跨线程/跨 VM（不存在）

- pin 落在 `vm.co`（当前运行协程）的栈上，句柄不能跨 VM。`D:\RSocket\PyOnLua\src\host\pylua_ext.h:47-48`：“跨 VM 传值走宿主 threads + serialize（pyl_value 不可跨 VM）”。
- `D:\RSocket\PyOnLua\src\core\channel.cpp` 的 3 处 pin 都在子 VM 内部，是普通的 C 类场景（139-153 的 `pin[4]`、559-570、581-590）。
- 跨线程传的是序列化字节（`channel.cpp:100-102`）。
- 相关的只有一点：协程切换后 pin 仍然是根，因为所有协程栈每轮重扫（`D:\RSocket\PyOnLua\docs\内存管理.md:355`）。

##### F. 全局/长寿命根（不用 pin，另有机制）

- **VM 字段**：`gc_mark_roots` 逐个标记（gc.cpp:571-612）。
- **编译期常量**：`compile_roots[256]` 固定数组（pyl.h:513-514，写入点 `D:\RSocket\PyOnLua\src\compiler\codegen.cpp:323`，标记点 gc.cpp:572-573）。
- **宿主持久根**：`Engine::hold/release/held`，把值登记进隐藏模块 `__embed_roots__` 的 globals（`D:\RSocket\PyOnLua\src\host\pylua_api.h:702-732`）。
- **脚本级注册表**：模块 globals 里的 dict（`_dialects`、`__ser_reg`）。

pin 只出现在“引导期、对象入根之前”的窗口。`D:\RSocket\PyOnLua\src\runtime\import.cpp:266-326`：

```cpp
static Module* exec_module_proto(VM& vm, Str* name, Proto* p,
                                 const char* file = nullptr, const char* pkgdir = nullptr) {
  // 装载器挂根（帧级水位统一回收）：name/p 为裸传参，m/fn 在入根之前仅存 C 局部
  uint32_t pf = gc_pin_frame(vm);
  gc_pin(vm, v_ptrv(name));
  gc_pin(vm, v_ptrv(p));
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  gc_pin(vm, v_ptrv(m));
  m->name = nullptr;  // 先清：gc_alloc 不清零
  m->globals = nullptr;
  auto setg = [&](const char* kn, Value vv) {  // 键钉槽（水位统一回收）
    Str* k = pyl_str_c(vm, kn);
    gc_pin(vm, v_ptrv(k));
    dict_set_str(vm, m->globals, k, vv);
  };
  m->name = name;
  m->globals = pyl_new_dict(vm);
  setg("__name__", v_ptrv(name));
  dict_set_str(vm, vm.modules, name, v_ptrv(m));  // 注册先于执行（循环导入）
  // __file__ / __path__ / 父包挂接（pyl_setattr）
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  gc_pin(vm, v_ptrv(fn));
  // 建字段、建 Upvalue(closed = m->globals)
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
  gc_unpin_frame(vm, pf);
  return m;
}
```

同型：`rt_run_prelude`（prelude.cpp:152-184）、`exec_std_module`（216-253）、`rt_register_zlib`（zlib_mod.cpp:301-336）。用守卫的：`rt_register_re`（regex.cpp:1433-1463）、`rt_register_csv`（csv_mod.cpp:868-922）。

数量：帧级 4 处函数（含 14 个不留句柄 pin），守卫约 8 处。

##### G. 临时暂存/可变槽（成立）

**描述**：函数内一个局部值要跨后面的重入点再用，或者每轮循环都变（累加器、当前最优）。裸写法是 pin 一个 `VAL_NONE` 再反复回写槽位；守卫写法是 `rebind`。

**数量**：裸约 30（累加器槽 4、中间产物约 12、入口函数 14），守卫加 `rebind` 约 6。pin 槽回写共 27 行（regex.cpp 8、runtime.cpp 7、object.cpp 5、vm.cpp 3、stdlib.cpp 2、methods.cpp 2）。

**例 1** `D:\RSocket\PyOnLua\src\runtime\runtime.cpp:1178-1197`：

```cpp
Value n_reduce(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NARGC(nargs, 2);
  Value f = ARG(0);
  Value acc = VAL_NONE;
  bool has_acc = false;
  if (nargs >= 3) { acc = ARG(2); has_acc = true; }
  Value it = pyl_getiter(vm, ARG(1)), v;
  uint32_t pin_it = gc_pin(vm, it);
  uint32_t pin_acc = gc_pin(vm, VAL_NONE);
  while (pyl_iternext(vm, it, &v)) {
    if (!has_acc) { acc = v; has_acc = true; vm.co->stack[pin_acc] = acc; continue; }
    Value args2[2] = {acc, v};
    acc = pyl_call(vm, f, args2, 2);
    vm.co->stack[pin_acc] = acc;
  }
  gc_unpin(vm, pin_acc);
  gc_unpin(vm, pin_it);
  if (!has_acc) pyl_error(vm, EXC_TYPE, "reduce() of empty iterable with no initial value");
  return acc;
}
```

`n_sum`（1311-1324）同型；`n_min`/`n_max`（1271-1310）是 `pin_best`。

**例 2** `D:\RSocket\PyOnLua\src\runtime\runtime.cpp:104-125`（守卫形态：`Rooted` 加 `rebind` 换持）：

```cpp
static Value n_print(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  // sep/end 在 C 层经 sb.put/codec_encode 消费之前可能仅存 C 局部，而下面的循环要跨
  // pyl_strvalue（用户 __str__ 重入——GC 点）；驻留表非根，建即钉。
  Str* sep = pyl_str_new(vm, " ", 1, true);
  Str* end = pyl_str_new(vm, "\n", 1, true);
  Rooted<Str*> rsep(vm, sep);
  Rooted<Str*> rend(vm, end);
  FILE* out = vm.out;
  File* outf = nullptr;
  bool flush = false;
  if (kw) {
    Value v;
    if (dict_get_str(vm, kw, pyl_str_c(vm, "sep"), &v) && v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
      sep = (Str*)v_ptr(v);
      rsep.rebind(sep);
    }
    if (dict_get_str(vm, kw, pyl_str_c(vm, "end"), &v) && v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
      end = (Str*)v_ptr(v);
      rend.rebind(end);
    }
```

**例 3** `D:\RSocket\PyOnLua\src\vm\vm.cpp:518-535`（转码中间产物）：

```cpp
Value pyl_arith(VM& vm, Op op, Value a, Value b) {
  chk_def(vm, a); chk_def(vm, b);
  if (op == OP_MOD && v_is_ptr(a) && v_ptr(a)->tt == T_STR)
    return v_ptrv(str_percent_format(vm, (Str*)v_ptr(a), b));
  // u32str % args：中间产物逐段挂根：fmt 跨格式化内部分配；格式化结果 fresh 无根
  if (op == OP_MOD && v_is_u32str(a)) {
    uint32_t pu = gc_pin(vm, a);
    Str* fmt = pyl_u32str_to_str(vm, (U32Str*)v_ptr(a));
    uint32_t pf = gc_pin(vm, v_ptrv(fmt));
    Str* r = str_percent_format(vm, fmt, b);
    U32Str* out = pyl_u32str_from_str(vm, r);
    gc_unpin(vm, pf);
    gc_unpin(vm, pu);
    return v_ptrv(out);
  }
```

**例 4** 入口函数，`D:\RSocket\PyOnLua\src\vm\vm.cpp:3124-3135`（四个同型函数共 8 处）：

```cpp
Value pyl_call_string(VM& vm, const char* src, uint32_t len, const char* chunkname) {
  Proto* p = pyl_compile(vm, src, len, chunkname, "__main__");
  if (!p) pyl_error(vm, EXC_VALUE, "compilation failed: %s", chunkname ? chunkname : "<string>");
  uint32_t pp = gc_pin(vm, v_ptrv(p));  // OOM 构造窗（2026-11-23）：compile_roots 已撤，
  Dict* env = pyl_new_dict(vm);          // env/闭包分配点之前 p 仅存 C 局部
  uint32_t pe = gc_pin(vm, v_ptrv(env));
  dict_set_str(vm, env, pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  Value r = pyl_call(vm, pyl_make_module_fn(vm, p, env), nullptr, 0);
  gc_unpin(vm, pe);
  gc_unpin(vm, pp);
  return r;
}
```

**例 5** 守卫写进结构体，`D:\RSocket\PyOnLua\src\runtime\u32str_methods.cpp:27-59`（`TArg`：超长 str 落临时 u32str，析构摘根）。这是裸 pin 加 RAII 混在一个类里的唯一例子。

##### H.【新增】变长数组根

**描述**：要钉的值数量运行期才知道，句柄放进 alloca 数组或结构体数组，循环里逐个 pin、逐个 unpin。守卫不可拷贝也不能放进数组，只能裸写或改水位式。

**数量**：8 个文本站点（循环里执行多次），加宿主的变参模板 1 处，加测试 1 处。

- `n_map`（runtime.cpp:654-688）：`ip[i]`、`vp[got]`。
- `n_zip`（runtime.cpp:1343-1373）：同上。
- `prot_call`（`D:\RSocket\PyOnLua\src\runtime\loadlib.cpp:106-120`）：

```cpp
// 顺序：先 pin 实参（规则 a），再建 thunk
static pyl_value prot_call(VM& vm, NativeFn thunk, const Value* a, int n, int* rc) {
  uint32_t pa[3];
  if (n < 0 || n > 3) {
    *rc = 1;
    return pyl_make_exc(vm, EXC_RUNTIME, "ext api: too many protected-call arguments");
  }
  for (int i = 0; i < n; i++) pa[i] = gc_pin(vm, a[i]);
  Native* t = make_thunk(vm, thunk);
  uint32_t pt = gc_pin(vm, v_ptrv(t));
  Value out;
  *rc = pyl_pcall(vm, v_ptrv(t), (Value*)a, (uint32_t)n, &out);
  gc_unpin(vm, pt);
  for (int i = n - 1; i >= 0; i--) gc_unpin(vm, pa[i]);
  return out;
}
```

- worker（channel.cpp:139-153）：`pin[4]`。
- `csv_make_dialect`（csv_mod.cpp:219-249）：`v[8]`、`vp[8]` 加 `keep` lambda。
- `OpSlots`（decimal_mod.cpp:103-108）。
- `PinnedCallArgs`（pylua_api.h:234-251，变参包展开）。
- `json_to_yy` 的 sort_keys 分支（stdlib.cpp:1150-1173，`std::vector<KV>` 存句柄）。

##### I.【新增】被调方 pin、调用方 unpin（出参句柄）

**描述**：函数可能返回 fresh 对象也可能返回已有对象，所以经出参交回“钉了没有、句柄是多少”。所有权跨函数，调用方每条出口都要 `if (pin) gc_unpin`。

**数量**：3 个生产者，约 24 个消费站点。

- `re_arg_pattern`（regex.cpp:1034-1042）：7 个调用方。
- `coerce_setarg`（`D:\RSocket\PyOnLua\src\runtime\methods.cpp:1390-1403`）：

```cpp
// 2026-11-23：返回值一律随附 pin（fresh 产物跨后续 dict_get/dict_set 实例键重入须有根；
// 参数本身为 set 时 pin 同样无害统一）——调用方用毕 gc_unpin
static Set* coerce_setarg(VM& vm, Value v, uint32_t* pin_out) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_SET) {
    *pin_out = gc_pin(vm, v);
    return (Set*)v_ptr(v);
  }
  Set* t = pyl_new_set(vm, false);
  *pin_out = gc_pin(vm, v_ptrv(t));  // 先 pin 再 absorb（absorb 分配点不悬窗）
  set_absorb(vm, t, v);
  return t;
}
```

9 个调用方：1534-1584 的 5 个用 `if (pin) gc_unpin`，1410-1525 的 4 个并入帧级水位后 `(void)po`。

- `dec_operand_or_null`（decimal.cpp:246-260）：`dec_arith`、`dec_divmod`、`dec_eq_values`、`dec_cmp_values`、`dm_ops`。

##### J.【新增】宿主层与插件 C ABI

**描述**：宿主模板和插件拿不到内核的 C++ 守卫，或者实参来自 C++ 局部。插件头是纯 C99，只能给句柄式的 `api->pin/unpin`。

**数量**：`pylua_api.h` 8 处，ABI 2 个函数，测试 22 处。

`D:\RSocket\PyOnLua\src\host\pylua_api.h:228-251`：

```cpp
// 宿主→脚本实参打包（即转即 pin）：逐个 Conv::to 的结果落 C++ 局部数组未挂根，
// 到 pyl_call 压参之间属"跨执行点持临时 GC 对象"——按嵌入指南 §5.2 纪律须 pin
//（当前引擎 pyl_call 先压参后安全点、纯转换无安全点，此窗当下不可达；pin 使其
// 不依赖内核实现细节并封死 Conv<Value> 组合实参的重入通道）。
template <typename... Args>
struct PinnedCallArgs {
  static constexpr size_t N = sizeof...(Args);
  VM& vm_;  // 析构自动 unpin（2026-11-23 L1：早退路径免手工配对）
  Value vals[N + 1];
  uint32_t pins[N ? N : 1];
  explicit PinnedCallArgs(VM& vm, Args... args)
      : vm_(vm), pins{gc_pin(vm, Conv<Args>::to(vm, args))...} {
    for (size_t i = 0; i < N; i++) vals[i] = vm.co->stack[pins[i]];
    vals[N] = VAL_NONE;
  }
  ~PinnedCallArgs() { unpin(vm_); }
  PinnedCallArgs(const PinnedCallArgs&) = delete;
  PinnedCallArgs& operator=(const PinnedCallArgs&) = delete;
  void unpin(VM& vm) {
    for (size_t i = 0; i < N; i++) gc_unpin(vm, pins[i]);
  }
};
```

- Conv 容器转换 5 处（pylua_api.h:85-93、106-118、158-168、180-188），`call_async` 的协程 2 处（540、576）。
- 插件 ABI：`pylua_ext.h:173-174` 的函数指针，实现在 `loadlib.cpp:396-402`（`x_pin`/`x_unpin`）。契约和反例在 `pylua_ext.h:20-36`、`D:\RSocket\PyOnLua\docs\插件开发.md:133-189`。
- `tests/test_all.cpp`：约 9 个单测里 22 处，形如“C 层直接调 gc_*：env 须自行挂根”（849 行注释）。
- `cli/`：0 处。REPL 的 `env` 是 C 局部（`D:\RSocket\PyOnLua\cli\pylua_main.cpp:126`），靠 `pyl_run_source_env` 内部自己 pin（vm.cpp:3157）。`pyl_repl_is_expr` 只编译不执行，到不了安全点。

##### K.【新增】实际不保护任何东西的防御性 pin

见 Q2。

#### 4. 专项问答

##### Q1. 多少 pin 可以被“压栈”替代？`stack_raise_top` 的契约

**先说结论**：全部 pin 已经是压栈，差别只在记账协议。按“能否免显式 unpin”重新数 207 个裸站点：

| 形态 | 数量 | 说明 |
|---|---|---|
| 可以直接改成守卫 | 约 165 | 都在不属于调度循环的独立函数里，值的个数在声明处固定 |
| 必须保持手工 | 1 | NEWDICT（vm.cpp:2303），铁律域 |
| 需要水位式或数组式 | 30 | 不留句柄 27（其中帧内 23）、变长数组循环 7（有重叠） |
| 需要改接口 | 5 | 出参句柄生产者（decimal.cpp:251/256、methods.cpp:1396/1400、regex.cpp:1038） |

**`stack_raise_top` 的定义**（pyl.h:1097-1110）：

```cpp
inline void stack_raise_top(Coroutine* co, uint32_t new_top, uint32_t cleared_from) {  // notneedpin
  if (new_top <= co->stack_top) return;
  // APICHECK：new_top > stacksize || cleared_from > new_top || dead_wm < stack_top → abort
  uint32_t from = cleared_from > co->stack_top ? cleared_from : co->stack_top;
  for (uint32_t i = from; i < new_top; i++) co->stack[i] = VAL_NONE;
  co->stack_top = new_top;
  co->dead_wm = new_top;  // [old_top, cleared_from) 为调用方实参区（已写=可能脏）
}
```

**契约**：

- **先写后抬**。调用方可以先把值写进 `[old_top, cleared_from)`，这段不清；`[max(old_top, cleared_from), new_top)` 清成 `VAL_NONE`。活窗 `[0, stack_top)` 必须恒为已初始化值。
- **只升不降**。`new_top <= stack_top` 时直接返回。
- **必须自己扩容**。调用前要保证 `stacksize` 够（所有调用点前都有 `stack_grow`）。
- **收尾必须配 `stack_shrink_top(co, new_top)`**（pyl.h:1076-1091）。它把 `[new_top, old_top)` 清成 NONE 再降 top，这是“槽死亡契约”：不清的话死值留在栈里，以后 top 涨回去会被当根标记已释放对象。`gc_unpin_frame` 就是它的一行封装。

**现有用法**（全在 vm.cpp）：

- 抬升：`push_pyframe`:1315、`precall`:1568、生成器 kw 槽：1603、CALL 内联缓存快路径：2382/2407、`CALL_LIST`:2507/2534/2557、`pyl_call_kw`:2811。
- 收缩：`gc_unpin_frame`（pyl.h:1200）、unwind:1692/1778、RETURN:2582、`pyl_call_kw`:2821、`pcall_land`:2842、`pyl_resume`:2969/2989。

**和 pin 的关系**：

- `gc_pin` 不走 `stack_raise_top`，自己做了等价的“写一个槽再抬一格”。
- “水位式”就是这套协议的封装：记下 `stack_top`，推若干个，最后 `gc_unpin_frame` 收回去。
- `pyl_call_kw` 也是同一套：记 `top`，写 func 和 args，`stack_raise_top(co, top+1+nargs, top+1+nargs)`，调完 `stack_shrink_top(co, top)`。

**一个现成但没人用的资源**：`precall` 把 top 抬到 `func_idx + nargs + 2`，实参占 `[args_base, args_base+nargs)`，所以每次 native 调用在实参区上方正好有 1 个 GC 可见的空闲槽（下标 `args_base + nargs`）。grep `args_base + nargs`、`ARG(nargs` 都是 0 命中。

**“压栈”路线要防的坑**（都来自代码和文档）：

- pin 触发 `stack_ensure` 会搬栈，缓存的 `Value*`（如调度循环的 `base`）失效，所以 NEWDICT 在 pin 之后改经 `ci->base` 取操作数。
- `gc_pin` 会 longjmp。
- 句柄 0 是合法槽位，门控写法 `v_is_ptr(x) ? gc_pin(...) : 0` 摘的时候必须 `if (p)`。
- 非 LIFO 摘除留洞无害，但 top 只在顶槽被摘时才降。
- 文档明令不要“pin 后从槽读回再强转指针”（`内存管理.md:354`，O2 下崩过）。
- unpin 后不要再解引用该对象（R10）。

##### Q2. 多少 pin 是多余的

**项目自己的清理**：2026-11-25 删了 237 处（`D:\RSocket\PyOnLua\docs\已知问题.md:9-14`）。之后 R14 对“文本上闭合的窗口”要求零冗余。

**R14 的盲区**（`D:\RSocket\PyOnLua\tools\reentry_map.py:517-523`、`596-626`、`650-675`）：帧级水位不判；窗口跨 `case` 边界不判；句柄另有用途不判；出参句柄不判；宿主模板不判。更根本的是它只问“窗口里有没有重入调用”，不问“那一刻被钉对象是否已经有根”。

**按现行判据逐条阅读，我认为约 84 处（占 207 的 40%）实际不保护任何东西**。这是推断，没有运行验证。

**K1 调用实参跨 `pyl_call`/`pyl_pcall`，39 处**。实参在入口就被压栈成根（vm.cpp:2807-2811），调用后也不再解引用操作数。仓内自己写过这个结论：

```cpp
// D:\RSocket\PyOnLua\src\runtime\loadlib.cpp:375-376（x_pcall）
  // fn 与全部 args 在 pyl_pcall 入口复制入协程栈（成根）之前没有 GC 点——分配点不是
  // GC 点，无需逐个 pin 预挂根（2026-11-25；原"规则 a"的 pin 数组随之退役）
```

分布：object.cpp 14 处咽喉点（680、752-753、813-814、837-838、920-921、2379、2386、2546-2547、2748）、repr.cpp 2、strconv.cpp 4、vm.cpp 3（502-504）、regex.cpp 3（1451-1455）、csv_mod.cpp 5（59、913-919）、zlib_mod.cpp 1、channel.cpp 1、loadlib.cpp 2（112、114）、pylua_api.h 3（241、540、576）、import.cpp 1（139）。`pyl_len`:2417 和 `pyl_getiter`:2608 不算，它们调用后还解引用操作数。

**K2 装载器帧级 pin，14 处**（import.cpp:271-308、prelude.cpp:166-235、zlib_mod.cpp:307）。对象在窗口内已经入根（`m` 进了 `vm.modules`，`p` 和 `env` 进了闭包，键串经 `dict_set_str` 入表），中间只有分配。

**K3 decimal 族，约 15 处**。窗口里唯一的“重入”是以 Type 为键的 `dict_set`（不跑用户代码）或 noreturn 的 `dec_raise`：

```cpp
// D:\RSocket\PyOnLua\src\core\decimal.cpp:102-106
    if (c->flags) {
      uint32_t p = gc_pin(vm, cls);  // dict_set 可重入 GC（构造窗纪律）
      dict_set(vm, c->flags, cls, VAL_TRUE);
      gc_unpin(vm, p);
    }
```

`cls` 本身是常驻根（`vm.dec_exc[]`）。涉及 decimal.cpp:103/135/146/282/318/477/511/513，decimal_mod.cpp:96/490/756/758/778/790/958。文档承认这一点（`内存管理.md:412`：“几个纯数值函数因此留在闭包内，它们调用方为操作数设的 pin 也就还在”）。

**K4 其它，约 16 处**：

- 入口函数 8 处（vm.cpp:3127-3173），注释里的理由是 emergency GC 时代的。
- `json_from_yy` 2 处（stdlib.cpp:1040/1046），JSON 解码全程不跑用户代码。
- `os_listdir` 1 处（1525），窗口内只有 vector 和分配。
- `n_import_star` 1 处（runtime.cpp:1167），`m` 已在 `vm.modules`。
- `n_eval`/`n_exec` 的 `pe` 2 处（1654/1670）。
- `m_ba_extend` 1 处（methods.cpp:1959），`MSELF` 本来就是活窗里的实参槽。
- `csv_register_dialect_fn` 1 处（704），键已校验为字符串。

**最直观的对照**，同样是注册异常类，一个清了一个没清：

```cpp
// D:\RSocket\PyOnLua\src\runtime\regex.cpp:1449-1460（未清）
      Value ename = v_ptrv(pyl_str_c(vm, "error"));
      uint32_t pn = gc_pin(vm, ename);
      Value bt = v_ptrv(pyl_new_tuple(vm, (Value[]){v_ptrv(vm.exc_types[EXC_EXCEPTION])}, 1));
      uint32_t pb = gc_pin(vm, bt);
      Value dv = v_ptrv(pyl_new_dict(vm));
      uint32_t pd = gc_pin(vm, dv);
      Value args[3] = {ename, bt, dv};
      Value cls = pyl_call(vm, cc, args, 3);
      gc_unpin(vm, pd);
      gc_unpin(vm, pb);
      gc_unpin(vm, pn);

// D:\RSocket\PyOnLua\src\runtime\zlib_mod.cpp:321-325（已清）
      Value args[3] = {v_ptrv(pyl_str_c(vm, "error")),
                       v_ptrv(pyl_new_tuple(vm, bases, 1)),
                       v_ptrv(pyl_new_dict(vm))};
      Value cls = pyl_call(vm, cc, args, 3);  // 实参在 pyl_call 入口复制入栈即成根
```

`csv_mod.cpp:913-919` 也没清。`prot_call` 的 pin 数组同理（loadlib.cpp:112-118）。

**提醒**：文档自己记了“pin 删多了 stress 拦不住”，上次清理误删了 3 处真需要的 pin。真要动这 84 处，得走它写的静态核对加动态核验流程。

##### Q3. 为什么还有大量裸 pin

按证据排序：

1. **迁移只做了试点，全量迁移被列为非目标**。`D:\RSocket\PyOnLua\docs\防再发机制实现计划.md:36-41`：“全量存量迁移（存量已对，边际收益低）”。L3 试点表（89-103）只点了 `methods.cpp` 的若干族、`PK_SET/PK_DICT`、`repr.cpp` 等。结果同一函数里两种风格并存：

```cpp
// D:\RSocket\PyOnLua\src\vm\vm.cpp:1498-1546（prim_type_call，同函数相邻分支）
    case PK_LIST: {
      if (nargs == 0) return v_ptrv(pyl_new_list(vm));
      List* l = pyl_new_list(vm);
      uint32_t pin = gc_pin(vm, v_ptrv(l));  // 迭代源可为生成器：跨 resume 必须挂根
      IterGuard ig(vm, a0);
      Value out;
      while (ig.next(&out)) list_push(vm, l, out);
      gc_unpin(vm, pin);
      return v_ptrv(l);
    }
    case PK_DICT: {
      // ...
        Rooted<Dict*> d(vm, pyl_new_dict(vm));  // L3：构造窗守卫化
        IterGuard ig(vm, a0);
        // ...
    }
    case PK_SET: {
      bool frozen = t == vm.frozenset_type;
      Rooted<Set*> s(vm, pyl_new_set(vm, frozen));  // L3：构造窗守卫化
```

   同类的还有 `n_sorted`/`n_reversed`/`n_enumerate`/`n_unpack`（裸）对 `rd_choice`/`rd_sample`（守卫）。

2. **“调度循环禁 RAII”被误当成全域规则，但它只覆盖 1 处**。规则原文（pyl.h:1133-1137）明确写了守卫可用于“native 层与宿主嵌入层（含 precall/prim_type_call 等被调度循环调用的独立函数）”。不守规则的真实理由（防再发计划 124-130）：longjmp 路径上有待析构的自动对象是标准级 UB，循环又在同函数内捕获异常继续跑，还有热路径寄存器化。

3. **咽喉点按计划原文落成了裸 pin**。L2 的设计（防再发计划 80-87）写的就是“前后 pin/unpin 操作数”，后来各处注释都是“咽喉点内置 pin（L2，2026-11-23 统一口径）”，照抄扩散到 repr.cpp、strconv.cpp、object.cpp 的 truthy/len/contains/getiter/iternext。没有技术上的必要：`pyl_cmp` 用 `PinGuard` 覆盖同一条 dunder 链，str/int 分支照样零开销。性能上两者调的是同一个内联 `gc_pin`。

4. **形态上确实用不了守卫的**：
   - 变长数组（H）。
   - 出参句柄（I）：守卫禁拷贝，句柄所有权跨函数。
   - 按值返回的结构体里的句柄数组（`OpSlots`）。
   - lambda 跨多次调用复用同一个槽（regex.cpp 的 `pin_m`/`pin_it`）：按调用建立守卫活不过下一次回调。累加器槽其实可以用 `PinGuard::rebind`，只是没人改。
   - 帧级水位（23 个不留句柄 pin）。
   - 插件 C ABI：`pylua_ext.h` 是纯 C99，只能给句柄。
   - 测试代码直接用内核 API。

5. **没找到的原因**：没有任何注释说“这里不能 RAII”，也没有 union 成员、“不能抛异常的函数”之类的线索。`-fno-exceptions` 不妨碍 RAII，守卫在 native 层本来就是“正常路径析构、longjmp 路径残留”。

##### Q4. 历史上的 pin 漏了导致 UAF 的案例

1. **构造窗 P1（2026-11-23 悬垂审计，stress+poison 实证 6 例）**。出处：`D:\RSocket\PyOnLua\docs\防再发机制实现计划.md:15-23`。
   - 涉及 `set()`/`dict()` 构造器、`d.copy()`、`set_copy_of`、`set_absorb`、`sep.join()`。
   - 形态：fresh 容器、T_ITER、元素仅存 C++ 局部，跨 `pyl_hash`/`pyl_eq`/`pyl_strvalue` 的实例键重入，重入里的 `gc_check` 把它扫走。
   - 顺带修了一个潜伏窗（object.cpp:719-721）：`pyl_dictview_as_set` 原实现把唯一的 pin 槽换成元素后，容器本体在重入期间无根，“GC 即收，返回悬垂”。

2. **`pyl_make_exc`（2026-11-24 GC 中止定谳轮）**。出处：`D:\RSocket\PyOnLua\docs\已知问题.md:120`。
   - 形态：消息串仅存 C 局部，args 元组自己 `gc_alloc` 失败，当时的 emergency GC 把消息串扫掉并 free，重试成功后 `memcpy` 死指针进 `args[0]`。异常被 `except` 捕获后长期存活，尸体内存被复用后遍历中止。
   - 取证：apicheck 的 `gc_debug_validate` 加硬件观察点抓到 `0xFEEEFEEEFEEEFEEE`（CRT free 填充图案）。
   - 后续：emergency 回收移除后这个 pin 也删了，现在是纯分配直线（vm.cpp:237-248）。
   - 同轮补了 `zip`/`map` 的“逐个即 pin”（runtime.cpp:659-664、1347-1352），注释写着 `n_map` 注释说“n_zip 同型”而 `n_zip` 本尊没抄到。

3. **precall 的 T_TYPE 分支（2026-11-23）**。出处：vm.cpp:1625-1631。
   - 形态：`type('X',(),{})()` 直调时 callee 槽是 Type 的唯一栈根，被 `stack[func_idx]=instv` 覆盖；`__init__` 里的用户代码在指令尾回收了 Type，`in->type` 永久悬挂。
   - 同型的 CALL 内联缓存（vm.cpp:2419-2424）：precall 覆盖 callee 唯一根后，返回再解引用局部 `callee`，垃圾指针进了内联缓存。那次没用 pin，改成跨窗口只存 `uintptr_t` 键。

4. **“pin 删多了”3 处（2026-11-25 清理轮）**。出处：`D:\RSocket\PyOnLua\docs\已知问题.md:12`。
   - 涉及 `repr_impl` 键的 repr 结果、`pyl_strvalue` 的 `__str__` 返回值、`json_to_yy` 的 `__json__` 返回值。
   - 原因：工具不把“直接递归”和“调用本函数内定义的 lambda”算作重入点。
   - 形态：守卫被当冗余删掉，但 stress + POISON 三档照样 130/130 全绿，因为尸体内存没被复用，读出来还是对的。靠修正后的工具重扫清理前快照才抓回来。现在的位置：repr.cpp:141、repr.cpp:305、stdlib.cpp:1189。

5. **`list.sort` 的裸数组（307 cmp_to_key 压测崩）**。出处：methods.cpp:1011-1015。键缓存和归并缓冲原是裸 malloc 数组里的 Value，无根被收。改成 pinned GC List 加水位。

其它痕迹：

- NTH 轮 `dict_set` 首插的 d/k/v（N=1050 崩点，object.cpp:478-479 的注释，pin 已于 2026-11-25 删除）。
- csv 轮 stress 首跑扫穿 `r->dialect`（`已知问题.md:114`）。
- `str.rsplit` 提前 unpin，元素静默变成 `<object>`（`内存管理.md:352`）。
- v0.9 的 stress 偶发悬挂（`已知问题.md:511-525`）不是 pin 漏，是栈收缩不清槽导致根扫描窗错位。

**关于 suite 329/330**：`D:\RSocket\PyOnLua\tests\suite\329_thoom_mod.pyl` 和 `330_threads_oom.pyl` 测的是 threads worker 的 OOM 路径（`已知问题.md:24-27`）。原实现里 `pyl_pcall` 之前的分配和错误转文本没有落点，硬 OOM 下直接崩；现在整段跑在 `pyl_pcall_native` 的落点下。和 pin 无关，不过注释里点到了 `gc_pin` 是“没有落点的可抛分配”之一（channel.cpp:104-109）。

#### 5. 相关文件

- 定义与契约：`D:\RSocket\PyOnLua\src\pyl.h`（1050-1200）
- pin 实现、根集、安全点：`D:\RSocket\PyOnLua\src\core\gc.cpp`（537-612、1171-1208、1417-1431、1719-1799）
- 调用协议、收缩点：`D:\RSocket\PyOnLua\src\vm\vm.cpp`（1056-1075、1561-1669、1942、2796-2884）
- 文档：`D:\RSocket\PyOnLua\docs\内存管理.md`（第 2、4、5、6、7、8 节）、`编码规范.md`（第 9 条）、`防再发机制实现计划.md`、`已知问题.md`（5-130、177-205）、`嵌入指南.md`（120-149）、`插件开发.md`（133-189）
- 工具：`D:\RSocket\PyOnLua\tools\reentry_map.py`（`analyze_pins`，540-710）、`trav_check.py`（R5-R15）、`notneedpin_audit.py`、`notneedpin_audit_run.sh`、`nth_sweep.py`

## 7. 子智能体报告三：pin 使用现状普查（全文）

### PyOnLua pin 使用现状普查（只读勘察）

**结论先行**：pin 没有独立的数据结构，就是把一个 `Value` 压到当前协程栈顶、返回栈下标 `uint32_t`；全仓共 232 行 `gc_pin(` 调用、242 行 `gc_unpin(` 调用、83 处 RAII 守卫构造。唯一需要 pin 的场合是“跨会跑用户代码的调用仍持有值”，分配本身不是 GC 点。

勘察说明：
- 没有运行任何程序（plan mode 拦截了 `python tools/*.py` 和 `git`），全部结论来自 grep 与读码；`tools/reentry_map.py` 的函数计数只能引用文档数字。
- 本机 `grep` 实为 ugrep，模式以 `//` 开头时必须用 `-e`。
- 路径均为绝对路径，前缀 `D:\RSocket\PyOnLua\`。

---

#### 1. 基础 API 与封装形态

全部定义在 `D:\RSocket\PyOnLua\src\pyl.h:1111-1200`。

| 形态 | 位置 | 模板 | 构造 | 析构 | 拷贝/移动 | 默认构造/空槽 | 判空 |
|---|---|---|---|---|---|---|---|
| `inline uint32_t gc_pin(VM& vm, Value v)` | pyl.h:1111-1120 | 否 | 值写入 `co->stack[stack_top++]` | — | 返回下标 | 无 | 无 |
| `inline void gc_unpin(VM& vm, uint32_t slot)` | pyl.h:1121-1125 | 否 | — | 槽清 NONE，顶槽则退 top | — | — | 无任何校验 |
| `struct PinGuard` | pyl.h:1148-1156 | 否 | `slot(gc_pin(vm_, v))` | `gc_unpin` | 拷贝 `= delete`，无移动 | 不允许 | 无 |
| `template<typename T> struct Rooted` | pyl.h:1157-1169 | 是（T 为对象指针） | 持 `obj` 并 `gc_pin(v_ptrv(o))` | `gc_unpin` | 拷贝 `= delete`，无移动 | 不允许 | 无 |
| `struct IterGuard` | pyl.h:1170-1186 | 否 | `pyl_getiter` 后钉迭代器，再 `gc_pin(vm_, VAL_NONE)` 占元素槽 | 先摘元素槽再摘迭代器槽 | 拷贝 `= delete`，无移动 | 不允许 | 无 |
| `gc_pin_frame` / `gc_unpin_frame` | pyl.h:1199-1200 | 否 | 只读 `stack_top` 水位 | `stack_shrink_top(co, frame)` 清 `[frame, top)` | — | — | — |
| `struct SbGuard` | pyl.h:1187-1195 | 否 | StrBuf 登记链（不是 pin） | 摘登记 | 拷贝 `= delete` | 不允许 | — |
| `template<typename... Args> struct PinnedCallArgs` | `D:\RSocket\PyOnLua\src\host\pylua_api.h:234-251` | 是 | 实参转一个钉一个 | 循环 unpin | 拷贝 `= delete`，explicit | 不允许 | 无 |
| `struct TArg`（局部类） | `D:\RSocket\PyOnLua\src\runtime\u32str_methods.cpp:27-59` | 否 | 长串转 u32str 后钉住 | `if (tmp) gc_unpin` | 拷贝 `= delete` | 无默认构造 | 靠 `tmp` 标志，不靠句柄 |
| `api->pin` / `api->unpin`（插件 C ABI） | `D:\RSocket\PyOnLua\src\host\pylua_ext.h:173-174`，实现 `D:\RSocket\PyOnLua\src\runtime\loadlib.cpp:396-402` | 否 | `(int)gc_pin` | `handle < 0` 则忽略 | — | — | 以负数为“无” |

补充要点：

- **PinGuard / Rooted 各提供 `rebind()`**（pyl.h:1155、1168），换值不换槽；IterGuard 的 `next()` 每次刷新元素槽（pyl.h:1180-1184）。
- **“空槽”惯用法**是先 `gc_pin(vm, VAL_NONE)` 占位、之后往槽里回写。共 8 处：runtime.cpp:1186、1277、1297，regex.cpp:1088、1124、1154、1209，以及 IterGuard 构造内 pyl.h:1176；另有 `PinGuard eg(vm, VAL_NONE)` 1 处（object.cpp:724）。
- **未找到**名字带 protect 的类。名字带 guard 的其它类只有 `SbGuard`、`ReVmGuard`（regex.cpp:744，线程槽 VM 指针，与 GC 无关）、`NestGuard`（parser.h:17，递归深度计数）。
- **`OpSlots`**（`D:\RSocket\PyOnLua\src\runtime\decimal_mod.cpp:103-129`）不是 RAII：结构体带 `uint32_t pin[3]`，由 `dm_ops_unpin` 手工摘。
- **API 级陷阱（读码推断，未执行验证）**：`gc_pin`、`PinGuard`、`Rooted` 的构造都不判空指针。`v_ptrv(nullptr)` 的 tag 仍是 `0x7FFC`，`v_is_ptr` 为真，下次 GC 走到 `mark_obj_gray` 读 `o->marked`（gc.cpp:137-140）即空指针解引用。grep 未发现现有调用点传 nullptr。
- **使用域限定**（pyl.h:1133-1137）：守卫只许用于 native 与宿主层，调度循环 `pylV_execute` 的指令体内禁用（longjmp 路径上存在待析构自动对象是 UB）。实测守卫构造点全部在 vm.cpp:1942 之前，循环内只有手工配对。

#### 2. 计数普查

##### 2.1 使用的命令

```
# 代码部分出现的行（排除 // 注释内提及与注释行）
grep -rcP --include=*.cpp --include=*.h --include=*.hpp --include=*.c '^(?:(?!//).)*\bgc_pin\s*\(' src tests cli examples
grep -rcP ... '^(?:(?!//).)*\bgc_unpin\s*\(' src tests cli examples
# 守卫构造点
grep -rcP ... '^(?:(?!//).)*\bRooted\s*<' src tests cli examples
grep -rcP ... '^(?:(?!//).)*\bPinGuard\b'      src tests cli examples
grep -rcP ... '^(?:(?!//).)*\bIterGuard\b'     src tests cli examples
```

注释过滤前后总数一致，说明代码文件里没有只在注释中出现 `gc_pin(` 的行。cli、examples、benchmarks 下零命中。

##### 2.2 `gc_pin(` 与 `gc_unpin(` 按文件

| 文件（`src\` 下） | `gc_pin(` 行 | `gc_unpin(` 行 |
|---|---|---|
| vm\vm.cpp | 35 | 36 |
| runtime\runtime.cpp | 32 | 36 |
| core\object.cpp | 23 | 25 |
| runtime\methods.cpp | 19 | 12 |
| runtime\import.cpp | 13 | 10 |
| core\decimal.cpp | 12 | 32 |
| runtime\regex.cpp | 12 | 19 |
| runtime\decimal_mod.cpp | 9 | 11 |
| runtime\stdlib.cpp | 9 | 13 |
| host\pylua_api.h | 8 | 8 |
| runtime\csv_mod.cpp | 6 | 2 |
| runtime\loadlib.cpp | 6 | 6 |
| runtime\prelude.cpp | 6 | 0 |
| core\strconv.cpp | 5 | 5 |
| core\gc.cpp | 4 | 4 |
| core\channel.cpp | 3 | 3 |
| core\repr.cpp | 2 | 2 |
| runtime\zlib_mod.cpp | 2 | 1 |
| runtime\u32str_methods.cpp | 1 | 1 |
| **src 合计（调用行）** | **210** | **229** |
| tests\test_all.cpp | 22 | 13 |
| **全仓调用行合计** | **232** | **242** |

- pyl.h 另有定义行各 1（1111、1121），以及守卫构造内 3 行、析构内 3 行的内部调用，未计入上表。pyl.h:1176 一行含 2 个 `gc_pin`，pyl.h:1177 与 stdlib.cpp:1173 各含 2 个 `gc_unpin`。
- 按出现次数：`gc_pin` 233 次，`gc_unpin` 244 次。
- 前 10 名即表中前 10 行；把 tests 算进来则 test_all.cpp 的 22 行排第 4。
- 与文档 §5.4 对照：文档的 211 / 230 正好等于“src 含 pyl.h 定义行的行数”，仍准确。

232 行 `gc_pin(` 的形态拆分：

| 形态 | 行数 | 位置 |
|---|---|---|
| 带句柄 | 204 | 含 pyl.h 守卫构造内 3 行 |
| 无句柄裸 pin，位于 `gc_pin_frame` 帧内 | 23 | methods.cpp 9、import.cpp 7、prelude.cpp 6、zlib_mod.cpp 1 |
| 无句柄裸 pin，不在任何帧内 | 4 | csv_mod.cpp:913、915、917、919 |
| 插件 ABI 包装 | 1 | loadlib.cpp:397 |

`gc_pin_frame(` 调用 10 处（prelude.cpp:165、219，methods.cpp:1019、1414、1434、1453、1496、1517，import.cpp:270，zlib_mod.cpp:305），`gc_unpin_frame(` 调用 10 处，一一配对。

##### 2.3 守卫构造点

| 守卫 | 构造点 | 分布 |
|---|---|---|
| `Rooted<T>` | 30 | decimal.cpp 9（84、88、127、130、157、234、292、628、640），methods.cpp 7，u32str_methods.cpp 3，csv_mod.cpp 2，regex.cpp 2，runtime.cpp 2，stdlib.cpp 2，vm.cpp 2（1513、1540），object.cpp 1（723） |
| `PinGuard` | 28 | serialize.cpp 8，csv_mod.cpp 7，object.cpp 3，repr.cpp 3，channel.cpp 2，u32str_methods.cpp 2，u32str.cpp 1，import.cpp 1，prelude.cpp 1 |
| `IterGuard` | 25 | methods.cpp 6，runtime.cpp 6，vm.cpp 5，object.cpp 3，csv_mod.cpp 2，stdlib.cpp 2，u32str_methods.cpp 1 |
| `SbGuard`（同族，非 pin） | 21 | methods.cpp 12，repr.cpp 8，csv_mod.cpp 1 |
| `PinnedCallArgs` | 4 | pylua_api.h:489、507、536、562 |

文档 §5.4 写 PinGuard 33、IterGuard 31，按当前树 grep 复现不出来（含注释行也不符）。

##### 2.4 “句柄 0 = 无 pin”哨兵

**存在该约定，但没有具名常量。** grep `PIN_NONE|NO_PIN|INVALID_PIN` 等全部未命中，约定只靠字面量 `0` 和注释（csv_mod.cpp:221 “0=未钉”）维持。

依赖它的代码：

| 类别 | 行号 |
|---|---|
| 三元门控 `v_is_ptr(x) ? gc_pin(vm, x) : 0`，7 处 | object.cpp:753、814、838、921、2547；stdlib.cpp:1156；csv_mod.cpp:225 |
| 辅助函数用出参返回句柄、以 0 表示未钉 | decimal.cpp:247（`dec_operand_or_null`）；regex.cpp:1035（`re_arg_pattern`）；decimal_mod.cpp:104-110（`OpSlots` 零初始化）；vm.cpp:3140；object.cpp:2074 |
| 摘槽侧 `if (h) gc_unpin(vm, h)`，40 行 | decimal.cpp 22 行（469-588）；object.cpp:755、816、840、923、2549；regex.cpp 8 行（1061、1069、1077、1113、1132、1191、1196、1233）；decimal_mod.cpp:118、128；stdlib.cpp:1173；csv_mod.cpp:285；vm.cpp:3147 |

两点不对称：

- **0 也是合法句柄。** 栈顶为 0 时 `gc_pin` 返回 0；宿主在 C 顶层直接 pin（tests/test_all.cpp:754、849 等）就可能拿到。此时 `if (h)` 判假，摘槽被跳过，后果只是多保活。
- **对 0 无条件 unpin 会清掉 `stack[0]`。** `gc_unpin` 无校验。插件 ABI 用的是负数哨兵（loadlib.cpp:400 `if (handle < 0) return;`），0 会照常下传。

另有 3 处用标志位而不是句柄判断，不受此坑影响：object.cpp:2102、2115（`if (tmp)`），u32str_methods.cpp:56（`if (tmp)`）。`coerce_setarg`（methods.cpp:1394-1403）两个分支都钉，调用方无条件摘。

#### 3. pin 的内部实现

##### 3.1 返回值与数据结构

返回 `uint32_t`，是**当前协程值栈的下标**，不是指针，也不是对象句柄。没有 pin 表、位图或注册表。`D:\RSocket\PyOnLua\src\pyl.h:1111-1125`：

```cpp
inline uint32_t gc_pin(VM& vm, Value v) {  // notneedpin
  Coroutine* co = vm.co;
  if (co->stack_top >= co->stacksize) stack_ensure(vm, co, co->stack_top + 1);
  uint32_t slot = co->stack_top++;
  co->stack[slot] = v;
  co->dead_wm = co->stack_top;
  return slot;
}
inline void gc_unpin(VM& vm, uint32_t slot) {  // notneedpin
  Coroutine* co = vm.co;
  co->stack[slot] = VAL_NONE;
  if (co->stack_top == slot + 1) co->stack_top = slot;
}
```

承载结构是 `Coroutine` 的 `Value* stack; uint32_t stacksize, stack_top, dead_wm;`（pyl.h:351-359）。`stack_top` 同时是 GC 根扫描边界。

##### 3.2 扩容行为（`gc_pin` 可 longjmp、可搬栈）

`D:\RSocket\PyOnLua\src\vm\vm.cpp:1056-1075`：

```cpp
static void stack_grow(VM& vm, Coroutine* co, uint32_t need) {  // notneedpin
  if (need <= co->stacksize) return;
  if (need > PYL_MAX_STACK)                                   // 1M 槽
    pyl_error(vm, EXC_RUNTIME, "maximum recursion depth exceeded (stack overflow)");
  uint32_t nsz = co->stacksize;
  while (nsz < need) nsz *= 2;
  ...
  Value* ns = (Value*)pyl_realloc_checked(vm, nullptr, 0, nsz * sizeof(Value));
  stack_translate(vm, co, ns, nsz);                           // 整块拷贝 + 修 CallInfo.func/base + 修 open upvalue slot
  stack_poison_old(vm, co->stack, co->stacksize);
  vm.alloc_fn(vm.alloc_ud, co->stack, co->stacksize * sizeof(Value), 0);
  co->stack = ns; co->stacksize = nsz;
}
void stack_ensure(VM& vm, Coroutine* co, uint32_t need) { stack_grow(vm, co, need); }
```

- 容量够时是纯快路径；不够时容量翻倍，**另开新块再释放旧块**。
- 两种 longjmp 出口：栈溢出抛 `EXC_RUNTIME`；分配失败抛预置 MemoryError。
- 搬栈后一切指进栈的 `Value*`（`base`、`&ARG(i)`、缓存的 `items`）全部失效，只有下标句柄稳定。这就是“pin 之后只能经 `ci->base` / `co->stack` 重取”的来源（vm.cpp:2303-2310 的 NEWDICT 是范例）。
- `stack_shrink_memory` 已实现但未启用（vm.cpp:1082-1100，调用点在 gc.cpp:470-479 被注释挂起），栈只涨不缩。

##### 3.3 unpin 是否立刻复用槽位

- **LIFO（摘的是顶槽）**：`stack_top` 立即回退，下一次 `gc_pin` 复用同一下标。
- **非 LIFO**：只留一个 NONE 洞，下标不复用，直到其上槽位被摘或外层调用边界收缩。反复非 LIFO 配对会让 `stack_top` 在一次调用内持续上涨。
- 批量回收靠 `stack_shrink_top(co, new_top)`（pyl.h:1076-1091），它清 `[new_top, old_top)`。调用边界有三处：`pyl_call_kw` 返回（vm.cpp:2821）、`pyl_pcall` 落地（vm.cpp:2842）、异常 unwind（vm.cpp:1692）。这是“漏 unpin 自愈”的机制，也是“句柄跨调用边界后变陈旧下标”的来源。

##### 3.4 标记阶段如何被扫描

pin 槽与帧寄存器没有区别，都在 `[0, stack_top)` 内被无条件扫描。`D:\RSocket\PyOnLua\src\core\gc.cpp:537-570`：

```cpp
static void gc_mark_roots(VM& vm, bool minor) {
  ...
  for (uint32_t i = 0; i < vm.main_co.stack_top && i < vm.main_co.stacksize; i++)
    gc_mark_value(vm, vm.main_co.stack[i]);
  ...
  for (uint32_t i = 0; i < vm.gc.co_roots_n; i++) {
    GCObject* co = vm.gc.co_roots[i];
    mark_obj_gray(vm, co);
    traverse_obj(vm, co, false);  // 栈内容：每轮直接重扫（龄/色无关）
  }
```

`gc_trav_coroutine`（gc.cpp:384-393）扫 `stack[0..stack_top)` 和五个值字段。调用点有三处：`major_start`（gc.cpp:1019）、`major_atomic` 重扫根（gc.cpp:1025）、`gc_minor`（gc.cpp:1126）。所以增量窗口内新加的 pin 也会在原子阶段被补标，且 pin 落在哪个协程栈上都与当前运行协程无关。

`gc_clear_dead_stack_slices`（gc.cpp:403-436）只清 `[stack_top, dead_wm)`，不碰活窗。

##### 3.5 写屏障与记忆集

`gc_pin` / `gc_unpin` **没有任何写屏障或记忆集操作**。栈不是 GC 对象，`gc_barrier(holder, v)`（gc.cpp:1210-1238）只用于堆容器。栈的正确性靠“每轮重扫全部协程栈”这条结构规则保证（gc.cpp:552-565 注释）。

##### 3.6 代价与限制（读码结论）

- 多保活不是完全无副作用：残槽会干扰 weakref 死亡判定和 `__del__` 时机（vm.cpp:2585-2587 注释）。
- pin 落在 `vm.co` 上。在生成器帧内首次 pin 很可能触发小栈（64 槽）搬迁。

#### 4. 仓库里已有的“不用 pin 就安全”机制

##### 4.1 栈协议

定义在 pyl.h:1076-1110，调用点全部在 vm.cpp，native 代码没有直接入口。

- **`stack_raise_top(co, new_top, cleared_from)`**（pyl.h:1097-1110）：`[max(旧 top, cleared_from), new_top)` 先清 NONE 再抬。`cleared_from` 之前是调用方“先写后抬”的实参区，不清。
- **“值在栈上即受根保护”的实例**：
  - `pyl_call_kw`（vm.cpp:2800-2824）：`stack[top] = f`，实参拷到 `stack[top+1..]`，再 `stack_raise_top`。被调函数与实参在跑任何脚本之前已成根。loadlib.cpp:375-378 的 `x_pcall` 明确依赖这一点，不再逐个 pin。
  - native 实参是栈索引式：`ARG(i)` 即 `vm.co->stack[args_base + i]`（各模块宏，如 methods.cpp:10），整个调用期间有根。precall 在 vm.cpp:1568 把实参区抬进活窗。
  - native 返回值在 native 返回后才写入被调槽（vm.cpp:1580），之后才是 CALL 尾的 `gc_check`（vm.cpp:2385）。native 返回值在函数内部的 C 局部里**没有**根。
- **“先写回根槽、再过安全点”**：NEWLIST（vm.cpp:2278-2286）、NEWTUPLE（2291-2296）、NEWSET（2317-2322）、CLOSURE（2355-2357）、生成器创建（1605-1606）都先把产物写进寄存器或被调槽，再 `gc_check`。
- **B 轨 dst 重载**（pyl.h:821-831，vm.cpp:987-1001）：重入调用族多一个 `uint32_t dst` 尾参，结果经恒稳的 `ci->base[dst]` 写回，不落在 C 局部。这是 VM 内部接口，宿主与 native 用原签名。

##### 4.2 冻结窗 `gc.freeze`

`uint32_t freeze`（pyl.h:404）。非零时 `gc_check`（gc.cpp:1173）、`gc_minor`（gc.cpp:1112）、`gc_full`（gc.cpp:1062）入口直接返回。窗内任何分配都不回收，连用户代码重入也不回收。

| 窗口 | 位置 |
|---|---|
| 编译三入口 | `D:\RSocket\PyOnLua\src\compiler\codegen.cpp:2783、2810、2861` |
| 反序列化 | `D:\RSocket\PyOnLua\src\compiler\serial.cpp:500` |
| serialize dumps / loads（会跑 `__getstate__` / `__setstate__`） | `D:\RSocket\PyOnLua\src\core\serialize.cpp:481、552` |
| `vm_create` 本体 | `D:\RSocket\PyOnLua\src\runtime\runtime.cpp:1987-2061` |
| weakref 回调与 `__del__` drain | gc.cpp:1725、1776 |

约束与范例：

- **每个窗都有本地 setjmp 落地先 `freeze--` 再重抛**（serialize.cpp:486-493）。longjmp 越过 `freeze--` 等于该 VM 永久关闭 GC。
- 窗内调 `gc_pin` 仍有风险：触发 `stack_ensure` 扩容失败会 longjmp。所以两个 drain 在 `freeze++` 之前先 `stack_ensure(vm, vm.co, top + 2)` 备好容量（gc.cpp:1721-1724、1775）。
- serialize.cpp:85 的用法注释：“freeze 下分配的堆指针全程有效——不 pin”。
- **`vm_bootstrap` 不在冻结窗内**：runtime.cpp:2061 先 `freeze--`，2062 才调 `vm_bootstrap`。trav_check 白名单里“bootstrap 全程 gc.freeze”的注释（trav_check.py:189）只对 `vm_create` 自身成立。

##### 4.3 关键区禁 GC（与 freeze 并列的另一种手段）

`pyl_gc_disable` / `pyl_gc_enable` / `pyl_gc_is_disabled`（pyl.h:894-896，实现 gc.cpp:1471-1473），计数器是 `gc.user_pause`。嵌套安全、零分配、不抛。只拦自动回收，显式 `gc.collect()` 仍执行。宿主侧 `Engine::gc_disable() / gc_enable() / gc_enabled()`（pylua_api.h:438-440），脚本侧 `gc.disable() / enable()`（stdlib.cpp:1364、1369）。**未找到**配套的 RAII 守卫类，异常安全由调用方自己保证（嵌入指南 §5 第 9 条）。

##### 4.4 `notneedpin` 标记

- **定义**：`D:\RSocket\PyOnLua\tools\reentry_map.py:36` `MARK = "notneedpin"`。
- **形态**（reentry_map.py:40-45）：`//` 之后的注释内容必须恰为 `notneedpin`。写在函数定义行行尾；定义行已有注释时放上一行独立注释（reentry_map.py:869-879）。
- **约定**（pyl.h:1056-1064，编码规范 §9）：含义是“调用它前后不需要为它 pin”。不重入函数（含 static）全部带标，**没带标记的就是可能重入**。标记是工具生成物，不手改：`--apply` 补、`--apply --prune` 摘。
- **数量**（实测）：

```
grep -rhP -e '//\s*notneedpin\s*\r?$' --include=*.cpp --include=*.h src | grep -c ''
```

  结果 861 行，与文档 §8 的“861 个不重入函数 861 个标记”一致。其中 24 行是独立注释行形态。分布前几名：methods.cpp 105，gc.cpp 75，stdlib.cpp 66，runtime.cpp 53，pyl.h 54，vm.cpp 34。
- **可用的豁免注记实测使用量**：`// nopin:` 1 处（vm.cpp:603）；`// notupin:` 2 处（stdlib.cpp:782、863）。`keepin:`、`nouse:`、`nosb:`、`noclear:`、`noinit:`、`nonull:`、`nostr:` 全部 0 处。

##### 4.5 重入分类（`tools/reentry_map.py`）

**“不重入”的定义**：在调用图上，从该函数出发无法走到任何执行脚本的入口。

- **根**（reentry_map.py:48-54）：函数体内出现 `pyl_call\w*(`、`pyl_pcall(`、`pyl_resume(`、`pylV_execute(`、`->fn(`、`ext_trampoline`、`hooks->xxx(`、`api->xxx(` 或函数指针调用 `(*name)(`。
- **闭包**：调用了闭包内函数的也进闭包，迭代到不动点（reentry_map.py:489-513）。
- **默认封闭**：解析不到的名字、间接调用、未知宏一律算会重入。误差只会少标。
- **条件重入**（reentry_map.py:129-130）：`dict_get` / `dict_set` / `dict_del` / `dict_find_index` / `set_has` / `set_add` 整函数算会重入，除非调用点键实参显然是 str 或 int。
- **同名合并**：任一同名函数会重入则全部算会重入。

**为什么调用不重入函数就不需要 pin**：GC 只在安全点发生，而安全点（`gc_check`）全部在 VM 指令体和 `precall` 里，只有执行脚本才到得了。不重入函数到不了安全点，调用前后调用方手里的值不可能被回收。`pyl_throw_oom` 也带标记（vm.cpp:217），所以分配失败同样不是重入点。

分析范围只有 `src/core`、`src/runtime`、`src/vm` 和 `src/pyl.h`（reentry_map.py:32-35）。宿主模板、`src/compiler`、`cli` 不进分析也不标。

文档 §8 的数字（1402 个函数，会重入 541，不重入 861）未能重测，因工具无法运行。

##### 4.6 安全点

**未找到**显式的“安全点”API 或宏。安全点就是 `gc_check(vm)` 的调用点，全仓 17 处，全部在 `D:\RSocket\PyOnLua\src\vm\vm.cpp`：

| 类别 | 行号 |
|---|---|
| precall：生成器创建、类实例化 | 1606、1650 |
| 分配型指令体尾部 | NEWLIST 2284，NEWTUPLE 2295，NEWDICT 2314，NEWSET 2320，CLOSURE 2356，CONCAT 2683 |
| CALL 族 | 2376、2385、2401、2412、2452 |
| TAILCALL | 2509、2540、2564 |

- **分配不再是安全点**。`gc_alloc`（gc.cpp:1417-1453）不调 `gc_check`，头注写明“回收一律经 gc_check() 在指令安全点执行”，并带 `notneedpin` 标记。`pyl_realloc_checked`（gc.cpp:1459-1466）同理。
- **不是安全点的位置**：RETURN、FORITER 回边（2719-2728 只做 `prof_sample`）、不重入的 native 代码、两次 api 调用之间。
- **显式全量回收**：`gc_full` 在 stdlib.cpp:883、1334、1569 被调用（脚本触发的 `gc.collect()` 一类），属于用户主动行为。
- `gc_check` 的流程（gc.cpp:1171-1208）：先查 freeze 和 user_pause，再处理 OOM 补回收，再 drain weakref 回调和 `__del__`，stress 模式做全量，否则按分配债步进 major 或按幼年阈值做 minor。

##### 4.7 预置 MemoryError 单例

- **字段**：`Value mem_err; size_t oom_size;`（pyl.h:567）。
- **创建**：`D:\RSocket\PyOnLua\src\runtime\prelude.cpp:208`。
- **挂根**：gc.cpp:604。
- **抛出**：`pyl_throw_oom`（vm.cpp:217-228），零分配，单例跳过 `__context__` 挂接（vm.cpp:196）。
- **调用点**：gc.cpp:1430（`gc_alloc`）、gc.cpp:1463（`pyl_realloc_checked`）、vm.cpp:1111（`ci_alloc`）、vm.cpp:2900（协程初栈）。

**与 pin 的关系**：2026-11-24 之前分配失败会先做 emergency 全量回收再重试，等于每个分配点都是 GC 点，fresh 对象必须“建即钉”。现在失败直接抛单例，补救推迟到下一个安全点（`gc.oom_pending`，gc.cpp:1429、1174）。这是“分配点不是 GC 点”这条不变式的来源，也是 R5b 退役、237 处冗余 pin 被删的前提。

##### 4.8 “先分配后填充”构造协议

**未找到**具名协议，它是 `gc_alloc` 的四条不变量（内存管理 §1.4）加 R11 执法：

- 不清零；不触发回收；对象不移动；失败不在现场回收。
- 做法：`gc_alloc` 或 `pyl_new_*` 之后，**先清全部引用字段**，再做下一次分配，然后填值。半建对象在任何一次回收被扫到都不读垃圾。遍历函数里的判空是第二道防线（如 gc.cpp:374-383）。
- **返回值到下一个安全点之前不会动、不会被收**。

范例：

| 位置 | 摘录 |
|---|---|
| vm.cpp:3107-3122 `pyl_make_module_fn` | `fn->upvals[0] = nullptr;  // 先清槽` 之后才分配 Upvalue；全程只有分配，不 pin |
| vm.cpp:2889-2917 `pyl_new_coroutine` | `memset((char*)co + sizeof(GCObject), 0, ...)` |
| csv_mod.cpp:273-283 | `d->lineterminator = nullptr;  // 先清：R11` |
| pylua_api.h:707-718 `Engine::roots()` | “懒建期只有分配——不是 GC 点，无需挂根；字段先清” |
| stdlib.cpp:760-784（Windows `pyl_spawn_run`） | “其间只有读回/解码/关句柄（不跑用户代码）——没有 GC 点，无需 pin”，带 `// notupin:` |
| vm.cpp:1593-1596、2549-2552 | “la 到被 `g->gen_args` 接住之前只有……分配——不是 GC 点” |

##### 4.9 其它已有的免 pin 手段

- **字符串键专用变体**：`dict_get_str` / `dict_find_index_str` / `dict_set_str` / `dict_del_str` / `set_add_str` / `set_has_str`，定义在 `D:\RSocket\PyOnLua\src\core\object.cpp:593-647`，全部带 `notneedpin`。全仓 263 行调用，通用版只剩 114 行。规则是键的静态类型为 `Str*` 就用变体（R15）。
- **咽喉点内置 pin**：`pyl_hash` / `pyl_eq` / `pyl_cmp` 在实例分支内部钉操作数（object.cpp:837-841、920-924、947-957），调用方不必再为参与哈希或比较的元素设防。
- **宿主持久根表**：`Engine::hold` / `held` / `release`（pylua_api.h:702-732），把值登记进隐藏模块 `__embed_roots__`。嵌入指南 §5 第 2 条称其为“跨 pyl_call 执行点持脚本值的唯一合法形态”。示例在 `D:\RSocket\PyOnLua\examples\embed_demo.cpp:65-75`。
- **`vm.compile_roots[256]`**（pyl.h:513）：编译期常量的零分配固定根数组。
- **插件侧豁免口诀**（pylua_ext.h:33-35，`D:\RSocket\PyOnLua\docs\插件开发.md:165-185`）：实参区有根；创建后立刻作为下一个 api 的参数；两次 api 之间只夹纯分配 api。

#### 5. `docs/内存管理.md` 中与 pin 有关的内容

文件：`D:\RSocket\PyOnLua\docs\内存管理.md`（504 行）。文档内的 `src/pyl.h:NNN` 行号已过期（写 999 / 1057 / 1018 / 1080，现为 1050 / 1111 / 1092 / 1127），定位请按函数名。

##### 5.1 编号小节标题

- §0 总览
- §1 对象与分配：1.1 值表示；1.2 对象头与 marked 位域；1.3 两类堆内存；1.4 gc_alloc 与四条不变量；1.5 分配失败的处理
- §2 安全点：GC 何时发生：2.1 gc_check 的调用位置；2.2 native 视角的 GC 点；2.3 gc_check 流程与阈值
- §3 GC 周期：3.1 根集；3.2 标记；3.3 minor；3.4 major；3.5 判死与清扫；3.6 写屏障与记忆集；3.7 终结：weakref 与 __del__；3.8 其它；**3.9 内部数组扩容失败**
- §4 栈协议
- §5 gc_pin / gc_unpin：5.1 功能；5.2 原理；5.3 何时必须 pin；5.4 使用形态；5.5 三个例子；5.6 异常路径
- §6 使用约束
- §7 执法与验证
- §8 函数是否可能重入（`tools/reentry_map.py`）：8.1 字符串键专用变体与哈希备注
- §9 关键区禁 GC
- §10 与 Lua 的对照
- §11 相关文档

##### 5.2 规则

- **唯一判据（§5.3、§2.2）**：跨“会跑用户代码的调用”仍然持有的 Value 或子对象指针，一律 pin。典型形态是“构造窗三 pin”：目标容器、fresh 迭代器、当前元素各一槽，逐迭代刷新。
- **纯分配序列之间不设 pin**：构造、`list_push` / `dict_set` 扩容、再构造之间没有回收。存量 237 处已于 2026-11-25 清理。
- **看标记定重入（§5.3、§8）**：不重入的函数全部带 `// notneedpin`，没带的就是可能重入。免 pin 必须行内写 `// nopin: 理由`，不许依赖“这个内核函数恰好不会重入”。
- **字符串键用 `_str` 变体（§8.1）**：六个变体整函数不重入，调用前后都不用 pin。代价是字符串键查找不再调实例键的 `__eq__`，属有意收窄。
- **标量不需要 pin，门控写法必须带 `if (p)` 摘槽（§5.3）**：句柄 0 是合法槽位。
- **调度循环内只许手工配对，禁用 RAII 守卫（§6）**。
- **守卫禁拷贝**（§6）。
- **pin 之后不要再用缓存的裸栈指针**，一律经 `ci->base` 或 `co->stack` 重取（§6）。
- **unpin 之后不要再解引用该对象**（§6，R10）。
- **守卫只许持有“可残留资源”**：pin 槽、StrBuf 登记项。裸 malloc 数组不在其列（§5.6）。
- **验证纪律（§7）**：stress 必须叠 POISON；改 pin 后用 `python tools/reentry_map.py --pins` 出报告。

##### 5.3 教训

- **漏 unpin 良性，错 unpin 致命**（§6）。错配三形态见防再发机制实现计划 §5.4：多 unpin 且槽已被复用（误清他人根）；无 pin 凭空 unpin（栈内任意槽被写 NONE）。
- **longjmp 跳过析构是刻意接受的语义**（§5.6）：槽里留着活对象，只是多保活一帧，由调用边界收缩清掉。
- **不要用“pin 后从槽读回再强转”取指针**（§6）：已知问题记录过 `(Str*)vm.co->stack[pin]` 在 O2 下崩溃而 debug 不现。应直接持有构造函数返回的指针。
- **pin 句柄可能不只用来 unpin**（§5.3）：有的代码直接回写 pin 槽，有的经出参交给调用方，有的同名重复 pin。这类站点不能按普通配对机械删除。
- **直接递归和本地 lambda 也是重入点**（§5.3）：首轮工具漏了这条，把 3 处真需要的 pin 报成冗余。
- **“pin 删多了”stress 拦不住**（§7）：误删 3 处真需要的 pin 后套件三档全绿，被误收的字符串尸体内存没被复用。能拦住的只有静态核对和动态核验。
- **检测手段“没报问题”和“根本没跑”外表一样**（§8）：动态核验连报三次“零命中”假绿。阳性对照和 fail-closed 不是可选项。
- **freeze 窗内不得有可抛点**（§3.7）：抛错越过 `freeze--` 后该 VM 的 GC 永久关闭。

##### 5.4 推荐做法

- **形态选择（§5.4）**：
  - 手工配对：调度循环指令体和简单线性窗口。
  - `PinGuard`：native / 宿主层的单值临时根。
  - `Rooted<T>`：fresh 容器、对象。
  - `IterGuard`：边遍历边构建。
  - `gc_pin_frame` / `gc_unpin_frame`：一次要钉很多个、数量不定。
  - `SbGuard`：多出口函数的半成品 StrBuf。
- **宿主层已内置 pin**（§5.4）：Conv 容器转换在填装期钉目标容器；`PinnedCallArgs` 转一个钉一个。长期持值用 `hold` / `release`。
- **免 pin 的直线构造**：建完对象、清字段、入表（嵌入指南 §5 第 2 条）。
- **设计上的要点（§5.2）**：零新机制；句柄是下标不是指针；O(1)、常态零分配；嵌套不冲突；重复 pin 安全；非 LIFO 摘除无害。
- **与 Lua 的分歧（§10）**：Lua 分配失败会先全量回收再重试，PyLua 自 2026-11-24 起直接抛单例。

#### 6. `tools/trav_check.py` 中与 pin 相关的规则

文件：`D:\RSocket\PyOnLua\tools\trav_check.py`。门禁入口是 `./build.sh check`（`D:\RSocket\PyOnLua\build.sh:55-60`）。

**实现位置的更正**：R13、R14、R15 的本体不在 trav_check.py，而在 `D:\RSocket\PyOnLua\tools\reentry_map.py`，trav_check.py 只在 main 里调用（trav_check.py:713-724，对应 `check_marks()` reentry_map.py:756-777、`check_pins()` 713-719、`check_str_sites()` 175-188）。

| 规则 | 判定逻辑（一句话） | 对“必须加 pin” | 对“不该加 pin” | 代码位置 |
|---|---|---|---|---|
| R5 构造窗 | 局部变量由 `pyl_new_{list,dict,set,bytearray,u32str}` 赋值，活跃窗内出现重入调用，而首个重入行之前没有该变量的保护事件即报 | 要求。保护事件可以是 `gc_pin`、写栈槽、写寄存器、写入已根对象字段、`gc_pin_frame`、守卫构造，或首个重入行自身就是把该值 `list_push` / `dict_set` / `set_add` 进容器 | 不涉及 | 268-349，模式 193 |
| R5b 构造分配窗 | **已退役**：`ctor_lines = []`，危险行只认重入调用 | 不再要求“建即钉” | 隐含：只为跨分配设的 pin 没有依据 | 27-30（docstring）、291-294 |
| R6 迭代器 | `pyl_getiter` 结果是局部变量，规则同 R5 | 要求挂根；`IterGuard` 构造行天然通过 | 不涉及 | 同 268-349，模式 198 |
| R8 OP 体裸 base 写 | `pylV_execute` 内 `R(..) =` 作左值且同行含重入调用即报 | 不直接要求 pin | 要求：重入后不得经缓存的 `base` 写，改用 dst 重载 | 631-647 |
| R9 元组实参窗 | `pyl_new_tuple(vm, arr, n)` 的实参数组或标量含 fresh 无根值（由重入调用填充，或引用定义行含重入调用的局部），且填充与建元组之间无 pin / `Rooted` / `PinGuard` 即报 | 要求 | 不涉及 | 352-419 |
| R10 unpin 后使用 | `x = gc_pin(vm, var)` 配 `gc_unpin(vm, x)` 之后 8 行内，被钉变量在出现 GC 点之后仍被解引用或进入重入调用即报 | 不涉及 | 要求：unpin 必须是最后一次使用；重钉视为已处置 | 422-480 |
| R11 半建窗 | 裸 `gc_alloc` 强转赋值后、下一个可失败分配之前，没有字段清写、memset 或 pin 即报 | 清字段或 pin 任一即可满足（与 GC 点无关） | 不涉及 | 483-535 |
| R13 标记一致性 | 带 `notneedpin` 的函数进了重入闭包（过期）、标记没附着在函数定义上（孤立）、`REENTRY_CALLS` 里的名字不在闭包内（交叉校验）即报 | 间接：保证“没标记 = 可能重入 = 可能要 pin”可靠 | 间接：保证带标记的函数确实不需要 pin | reentry_map.py:756-777 |
| R14 冗余 pin | pin 的活窗内没有任何 GC 点即报 | 豁免 `// keepin: 理由` | **要求删除**：窗内无重入调用、无安全点、无解析不到的名字即冗余 | reentry_map.py:540-719 |
| R15 字符串键未用变体 | 通用 `dict_get` / `dict_set` / `dict_del` / `dict_find_index` / `set_has` / `set_add` 的键实参显然是 `Str*` 却没用 `_str` 变体即报 | 不涉及 | 要求：改用不重入的变体，从源头消掉 pin 需求 | reentry_map.py:175-188 |

R14 的补充：

- **只判文本上闭合的窗口**：手工配对看 pin 行到同变量的 unpin 行；`Rooted<` / `PinGuard` 看声明行到作用域末行；帧内不留句柄的裸 pin 看到帧尾。
- **不判、交人工的几类**：帧级水位、窗口跨 `VM_CASE` / `case`、同分支找不到配对 unpin、句柄另有用途、不在已解析函数内（宿主模板）。
- **`IterGuard` 不在 R14 覆盖内**：`GUARD_RE` 只认 `Rooted<...>` 和 `PinGuard`（reentry_map.py:530）。

R5 / R6 的豁免：

- 行内 `// nopin:` 是**函数级**豁免（trav_check.py:285-286）。
- `FUNC_WHITELIST` 豁免 `vm_create`、`vm_destroy`（trav_check.py:188-191）。
- `src/compiler` 整目录豁免。

覆盖盲区（读码结论）：

- R10 的正则只认第一个实参字面为 `vm` 的调用（trav_check.py:211-213），`gc_pin(*vm, ...)`、`gc_pin(as_vm(v), ...)` 不在范围内。
- R14 不解析 `src/host`，pylua_api.h 的 8 处 pin 全部列为“人工判”。

#### 7. `tools/notneedpin_audit.py`

**用途一句话**：给带 `notneedpin` 标记的函数生成一份地址区间表（RVA），供审计构建在每次进入解释器时回溯 C 栈，发现“被标记为不重入的函数还停在调用栈上”就 abort。它是静态分类器的动态兜底。

它做的事（`D:\RSocket\PyOnLua\tools\notneedpin_audit.py`）：

1. 调 `reentry_map.py --dump-marked` 取带标记函数的“文件、名行、尾行、名字”（39-47）。
2. `objdump -p` 取映像基址，`nm -S --size-sort --demangle` 取每个文本符号的地址和大小（50-53、84-93）。
3. `addr2line -e -f` 取候选符号的起始行，**按“文件 + 行区间”把符号对回定义**，不按裸名（94-116）。同名不同定义被排除（118-127）。
4. 没有 `-g` 行信息就拒绝出表（112-116）；写 `<exe>.ranges`，每行 `lo hi name`（128-135）。

运行侧：

- 钩子在 `pylV_execute` 入口（vm.cpp:1943-1945，`#ifdef PYLUA_NOTNEEDPIN_AUDIT` 下调 `pyl_audit_stack()`）。
- 一键脚本是 `D:\RSocket\PyOnLua\tools\notneedpin_audit_run.sh`：独立副本里构建，给每个 exe 生成区间表，跑套件常态与 stress、单测、嵌入示例，每轮核对表已加载。
- fail-closed：没表就拒绝运行。阳性对照 `--positive 函数名` 必须命中。
- 只在手动加宏的构建里存在，不进默认档。

#### 8. 勘察中发现的异常点

1. **POSIX 构建疑似编译失败**。`D:\RSocket\PyOnLua\src\runtime\stdlib.cpp:848` 是 `vm.co->stack[pin_o] = out;`，858 是 `vm.co->stack[pin_e] = errv;`，但 `pin_o` / `pin_e` 在全文件没有任何声明。这是 `#else // POSIX` 分支（stdlib.cpp:786-866），Windows 分支（760-785）里对应的 pin 已删干净。应是 2026-11-25 清理冗余 pin 时漏改；本机是 Windows 编不到这段。
2. **4 个永不释放的裸 pin**。csv_mod.cpp:913、915、917、919 是无句柄的 `gc_pin(vm, args[i])`，所在函数 `rt_register_csv` 没有 `gc_pin_frame` 包裹（912 行注释“逐个即 pin：后位构造窗不扫前位”是已退役的 emergency 理由）。对照 zlib_mod.cpp:301-336 已改成帧级水位并注明“实参在 pyl_call 入口复制入栈即成根”。推断（未运行验证）：`vm_bootstrap` 在冻结窗之外直接调用它（runtime.cpp:2061-2062、2128），这 4 个槽会永久留在主栈活窗里，bootstrap 之后 `stack_top` 不再回到 0。R14 会把这类“无句柄 pin 不在帧内”列为不判项。
3. **哨兵约定无具名常量、无校验**（见 2.4）。`gc_unpin` 对陈旧下标或 0 下标都是“栈内任意槽写 NONE”，安全性完全依赖调用方纪律。
4. **守卫构造不判空指针**（见第 1 节末）。
5. **trav_check 白名单注释与代码不符**（见 4.2 末），`vm_bootstrap` 实际在冻结窗之外。
6. **文档数字漂移**：§5.4 的 PinGuard 33、IterGuard 31 与实测 28、25 不符；文档内 pyl.h 行号已过期。
7. **R13 / R14 / R15 的实现位置**在 reentry_map.py，文档 §7 的表格把它们都记在 trav_check.py 名下。

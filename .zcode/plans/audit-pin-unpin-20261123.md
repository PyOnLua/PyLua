# gc_pin / gc_unpin 全量审计报告（只读 · 2026-11-23）

范围：`src/` 全部 16 个含 pin 调用文件（pyl.h + core/runtime/vm/host），共 **279 处 gc_pin 调用点**（159 处 `v_ptrv()` 包裹形态 + 108 处变量形态 + 12 处 VAL_NONE 占位形态）、PinGuard/Rooted/IterGuard/SbGuard 守卫族 ~118 处、gc_pin_frame 水位 14 处。

判定基准（项目自定纪律，pyl.h:909-929 + 各处行注）：
- **GC 点** = 一切 `gc_alloc`/`pyl_realloc_checked`（OOM→emergency `gc_full`，gc.cpp:1315-1335/1363-1379）、一切可跑用户钩子的调用（`pyl_call` 族、`pyl_hash/pyl_eq/pyl_cmp/pyl_truthy/pyl_len/pyl_contains/pyl_strvalue` 的实例支线、`dict_set` rehash 路径）。
- pin 必要 ⟺ 被钉对象在该窗口内**仅存 C/C++ 局部**（无栈寄存器/已挂根容器等持有者）且窗口含 GC 点，或返回后仍被使用（后窗）。

---

## Q1：pin/unpin 调用是否必须

**结论：抽查核验的约 60 个代表现场全部必要，未发现可整段摘除的 pin 块。** 每处均带日期化理由注释且论证成立。典型必要形态（均实证核验）：

| 形态 | 代表现场 | 必要性依据 |
|---|---|---|
| 构造窗（fresh 对象跨分配点） | object.cpp:112-118(list_push 扩容)、306(bytearray_reserve)、361(dict_rehash snap)、432/458(dict_set 首插/放大器)、626-637(pyl_dictview_as_set) | `pyl_realloc_checked`/`gc_alloc` 的 emergency 窗可扫仅 C 局部持有者（N=1050 实证同族） |
| OOM 构造窗 | vm.cpp:2868-2920(call_string/run_proto/run_source 的 p/env)、import.cpp:104-116(ensure_package)、zlib_mod.cpp:306-353(注册期水位) | compile_roots 已撤，p 仅存 C 局部 |
| 迭代守卫 | runtime.cpp:671-692(n_filter 四重 pin)、methods.cpp:1085-1100、regex.cpp:1086-1207 | iternext 实例 `__next__` 可分配 |
| 实参打包窗 | channel.cpp:126(argv×4 跨 pyl_pcall)、aio.cpp:699、host/pylua_api.h:240(PinnedCallArgs)、zlib_mod.cpp:327-332 | 见 Q3：pyl_call 入口 stack_grow 窗在实参入栈复制**之前** |
| 钩子回调窗 | gc.cpp:1612-1617(weakref cb+ref)、1659-1664(`__del__` inst+del) | drain 期 q 数组已摘根，只剩 C 局部 |
| 参数位窗口 | vm.cpp:132-138(exc_link kv)、1637(tb tv) | 键串首驻留 miss 的 gc_alloc emergency 窗 |

**微冗余点（清理价值≈0，列出供裁定）**：
1. `import.cpp:111-112` — `kname`/`key` 均为 Str：pyl_hash 无重入、dict_set rehash 内部自钉、两者在 dict_set 后不再使用 → 这两个 pin 在原则上冗余；但整段在 `gc_pin_frame` 水位内批量回收，摘除仅省两次槽写。zlib_mod.cpp:314/322/348 同型。
2. `runtime.cpp:655`(n_map) — `pr = gc_pin(vm, r)` 后仅 `list_push(vm, out, r)`：push 扩容窗内部已钉 v(object.cpp:113)，中间无 GC 点 → 原则上冗余（微）。
3. `host/pylua_api.h:77-79` 注释陈旧：称"gc_alloc 不回收→pin 是契约纪律而非当下必需"——2026-11-22 起 gc_alloc 已有 emergency 路径，该注释低估了 pin 的当下必要性（文档修正项，非代码项）。

**反向发现（缺 pin，同族不一致——咽喉家族补齐候选，非本审计实施项）**：L2 咽喉内置 pin 家族现有 hash/eq(×4)/cmp/truthy/len/contains(object.cpp:584、699/723/796、938-939、2056/2063、2093、2211-2212)，但同形态的：
- `pyl_strvalue`(repr.cpp:283) — 操作数 v 未钉（仅钉结果 r）；`repr_impl` `__repr__` 支线(repr.cpp:264) 操作数与递归前结果均未钉
- `pyl_getiter` 实例 `__iter__` 支线(object.cpp:2270) — v 未钉
- `pyl_iternext` 实例 `__next__` 支线(object.cpp:2392) — iter 未钉
- `pyl_ne`(object.cpp:653) — 注释只论证了 f 免钉（类字典根链），lhs/rhs 未钉而 pyl_eq 内部钉了

暴露窗口均为 pyl_call/pyl_pcall 入口 stack_grow 的 emergency GC（实参复制前），与 cmp 族补钉时引用的"宿主 fresh 值直调破口"同害同型、触发条件同为 OOM 压力，属低概率高危类。**是否补钉由你裁定**（与 cmp 族 L2 同口径的话是 4 处各 2 行）。

顺带观察（非 pin 问题）：stdlib.cpp:1118-1131 json 非 sort_keys 路径在 `pyl_strvalue`（键 str() 化可重入）之后**按下标 k 复读** `d->entries[k].v`——键位有 pin 防悬挂，但若用户 `__str__` 改字典触发 rehash，下标 k 指向新数组错位槽（dict_get 的"重验+restart"模式未在此复用）。语义边角，记档待查。

## Q2：对非指针立即数的无效调用

**真立即数（int48/double/单例常量直钉）：0 处。**

12 处 `gc_pin(vm, VAL_NONE)` 全部是**占位槽模式**（先占槽、产物到手即刷新 `vm.co->stack[pin]=…`），逐处验证均有刷新写入：zip.cpp:139、runtime.cpp:1176/1262/1282(min/max best)、regex.cpp:1086/1122/1152/1207、stdlib.cpp:738/824(subprocess out/err)、pyl.h:956(IterGuard pelem)、object.cpp:627(PinGuard eg，经 `rebind()` 刷新)。**均有效，非无效调用。**

唯一可挑的微点：`pyl_eq` try_eq/try_eq_one/try_eq_inst 的 `p2 = gc_pin(vm, rhs)`(object.cpp:700/724/797) 无条件钉 rhs——lhs 已验明实例（指针），rhs 可为 int/double 立即数时该钉白占一槽（无害，写一个栈槽）。对照 list_push(113)/pyl_contains(2212) 已用 `v_is_ptr(v) ? gc_pin : 0` 门控形态。命中频率低（rhs 为立即数且 lhs 实例带 `__eq__`），属可选一致性收敛。

## Q3：中间函数咽喉内置参数 pin（双重 pin 现场）

**内置参数 pin 的函数清单（实证）**：

| 函数 | 内置 pin | 触发支线 |
|---|---|---|
| pyl_hash | v（object.cpp:584） | 实例 `__hash__` |
| pyl_eq | 双操作数 ×4 处(699/723/796+反射) | 实例 `__eq__` |
| pyl_cmp | PinGuard 双操作数(938-939) | 同型实例全条 dunder 链 |
| pyl_truthy | v(2056/2063) | `__bool__`/`__len__` |
| pyl_len | v(2093) | `__len__` |
| pyl_contains | container+条件 item(2211-2212) | 实例 `__contains__` |
| pyl_strvalue | 仅结果 r(repr.cpp:284) | `__str__`/`__repr__` |
| dict_set | d(仅首插)/k/v(432/458) | rehash 两路径 |
| dict_rehash | snap(361) | 快照窗 |
| list_push | l+条件 v(112-113) | 扩容窗 |
| **pyl_call/pyl_call_kw/pyl_pcall** | **实参入口即复制入栈自建根**(vm.cpp:2596-2600) | 一切入口；**唯一例外=stack_grow emergency 窗在复制之前** |
| dict_get/dict_del/set_add/set_has/dict_find_index | 无（依赖 pyl_hash/pyl_eq 咽喉 + 调用间无 GC 点） | — |

**因此调用方 pin 与咽喉内部 pin 的真实重叠（双重 pin）只在"被钉变量作为实参传入上述函数"时发生**，且项目已裁定"重复 pin=安全冗余"（防再发计划铁律答疑）。实测到的重叠现场：

- `n_filter` pv ↔ pyl_truthy 内钉（runtime.cpp:679-682）——调用方钉**必要**（truthy 返回后 `list_push(vm, out, v)` 后窗）
- `n_min/n_max` pin_best ↔ pyl_cmp 内钉（runtime.cpp:1272/1292）——必要（循环复用 best 后窗）
- set 二元运算 po(out) ↔ dict_set 首插内钉 d（vm.cpp:571-619、methods.cpp set 族）——必要（后续多轮 dict_set 后窗；首插后 dict_set 不再钉 d）
- import/zlib/loadlib 注册族 pin ↔ dict_set rehash 窗内钉——必要（返回值后窗），rehash 窗内瞬时双重
- n_map pr ↔ list_push 扩容内钉——见 Q1 微冗余点 2，唯一"原则上可摘"的调用方侧重叠

**结论：现有双重 pin 全部处于"调用方钉承担后窗、咽喉钉承担调用窗"的分工形态，无纯冗余对**；唯 n_map 一处例外。另注意：channel.cpp:126 / PinnedCallArgs 的实参 pin **不是**冗余——pyl_call 自建根从实参复制起算，入口 stack_grow 的 emergency 窗仍需调用方 pin 覆盖。

## Q4：指针置 nullptr 后立即被赋值

全库扫描 60 处候选，分三类：

1. **防御性"先清"（必须，非死存储）**——`gc_alloc` 不清零（v0.5 教训），半建对象跨分配点必须可被 traverse：`import.cpp:107-110`、`loadlib.cpp:202-206/450-454`、`stdlib.cpp:39-42/1957-1960`、`zlib_mod.cpp:309-312`、`regex.cpp:1450-1454`、`object.cpp:160-163`(Set items)、`vm.cpp:204-207` 等。其中 `m->name = nullptr` 后紧跟 `m->name = key`（无分配隔开）的写法个别处技术上为死写，但与 `m->globals = nullptr`（**隔着 pyl_new_dict 分配、必须清**）成对出现，属统一纪律形态，**不建议拆**。
2. **正常条件赋值**（初始化为 null 后按条件填充）——channel.cpp:318/445/564、aio.cpp:580、bigint.cpp:749、vm.cpp:485/2267/2722、gc.cpp:388/735、import.cpp:470 等，无问题。
3. **pin 槽域**：`gc_unpin` 写 VAL_NONE 后同槽立即重赋值**未发现**——代码库专门备有 `rebind()`（PinGuard/Rooted/IterGuard"换值不换槽"）并在 object.cpp:637-639/methods.cpp:1096 正确使用；unpin 的 VAL_NONE 写本身是清水位记账（dead_wm）要求，非可省死写。

---

## 总裁定建议（仅供参考，不实施）

| 项 | 性质 | 建议 |
|---|---|---|
| 咽喉家族 4 缺口（strvalue/repr/getiter/iternext/ne 操作数） | 低概率高危（OOM 压力窗），与 cmp 族 L2 同型 | 值得补（各 2 行，strvalue 顺带覆盖 repr 递归位） |
| try_eq rhs 无条件钉（3 处） | 微浪费（立即数 rhs 时一槽写） | 可选一致性收敛（门控形态） |
| n_map pr / import 注册族个别 Str pin | 原则冗余、帧内批量回收 | 不值得动（收益≈0，扰动审计过的代码） |
| pylua_api.h:77-79 注释 | 文档陈旧（gc_alloc 现有 emergency） | 一行注释修正 |
| json 非 sort_keys 下标复读 | 语义边角（rehash 错位） | 记档另案 |

以上全部为只读审计产出，未改动任何代码。

---

## 实施附录（2026-11-23 同日 · 用户裁定全项实施）

用户裁定推翻"不值得动/记档另案"保守建议，全项实施：

1. **咽喉家族 4 缺口补钉**：repr.cpp:262-272(repr_impl `__repr__` 操作数)、276-293(pyl_strvalue 操作数)；object.cpp getiter `__iter__` 支线、iternext `__next__` 支线（iternext 抛错路径经 `vm.err` 根已安全，未加钉）、pyl_ne 双操作数（rhs 门控）。
2. **try_eq rhs 门控收敛**：object.cpp try_eq/try_eq_one/try_eq_inst 三处 `v_is_ptr(rhs) ? gc_pin : 0`。
3. **微冗余摘除**：runtime.cpp n_map pr；import.cpp ensure_package kname；zlib_mod.cpp kname/kcc/kerr/ver（**勘误：报告原列 348=kv 应留——ver 非驻留串构造的 gc_alloc 窗需 kv 有根，实际摘除的是 350=ver**）。
4. **json 另案收口**（stdlib.cpp json_to_yy 两分支）：k 位级先拷贝 + 值改 `dict_get` 重取（键被重入删除→跳过，dict_get 重验+restart 同型）；sort_keys 分支原键钉到发码毕（KV 增 kp 槽）、值不再滞留 C++ vector 跨后续键 `__str__` 重入——顺带根治原实现"值对象被重入删除后 kvs 悬垂"未记档窗。
5. **pylua_api.h:77-81 注释勘误**（gc_alloc 现有 emergency 路径）。

门禁：check 档（trav_check R5-R8 + ptr_hygiene）PASS；release suite 116/116（.out autocrlf 混存 14 个 LF 文件须 CRLF 归一化对拍，已知检出态非回归；155/160/276/280/298/301/316 七项须从仓库根跑）；apicheck suite 116/116；tests.exe 95/0；embed 示例门禁 OK。性能：新增钉全在实例钩子冷支线（cmp 族同型先例 +0.9% 量级），rhs 门控与 n_map 摘除为净减。

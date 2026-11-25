---
name: pyonlua-pin-unpin-audit
description: 2026-11-23 pin/unpin审计+同日全项实施(8801e30)：4缺口补钉/rhs门控/微冗余摘除/json重入收口；咽喉清单+pyl_call实参自建根机理；suite须仓库根跑+LF混存.out须tr -d '\r'归一
metadata:
  node_type: memory
  type: project
  originSessionId: sess_83b317d3-b636-4b9e-906a-7f05b18c8cdb
---

2026-11-23 应用户"只读生成报告"要求做 gc_pin/gc_unpin 全量审计（**勿重复**，报告：`.zcode/plans/audit-pin-unpin-20261123.md`）。定谳：

- **Q2 立即数**：真立即数直钉 0 处；12 处 VAL_NONE 全为占位槽模式且均有刷新写入。唯一微点：pyl_eq try_eq rhs 无条件钉（object.cpp:700/724/797），rhs 为立即数时白占槽——list_push/pyl_contains 已用 v_is_ptr 门控形态可对齐。
- **Q3 咽喉内置 pin 清单**（关键机制认知）：pyl_hash(v)/pyl_eq(双)/pyl_cmp(双)/pyl_truthy(v)/pyl_len(v)/pyl_contains(双)/dict_set(d首插+k+v rehash窗)/list_push(l+条件v扩容窗)/dict_rehash(snap)。**pyl_call 族实参入口即复制入栈自建根（vm.cpp:2596-2600），唯一例外=入口 stack_grow emergency 窗在复制之前**——这就是咽喉 pin 与调用方实参 pin 都必要的机理（调用方钉=入口窗+后窗，咽喉钉=调用窗）。dict_get/dict_del/set族无内钉。双重 pin 现场全部为"分工形态"非纯冗余，仅 n_map pr 一处原则上可摘。
- **Q1 反向发现·咽喉家族 4 缺口**（与 cmp 族 L2 同型破口，OOM 压力窗）：pyl_strvalue 操作数(repr.cpp:283，仅钉结果)/repr_impl __repr__(264)/pyl_getiter __iter__ 支线(object.cpp:2270)/pyl_iternext __next__ 支线(2392)/pyl_ne lhs+rhs(653)。**未实施，待用户裁定**。
- **Q4 nullptr 先清**：gc_alloc 不清零→半建对象"先清"是必须防御（name=nullptr 后紧跟赋值个别为死写但与 globals 成对纪律不建议拆）；unpin 后同槽立即重赋值未发现（rebind 换值不换槽已正确使用）。
- 顺带记档：json 非 sort_keys 路径 pyl_strvalue 重入后按下标复读 entries[k].v 有 rehash 错位语义边角（stdlib.cpp:1118-1131）；pylua_api.h:77-79 注释"gc_alloc 不回收"已陈旧（2026-11-22 起 gc_alloc 有 emergency 路径）。

**Why**: 审计轮全覆盖过 16 文件 279 点，结论"现有 pin 无可整段摘除"；后续若用户裁定补 4 缺口，直接按报告对照 cmp 族 L2 口径实施。
**How to apply**: 再遇"pin 是否必要/是否冗余"类问题先引本报告；pyl_call 实参自建根机理是判冗余的钥匙。关联 [[pyonlua-guard-chokepoint-plan]] [[pyonlua-antirecur-impl]]。

---

**✅ 同日实施完毕（勿重复）**：用户裁定全项实施——4 缺口补钉(strvalue/repr/getiter/iternext/ne)、try_eq rhs 门控×3、微冗余摘除(n_map pr/import kname/zlib kname·kcc·kerr·ver)、json 两分支另案收口(k 位级拷贝+dict_get 重取现值+sort_keys 原键钉到发码毕+值不再滞留 vector)、pylua_api.h 注释勘误。🔴勘误：报告原列 zlib:348(kv) 应留——ver 非驻留串构造的 gc_alloc 窗需 kv 有根（摘的是 350=ver）。门禁全绿：check 档/release+apicheck suite 116/116/tests.exe 95/0/embed OK。🔴suite 跑法定谳：须从**仓库根**跑（155/160/276/280/298/301/316 用相对路径 build/tmp 与夹具）；.out 有 14 个 LF 混存文件须 `tr -d '\r'` 归一化对拍（autocrlf 检出态，非回归）。**已提交 8801e30（luagc 分支，8 文件+185/-39，含审计报告；未推送远端）**。

另：2026-11-23 复核 compile_roots[256]（pyl.h:444）仍是现行唯一编译期挂根数组——NK_Bytes 字面量在 finish_proto 内联前仅存 FnState.k（C++ 向量 GC 不可见），登记于 codegen.cpp:323、pyl_compile 入口复位、gc_mark_roots 每轮扫（gc.cpp:528）；溢出静默退化为无保护（>256 并存 bytes 字面量裁定可接受）。

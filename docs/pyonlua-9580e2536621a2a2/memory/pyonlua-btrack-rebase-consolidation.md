---
name: pyonlua-btrack-rebase-consolidation
description: ✅2026-11-23 d61061d B轨交付：REBASE 32→0 散装纪律点收编进15函数dst同名重载 （Lua
  savestack同型）；🔴GETATTR表达式形态隐患根治（C++17右先左后=写旧块）；性能+1.4%噪声持平
metadata:
  node_type: memory
  type: project
  originSessionId: sess_998a90d0-e8ef-442e-929e-23c358e0b48f
---

B 轨改造终态（luagc 分支 d61061d，2026-11-23；承接[[pyonlua-intern-reclaim-vmunload]]三件套后的用户裁定）。

## 交付形态（用户指令：不加新函数名，直接扩展参数）

- **15 个重入族函数加 dst 同名重载**（pyl.h 重载声明+PYL_NO_SLOT+PYL_WB 宏）：arith/arith_inplace/unary（vm.cpp）、eq/ne/cmp[+cmpop 映射]/contains/truthy[+invert]/len/getattr/getitem/trygetattr/trygetitem[ok?out:None]/getiter/iternext（object.cpp）。重载体=2-4 行单点写回 `vm.co->ci->base[dst]`（**CallInfo malloc 独立恒稳，base 字段由 translate 平移**——Lua luaT_callTMres savestack/restorestack 同型）；核心体零改动（pyl_arith ~45 个 return 点的函数逐点插 WB 不可维护，重载形态是唯一工程解）。
- **VM 循环 32 处 REBASE 宏站点全退役→0**（宏保留作文档锚，零调用）：12 算术+NEG/BNOT/NOT/LEN+ISEQ/ISNE+ISLT 族 4+IN+TRYGET 双+GETTABLE/SELF+GETITER/FORITER 一行式化；GETATTR 后置域（IC 写+kind 分支）改 ci 下标写；CONCAT 循环逐项经 ci 重取。唯一残留=gc_check-continue 手工重取（vm.cpp:2190，VM_BREAK 语义族）+VM_BREAK/unwind_find 机制。
- bind_args 全下标化（fb=帧基下标），局部 Value* base 与两处 thunk 手工重取退役。

## 🔴 法证教训（GETATTR 表达式形态隐患）

- `R(i_a(inst)) = pyl_getattr(vm, obj, name)`（GETATTR kind3 慢路径，pyl_lookup_attr 返回 3 时不调 __getattr__ 留给慢路径）：**C++17 简单赋值右先左后序**下 lhs 的 `base[i_a]` 在调用（__getattr__ 用户代码可搬栈）之后经**陈旧缓存 base** 求值=写已释放旧块——静默腐坏，**POISON 不响（写非读）**。此前审计对此形态盲：Value\* 派生点 grep 抓不到（base 是循环缓存非局部派生），触发需"IC miss+__getattr__ 存在+其函数体扩栈"三条件叠加故从未显影。
- **How：审计栈搬移隐患必须加查表达式形态 `R(a) = f(...)` / `lhs[i] = 调用(...)`——凡调用可重入且 lhs 含 base/R 的都算站点**；根治=dst 重载（写回收进被调函数）。

## 验收与性能

- suite 113/113×3+**POISON**+stress+apicheck+tests95+235 默认 8/8+放大器 4/4。
- 性能 A/B 同批交错 8×2（arith/dunder/getattr/getitem/str%/迭代混合负载）：pre 1415ms vs bt 1435ms=**+1.4%，配对差正负参半，批次噪声带内持平**（pre 自身散布 86ms）。

## 后续接口

- shrinkstack 全量启用（含运行中协程）的 REBASE 前置已满足；限悬挂协程路径本就不需要它。
- 新增重入型 OP 纪律（vm.cpp 循环契约注释已记）：被调函数加 dst 重载，OP 体不持跨调用指针。

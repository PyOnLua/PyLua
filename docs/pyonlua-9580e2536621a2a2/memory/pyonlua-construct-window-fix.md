---
name: pyonlua-construct-window-fix
description: ✅2026-11-23 悬垂审计修复轮：P1 构造窗双pin族+P2
  StrBuf登记补全+OOM窗+三单项；🔴sed批量登记的多路径return陷阱（regex bytes分支曾致suite崩）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_16d81993-ff96-4b44-b6c4-4f3541952450
---

✅2026-11-23 交付（静态审计报告获批修复，未提交由用户验收）。详见 [[pyonlua-audit-20261122-full]] 之后的本轮新发现。

**P1 构造窗族（常态可触发 UAF，stress+poison 实证 6 例后全修）**：根因=`pyl_hash/pyl_eq/pyl_strvalue` 对实例键/元素重入用户 `__hash__/__eq__/__str__` → 重入内 gc_check 位触发 GC → 仅存 C++ 局部的新鲜 GC 对象（目标容器/fresh T_ITER）无根即被扫。修法=**fresh 容器 + fresh 迭代器 + 当前元素三 pin**（pyl_contains 先例推广；元素 pin 槽逐迭代刷新）。位点：PK_SET/PK_DICT 构造器、pyl_arith set 四运算 out、m_dict_copy/m_set_copy/set_copy_of、set_absorb、m_set_intersection（含 pacc 换根技巧：`vm.co->stack[pacc]=v_ptrv(na)` 后再换指针）、difference/update 族 drop/add 临时 List、coerce_setarg 改 `uint32_t* pin_out` 出参签名（9 调用点全随附 pin）、m_str_join/m_dict_update/m_file_writelines 的 it+out。🔴coerce 产物必须**先 pin 再 absorb**（absorb 内 unpin 后到外层 pin 之间 gc_pin 自身可 emergency-GC）。

**裁定：dict/set 字面量安全**——codegen 产 `NEWDICT/NEWSET n=0`+逐元素单发 op（寄存器有根）；vm.cpp NEWDICT n>0 循环形态为 crafted-.plc 专用死代码，已顺手加固（操作数经恒稳 ci 重取+pin）。

**OP 体内 pin 的 B 轨配套（易漏！）**：gc_pin 可 stack_grow 搬栈——NEWLIST/CLOSURE 的 n>0 分支内 R()/base 全部改 `ci->base[...]`（CallInfo 节点 malloc 恒稳、translate 原地更新其 base），n==0 热路径零开销跳过。

**P2 StrBuf 登记补全**：pyl_sb_register 从 8 处扩至全仓 ~30 处（repr 8/methods 12/strconv 2/runtime 3/stdlib 3/bigint 2/regex 2/object slice 1）；codec.cpp 维持原"raise 前 free_buf"纪律未动。🔴**sed 批量登记陷阱（本轮实踩）**：`return [v_ptrv(]sb.finish(...)[)]` 机械替换只覆盖单出口——**多路径出口漏摘登记=死栈帧滞留 active_sbs，后续任意 longjmp 的 cleanup 对其 free_buf=SEGV**（regex.cpp rn_sub/rn_escape 的 bytes 分支先 free_buf 再 return 曾致 suite 246 秒崩、零 PASS 输出——stdout 全缓冲丢失进度，逐文件直跑才定位）。全类出口：finish 单发/finish 多发(splitlines)/free_buf+return 三形态（m_file_read bytes+enc 两分支）。改后必跑"register→unregister 窗口内裸 return"awk 扫描。

**OOM 构造窗（emergency-GC 打破 v0.13'gc_alloc 从不回收'勘误前提）**：NEWLIST push 环/CLOSURE find_open_upval 环/precall 生成器 la/pyl_make_module_fn/四个入口函数 p+env/import q 重锚/ClassBinder args/reg_on/def_readonly/roots()/env() 全部补 pin。rd_choice 补 sample 同款 pin。

**三单项**：channel thread_body pcall 产物 out pin（__str__ 重入窗）；repr.cpp 两处 pyl_call 产物 pin（__repr__ 返回实例形态）；prot_call 加 n>3 上界防御（返 RuntimeError）。

**遗留未修（显式裁定）**：GETGLOBAL 命中路径陈旧 base 写（病态三条件叠加，热点不动）；slice_container offs/advs OOM 泄漏（一次性小缓冲）；codec 13 处维持手工纪律。

**验证**：审计探针 8 个 stress+poison 全绿（修复前 6 例实锤）；suite 115/115 ×2+stress+poison+apicheck 档；tests 95/95；嵌入门禁全过。探针存 build/tmp_audit/。无 gdb 环境——崩溃定位靠"逐文件直跑二分"（suite 重定向时 stdout 全缓冲，崩溃丢进度）。

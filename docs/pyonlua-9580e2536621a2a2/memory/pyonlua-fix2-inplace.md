---
name: pyonlua-fix2-inplace
description: ✅#2
  原位增强赋值交付(2026-11-21修复轮4,偏差详解十项全清)：k位复用零格式变更；xor快照重建/bytearray+=仅concat/自吸收物化三坑；效率大容器白赚O(n)→O(1)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

**偏差详解 #2 原位增强赋值交付**（2026-11-21 修复轮 4）——**偏差详解十项全清**（1-10 全部交付）。

**形态**：算术指令复用 **iABC 空闲 k 位（bit15）**（此前 vm/codegen 零使用；iABx/iAsBx 的 Bx 含 bit15 但编码域不交叉）——k=1 = 原位语义，**零指令集/`.plc` 格式变更**（旧产物 k=0 = 旧行为，前向兼容）。`mk_iABCk`（pyl.h）+ codegen gen_augassign 三类目标（名字/属性/下标）emit 加 k=1 + `pyl_arith_inplace`（vm.cpp，12 条算术 handler `i_k(inst) ? inplace : arith` 分派）。

**语义**：内建 tag 直派原位（list `+=`/`*=`、set `|=&=-=^=`、dict `|=`、bytearray `+=`）返回 self；instance **12 个 `__iXxx__` dunder 优先**（返回值即新绑定，pin 三件套跨 pyl_call）；数值/str/bytes/tuple 回落 `pyl_arith` 重绑。**效率**：数值路径仅多一次 tag 判断；大容器 `list += x` O(n) 拷贝→O(1) 摊还（10 万元素×100 次=0.001s 实测）。显式 `l.__iadd__(x)` 属性访问不提供（记档）。

**🔴 三实现坑（对拍揪出）**：
1. **set `^=` 对称差须快照重建**：原"本集 in-参数则删 + 补参数独有"——补入轮把**已删项从参数集又拉回**（{1}^{1,7} 产 {1,7}）；正解=基于原态两轮收集（keep/add）→ 清空 → 灌回。
2. **bytearray `+=` 是 concat 语义仅收 bytes 族**（CPython `ba += [65]` TypeError——int 迭代是 extend 方法行为，非运算符）——首版收 int 迭代成超集。
3. **list `+=` 自吸收须物化**（l += l 直迭代 push 扩容悬挂/越读新元素成环）——临时 List 吸收（pin 纪律）。

**测试坑**：字面目标 `[1] += 5` 双端 SyntaxError（suite 不可用，换运行期 TypeError）；pylua `type()` 无三参形态（动态建类用例换 class 语句）。CPython `dict |=` 收 mapping+pairs 双形态。

**验收**：suite 84/84（285_inplace CPython 逐字节对拍）×常态+stress + 单测 147 + ext + doc_audit。偏差详解 10/10 终态，仓库无已知语义偏差遗留（剩档均为"记档不做/裁剪"项）。

相关：[[pyonlua-fix-round2-async-small]]、[[pyonlua-fix5-unicodecase]]、[[pyonlua-doc-audit-202611]]。

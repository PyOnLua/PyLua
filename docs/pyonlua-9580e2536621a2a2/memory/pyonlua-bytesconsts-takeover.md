---
name: pyonlua-bytesconsts-takeover
description: ✅2026-11-22接手收官：bytes_consts改固定数组compile_roots挂根(其dict去重方案实测放大33%→90%)；A+B工作fsck找回3way完整回并；其"启动崩"=坏字符串探针；ChainMap还原del形态；🔴307
  cmp_to_key毒压=新独立成员待查
metadata:
  node_type: memory
  type: project
  originSessionId: sess_1b1898a2-c0c2-4c75-9c17-01b22565b2d7
---

# bytes_consts 接手收官（2026-11-22，接"借鉴轮A+B"会话，提交 a1a0434）

✅ 已交付。验收：**109/109×（常态+stress）** + tests 156/0 + poison×stress×10=108/109（唯 307）。

**三步定案**：①其"启动崩"=**坏字符串探针残件**（fprintf 内嵌真换行→编译错，非运行崩）；②其 dict 去重根表方案**实测放大触发率**（无修复~33%→dict 版~90%——dict_get/set/pin 的分配活动重塑窗口地形，机制即放大器）；③终态=**固定数组挂根**：`VM.compile_roots[256]` + NK_Bytes 零分配 push + gc_mark_roots mark（pyl.h:420 区/codegen NK_Bytes/gc.cpp:434 区/runtime.cpp init），溢出退化无保护。

**compile_roots 溢出语义精化+现状核验（2026-11-22 三件套后 Q&A）**：数组仍在位未被动过（五点位=pyl.h:440/codegen.cpp:323 填装/2795+2846 每次编译复位/runtime.cpp:1561 init/gc.cpp:461 根扫）。**>256 = 静默跳过**（`if (n<256)` 守卫，无报错无断言）：常量照常进 FnState.k→Proto.k[]，编译产物零影响；丢失的只是显式根，且失根窗口（freeze-- 之后→调用方挂根之前）在 native 路径内**无 gc_check 安全点→GC 实际不可达**——是深度防御的开窗非活漏洞。阈值语义=**单次编译并存** bytes 常量上限（154c6a1 每次编译复位后），踩满形态=单文件 256+ 个不同 b'...' 字面量的病态场景。

**根因结构**（已核验）：NK_Bytes 的 `pyl_new_bytes` 产物在 finish_proto 前仅存 `FnState.k`（C++ vector 无根）→ 窗口内被收→OP_LOADK 读复用内存（b''→str）。字符串经 lexer 驻留免疫；bytes 唯一载体。ChainMap 的 pop() 绕行撤除、还原自然 del 形态（235 套件内过）。

**🔴 复现性诚实记档**：确定性红只在"其引擎+dict 版修复"组合实证；最终引擎无修复孤立 8/8 过——compile_roots 定位为**结构正确+零成本加固**，勿再宣称确定性复现。

**2026-11-23 复核+扩容评估（未实施，等用户拍板）**：数组仍现役（登记 codegen.cpp:323 / pyl_compile 入口复位 / gc.cpp:528-529 根扫；.plc 反序列化路径不走 compile_roots，另有挂根）。**扩到 1024 定谳：浪费极小**——唯一真实代价=每 VM +6KB 常驻（Value 8B×768，VM 按 universe 一份，100 VM 亦仅 +600KB）；GC 根扫按 `compile_roots_n` 已用数不按容量、登记仍一次比较、每次编译只复位计数器 O(1) 从不清数组——**零循环成本**。若实施：提为 `constexpr COMPILE_ROOTS_CAP = 1024` 单一来源（现 256 硬编码三处=pyl.h:443-444 数组+注释 / codegen.cpp:323 上限 / codegen.cpp:2858 注释）；VM struct 在 pyl.h → 必删二进制全清重建+embed-kit 再生。

**🔴 硬教训**：
1. **`git checkout <commit> -- src/` 会覆盖并发会话未提交改动**（本轮回丢其引擎）——找回路径=`git fsck --unreachable` 定位 dropped stash 提交 → `git diff <现基> <stash提交> -- src/ | git apply --3way`。
2. **stash 基与 HEAD 不同源时 `stash apply` 静默不应用 tracked 改动**（其 stash 基=06f448c 旧线，apply 零冲突也零效果）——必须 diff-3way 手动回并。
3. 分配形状敏感类 bug 的"修复"验证必须含**修复自身引入的分配活动**评估（dict 版反例）。
4. 文档头部插入同型失误第三次（吞下节标题）——new_string 必须带回 old_string 中的节标题。

**🔴 新独立成员（待独立法证轮）**：307_contextlib_functools 毒压下 `functools.cmp_to_key` 比较器路径 TypeError（'<' not supported between 'object' and 'object'），3/3 双态 A/B 与 compile_roots 无关；常态/纯 stress 过。其 B 轮代码引入、其门禁无 poison 档故未显。

**Why:** 接手并发会话中断点；dict 方案方向错误需换零分配设计才能收敛。
**How to apply:** 编译器新常量种类（未来 bytes 外的堆常量）一律 compile_roots 同款挂根；多会话共享树先提交再 checkout。关联 [[pyonlua-borrow-round-ab]]（其执行态，已消费）、[[pyonlua-tier1-emergency-apicheck]]、[[pyonlua-294-poison-fix]]。

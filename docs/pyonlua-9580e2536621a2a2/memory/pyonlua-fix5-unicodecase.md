---
name: pyonlua-fix5-unicodecase
description: ✅#5 str Unicode大小写交付(2026-11-21修复轮3)：码表路线31.5KB
  vendored；语义陷阱全记录(full mapping/capitalize=titlecase/swapcase Lt保持/final
  sigma上下文/istitle从未注册)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a034dde2-b2c2-4a7a-9722-ff6327306ca5
---

**偏差详解 #5 str Unicode 大小写交付**（2026-11-21 修复轮 3，用户解禁）：

**形态**：`tools/gen_case_tables.py`（CPython 枚举 0..0x2FFFF 产 `src/core/case_tables.inc` ~31.5KB vendored——codec_tables 同型先例）+ `src/core/unicase.cpp`（二分查询：区间 delta 段/例外对/full 映射/四判定段，**匿名 struct 数组须模板化查询函数**）+ pyl.h 声明 + methods.cpp 码点级改造（case_put/str_map_case/StrBuf 拼接、utf8 解码编码本地副本）。

**🔴 五个语义陷阱（对拍逐个揪出，勿再踩）**：
1. **full case mapping**：CPython str.upper/lower 非 simple 映射——'ß'.upper()='SS'（多字符展开）须 full 表优先于单点
2. **capitalize 首字符用 titlecase 非 upper**（'ǆa'.capitalize()='ǅa'、'ﬁx'='Fix'）
3. **swapcase 对 Lt 字符（ǅ 0x1C5）保持原样**（非 cased 取反）
4. **final sigma 上下文规则**：lower('ΩΛΟΣ')='ωλος'（词尾 Σ→ς）——判定=前有 cased 且后无 cased，**后向扫描遇非 cased 非 ignorable 即停**（不能越过空格直扫到尾）；ignorable 近似 0x300-0x36F 组合区（偏门记档）；该规则须覆盖 **lower/title 词内/capitalize 余部/swapcase 四个调用点**（抽 case_put_lower_ctx 统一——首版只放 str_map_case 里，title/capitalize/swapcase 各自循环绕过）
5. **istitle 此前从未注册**（连 ASCII 版都没有）——顺带落地

**排障法**：控制台目测不可信（cp936 显示 UTF-8 为乱码/问号）——一律 CPython 对拍 diff；单码点法证（`[ord(c) for c in ...]`）区分"表错"vs"语义遗漏"。

**遗留记档**：isdigit/isalpha/isalnum/isspace 维持 ASCII（Unicode 数值/字母判定不做）；final sigma 的 ignorable 为近似组合区；覆盖 0..0x2FFFF（有 case 最大码点 Adlam 0x1E943 < 封顶，生成脚本断言）。

**验收**：suite 83/83（284_unicodecase CPython 逐字节对拍）×常态+stress + 单测 147 + ext + doc_audit。偏差详解 10 项终态：**9 摘牌，仅剩 #2 原位增强赋值（独立轮）**。

相关：[[pyonlua-fix-round2-async-small]]（修复轮 2）、[[pyonlua-doc-audit-202611]]。

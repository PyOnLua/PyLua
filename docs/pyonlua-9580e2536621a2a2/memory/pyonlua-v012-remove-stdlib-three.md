---
name: pyonlua-v012-remove-stdlib-three
description: ✅已交付(2026-11-21)：csv/toml/hashutil三模块移除——纯删法prelude删645行+三注册行/155/160删段保文件/gc_bug_repro改写纯语言负载；suite 72/72全矩阵绿
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

移除 csv/toml/hashutil 三模块（2026-11-21 二次呈报后**已实施交付**）：

**删除**：
- prelude.cpp 删三源区段（CSV/TOML/HASHUTIL_SRC，行号在注解轮/IO 轮后已漂移——按 `static const char* X_SRC = R"PYL(` 锚重定位）+ rt_run_script_modules 三行注册；删后 prelude 3258→2614 行。
- stdlib.cpp 三处过时注释清字样（grep 计数归零确认）。
- **🔴行级删除纪律**：python 行数组 `del lines[a:b]` 前必须 assert 两端锚内容（漂移后旧行号失效）；删除区段尾空行边界一并核实。

**测试处置**：
- **155_diag/160_stdlib 删段保文件**（os/os.path/datetime 段保留）；155.out 手动截 os 段 5 行；160.out **用改后的 pylua 重生成**（24 行）——混合用例两种 .out 同步法（手截/重生成）均实证。
- **gc_bug_repro.pyl 改写为纯语言负载**（原 toml+csv 组合已不可用）：嵌套容器+str 拼接+生成器混合（gen→build 400×30 轮→consume），文件头注释更新来历——**GC 回归资产保留**，stress 百次循环协议连续性不断。
- **160 头注释/imports 同步清三词**（os.makedirs 不存在，逐层 os.mkdir）。

**文档**：README 清单行/已知缺陷行（toml+csv GC 组合）删+v0.4 变更行加移除注；语言规范三 bullet+清单行删；使用说明模块表行+v0.4 段删；实施报告/已知问题历史行**加"已于 v0.12 移除"注不改写历史**。

**验收**：build OK + suite 72/72（缩段后仍过）×常规+guard×stress、147 单测、stress 10/10、gc_bug_repro 100×零崩、三连 `import csv/toml/hashutil`→ImportError 确认。

**Why:** v0.4 遗留纯计算件瘦身（用户裁定）；GC 已修后 toml+csv 组合触发场景不复存在。
**How to apply:** 勿再引用三模块（prelude/文档/示例已零残留）；gc_bug_repro 现为纯语言负载形态。相关：[[pyonlua-v04-diag-match-stdlib]]（交付史）、[[pyonlua-gc-stack-holes]]（原触发 bug 已修）。

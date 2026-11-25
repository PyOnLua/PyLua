---
name: pyonlua-v012-remove-csv-toml-hashutil
description: v0.12 移除 csv/toml/hashutil
  三脚本模块（纯删法零依赖）；155/160删段保文件；gc_bug_repro改写纯语言负载保验证协议；勿再列为待办
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 移除 csv/toml/hashutil 三模块（2026-11-21，用户裁定；勘察确认**零代码级依赖**——全仓无 import、无 native 残留、CLI/examples 零命中，纯删法）：

- **prelude.cpp**：三 SRC 区段（CSV/TOML/HASHUTIL，~640 行）+ `rt_run_script_modules` 三行注册整体删除；stdlib.cpp 三处过时注释清理。
- **测试删段保文件**：155_diag（toml/hashutil/csv 段删，os 段留——.out 5 行）、160_stdlib（同理，.out 24 行重生成）；编号不释放。
- **🔴 gc_bug_repro.pyl 改写**（非删）：原为 toml+csv 组合触发的 GC 压力脚本（v0.9 T_LIST 悬挂定因用例）——改写为等强度纯语言负载（嵌套容器+str 拼接+生成器混合），**验证协议连续性保留**（stress 百次循环口径不变）。
- 文档：README/语言规范/使用说明活文档删行；实施报告/已知问题历史文档加"已于 v0.12 移除"注（不改写历史记录）。
- 验收：suite 72/72×常规+guard×stress、147 单测、stress 10/10、import 三连 ImportError、gc_bug_repro 100× 零崩。改动已由用户提交（6ca0975/dcce83d 一带）。

**Why:** 三模块为 v0.4 早期纯计算占位，使用面窄且维护 footprint 不值。
**How to apply:** **勿再列待办**；backlog 记忆中"标准库小件（csv reader/writer、hashutil…）"一条已随本轮作废；GC 验证协议引用 gc_bug_repro 时注意其负载已非 toml+csv 形态。相关：[[pyonlua-v010-bytes-datetime-gc]]（gc_bug_repro 之源）、[[pyonlua-backlog-difficulty]]（待办清单——标准库小件项作废）。**✅2026-11-24 本文 csv 部分被取代**：用户指令解禁重做，`_csv` 内置原生内核 + csv.pyl 前端全量交付（见 [[pyonlua-csv-round]]）；toml/hashutil 维持移除终态。

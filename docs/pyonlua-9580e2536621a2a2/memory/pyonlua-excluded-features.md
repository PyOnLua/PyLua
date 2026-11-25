---
name: pyonlua-excluded-features
description: 用户永久排除清单：repeat-until与break n永不再推荐/不实施（2026-11-21裁定）
metadata:
  node_type: memory
  type: feedback
  originSessionId: sess_b2edfe1f-60a7-46d7-b35e-794d48762e60
---

# PyOnLua 永久排除功能清单（2026-11-21 用户裁定）

**repeat-until、break n（带层级跳出）**：用户明示"不实现 repeat-until，break n，以后也不在推荐"。

**Why:** 用户在功能移植推荐轮（2026-11-21）主动排除，非成本原因，属产品方向裁定。

**How to apply:** 今后任何功能推荐、待办清单、规划中**不再出现这两项**；[[pyonlua-break-n-plan]]（break n 勘察+设计稿）与 [[pyonlua-lua-syntax-candidates]] 中 repeat-until 条目一并作废——269 手冻位可释放。此前已裁定的其他排除项（metaclass、`__del__` 复活、`sys._getframe`、GIL/threading 兼容层、UTF-32 内部表示、增量清扫分片、csv/toml/hashutil/pickle 同族）继续维持，勿在任何推荐中重提。

**范围修订（2026-11-24）**："UTF-32"排除项**仅指 str 内部改 UTF-32 存储**——用户同日指令交付并立独立类型 `u32str`（见 [[pyonlua-u32str-round]]），docs/标准库说明.md §5 已同步改写；"str 内部恒 UTF-8"不变式不变。**csv 条目移除（2026-11-24）**：用户指令解禁重做并全量交付（`_csv` native + csv.pyl，见 [[pyonlua-csv-round]]）——csv 不再属排除项；toml/hashutil/pickle 维持。

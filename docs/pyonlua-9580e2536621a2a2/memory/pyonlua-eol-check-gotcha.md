---
name: pyonlua-eol-check-gotcha
description: 本仓工作副本 LF/CRLF 混存清单 + 🔴Git Bash 的 grep $'\r$' 数 CRLF 不可靠（对纯 LF
  文件也满额），验证行尾须用 python 字节计数
metadata:
  node_type: memory
  type: reference
  originSessionId: sess_959dae6e-8202-49fd-b1f8-4badf88e62fd
---

PyOnLua 仓库工作副本行尾**混存**（core.autocrlf=true，入库统一 LF）。2026-11-23 实测：
- CRLF：`src/runtime/prelude.cpp`、`build.sh`、`tools/embed_stdlib.py`、`docs/嵌入指南.md`、`docs/语言规范.md`、`docs/已知问题.md`
- LF：`README.md`、`docs/使用说明.md`、`docs/标准库说明.md`、`技术方案.md`
（其余文件未逐一统计。）Edit 工具逐文件保留原行尾，不会引入混合行尾。

🔴 **检查陷阱**：Git Bash 下 `grep -c $'\r$' file` 对纯 LF 文件也返回总行数（实证：README.md 被误报 116/116 CRLF，python 字节计数实为 CRLF=0）。验证行尾一律用 python：比较 `d.count(b"\r\n")` 与 `d.count(b"\n")`。

`git diff` 对 LF 文件报 `LF will be replaced by CRLF the next time Git touches it` = autocrlf 下的既有无害提示，不代表行尾被改坏。

**How to apply:** 改文件后核对行尾用 python 字节计数，别信 grep；发现"lines == crlf"满额读数先怀疑量具。

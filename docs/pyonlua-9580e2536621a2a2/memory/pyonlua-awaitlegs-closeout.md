---
name: pyonlua-awaitlegs-closeout
description: await_regs 红灯收尾闭环已交付（suite 247 + strtab 单测）；246 号让给并发会话 re bytes 轮
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

"await 寄存器泄漏"存量红灯（tests/await_regs_bug_repro.pyl）收尾闭环于 2026-11-20 交付：根因早已定因为 strtab_grow 扩容掩码（v0.10 修，非寄存器位宽——指令 A/B/C 均 8-bit），本次补齐防复活：`tests/suite/247_await_regs.pyl`（20 局部+双 await+嵌套协程全量读回，.out CPython 对拍）+ `test_strtab_grow()` 单测（跨 1024→4096 扩容断言 Str* 指针身份与 strtab_used 计数，直接锁死根因）+ 使用说明.md/复现脚本头注释两处口径同步。验证：suite 43/43、单测 126/0。

**跨会话协调**：suite 编号 246 已被并发会话的 `246_re_bytes_baslice.pyl/.out`（re bytes 切片轮，git 未跟踪）占用，await_regs 测试让号 247。后续新增 suite 测试前先 `ls tests/suite` 查最新号，避免撞号。**后记**：主会话随后也起了 `247_subprocess.pyl`（os.system/subprocess 轮）——同号不同名共存无文件冲突，套件终态 44/44；编号查重须看完整文件名而非数字前缀。相关：[[pyonlua-v010-threads]]（懒加载规避已非必需的出处）、[[pyonlua-v010-bytes-datetime-gc]]（subprocess 轮交付）。

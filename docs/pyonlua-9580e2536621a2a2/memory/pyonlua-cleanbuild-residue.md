---
name: pyonlua-cleanbuild-residue
description: 2026-11-21重验证轮：干净重建暴露两处残留依赖(yyjson提取错位/build/tmp)+asyncio_host_demo泵判据修复；全绿基线95/95+154/0+5门禁
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b2edfe1f-60a7-46d7-b35e-794d48762e60
---

# 干净重建残留陷阱 + 审计轮回归修复（2026-11-21 验证轮）

背景：并发会话提交 813a474「代码审核」（39 项四批，pyl.h +4 行 ABI 变更）后用户令重新验证。`rm -rf build` 全清重建暴露**两处历史残留依赖**（此前所有构建都在消费残留物，从未真正从源头构建成功过）：

1. 🔴 **yyjson 提取错位（build.sh 存量 bug，05fdb08 引入）**：`tar xzf ... --strip-components=1 yyjson-0.13.0/src/yyjson.c` 落点 `build/yyjson/src/src/`，而编译线取 `build/yyjson/src/yyjson.c`——两行从 v0.5.1 起就不一致，历次构建实消费更早批次的残留文件。**终态（用户裁定）：废除 tarball 形态，`third_party/yyjson/yyjson.c|h` 两文件直接检入为唯一事实源（miniz 同型，文件级 SHA256 锁定，tarball 移除出仓）**——见 [[pyonlua-v051-yyjson]]。教训：vendored 提取线从未被干净环境验证过；换机器/新克隆即炸。
2. 🔴 **suite 155/160 依赖 `build/tmp/` 残留**：脚本 `os.mkdir('build/tmp/_e1')` 非递归（os.makedirs 无），父目录缺失走错分支致 2 败。build.sh 的 mkdir 行补 `build/tmp` 根治。

**asyncio_host_demo 回归修复**：审计轮在 `_run_once` 空转分支新加死锁 `RuntimeError('Event loop is empty')`（对纯内部事件源正确），但 demo 的 `_pump` 空转判据 `len(loop._ready)==0` 漏算 `_ri` 已消费游标——真空转帧误送 `_run_once` 撞检测 → 无保护 `call` 通道 abort。修为 `len(loop._ready)==loop._ri`。🔴 **嵌入契约细节：宿主注入型事件模型（指南 §3 形态 2）的空转判定必须游标感知**——`_ready` 是环形消费表，`len` 含已消费残留。

**Why:** 干净环境≠增量环境；"一直能构建"可能只是"一直有残留"。

**How to apply:** ①重大轮次交付前跑一次 `rm -rf build && ./build.sh` 全清门禁；②审计/并发轮合流后先 `git log` 对账再验证（本轮 95/95 基线与审计记忆吻合，确认无真回归）；③suite .out 对拍失败先查环境依赖（临时目录/时间/编码）再疑代码。全绿基线（813a474+本三修）：suite 95/95、tests 154/0、示例门禁 5/5。

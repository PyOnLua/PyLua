---
name: pyonlua-v011-encio
description: v0.11 编码IO七点位交付/open+File enc字段/async+kw存量红灯发现/sock_accept-in-task限制
metadata:
  node_type: memory
  type: project
  originSessionId: sess_0537bc54-99bd-42d6-97f0-b517128a484b
---

PyOnLua v0.11 编码 IO 全链路交付（2026-11-20，suite 48/48 + 单测 148/148）：open(encoding/errors)、subprocess encoding/errors、CLI --source-encoding、bytes/str 构造器 encoding 形态、json.loads(bytes) BOM 嗅探、codecs 薄模块（脚本库）、asyncio streams（StreamReader/Writer + open_stream）——全部挂 pyl_codec 底座。

**关键契约**：
- File 结构加 enc/errs 字段（GC mark T_FILE 挂根补 case）；'b'+encoding 组合报错；GBK 族行读安全（trail 域无 0x0A）、utf-16/32 禁行读（readline 抛 ValueError）；utf-16/32 写每次带 BOM（文档化差异）
- 连带修存量：for-line-in-f 迭代原走 str-only file_readline（binary 下与 read 不一致），统一 file_readline_value
- codecs.CodeInfo.encode/decode 返回 (结果, 消耗量) 元组（CPython 无状态编码器协议——对拍暴露）
- codecs 模块内 def open 遮蔽全局：先 `_open = open` 捕获（GLOBAL 回退 builtins 时机）
- bytes 族无 join/find 方法：streams 用 extend/in/切片循环替代

**🔴 存量红灯（本轮发现待专项）**：**async 函数关键字实参静默丢弃**（`await a2(1,y=2)` y=2 不达落默认参；普通函数 kw 正常；HEAD v0.10 自带，suite 未覆盖）——repro tests/async_kw_bug_repro.pyl，疑向 CALL kw 段对 PF_GENERATOR 帧参数区。**规避：async 一律位置实参**。另 **sock_accept 在 task 内不恢复**（235 仅覆盖 main-accept 形态）——accept 留 main 协程。streams 测试用 async+kw 会假死（readline 无数据 + task 不跑），表现为超时挂起非崩溃。

**.out 生成**：CPython `-X utf8 -I`（-I 忽略 PYTHONIOENCODING 坑的延续）；suite 编号 251（249 codecs/250 pickle 已占）。相关：[[pyonlua-v011-codecs]]（底座）、[[pyonlua-awaitlegs-closeout]]（查号纪律）。

---
name: pyonlua-base64-round
description: base64 混合层交付轮（__base64 内核 + base64.pyl 前端）——已完成勿重复，含 CPython
  对拍语义定谳与脚本层 bytes 方法面约束
metadata:
  node_type: memory
  type: project
  originSessionId: sess_1b9c6f80-febb-48ad-a3d4-9f27c207dc36
---

✅2026-11-24 全量交付勿重复：`src/runtime/base64_mod.cpp`（`__base64` 私有内核，10 函数仅位置参 kw 显式拒绝）+ `stdlib/base64.pyl` 前端（20 公共函数：altchars/validate/urlsafe/map01/adobe/wrapcol/pad/旧式文件接口粘合）+ embed LAZY 单处登记 + pyl.h/runtime.cpp 挂接；套件 326（CPython 3.12 逐字节对拍）。门禁：suite 126/126 常态+stress + check 两件套 + 单测 112/112 + embed 含真内嵌路径（藏 build/Lib 后 import 走 LAZY 内嵌表）。分层裁定 = `__decimal` 同型（用户裁定：核心 C++/非核心内置脚本）。

🔴 语义定谳（勿重查）：
- b64decode lenient：垃圾静默剥离；'=' 于 quad 位 2/3 补满即收尾（剩余忽略）、位 0/1 跳过；结束残留 quad_pos==1 报字符数、2/3 报 "Incorrect padding"（非 "Invalid padding"）；strict 五类专用消息（前导/多余/尾部数据/垃圾/不连续填充）
- **b16decode 无 casefold 仅收大写**（CPython 3.12 有 `[^0-9A-F]` 正则校验——首版误按 unhexlify 双收，对拍抓获修正）
- a85 wrapcol 末块追加空块**仅 adobe 且 `len(末块)+2>wrapcol`**（凭记忆写错过一次，fetch 源码定谳）；a85 pad=True 解码端不感知（roundtrip 须断言 `d + b'\0'*(-len%4)`）
- b32 padchars∈{0,1,3,4,6}；map01 `'0'→O/'1'→指定`；b85 解码 '~' 自动补齐

🔴 工程教训：
- 脚本层 bytes 方法面窄（仅 decode/hex/find 族/fromhex，**无 join/replace/upper/startswith**）——粘合用切片比较（`b[-2:]==b'~>'`）、`bytearray +=`、`b'\0'*n`
- R12 置空纪律：局部裸指针声明即 `= nullptr`（check 档抓 12 处）
- Windows 下 pylua stdout 重定向为 CRLF——手工 diff 对拍须两侧 `tr -d '\r'`（suite runner 内部自归一不受影响）
- 版本报告 3.12.16 由用户 2026-11-24 落地（推翻 3.10.0 旧裁定，代码+文档已同步）

相关：[[pyonlua-v012-sys-attrs]]（版本口径已改 3.12.16）、[[pyonlua-v015-stdlib-files]]（stdlib 文件化/LAZY 机制）

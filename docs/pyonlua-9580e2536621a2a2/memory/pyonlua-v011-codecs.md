---
name: pyonlua-v011-codecs
description: v0.11 多编码交付：三段路线裁定/GB18030混合进制坑/str \x转义修正/-X utf8 生成坑
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3107f3d2-4bbd-43a3-bfd9-92567276b38f
---

PyOnLua v0.11 内置多编码 encode/decode 交付（2026-11-20，suite 46/46 + 单测 144/144）。

**路线裁定（用户）**：平台支持全集→系统 API（Win=MultiByteToWideChar、POSIX=iconv 任意名透传）；不支持（Android biconv、glibc 静态）→ 内置四表兜底（iconv_open 失败运行期回退）；utf-8/16/32 全变体与 ascii/latin-1 恒手写。**GB18030 恒走内置表**——Win CP 54936 的 WC2MB 对增补平面四字节支持不全（'😀'.encode 实测报错），内置表与 CPython 同源故对拍逐字节一致。码表 `tools/gen_codec_tables.py`（CPython 枚举生成）→ `codec_tables.inc` ~415KB（GB18030 四字节实际仅 608 不规则+76 线性段，远小于预估 2.6 万）。

**核心教训**：
- **GB18030 四字节是混合进制**：b/d 为 0x30-0x39 十进制位、a/c 为 0x81-0xFE 的 126 进制位，序号权重 d/c/b/a=1/10/1260/12600；**码点线性对应序号而非 b4 整数值**（曾用 b4_lo+delta 整数加减，增补平面全错）。生成器 b4_next 的 tuple/bytes 类型不匹配曾致线性段全提不出（17MB 表）
- **str `'\xNN'` 转义曾直塞字节**（破坏 str 恒合法 UTF-8 不变量）；修为码点 U+00NN UTF-8 编码，bytes 字面量 b'\xNN' 维持直塞——lexer `lex_string` 加 byts 参数语境分流
- **`python -I` 忽略 PYTHONIOENCODING**：生成 .out 期望必须 `python -X utf8`（否则 stdout 走 cp936 污染期望文件）
- Win `IsDBCSLeadByteEx` 不识 GB18030 四字节序列（只判 DBCS）——win_decode 需对 cp 54936 手工判四字节（后 GB18030 改恒表，该分支仅历史）

**契约**：ExcKind 尾插 EXC_LOOKUP/EXC_UNICODE_ENC/DEC（.plc 兼容）；prelude `UnicodeError(ValueError)` 系；探针 `pyl_codec_tbl_dec/enc` 恒走表（单测锁兜底路径）；errors 三态自实现（勿依赖 glibc //IGNORE）。Win 'shift-jis'=cp932、'big5'≈cp950 与 CPython 自表有边缘差（套件选标准常用字符避开）。相关：[[pyonlua-v010-bytes-datetime-gc]]（v0.10 仅 utf-8 的起点）、[[pyonlua-awaitlegs-closeout]]（同轮 suite 查号协调）。

**str↔bytes 互转全景（2026-11-20 盘点）**：可指定编码的入口**仅** `str.encode` / `bytes.decode` / `bytearray.decode` 三件套（同一 pyl_codec 底座，encoding/errors 位置+kw 双通道）。恒 UTF-8 不带编码参数的口子两个：① `bytes(str)`/`bytearray(str)` 构造器直译（CPython 差异已记录）；② **`open()` 文本模式的 encoding kw 仅收 'utf-8'/None（runtime.cpp:1071，未接 codec）——后续性价比最高的一条路：挂 `pyl_codec_decode/encode` 后文本 I/O 自动获得全编码集（一行接底座）**；构造器签名扩展次之。`str(bytes)` = repr 形态 `"b'..'"`（非解码，与 CPython 一致）；`hex()`/`fromhex()`/`b64encode` 属二进制编码类非文本编码。

**编码扩展接入点清单（2026-11-20 评估，7 处候选）**：① `open(encoding=...)` 文本 I/O（~1 天，最高价值——**安全性已论证**：GBK/Big5/SJIS/GB18030 的 trail/四字节字节域均不含 0x0A，按字节读行再解码安全，仅 utf-16 行读需除外声明）；② `subprocess.run(encoding=...)`（~半天，中文 Windows GBK 输出真痛点，现状"str 不转码"建议 chcp 65001）；③ CLI `--source-encoding=`（~半天，GBK 保存的中文 .pyl 源码现在直接乱——read_file 后 decode 再进 lexer）；④ `bytes(str,enc)`/`str(bytes,enc)` 构造器（~半天，差异点收编）；⑤ `json.loads(bytes)`（几行，BOM 侦测 utf-8/16/32 后进 yyjson 桥）；⑥ `codecs` 薄模块（脚本层封装 encode/decode/open/lookup，D9 原则）；⑦ asyncio streams encoding=（可选，脚本层可自行 b.decode）。优先级 ①≫②>③>④⑤>⑥。

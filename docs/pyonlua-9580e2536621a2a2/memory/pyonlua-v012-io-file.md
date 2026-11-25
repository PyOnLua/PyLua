---
name: pyonlua-v012-io-file
description: v0.12 io轮交付：StringIO/BytesIO/File IOBase化/print编码态修复/open
  x模式；P1缺口已摘牌(2026-11-21红灯轮：任何提交点均无缺陷，见[[pyonlua-weakref-p1-closeout]])
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 io 模块轮（2026-11-21，A+B+C+D 全选）：

- **io 模块**（prelude IO_SRC）：StringIO/BytesIO 全 API（**write 插入语义**=pos 覆写非追加）、IOBase 形状、io.open 别名（模块级 `open = open`）、SEEK 常量、UnsupportedException=IOError+ValueError 多继承。BytesIO 行查找用 `b[i:i+1] == b'\n'`（规避 bytes 索引语义不确定）。
- **File IOBase**：加 `Str* name/mode_s`（**🔴pyl_new_file 用声明处默认参扩展，不动调用点；新 Str\* 字段必须 gc_trav_file 同步挂根**）；属性 getattr 特判（T_RANGE 先例，未命中回落方法表）；fileno/readable/writable/seekable/isatty/truncate。
- **print 存量修复**：file= 的 enc 态走 pyl_codec_encode（曾直写 UTF-8 绕过）+ flush kw；enc==null 快路径逐字节不变。
- **open 'x'**：🔴msvcrt fopen 对 "wbx" 位置敏感——**必须 _open(O_CREAT|O_EXCL)+_fdopen**。
- **测试口径**：266/267/268 与 CPython 逐行一致——**binary 流无 encoding/errors 属性**（CPython AttributeError，测试规避）；'x' 文本模式收 bytes 会 TypeError（用 'xb'）；文件未 close 时 os.remove=PermissionError（测试须收尾 close）。

**✅ P1 已摘牌（2026-11-21 红灯轮终判）**：下述法证档案留存备查——终判：**任何提交点均无缺陷**（dcce83d/6ca0975/9f8ece4 逐提交构建验证全过；对抗性轰击 weakref_adversarial.pyl 三档零命中）。缺口仅存在于 io 轮某未提交中间态；"TOUCHED 双缓冲不充分"结论最可能取自坏/陈旧构建（GC 双轨轮同款前科）；档案中"布局极敏感、探针插入都能翻转"正是中间态特征而非稳定缺陷特征。原法证链（历史）：victim=WeakRef(size40) 被 module globals 持悬空=漏标；barrier 入口实测 holder=SURVIVAL(龄4) child=NEW——分代屏障依法不触发；已补 TOUCHED 双缓冲（remembered2=t2；对齐 Lua touched1/touched2）。
**排障教训**：该缺口布局极敏感（后文存在性/字段尺寸/探针插入都能翻转），二分拼装法（wr 系列增量）会因布局变化而失真——下轮直接从法证栈（victim 进灰栈的 mark 调用点）反向追。

**Why:** io/File 是库级脚本（logging/mock）刚需面；P1 缺口档案避免下轮重走弯路。
**How to apply:** File 加字段三件套=struct+构造默认参+trav 挂根；GC 改动回归加跑 weakref_adversarial（三档）。相关：[[pyonlua-v012-gc-p1p4]]（P1 底座与双缓冲补丁）、[[pyonlua-v011-encio]]（编码态）。

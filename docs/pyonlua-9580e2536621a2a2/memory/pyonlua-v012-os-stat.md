---
name: pyonlua-v012-os-stat
description: v0.12 os.chdir/stat/utime交付：native元组底座+prelude
  stat_result形状层模式；del后查名/无引用计数即时关闭两教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_5a1e01d9-6192-4abf-a4ce-7228061ab0e0
---

v0.12 os 三件轮（2026-11-21）：

- **os.stat 形状层模式**（可复用）：native `__os_stat` 产 10 元组底座（CRT `_stat64`；Windows ino/uid/gid 恒 0=CPython 同）→ PRELUDE_SRC 尾部（builtins 域）定义 `stat_result` 类（属性赋值解包 + `__getitem__` + `__len__`）→ `os.stat_result = 类`、`os.stat = 包装`、`del 临时名`。**🔴包装函数体必须经 `os.stat_result(...)` 属性引用**——`del stat_result` 后函数体全局查名 NameError（CPython 同理会炸，正确写法同此）。
- **os.utime**：`_utime/utime`；None→当前时间（utime 语义原生支持）；元组 float 截断为秒。**os.chdir**：`_chdir`。失败均 EXC_IO（IOError=CPython OSError 同位）。
- **🔴无引用计数即时关闭差距**：`open(f,'w').write(x)` 后立即 stat/读回 → 0 字节（CRT 缓冲未 flush；CPython 靠析构即时关）——**测试与文档口径：stat 前显式 close**（os_remove 的 gc_full 兜底是删除场景专用）。
- 平台细节：Windows `struct _utimbuf`（非 utimbuf）；`v_as_double(vm, v)` 返回值直取非出参。
- 验收：suite 63/63（265_ostat 与 CPython 逐行一致）+ stress 抽样。

**Why:** os.stat 需属性访问而 native 不能直接建带 attrs 的类实例——"native 元组底座 + prelude 形状层"是本仓既定模式（codecs 同型）的又一次应用。
**How to apply:** 后续带属性返回值的 native API（如将来 os.lstat/scandir）照此模式；包装函数体引用类一律走模块属性。相关：[[pyonlua-v012-sys-attrs]]、[[pyonlua-v011-encio]]（file_stream/std 机制）。

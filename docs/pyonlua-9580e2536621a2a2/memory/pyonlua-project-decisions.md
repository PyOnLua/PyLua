---
name: pyonlua-project-decisions
description: PyOnLua 脚本语言项目的定位与三项用户拍板决策（C++20 / 桌面CLI优先 / 防逆向后期）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9ed85862-4055-4c5c-adb0-db5ff1346ede
---

PyOnLua（D:\RSocket\PyOnLua）：自研脚本语言 PyLua，语法参考精简 Python，底层架构参考 Lua 5.5。技术方案见仓库 `技术方案.md`（v0.1，2026-11-18）。

实施状态（2026-11-19，v0.2 审核修复 + v0.2.2 功能轮完成，见 pyonlua-audit-v021 与 pyonlua-v022-features）：
- M0-M5 + P0-P3 优化轮全部达成。v0.2 增补：GC stress 缺陷修复（__create_class__ 安全点违规）+ 分代 GC 恢复、GETFIELD/GETGLOBAL 内联缓存、super()（按执行函数定位定义类）、.plc 序列化（CRC32）、生成器 throw/close GeneratorExit 语义、C++ 绑定层（src/host/pylua_api.h：Engine/ClassBinder/def/def_fn，examples/embed_demo.cpp 全通）。
- 验收：C++ 单测 120/120、套件 7/7、stress 全套件、嵌入演示全通。基准（vs CPython 3.12 best-of-3）：fib 0.64×、method 0.39×、str 0.23×、纯算术 1.2×。
- v0.2 排障修复的潜伏缺陷：YIELD 弹帧未恢复 vm.recover、native 参数区未计入 stack_top、类内 native 方法不绑 self、实例属性覆盖类属性读旧值（应为实例优先）。详见 docs/已知问题.md 修复表。
- 构建回归：bash build.sh → build/tests + build/pylua --test-suite tests/suite。

用户已确认的决策（2026-11-18）：
1. 实现语言 C++20（VM 内核禁异常/RTTI）；
2. 首个交付为桌面 CLI；
3. 加密防逆向子系统列为后期 M6（.plc 已就绪，加密未启动）。

语言语义裁定（2026-11-20，v0.11）：**源码缩进 Tab 计 4 列**——一个 Tab 与 4 个空格完全等价（lexer.cpp `col += 4`，非取整对齐；"2 空格+Tab"=6 列），有意偏离 CPython 的 tabstop=8。已记入 docs/语言规范.md；改动时勿"对齐 CPython"回退。

**Why:** 用户拍板的方向决策与跨会话的实施进度。
**How to apply:** 续作从 docs/已知问题.md 的 GC stress 缺陷或 M5+ 优化（内联缓存/分代 GC/.plc 序列化/M6）开始；改代码后跑 `build/tests` + `--test-suite tests/suite` 回归。

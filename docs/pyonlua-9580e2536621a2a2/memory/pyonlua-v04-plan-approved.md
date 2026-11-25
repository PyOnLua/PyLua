---
name: pyonlua-v04-plan-approved
description: v0.4 已批准实施计划（诊断脱敏/match-case/注解兼容/标准库）——新会话从此原样续作
metadata:
  node_type: memory
  type: project
  originSessionId: sess_9157abc0-4d30-4073-8372-d11d9836bdb3
---

**v0.4 计划已获用户批准（2026-11-19，计划模式走查通过），尚未开始实施——用户指示在新窗口实施。新会话直接按以下方案执行，无需重新设计。**

# v0.4 实施计划（四项，按此顺序）

## 1. 类型注解兼容（最小，先行）
parser.h `parse_def`：参数循环 `TK_NAME` 后接受 `: 表达式`（`parse_expr()` 丢弃），覆盖位置/默认值/`*args`/`**kwargs` 四处（`*args: tuple` 也要跳过）。返回注解 `-> T` 现状已丢弃。lambda 不支持（同 Python）。零新机制。

## 2. 诊断升级 + 加密脱敏
- **列号链**：Token 增 `col`（lexer 追踪行内偏移，handle_indentation 重置）→ `nd()` 填 Node.col → FnState 增 `cur_col` → `emit()` 平行压 cols → **`Proto.cols`**（uint16/条；**不入 .plc 序列化**——格式零变更，.plc 天然无列号）；gc.cpp free cols。
- **语法错误**：pyl_compile 各错误出口输出 `line:col` + 源码行回显 + `^^^^` 脱字符（lexer 持源码可直接切片）。
- **运行时 traceback**：vm.tb 条目带 col（有则显示）；`pyl_run_function` 终打印时若 chunkname 可读为文件（把 import.cpp 的 `read_file` 提为共享 helper）→ 回显该行 + 脱字符；行号为 0（strip 后）不回显；文件不可读跳过。
- **`pyluac --strip`**：`pyl_serialize(..., bool strip)`（签名改，默认 false）：strip 时 chunkname→`"<script>"`、module_name→`"<module>"`、行号表清零但**保持向量形状**（v2/v3 通用，格式版本不动）。文档注明推荐搭配 v3 加密（用户要求"加密模式不记录这些"）。

## 3. 模式匹配 match/case（最大项，最后做）
- **软关键字**：NAME("match"/"case") + **同行深度 0 冒号扫描**判定（新增辅助函数：从当前 token 沿同 line 前扫，跳过嵌套括号深度，遇深度 0 的 P_COLON → 是 match 语句）。`match(x)` 调用、`match = 1` 赋值不受扰——**必须测这两个干扰样例**。
- **模式子集**：`_` 通配（不绑定）；字面量（数/串/True/False/None）；捕获名；值模式（点分 `Color.RED` → 求值后 `==`）；或模式 `p1 | p2`；序列 `[p, *rest]` / `(p, p)`（单元素括号 `(p,)` 需尾逗号）；映射 `{"k": p}`（仅字面量键、部分匹配）；类模式 `Point(x=0, y=0)`（isinstance + kwargs 子模式对属性；**位置类模式不支持，报错**）。守卫 `case p if 或级表达式:`。
- **AST**：`NK_Match{a=主体, kids=NK_Case}`、`NK_Case{a=模式树, b=守卫(可null), kids=body}`、新 `NK_ClassPat{a=类值表达式, names=[kwnames], kids=[子模式]}`；序列星号复用 Node.star。
- **codegen**：`gen_match`（主体求值一次存隐藏局部 `@match%d`，仿 @w 机制）；递归 `gen_pattern(fs, pat, val_reg, fail_label)`：字面量→LOADK/LOADI+ISEQ+JMPF fail；捕获→store_name；值模式→exp()+ISEQ；或模式→每备选独立 fail 链（最后备选 fail 到外层 fail）；序列/映射/类经 helper native。
- **三个 helper native**（runtime.cpp，挂 builtins 隐藏名，仿 __unpack 模式）：
  - `__match_seq(v, nmin, nmax)` → list(v)（v 为 list/tuple 且 len∈[nmin,nmax]，星号时 nmax=-1）否则 None
  - `__match_map(v)` → v 为 dict 则原样否则 None
  - `__match_attr(obj, name)` → 属性值；缺失返回哨兵串 `"@nomatch@"`（子模式自然失配；歧义概率可忽略，文档声明）
- **语义**：无贯穿、首中即停、**不引入新作用域**（绑定走现有 store_name 落当前作用域，Python 同）；case 体内 break/continue/return 走现有机制（finally 链不受扰）。
- **解析器**：`parse_match()`/`parse_case()`/`parse_pattern()`（递归下降；模式内禁算术/调用——仅类模式形状 `Name(...)`/`a.b(...)` 且仅 kwargs）。

## 4. 标准库补齐（stdlib.cpp 为主）
- **datetime**（native 模块）：`now()` / `fromtimestamp(ts)` → 实例（注册期经 `__create_class__` 建类，**仿 re.error 的建类模式**）；字段 year/month/day/hour/minute/second/weekday/timestamp + `__str__` ISO 形；`timestamp(obj)`；平台 localtime。
- **os 扩容 + os.path 子模块**：os.listdir/mkdir/rmdir/rename/getcwd；`os.path`（Module 对象挂 os.globals）：exists/isfile/isdir/join/basename/dirname/splitext/getsize——全走 std::filesystem（import.cpp 已用，模式现成）。
- **TOML**（native `toml` 模块）：`loads(text)`（表/数组/字符串/整数/浮点/bool/行内表最小集）+ `loads_file(path)` + `dumps(obj)` 往返。
- **csv**（native `csv` 模块）：`parse(text, delim=',')` → 行列表（引号/转义/跨行引号字段）；`format(rows, delim)`。
- **hashutil**（native `hashutil` 模块）：`sha256_hex(s)`（内嵌 SHA-256 ~60 行）、`crc32(s)`（把 serial.cpp 的 `crc32_buf` 提为共享）、`b64encode/b64decode`（字节透明）。
- HTTP 明确不做（宿主 FFI 承载），文档声明。

# 验证清单（新会话必跑）
1. `bash build.sh` + `./build/tests`（122 基线不回退）
2. 新套件（期望手工核验后冻结）：`145_annot`（四种参数位注解+返回注解+注解名仍可作变量）、`150_match`（每类模式、或模式、守卫、绑定作用域、`match(x)`/`match=1` 干扰样例、贯穿缺失、类模式 kwargs）、`155_diag`（运行时 traceback 新格式：行:列+源码回显+脱字符）、`160_stdlib`（sha256("abc") 已知向量、toml 往返、csv 引号、datetime 用 fromtimestamp 固定值保持确定性）
3. 全量门禁：套件 16+4 全绿 + `PYLUA_GC_STRESS=1` 同绿 + embed_demo + readme 示例 + tests/mod
4. 脱敏验证：`--plain --strip` 与默认 v3+strip 各出一份 → 运行输出与未 strip **逐字节一致**；.plc 内 `grep -c "tests/suite"` 为 0；od 抽查行号区为 0；旧 v2/v3 .plc 仍可加载
5. 语法错误新格式三条样例人工核对脱字符对齐
6. docs：语言规范（§match/注解/stdlib 表）、已知问题 v0.4、实施报告新节、README、记忆更新

# 关键风险点（已预判）
- 软关键字行扫描是唯一新颖机制——`match(x)` 调用语句与 `match=1` 必须不受扰（有专门测试）
- cols 不序列化 → .plc 运行时无列号（仅行号），设计如此非缺陷
- --strip 清零但保持 lines 向量形状 → 序列化格式版本完全不动
- 或模式备选各自绑定：约定备选须绑定同名集（Python 同），不校验
- 实施次序：注解 → 脱敏(--strip) → 诊断高亮 → stdlib → match/case（最大放最后独立回归）

**Why:** 计划模式已批准的完整设计，跨窗口交接的唯一权威版本。
**How to apply:** 新会话直接按"实施次序"逐项执行并跑验证清单；先读 [[pyonlua-v036-pipeline]] [[pyonlua-v035-swallow]] 了解近期代码契约（gc_pin/新指令尾加/对拍方法）。关联全部 v0.2–v0.3.6 记忆。

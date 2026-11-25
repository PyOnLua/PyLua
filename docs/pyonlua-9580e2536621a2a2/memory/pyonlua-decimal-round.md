---
name: pyonlua-decimal-round
description: decimal 双层交付（内置原生 __decimal + decimal.pyl 前端，libmpdec 2.5.1 vendored）全量记录与坑
metadata:
  node_type: memory
  type: project
  originSessionId: sess_a7f925fb-b469-4d3a-9684-af33a8baad8a
---

# decimal 双层交付轮（2026-11-24 完成）

✅ 全量交付勿重复：**内置原生 `__decimal` 模块**（libmpdec 2.5.1 vendored 编进宿主，非 .pil）+ **`stdlib/decimal.pyl` 前端**（九级异常层级含双基类/localcontext/`__format__` 引擎）。用户裁定切分原则：一切触 mpd_t 的路径原生；异常层/糖脚本。另有 sys.version_info 改报 **3.12.16**（推翻 v0.12 的 3.10.0 旧裁定，见 [[pyonlua-v012-sys-attrs]]）。

**架构**：T_DECIMAL/T_DECCTX 值类型（`struct Decimal{void* d}`——kit 头零 libmpdec 依赖）；pyl_arith 咽喉点插 dec_arith 分支（int48 快路径后、double 分支前）；**788 行实例排除守卫同步排除 T_DECIMAL**（d+0.5 必须 TypeError）；pyl_eq/cmp 专属早分支（不扩 v_is_num 避免涟漪）；`v_as_double/int64` 对 T_DECIMAL 恒失败（杜绝隐式精度损失）；当前 context 存 `vm.dec_ctx`（Value 字段+根扫描行）；异常类经 `_use_exceptions` 注册 `vm.dec_exc[9]`；format 钩子经 `_set_format_hook` 挂 prim_types dict（strconv format_value 取）。

**Why**: 数值语义类型走 VM 值类型是仓库惯例（类实例路线两硬伤：跨类型 `<` TypeError、`__eq__/__lt__` 只认 T_FUNCTION）。

**How to apply**（🔴 勘误与坑，勿再踩）：
- **traps/flags = 信号类→bool 字典**（CPython 3.12 SignalDict 实测；`[sig]=True` 翻值、`in` 恒真）——T_DICT 直存零同步
- **`//`/`%` 是 IBM spec 截断语义**（`-7//2==-3`、`%` 符号随被除数）——**不是** Python int floor（我曾修反方向，对拍纠正）
- **qNaN 可哈希**（恒等式哈希 mix64(ptr)）、仅 sNaN TypeError（3.12.8 实测；早期印象"NaN 不可哈希"过时）
- **ROUND_* 是字符串常量**（decimal.py 传统）——native 内部 mpd 枚举，属性/参边界名字↔枚举映射
- from_float 精确转换：frexp→k*2^(e-53)→5^s 技法；**系数尾零须剥**（k 的 2 因子致 '0.5000…0'）
- 零填充：符号后补零；**千分位计入宽度且跨组允许超宽**（`'+012,.2f'`→`-0,001,234.50`，零逐个递增实现）
- 🔴 **vendored io.h 遮蔽 CRT `<io.h>`**：`-Ithird_party/libmpdec` 禁入全局 INC（gc.cpp `_write` 曾编译失败难定位——单独编译该 TU 反而通过是关键线索）；消费端相对路径引 mpdecimal.h；CMake include 目录 PRIVATE
- mpd fmt 文法与 Python spec 同构但零旗标/特值行为不合——fill/align/零填充收脚本层，mpd 只做数值渲染
- as_integer_ratio 需真约化（bigint 欧几里得）——剥尾零消不掉孤立 5 因子（15/10≠3/2）
- 偏差五件记档 已知问题.md：as_tuple 普通 tuple / create_decimal 语法错 ValueError / `n`→`g` / 类型名 `Decimal` 非全名 / hash mix64 体系（不变式同）

门禁全绿：suite 123/123（323 新增，前 54 行与 CPython 逐字节一致）+ stress + check + 单测 95/95 + apicheck + embed（真内嵌路径验证：藏 build/Lib 走 pyl_import_embedded）；DLL 5.45MB（+~340KB）。CMake 构建档本机无 make 工具不可跑（配置档也需 make——build.sh 为权威）。

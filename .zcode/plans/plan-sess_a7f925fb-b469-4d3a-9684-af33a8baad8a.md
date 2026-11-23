# decimal 双层引入：内置 C++ 核心 `__decimal` + 内置语言包 `decimal`（vendor libmpdec 2.5.1）+ sys.version_info → 3.12.16

## Context

参考 CPython decimal 引入 decimal 包。用户裁定：**vendor libmpdec 2.5.1**（CPython `_decimal` 同源，IEEE 754-2008 全正确舍入，Simplified BSD 与 miniz/yyjson 同型）、**双层形态**——核心性能部分为内置 C++ 模块 `__decimal`（编进宿主，不用 .pil），非性能部分为内置语言包 `stdlib/decimal.pyl`（ctypes 同型前端模式，但底座内置不外置）、**完整对齐 CPython 3.12**（version_info 改报 3.12.16 后的新基线；3.12 的 `_decimal` 同为 libmpdec 2.5.1）。
附带先行小件：**sys.version_info 3.10.0 → 3.12.16**（2026-11-24 新裁定，推翻 v0.12 旧裁定）。

类型路线（勘察定谳）：**T_DECIMAL VM 值类型**（T_BIGINT/T_REGEX 先例）——类实例路线两硬伤（跨类型 `d < 2` 直接 TypeError；`__eq__/__lt__` 只认 T_FUNCTION 不认 native）。双层切分原则：**一切触 mpd_t 的路径进 `__decimal` 原生**；异常层级/localcontext/format 规范引擎/门面进脚本。

## P0 sys.version_info → 3.12.16（独立先行小件）

- `src/runtime/stdlib.cpp:1824`：`sys.version` 串 → `"3.12.16 (PyOnLua v" PYLUA_VERSION ")"`
- `src/runtime/stdlib.cpp:1831-1832`：元组 → `pyl_int(3), pyl_int(12), pyl_int(16), 'final', 0`
- `src/runtime/stdlib.cpp:1819、1838-1839` 注释改记新裁定；`tests/suite/264_sysattr.pyl:15-16` 注释同步（断言跨版本恒真，.out 不变，suite 复跑验证）
- `docs/使用说明.md:150`、`docs/标准库说明.md:53`：「报 3.10.0」→「报 3.12.16」

## P1 vendor libmpdec 2.5.1 + 编译链

- 下载 `mpdecimal-2.5.1.zip`（bytereef.org），取 `libmpdec/` 子集检入 `third_party/libmpdec/`：11 个 .c + 头件（mpdecimal.h 等 13 个）+ COPYRIGHT.txt + MANIFEST.sha256（libffi 剪枝集先例）
- `build.sh:38` INC 加 `-Ithird_party/libmpdec`；`build.sh:81` 后加编译段（yyjson/miniz 同型，逐文件 → `build/libmpdec.a`）；**.a 加进五处链接**（三可执行 build.sh:98-100、libpylua.a:136、dll/so:139-144）
- `CMakeLists.txt`：add_library + 链入 pylua_core（43-45）与 pylua_shared（62-64）；`README.md:3` 依赖行
- 风险预留：MinGW 下 `_MSC_VER` 分支不命中，首编译不过按 `__GNUC__` 路径补 defines

## P2 原生核心 `__decimal`（新文件 src/core/decimal.cpp ~1400 行 + src/runtime/decimal_mod.cpp ~900 行）

**值类型与 VM 集成**：
- `src/pyl.h:146` 后尾插 `T_DECIMAL`、`T_DECCTX`；`pyl.h:264-272` 尾插 `PK_DECIMAL`、`PK_DECCTX`；`struct Decimal { GCObject h; mpd_t* d; }`（CPython PyDecObject 同型）、`struct DecCtx { GCObject h; mpd_context_t ctx; Set* flags; Set* traps; Value saved; uint8_t capitals; }`
- `src/core/gc.cpp:1680-1710`：注册两类型（T_DECIMAL trav_none + free 走 `mpd_del`；T_DECCTX `gc_trav_decctx` 标记 flags/traps/saved）；`tools/trav_check.py:47-58` TAG_STRUCT 补两行
- `src/runtime/runtime.cpp:1926-1946`：`new_prim_type(vm, "Decimal", PK_DECIMAL)` / `"Context", PK_DECCTX`；`rt_register_decimal_core(vm)` 挂 vm_bootstrap（re/zlib 附近，2041-2043 一带；异常类运行期才注册，无 prelude 时序依赖）
- **pyl_arith**（`src/vm/vm.cpp:780-884`）：int48 快路径后插 `dec_arith` 分支（ADD/SUB/MUL/DIV/IDIV/MOD/POW/DIVMOD；int48/Int64/BigInt 精确转 mpd 不舍入）；**788-790 实例排除守卫同步排除 T_DECIMAL**（`d + 0.5` 必须 TypeError，杜绝静默转 float）
- **pyl_eq**（object.cpp:676 旁）：Decimal×Decimal 数值相等（`1.5==1.50` True）、Decimal×int/float（float 经精确转换，比较恒精确）；qNaN → False；sNaN 发 InvalidOperation 信号
- **pyl_cmp**（object.cpp:849）：**不扩 `v_is_num`**（避免全仓涟漪），数值块前加 Decimal 专属早分支（bigint 混合比较 858-892 同型）；NaN 有序比较 raise（CPython 严格语义，不走返回 2 惯例）；非数值对落回 TypeError 路径
- **pyl_hash**（object.cpp:544 旁）：CPython 数值哈希（分数约化模算法，bigint 运算实现）——`hash(Decimal('1.5'))==hash(1.5)`；`hash(NaN)` → TypeError
- `src/core/repr.cpp:81` 旁：str=`mpd_to_sci`；repr=`Decimal('...')`；`object.cpp:998/1042` prim_kind/类型名；bool 仅零值 False（NaN/Inf True）；`vm.cpp:1350/1386` int(d) 截断转 bigint（bi_from_dec+bi_canonical 现成 API）/float(d)；pyl_unary（vm.cpp:886+）-d/+d（一元 plus 施 context 舍入）/abs
- **硬规则**：`v_as_double/v_as_int64` 对 T_DECIMAL 恒失败——杜绝隐式精度损失
- **构造窗纪律**：gc_alloc 后先清字段再挂 payload；mpd_t 在 GC 宿主挂根后才分配（re_compile_wrapped OOM 教训，regex.cpp:1428-1430 同型）

**`__decimal` 模块面**（mod_fn/module 注册照 stdlib.cpp:34-58）：
- `Decimal` 构造器（prim_types[PK_DECIMAL] 类对象可调用）：str（Inf/NaN/sNaN/前导空格）/int 精确/float（FloatOperation 信号+精确转换）/tuple (sign,digits,exp)/Decimal 拷贝
- PK_DECIMAL 方法表 ~55 方法（re_method 先例 regex.cpp:1392）：adjusted/as_tuple/as_integer_ratio/compare×3/copy_abs/copy_negate/copy_sign/exp/fma/is_*×9/ln/log10/logb/logical_×4/max×2/min×2/next_minus/next_plus/next_toward/normalize/number_class/quantize/radix/remainder_near/rotate/scaleb/shift/sqrt/to_eng_string/to_integral×3/real/imag/conjugate；from_float 类级进 `prim_types[PK_DECIMAL]->dict`（bytes.fromhex 先例 methods.cpp:1854）
- `Context` 原生类（T_DECCTX）：属性 prec/Emin/Emax/rounding/clamp/capitals 读写（object.cpp get/setattr 咽喉点加 T_DECCTX 分支）；flags/traps 为原生托管集合对象（变更即时同步 mpd 陷阱位/状态位；**形态以 CPython 3.12 对拍定谳**——set 成员式 vs `[sig]=True` 项赋值式）；`__enter__/__exit__`（Context 自身即 CM，saved 字段恢复）；~30 方法（add/…/power/sqrt/exp/ln/log10/quantize/create_decimal/create_decimal_from_float/copy/clear_flags/clear_traps）
- `getcontext()/setcontext()`：当前 context 存 **VM 字段 `Value dec_ctx`**（gc 根扫描补一行标记，vm.exc_types 同型）——`d1+d2` 隐式 context 零查找快路径；注册期建默认 preset（prec 28/ROUND_HALF_EVEN/Emin,Emax ±999999/traps={InvalidOperation,DivisionByZero,Overflow}）
- `_use_exceptions(...)`：脚本侧注册 9 个异常类引用（存 __decimal 模块 globals，per-VM 天然隔离）；未注册时原生 raise 回落内建异常（私有模块边界，文档记档）
- 常量：ROUND_* ×9、MAX_PREC/MAX_EMAX/MIN_EMIN/MIN_ETINY
- 格式化原语：`_to_fix/_to_sci/_to_eng`（供脚本 format 引擎调用）
- threads 多 universe 隔离天然成立；**全程显式 context 传 mpd，不用 libmpdec 内部 thread-local**

## P3 内置语言包 `stdlib/decimal.pyl`（前端，~300 行）

- `import __decimal` + 再导出：`Decimal, Context, getcontext, setcontext, ROUND_*, MAX_PREC…`
- **异常层级 9 类脚本定义**（DecimalException(ArithmeticError) ← Clamped/InvalidOperation/DivisionByZero/Inexact/Rounded/Subnormal/Overflow/Underflow/FloatOperation）+ `__decimal._use_exceptions(...)` 注册。**多继承不支持（已知排除项）**：CPython 双基类形态（DivisionByZero(…, ZeroDivisionError) 等）一律单继承，偏差记已知问题.md
- `localcontext(ctx=None)`：`@contextmanager`（contextlib 现成）——保存/设值/finally 恢复
- **`__format__` 规范引擎（脚本，~180 行）**：spec 解析（[[fill]align][sign][#][0][minwidth][,][.prec][type]）→ 调 `__decimal._to_fix/_to_sci/_to_eng` 原语 → 符号/补零/宽度/千分位字符串组装；经 `__decimal._set_format_hook(fn)` 挂进 `prim_types[PK_DECIMAL]->dict`（format_value 对 T_DECIMAL 分支取该钩子分发，strconv.cpp:86-103 实例钩子旁）
- **embed 同步**：`tools/embed_stdlib.py:40` LAZY += `"decimal"`（ctypes 同型；漏加则 embed 构建下 import 不到）；EAGER 清单不动

## P4 联动点位

- serialize 跨 VM：`src/core/serialize.cpp` 加 `D` 标签（sci 字符串精确往返，NaN/Inf 特串）
- %-format（strconv.cpp:342 旁 %d/%f/%e/%g/%s/%r 收 Decimal，mpd 直出薄实现）
- `round(d)/round(d,n)`（to_integral ROUND_HALF_EVEN / quantize）、`divmod`
- json：保持 TypeError（CPython 无 default= 同型），加测试钉住

## P5 测试 + 文档 + 门禁

- `tests/suite/318_decimal.pyl`（构造/算术/混合 int/float TypeError/比较/哈希对齐/str/repr/特值/context/信号陷阱/异常层级/import decimal 双层路径）+ `319_decimal2.pyl`（方法集/format spec/serialize/from_float/exp/ln/log10/sqrt 精确值/localcontext）——先 `ls tests/suite | grep 318` 查号
- `.out`：`python -X utf8 xxx.pyl > xxx.out`；断言跨 CPython 版本恒真（decimal 算术 3.10-3.12 同为 libmpdec 2.5.1，输出恒同）；**.pyl 一律用 Write/Edit 写，禁 heredoc（转义坑）**
- 文档：五件（标准库说明 §3 decimal 行——注明「脚本前端+内置 __decimal 原生核心（非 .pil）」双层构成与 LAZY 位 / 使用说明 §6 速查表行 / 已知问题新节含裁定与偏差表 / 技术方案.md D 表裁定条 / 嵌入指南 LAZY 清单提及）+ README.md:3 依赖行 + **README.md:84 模块清单行（顺手补 ctypes 漏项）**
- PYLUA_VERSION 宏不动（0.14.0；文档快照不一致另行处理）

## 验证

1. `bash build.sh` 全量绿（**pyl.h 改后删旧二进制全量重建**）
2. 仓库根 `./build/pylua --test-suite tests/suite`（2>&1 合流）全绿；`PYLUA_GC_STRESS=1` 复测（GC stress 是显影位）
3. `./build.sh check`：trav_check 两新 tag 表 + check_ptr_hygiene P1/P3（mpd_t 释放路径重点）
4. `./build/tests` C++ 单测；decimal 核心单测（stress 单跑会骗——A/B ≥8 次统计纪律）
5. apicheck 档跑 318/319；`build.sh release embed` 后复跑 suite（**embed 门禁本轮必跑**——验证 decimal.pyl LAZY 内嵌路径）
6. CMake 档构建过（镜像一致）
7. 记录 release DLL 体积差（预期 +~300KB）

## 已知风险

- MinGW 编译 libmpdec 首过风险（预留 defines 调整）
- traps/flags 形态以 CPython 3.12 对拍定谳（set vs 项赋值 dict）
- format 钩子机制依赖 format_value 对值类型取 prim type dict 钩子——若无现成分发点则 strconv.cpp 加 T_DECIMAL 分支（已计入）
- 本轮后更新记忆：pyonlua-v012-sys-attrs（version_info 新裁定）+ 新增 decimal 交付记忆
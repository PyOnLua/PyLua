---
name: pyonlua-v05-bigint
description: v0.5 大整数的 canonical 互斥域契约、Knuth D/字面量/plc tag4-5 实现要点与三教训；位运算转换 D&C 加速评估（方案B推荐,低优先）
metadata:
  node_type: memory
  type: project
  originSessionId: sess_aaebf5c1-2d6c-4541-ae80-99b1fa437a52
---

PyOnLua v0.5（2026-11-19）大整数（D8 远期项）落地，门禁 122 单测 + 22/22 套件（175 号 CPython 生成逐字节一致）+ stress 22/22 + embed/readme/mods + bigint 经 .plc v2/v3 往返一致。

**核心契约（后续开发须遵守）：**
- **canonical 互斥域**：|v|<2^47 → int48；[2^47, 2^63] → 堆 Int64；超界 → T_BIGINT（base 10^9 小端肢）。三域永不共存同值 → eq/hash/序列化按域处理（bigint 与 i64 值必不等；结果回 i64 域必须经 bi_canonical 降级）。**任何产出整数值的新路径都必须走 canonical 化**
- T_BIGINT → PK_INT（type/isinstance 恒报 int）；v_as_int64(bigint) 恒 false（大数下标/序列重复等场景按"非整数"降级报错）
- .plc 常量 tag4=bigint（符号+肢）、tag5=全域 i64（附带修复了存量 [2^47,2^63) Int64 常量落 tag0 丢真的隐患）；追加式扩展，旧文件零感知
- 大整数字面量：Token.op=2 + str=数字串 + ival=进制；parse_atom NK_Num op=2 透传；codegen 经 bi_from_base 入常量池（match 模式复用同路径）
- OP_POW 快路径界检：|b128|>2^62 平方**前**晋升（保证乘积 ≤2^125 永不溢出 __int128）
- **超大幂/左移护栏（v0.11 廉价堵洞）**：`BI_MAX_BITS=1e8`——big_pow_i（bitlen(|base|)×exp，|底|≤1 恒等豁免）、bigint 底 OP_POW（30×len 上界）、左移（30×len+n）入口估算超限即抛 OverflowError。pylua 特有分歧点（CPython 无上限），维持
- **Karatsuba 乘已交付（v0.11 #19）**：`umul` 分派器 ≥24 肢走 `umul_kara` 分治（z1−z0−z2 = al·bh+ah·bl 恒非负 → 两次无符号 usub，无有符号中间量）；实测 2**10**6=0.27s、2**10**7=8.8s（原 O(n²) 0.9s/77s；CPython 0.12s）。**GC 纪律：递归多次 bi_alloc 且调用方（OP_POW sq/result）是裸局部不可见 → umul 入口整体 gc.freeze++**（分配照常仅不回收）
- **右移巨 n short-circuit**：n≥30×len(a) 直接 0/-1（负数地板语义）——勿再引入"先算 2^n 再整除"路径（`1 >> 10**7` 曾付 77s 幂价）。回归：suite 248_bigpow_guard（护栏段手冻，右移段 CPython 一致）
- 位运算 `& | ^ ~`、`%x %o` v0.7 已交付；float 混合经 double（精度受限）
- **位运算转换 D&C 评估（2026-11-21 用户问询，未实施，低优先）**：`bi_to_bits`/`bits_to_bi`（10^9↔2^32 肢基数重写）为 MSB-first 竖式 **O(n²)**（33K 肢/1Mbit 单次 ~0.4s；使用点=大数 `& | ^ ~` 与右移大 n 位截断，场景罕见）。10^9 与 2^32 互不为幂、肢间无对齐关系——不能自拼拆分。三方案：**B. 幂表+D&C 除法（推荐，O(M·log²n)，~80-120 行全复用 dc_divmod/umul/快速幂，风险低）**——N 拆 Hi·2^(32m)+Lo、2 幂表自底向上 Karatsuba 平方预构造；A. 纯 D&C 无预表（差一个 log）；C. 2^32 域 Karatsuba kernel（O(M·log n) 理论最优但 ~250 行新 kernel+测试）。收益 5-20×（1Mbit ~50ms）。若做：方案 B + 阈值分派留在两函数内部、竖式作小输入 base case、与竖式互转恒等对拍。（除法加速已了结→[[pyonlua-v011-json-divmod]]：D&C 除法 dc_divmod 已交付 a>2b&&b≥32 肢分派；右移已阈值分派 4096bit；to_str 经核实为逐肢 %09u O(n) 免转换——"D&C to_str"需求不存在）
- **`/` 真除恒 float 是刻意设计（用户 QA 确认口径）**：与 CPython 3 true division 逐点一致（internally 经 double，>2^53 丢精度/超 1.8e308 OverflowError）；大整除精确商一般无限小数无有限精确表示，有理数/decimal 属 D9 脚本库扩展位（fractions/decimal 未来模块）而非内建运算符；精确除法正道 = `//`/`%`/divmod（Knuth D 任意位数精确）
- **规模口径（用户 QA 确认；v0.11 Karatsuba 后乘法档更新）**：表示层硬上限 = BigInt.len(uint32)×9 位/肢 ≈ **3.86e10 位十进制**（~17GB 内存）；实际可用按运算分档——加减/str()/短除数 `//` 为 O(n) 千万位级流畅；乘 Karatsuba ≥24 肢（30 万位 0.27s、301 万位 8.8s，舒适区百万位级）；幂/左移被 1e8 bit 护栏限死 ≈ **3010 万位**

**教训（三条全是静默错模式）：**
- `umul` 结果缓冲未清零——**gc_alloc 不清零是项目契约**（v0.3 已犯，本轮重演）：任何"分配后部分写入、部分读取零假设"的缓冲必须 memset
- `__int128` 溢出回绕可伪装合法值：2^128 mod 2^128 恰为 0，绕过事后界检（`2**128` 静默得 0）——**有符号溢出检测必须在乘前做界检，不能依赖乘后判值**
- `a<<n = a×5ⁿ×10ⁿ` 这类"聪明分解"根本性错误（≠a×2ⁿ）——初版没推导就写；移位直接 umul(2ⁿ) 即可，**分解恒等式必须先推导验证**

**Why:** bigint 是值系统地基（后续 json int64 精确读写、位运算二进制肢、Karatsuba 都建在其上）；canonical 域互斥是全语义正确性的支点。
**How to apply:** 新增产出整数的 native/路径一律接 bi_canonical；动 .plc 常量记得 tag4/5 已占用；写大数相关 C 代码先想 gc_alloc 清零与溢出回绕两坑；测试用 CPython 同源对拍（其原生 bigint 是完美参照）。相关：[[pyonlua-v04-diag-match-stdlib]]、[[pyonlua-project-decisions]]

---
name: pyonlua-gcabort-forensics-round
description: ✅2026-11-24定谳修复：GC中止根因=pyl_make_exc的args元组构造窗扫fresh消息串(0xFEEEFEEE死指针)+同族五窗+json
  OOM→MemoryError+trav_check R5b；🔴取证方法论=gdb被堆布局掩盖/apicheck
  validate不受掩盖/硬件观察点抓memcpy死值/断gc_alloc失败分支定位调用者
metadata:
  node_type: memory
  type: project
  originSessionId: sess_f0ee92a4-e400-4bcf-b530-38f98315f200
---

# GC 中止定谳轮（2026-11-24，commit 1adafd0）

**根因（承接 [[pyonlua-u32str-round]] 未决项 (a)）**：`pyl_make_exc`（vm.cpp）里 `pyl_str_new` 的消息串（69B）仅存 C 局部 → args 元组自身 `gc_alloc` 失败 → emergency GC 把它扫掉并 free（CRT 填 `0xFEEEFEEE`）→ 重试成功后 `memcpy` 死指针入 args[0] → 异常被 except 捕获即 args 元组长存 → 尸体内存复用后 `gc.collect()` 遍历中止。修复=消息串跨元组分配 pin。

**同族窗口（`pyl_new_tuple` 实参数组含 fresh 无根值）审计修复五处**：切片解包 head/tail、`zip` 的 vals+iters（对齐 `n_map` 既有"逐个即 pin"——🔴其注释写"n_zip 同型"而本尊没抄到）、`n_map` 自身 iters 前段、`os.walk` fresh 根路径串、`os.stat` 超 int48 字段落堆 Int64 条件 pin（常态零开销）。**静态规则覆盖不到该族**（误报不可分辨）——新增 `pyl_new_tuple(含 fresh 值)` 调用点须自查：范式=实参先 pin。

**trav_check R5b**：gc_alloc 的 emergency 窗=GC 点——fresh 构造物保护前**再次构造分配**（`= pyl_new_(list|dict|set|bytearray|u32str)(`）入报；首战修四窗（symdiff drop / os.walk dl·fl / inplace_set_binop keep / pyl_arith OP_MUL 预建 tmp 下放——顺带省 str·bytes·u32str 重复路径无谓分配）。边界=`pyl_new_tuple`/`pyl_str_new` 未纳入（波及面大）。

**json OOM 映射**：dumps 返回空 → MemoryError；loads 按 `err.code==YYJSON_READ_ERROR_MEMORY_ALLOCATION`(=2) 分流，解析错误维持 ValueError。

**🔴 取证方法论（比结论更值钱）**：① release/`-g` 二进制在 gdb 下**中止会被堆布局差异掩盖**（尸体地址被复用成活对象）——但 **apicheck 的 `gc_debug_validate` 按指针∈对象链判定，与复用无关，不受掩盖**：先在 apicheck 构建上步长 1 扫出 gdb 侧腐坏点；② 对腐坏槽下**硬件观察点**抓"死值写入瞬间"（本例 memcpy 拷入 `0xFEEEFEEE`=CRT free 图案 → 死值已在实参数组里）；③ 断 `gc.cpp` **两个** emergency 入口（gc_alloc:1338 与 pyl_realloc_checked:1386——只断其一漏 realloc 路径）取调用栈=肇事分配点。④ 🔴 gdb 与 shell 的分配计数有微小偏移（同 N 落不同调用点）——两边各自定标，勿共用编号。⑤ gdb `--args` 传多行 `-c` 会被切碎——用文件运行模式。

**环境**：gdb 17.1 已装（scoop，`~/scoop/shims/gdb`）。**裁定（2026-11-24 用户）**：str 方法收 u32str 实参 / int·float·ord·re·json·open 放开 / `u"..."` 字面量——**均不实施**；`PYL_T_U32STR` 维持报 `PYL_T_OTHER`。

**验收**：修复后 apicheck+release 双构建注入复扫（步长 1+POISON）shim 变体 14200..21000 零崩溃零法证（残余 4 点=json OOM 点预期 MemoryError 输出差异）；gdb 原腐坏点 3/3 干净；官方全清重建 release 门禁全绿（套件 125/125、单测 112/112、check 含 R5b、ext/mod/setuptools、stress 全套件、324/325/020 stress+poison 逐字节一致）。

**校验规则提案→✅已实施（2026-11-24 同日续轮，用户裁定"选择 A-R11 按建议实施"=全项+R11，commit d8c0b2e）**：① trav_check **R9 元组实参窗**（`// notupin:` 豁免；保护事件含栈槽再写 `stack[..]=`——spawn 的 pin 槽复用形态）+**R10 unpin 后使用**（`// nouse:` 豁免；🔴降噪四件套=形参跳过/重定义与 VM_CASE 分支截断/8 行距离钳/unpin-使用间须真有分配点——`list_push/dict_set` 内的 realloc 也是分配点，漏配它则 rsplit 检测力归零）+**R11 半建窗弱形态**（`// noclear:` 豁免；非字面量字段写=构造完成（n_create_class 形态）/return 逃逸=终结/FUNC_WHITELIST；🔴内联尾部槽 upvals[0] 非命名字段**抓不到**=记档边界）——七规则存量零命中+历史样本检测力全验证（make_exc/zip vals/rsplit/coroutine）；② check_ptr_hygiene **P4** + 🔴**顺带修 `function_spans` 命名空间盲区：原只认深度 0 起点——`namespace pyl{}` 内全部运行时代码从不入跨度，P1/P3 自诞生空转报 0 是真空**（改任意深度开跨度+起始深度闭合；判空正则须认限定名前缀 `co->stack`/`vm.gc.guard_snap`）；③ nth_sweep 四开关（--poison/--repeat/--forensics/--auto-window；🔴auto-window 二分=找**最后一个有效应**的 N，首版方向写反）。**首战战果（静态规则直接抓出五存量真缺陷全修）**：osp_splitext 两 fresh 子串跨元组 ctor/threads 注册 Native `n->name` 先赋值后清字段（emergency traverse 读垃圾）/new_prim_type_with_base 同型（防御）/**list·bytearray 步长切片删除 `bool* drop` 裸 alloc_fn 失败即 memset(NULL) 崩溃 ×2** 改 pyl_realloc_checked；P1 支配集补 codec_err·zthrow 无返回消两误报；precall·pylV_execute 生成器路径 la 加 `// nouse: la 已由 g->gen_args 持有`（别名根豁免注记范式）。

**R12 指针置空纪律（2026-11-24 续，用户指令"编码规范 §8 检查"，commit 6e92591）**：规范预留执法位落地 trav_check——两 clause=局部裸指针声明未初始化（`// noinit:` 豁免；static/thread_local 零初始化免；🔴盲区=预处理行 `goto *disp[op]` 宏体与语句形 `return *this;` 的 `*` 解引用不判）+ 释放后未置空且非尾部（`// nonull:` 豁免；尾部豁免；后续仍引用归 P1 不重复报；换持认）；首战整改 34 处存量（19+15）。🔴批量整改教训=**行内注释修复吞同行余下声明**（`Value* items; uint32_t n;` → `n` 被注释掉编译红——多声明行须拆行；🔴批改后套件跑在旧二进制上"全绿"是假绿，须确认 relink 真成功）。

**Why:** 首例"validate 不受布局掩盖"的取证路径 + make_exc 异常构造窗族，后续同类中止可照此三板斧（validate 扫点→观察点抓写入→断 emergency 取栈）。
**How to apply:** 相关 [[pyonlua-u32str-round]]（六处 OOM 窗与 NTH 方法论）、[[pyonlua-hardening-validate-round]]（validate 基建出处——"stress 不显影分代洞、validate 才是显影位"再次验证）。

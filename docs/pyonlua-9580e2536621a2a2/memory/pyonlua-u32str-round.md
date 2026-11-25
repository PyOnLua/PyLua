---
name: pyonlua-u32str-round
description: ✅2026-11-24全量交付：u32str内建UTF-32类型（文本等价str/O(1)索引）+str填充strip格式化码点单位化+顺带修六处存量OOM构造窗；NTH注入扫描方法论五教训；遗留=GC中止未定谳+json
  OOM映射
metadata:
  node_type: memory
  type: project
  originSessionId: sess_f0ee92a4-e400-4bcf-b530-38f98315f200
---

# u32str 轮（2026-11-24，全量交付）

**交付**：① 内建类型 `u32str`（`T_U32STR`/`PK_U32STR` 尾插；`struct U32Str{hash;len;uint32 data[]}` 24B头+4B/码点，不驻留）——与 str **文本等价**：hash=同文本 UTF-8 字节 FNV（构造时码点流出、不存 UTF-8）⇒ dict 键/set 互通；`==`/序/`in` 跨型双向；`+` 任一侧提升；`u % args`/`u.format()` 产 u32str；serialize 线标 `'U'`。新文件 `src/core/u32str.cpp` + `src/runtime/u32str_methods.cpp`（37 方法=与 str 同名同集合，实参收 str|u32str——TArg 栈缓冲 64 码点）。② 同轮（用户裁定）str 码点单位化：zfill/ljust/rjust/center 宽度、strip(chars)、format 与 %s/%r 宽度精度、'%c'（底座 `pyl_str_cplen`/`pyl_str_cp_to_byte`，string.cpp）。🔴 center=pad/2+(pad&w&1) 而 format `^`=pad/2——CPython 里**两条不同规则勿统一**（首版凭印象统一过，325 对拍抓获撤回）。③ 顺带修六处存量 OOM 构造窗（全部基线二进制复现确认）：str 切片偏移表裸 alloc 不判空（基线 85 崩溃点主因）/ rsplit 回拷前提前 unpin（元素变 `<object>`）/ list.sort 四缓冲先建完再挂根（sorted **随机错序**~1/4 概率）/ sorted·reversed 迭代器无根/ pyl_new_coroutine 半建（memset 治）/ pyl_make_module_fn upvals[0] 未清。

**裁定来源**：互操作模型（文本等价+自动提升）/最小互通边界/无字面量/等 decimal 落地后开工——四问未获答按推荐默认实施。**后续裁定（2026-11-24 同日，用户明示"均不实现"）**：str 方法收 u32str 实参（`'abc'.find(u)` 恒 TypeError）、int/float/ord/re/json/open 放开收 u32str、`u"..."` 字面量——三项终态不实施勿再提议；仅插件 ABI `PYL_T_U32STR`（现报 `PYL_T_OTHER`）仍开放。[[pyonlua-excluded-features]] 的 UTF-32 排除已修订为"仅指 str 内部改宽存储"。

**🔴一般化裁定（2026-11-24 用户指令，长期 API 设计约束）**：u32str **仅作为普通功能类**——与其它模块的交互一般**不考虑**采用该类型做参数（除 str 类自身方法族外），非特殊情况**字符串参数统一只使用 str 类**。今后新增/改任何模块（native 或脚本）的字串参数位：默认只收 `str`，收 u32str 须当特例单独说明理由（csv 轮 `_csv` 已按此执行：dialect 参数/行串只收 str）。

**验收**：suite 125/125（+324 手冻：前段 43 行 CPython `class u32str(str)` 垫片对拍零差异+325 CPython 生成逐字节一致；既有 .out 唯一变化=090 第24行 center 规则）、单测 112/112、check/apicheck/stress 全绿、NTH 终扫（步长1+POISON）练习脚本 11901 点与 324 四段 31601 点零崩溃。基准：len>100×/索引21×/切片30×/find 40×；str 侧 str_dict·method 持平、fib 噪声内。

**🔴 NTH 注入扫描方法论（本轮最大方法论产出，防再犯）**：① 窗口须覆盖脚本体——stdlib 文件化后引导段≈1.42 万次分配（工具注释"~6000"旧值），首轮扫 7800-14000 全在引导段=假绿（两脚本统计逐项相同即破绽）；② 必须叠 `PYLUA_GC_POISON=1`（Win free 不投毒，悬垂读到旧值被掩盖），勿开 `PYLUA_GC_GUARD=1`（guard_snap 中止=假阳性）；③ 概率性异常须同 N 重复（sort 错序 1/4）；④ 归属三方对照：同形纯 str 变体+改动前基线二进制逐点比对——🔴 变体须首行 `u32str = str` 垫片并先确认基线跑通（只替换 `u32str(` 会漏裸名→第88行 NameError 中止=对照只盖了前 87 行的假对照）；⑤ `gc.freeze` 窗内路径免疫（gc_alloc 失败直接抛不 emergency）——读代码看出的窗口先查冻结窗，**现象吻合≠归因**（GC 中止两次被"对上"均被诊断否定）。trav_check R5 缺口记档：R5 只认脚本重入点，`gc_alloc` emergency 窗亦是 GC 点（sort/sorted 漏报根因）。

**遗留**：(a) GC 中止 + (b) json OOM 映射 + (c) R5 缺口——**三项均已于同日后续轮解决**（(a)(b) 见 [[pyonlua-gcabort-forensics-round]] 定谳修复；(c) 即下文 R5b）。会话中两起 0xc0000005=我方扫描驱动遗留进程拆除崩溃，非交付物。

**提交**：`dffce57`（luagc 分支，29 文件 +2145/−73，含 .zcode/plans 一份；未推送）。🔴 提交信息中文乱码教训：`git log | head -c N` 字节截断会让回显解码误判成 GBK 乱码——用 `git log -1 --format=%s | python` 验证字节（E5 85 A8…=UTF-8 正确）即排除存储问题，纯显示假象。

**同日后续轮（遗留 1/2/3 解决，2026-11-24，用户指令"先解决 1 2 3"）**：
- **② json OOM→MemoryError ✅**：stdlib.cpp dumps 侧（原 :1297）`EXC_VALUE→EXC_MEMORY "json: dumps failed (out of memory)"`；loads 侧（原 :1330）按 `err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION`（yyjson 枚举=2）分流 → `EXC_MEMORY "json: out of memory"`，其余仍 ValueError（解析错误路径不变）；注入点实测两处均变 MemoryError。
- **③ trav_check R5b ✅**：新规则=fresh 构造物活跃窗内、保护事件前**再次构造分配**（`= pyl_new_{list,dict,set,bytearray,u32str}(`）即报（gc_alloc emergency 窗=GC 点）；并修"无重入调用整函数跳过"缺口；边界记档=pyl_new_tuple/pyl_str_new 同类窗暂不纳入。**首战抓 4 处真窗口全修**：m_set_symdiff_update(drop)/os_walk(dl·fl 每轮建即钉)/vm.cpp inplace_set_binop(keep)/**pyl_arith OP_MUL 的 tmp 下放 list·tuple 分支**（原顶部预建=bytes 分支 bytearray ctor 窗无根+str/u32str 路径白建）。🔴 行级检查不认分支互斥：同名局部（两 bytes 重复分支的 out→bout/rbout）会把窗口拉过死代码——独立命名即收敛。检测力验证：对历史 list.sort 形态样本报 3/4（第 4 个建即钉=语义正确）。
- **① GC 中止定谳 ✅**：根因=`pyl_make_exc` 的 args 元组构造窗扫 fresh 消息串（0xFEEEFEEE 死指针入 args[0]）+ 同族五窗修复（解包 head·tail/zip vals·iters/map iters 前段/os.walk 根串/stat 大整数条件 pin）；取证三板斧与 gdb 掩蔽教训详见 [[pyonlua-gcabort-forensics-round]]（commit 1adafd0）。

**Why:** 首个"并立新文本类型"范式（布局/hash 互通/咽喉点一行式分支/两新文件集中），后续 widening 类型（如未来 bytes 变体）可照此复制。
**How to apply:** 相关 [[pyonlua-str-slice-utf32-qa]]（三低成本优化仍待拍板）、[[pyonlua-excluded-features]]、[[pyonlua-nth-closeout-round]]（NTH 工具旧窗口值勘误已写回 tools/nth_sweep.py 头注）。

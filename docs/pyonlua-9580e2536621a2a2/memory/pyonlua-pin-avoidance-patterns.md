---
name: pyonlua-pin-avoidance-patterns
description: ✅2026-11-25 已交付（去句柄化轮，用户指令；已提交 eb9e12a，分支 luagc 未推送；33 文件 +3798/−917）：gc_pin/gc_unpin 收成"传不钉 + RootScope 作用域"两句话模型——裸 pin 441→10 行（只剩 R16 例外清单三处）、传参类 pin 退役约 50 个调用、出参句柄退役、门禁 R16/R17/R18 + 对照 22 条；只跑了基础档且全绿（stress/POISON/NTH/动态审计/性能未跑——续作先问是否补）；🔴返回下标的接口必须用专用类型；咨询留档 .zcode/plans/pin-pattern-qa-20261125.md
metadata:
  node_type: memory
  type: project
  originSessionId: sess_b16fc9e5-0ad5-4601-b09d-362507e90a82
---

2026-11-25：用户先问"gc_pin / gc_unpin 心智负担太大，有没有模式可以避免"→ 只读咨询 + 计划 → 用户指令执行（原话"测试因为太耗时间，只做基础测试，先不做压力、投毒等测试"）。**本会话就是实施者，已跑完，勿重复实施。用户指令提交后已提交 `eb9e12a`**（分支 luagc，**未推送**——该分支没有配置上游；33 个文件 +3798/−917：30 个改动 + 3 个新增——`tools/r16_r17_controls.py`、`.zcode/plans/pin-pattern-qa-20261125.md`、`.zcode/plans/plan-sess_b16fc9e5-….md`，后者是批准计划时工具自动存的，沿用 ".zcode/plans 历来入库" 的惯例一并收编）。上一提交是 5b14207。机制文档在 `docs/内存管理.md` §5–§7，规范与教训在 `docs/编码规范.md` §10，交付记录在 `docs/已知问题.md` 顶部一节。上一轮记录见 [[pyonlua-pin-cleanup-round]]。

**交付终态**
- **两句话模型**：① 传出去的不归你管——`pyl_call` / `pyl_pcall` / `pyl_resume` 入口先把被调函数与全部实参压栈成根；② 要留的放进作用域。
- **`RootScope`**（`src/pyl.h`）：构造记当前协程栈水位，析构 `stack_shrink_top(co, wm)`；`keep(v)` 钉住并返回原值（可内联取指针）；`slot(v)` 返回专用类型 `RootScope::Slot`，配 `set` / `get` 管会换值的槽。使用域同守卫：native 与宿主层；禁入调度循环与"本地 setjmp 且落点后继续执行"的函数。循环里每轮的临时值开轮内作用域，否则栈随迭代增长。
- **数字**：`gc_pin(` 211→6 行、`gc_unpin(` 230→2 行（含 `_frame` 共 10 行）。`RootScope` 70 / `PinGuard` 69 / `Rooted` 55 / `IterGuard` 26。`notneedpin` 标记 861→867。
- **R16 例外清单**（`tools/reentry_map.py` 的 `RAW_PIN_ALLOW`，清单项失效同样报错）：`loadlib.cpp` 的 `x_pin` / `x_unpin`（插件 C ABI）、`methods.cpp` 的 `m_list_sort`（本地 setjmp）、`vm.cpp` 的 `pylV_execute`（调度循环 `NEWDICT`）。
- **门禁**：trav_check R16（裸 pin 例外清单）、R17（只传不留）、R18（调用入口前序只许调白名单函数）；`tools/r16_r17_controls.py` 22 条阳性 / 阴性对照，已接进 `./build.sh check`；提交消息走 `-F 文件`（含中文与特殊符号，别走命令行内联）——🔴 `build/tmp/commit_msg.txt` 是以前某轮留下的旧消息文件，Write 会因"文件已存在未读"而失败，改用新文件名；R5 / R6 / R9 把 `RootScope` 的 `keep` / `slot` 认作保护事件。
- **APICHECK 新断言**：`vm.reentry_seq`（进入 `pylV_execute` 与 `gc_check` / `gc_minor` / `gc_full` 时自增；`pyl_call_kw` / `pyl_resume` 成根后断言未变）、`RootScope` 析构（协程未切换、水位不倒挂）、`gc_unpin` 句柄越界。
- **出参句柄退役**：`dec_operand_or_null` / `re_arg_pattern` / `coerce_setarg` 改按值返回、调用方放进作用域；"句柄 0 = 未钉"哨兵清零。
- **顺修两个存量残留**：`stdlib.cpp` POSIX 分支引用已删的 `pin_o` / `pin_e`（🔴本机 Windows 编不到，未实机验证）；`rt_register_csv` 四个无句柄 pin 从不回收。
- **验证**（只有基础档，均通过）：release 构建、六个嵌入示例 OK；`./build.sh check` 全绿；套件常态 130/130；单测常态 273/273（原 254 + 新增 `root_scope` 19 条）。另跑了一次 apicheck 档的构建 + 套件 + 单测，同样全过、无断言触发；之后 release 已重建并复测。

**用户裁定（勿重问）**：落地范围 = 全量迁移；只做基础测试；不提交不推送，除非要求。

**🔴 教训**
1. **返回下标的接口必须用专用类型**：`RootScope::slot` 首版返回裸 `uint32_t`，迁 decimal 时写成 `Value va = scope.slot(..)`——下标被隐式拓宽成 `Value`，编译通过，套件里一段错误（`dec_eq_values` 解引用一个小整数）。改成 `RootScope::Slot` 后同类误写直接编译失败。
2. **"咽喉点内置 pin"的理由不成立**：那些 pin 保护的值正是被调函数入口立刻压栈的实参，纯开销。
3. **"只传不留"只认直接传给调用入口**：`dict_set` / `pyl_hash` / `pyl_strvalue` 这些内核原语不承诺替调用方保活实参——插件 ABI 的 `x_dict_set` 三个 `PinGuard` 为此保留。
4. **R17 的判定必须可证明**：`pyl_eq` 钉的是 `a`，真正跨重入使用的是早先派生的裸指针 `oa`——按"被钉值活窗里没再用"判会误报，照着删就重新引入 UAF。两条同时成立才报：被钉标识符除定义外只出现在调用入口实参位，且活窗内没有别的重入点。覆盖面刻意收窄。
5. **仓内行尾混存**：`object.cpp` / `decimal*.cpp` / `regex.cpp` / `serialize.cpp` 是 CRLF，其余 LF。批量替换脚本须按文件实际行尾自适应（`build/tmp/apply_edits.py`：每条断言原文恰好出现一次，对不上整批不落盘）。抄原文要逐字核对——本轮四次因抄错一个字被断言拦下。
6. **以 `\` 续行的宏体里禁用 `//` 注释**：行注释以反斜杠结尾会把下一行卷进注释。
7. **分类器把调度循环切成嵌套 `VM_CASE` 块**：按行归属函数时要往外找真实函数（R16 首跑把 `NEWDICT` 报成"不在清单内"）。
8. **新门禁必须带阳性 / 阴性对照**：R17 对照跑通后首跑真实代码，抓出 `csv_writerow_val` 一处存量冗余。
9. **R5 / R6 的保护事件不能放宽**成"窗口里有任意 `keep`"——`keep` 实参里出现该变量才算保护，否则漏报。
10. `tests/test_all.cpp` 的 22 处裸 `gc_pin` 没迁（R16 只扫 `src/`）。

**遗留（如实记）**
- stress、POISON、NTH 细扫、notneedpin 动态审计、性能 A/B 都没跑（用户指示）。`pyl_cmp` 等热路径去掉冗余 pin 后的性能没有受控数据。
- POSIX 分支的两行修正未实机验证。
- 计划里的新 suite 用例（钩子里触发 GC、操作数只存 native 局部）没加。
- 读码推断、未复现的两条：`Engine::env_` 不在根集；`gc.user_pause` 没有落点恢复。
- 咨询记录（含三份子智能体报告全文）在 `.zcode/plans/pin-pattern-qa-20261125.md`（未跟踪）；续作查该文件，勿重派勘察。后续追问见 [[pyonlua-auto-root-nursery-qa]]。

**Why:** 历史事故几乎全在"配对 / 句柄"这一侧（槽被换值、提前 unpin、误删真 pin、句柄 0 哨兵），而"要不要 pin"这一问大半白问；用户要的是结构性消除。
**How to apply:** 写 native / 宿主临时根按内存管理 §5 两句话模型，不直接写 `gc_pin` / `gc_unpin`；改 pin 相关代码后跑 `./build.sh check`。续作先问用户是否补跑压力档与性能 A/B。改 `docs/*.md` 时引用代码写函数名不写行号。关联 [[pyonlua-pin-mechanism-qa]]、[[pyonlua-antirecur-impl]]、[[feedback-small-steps-visible-progress]]。

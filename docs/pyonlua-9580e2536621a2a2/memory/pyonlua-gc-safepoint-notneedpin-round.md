---
name: pyonlua-gc-safepoint-notneedpin-round
description: ✅2026-11-24/25 交付（工作区未提交，勿重复实施）：移除 emergency 回收→"GC 只在安全点发生"+预置
  MemoryError 单例零分配直抛+重入分类器 tools/reentry_map.py+notneedpin 标记+trav_check
  R13+gc.disable/enable；🔴18 条教训（哑槽越界写/条件重入按键实参/微基准布局敏感/Bash 反斜杠折半等）；
  🔴当时报的"审计零命中"不成立，遗留项已由 pyonlua-pin-cleanup-round 清掉
metadata:
  node_type: memory
  type: project
  originSessionId: sess_ab0e597f-7394-429a-8f8e-c5e218585931
---

2026-11-24~25 用户指令"实施 计划"两份（预置 MemoryError 单例；重入分类+notneedpin 标注+配套移除 emergency 回收）。全部落在工作区 **未提交**：39 个文件修改 + 新增 `tools/reentry_map.py`、`tools/notneedpin_audit.py`、`tests/suite/328_gc_disable.{pyl,out}`、`benchmarks/bench_nativecall.pyl`。机制说明在 `docs/内存管理.md`（已按终态更新），逐项记录在 `docs/已知问题.md` 顶部两节，规范在 `docs/编码规范.md` §9。

**交付终态**
- 分配失败不再 emergency 回收：`pyl_throw_oom` 直抛 `vm.mem_err`（`rt_run_prelude` 建、常驻根、per-VM），置 `gc.oom_pending`，下个安全点补一次 `gc_full`。bigint 十个 freeze 窗删除。
- 展开路径零分配：`vm.tb` 走 `StrBuf.nofail`（扩容失败只截断，冷路径 `sb_grow` 不内联）；单例跳过 `__traceback__` 快照与隐式 `__context__`。
- `ics_at` 侧表分配失败不抛，退化为无 IC 慢路径。
- 分类器 `tools/reentry_map.py`：调用图闭包；条件重入（`dict_get/set` 族）按调用点键实参判定；默认封闭。实测 1370 函数：重入 564 / 不重入 806。
- `// notneedpin` 标记 303 处（只标对外函数）；trav_check R5b 退役、R9/R10 收窄为重入调用+安全点、R13 新增（标记过期/孤立/`REENTRY_CALLS` 交叉校验）。
- `gc.disable/enable/isenabled` + `Engine::gc_disable/enable/enabled`；`gc.user_pause` 是 `uint8`，占 GC 结构体的对齐填充。
- 动态核验 `tools/notneedpin_audit.py` + 宏 `PYLUA_NOTNEEDPIN_AUDIT`（不进任何构建档）。
- 调用尾闸门 `gc_safepoint` 试过无收益，已回退。
- 门禁：单测 184/184（POISON、apicheck+POISON 同）；套件 128/128 × 常态/stress/stress+poison；check 八规则零命中；nth_sweep 执行段 2601 探针零崩溃。🔴"审计零命中"**不成立**：当时的动态核验从未真正跑起来（见 [[pyonlua-pin-cleanup-round]]），不能当证据引用。

**用户裁定（勿重问）**：emergency 全量移除；存量 pin 不动（→ 2026-11-25 用户改令清理，已做）；标注范围——用户曾质疑"闭包外全部标"，本轮按只标对外函数落地（→ 2026-11-25 用户追加"static 函数标记扩展"，已全部标）；单例 per-VM。

**🔴 教训**
1. **本轮引入的越界写**：`ics_at` 降级返回一格哑槽 `vm.ic_scratch`，首版仍 `return &t[pcidx]`，下标 ≥1 的回填写到 VM 结构体之后。常规构建没显形；审计构建段错误、发布构建叠 POISON 显影为字典条目被 ICSlot 的 `kind/valid` 字节覆盖。回归锁 `test_ics_scratch_oom`。规则：降级路径返回的单格哑对象不得再按下标索引。
2. 分类器把条件重入函数当整函数重入时，`gc_alloc` 经 `pyl_throw→exc_link→dict_set` 进闭包，不重入仅 381；按调用点键实参判定后 806。
3. 分类器把 `__attribute__((` 当未解析调用（新函数一加 noinline 就被判重入、连带 22 个标记过期）——属性要整段剥掉。
4. `--apply` 首版行号漂移：上方插独立注释行后，后面函数按旧行号写，199 处错位并把空行替换掉。修法＝逆序处理 + 写前自检该行确实是该函数签名。清理标记时恢复脚本又丢了行尾标记——标记是工具生成物，清掉重打即可。
5. R13 孤立标记只认标记形态（`//` 之后恰为 `notneedpin`），否则注释里提到这个词就误报。
6. **微基准对布局极敏感**：`bench_nativecall` 上 `gc.cpp` 热点函数整体挪 192 字节就差 5%，而 `vm.cpp`/堆布局扰动只有 ±1.7%。判断语义代价要造中性扰动变体（给 `gc.cpp` 加一个不调用的空函数）取均值，不能拿单次新旧对比下结论。本轮语义代价 ≈ +1.6%，在噪声带内。
7. `StrBuf::need` 并入扩容分支后不再被内联，`put/putc1` 每次写入多一次调用；拆 `noinline` 冷路径后恢复。
8. `GC` 嵌在 `VM` 头部，给它加 4 字节会整体后移 VM 所有热点字段；新字段放末尾或占对齐填充。
9. 构建 HEAD 基线做 A/B：`git archive` 在 autocrlf 下会转换行尾，第三方库 SHA 校验必失败。正解＝复制工作树，再用 `git show HEAD:file` 覆盖改动文件、删掉新增文件。
10. `nm` 在 PE 上要 `-S --size-sort` 才有体积列；Python `subprocess` 要写 `pylua.exe`；探针 exe 必须放在 `build/`（`Lib` 在 exe 旁，放 `build/tmp` 就找不到标准库）。
11. 后台命令回报的 exit code 0 是外层包装的；真实结果看日志里自己写的 `BUILD_EXIT=`（被误导过一次）。
12. `nth_sweep --auto-window` 用 `pass` 量引导段，带 `print` 的脚本装载期延伸到约 14400，默认区间扫不到执行段；移除 emergency 后注入点的常态终局是"干净致命"。
13. 模拟硬 OOM 要用持续失败的自定义分配器（`PYLUA_ALLOC_FAIL_NTH` 只失败一次）；探针里跨 GC 持有的值必须 pin（`gc_full` 后调悬垂函数，白查一轮）。
14. gdb 下不崩的堆布局相关崩溃：给测试程序临时加 `SetUnhandledExceptionFilter` 打印栈帧 RVA，再用 `nm` 符号化；发布构建叠 POISON 是更快的显影位。
15. **Bash 命令文本双反斜杠被折半**：本轮又踩 4 次（`sed`、内联 `python -c`、heredoc 里的 `\b` `\s` `\n` 全失效）。含反斜杠的脚本一律用 Write 写成文件再跑。Edit 工具在文件被脚本改过后要先 Read。
16. 工具写源文件偶发 `OSError: Invalid argument`（`channel.cpp`，疑杀毒或索引占用），幂等重跑即可。
17. （已作废）审计构建曾按帧指针回溯——在 GCC 15.2 mingw-w64 上根本没有帧链，这一版从未检查过任何调用方；现改走 PE 展开表，见 [[pyonlua-pin-cleanup-round]]。"区间表按可执行文件名各一份（套件会以子进程调 `pyluac`）"这一条仍然有效。
18. `256_logging` 一次未复现的偶发 rc=1（30+9 轮全量套件、300 次单跑都没再现），记档在已知问题，原因未知。

**遗留**：2026-11-25 一轮已清（见 [[pyonlua-pin-cleanup-round]]）：存量分配窗 pin 清理、static 标记扩展、`dict_*_str` 变体、GC 内部数组降级、worker OOM 路径。仍剩 `256_logging` 偶发待查。

**Why:** emergency 回收自 2026-11-22 引入后让每个分配点都成了 GC 点，是此后多轮构造窗缺陷的根因族；用户先问"emergency 触发多吗"再定夺（真实运行不触发，只有真 OOM 和注入）。
**How to apply:** 新增或修改内核函数后跑 `./build.sh check`（R13 会拦过期标记），新加的不重入对外函数用 `python tools/reentry_map.py --apply --scope external` 补标；改动分类器后跑一次动态核验。机制细节查 `docs/内存管理.md`。关联 [[pyonlua-pin-mechanism-qa]]、[[pyonlua-tier1-emergency-apicheck]]、[[pyonlua-guard-chokepoint-plan]]、[[feedback-small-steps-visible-progress]]。

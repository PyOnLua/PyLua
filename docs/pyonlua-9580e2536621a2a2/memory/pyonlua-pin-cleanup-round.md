---
name: pyonlua-pin-cleanup-round
description: ✅2026-11-25 交付（已提交 5b14207，分支 luagc 未推送，勿重复）：上轮五项遗留清零——冗余 pin 删 237 处/dict_*_str
  六变体+惰性哈希备注/GC 内部数组失败降级不 abort/worker OOM 走 pyl_pcall_native/notneedpin 标记扩到全部
  861 个不重入函数；🔴动态审计连出四次工具自身错误（三假绿一假命中）→ 改 PE 展开表回溯+fail-closed+阳性对照；
  🔴nth 按旧窗口细扫是空扫（富代码脚本体细扫未跑）、性能 A/B 被用户叫停；16 条教训
metadata:
  node_type: memory
  type: project
  originSessionId: sess_c8afe9d4-9074-49bc-bfa4-2416948f072e
---

2026-11-25 用户指令清掉上一轮四项遗留，追加第五项"static 函数标记扩展"。已提交 **5b14207**（分支 luagc，**未推送**，47 个文件 +3199/−1922；用户原话"终止性能测试，提交文档，提交git"）。机制在 `docs/内存管理.md`（§3.9 降级表、§8 动态核验、§8.1 变体与哈希备注），逐项在 `docs/已知问题.md` 顶部一节，规范在 `docs/编码规范.md` §9。上一轮记录见 [[pyonlua-gc-safepoint-notneedpin-round]]。

**交付终态**
- **冗余 pin 清理**：pin 形态的行 551→314，删 237 处（gc_pin 130、Rooted 75、PinGuard 30、帧级 2），`IterGuard` 31 处没动（跨 `__next__` 的真重入）。工具 `python tools/reentry_map.py --pins`；trav_check 新增 **R14**（活窗内无 GC 点的 pin 即错，豁免 `// keepin:`）。没动的：`decimal.cpp` 操作数 pin、`coerce_setarg`/`re_arg_pattern` 这类被调方 pin 接口、`str_percent_format` 的 rhs。
- **`dict_*_str` 变体**：`dict_get_str/dict_set_str/dict_del_str/dict_find_index_str/set_has_str/set_add_str` 六个（**`set_del` 不存在**）。调用点 368→120。前提是 rehash 不跑用户代码 → `Dict.generic` + 条目块后的哈希备注（`key_needs_memo`：实例/元组/集合/decimal 键）。trav_check **R15** 拦"键显然是 Str* 却调通用函数"（豁免 `// nostr:`）。
- **GC 内部数组不再 abort**：灰栈/记忆集×4/finals/weak_pending/co_roots/strtab 全走 `vm.alloc_fn` 并降级；`gc.arr_flags` 两个溢出位、`gc_gray_rescan` 补标溢出残留、记忆集溢出则下次 minor 改全量。测试手段 `PYLUA_ALLOC_FAIL_HARD=N`（第 N 次起持续失败）。
- **worker OOM**：新增内核入口 `pyl_pcall_native`（与 `pyl_pcall` 共用 `pcall_land` 落点）；结果文本放 `malloc` 缓冲；OOM 单例直接取字面量 `"out of memory"`。
- **标记扩到 static**：861 个不重入函数全带标记（函数总数 1402：重入 541 / 不重入 861）。`--apply --prune --scope all` 机械摘过期标记。`--dump-marked` 取代了 `--dump-names`。
- **动态核验终态**：回溯走 PE x64 展开表；审计构建 fail-closed；区间表按"文件 + 行区间"对定义；`tools/notneedpin_audit_run.sh` 自带阳性对照。覆盖：852 个标记名里 826 个有独立符号（889 个区间），26 个被内联/模板归属名不在范围。
- **门禁**：审计阳性对照 engaged、正式核验零命中（套件常态/stress 130/130、单测 254、六个嵌入示例）；单测 254/254/244（常态/POISON/stress+POISON）；套件 130/130 × 三档；apicheck 单测 254×2 + 套件 130/130×2（validate 失败 0）；check R1–R15 零命中；nth_sweep 装载段与粗扫零崩溃。
- **没做完的两项（如实记）**：① nth 富代码脚本体（约 13945–48800）步长 1 细扫**没跑**（约 40 分钟）；② 性能 A/B 被用户叫停，只有 `bench_nativecall` 有完整受控数据：新版 −4.9%（中位数，HEAD 同旗标构建为基线），四个布局扰动变体比新版再快 1.9%–3.4%，无回退；其余基准无受控数据。

**用户裁定（勿重问）**：dict 方案选"惰性哈希备注"；标记范围扩到 static；"不提交、不推送，除非你要求"；ASan 档默认不跑。`_str` 变体不调实例键 `__eq__` 是批准方案时同意的有意收窄。

**🔴 教训**
1. **动态审计连出四次工具自身错误，方向都是"看起来通过"**：(a) 区间表命名 `<exe>.ranges`，加载器找的是 `<名>.ranges`，找不到只打一行 stderr 就裸跑；(b) GCC 15.2 mingw-w64 上 `-fno-omit-frame-pointer` **不生成帧链**，帧指针回溯第一步就断；(c) `RtlVirtualUnwind` 在 x64 是 **8 个参数**，按 7 个调用时第 8 槽是栈残值，展开器往它指向的地址写回指针，堆头被写坏——症状是 HIT 行没输出、`abort` 之后才冒 `Invalid heap signature`，像 abort 自己出错；(d) 区间表按裸名对符号，分类器记析构时去掉了 `~`，`~IterGuard` 的标记对到了构造函数 `IterGuard::IterGuard`（调 `pyl_getiter`）→ 假命中；另有 20 多个同名异函数区间。**检测手段的"没报"和"没跑"外行看来一样**：新增检查/核验/门禁类工具，同批交付阳性对照和 fail-closed 行为。
2. **一键脚本自己也错了四次**（目录被 shell 占用致 rm 失败、两个未定义变量、统计口径把 HIT 行算成异常）。脚本要跑通阳性路径才算验过；bash 脚本开头 `set -u` 能让未定义变量立刻暴露。
3. **"pin 删多了"stress + POISON 拦不住**：误删 3 处真需要的 pin（`repr_impl`/`pyl_strvalue`/`json_to_yy` 各自的递归调用间），三档照样全绿。发现靠修正后的工具重扫"清理前"的快照。
4. 分类器盲区：直接递归调用自己、调用本函数内定义的 lambda，原来不算重入点（已修）。
5. pin 句柄可能另有用途（往 pin 槽回写、经出参转交调用方）——不能按普通配对机械删。
6. 构建是 `-fno-exceptions`：计划里写的 `try/catch(std::bad_alloc)` 编译不过。
7. 单测里手搓的 `Function` 必须初始化 `kw_defaults`：缺省时 stress+POISON 下 20–30% 概率段错误（堆布局相关，难查）。
8. 用 `RtlCaptureContext` 回溯：返回地址按 **Rip−1** 查展开表和区间（call 是某函数最后一条指令时，返回地址等于下一个函数的起点）；`RtlLookupFunctionEntry` 返回 NULL 即叶函数、到此为止。
9. addr2line 报的路径带反斜杠和 `..`（`D:\...\src/runtime/../core/x.h`），要 normpath 后做后缀匹配；构建没带 `-g` 时只报裸文件名 `x.cpp:?`。libstdc++ 里的 `next`/`read`/`wait` 等同名符号（`rwlock.c`）要排除。
10. "变体与通用函数无可观察差异"的说法是错的：同桶与否取决于哈希位，小字典有概率撞上。文档要如实写"有意收窄"。
11. 两个 drain 在 `gc.freeze++` 之后有可抛点，抛错会越过 `freeze--` → 该 VM 的 GC 永久关闭（读码发现，已把容量和 `"__del__"` 备在 freeze 之前）。
12. 做 A/B 前基线副本被二分实验改脏过（4 个文件）：先逐文件对 `git show HEAD:` 再重建。
13. 快速构建的源码副本必须连 `third_party` 一起拷（头文件走相对路径）；会话 shell 停在 `build/tmp/audit` 里会让脚本的 `rm -rf` 报 Device or resource busy。
14. 本 VM 的 `gc.collect()` 返回 None（CPython 返回回收对象数），写探针脚本别对它取 `len()`。
15. **nth 窗口随版本漂移，"全绿"可能是空扫**：引导段 ≈13945、默认代码总分配 ≈1.4 万；按上一轮的"执行段"窗口 14300..17000 步长 1 扫了 2701 个探针全是"PASS-自愈"＝注入点根本没触发。扫前先粗步长（25~250）找"干净致命→自愈"的边界；要扫 GC 数组增长/终结器/弱引用，用会造几万次分配的富脚本（实例键字典/`__del__`/weakref）。
16. **基准输出分辨率和 A/B 脚本自检**：现有 `bench_str_dict`/`bench_method` 只打 3 位小数、单项约 20ms，判不了几个百分点（还有取整成 0.000 的）。A/B 脚本先用两个 exe 把解析、汇总走通再开始计时——本轮脚本连错三次（输出格式/除零/汇总的键），每次白等一轮 2–4 分钟，用户随后叫停了性能测试。

**遗留**：`decimal.cpp` 操作数 pin（分类器因 90 个未解析的本地 lambda 名把整条 decimal 链判成会重入，证明不了冗余）；26 个带标记名无独立符号不在动态核验范围；富代码脚本体 nth 步长 1 细扫未跑；完整性能 A/B 未做；`256_logging` 未复现偶发。

**Why:** emergency 回收移除后分配点不再是 GC 点，只为"跨分配"设的 pin 成了纯开销；用户要求清掉并各留一道防再发闸门。
**How to apply:** 改分类器或批量调整调用关系后跑两遍：`bash tools/notneedpin_audit_run.sh --positive pyl_hash -fno-inline -fno-optimize-sibling-calls`（必须 engaged）和 `bash tools/notneedpin_audit_run.sh -fno-inline -fno-optimize-sibling-calls`（必须 AUDIT PASS），各约 2–3 分钟。新增不重入函数靠 `./build.sh check` 的 R13–R15 拦。关联 [[pyonlua-pin-mechanism-qa]]、[[feedback-small-steps-visible-progress]]。

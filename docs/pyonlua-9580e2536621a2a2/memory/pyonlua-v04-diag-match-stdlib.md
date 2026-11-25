---
name: pyonlua-v04-diag-match-stdlib
description: v0.4 诊断脱敏/match-case/注解/stdlib 五模块的契约、教训与门禁口径
metadata:
  node_type: memory
  type: project
  originSessionId: sess_aaebf5c1-2d6c-4541-ae80-99b1fa437a52
---

PyOnLua v0.4（2026-11-19）四项交付完成；同轮按用户架构裁定 **toml/csv/hashutil 由 native 改为脚本库**（内嵌 PyLua 源，prelude.cpp raw string，与 itertools 同机制）。门禁 122 单测 + 21/21 套件 + stress 21/21 + embed/readme/mods + --strip 四组合输出一致；native→脚本库迁移 155/160 输出逐字节不变。

**架构原则（用户裁定，后续遵循）：非核心功能一律走语言库（脚本实现）**——纯文本解析/纯计算不进 C++ 内核；native 仅限平台依赖（datetime=时间、os/os.path=文件系统）与性能关键项。**例外裁定（技术方案 D9，已记入技术方案决策表/语言规范/使用说明/stdlib.cpp 头注释）：json 与 re 保留内置实现，效率优先，不迁语言库**（json 为数据交换热路径）。新增标准库功能先问：能否用 PyLua 源写？性能热路径（编解码/解析扫描类）除外。

**json 现状（2026-11-19 评估，供 yyjson 决策与后续改进）：**
- 手写 C++ native（stdlib.cpp ~220 行，零第三方库）；`loads` 解析首值后**不检查尾部残余**；自引用容器深度 64 截断静默出 null；tuple→list 单向、非 str 键 `str()` 化、set/实例走 `__str__` 降级不可还原；**数字全过 strtod——`loads('9007199254740993')`（2⁵³+1）丢精度**
- **json 在套件中零覆盖**（无任何 .pyl 用例）——语义升级无冻结期望风险，但也是待补测试窟窿
- 项目无通用对象序列化：无 pickle/marshal；实例/闭包/生成器状态均不可序列化（.plc 只序列化编译产物 Proto，常量仅 int/float/str）
- **yyjson v0.13.0（2026-09 最新）引入评估已完成、待用户拍板执行**：MIT/ANSI C89/单 .h+.c/零依赖/`yyjson_alc` 可接 vm.alloc_fn/int64 精确读写（顺带修 2⁵³ 失精）；非 drop-in 需 ~200 行桥（键 str 化/`__str__` 降级/深度截断/gc_pin 留在桥侧）；成本 = 首个第三方 vendor（third_party/ + 版本锁）+ 首个 .c（build.sh 加 gcc 步、CMake enable_language(C)）；浮点打印需对拍 yyjson dtoa vs dbl_repr（不一致可用 raw number 保 dbl_repr 输出）

**契约（后续开发须遵守）：**
- `Proto.cols`（uint16/条）仅源码编译路径存在，`.plc` 反序列化恒 nullptr——运行时消费必须判空；**不入序列化**（格式零变更）
- `pyl_serialize(..., strip)`：source→`<script>`、module_name→`<module>`、行号清零但**保向量形状**；函数名保留（运行期错误消息需要）
- match 编译产物只用既有指令 + 4 个内部 native：`__match_seq(v,nmin,nmax)`（nmax=-1 任意上界）、`__match_map(v)`、`__match_attr(obj,name)`（缺失→驻留哨兵串 `"@__match_missing__"`，codegen LOADK 同串 ISID 比对）、`__match_star(seq,before,after)`
- match 语义 quirk（已记录语言规范 §3a）：重复捕获名不报错（CPython SyntaxError）；类模式无 `__match_args__`；映射键仅字面量字符串；序列模式仅 list/tuple
- `collect_bound` 必须下钻 NK_Match（模式捕获 + case 体赋值入函数绑定集）——新语句节点接入时**检查绑定预扫描是否需要新分支**
- `import a.b` 未命中文件时的 fallback：父模块属性即子模块（native 子模块如 os.path 的通用解）

**教训：**
- **`range(start, stop[, step])` 迭代忽略 start**（iter_builtin_next T_RANGE 把 0 基计数 pos 当值产出并按值比 stop；单参 range(N) 因 start=0 自 v0.1 掩盖，全测试零覆盖）——脚本库 sha256 的 `range(16,64)` 消息调度暴露（全部输入哈希退化为同值）；修为 pos 当索引 + range_count 计数，套件 165 回归。**教训：语言内建语义缺口会被"恰好 start=0"的用例掩盖，写库/写测试须覆盖双参形态**
- **PyLua str 是字符级语义**（len/下标/迭代按码点：`len('中文')==2`），不是字节——字节级哈希/编码须先 `_utf8bytes` 展开（hashutil 内有）；C++ native 时代按字节实现，语义差异靠 `sha256_hex('中文')` 向量对拍抓出
- C++→脚本移植验证法：内嵌源提取为 .py 在 CPython 直跑（算法正确性）+ PyLua 运行对拍（语义缺口）——range bug 即此法定位（同源码 CPython 对/PyLua 错）
- 函数内变量重绑会波及闭包（sha256 round 的 `b=h[1]` 需改名 `b2` 避开闭包读的字节表 `b`——同帧作用域共享）
- lexer 预存在死循环：未闭合括号+EOF，`at_line_start=true` 与 `paren_depth==0` 守卫互锁（v0.1 起）——本轮诊断测试首次踩到；修为 outermost_open 状态追踪报 `'(' was never closed`
- `sb.put(vm, "\n[", 3)` 把字面量 NUL 拷进缓冲（"\n[" 是 2 字节）——put 定长参数须逐对复核
- StrBuf::put 长度、localtime 类型、SHA-256 digest 越界写——编译不报错静默错，**新模块一律先跑公开测试向量**
- gc_pin 只在脚本重入点必要（pyl_call/pyl_strvalue/自定义迭代），纯 C 分配链不回收（gc_check 仅指令安全点）——脚本库天然无此负担（GC 正确性由 VM 保证），这也是语言库路线的隐性收益
- 套件 runner 要求 rc==0：traceback/语法错误格式无法进套件 → 冻结进 docs/实施报告"诊断形态样例"

**Why:** v0.4 的序列化兼容（cols/strip 不改格式）、match 底层 native、"非核心走语言库"架构原则是后续所有版本的地基；教训条目全是静默错误模式。
**How to apply:** 新增标准库功能默认写 PyLua 脚本库（prelude.cpp run_script_module），平台依赖才进 native；改 Proto/序列化保持 cols 不入流；动 match codegen 校验 collect_bound 同步；新模块先跑公开向量 + CPython 同源对拍；套件测试只能覆盖 rc==0 路径。相关：[[pyonlua-v031-re-callic]]、[[pyonlua-v036-pipeline]]

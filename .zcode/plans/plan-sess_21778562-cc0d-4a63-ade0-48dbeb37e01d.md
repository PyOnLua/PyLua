# 以《c++与pyl的互操作规范》为基准的代码完善计划

## Context

任务：按 `docs/c++与pyl的互操作规范.md`（语言选择决策表 / 约束#1 粗粒度调用 / §5 性能原则 / §6 不允许两套实现 / 约束#2 边界不影响接口）审查当前项目代码，列出可完善项。三路审计已完成（C++ 原生面全量盘点、stdlib 45 个 .pyl 调用模式全扫、两层重复与边界泄漏核查）。

**总评**：分层架构健康——九对"内核+前端"嫌疑（re/random/os/functools/csv/base64/decimal/codecs/heapq）全部真转调，无两套业务实现；既往裁定（json/re/os.path 五热函数/_decimal/_csv/ctypes 等留 native）台账清晰、本计划不翻案。可完善项集中在四类，另有一组迁移候选。**各项独立可裁剪**，批准时可指定只做其中一部分。

---

## 可完善项清单

### A 组：补原生批量原语（依据：决策表"高频小函数→C++"+ 约束#1 粗粒度）

| # | 项 | 现状证据 | 动作 | 优先级 |
|---|---|---|---|---|
| A1 | **bytes 方法族补齐**：join/replace/upper/lower/startswith/endswith/split | bytes 原生方法仅 decode/hex/find/rfind/index/rindex/count（methods.cpp:3018-3033）；致 8 处脚本 workaround：io.pyl:146 与 asyncio.pyl:496-498 逐字节切片比较扫行、asyncio.pyl:495 逐包重拼、base64.pyl:139-148/166-171 bytearray 粘合、base64.pyl:155-158 切片比较替代 startswith/endswith | methods.cpp bytes 方法表补 7 方法（参照 str 既有实现），消费点逐步切换 | 🔴高 |
| A2 | str.isidentifier 补原生 + ntpath 切片比较改 startswith | collections.pyl:164-172 逐字符手写 `_isident`；ntpath.pyl:53-58 用 `normp[:1]=='\\'` 切片比较（startswith 原生已存在，pathlib/zipfile 都在用） | 原生补 isidentifier；ntpath 改调用 startswith | 中 |
| A3 | random.randbytes 批量化 | random.pyl:94-96 每字节一次 `_random.getrandbits(8)`（n 字节 = n 次跨语言调用，文件头注释自认"逐字节拼"） | `_random` 内核加 randbytes(n)（内核内循环，单次跨界）；或脚本改 `getrandbits(n*8)` 单次调用（若 int.to_bytes 可用） | 中 |

### B 组：逐元素跨语言调用收敛（依据：约束#1）

| # | 项 | 现状证据 | 动作 | 优先级 |
|---|---|---|---|---|
| B1 | **ctypes 数组批量通道**（最重违例） | ctypes.pyl:525-535/570-572 数组初始化与 `__iter__` 逐元素 `_ctypes.setfield/getfield`，上限 1<<20 元素=百万次跨语言调用 | 评估两条路：memoryview 共享窄通道（memoryview 轮已留钩子，导出计数就位）或 `_ctypes` 批量 setfields/getfields；`from_buffer` 钩子消费 | 🔴高 |
| B2 | _FuncPtr specs 缓存 | ctypes.pyl:754-771 每次调用逐 argtype 重建 specs + 逐实参 _norm_arg；:947-951 每个 CFUNCTYPE 实例 init 重建 | specs 按实例缓存（纯脚本，零原生改动） | 中 |
| B3 | csv Sniffer 降频 | csv.pyl:306-315 每行×127 个 ASCII 字符调一次 `line.count(char)`（O(行数×127)）；:374-400 has_header 内部整个重跑 sniff | 字符集收窄到候选分隔符+整样本 count；has_header 复用已 sniff 结果 | 低 |
| B4 | base64 encodebytes 折行 | base64.pyl:166-171 每 57 字节块一次原生调用+拼接 | 依赖 A1 的 bytes.join 后改块表 join | 低（依赖 A1） |

### C 组：脚本热点（依据：§5 先基准后动；跨语言调用成本）

| # | 项 | 现状证据 | 动作 | 优先级 |
|---|---|---|---|---|
| C1 | **typing @typed 加 memo** | typing.pyl:4029-4056 wrapper 每次调用走 _check→_tnames→_split_top 逐字符重解析注解串，零缓存（已知 ~12µs/次；纯脚本缓存估算可到 ~4.7µs） | 按注解串 memo 解析结果（不触碰 CPython 移植主体，@typed 是本项目自有追加段） | 🔴高 |
| C2 | **io StringIO/BytesIO 底座化** | io.pyl:154-164/123-131 每写一次 `self._b = self._b + s` 全量拷贝（O(n²)）；:146/111-122 readline 逐字节/逐字符扫描（bytes.find/str.find 原生已存在未用） | BytesIO 改 bytearray 底座（bytearray += 原生均摊）；readline 改 find；StringIO 改块表+join 或维持 str 但 readline 用 find。与待批 .pyl 重构计划的基类提取协同（该计划明确不动 write 热路径，本项补性能维度） | 🔴高 |
| C3 | asyncio StreamReader 同款 | asyncio.pyl:495 逐包 `self._buf = self._buf + b`；:496-498 readline 逐字节扫描 | 依赖 A1/C2 同型修复 | 中 |
| C4 | re.pyl 缓存淘汰 O(n) | re.pyl:34-63 命中路径 `_cache_order.remove(key)` 线性扫（MAXCACHE=512） | 改计数/环形淘汰 | 中 |
| C5 | decimal format 去二次方 | decimal.pyl:216-218 零填充 `while` 每补一零重跑 `_group`（近二次方）；:69-118 _parse_spec 每次 __format__ 全量重解析 | pad 后一次 _group；spec 串 memo。改后跑 format 差分（build/tmp/r/ 下差分工具如仍在） | 中 |
| C6 | 逐字符累构字符串 | pathlib.pyl:4-16 `_split_parts`（每次 Path() 构造都跑）、typing.pyl:3944-3960 `_split_top` 均为 `cur += c` 逐字符累构 | 改 list append + ''.join（join 原生） | 中 |
| C7 | functools lru 淘汰 O(n) | functools.pyl:29-43 `_order.pop(0)` | 改尾部索引/双向链思路 | 低 |
| C8 | asyncio _run_once 线性重扫 | asyncio.pyl:198-213 每 tick 重扫全部 _scheduled 并重建列表 | 堆化（async 热路径） | 低 |

### D 组：C++→pyl 迁移候选（依据：决策表"实现复杂且非热点的 C++ 功能→考虑迁移至 pyl"）

| # | 项 | 现状证据 | 动作 | 优先级 |
|---|---|---|---|---|
| D1 | **os.walk 迁脚本** | stdlib.cpp:2026-2086 约 60 行递归遍历编排（IO 密集），可由 `_os.listdir`/`os.path.isdir` 组合；无专项裁定（上方"保留 native"注释是 v0.4 段落遗留，非针对 walk） | 迁 os.pyl，签名/产出序保持 CPython 3.15 语义对拍；pathlib glob `**` 是唯一内部消费者（随转脚本 walk，IO 密集可接受）；迁移前后用临时目录基准计时对比 | 中 |
| D2 | sys._init_venv 94 行 | stdlib.cpp:489-582 pyvenv.cfg 解析+sys.path 插入，启动一次性冷路径（配置处理类，按决策表属 pyl） | 🔴引导循环风险：sys.path 组装先于脚本模块可用，很可能结论=保留 native+补裁定注释。仅做评估回呈 | 低（评估） |
| D3 | serialize.cpp 约 445 行手写解析/编码器 | core/serialize.cpp 编码器 34-227+解码器 228-477；v0.11 自脚本迁入，台账只记动作未记效率依据；但可能被 threads Channel 在 C++ 侧直调 | 先核实原生内部消费者：仅脚本面消费→迁 pyl；有 C++ 消费者→保留+补"内核间调用"裁定注释 | 低（评估） |
| D4 | csv Dialect 校验段/decimal as_tuple | csv_mod.cpp:120-278（158 行校验）、decimal_mod.cpp:293-379（87 行） | 模块整体已裁定留 native，边界微调收益小——默认不动，记档可选 | 不动（记档） |

### E 组：两层一致性与边界（依据：§4 异常约定统一 + 约束#2 边界不影响接口）

| # | 项 | 现状证据 | 动作 | 优先级 |
|---|---|---|---|---|
| E1 | **base64 校验双写文案分叉** | 前端 base64.pyl:28/53-55 与内核 base64_mod.cpp:45/443/463 各校验一遍，走 b64encode 见内核文案、走 b64decode 见前端文案 | 单侧校责+统一 CPython 口径文案；suite 326 对拍把关 | 🔴高 |
| E2 | **os.path TypeError 双格式** | 原生 arg_str 报 `"join expects str"`（stdlib.cpp:1578-1581）vs 脚本 `_check_str` 报 `"relpath() argument must be str, not X"`（ntpath.pyl:27-30）——同一命名空间文案看落在哪层 | 统一为 CPython "func() argument must be str, not X" 口径（只改文案常量，不碰五热函数留 native 裁定）；suite 现有 .out 需对拍同步 | 🔴高 |
| E3 | os.__os_stat 内核私有名公共转出 | os.pyl:15 把内核底座转出为公共名（"保持 v0.12 可见性"）；已核实 examples/tests 零外部消费者 | 降级 `_os_stat`，_prelude.pyl:227-242 内部用点同步 | 中 |
| E4 | random.seed 语义分裂 | 内核 rd_seed（stdlib.cpp:289-300）非 int 静默改用地址熵不报错；脚本 seed 收 str/float（random.pyl:283-300 还有模块级重绑 quirk） | 统一：内核非 int 报 TypeError 或对齐脚本哈希路径；重绑 quirk 一并清理 | 中（🔴待裁定方向） |
| E5 | Random 实例共享线程态的语义偏差 | random.pyl:41 docstring 自述"各实例共享每线程一份生成器状态"（CPython 每实例独立）——实现层限制泄漏进业务语义 | 二选一待裁定：内核加实例化句柄（`_random.Random()`）or 维持偏差记档 | 低（🔴待裁定） |
| E6 | codecs/zipfile docstring 泄漏实现措辞 | codecs.pyl:6-8 以"引擎既有偏差"入公共文档 | 改写为行为描述 | 低 |

### 不列项（去重声明）

- 已有裁定不翻案：json/re/os.path 五热函数/_decimal/_csv/ctypes/datetime/subprocess/codec 留 native 台账
- 另一份待批 .pyl Level-2 重构计划已覆盖：ntpath/posixpath 抽 genericpath（其阶段 3）、io 基类结构提取（其阶段 2.1，与本计划 C2 协同不冲突）、csv `_maxby`/宽 except 等结构项
- datetime 双日历引擎（libc tm vs 脚本 civil 算法）：naive/aware 分流有技术理由，两侧 weekday 各一行属不同模块需要——记档说明即可，不列改动

---

## 实施顺序建议（每阶段独立验证、独立提交）

1. **阶段 1 纯脚本低风险**：C1/C4/C6/C7、B2、E6、ntpath startswith 切换（零原生改动）
2. **阶段 2 原生补原语 + 消费者切换**：A1/A2/A3 → C2/C3/B4 完成态（io/asyncio/base64/collections 切换到新原语）
3. **阶段 3 一致性收口**：E1/E2/E3（文案统一 + 降名，suite .out 对拍同步）
4. **阶段 4 迁移与裁定项**：D1 执行；D2/D3 评估报告回呈；E4/E5 按裁定执行；B1 ctypes 批量通道（原生改动最大，单独一轮）
5. **阶段 5 收尾**：B3/C5/C8

## 验证

- **脚本改动门禁**：`cp stdlib/*.pyl build/Lib/ && rm -f build/Lib/*.plc` → `bash build/tmp/suite.sh`（JOBS=6，现 262）→ `./build/tests`（421）→ `bash build.sh check`；apicheck 档再跑一遍 suite
- **原生改动门禁**：`build/tmp/qb.sh` 增量（🔴陈旧二进制坑：PoC 无变化先比 mtime/touch）+ release/apicheck 双档全量
- **性能项一律前后基准**（编码规范 §9 口径：time.monotonic、≥0.2s/遍、3–5 次取最小）：io 写入/readline、@typed、randbytes、os.walk 各写临时 micro-bench 于 build/tmp/，回退阈值 >5%
- **新语义用例**：`build/tmp/addtest.sh` 建骨架，.out 用 CPython 3.15.2 对拍生成（bytes 新方法族、os.walk、文案统一处）；decimal format 改动跑差分兜底
- **ctypes 批量通道**（B1）改完跑 317/378/399 既有用例 + memoryview 导出计数用例

## 决策点（批准时可一并裁定）

1. D 组迁移候选本轮是否执行（D1 建议做；D2/D3 仅评估）
2. E4 seed 非 int：报错（CPython 口径）or 对齐脚本哈希
3. E5 Random 实例语义：内核实例化 or 维持偏差记档
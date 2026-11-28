# 运行时性能优化采用计划（批次 1）

## Context

用户提供一份通用脚本语言运行时优化清单（tagged value、字符串驻留、内存池、属性缓存、调用优化、超指令、自适应专用化、native 交互面等），要求对照 PyOnLua 现状评估"哪些可采用、哪些能明显提升性能"，先列计划。

三路并行勘察 + 代码复核结论：

**已具备（零新增收益，勿重复实施）**
- 64 位 NaN-boxing tagged value：int48/double 免装箱、指针低 48 位（`src/pyl.h:26-69`）——文档§一.1 零收益
- 字符串全家桶：驻留池（40B 阈值、可回收）+ hash 创建时预算 + 内联柔性数组 + `str_eq` 指针快路径（`src/core/string.cpp`、`pyl.h:833-837`）——§一.2 零收益
- computed goto 分发（GCC/Clang 自动，MSVC 回退 switch，`vm.cpp:2283-2285`）——§一.6A 已有
- CALL IC（4 形状）+ GETFIELD/SETFIELD IC（4 形态含 entry-index 槽位缓存）+ GLOBAL IC（`vm.cpp:2454-2666, 2775-2882`）——§一.4 大头已有
- 分代 GC+记忆集、TCO（OP_TAILCALL 帧复用）、连续 Value 数组 List、memoryview 零拷贝、原生模块体系（380+ 登记点）、Conv STL 族、threads/async——§二 大部分已有

**真实缺口（本轮做）**
1. **算术/比较无专用快路径**：OP_ADD 每次走 `pyl_arith` 函数调用 + 约 15 层类型瀑布才到 int48 快路径（`vm.cpp:758-1151`，快路径深埋于 `vm.cpp:1032-1036`）
2. **下标访问无快路径**：GETTABLE/SETTABLE 每次走 `pyl_getitem/pyl_setitem` 全量分发（`vm.cpp:2668-2681`）
3. **GLOBAL IC 已知缺陷**（"IC 失效判据"待裁定项）：缓存值 + env->version 每写必 bump → 模块级循环每轮全量失效重填 + 老 Proto←幼年值记忆集反复登记（`vm.cpp:2454-2491` + `gc.cpp:1119-1136`）

**后续待批（本轮不做，仅立案）**
- 批次 2：免 Bound 方法调用超指令（复活死码 OP_SELF，涉 codegen，`pyl.h` 枚举已占位零新增 opcode）
- 批次 3：FORITER 对 T_RANGE 数值快路径（`Range{start,stop,step}` 现成，`pyl.h:196`）+ array 类型化数组模块 + 宿主 batch Conv
- 评估批：size-class 分配池（收益不确定，Windows LFH 已存在，A/B 后定）、PEP 659 式 quickening（依赖本轮专用化底座）

**定论不做（记录理由）**
- Hidden class/shape 全面改造：与 CPython 动态 `__dict__` 语义冲突，CPython 自己也未用 shape（走 specializing），entry-index IC 已覆盖大头
- JIT：超出项目阶段，与 M6 防逆向定位冲突
- 运行时双实现切换机制：静态分层（脚本前端+原生底座）已是既定模式，切换属功能面非性能面
- 内存池默认实施：见评估批

## 本轮实施（三件，各自独立提交）

### 1a. 算术/比较 OP 体快路径前置
文件：`src/vm/vm.cpp`（VM_CASE(ADD/SUB/MUL) 体 `vm.cpp:3062-3066` 附近 + 比较族 VM_CASE 体）

- OP 体内联前置快路径，未命中回落原 `pyl_arith`/`pyl_cmp` 路径，语义零变化：
  - **int48×int48**：`v_is_int(b) && v_is_int(c)` → int64 运算；ADD/SUB 结果 `i_fits48` 判界、MUL 用 `__int128` 判界（判界逻辑搬自 `vm.cpp:1086-1145` 既有代码），界内 `v_int48` 快速装箱返回，越界回落瀑布（走 Int64/bigint 语义）
  - **double×double**：双操作数落 double 域（tag 检查）→ 直算直返（NaN 位模式经既有 `v_dblv` 归一化语义不变）
  - 比较族（EQ/NE/LT/LE/GT/GE）：int48×int48 直比返回单例
- 复用 `pyl.h:51-56` 既有宏（`v_is_int`/`v_int`/`i_fits48`/`v_int48`），不新造原语
- 纪律：OP 体改写遵守 B 轨 dst 写回形态（结果写 `R(_a)`，OP 体无裸 base 持有跨调用——见 `vm.cpp:2381-2396` 注释块）；`keep_trim` 调用保持

### 1b. GETTABLE/SETTABLE 快路径
文件：`src/vm/vm.cpp:2668-2681`

- **T_LIST + int48 下标**（最大头）：负下标折算 + u32 界检查 + `items[i]` 直取/直写；SETTABLE 直写带 `gc_barrier(list, val)`（照抄 SETFIELD kind4 命中体 `vm.cpp:2626-2641` 手法）
- T_DICT 驻留 Str 键：浅内联 hash 复用查（若 A/B 无感则砍掉，保守只留 T_LIST）
- str 下标不做快路径（码点级语义，UTF-8 存储无法 O(1) 定位）
- 未命中回落 `pyl_getitem/pyl_setitem` 原路

### 1c. GLOBAL IC 槽位化（修已立案缺陷）
文件：`src/vm/vm.cpp:2454-2491`（读）+ `src/core/object.cpp`（Dict gen 语义确认/配合）

- 新 IC 形态 kind=5 GLOBAL_SLOT：缓存**字典槽位下标**而非值——键布局照抄 GETFIELD kind4 手法（`key1 = env 指针低 48 位 | entries 下标高 16 位`，仅 `esize <= 0xFFFF` 启用）
- 命中校验：env 指针等 + `e.k == v_ptrv(name)` 键复核 + `ei < esize` 活区 + **gen（形状代）未变** → 直读 `entries[ei].v`
- 失效仅挂 rehash/新键/删除（bump gen 的既有时机）；**同键覆写不再令 IC 失效**（值每次直读槽位，写同键天然可见）——这是修复核心
- 实施前先确认全局模块 dict 与 Instance attrs 共用同一 `Dict::gen` 语义（kind2 用 `in->attrs->gen`，`vm.cpp` GETFIELD 段）；若全局字典路径 bump gen 的时机与 attrs 不同，须先补齐再挂 IC
- builtins 回退链照旧走慢路径（不缓存 builtins 槽位，首轮后 env 命中为主）
- `dict_set_str` 的 `version++` 保留（其它消费者不动），IC 侧不再看 version

## 验证

- **每件独立提交，改一件验一件**（用户既有工作方式）：`build/tmp/qb.sh` 增量构建（注意 mtime 坑：无变化先 touch 强编）
- **门禁**：套件（仓库根跑、SERIAL 线程名单照旧）+ 单测全量 + `build.sh check` 四项
- **性能 A/B**：新增 `benchmarks/bench_arith.pyl`（int/double 混合算术循环）、`bench_globalloop.pyl`（模块级循环读写全局，专测 1c）、`bench_subscript.pyl`（list 下标读写循环）；HEAD 同旗标基线，**交错 ≥7 轮取中位数**，并做中性扰动变体对照（`vm.cpp`/`gc.cpp` 热点布局敏感，挪 192B 可差 5%——既有教训）
- **语义对拍**：int48 溢出边界、float 混合、bigint 晋升、list 负下标/越界/切片、模块级循环全局读写可见性，与 CPython 3.15.2 对拍确认回落路径无漂移
- 零 `.plc` 格式变更：不新增 opcode、不动序列化，`plc_neighbor` 缓存兼容性无涉

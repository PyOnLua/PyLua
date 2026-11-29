# 二档优化全量实施计划（批次5B + 5C，一轮做完）

## Context

批次5A 收官后（12 项交付至 `5c9348c`），二档 13 项为下一层优化。用户裁定：**5B（8 项无格式变更）+ 5C（5 项新指令族）一轮做完，.plc 版本一次性 bump**；**lru_cache 采用真 LRU**（对齐 CPython，命中重排）。两路 Explore 勘察已完成（HEAD `5c9348c`），全部 file:line 证据在案。

## 批次5B：无指令集/格式变更（8 项，每项一提交）

**B1 驻留名静态缓存**（对象键 dict 59ns vs CPython 8ns 的主根因之一）
- pyl_str_c 每调用 = strlen + FNV + strtab 探测（pyl.h:790；string.cpp:78-82）。全仓 443 处字面量调用，热点约 40 处（pyl_hash/pyl_eq/pyl_cmp 的 dunder 查找、__getitem__/__len__/__iter__ 等，object.cpp/vm.cpp）。
- 做法：pyl.h 加 `enum Rid`（约 25 个热点名：__eq__/__ne__/__lt__..__ge__/__hash__/__str__/__repr__/__iter__/__next__/__len__/__bool__/__call__/__getitem__/__setitem__/__delitem__/__contains__/__init__/__new__/__getattr__/__class__/__dict__ + dunder_arith 的 12+12 算术名）+ `Str* reserved[RID_COUNT]`；vm_create 尾惰性填充（pyl_str_c 入驻）；gc_mark_roots 挂根（照 small_int_strs 环，gc.cpp:476-481；现有 vm.gc.del_str 单名先例并入）。热点调用点换 `pyl_rstr(vm, RID_X)`；冷点不动。
- 预期：对象键 dict 操作与全部实例 dunder 分派 −20~40ns/次。

**B2 type_mro_stamp 缓存**（每条实例属性指令——含 IC 命中——都跑 O(MRO) 循环，勘察实锤）
- Type 加 `uint32_t mro_stamp, mro_epoch`（sizeof 88→96，无序列化/无 static_assert/插件 ABI 不依赖布局，勘察确认安全）；VM 加 `uint32_t type_dict_epoch`。
- 类字典写路径 bump epoch：type_setattr_default / type_delattr_default（含惰性建 dict 处）/ create_class_impl 建类后期写入（共 6 个入口，勘察已列全；mappingproxy 只读、exec 拒非 T_DICT——脚本旁路全闭合）。
- GETFIELD/SETFIELD/SELF 三处（vm.cpp:2597/2700/2802）：`epoch 不符才重算 stamp 并写回 Type`。
- 🔴 验证必须含：循环中改类属性→下一次访问立即可见（批次2.0 修过同型缺陷，套件有覆盖，另加随机变更压力探针对拍 CPython）。

**B3 惰性哈希（Str 原生串 + Bytes）**
- 硬约束（勘察）：驻留串不可懒——strtab（string.cpp:29/45/54/64）与 dict_probe_str（object.cpp:1287）裸读。收益对象 = pyl_str_raw 全部（拼接/format/split 产物）+ 全部 Bytes（永不住留）。
- flag 放 GCObject.marked 位 9（GC_HASH_OK=1<<9；位 9-15 空闲，GC_INTERNED 位 5 同型先例，gc_alloc 初始化天然为 0）；hash==0 是合法输出不可作哨兵（勘察确认），必须用显式 flag。
- 构造侧去掉急算：pyl_str_raw（string.cpp:145）、pyl_new_bytes（object.cpp:818）、pyl_bytes_concat、seq_repeat T_BYTES、bytes 切片、zip 读、m_bl_upper/lower/bl_ret 等（勘察列全）。
- 读取侧单咽喉：hash_plain 的 T_STR/T_BYTES 分支改"flag 未置则算并置"（object.cpp:936/958）；pyl_u32str_to_str 拷贝 hash 时同步置 flag。.plc/serialize 格式不含 hash（勘察确认），零格式影响。线程模型单 VM 单线程（勘察确认），无竞态。

**B4 file_readline 块读 + memchr**（现在逐字节 fgetc，object.cpp:743/786）
- 对齐 CPython _buffered_readline：fread 进 8KB 栈缓冲 + memchr('\n')，整段 put 进 StrBuf；文本模式 CRT 已归一 CRLF（现状注释）。只改 file_readline_value（唯一在用入口）+ 顺带 n_input（runtime.cpp:1602 同型循环）。新基准 bench_readline（生成 10 万行文件读排）。

**B5 heapq 脚本优化**（stdlib/heapq.pyl）
- nlargest/nsmallest 改有界堆（首 n 个 heapify，余下 heappushpop；key= 保留）——现在是全量 sorted；merge 改堆维护（现为每项 O(k) 线性选优；稳定序用输入序号 tiebreak）。CPython 差分对拍。注意：asyncio 不用 heapq（定时器是有序表，勘察确认）——无联动。

**B6 kconst 哈希去重**（codegen.cpp:162-170 线性 O(nk²)，编译期）
- 池大小 >32 才惰性建 `unordered_map<uint64_t,int>`（键=Value 位型，与现行 `k[i]==v` 位比较严格等价——NaN 已规范化）；小池保持线性（每推导式都建子 FnState，避免每子函数付 map 开销）。

**B7 IOCP 完成包 O(1) 反查**（aio.cpp:646-647 线性扫 pending）
- 一行改 offsetof 反查：`w = (Watcher*)((char*)ov - offsetof(Watcher, ov))`（ov 不在结构头，勘察确认；wake_ov 已特判在前）。async 专项小件。

**B8 lru_cache 原生内核（真 LRU）**——5B 最大件
- 新 TypeTag：T_LRUCACHE（fn/maxsize/计数器/Dict 键→节点/头尾哨兵）+ T_LRUNODE（key/val/prev/next 侵入式双向链表）。走新 tag 三步门禁：gc_register_type + tools/trav_check.py TAG_STRUCT + R12/R19。
- 命中：dict 查 O(1) + 链表摘挂 O(1)；淘汰 = 头节点。方法 __call__/cache_info/cache_clear；`functools.lru_cache` 前端换绑 `_functools` 原生对象（对拍 CPython：命中重排序、maxsize=None、typed=、cache_info 四元组）。键构造（args+排序 kw→元组）在原生层一次完成。

## 批次5C：新指令族 + 常量折叠（6 项；.plc 版本在首个指令提交时一次性 bump）

**通用纪律（每条新指令全查）**：Op 枚举尾加 + vm.cpp opnames[] + disp[]（+switch 回退共用 VM_CASE）+ VM_CASE 体 + **pyl_inst_reg_hi 特判**（FORPREP 有 A..A+2 隐寄存器足迹；其余走 default）+ docs/字节码规范.md 表。op 位 7 bit 余 60 槽。慢路径必须保持 keep_trim 边界 + B 轨 dst 尾参纪律（A4 教训：逐行对照既有 ISLT/FORITER 快路径，勿手写新结构）。**回边型新指令（FORLOOP）必须挂 `if (vm.prof) prof_sample(vm)`**（vm.cpp:3425 先例）。版本：PYL_PLC_VER_PLAIN 12→13、CRYPT 13→14（旧缓存双门拒绝自愈，勘察确认）。

**C0 常量折叠**（无格式变更，先行）
- codegen exp() 的 NK_BinOp/NK_UnaryOp 臂：两操作数均为 NK_Num/Str/Bytes/True/False/None（或已折叠）→ 用与运行时完全相同的晋升语义求值入常量池（池已支持 int48/double/str/Int64/bigint/bytes 全六类，tag1-6）；折叠产物经 vm.compile_roots 挂根（bytes 字面量同型，codegen.cpp:465-473）。
- 护栏：除零/模零不折叠（保留运行时错误）；`*` 重复与巨大幂不折叠（防编译期 OOM）；比较折叠产 bool 只作值；`not`/负号/`~` 折叠。收益=编译期 + 常量池去重联动；字节码对拍验证（--plain .plc 逐字节对比旧编译器对同一 fold 密集文件的差异仅限预期折叠）。

**C5 f-string 内联转换指令**（首个格式变更提交，版本 bump 在此）
- 新增 OP_TOSTR / OP_TOREPR（iABC：A=dst B=src）：快路径 str 直通 / int→int_to_str / float→dbl_repr / u32str 转换；其余落 pyl_strvalue / repr_impl（可重入——B 轨 dst=A）。gen_fstr（codegen.cpp:1227-1253）的 GETGLOBAL str/repr+CALL 三连换单指令；带 spec 的 format 调用保留（或 OP_FORMAT A B C=K 下标，spec 超 255 回落全局调用）。
- 🔴 顺带修已知语义问题：f-string 不再经全局名查 str/repr——模块级遮蔽 `str` 不再劫持 f-string（对齐 CPython；查套件无依赖此行为者）。

**C1 比较跳转融合**
- 新增 OP_FLTJMP/FLEJMP/FEQJMP/FNEJMP/FGTJMP/FGEJMP（iABCk：A=left B=right C=慢路径 dst 临时寄存器，k=跳过极性），语义 = 比较成立与否决定 `pc += 1 或 2`（跳过紧随的 JMP-to-exit）——Lua LTI 同型的 skip-next 形态，适配我们的 iABCk 编码（sBx 域被 Bx 占用故用 skip-next 而非内嵌偏移）。
- 码侧：while/if 的"比较→JMPF"对（codegen.cpp:2432-2444 循环骨架）改发射融合形 + 预留 C 临时寄存器。快路径内联 ISLT 的 int48/int48（vm.cpp:3378）与 double/double；慢路径 pyl_cmp 写 C 后 keep_trim。仅融合"比较直接喂跳转"形态；比较结果作值用时不变。

**C2 立即数算术**
- 新增 OP_ADDI/SUBI/MULI/SHLI/SHRI（iAsBx：A=dst B=src sBx=立即数 ±65535）：快路径 int48×立即数直算（__int128 溢出检查，越界回落慢路径）；慢路径物化 v_int48(sBx) 走 pyl_arith / **+= 形态走 pyl_arith_inplace**（k 位不可用——原位语义由码侧选 op 表达：普通 `x+1` 用 ADDI，`x+=1` 由 codegen 在确认 RHS 为 int 字面量时也走 ADDI 但慢路径分派 __iadd__ 协议——与现 k=1 语义逐点对齐后写死对照用例）。
- 码侧：`x ± 小整数`/`<< >> 小量` 的 LOADI+ADD 对折为单指令（codegen.cpp:452-457 字面量发射处识别）。

**C3 range 循环寄存器化（Lua FORPREP/FORLOOP）**
- 新增 OP_FORPREP（iAsBx：A=源槽 sj=空循环跳过量）/ OP_FORLOOP（A=状态块 B=循环变量槽）：FORPREP 运行时判源——T_RANGE 则 A..A+2 三隐寄存器存 start/stop/step（数值模式）；**否则 pyl_getiter 物化 Iter 入 A（通用模式）**——range 可重绑的正确性由此保住（重绑 range 返回列表/自定义迭代器照常工作）。
- FORLOOP：数值模式 128 位步进（逻辑照搬 FORITER 快路径 vm.cpp:3430-3445，含 int48 免装箱与越界恒稳写）；通用模式调 pyl_iternext；**回边挂 prof_sample + keep_trim**。
- 码侧：NK_For 的"GETITER+FORITER+JMP"骨架（codegen.cpp:2529-2546）整体换 FORPREP/head:FORLOOP/体/JMP head/exit；continue 落 head、break/else 走既有 patch 通道（勘察确认无中途读迭代器寄存器者）。推导式循环（compr_loops 同骨架）一并切换。收益=每循环入口省 2 个 GC 分配（Range+Iter）。

**C4 推导式内联（PEP 709 型）**
- gen_compr（codegen.cpp:2007-2049）由"子 FnState+CLOSURE+CALL"改为父函数内联：@acc 与循环目标变父层临时寄存器/局部（locals 向量 save/restore 实现目标名遮蔽）；外层名字从上值捕获变为直读父局部（省 capture_upval 链）。
- 🔴 兜底：含 yield/await 的推导式、或超过内联复杂度护栏（嵌套 ≥3 层）回落闭包旧路径；walrus 泄漏 quirks（语言规范.md:79）在内联形态下天然保持——加对拍用例钉死。
- 用 RegWater 水位窗管理临时寄存器（BoolOp 先例 codegen.cpp:580+）；maxstack 由 pyl_code_reg_bound 从字节码重算，水位安全。

**弃做（记档）**：跳转线程化——我们的回填机制已直达终目标，链罕见，价值低风险正；C1 融合后剩余链更少。

## 执行序与提交粒度

B1 → B2 → B3 → B4 → B5 → B6 → B7 → B8 → C0 → C5(版本 bump) → C1 → C2 → C3 → C4。每项一提交（批次5B/5C 共约 14 提交 + 基准/用例随项走）。B1/B2 同一基准（bench_dunder）前后测；B8 依赖 B1 的 reserved 表（cache 对象挂 fn 用）。

## 新增基准与验证协议（沿用 5A 全套）

- 新基准：bench_dunder（实例 eq/hash/方法分派密集）、bench_concathash（str/bytes 构建密集）、bench_readline、bench_lru、bench_fstring、bench_whileloop（C1+C2）、bench_compr（C4）；既有 bench_rangefor 复测 C3。
- 每项：交错 A/B 7 轮取中位（build/tmp/b5/ab.py，含通用回退）+ 校验值双侧一致；语义敏感项（B1/B2/B3/B8/C0/C3/C4）加三方差分（新 exe vs 基线 exe vs CPython 3.15.2）。
- 每提交门禁：release+apicheck 双档套件 + 单测 + build.sh check；新 tag（B8）另过 trav_check TAG_STRUCT/R12/R19 与 gc 压力。
- C 系列字节码验证：pyluac --plain 对比折叠/融合前后指令流符合预期；全部 stdlib 重编后 .plc 往返一致；embed 构建冒烟。
- 🔴 全程红线（A4 教训）：慢路径结构逐行对照既有实现搬运，不自创；FORLOOP/CMPF 慢路径后 keep_trim；FORPREP 足迹在 pyl_inst_reg_hi 特判漏写=无声栈越界（apicheck 档抓）。

allowedPrompts 同 5A：构建/套件与单测/基准与差分/逐项提交。

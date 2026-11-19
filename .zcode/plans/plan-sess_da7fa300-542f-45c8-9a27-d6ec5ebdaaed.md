# 实施计划：待办 #9 bytes/bytearray + #12 datetime 完整集 + #18 GC 增量标记

## Context

用户指定本轮实施三项积压待办（编号取自已知问题.md「语言核心缺口/功能现状」盘点表）：
- **#9 bytes/bytearray 类型**：语言无字节类型，str 按 UTF-8 字符级语义承载字节（`aio.cpp:9` 注释「字节原样入 str」、`语言规范.md:153`「无 bytes 类型——二进制不安全」）
- **#12 datetime 完整集**：现仅 native `now()/fromtimestamp()` 最小集（`stdlib.cpp:465-534`），无构造器/算术/tz/比较
- **#18 GC 增量标记**：分代已有，minor/major 均 STW（`gc.cpp` 头注释「M5+ 预留 major 增量化」；技术方案 §4.3 设计上早已要求增量）

三项用户裁定（本轮 AskUserQuestion 确认）：
1. **bytes 落地后 I/O 载荷切换到 bytes**（sock_recv/open('rb') 等，闭环「二进制不安全」）
2. **datetime 以脚本库为主**（D9 对齐；native 仅加 time.localtime/gmtime/mktime 三个平台函数）
3. **stress 已知红灯隔离运行**（toml+csv 偶发 T_LIST 踩踏维持「已知问题」判定，不阻塞本轮）；**并发标记按 D7 排除，本轮=增量**（单线程安全点交错）

实施顺序（风险递增，各段独立门禁）：**A bytes → B datetime → C GC 增量**。

---

## A. bytes/bytearray（语言核心 #9）

### A1. 类型核心（pyl.h + core/）
- `pyl.h`：TypeTag 尾部追加 `T_BYTES, T_BYTEARRAY`（`T_BIGINT` 之后、`T_COUNT` 之前，遵循 `pyl.h:133` 尾部追加约定）；PrimKind 尾部追加 `PK_BYTES, PK_BYTEARRAY`（各自独立 PK——bytearray 需独立方法表 append/extend，不仿 frozenset 共享）
- 结构体：`Bytes { GCObject h; uint32_t hash; uint32_t len; char data[]; }`（Str 同型布局，无 NUL 终止；hash 缓存 FNV 同 `pyl.h:356`）；`ByteArray { GCObject h; uint8_t* data; uint32_t size, cap; }`
- API：`pyl_new_bytes / pyl_new_bytearray / bytes 级 concat/repeat`
- `object.cpp` 接线（全部仿 Str 分支旁路新增）：`pyl_prim_kind`（:687）、`pyl_hash`（:310；bytes 可哈希、bytearray 不可哈希报错仿 set :361）、`pyl_eq`（:408；bytes×bytes / bytes×bytearray 按内容——CPython 一致；bytes×str 恒 False）、`pyl_cmp`（:563；memcmp，bytes×str 抛 TypeError）、`pyl_len`（:1511，字节数）、`pyl_truthy`、`pyl_contains`（:1538，子序列朴素搜索仿 :1588）、`pyl_getitem`（int→0..255 int；slice→bytes/bytearray）、bytearray `pyl_setitem`（int 下标写 0..255）、`pyl_type_name`（:719）
- `repr.cpp:50` 旁：`b'..'` 转义形式（可打印 ASCII 直书，非打印 `\xHH`——CPython 风格，新写 bytes_escape）
- `gc.cpp`：traverse 归入无子引用 default 注释组（`gc.cpp:172`）；ByteArray 在 `gc_free_payload`（:618）加 data 释放
- `vm.cpp pyl_arith`（:149）：bytes+bytes、bytes*int、bytearray+(bytes|bytearray)→新 bytearray；str+bytes 抛 TypeError

### A2. 方法与构造器（methods.cpp + runtime.cpp + vm.cpp）
- `PK_STR` 增 `encode(encoding='utf-8')`→bytes；`PK_BYTES` 增 `decode('utf-8' 仅收，否则 ValueError)`、`hex()`；`PK_BYTEARRAY` 增 `append/extend/decode/hex`
- builtins：`bytes(x)`（str→UTF-8 编码 / int 序列 / bytes 拷贝 / int→零填充）、`bytearray(x)` 同构；`runtime.cpp:1178-1209` 的 `new_prim_type` 与 builtins 导出表各加两项
- 类型对象可调用：`vm.cpp prim_type_call`（:677，仿 PK_SET :761）

### A3. 字面量与 .plc（compiler/）
- `lexer.cpp:148-173` 前缀识别扩 `b`/`rb`（token 标志仿 bigint 的 `t.op=2` 先例 `lexer.cpp:272`）；`lex_string` 产物带 bytes 标记
- parser 新 `NK_Bytes` 节点（`parser.h:1467` NK_Str 旁，枚举尾部追加；相邻 b'' 字面量隐式拼接同 :1470）
- codegen：直接构造 Bytes 对象入常量池（仿 bigint `codegen.cpp:288-291` 的 `bi_from_base`+`bi_canonical` 路径）
- `serial.cpp` 常量池新 **tag6**（`w32(len)+裸字节`，与 str tag3 同形态；写 :133-161 / 读 :281-296+组装 :375-388 三处，bigint tag4 为完整先例）——v2/v3 均受益（body 在加密前）

### A4. I/O 载荷切换（用户裁定）
- `aio.cpp`：`pyl_aio_poll_take`（:613）recv 数据 payload → `T_BYTES`（错误消息仍 str）；`runtime.cpp aio_send`（:179）收 str|bytes（str 按 s->data/s->len 原样字节——与现行为兼容）；头注释 :9 更新
- `prelude.cpp ASYNCIO_SRC`：`sock_recv` 返回 bytes（EOF 仍 `''`→改为 `b''`）；`sock_sendall` 收 str|bytes；`_aio_dispatch`（:1467）EOF→`b''`
- 文件 I/O：`File` 结构加 `binary` 位（`pyl.h:202`，`open` 解析 'b' 时置位 `runtime.cpp:1035-1052`）；`methods.cpp m_file_read`（:1163）binary 模式读 → bytes；`m_file_write`（:1203）收 str|bytes；readline binary → bytes（`object.cpp:178` 一并分支）
- **受影响测试/示例同步更新**：`tests/suite/235_asyncnet.pyl`（recv 结果按 bytes 语义改写：`d.upper()`→`d.decode().upper()` 等再 encode 回）、`examples/asyncio_embed_demo.cpp`（echo_once 内 decode/encode）
- 明确不做（文档记入已知问题）：re subject 仍仅 str；json bytes 出入参报 TypeError

### A5. serialize 模块与测试
- `prelude.cpp SERIALIZE_SRC`：`_enc` 加 `bytes/bytearray` 分支（`'B'+b.hex()` 文本形态）、`_dec` 对应 `bytes.fromhex`（纯脚本层，借助 A2 的 hex/fromhex——fromhex 需补：`bytes.fromhex(str)` 类方法 staticmethod 形态注册）
- 新套件 `tests/suite/240_bytes.pyl`（+CPython 3.12 生成 .out 对拍：字面量/索引/切片/运算/eq/ord/in/dict 键/decode-encode/hex/fromhex/bytearray 变更/repr；b'' 边界）
- 更新 235（如上）；090/160/185 不动（185 serialize 需加 bytes 段则同步）

---

## B. datetime 完整集（#12，脚本库为主）

### B1. native 增量（stdlib.cpp，仅平台依赖）
- time 模块（:715）加三函数：`localtime(ts)`→dict{year,month,day,hour,minute,second,wday}、`gmtime(ts)` 同构（UTC）、`mktime(y,m,d,h,mi,s)`→int（本地时区，C `mktime`/Windows `_mktime64`）
- **移除**现 native datetime 注册（:465-534 实现 + :765-791 注册），由脚本模块接管（模块名不变 `datetime`）

### B2. 脚本库（prelude.cpp 新增 DATETIME_SRC，`rt_run_script_modules` :1555 注册）
纯整数运算（`//`、`%`、divmod 均在，`vm.cpp`/`runtime.cpp:439`）：
- **timedelta**：构造归一化（seconds∈[0,86400)，days 进位）；`total_seconds()`；`__add__/__sub__/__neg__/__abs__/__mul__/__floordiv__/__eq__/__lt__`；`__str__`（'1 day, 0:00:00' 形态）
- **timezone**：`timezone(timedelta)`（固定偏移，|offset|<24h）+ `timezone.utc`；`utcoffset()`；`__str__`（'UTC+08:00'）
- **datetime**：`__init__(y,m,d,h=0,mi=0,s=0,tz=None)`（naive 或 aware 固定偏移）；类方法 `now()`（time.localtime(time.time())）、`fromtimestamp(ts[,tz])`、`fromisoformat('YYYY-MM-DD[ HH:MM[:SS]]')`；实例 `timestamp()`（naive→time.mktime 本地；aware→days_from_civil 纯算 −offset）、`weekday()`、`utcoffset()`、`__add__/__sub__`（±timedelta；datetime−datetime→timedelta）、`__eq__/__lt__/__le__/__gt__/__ge__`（naive×aware 抛 TypeError；aware 按 UTC 瞬时比）、`__str__/__repr__`（`YYYY-MM-DD HH:MM:SS[±HH:MM]`，补零用 zfill/`%02d`——**避开 `{:02d}` 的 fill 陷阱**，探查确认 format_value 裸 `02d` 空格填充）
- days_from_civil/civil_from_days 纯脚本实现（Howard Hinnant 算法）
- **兼容约束**：`160_stdlib.pyl` 现有断言（fromtimestamp 属性/weekday/timestamp/`__str__` 格式）必须原样通过——now/fromtimestamp/`_ts` 语义保持

### B3. 测试
- 新套件 `tests/suite/245_datetime.pyl`（CPython 对拍：timedelta 全运算、构造器边界、datetime 算术/比较、固定偏移 tz、fromisoformat、冻结 fromtimestamp 值；now() 只做关系断言）
- 160 回归不动

---

## C. GC 增量 major 标记（#18；并发按 D7 排除）

### C1. 白位翻转协议（gc.cpp，替换「每轮全对象清白」）
- 启用休眠的 `current_white`（`pyl.h:269`）：周期开始翻转（0↔1）；`gc_alloc`（:635）新对象 = current_white；sweep 死判定 = **非当前白**（替换 :343 纯白判定）；sweep 幸存者重置为 current_white
- 删除 `gc_full/gc_minor` 开头 O(heap) 清色循环（:420/:451）——这本身就是隐藏 STW

### C2. 三色屏障
- `gc_barrier`（:490）加颜色分支：major 周期进行中 && holder BLACK && child 为当前白 → **holder 重灰推入灰栈**（barrierback，技术方案 md:169 原文要求）；分代 remembered 逻辑不变
- 补协程字段写屏障缺口（探查发现，增量正确性必需）：`yield_value`/`resume_arg` 写点 `vm.cpp:1548/:1654/:1687` 加 gc_barrier（pending_exc 已有先例 `methods.cpp:895/:923`）

### C3. 增量状态机
- `pyl.h GC` 加：`state`（PAUSE/PROPAGATE/ATOMIC/SWEEP，取代 in_minor 单布尔的推广——in_minor 保留给 minor）、`sweep` 游标（GCObject*+分片步长）、步长预算（Lua 型分配债：debt += 分配字节×系数，`gc_check` 里还债步进）
- major 周期：**开始**（翻白 + gc_mark_roots 标根）→ **PROPAGATE** 分片掏灰栈（每次 gc_check 跑 K 步）→ 灰空入 **ATOMIC**（短 STW：重跑 gc_mark_roots 收敛根变更 + 掏空灰栈）→ **SWEEP** 带游标分片（死=旧白）→ PAUSE 记账
- **minor 保持 STW**（年轻代小、成本低），同样改用白位翻转协议；**v1 交错策略：major 周期内不嵌套 minor**——PROPAGATE/SWEEP 期间 young 超阈值只记账，周期结束即补跑 minor（正确性平凡成立，文档记为 v1 策略）
- `gc_full` 保留为「立即跑完整周期」实现：stress 模式与 `gc.collect()` 走它
- 根集/`propagate_all`/`traverse_obj`/`sweep_full` 骨架全部复用（探查确认 mark/propagate 已分离、14 处 gc_check 安全点齐备，只缺协议与调度）

### C4. 验证与门禁（红灯隔离策略，用户裁定）
- stress 门禁照跑（`PYLUA_GC_STRESS=1` 全套件 ×N 轮）；**toml+csv 组合（155/185 相关）的偶发失败按已知问题 v0.9 节判定跳过**，其余任何红 = 本轮缺陷
- stress 下每个完成周期跑 `gc_debug_validate`（从 PYL_VM_TRACE 守卫中解出，stress 分支常开）——增量正确性的强校验
- `tests/gc_bug_repro.pyl` ×100 循环：失败率与改前基线（1-3%）对比不恶化
- 性能：benchmarks/ 跑前后对比不回退（v0.6 有 19×→1.63× 基线记录）；补一个分配密集脚本的 max-pause 观测（gc.stats 时间戳或简单脚本计时），数据记入实施报告

---

## 文档（三段收尾统一做）
- `docs/语言规范.md`：§2 类型表加 bytes/bytearray（:16/:25 改写）；§8b 「二进制不安全」限制句改已解决；§9b datetime 全集重写；内建函数表（:191）
- `docs/已知问题.md`：待办表三行状态改已交付（:49 bytes/:56 datetime/:63 GC）；GC 节新增增量协议描述；新增「re subject 仅 str / json 不收 bytes / bytearray += 重绑语义」限制条目
- `docs/使用说明.md`：9k 速览节（bytes + datetime 全集）
- `docs/实施报告.md`：0l 节记录三项交付与门禁数据
- `技术方案.md`：§4.3 增量 GC 标记为已实施；D9 行 datetime 脚本化佐证

## 验证
1. `./build.sh release` 三产物零警告回退（存量警告除外）
2. `./build/pylua --test-suite tests/suite`——34→36/37 全绿（新增 240/245，235 更新后绿）
3. `./build/tests` 122/122
4. stress：`PYLUA_GC_STRESS=1` 全套件 ×10 轮（155/185 隔离规则下全绿）；`gc_bug_repro.pyl` ×100 失败率 ≤ 基线
5. CPython 对拍：240/245 的 .out 由本机 python 3.12 生成（`python - < 用例.pyl`，注意 datetime 用冻结时间戳、bytes 纯确定性）
6. GC 前后 benchmarks 对比 + 分配密集 pause 观测
7. demo 回归：embed_demo / asyncio_host_demo / asyncio_embed_demo（235 语义变化同步改后）全绿
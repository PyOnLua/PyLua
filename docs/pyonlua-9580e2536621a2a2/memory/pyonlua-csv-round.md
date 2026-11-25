---
name: pyonlua-csv-round
description: ✅2026-11-24 csv 重做全量交付(45c9ff4)勿重复：_csv 内置原生内核+csv.pyl 前端（解禁 v0.12 移除裁定）；顺修
  newline=''/空 set 真值/err_pending 泄漏；同类构造窗审计 14 真窗全修；🔴工作树留 5 处 csv 自审补漏未运行期验证
  (parse_reset 缺写屏=常态可触发的分代UAF，stress 不显影)；🔴Bash 命令文本双反斜杠被折半(heredoc 写 md 中招)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_e5839ddb-b400-4977-9221-58f50804c1c6
---

# csv 重做轮（2026-11-24，全量交付）

**指令**：用户裁定参照 CPython csv 重做（内置 C++ 二进制 `_csv` + 内置脚本库 `csv`）——**解禁 v0.12 移除裁定**（[[pyonlua-excluded-features]]/[[pyonlua-v012-remove-csv-toml-hashutil]] 的 csv 条目就此作废；toml/hashutil 维持）。基线 CPython 3.12（`sys.version_info` 亦报 3.12.16；本机 python 3.12.8 可直接对拍 `.out`）。

**交付**：
- `src/runtime/csv_mod.cpp`（`_csv` 模块，`rt_register_csv` 挂 vm_bootstrap 的 base64 后）：reader 九态机（`kCsvEol` 哨兵走同一 process 通道）+ writer 两遍 join（QUOTED 扫描期翻转/首引号 copy 相位补发——与 `_csv.c` join_append_data 逐字段 measure+copy 同构）+ Dialect 构造（kw 白名单自校验——native 不代为校验）+ `_dialects` 注册表（模块全局；字段上限藏 `"#field_limit"` 非标识符键）+ `_csv.Error`（zthrow 同型）。
- 三专有 tag `T_CSVDIALECT/T_CSVREADER/T_CSVWRITER`（trav/free 注册表接入；reader 字段缓冲 `pyl_realloc_checked` 倍增、free 钩子 `gc_pf_free` 同 gc_free_bytearray 形）；`pyl_getattr` 只读属性 / `pyl_getiter` reader 自返 / `pyl_iternext` 分支 **PinGuard 钉 reader 后委托 csv_reader_next**（状态机不外泄 object.cpp）。
- `stdlib/csv.pyl`（LAZY，同一步登记 embed_stdlib.py）：CPython 3.12 csv.py 同形；等价改写=`max(key=)`→`_maxby`、`keys()-list`→`-set(...)`、`complex`→`float`、`self.__class__`→`type(self)`、去 `types.GenericAlias`、Sniffer 正则去占有量词且**不用 raw string**（raw 串内 `\'` 提前收尾——lexer 存量行为）。
- 套件 **327**（CPython `-X utf8` 对拍逐行一致 + GC stress 三行手冻并入 `.out`）。

**顺带修复三件存量缺陷（本轮显影）**：
1. `open(newline='')` 收下即忽略 → 生效为无转译模式（底层二进制开、`File.binary` 仍 false 保文本语义；Win 文本写 `\n`→`\r\n` 曾致 csv 默认终结符落盘 `\r\r\n`）。
2. **`pyl_truthy` 漏 `T_SET`：空 set 真值恒 True**（DictWriter 空 `keys()-set()` 差集误判显影）→ `items->elive != 0`。
3. **native setjmp 转换异常时旧 `err_pending` 泄漏进嵌套执行**：writerow 的 TypeError→csv.Error 转换窗实证（旧错误顶替新异常上抛、污染后续 `str(e)`）——**转换前必须 `vm.err=VAL_NONE; err_pending=0`**；后续同类转换点通用纪律。

**🔴 R5b 静态盲区教训（stress 首跑扫穿）**：`csv_resolve_dialect` 等**自定义构造函数返回的 fresh 对象**跨后续 `gc_alloc` 分配点——trav_check R5b 只认 `pyl_new_*` 字面形态抓不到（工具头注"新增调用点自查先 pin"边界）。`r->dialect` 悬挂→traverse abort。修=工厂内 PinGuard 钉 dial/fresh T_ITER（容器源 getiter 现造、非 ARG(0) 同对象）/write 绑定。**新增 native 工厂凡持自定义构造产物跨分配点一律先钉。**

**提交**：`45c9ff4`（luagc，30 文件 +2208/−58，未推送；用户指令"直接全量提交代码"——同批收编了在途 ASan 轮文件与 .zcode/plans 三份）。提交信息里"13 真窗"是数错（实为 14，见下）。

**同类问题审计轮（同日，用户指令"检查是否还有同类问题"）**：
- 方法：临时扩展驱动 `build/tmp/trav_ext_driver.py`（复用 trav_check 窗口机；生产者正则扩至全部返回 fresh 对象的助手、危险点补 iternext/resume/gc_check；**未入 tools/**）→ 35 行候选 → **14 真窗全修**（工具报的 12 真窗=22 行 + 人工通读另得 2）+ 13 行误报（分类记于已知问题.md 审计节，防重查）。
- 修复：裸迭代器 ×10 → IterGuard（list·bytearray 的 extend/切片赋值、unpack/unpack_ex/enumerate、choice/sample、bytes_ctor——u32str 轮收编过 sorted/reversed/map，这批是漏网）；+ decimal as_tuple 特殊值串跨元组 ctor、print sep/end 邻接构造窗、serialize bigint 转码产物、set_script_dir ds 存后仍读。
- 验证（随 45c9ff4）：check 零命中 + release 重建 + 套件三档 127/127 + 单测 112 + nth_sweep 14000..14400+POISON×2 零崩溃；apicheck/embed/mod·ext 未复跑。

**🔴提交后自审补漏 5 处（写文档时重读 csv_mod.cpp 才发现；工作树未提交、未重建——仅 -fsyntax-only + check；用户裁定本轮暂停测试）**：
1. **`csv_parse_reset` 缺 `gc_barrier` = 常态可触发的分代 UAF**：reader 多轮迭代后晋升 OLD，逐行新建的幼年 fields 表只经其字段可达；输入源为 StringIO/生成器时行中 resume 内 gc_check → minor GC 扫走 → list_push 写尸。**stress（安全点全量 GC）与短命 reader 用例都不显影**——csv 轮"全矩阵全绿"并未覆盖它。显影位=apicheck 常态档 + 长寿命 reader。
2. `csv_make_dialect` 的 `v[8]`：native base 的字符属性是现造串，存 C 数组后跨后续取值分配与 dialect 自身 gc_alloc → 改取值即钉。
3. `rt_register_csv` 的 reg：同一 dict_set 语句的键实参 pyl_str_c 仍分配 → Rooted。
4-5. writerow 迭代器 / register_dialect 方言建即钉（纪律对齐，其间无实际分配窗）。

**🔴教训四条**：
- **报数先点数**："13 真窗/7 误报"是错的（14/13 行）且已进提交信息——先逐项列表再报。
- **模式级审计的三类盲区（本轮实证）**：①数组承载的 fresh 值 ②同一调用行内另有分配实参时 R5 的 STORE_CALLEES 豁免不成立 ③缺写屏根本不是"窗口规则"，需专项审计。另：跨函数数据流（被调返回 fresh 对象后在调用方跨分配点）未审计。
- **"全绿"≠安全**：stress 对分代洞（缺屏）不显影；短命对象用例对"OLD 持有者"类缺陷不显影。新增"逐轮重建子对象"的 native 对象时**字段写必配 gc_barrier**，并用长寿命对象用例验证。
- **遗留独立案**：trav_check 检测面收编 / 缺写屏专项审计 / `_csv.reader` 的 `__next__`·`__iter__` 方法表（显式调用报 AttributeError，for·next() 正常）/ 审计修复后未复跑的门禁。相关：[[pyonlua-pin-mechanism-qa]]（gc_pin 扩容路径待确认边界——本轮所有"建即钉"都依赖它）。

**🔴工具教训（实验实证 2026-11-24）**：**Bash 命令文本里的双反斜杠到进程前被折半**（typed `\\n`→`\n`，4→2），单反斜杠原样；Write/Edit 原样保留。heredoc 调 Python 写 md 时 `\n`→真实换行、`\r` 被吃，随 45c9ff4 入库（已知问题 csv 节 5 处 + 已知偏差详解 §16 两处），事后以 `chr(92)` 构造的零反斜杠脚本修复。**含反斜杠的文件内容一律 Write/Edit；必须走 Bash 时用 chr(92)/chr(13) 构造。**（与 [[pyonlua-antirecur-impl]]"heredoc 写 py 必踩转义坑"同源——这次 md 也中招。）

**Why:** 首个"native 状态机对象 + 前端形状"双层模块先例（区别于 decimal 的值类型/base64 的纯函数内核）；后续同类（如未来 toml/ini 解析器）可复制本模板。
**How to apply:** 偏差记档=from csv import * 不认 __all__/type(r) 报 `reader`（CPython `_csv.reader`）/专有类型不可脚本继承/**字串参数只收 str**（[[pyonlua-u32str-round]] 一般化裁定）/`max(key=)` 静默忽略与 raw 串 `\'` 两条语言面坑仅记档未修。相关：[[pyonlua-base64-round]]（同型双层先例）、[[pyonlua-u32str-round]]、[[pyonlua-v012-remove-csv-toml-hashutil]]（已被取代）。

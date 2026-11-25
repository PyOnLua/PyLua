---
name: pyonlua-decorators-stdlib-qa
description: 2026-11-21
  能力面QA：装饰器5个清单(🔴@dataclass已于2026-11-22借鉴轮B交付见文内更新)；增强赋值/range类型对象均已交付确认；标准库全内嵌prelude.cpp非外置.pyl(可外置分级:14零耦合+functools/threads耦合,🔴缓存遮蔽)；包机制=简化版(无__init__.pyl)；sys.path默认序+venv消费端确认；io库=混合层(File/open native vs StringIO/BytesIO pyl不同基类)；.plc跨平台互载(小端规范编码,LE理由已答)但字节级不恒等(M6 salt随机+source路径串)；prelude预编译.plc裁定=可行但收益小,17模块懒加载更优；17模块整体预编译.plc裁定=可行收益真实(xxd嵌入保单二进制,前置迁出C字符串+三耦合随迁,先实测boot占比)
metadata:
  node_type: memory
  type: project
  originSessionId: sess_3471f912-c81f-4410-836f-c4a5fcdcc269
---

2026-11-21 能力面 QA 实证（对用户"是否存在"类问题）：

**装饰器（共5个，另任意用户函数可作装饰器）**：
- `@property`（native T_WRAPPER，含 `.setter`/`.getter` 二级装饰，object.cpp:1342）
- `@staticmethod` / `@classmethod`（native T_WRAPPER，object.cpp:1074/1219）
- `@typed`（typing 模块脚本层，prelude.cpp:1779）
- `@functools.lru_cache`（脚本层，含 cache_info/cache_clear，prelude.cpp:348）
- 🔴**@dataclass 已交付**（2026-11-22 借鉴轮 B，stdlib/dataclasses.pyl，见[[pyonlua-v015-stdlib-files]]）：**json 三层互转已实证**（2026-11-23 复核）——层1 asdict/astuple 递归导出；层2 装饰器自动外挂 `to_json(**kw)`/`from_json(s)` classmethod，from_json 按字段注解**嵌套 dataclass 递归重建**（类名查 `_REGISTRY` 表，🔴重名类后写覆盖）；层3 `__json__` 协议桥（实例直接进 json.dumps 默认走 __json__→asdict）。有意裁剪：loads 不做类型标签重建，须走 from_json 显式入口。
- **仍无**：@abstractmethod、@contextmanager、@cached_property、functools.wraps

**已确认交付**：原位增强赋值（`pyl_arith_inplace` vm.cpp:345，见[[pyonlua-fix2-inplace]]）；range 类型对象暴露（runtime.cpp:1393 prim type 注册+vm.cpp:1078 构造器覆盖 isinstance bug 已修+start/stop/step 属性齐）。

**标准库分发形态**：无任何外置 .pyl 库文件——17 个脚本级模块（itertools/functools/collections/asyncio/codecs/datetime/subprocess/argparse/io/typing/pathlib/logging/socket/gzip/zipfile/threads 等）全部以 C 字符串内嵌 prelude.cpp，`rt_run_script_modules` 启动注册（prelude.cpp:3349）。仓库 .pyl 仅为 examples/benchmarks/tests。外置扩展两路：import 按 sys.path 探 `<名>.pyl/.plc`（含 .plz 包内，import.cpp:248，用户模块机制）+ .pil 二进制插件（见[[pyonlua-v012-loadlib]]）。

**数据类型体系（已确认存在）**：不可变 int(含bigint)/float/str(码点级)/bytes/tuple/frozenset/range/bool/None；可变 list/dict/set/bytearray；用户 class（继承/dunder/property）；NaN-boxing+TypeTag 注册表 GC，全型可序列化。

**包机制（简化版，与 CPython 差异明确）**：有——点分 `import a.b` 探 `<root>/a/b.pyl`（'.'→'/'，import.cpp:216）；`ensure_package` 隐式创建**空**父包 Module 并挂接子模块属性（import.cpp:66）；相对导入 `.`/`..` 按 module_name 上溯（import.cpp:293）；vm.modules 缓存支持循环导入；.plz 归档根三轮对称探测。**无**——`__init__.pyl`（父包永远空壳，不能有包级初始化代码）、`__package__` 属性、命名空间包。

**sys.path 默认序（实证 stdlib.cpp:1560+import.cpp:16）**：①脚本目录（`pyl_set_script_dir` 反射插入 `[0]`，CLI 运行主脚本前设，`-c`/交互无此项；threads 子 VM 继承）→ ②`PYLUAPATH` 各项（设置时，按平台分隔符 Win `;`/POSIX `:` 拆分）→ ③`.` → ④`lib`。活 list，运行期 append/remove 即时生效；.plz 归档文件可作条目。

**venv（已确认存在，v0.12 消费端，stdlib.cpp:291/1667，详见[[pyonlua-v012-syspath-venv]]）**：启动自动探测 `PYLUAVENV` → 否则 exe 目录 pyvenv.cfg（无则静默）；site-packages 入 sys.path（查重后插 `.` 之前，script_dir 首位不动）；sys.prefix 重设+base_prefix/exec_prefix 三属性；`sys._init_venv(path)` 手动重入安全。无创建端命令——venv 目录由 `python -m venv` 或手工搭建。

**内嵌模块可外置 .pyl 分级（2026-11-21 分析，未实施）**：脚本层依赖全是全局 builtin（`__sock_*`/`__net_*`/`__zip_*`/`__th_*` 等私有钩子在 runtime.cpp:1281-1334 全局 reg_native 可达）+公开 native 模块，不依赖内嵌本身。**零耦合 14 个可直接外置**：itertools/collections/argparse/typing/pathlib/logging/datetime/subprocess/io/socket/gzip/zipfile/codecs/asyncio。**有耦合 2 个需小改**：functools（boot 后 native reduce 反向注入模块，prelude.cpp:3370，需脚本内绑定或延迟注入）、threads（import.cpp:200 特判挂点 pyl_run_threads_module+rt_register_threads 注入）。🔴**缓存遮蔽**：import 先查 vm.modules，内嵌模块启动即入缓存——外置必须删掉对应 run_script_module 行，否则磁盘文件永不被读。落点现成（默认 sys.path 含 lib + .plz 支持）；防逆向 M6 下外置应发 .plc 加密字节码非明文 .pyl；收益=启动免编译执行 17 模块+二进制缩小+库独立更新；代价=丧失单二进制分发。

**.plc 跨平台确定性（2026-11-21 实证 serial.cpp）**：语义层跨平台互载（Win 编译 .plc 可在 Linux/macOS 运行，前提 pylua 版本一致=格式版本 v7 匹配）——编码逐字节小端规范（w32/w64 LSB-first，无结构体内存 dump）、常量池逐类型规范（int48/int64/double IEEE754 位模式/str/bytes/bigint base-10^9 肢）、版本号+CRC32 自校验拒坏。**字节级不逐位相同**两处（均不影响互载）：① M6 salt=`m6_make_salt()` time×栈地址混合（serial.cpp:52）——同机两次编译密文都不同（设计使然），salt 8 字节随文件存，解密方读 salt 派生密钥；② 嵌入 source 路径串随编译路径差异（`--strip` 脱敏为 `<script>`）。**选 LE 非 BE 的理由**（已答用户）：全目标平台（x86/x64/ARM64 三系统）皆小端——LE 与宿主序一致留 memcpy 快路径余地；ELF/PE/Mach-O/protobuf/DWARF 事实标准全 LE；本实现逐位移位写入 LE/BE 性能无差——纯约定选择，BE 无任何收益。

**prelude 预编译 .plc 提问裁定（2026-11-21，未实施）**：可行——`pyl_deserialize_buf` 机制现成（build 期 pyluac 编译→字节数组嵌入→boot 期反序列化 exec_module_proto，零新代码路径）；但 prelude（异常层级）仅几十行编译成本微秒级，启动大头是 17 个脚本模块每次 boot 全量编译+执行；代价=引入"改 prelude 源码须重新生成 .plc 并重嵌入"构建同步纪律（版本错配启动即坏）。**更优路线**：17 模块学 threads 先例（pyl_run_threads_module 懒加载挂点）做懒加载——零格式风险、不 import 的程序零成本。

**17 模块整体预编译 .plc 裁定（2026-11-21 续问，未实施）**：可行且收益真实（源码约两千行，boot 期 lex/parse/codegen 全跑 vs deser 线性读，差一个量级）——路径现成：build 期 pyluac 批量编译→字节数组嵌入二进制（xxd -i，**保住单文件分发**，优于外置文件方案）→boot 期 pyl_deserialize_buf+exec_module_proto。**前置改造**：17 模块源码须先迁出 prelude.cpp 的 C 字符串（否则两份源码漂移，即既定外置方向）；**三处耦合随迁**：functools reduce 注入改 import 后注入、threads 懒加载挂点（import.cpp:200）、PYLUA_NO_PRELUDE 开关。代价：build.sh 生成步骤+格式版本 v7 与运行库锁死（改任一模块须全量重建）。**建议先实测 boot 期 17 模块编译占比**——若仅数 ms 则懒加载更简单且零格式风险。

**io 库分层（已确认混合实现，D9 原则）**：脚本层=IO_SRC 内嵌 pyl（prelude.cpp:1798）——IOBase/StringIO/BytesIO/UnsupportedOperation/SEEK_* 常量，纯 pyl 内存缓冲区；native 层=File 类型本体（T_FILE 真实磁盘/标准流）+`open()` 内建（runtime.cpp:1164/1325）+sys.stdout/stderr/stdin（std 标记 File）。即 `open()` 返回 C++ File，StringIO/BytesIO 是 pyl 脚本类且**不与 File 同基类**（继承 pyl 版 IOBase 形状层）。

**Why:** 避免重复全仓库 grep 验证这些存在性结论。
**How to apply:** 问装饰器/分发形态直接引用本档；dataclass+json 互转已存量存在（答"能否互转"=能，三层）；contextmanager/cached_property/wraps 若被要求实施属新增功能非存量。

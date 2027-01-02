# Python 3.15 兼容路线图（接口级）

> 状态：**已定稿（2026-12-01）；主体已分轮实施**（2026-12-03/04/05：stdlib 各阶段、网络/TLS、调试体系、DB-API/SQLite、MariaDB、psycopg 原生层等）。本文保留为路线图与决策记录；未对齐的接口/行为边界以[已知问题](已知问题.md)为准。
> 本文是路线图与决策记录，不是实施承诺；每期启动前需按当时代码基线重新评审。

目标：让 Python 3.15 的 `.py` 代码以**接口级兼容**运行——`import` 成功、常用 API/签名/返回形状存在、常见路径行为对齐。**不追求 CPython 全量兼容**，不做全盘复刻。

---

## 1. 背景与定位

- PyOnLua/PyLua 的定位是"语法像 Python、内核像 Lua 的轻量脚本语言"，语义基线为 **Python 3.15**（2026-12-03 起由 3.12 上调），`sys.version` 报 `3.15.2`；尚未对齐的语义偏差仍以[已知问题](已知问题.md)为准。
- 标准库为三层架构（详见[标准库说明](标准库说明.md)）：
  - **原生层**：C++ 直实现，`vm_bootstrap` 注册；公开模块/内核（`math`/`sys`/`gc`/`serialize`/`weakref`/`zlib`/`array` 与 `_time`/`_json`/`_os`/`_re`/`_random`/`_decimal` 等）多数配 `stdlib/` 脚本前端，其余原生模块首次导入懒注册（见[标准库说明 §1](标准库说明.md)）。
  - **脚本层**：`stdlib/` 顶层模块 + 包目录（`email/html/http/urllib/xml` 镜像 CPython；`db`、`debugger` 为项目扩展，顶层留兼容 shim）。
  - **外置 `.pil` 层**：二进制插件（当前 C99 ABI v12，70 槽；ABI 演进见 [插件开发](插件开发.md)）+ 脚本前端，先例为 `_ctypes.pil`。
- 不支持场景 A（在 `import` 链加载磁盘 CPython `.pyd`/`.so` 扩展 ABI）；`import` 探测链为源码/`.py`/`.plc`/`.pil`。场景 B（外部宿主链接/加载 `libpython3.15.so` / `python315.dll` 二进制兼容库驱动内嵌 PyLua）已于 2027-01-02 落地基础版，见 [Python 3.15 二进制兼容计划及说明](python3.15二进制兼容计划及说明.md)。
- 兼容口径是**接口级**：模块可导入、常用 API 存在、常见路径行为正确；边界与偏差逐条写入[已知问题](已知问题.md) §3.3。

### 决策摘要

| 议题 | 决策 |
|---|---|
| 实现形态 | 纯 `.pyl` 优先；新原生模块默认 `.pil` 外置插件 |
| `complex` | 不在核心引入；将来以 `.pil` 外置（Phase D，低优先级） |
| `1j` 字面量 | **不支持**（保持语法错误），记入已知偏差 |
| `hashlib` | `.pil` 外置（参考 CPython C 实现），核心零改动（Phase D） |
| 序列化 | `serialize` 为唯一底座；**不实现 pickle/marshal** |
| mimalloc | 构建期探测到即**默认全进程 override**；不引入 `mi_stl_allocator` |
| `OrderedDict` | 已有实现，只补接口与测试 |
| `property/classmethod/staticmethod/slice` | 真类型化，**优先实施（Phase A 首位）** |
| `tarfile` | 暂缓 |
| 高层网络/TLS | **已完成（2026-12-03）**：`socket/_socket.pil`、`select/selectors`、`socketserver`、`ipaddress`、`http`、`urllib`、`email`、`xml`、`ssl/_ssl.pil`（动态 OpenSSL 3.x） |
| threading/进程兼容层、GUI、pip/ensurepip | 明确不做（`venv` 基础能力已于 2027-01-02 落地，不含 pip/ensurepip） |

---

## 2. 现状盘点（2026-12-01 定稿时快照）

- **已提供**：45 个懒载脚本模块 + `_prelude`；原生公开模块 9 个 + 原生内核 10 个；`_ctypes.pil` 外置插件；`tests/suite` 实际覆盖约 48 个模块名。
- **主要缺口不是单个库，而是共用底座**（见 §3）；整模块缺失集中在六簇：
  1. 加密/哈希：`hashlib/hmac/secrets/binascii/uuid`（`zlib.crc32/adler32` 已有）；
  2. 文件工具：`shutil/tempfile/glob/fnmatch/filecmp/stat/errno`；
  3. 数据格式与文本：`struct/pickle/tomllib/configparser/pprint/string/textwrap/difflib`；
  4. 网络高层：`urllib/http/email/xml/ipaddress/socketserver`（以后做）；
  5. 并发兼容层：`threading/queue/concurrent.futures/multiprocessing`（不做）；
  6. 开发工具：`unittest/doctest/ast/dis/tokenize/traceback/importlib`。
- **已实现但缺关键 API**（2026-12-03 更新：`json.dump/load/Encoder/Decoder`、`time.struct_time/strftime/strptime`、`io.TextIOWrapper/BufferedReader`、`os.makedirs/scandir/urandom/realpath`、`sys` 元信息均已补齐；余下主要是 `datetime` 的 `date/time` 类与 `datetime.strftime/strptime/isoformat`）。

---

## 3. P0：共用基础能力缺口（按被依赖广度排序）

| # | 底座能力 | 现状（证据） | 解锁的模块 |
|---|---|---|---|
| 1 | os 文件系统/熵源面 | **已完成（2026-12-03）**：`makedirs/scandir/urandom/strerror/cpu_count/access/chmod` + `os.path.realpath`（用例 508；`scandir` 脚本层，`follow_symlinks=False` 记入已知问题） | ~~`tempfile/shutil/glob/secrets/uuid/pathlib`~~ |
| 2 | time 结构/文本面 | **已完成（2026-12-03）**：`_time` 原生内核 + `stdlib/time.pyl`（真 `struct_time`、`strftime/strptime/asctime/ctime`；用例 509）；`localtime/gmtime` 改返回 `struct_time` | ~~`logging` 的 datefmt、`calendar`、日期类库~~ |
| 3 | 异常回溯基础设施 | **已完成（2026-12-03，接口级）**：`traceback`（FrameSummary/StackSummary/extract_tb/format_tb/format_exception(_only)/format_exc/print_*/TracebackException）+ `linecache` + `sys.exc_info()/sys.exception()`（用例 514）；`__traceback__` 仍是文本快照，`extract_tb` 从文本解析（记入已知问题） | ~~`logging.exception`、`unittest`、`warnings` 的文件/行号~~ |
| 4 | io 文本/缓冲层 | **已完成（2026-12-03）**：`TextIOWrapper/BufferedReader/BufferedWriter/RawIOBase/BufferedIOBase/TextIOBase` + `io.open` 双层形态（文本模式 = 二进制 `open` + `TextIOWrapper`；用例 512）；File 仍无 `newline` 属性（记入已知问题） | ~~`csv/subprocess/unittest/zipfile/gzip/json.dump`~~ |
| 5 | 内建数值/字节方法 | **已完成（2026-12-02）**：`int.to_bytes/from_bytes/bit_length`、`bytearray.fromhex` 已补齐（`methods.cpp` + `bigint.cpp` 字节序底座；用例 507） | ~~`struct/hashlib/uuid`~~ |
| 6 | datetime 完整面 | **已完成（2026-12-03）**：`date`/`time`/`tzinfo`/`IsoCalendarDate` 补齐，`datetime` 继承 `date`；`isoformat/fromisoformat/strftime/strptime/combine/replace/isocalendar/astimezone` 落地（用例 518；`fold` 仅存储、naive `%z/%Z` 为空串、自定义 tzinfo 按 `utcoffset` 处理，记入已知问题） | ~~`logging`、`calendar`、日期代码~~ |
| 7 | sys 运行时元信息 | **已完成（2026-12-03）**：`implementation/intern/get·setrecursionlimit/getrefcount/flags/dont_write_bytecode/stdlib_module_names/path_importer_cache/hexversion`（用例 510；refcount 与递归上限为接口桩，记入已知问题） | ~~`typing/annotationlib`、导入器风格代码~~ |
| 8 | json 流式/对象面 | **已完成（2026-12-03）**：`_json` 内核 + `stdlib/json.pyl`（`dump/load/Encoder/Decoder/JSONDecodeError/raw_decode/object_hook`；用例 511；`separators`/`parse_*` 均生效，默认分隔符自 2026-12-21 起同 CPython） | ~~配置/日志/序列化类库~~ |
| 9 | 哈希/校验底座 | **已完成 hashlib（2026-12-03）**：`_hashlib.pil`（MD5/SHA1/SHA224/SHA256/SHA384/SHA512；`third_party/hashlib` + manifest）+ `stdlib/hashlib.pyl`（`new/md5/sha*/pbkdf2_hmac/file_digest`；用例 519）；`binascii` 仍缺 | ~~`hmac/secrets/uuid`~~、`binascii`/摘要类代码 |
| 10 | 复制/归约协议 | **已完成（2026-12-03，接口级）**：`copy`（copy/deepcopy/Error/dispatch_table；原子/内建容器/实例/循环 memo/`__copy__`/`__deepcopy__`）+ `copyreg`（dispatch_table/pickle/constructor 桩；用例 515） | ~~`deepcopy`、`dataclasses.replace`~~ |
| 11 | 内省/导入底座 | `inspect` 仅 `getattr_static/isclass`；无 `importlib/pkgutil` | `unittest` 发现、装饰器/插件库 |
| — | `errno/stat` | **已完成（2026-12-03）**：`errno` 平台错误码 + `errorcode`；`stat` 权限常量、`S_IFMT/S_IMODE/S_IS*`/`filemode`/`ST_*`（用例 513） | — |
| 12 | 文本工具层 | 无 `string/textwrap/pprint/reprlib/difflib` | `unittest` 断言 diff、`argparse` help、`traceback` |

---

## 4. 语言层

### 4.2 complex：外置落地（2026-12-03）

- 决策：核心不新增 `T_COMPLEX`；已以 `.pil` 外置方式落地——语言层 `stdlib/complex.pyl` + 原生核 `_complex.pil`（`stdlib/cmath.pyl` 同轮），暴露方式为 `import complex`（不注入 builtins）。
- **`1j` 字面量仍不支持**：词法器不新增虚数后缀，`1j` 保持语法错误；`complex("1j")` 字符串解析可用；偏差已写入[已知问题](已知问题.md) §3.3。
- 复数通过 `import complex` 后的 `complex(re, im)` 构造；`real/imag/conjugate`、算术、比较、`hash`、`repr`、解析由脚本层实现，`abs`/`pow` 走 `_complex.pil` 核。

---

## 5. 外置 `.pil` 策略

### 5.1 定位

- **新原生模块默认 `.pil` 外置**，不作为内置模块，便于后期独立升级（只换 DLL/SO，不动核心）。
- 现有内置模块**本轮不迁移**；`_ctypes.pil` 保持既有形态。

### 5.2 适合/不适合外置

| 判定 | 模块 | 理由 |
|---|---|---|
| 适合 | `_base64`、`zlib`、未来的 `hashlib`/`complex`/`sqlite3`/`bz2`/`lzma` | 自包含、接口粗粒度、无 VM 值模型耦合（`complex` 除外，见 §6.2） |
| 不适合 | `math/time/sys/json/gc/serialize/weakref/array/_os/_locale` | VM 值模型、引导期/prelude、任意 `Value` 遍历耦合 |
| 不适合 | `_functools/_collections/_cProfile` | 微热函数，跨 DLL 间接调用不划算 |
| 需评估、不推荐 | `_re/_csv/_decimal` | 原生对象/状态机/内建算术耦合；`.pil` 化需脚本前端重构 |

### 5.3 `.pil` 的固有限制（写入文档，实施时必须遵守）

- 单文件 `embed` 构建**不内嵌 `.pil`**（`build.sh` 只内嵌脚本标准库；`_ctypes.pil` 同款限制）。
- 每平台单独构建/签名；插件 ABI 当前为 v12（`pyl_ApiV1` 70 槽；历史 ABI 演进与 v12 兼容口径见 [插件开发](插件开发.md)）。C++ 插件可选薄封装 `src/host/pylua_ext.hpp`（见 `插件C++封装.md`）。
- 插件对象（v5）：每个 `pyl_obj_hooks` 对应真类型（`type`/`isinstance`/类属性），支持 `getattr/setattr/free` 与 `mark/iter/next/len/getitem/contains/call/repr` 钩子、`PYL_OBJ_ALLOW_ATTRS` 脚本属性字典；**仍不支持** `setitem`/`delitem`/`hash`/`eq`/比较、原生句柄代理子类与从 C 造类（见 `已知问题.md` §3.4）。
- 当前 ABI 不保留旧 `.pil` 二进制兼容（`PYL_ABI_VERSION == PYL_ABI_MIN_VERSION == 12`），旧插件须按 v12 头重编；`pyl_obj_hooks` 的 `struct_size` 兼容规则不变；旧 `[value, error]` 列表错误约定冻结，新代码统一抛真实异常。
- 宿主分配的指针不能交给插件 `free`（反之亦然）；`.pil` DLL 有自己的 CRT。
- 7 步导入链中 `.pil` 是最后一步；入口符号为 `pyl_module_<name>`（`.` 换 `_`）。

---

## 6. Phase D 外置参考实现（低优先级）

### 6.1 hashlib.pil（已实施，核心零改动）

- 已落地（2026-12-03）：算法底座 `third_party/hashlib/`（MD5/SHA1/SHA224/SHA256/SHA384/SHA512，`MANIFEST.sha256` 由 `build.sh` 校验），插件 `src/ext/hashlib/hashlib_core.c` 仅包含 `host/pylua_ext.h`、导出 `pyl_module__hashlib`；有状态上下文用 `new_object` + `hooks->free`，方法经 `hooks->getattr` 绑定 self。
- 脚本前端 `stdlib/hashlib.pyl`：`new`、`md5/sha*/sha224/256/384/512`、`_Hash` 形状层（`update/digest/hexdigest/copy/name/digest_size/block_size`）、`pbkdf2_hmac`（HMAC 脚本实现）、`file_digest`、`algorithms_guaranteed/available`。
- 边界：`raise` 只能 RuntimeError 或 `raise_value`；`str_data/bytes_data` 指针仅在下次 API 调用前有效；v5 起已可用 `new_tuple` / `new_set` / `new_exception` / `raise_exception`（`hashlib.pil` 仍保留既有 `raise` 用法，不影响 v5 新驱动按异常优先实现）；无 sha3/blake2/shake/scrypt（记入已知问题）。
- 后续依赖已落地（2026-12-03）：`hmac`、`secrets`、`uuid` 均为纯脚本；`hmac` 复用 `hashlib.new`，`secrets` 新增 `random.SystemRandom`（`os.urandom`），`uuid` 新增原生 `time.time_ns` 并移植 3.15 的 RFC 9562 版本（用例 559–561）。

### 6.2 complex.pil（已实施，脚本层为主）

- 参考 CPython `Objects/complexobject.c` 与 `Modules/cmathmodule.c`；实际形态：`stdlib/complex.pyl` 承载构造/解析/四则/比较/hash/repr/abs/conjugate，`stdlib/cmath.pyl` 承载 cmath 全表面；`src/ext/complex/complex_core.c` → `_complex.pil` 只提供 `abs/phase/exp/log/sqrt/pow` 双精度核。
- **未改核心协议**：不扩展 `pyl_obj_hooks`，不新增 `T_PLUGIN` 分派；复数对象为脚本类（`T_INSTANCE`），直接复用既有 dunder 分派。
- **不实现 `1j`**；复数只能 `complex(re, im)` 或 `complex("...")` 构造；`cmath` 同轮交付。
- 构建：`build.sh` 产出 `build/Lib/_complex.pil`；单文件 `embed` 不含该核（与 `_ctypes.pil` 同限制）。

---

## 7. mimalloc：探测到即默认全进程 override

### 7.1 构建

- CMake：`option(PYLUA_WITH_MIMALLOC AUTO)` + `pkg-config mimalloc` / `find_path` / `find_library`。
- `build.sh`：`pkg-config --exists mimalloc` 或头文件 + 链接探测；失败静默回退并打印一行提示。
- 找到时：
  - 所有自有 C++ 编译单元注入 `-include mimalloc-new-delete.h`；
  - 所有自有 C 单元（含 vendored `yyjson/miniz/libmpdec/libffi`）注入 `-include mimalloc-override.h`；
  - 链接静态 `libmimalloc`（优先静态，避免多一个 DLL 部署项），并定义 `PYLUA_USE_MIMALLOC`。

### 7.2 运行期

- C 侧 `malloc/free/realloc/calloc` 由 override 头接管；`default_alloc` 保持原合同（此时 `malloc` 已是 `mi_malloc`）。
- C++ 侧因 `-fno-exceptions`，需提供"失败即 abort"的 `operator new/delete`（含数组、`nothrow`、`align_val_t`），内部调 `mi_malloc/mi_free`。

### 7.3 边界与风险

- Windows 上 override 只覆盖 EXE 与静态链接库；`.pil` DLL 有自己的 CRT，不受宿主 override 影响——需审计"宿主分配/插件释放"路径（`new_bytes/new_str` 为拷贝；`_ctypes.pil` 的 `self` 同侧释放）。
- 静态 libstdc++ 符号替换需确认无重复符号；调试工具/ASan 会失效或冲突。
- 需核对 `realloc/strdup/posix_memalign/aligned_alloc` 的覆盖面。
- 有/无 mimalloc 两种构建都必须能编译并通过测试。

### 7.4 不引入 `mi_stl_allocator`

- 全进程 override 已让 `std::allocator<T>` 走 mimalloc，显式 STL allocator 行为等价、收益为零。
- 自定义 allocator 是容器类型的一部分，会扩散到宿主 API/跨 TU 边界（例如 `pylua_api.h` 的 `std::string`/`std::vector`），风险大于收益。
- 仅保留为将来的性能调优选项：override 关闭 + 实测瓶颈 + 容器完全局限在单个 `.cpp` 时才考虑，且优先裸缓冲/`mi_heap_t`。

---

## 8. 其他既定项

- **OrderedDict**：已有实现（`stdlib/collections.pyl:277`，含 `move_to_end/popitem`）；补 `__reversed__`、`copy`、`fromkeys`、与普通 dict 相等语义偏差记录 + 单测；无 C++ 改动。
- **序列化**：`serialize` 为唯一底座（容器/bigint/bytes/Decimal/实例/循环引用；无协议版本参数）；**不实现 pickle/marshal**；未来如需要仅做 `serialize` 薄封装。
- **暂缓**：`tarfile`。
- **已完成（2026-12-03）**：`urllib/http/email/xml/ipaddress/socketserver/ssl` 与 `_socket.pil`、`pyexpat.pil`、`_ssl.pil`（详见 `已知问题.md` §3.3 与 `标准库说明.md`）。
- **以后做**：`shelve`（依赖 pickle，本仓未实现；CPython 3.15 的 `serializer`/`deserializer` 后续可基于 `serialize` 单独立项）、`bz2/lzma`（需 C）。
- **明确不做**：`threading/_thread/queue/multiprocessing/concurrent.futures` 兼容层（保留现有 `threads` 多 VM 模型）、GUI（`tkinter/turtle/curses`）、`pip/ensurepip` 安装链、CPython `.pyd` 扩展 ABI。
- **已完成（2027-01-02）**：`venv` 基础能力与最小 `sysconfig`（`EnvBuilder`/`create`/`main`、`pylua -m venv ENV`、全套激活脚本、启动期 `pyvenv.cfg` 父目录探测与 `<home>/Lib` 注入；无 pip/ensurepip、`symlinks` 回退复制；偏差见 `已知问题.md` §3.3）。
- **已完成（2027-01-02）**：`dbm` 模块家族（基线 CPython 3.15.2）：门面 `dbm`（`open`/`whichdb`/`error` 二元组）+ 纯脚本 `dbm.sqlite3`/`dbm.dumb` + 外置 `_gdbm.pil`/`_dbm.pil` 动态加载 `libgdbm`/`libgdbm_compat` 的 `dbm.gnu`/`dbm.ndbm`；探测序与 CPython 一致，四种磁盘格式与 CPython 双向互通（手工互读验证），用例 986–990；详见[dbm 模块设计及使用说明](子模块/dbm模块设计及使用说明.md)与 `已知问题.md` §3.3。
- **已完成（2027-01-02）**：POSIX 终端与伪终端 `termios`（POSIX 原生内置模块，平台条件常量 + `error` 异常类）、`tty`（`cfmakeraw/cfmakecbreak/setraw/setcbreak`）、`pty`（`openpty/fork/spawn`）与 `_os` POSIX 原语（`openpty/forkpty/fork/login_tty/setsid/pipe/_exit/waitpid/execlp/get_blocking/set_blocking/isatty/ttyname`）；Windows 上不可用（与 CPython 一致）；用例 984/985；详见[tty/pty 终端与伪终端模块设计及使用说明](子模块/tty_pty终端与伪终端模块设计及使用说明.md)与 `已知问题.md` §3.3。
- **只做接口桩**：`ast/dis/tokenize/symtable` 与自研字节码强绑定，提供接口存在性并在文档标注不可用细节。

---

## 9. 分阶段实施

### Phase A — 底座

mimalloc 可选 override。

### Phase B — 薄模块（纯 `.pyl`）

**Phase B 已全部完成（2026-12-03）**：`struct`（用例 520）、`binascii`（521）、`string/textwrap/pprint`（522–524）、`glob/fnmatch/shutil/tempfile`（525–528）、`filecmp/calendar/platform`（529–531）、`fractions/statistics/numbers`（533/534）、`reprlib/difflib`（537）、`tomllib`（539）、`configparser`（538）、`getopt/optparse`（540）、`shlex/colorsys/getpass/sched/graphlib/zipapp`（535/536）。偏差逐项见 `已知问题.md` §3.3。

### Phase C — 上层工具

`inspect` 补 `signature/isfunction/ismodule/getmembers`；`importlib/pkgutil` 最小面；`unittest/doctest`；`logging` 真 `exc_info`/`datefmt`；`warnings` 文件名/行号；`argparse` help 用 `textwrap`。

**C1 已完成（2026-12-03，用例 542–545）**：`inspect.signature`/`Parameter`/`Signature`/`BoundArguments`/`isfunction`/`ismodule`/`getmembers`/`getdoc`/`getmro`；原生补 `__code__` 的 `co_varnames`/`co_posonlyargcount`/`co_kwonlyargcount`/`co_flags`、函数 `__defaults__`/`__kwdefaults__`、`sys._getframeinfo`；`warnings` 文件名/行号；`logging` 真 `exc_info`/`datefmt` 与 `emit(record)`；`argparse` help/usage 折行。**C2 已完成（2026-12-03，用例 546）**：`importlib`（`import_module`/`__import__`/`invalidate_caches`/`reload`）与 `pkgutil`（`ModuleInfo`/`iter_modules`/`walk_packages`/`extend_path`/`get_importer`）。**C3 已完成（2026-12-03，用例 547）**：单文件 `unittest`（TestCase/Suite/Loader/Result/TextTestRunner/main + 常用 assert/skip/expectedFailure）。**C4 已完成（2026-12-03，用例 548）**：`doctest`（Parser/Runner/Finder/testmod/testfile/DocTestSuite + ELLIPSIS/NORMALIZE_WHITESPACE）。**Phase C 全部完成。**

### Phase D — 外置库与以后

`hashlib.pil`（已完成 2026-12-03）→ `hmac/secrets/uuid`（已完成 2026-12-03，纯脚本，用例 559–561）；`complex.pil` → `cmath`（无 `1j`；complex/cmath 已完成 2026-12-03）；**网络与 TLS 已完成（2026-12-03）**：`_socket.pil`（IPv4/IPv6 TCP/UDP/select）、`pyexpat.pil`（vendored expat）、`_ssl.pil`（运行期动态加载 OpenSSL 3.x）与 `urllib/http/email/xml/ipaddress/socketserver/ssl` 脚本层。

### Phase E — 调试体系（已完成 2026-12-04，用例 575–579 + C++ plc_localvars/breakpoint_env）

`sys.monitoring`（PEP 669 风格事件层 + tool 生命周期 + 全局/局部事件 + DISABLE/restart）、Frame/Code 对象与
`sys._getframe/_current_frames`、`sys.settrace/setprofile` 兼容桥、`cmd/codeop/bdb/pdb`、`breakpoint()` 与
`pylua --pdb`；局部变量调试信息自 `.plc` v18 格式引入（当前 `.plc` v28 明文 / v29 加密携带，只接受当前版本）。偏差与限制见[内置调试功能支持](内置调试功能支持.md)与 [pdb/bdb 调试使用说明](pdb_bdb调试使用说明.md)。
后续：远程附加（`--debug-listen`/`sys.remote_exec`）、tracing/sampling 剖析、post-mortem 帧对象。

### Phase F — DB-API 2.0 与 SQLite 驱动（已完成 2026-12-04，用例 588–595）

PEP 249 公共层 `stdlib/db/dbapi/__init__.pyl`（异常层级/类型对象/`ConnectionBase`/`CursorBase`）+ SQLite 前端
`stdlib/db/drivers/sqlite3.pyl`（`connect`/`Connection`/`Cursor`/`Row`、qmark 与命名占位符、legacy 与 `autocommit`
事务、`row_factory`/`text_factory`、`sqlite_errorcode`/`sqlite_errorname`）+ 外置原生低层
`_sqlite3.pil`（`src/ext/sqlite3/sqlite_core.c`，**运行期动态加载系统 SQLite**，与 `_ssl.pil` 同型）。
非 PEP 249 扩展接口：`stdlib/db/dbapi/ext.pyl`（`RowBase`/`TransactionBase`/`SavepointBase`/`ConnectionPoolBase`/
`Column`/`DescriptionBase`/`AdapterBase`/`TypeRegistry`/`ErrorInfo`/`IsolationLevel`/`DriverInfo`/`ServerInfo`/
`PreparedStatementBase` 与异步基类）与 `stdlib/db/dbapi/ext_conn.pyl`（`Timeout`/`RetryPolicy`）；SQLite 驱动已接线
`Row` 与 `Connection.transaction()`。设计见 [DB-API设计](DB-API设计.md)；偏差见[已知问题](已知问题.md) §3.3。
顶层 `stdlib/dbapi.pyl` / `stdlib/sqlite3.pyl` 为兼容 shim（`import dbapi/sqlite3` 不变）。
语义基线上调 CPython 3.15.2（2026-12-04）：口径为主要接口兼容，未对齐的接口缺口与行为差异见[已知问题](已知问题.md) §3.3。
后续：可插的 vendored SQLite 后端、类型转换器与 `backup`/`blobopen`/`serialize` 等 P2 面。PostgreSQL 已落地**原生低层** `_psycopg.pil`（`src/ext/psycopg/`，对齐上游 `psycopg.pq` 层，离线用例 604）与**完整 psycopg 3.3.9 兼容脚本驱动**（`stdlib/db/drivers/psycopg/` + 顶层 shim `psycopg`：同步/异步核心、pipeline、服务端游标、COPY、client/raw 游标、range/multirange/composite/enum/hstore 适配；离线用例 603/604，联机 605–609；使用与设计见 [PostgreSQL数据库驱动_psycopg3兼容使用说明及示例](子模块/PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md)）。

### Phase G — MariaDB 驱动（原生层与脚本层已落地 2026-12-04，离线用例 596；联机用例待测试库）

对齐 PyPI 包 `mariadb`（MariaDB Connector/Python 1.1 同步接口 + 2.0 的 URI 连接串、`asyncConnect`、
`create_pool`/`create_async_pool`）。脚本层 `stdlib/db/drivers/mariadb/`（`connect`/`Connection`/
`Cursor`/`ConnectionPool`、`constants`、`dbapi20`、`fieldinfo`，qmark 与 `%s`/`%(name)s` 占位符、
XA 两阶段提交；2.0 的异步接口为可等待门面）+ 外置原生低层 `_mariadb.pil`
（`src/ext/mariadb/`，**运行期动态加载 MariaDB Connector/C 3.4**，手写最小 ABI 并有开发机校验程序）。
使用与设计见 [MariaDB数据库驱动使用说明及示例.md](子模块/MariaDB数据库驱动使用说明及示例.md)；差异见[已知问题](已知问题.md) §3.3。
顶层 `stdlib/mariadb.pyl` 为兼容 shim。
待办：在真实服务器上执行 `tests/db/597–601` 并录制基线（需 `PYLUA_TEST_MARIADB`）；真正的
异步 I/O 卸载、批量协议 `executemany` 另行立项。

### Phase H — psycopg 3 兼容 PostgreSQL 驱动（已完成 2026-12-23，离线用例 603/604；联机 605–609 待测试库）

对齐上游 `psycopg 3.3.9` 的主要接口：原生低层 `_psycopg.pil`（`src/ext/psycopg/`，动态加载 libpq，
对齐 `psycopg.pq`，ABI v12）+ 脚本层 `stdlib/db/drivers/psycopg/`（`pq`/`errors` 254 个 SQLSTATE 类/
适配器与 `types/*`（bool/string/numeric/datetime/json/uuid/net/array/enum/composite/hstore/range/
multirange）/`sql`/`rows`/`Column`/`Transformer`/`generators`/`waiting`/`Connection`/`AsyncConnection`/
`Cursor`/`AsyncCursor`/`Transaction`/`AsyncTransaction`/`Pipeline`/`AsyncPipeline`/`ServerCursor`/
`AsyncServerCursor`/`Copy`/`AsyncCopy`/`ClientCursor`/`RawCursor` 等）+ 顶层 shim `stdlib/psycopg.pyl`
（`psycopg.*` 子模块别名，`__all__` 53 项）；异常类同时继承 `db.dbapi` 与 `psycopg.errors`；异步基于
asyncio `add_reader/add_writer`。使用与设计见 [PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md](子模块/PostgreSQL数据库驱动_psycopg3兼容使用说明及示例.md)，差异见
[已知问题](已知问题.md) §3.3。待办：在真实服务器上执行 `tests/db/605–609` 并录制基线（需
`PYLUA_TEST_POSTGRES`）。

---

## 10. C++ 改动规模

| 项 | 核心自有 C++ 行数 | 备注 |
|---|---|---|
| ~~内建数值/字节原语~~ | ~~200–400~~ | 已完成（约 200 行） |
| os/sys/time/json 小补丁 | 250–450 | `stdlib.cpp`/`runtime.cpp` |
| mimalloc override | 150–300 | 构建注入 + `operator new/delete` |
| `complex.pil` 协议钩子（若实施） | 300–600 | 不含 `1j` |
| **合计（不含 complex.pil）** | **约 950–1,850** | 其余模块零 C++ |
| hashlib.pil | 0（核心） | 插件 C 代码在 `src/ext/hashlib/`，不计核心 |
| complex.pil 插件 C 代码 | — | 约 2,500–4,000 行外部代码 |

---

## 11. 验收与维护

- **验收口径**：接口存在 + 常见路径行为对齐；不追求 CPython 全量测试通过。
- **偏差记录**：逐条写入[已知问题](已知问题.md) §3.3（含 `1j` 不支持、complex 仅构造形式、各模块裁剪）。
- **新模块/插件**：
  - 脚本模块同步 `tools/embed_stdlib.py` 的 `LAZY` 名单；
  - 新增 `tests/suite/NNN_<module>.pyl`（import + 代表 API 形状断言）；
  - 更新[标准库说明](标准库说明.md)；
  - 外置插件按[插件开发](插件开发.md)的 ABI 约定，并更新 `tests/doc_audit.pyl`。
- **构建与测试**（Phase 开始时执行）：
  1. `./build.sh release`（分别在有/无 mimalloc 环境）；
  2. `build/tests.exe` 全量；
  3. `build/pylua.exe --test-suite tests/suite`；
  4. `./build.sh check`（trav_check R1–R25、指针卫生、R14–R25 对照）；
  5. `examples/*.cpp` 宿主嵌入示例保持编译；
  6. 端到端 `.py` 兼容冒烟脚本（`struct/shutil/hashlib/tempfile/glob/json/unittest` 常用 API）。
- **插件 ABI**：扩展 `pyl_obj_hooks` 必须保证旧版 `.pil` 在 `struct_size` 判据下仍可加载。

---

## 12. 参考

- [已知问题](已知问题.md) — 现存缺陷、非目标与语义偏差
- [标准库说明](标准库说明.md) — 三层架构与模块全量参考
- [插件开发](插件开发.md) — `.pil` ABI、入口符号与构建方式
- [语言规范](语言规范.md) — 内建类型/方法面
- CPython 3.15.2 源码：`C:\Python\Python-3.15.2-src`（`Lib/`、`Objects/complexobject.c`、`Modules/cmathmodule.c`、`Modules/_hashopenssl.c` 等）

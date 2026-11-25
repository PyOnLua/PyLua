---
name: pyonlua-plugin-arch-stdlib-roadmap
description: 插件机制两阶段方案评估(仅方案未实施未裁定,2026-11-21)+标准库功能推荐分档清单
metadata:
  node_type: memory
  type: project
  originSessionId: sess_4afad094-e245-494f-9ee5-9293296f4466
---

插件机制方案评估（2026-11-21 咨询，**仅方案、未实施、用户未裁定启动**）。动机：集成 sqlite3 等重 native 依赖而不膨胀核心仓。

**两阶段推荐**（A/B 不冲突）：
- **阶段 0 方案 A 静态可选编译**：CMake `-DPYL_WITH_SQLITE=ON`，vendor amalgamation（单 C 文件零依赖，编译增量 ~1-1.5MB），发行 full/lite 两 flavor，默认 OFF 即不膨胀——yyjson 同形态零新机制，半天。sqlite 桥 ~400 行（open/exec/prepare/step/bind/column）与加载方式无关。
- **阶段 1 方案 B 动态库插件基建**（真插件，四支柱）：① `.pil` 动态库导出 `pyl_plugin_init(VM&)`；import 查找序=内置模块→`plugins/<name>.pil`→script_dir；② 最小稳定 C ABI：`pyl_plugin_abi_v1` 版本宏 + 首批仅 ~20 个 extern "C" 函数（实参读/int/str/bytes/list/dict 构造/抛错/pyl_call）——ABI 即永久承诺，首版越窄越安全；③ **句柄式 GC 协议（最大风险点，v0.9.1 红灯族邻域）**：插件禁裸持 GC 指针，一律经栈槽/pin 句柄（Lua lua_State 同型）；插件限 VM 线程内同步调用、禁自起线程碰 VM（跨线程走 threads 多 universe，D7 不破）；④ -fno-exceptions 边界：插件 noexcept，错误走 pyl_error 通道。现有 `NativeFn(vm,args_base,nargs,kw)` 签名天然 Lua 形态兼容。
- 否决项：C 子进程 RPC（避开 ABI/GC 但进程开销+拷贝，不合适 sqlite）；D WASM（又 vendored 一引擎，与精简定位冲突）。argparse/random/logging 等轻件**不该做插件**（脚本库直进核心仓）——插件位只留重 native 依赖（sqlite/zlib/图形/硬件）。
- 风险：GC 跨界违约=悬挂类红灯（需契约碑+地址区间断言，与 GC 双轨②护栏可共用）；Win/Linux 加载器差异纯工程量；与 M6 防逆向不冲突（可选外挂非分发依赖）。

**标准库推荐分档**（同日咨询）：高性价比=argparse(CLI 首要形态)→weakref(GC 生态标配,sweep 时清理)→random→logging→pathlib→同步 socket(复用 aio 底座 ~150 行)，均脚本库级零架构风险；中档=zlib/gzip vendored、sqlite3、`__slots__`(内存+属性提速)、cProfile 形态采样器(自研 VM pc 采样独有优势 ~150 行)、TaskGroup(asyncio 3.11 薄壳)、os 补全；低优先=xml、threading 兼容层(**与 threads 多 universe 语义冲突,不建议同形**)、unittest、venv/pip(与单二进制哲学相悖)。个人首推顺序：argparse→weakref→random→同步 socket→zlib|sqlite。

**zlib/gzip 评估结论**（2026-11-21 咨询）：二进制膨胀 **~100-150KB（+2~3%）**——zlib 本体静态编入 ~90-130KB + gzip 壳（流式封装+头尾/crc32）~10-20KB；可选 zip 容器层再 +30-50KB（格式解析可脚本库，仅 deflate 条目依赖 zlib）。是所有候选 native 依赖最轻（sqlite 的十分之一，比 codecs 码表 415KB 还小）——按此体积**直接 vendored 静态编入即可，无需可选编译/插件**。技术要点：zlib 与 gzip **压缩算法本体相同（都是 DEFLATE，RFC 1951）**，仅封装不同——zlib 格式(RFC 1950)=DEFLATE+2 字节头+Adler-32 尾；gzip 格式(RFC 1952)=DEFLATE+文件头(1f 8b 魔数/元数据)+CRC32 尾；zlib C 库同一引擎 `deflateInit2` 的 windowBits 一档切换（0-15 裸/`+16` gzip/`+32` zlib 自动探测）——集成时压缩核心一份、两个 API 形态薄壳。

**zlib 与外置库平台矩阵 QA（2026-11-21 三次咨询，loadlib 交付后）**：zlib 裁定重申=**内置 vendored 静态编入**（判据=体积/演进诉求值不值得外置分发成本——插件位只留 sqlite/图形 MB 级）；附带红利=内置后可 zlib 压缩内嵌资源（prelude 源码/码表 415KB）反哺体积趋近零。**外置 .pil 平台矩阵**：Win/Linux 完整；macOS 完整（分发需 codesign/公证，.pil 本体也要签）；**iOS 仅 App 包内签名库、禁运行时下载**（SDK 协议+代码页签名强制，违反拒审）；**Android 7.0+ 仅 APK lib/→nativeLibraryDir、禁运行时下载 .so**（linker namespace W^X；Android 15+ 另有 16KB 页对齐）——移动端禁的是"运行时下发"非"动态加载"本身；loadlib 设计零改动兼容（宿主把 script_dir/PYLUAPATH 指包内目录即可，import 探测本就是 roots+相对路径形态）；函数指针表 ABI 移动端占便宜（零链接宿主符号，单一自含 .pil 入包即用）。移动端交付本就是已知问题.md:246 远期项。

相关：[[pyonlua-project-decisions]]（M6/单二进制约束）、[[pyonlua-backlog-difficulty]]（真剩清单）、[[pyonlua-v051-yyjson]]（vendored 先例）、[[pyonlua-gc-dualtrack-optimization]]（断言护栏共用）。


**2026-11-21 更新**：方案 B 已具体化为 loadlib 完整设计并经用户逐项裁定（内建 loadlib/import 集成/pyl_module_<名> 入口/T_PLUGIN 对象），待批实施——详见 [[pyonlua-loadlib-plan]]；本文件的 A 静态可选编译（WITH_SQLITE）仍独立未裁定。

**2026-11-21 二次终态（B 方案已交付）**：loadlib 已实施完毕并全绿验收（形态演进：非原案 pyl_plugin_init 固定入口/宿主导出符号，改为 `pyl_module_<模块名>` 入口 + **函数指针表**传入——插件零链接）。详见 [[pyonlua-v012-loadlib]]。sqlite 桥（open/exec/prepare/step/bind/column）随时可挂此底座。

**2026-11-21 终态更新**：stdlib 推荐清单已按用户裁定交付 v0.12（argparse/weakref/random 补全/同步 socket + logging/pathlib/TaskGroup/os 补全/cProfile；__slots__ 延后单独轮；sqlite/zlib 未启动——插件机制仍仅方案）。详见 [[pyonlua-v012-stdlib-vmfixes]]。

**stdlib 现状盘点快照**（2026-11-21 QA 核实，回答"有 X 吗"类问题免重查）：
- `sys`（stdlib.cpp:1365）：exit / path（PYLUAPATH 环境变量 + "." 两项）/ argv（CLI pyl_set_argv 填充）/ stdout / stderr（std 标记 File，fp 恒空运行时解析 vm.out/errout，禁 close）。缺：modules、version*/platform、stdin、executable、maxsize、setrecursionlimit
- `os`（stdlib.cpp:1389）：getenv/environ(只读快照)/system/getcwd/listdir/mkdir/rmdir/rename/remove/walk/getpid + 常量 sep/pathsep/name("nt"|"posix")/curdir/pardir + `os.path` 子模块（exists/isfile/isdir/join/basename/dirname/splitext/getsize/abspath）。缺：chdir、stat/utime、environ 写回、popen、realpath/relpath/normpath/split、cpu_count；POSIX spawn/fork 族裁定不做（subprocess 兼容路线覆盖）
- **无 File/io 模块**：文件 = 内建 `open()` → T_FILE 对象 + PK_FILE 方法表（read/readline/readlines/write/writelines/close/flush/seek/tell/__enter__/__exit__，methods.cpp:1515）；enc/errs 编码态 v0.11、'b' 模式产 bytes。缺：io.StringIO/BytesIO、newline/buffering 参数、fileno
- `with` 语句：✅ v0.3.3 交付——__enter__/__exit__(exc_type,exc_val,exc_tb) 三参、嵌套简写 `with a, b:`、finally 先压栈契约；缺 contextlib.contextmanager
- 环境变量生态：PYLUAPATH（对标 PYTHONPATH）+ PYLUA_GC_STRESS/GUARD/POISON（GC 调试开关）

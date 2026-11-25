---
name: pyonlua-v015-stdlib-files
description: ✅v0.15 stdlib
  文件化交付：弃单一二进制裁定、stdlib/17文件源头、内嵌可选(.plc优先/--plc-only)、build/Lib发现位、kit附带stdlib/、pyl_load_stdlib
metadata:
  node_type: memory
  type: project
  originSessionId: sess_c118795a-492e-464f-9b41-aa4ecba5b591
---

**用户方向裁定（2026-11-22）：不再追求单一二进制发行**——.pyl 不必打包进二进制，脚本库文件化为主、内嵌机制仅保留（此前 v0.12-14 的「17 模块全内嵌 prelude.cpp」形态终结）。

✅同日交付全绿：suite **100/100**（新增 301_stdlib_files）+ tests 156/0 + 内嵌门禁×2（gen 纯 SRC / gen --plc-only 纯字节码均 100/100）+ PYLUAPATH 独立通道 + 裸 VM 回归 + deser 自愈（腐蚀 logging.plc 降级文件装载）。

- **stdlib/** = 脚本库唯一源头：17 文件（`_prelude.pyl` 异常类层级 + 16 模块；LF、.gitattributes eol=lf）；`tools/embed_stdlib.py extract` 一次性迁移（往返校验 + gen∘extract 恒等 17/17）；改脚本库=改 stdlib/*.pyl，**勿再改 prelude.cpp 找源码**（那里只剩装载机制）。
- **prelude.cpp 3394→~300 行**：`__has_include("prelude_src.inc")` 挂可选内嵌（**2026-11-23 起加 `PYLUA_EMBED_STDLIB` 宏守卫成双层，见下**）；STD_EAGER 单一急载名单（🔴与 embed_stdlib.py EAGER 两处同步；懒载模块零登记）；统一解析链 = 内嵌 PLC→内嵌 SRC→文件 `.pyl`→`.plc`（源先码后）。EXC_MAP/reduce 注入/threads 懒加载语义原样。
- **发现位 = build/Lib**（build.sh/CMake 构建后拷贝；可执行经 `<exe>/Lib` 槽命中，CWD 无关）；POSIX 桌面 v0.15 补 `<exe>/Lib` 槽（插在 /usr/lib/pylua 前位，299 断言两平台不受影响）。部署=可执行+Lib 同放。
- **内嵌可选 → 须显式（2026-11-23 用户指令"正常编译不要引入 prelude_src.inc，除非明确指定"；已提交 cbfdf42，luagc 分支）**：唯一入口 `./build.sh <mode> embed`（第二位置参数，任意档可叠加）= 自动 `python tools/embed_stdlib.py gen` + `-DPYLUA_EMBED_STDLIB`；prelude.cpp 守卫 = 宏 && `__has_include` 双层——**.inc 在场不生效**（普通构建仅打一行 note），有宏缺文件 `#error`。起因 = 本地残留 .inc（11-23 02:08 生成）经旧 `__has_include` 单层静默把所有"正常"构建翻成内嵌形态（prelude.o 多 148KB）。纯字节码形态 = `EMBED_GEN_FLAGS=--plc-only ./build.sh release embed`；gen 的 .plc 优先加新鲜度规则（mtime ≥ .pyl 才采用，陈旧回退 SRC；--plc-only 陈旧即报错）。CMake 无内嵌开关（手工 gen + 宏）。.inc 不检入（gitignore）；坏 .plc deser 自愈降级（stderr 注记不进 .out 比对——runner 在 vm_create 后才重定向 errout）。
- **默认二进制实证零脚本文本**（2026-11-22 用户问询后验证）：`del _WVD`/asyncio 注释/`usage: ` 三串在 build/pylua 0 命中（源文件对照命中证明串有效）；机制=（2026-11-23 起）普通构建永不定义宏、永不调 gen，只编恒 miss 桩；进二进制唯一路径=`./build.sh <mode> embed`；验证判据=`nm build/libpylua.a | grep -c EMB_`（普通=0，内嵌=24；内嵌自足性=移开 build/Lib 后 import 照常）。M6 注意：普通 `gen` 若嵌 .pyl=明文源码躺在二进制（同迁移前旧形态）；内嵌需求应走 `--plc-only`（仅 v7 加密字节码）。
- **pyl_load_stdlib(vm)** 新导出（pyl.h）：宿主 add_path 后补装载，幂等（exc_types[EXC_BASE]/vm.modules 缓存去重）；kit 附带 `stdlib/`（🔴Win 大小写陷阱：kit 内目录名不能用 Lib——与 lib/ 在 NTFS 同目录混装 .pyl 与 .a/.dll）。
- 🔴实施坑：prelude.cpp 转义串 blob 内夹**行注释**（解析器须跳过）；后缀判定 `ext[1]`（.pyl='p'/.plc='l'，写成 'y' 导致 .pyl 走 deser 恒 miss）；raw 提取须 CRLF→LF 归一。
- **native 异常规范已记档**（嵌入指南 §5.5 + pylua_ext.h 头注，用户指示）：脚本层异常零预载；native 抛错=复用 ExcKind 族或 zlib 先例（自身注册时机 __create_class__，不进全局 bootstrap）。
- 并发会话在途：docs/已知问题.md 的 GC 教训一改写（已暂存）非本会话产物，勿动勿回退。

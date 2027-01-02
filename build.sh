#!/usr/bin/env bash
# PyOnLua 构建脚本 — 产物：pylua/pyluac/tests 三可执行 + testext.pil 测试插件
#   + 嵌入分发双形态：build/libpylua.a（静态）/ build/pylua.dll|libpylua.so（动态）
#   + build/embed-kit/（第三方头件包：include/{pyl.h,host/*} + lib/*）
#   + 嵌入示例门禁（examples/*.cpp 编译运行）
# 用法：./build.sh [release|debug|apicheck|trace|check|mm|mm-apicheck] [embed]（embed = 内嵌标准库，见下方「内嵌标准库」段）
# 依赖：yyjson 0.13.0 + miniz 3.1.2 + libmpdec 2.5.1（vendored，构建期校验；见 third_party/*/README.md）
# 分配器：release 默认编 mimalloc 3.7.2 为独立覆盖库并链接（全进程 malloc/free + C++ new/delete）；
# MIMALLOC=0 关闭，其它档位默认关闭、MIMALLOC=1 可显式开启
# 可选：PIL=all 强制重生成全部 .pil；PIL=_ctypes,testext 只强制点名目标（逗号分隔、无空格）。
#       默认增量：已存在的 .pil 直接跳过（不比较时间戳）——改了 src/ext/ 或 ABI 头后须点名重建
# （libuv 曾于 v0.7 引入、v0.8.1 移除——asyncio 为纯脚本无栈实现，无外部 I/O 依赖）
# 
# 事后压缩exe/dll等，这里仅做记录
# strip build/pylua.exe          # 去 debug 段+符号表
# objcopy --strip-debug build/pylua.exe   # 只去调试信息，保留符号表
set -e
set -o pipefail
cd "$(dirname "$0")"

LLVM_MINGW_HOME="${LLVM_MINGW_HOME:-/d/Tools/llvm-mingw-20261215-ucrt-x86_64}"
if command -v cygpath >/dev/null 2>&1; then
  LLVM_MINGW_HOME="$(cygpath -u "$LLVM_MINGW_HOME")"
fi
if ! command -v clang++ >/dev/null 2>&1 && [ -d "$LLVM_MINGW_HOME/bin" ]; then
  export PATH="$LLVM_MINGW_HOME/bin:$PATH"
fi

CXX="${CXX:-clang++}"
CC_="${CC:-clang}"
AR_="${AR:-llvm-ar}"
if ! command -v "$AR_" >/dev/null 2>&1; then AR_=ar; fi
if "$CXX" --version 2>/dev/null | grep -qi clang; then
  unset C_INCLUDE_PATH CPLUS_INCLUDE_PATH CPATH LIBRARY_PATH
fi
MODE="${1:-release}"   # release | debug | apicheck | trace | check | mm | mm-apicheck
EMBED="${2:-}"         # embed = 内嵌标准库；缺省空 = 纯文件装载（缺省形态）
# release 默认启用 mimalloc；显式 MIMALLOC=0/1 覆盖默认；其它档位默认 0
if [ -z "${MIMALLOC:-}" ]; then
  if [ "$MODE" = "release" ]; then MIMALLOC=1; else MIMALLOC=0; fi
fi  # 1 = 启用 mimalloc 3.7.2 全进程分配器覆盖（third_party/mimalloc）
case "$MIMALLOC" in
  0|1) ;;
  *) echo "usage: MIMALLOC=0|1 ./build.sh [release|debug|apicheck|trace|check|mm|mm-apicheck] [embed]（release 默认 1，其它默认 0）" >&2; exit 1 ;;
esac
case "$MODE" in
  release|debug|apicheck|trace|check|mm|mm-apicheck) ;;
  *) echo "usage: ./build.sh [release|debug|apicheck|trace|check|mm|mm-apicheck] [embed]" >&2; exit 1 ;;
esac
if [ -n "$3" ] || { [ -n "$EMBED" ] && [ "$EMBED" != "embed" ]; }; then
  echo "usage: ./build.sh [release|debug|apicheck|trace|check|mm|mm-apicheck] [embed]" >&2; exit 1
fi

# ---- .pil 增量生成策略（2026-12-09）----
# 外置插件 .pil（10 个标准库原生核 + 3 个测试插件）默认“存在即跳过”，不再每次构建
# 重编译——手册式构建（改解释器、跑 suite）只编 C++ 内核。PIL=all 全量强制；PIL=a,b
# 只强制点名目标（未点名且缺失的仍会生成）；未知名字 fail-fast 防拼写错误静默跳过。
PIL="${PIL:-}"
PIL_KNOWN="_base64 _csv _socket _fibersocket _ctypes _complex _hashlib _ssl _sqlite3 _gdbm _dbm _mariadb _mysqlclient _psycopg pyexpat _aes_gcm_siv _redis testext testcxx badlayout"
if [ -n "$PIL" ] && [ "$PIL" != "all" ] && [ "$PIL" != "1" ]; then
  pil_old_ifs="$IFS"; IFS=','
  for pil_name in $PIL; do
    case " $PIL_KNOWN " in
      *" $pil_name "*) ;;
      *) IFS="$pil_old_ifs"
         echo "FAIL: PIL='$pil_name' 不是已知 .pil 目标（可用：all | $PIL_KNOWN）" >&2
         exit 1 ;;
    esac
  done
  IFS="$pil_old_ifs"
fi
pil_want() {  # $1 = 目标 .pil 路径；0 = 需要（重新）生成，1 = 已跳过（打印提示）
  case ",$PIL," in *,all,*|*,1,*) return 0 ;; esac
  local pil_n="${1##*/}"; pil_n="${pil_n%.pil}"
  case ",$PIL," in *,"$pil_n",*) return 0 ;; esac
  if [ -f "$1" ]; then
    echo "== skip: $1（已存在；PIL=$pil_n 或 PIL=all 强制重生成） =="
    return 1
  fi
  return 0
}
OPT="-O2"; [ "$MODE" = "debug" ] && OPT="-O0 -g -DPYLUA_DEBUG"
# apicheck 档（Lua -DLUA_USE_APICHECK 同型）：栈协议/GC 不变式断言族全开
if [ "$MODE" = "apicheck" ]; then OPT="-O1 -g -DPYLUA_APICHECK"; fi
if [ "$MODE" = "trace" ]; then OPT="-O1 -g -DPYLUA_APICHECK -DPYL_VM_TRACE"; fi  # 法证临时档（勿提交）
# ext/ 内置插件源码统一按 C++ 编译（异常/RTTI 全禁用，与内核 -fno-rtti 口径一致）；
# vendored 第三方 .c（libffi/hashlib/expat/aes/…）仍按 C 编译成对象后与插件 .cpp 链接。
PIL_CXXFLAGS="$OPT -std=c++20 -fexceptions -fno-rtti -fPIC -Isrc"
if [ "$MODE" = "check" ]; then  # 静态检查档（2026-11-23 计划 L4）：只跑 trav_check 不编译
  python tools/trav_check.py || exit 1
  echo "== check: trav_check PASS =="
  # 根槽/局部值纪律（本轮 A/B）：keep 已删除（硬门禁）；PinGuard 源值在重入后
  # 直接使用只对“本 diff 新增行”门禁，存量由 --strict 单独清零。
  python -X utf8 tools/pin_check.py --diff || exit 1
  echo "== check: pin_check PASS =="
  # P0 重入裸指针门禁（2026-12-15）：内核 VM 入口持有的可搬 GC 指针不得跨
  # dict_get/dict_set/dict_del/pyl_call*/pyl_pcall*/pyl_resume/gc_poll/pyl_hash/pyl_eq
  # 后仍无刷新地解引用（vm.cpp/object.cpp/loadlib.cpp 三个关键文件）。
  python -X utf8 tools/reentry_ptr_check.py || exit 1
  echo "== check: reentry_ptr_check PASS =="
  # safepoint 白名单（newvm 精确根轮）：gc_check 只许在 gc.cpp；gc_safepoint 只许
  # 在 gc.cpp / vm.cpp（重入/分配 handler 尾部、调用点、回边 poll）；native 长循环用 pyl_gc_poll。
  python -X utf8 tools/safepoint_check.py || exit 1
  echo "== check: safepoint_check PASS =="
  # 指针卫生门禁（2026-11-23 审计修复轮）：P1 释放后未置空仍引用 / P3 alloc_fn
  # 覆写旧指针 → FAIL；P2 成员无 NSDMI 仅提示（GC 结构体走构造点人工审计约定）
  python tools/check_ptr_hygiene.py || exit 1
  echo "== check: ptr_hygiene PASS =="
  # R16/R17 对照（2026-11-25 去句柄化轮）：两条新规则须"该报的报得出、不该报的不报"
  #（检测手段的"没报"与"没跑起来"外表一样——对照不绿即门禁失效）
  python -X utf8 tools/r16_r17_controls.py || exit 1
  echo "== check: R16/R17 controls PASS =="
  # R26 屏障跳过门禁对照（2026-12-24 容器快路径 crash）：裸 !gc_is_young_object 跳过
  # gc_barrier* 在增量 major 标记期会漏标；规则须能报阳例并放行 helper/major_marking。
  python -X utf8 tools/r26_barrier_controls.py || exit 1
  echo "== check: R26 barrier controls PASS =="
  python -X utf8 tools/reentry_golden_controls.py || exit 1
  echo "== check: R27 reentry golden controls PASS =="
  # getenv 编码门禁（2026-11-24 台账③）：中文 env 值端到端——CRT 的 ACP(如 cp936)
  # 字节必须经宽通道转码为 UTF-8 str（此前的缺陷形态：GBK 字节原样当 UTF-8 返回）。
  # 名保持 ASCII（bash 赋值位不收非 ASCII 名）；值走完整 ACP→UTF-8 路径。
  # 2026-12-08：期望串改用 chr() 码点拼（-c 实参保持纯 ASCII）——Git-Bash **脚本** 派生
  # 子进程时 argv 已是 UTF-8，CLI 的 ACP→UTF-8 再转一次会二次编码（`-c` 交互派生路径不
  # 会）；门禁要测的是 env 通道，不该被 -c 实参的宿主差异带偏（详见 实施记录 已知问题）。
  PYLUA_CHK_BIN=""
  if [ -x build/pylua ]; then PYLUA_CHK_BIN=build/pylua
  elif [ -x build/pylua.exe ]; then PYLUA_CHK_BIN=build/pylua.exe
  else
    echo "FAIL: getenv 门禁缺少可执行 build/pylua(.exe)" >&2
    exit 1
  fi
  if ! PYLUA_CHK_CN='路径值测试' "$PYLUA_CHK_BIN" -c "import os; v=os.getenv('PYLUA_CHK_CN'); e=chr(0x8def)+chr(0x5f84)+chr(0x503c)+chr(0x6d4b)+chr(0x8bd5); assert v == e, 'getenv ACP->UTF-8 转码失效: %r' % (v,)" 2>/dev/null; then
    echo "FAIL: getenv 中文 env 转码门禁" >&2; exit 1
  fi
  echo "== check: getenv 中文转码 PASS =="
  exit 0
fi
# M1 新轨：内核统一启用 C++ 异常，pyl_throw 走 PylThrown（不再提供旧 longjmp 运行档）。
GCC_WARN_FLAGS="-Wno-maybe-uninitialized -Wno-clobbered"
if "$CXX" --version 2>/dev/null | grep -qi clang; then
  GCC_WARN_FLAGS=""
fi
CXXFLAGS="-std=c++20 -fexceptions -DPYLUA_CPP_THROW=1 -fno-rtti -Wall -Wextra -Wno-unused-parameter $GCC_WARN_FLAGS -Wno-unused-function $OPT"
# 🔴 勿把 third_party/libmpdec 加进 INC：其内部头 io.h 与 CRT <io.h> 同名互撞
#（gc.cpp 的 _write 曾被遮蔽）——decimal 侧经相对路径引 mpdecimal.h（decimal_internal.h）
INC="-Isrc -Ithird_party/yyjson -Ithird_party/miniz"

# ---- 下一代内存子系统 M0 门禁（./build.sh mm | ./build.sh mm-apicheck）----
# 只编 src/mm + tests/mm_smoke.cpp，启用异常（-fexceptions），不触碰 pylua_core。
if [ "$MODE" = "mm" ] || [ "$MODE" = "mm-apicheck" ]; then
  MM_OPT="-O1 -g"
  [ "$MODE" = "mm-apicheck" ] && MM_OPT="$MM_OPT -DPYLUA_APICHECK"
  MM_CXXFLAGS="-std=c++20 -fexceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter $MM_OPT"
  MM_LIBS=""
  case "$("$CC_" -dumpmachine)" in
    *mingw*|*windows*) ;;
    *) MM_LIBS="-lpthread" ;;
  esac
  mkdir -p build
  "$CXX" $MM_CXXFLAGS -Isrc -Isrc/mm tests/mm_smoke.cpp src/mm/*.cpp src/simd/*.cpp -o build/mm_smoke.exe $MM_LIBS
  ./build/mm_smoke.exe
  echo "== OK: mm smoke ($MODE) =="
  exit 0
fi
# 内置 C 库（yyjson/miniz/libmpdec）与核心同链 mimalloc：它们有名为 malloc/free/realloc
# 的结构体成员，不能用上游函数宏；用 C 适配头保留 _aligned_*/_msize 改写，标准五个标识符
# 交给链接期适配 TU（仍走 mimalloc，并保留外来 CRT 指针回落）。
MIM_C_FLAGS=""
if [ "$MIMALLOC" = "1" ]; then
  MIM_C_FLAGS="-Ithird_party/mimalloc/include -include src/ext/mimalloc_force_include_c.h"
fi

# ---- 内嵌标准库（须显式第二参；2026-11-23 裁定：.inc 文件存在性不再生效）----
# embed = 自动跑 tools/embed_stdlib.py gen 产新鲜 src/runtime/prelude_src.inc + 定义
# PYLUA_EMBED_STDLIB（prelude.cpp 宏守卫的挂接条件）；普通构建零 python 依赖、恒纯文件
# 装载。项目设置（2026-12-03）：只有 embed 构建才生成 .inc 并编进二进制；其它构建
# 先删除遗留 .inc（防陈旧产物被误编入）。全量编译先清掉脚本侧 .plc 缓存，避免陈旧
# 字节码参与后续 embed/实验（.plc 均在 .gitignore，删除安全）。
# 纯字节码无明文形态：EMBED_GEN_FLAGS=--plc-only ./build.sh release embed（须先逐模块 pyluac -o）。
if [ "$EMBED" = "embed" ]; then
  "${PY:-python}" tools/embed_stdlib.py gen $EMBED_GEN_FLAGS
  CXXFLAGS="$CXXFLAGS -DPYLUA_EMBED_STDLIB"
else
  if [ -f src/runtime/prelude_src.inc ]; then
    rm -f src/runtime/prelude_src.inc
    echo "note: 非 embed 构建：已删除 src/runtime/prelude_src.inc（内嵌须显式 ./build.sh $MODE embed）"
  fi
  # 递归清理（含 db/、debugger/ 等包目录内的陈旧 .plc）
  find stdlib -name '*.plc' -delete
fi

# 内核源集含 src/mm（Immix 子系统，M3 opt-in）。
# 内核源集：src/ext/ 下的插件源码（含改为 .cpp 的内置 .pil 核）单独编译，不进内核库。
SRC=$(find src -name '*.cpp' ! -path 'src/ext/*' ! -path 'src/capi/*' | sort)
mkdir -p build build/tmp   # build/tmp：suite 155/160 的 os.mkdir 暂存父目录（非递归）
# 对象目录必须从空开始：下方 OBJS 用 find 全目录收集，删除/改名 .cpp 后的陈旧 .o 会被静默链入
rm -rf build/obj
mkdir -p build/obj
# v0.15 stdlib 文件库发现位：脚本标准库源头 = 仓库 stdlib/（每模块一个 .pyl）；
# 构建后整体拷入 build/Lib（保留包子目录：email/http/xml/urllib）——可执行经
# <exe>/Lib 槽命中（CWD 无关），部署=可执行+Lib 同放
# .pil 增量缓存（2026-12-09）：build/Lib 每次重建前先把既有 .pil 暂存到 build/pil-cache、
# 重建后放回——使“已存在即跳过”跨构建生效（DLL 运行库仍由下方各段按需重拷）。
PIL_CACHE=build/pil-cache
mkdir -p "$PIL_CACHE"
if [ -d build/Lib ]; then
  mv -f build/Lib/*.pil "$PIL_CACHE"/ 2>/dev/null || true
fi
rm -rf build/Lib && mkdir -p build/Lib && cp -r stdlib/. build/Lib/
cp -f "$PIL_CACHE"/*.pil build/Lib/ 2>/dev/null || true

# ---- yyjson 0.13.0（C 库；两文件直接检入 → SHA256 锁定 → C 编译器编为 .o）----
# 2026-11-21 弃"tarball+构建期解压"形态（提取线 strip 错位曾长期被 build/ 残留
# 掩盖——干净重建即失败）；tarball 留仓作来源资产，构建不消费
YY_C=third_party/yyjson/yyjson.c
YY_H=third_party/yyjson/yyjson.h
YY_SHA_C=d2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e
YY_SHA_H=ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca
if [ "$(sha256sum "$YY_C" | cut -d' ' -f1)" != "$YY_SHA_C" ] \
   || [ "$(sha256sum "$YY_H" | cut -d' ' -f1)" != "$YY_SHA_H" ]; then
  echo "FATAL: yyjson source checksum mismatch ($YY_C / $YY_H)"; exit 1
fi
"$CC_" $OPT -fPIC $MIM_C_FLAGS -c "$YY_C" -o build/yyjson.o

# ---- miniz 3.1.2（C 库；vendored 两文件直接检入 → SHA256 锁定 → C 编译器编为 .o）----
# zlib/gzip/zipfile 模块底座 + .plz（zip 归档）import 通道（third_party/miniz/README.md）
MZ_C=third_party/miniz/miniz.c
MZ_H=third_party/miniz/miniz.h
MZ_SHA_C=e2c1aeb66eef9191d8c3feb164db2def2335a61d039bf04ed849f6b042433b30
MZ_SHA_H=b53b62ed122e559b8f679e3cb787a0b0035fe87a58f909da0e44931678f4e85f
if [ "$(sha256sum "$MZ_C" | cut -d' ' -f1)" != "$MZ_SHA_C" ] \
   || [ "$(sha256sum "$MZ_H" | cut -d' ' -f1)" != "$MZ_SHA_H" ]; then
  echo "FATAL: miniz source checksum mismatch ($MZ_C / $MZ_H)"; exit 1
fi
"$CC_" $OPT -fPIC -Ithird_party/miniz $MIM_C_FLAGS -c "$MZ_C" -o build/miniz.o

# ---- libmpdec 2.5.1（C 库；vendored 剪枝集 → MANIFEST.sha256 锁定 → 编为 .a）----
# decimal/_decimal 模块底座（CPython _decimal 同源；third_party/libmpdec/README.md）。
# CONFIG_64=64 位配置；ASM=x64 gcc 内联汇编乘法（非 x86_64 平台不带——configure 同口径）。
# 库源不依赖 configure 的 config.h（平台配置=宏 + 已检入的生成头 mpdecimal.h）
MPD=third_party/libmpdec
if ! (cd "$MPD" && sha256sum -c MANIFEST.sha256 --quiet); then
  echo "FATAL: libmpdec vendored tree checksum mismatch ($MPD/MANIFEST.sha256)"; exit 1
fi
case "$("$CC_" -dumpmachine)" in
  x86_64*)                                MPD_DEFS="-DCONFIG_64 -DASM" ;;
  aarch64*|arm64*|riscv64*|ppc64*)        MPD_DEFS="-DCONFIG_64" ;;
  *)                                      MPD_DEFS="-DCONFIG_32" ;;
esac
mkdir -p build/obj_mpdec
MPD_OBJS=""
for s in "$MPD"/*.c; do
  o="build/obj_mpdec/$(basename "$s" .c).o"
  "$CC_" $OPT -fPIC -std=c99 $MPD_DEFS -DNDEBUG -I"$MPD" $MIM_C_FLAGS -c "$s" -o "$o"
  MPD_OBJS="$MPD_OBJS $o"
done

# ---- 可选：mimalloc 3.7.2 全进程分配器覆盖（MIMALLOC=1）----
# 编成独立静态库 build/libmimalloc.a：上游单 TU（mi_* 实现，不带 MI_MALLOC_OVERRIDE）
# + 适配 TU（malloc/free/new/delete 导出；外来指针回落 CRT）。链接后模块内分配全走
# mimalloc。不并入 libpylua.a——外部依赖按需链接；embed-kit 随包提供该库。
# 适配细节与 Windows/CRT 边界见 src/ext/mimalloc_override.cpp 头注。
MIM_LIB=""
if [ "$MIMALLOC" = "1" ]; then
  MIM=third_party/mimalloc
  if ! (cd "$MIM" && sha256sum -c MANIFEST.sha256 --quiet); then
    echo "FATAL: mimalloc vendored tree checksum mismatch ($MIM/MANIFEST.sha256)"; exit 1
  fi
  "$CC_" $OPT -fPIC -std=c11 -DNDEBUG -I"$MIM/include" -c "$MIM/src/static.c" -o build/mimalloc_impl.o
  "$CXX" $OPT -fPIC -std=c++20 -I"$MIM/include" -c src/ext/mimalloc_override.cpp -o build/mimalloc_override.o
  "$AR_" rcs build/libmimalloc.a build/mimalloc_impl.o build/mimalloc_override.o
  MIM_LIB="build/libmimalloc.a"
  CXXFLAGS="$CXXFLAGS -DPYL_USE_MIMALLOC=1"
  INC="$INC -I$MIM/include"
fi
# 仓内可重编译源码统一用上游 mimalloc-override.h 宏改写（先标准头、后宏，见适配头注释）；
# 插件 .pil 不链接 mimalloc，仍用 CXXFLAGS（不加强制 include）。
CORE_CXXFLAGS="$CXXFLAGS"
if [ "$MIMALLOC" = "1" ]; then
  CORE_CXXFLAGS="$CORE_CXXFLAGS -include src/ext/mimalloc_force_include.h"
fi

MIM_DESC=""
if [ "$MIMALLOC" = "1" ]; then MIM_DESC=", mimalloc 3.7.2"; fi
echo "== PyLua build ($MODE, $CXX; yyjson 0.13.0, miniz 3.1.2$MIM_DESC) =="
# 平台网络库：aio.cpp（IOCP/epoll/kqueue/select）；Windows 仅环回监听（安全默认）
case "$("$CC_" -dumpmachine)" in
  *mingw*|*windows*) NET_LIBS="-lws2_32"; MINGW=1
                     EXE_STATIC="-static-libgcc -static-libstdc++ -Wl,--stack,4194304"
                     CXXFLAGS="$CXXFLAGS -D_WIN32_WINNT=0x0602"
                     CORE_CXXFLAGS="$CORE_CXXFLAGS -D_WIN32_WINNT=0x0602"
                     PIL_CXXFLAGS="$PIL_CXXFLAGS -D_WIN32_WINNT=0x0602 -static-libgcc -static-libstdc++" ;;
  *)                NET_LIBS="";        MINGW=0; EXE_STATIC="" ;;
esac
# mimalloc 在 POSIX 需 pthread；src/mm 的保守栈扫描也需要 pthread。
if [ "$MINGW" = 0 ]; then NET_LIBS="$NET_LIBS -lpthread"; fi

# ---- 内核对象化编译（一次；-fPIC 兼顾静态/动态库两形态）----
for f in $SRC; do
  obj="build/obj/$(echo "$f" | tr '/' '_').o"
  $CXX $CORE_CXXFLAGS -fPIC $INC -c "$f" -o "$obj"
done
OBJS=$(find build/obj -name '*.o' | sort)

# ---- 同步 socket 原生核插件 _socket.pil（2026-12-03 网络标准库轮）----
# 原内建 __sock_*（IPv4 TCP）改为外置插件：IPv4/IPv6、TCP/UDP、select、makefile
# 所需原语；stdlib/socket.pyl 为脚本前端。产物落 build/Lib（<exe>/Lib 槽发现）。
if pil_want build/Lib/_socket.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/socket/socket_core.cpp $NET_LIBS \
    -o build/Lib/_socket.pil
fi

# ---- Fiber 协作非阻塞 socket 原生核插件 _fibersocket.pil（ABI v13）----
# 脚本前端 stdlib/fibersocket.pyl：GreenThread 内经 fiber._io_wait 协作等待；
# 原生 Socket 对象提供缓冲区零拷贝（buffer_info/shared_data/new_bytes_uninit）、
# 容器直通（new_list_n/dict_next/seq_get）与对象协议全套钩子。产物落 build/Lib。
if pil_want build/Lib/_fibersocket.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/fibersocket/fibersocket_core.cpp $NET_LIBS \
    -o build/Lib/_fibersocket.pil
fi

# ---- 三可执行（链接同一组对象；mimalloc 仅按需追加，不进 libpylua.a）----
$CXX $CORE_CXXFLAGS $INC -o build/pylua  cli/pylua_main.cpp  $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $MIM_LIB $NET_LIBS $EXE_STATIC
$CXX $CORE_CXXFLAGS $INC -o build/pyluac cli/pyluac_main.cpp $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $MIM_LIB $NET_LIBS $EXE_STATIC
$CXX $CORE_CXXFLAGS $INC -o build/tests  tests/test_all.cpp  $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $MIM_LIB $NET_LIBS $EXE_STATIC

# ---- 核心 stdlib 预编译 .plc（build/Lib；启动/子 VM 省编译；probe_stdlib_file 按 mtime 优先新鲜 .plc）----
for m in _prelude threads thread_shared _thread_shared_slot _thread_shared_map _thread_shared_sync serialize collections itertools functools asyncio; do
  if [ -f "build/Lib/$m.pyl" ]; then
    ./build/pyluac -o "build/Lib/$m.plc" "build/Lib/$m.pyl" >/dev/null
  fi
done

# ---- ctypes 二进制底座插件 _ctypes.pil（2026-11-23 轮）：libffi 3.4.8 vendored ----
# 剪枝集见 third_party/libffi/README.md：Win x64 = ffiw64.c+win64.S（ffi64.c 在 win
# 下不编——FFI_UNIX64 仅存在于非 win ffitarget 分支）；POSIX x64 = ffi64.c+unix64.S。
# 产物落 build/Lib/（<exe>/Lib 槽发现；embed-kit 随包另拷）——.pil 永为外置文件。
# 须先于 embed-kit 段（kit 随包拷贝消费该产物）
FFI=third_party/libffi
if ! (cd "$FFI" && sha256sum -c MANIFEST.sha256 --quiet); then
  echo "FATAL: libffi vendored tree checksum mismatch ($FFI/MANIFEST.sha256)"; exit 1
fi
FFI_INC="-I$FFI/include -I$FFI/src/x86"
if pil_want build/Lib/_ctypes.pil; then
  mkdir -p build/obj_ffi
  # 🔴 dlmalloc.c 不单独编译：USE_DL_PREFIX/USE_LOCKS 等宏在 closures.c 的
  # #include 前奏里定义——独立 TU 会导出未加前缀的 malloc/calloc/free/realloc，
  # DLL 的 CRT 启动绑定后死循环（2026-11-23 实证：DllMain calloc 自递归）。它只作
  # closures.c 的头文件式消费存在。
  case "$("$CC_" -dumpmachine)" in
    x86_64*mingw*|x86_64*windows*)
      FFI_SRC="$FFI/src/prep_cif.c $FFI/src/types.c $FFI/src/closures.c $FFI/src/tramp.c $FFI/src/x86/ffiw64.c $FFI/src/x86/win64.S" ;;
    x86_64*)
      FFI_SRC="$FFI/src/prep_cif.c $FFI/src/types.c $FFI/src/closures.c $FFI/src/tramp.c $FFI/src/x86/ffi64.c $FFI/src/x86/unix64.S $FFI/src/x86/ffiw64.c $FFI/src/x86/win64.S"
      # vendored include/ffi.h、fficonfig.h 是 mingw 本机 configure 产物（写死 X86_WIN64）：
      # 不改动 third_party（MANIFEST 锁定），在构建目录生成 Linux x86-64 版头并优先 include。
      FFI_GEN="build/obj_ffi/gen_include"
      mkdir -p "$FFI_GEN"
      sed -e 's/^#define X86_WIN64$/#define X86_64 1/' "$FFI/include/ffi.h" > "$FFI_GEN/ffi.h"
      sed -e 's|^/\* #undef \(HAVE_ALLOCA_H\|HAVE_DLFCN_H\|HAVE_HIDDEN_VISIBILITY_ATTRIBUTE\|HAVE_AS_X86_64_UNWIND_SECTION_TYPE\|HAVE_MEMFD_CREATE\) \*/$|#define \1 1|' \
        "$FFI/include/fficonfig.h" > "$FFI_GEN/fficonfig.h"
      FFI_INC="-I$FFI_GEN $FFI_INC" ;;
    *)
      echo "FATAL: vendored third_party/libffi only includes x86_64 backend (got $("$CC_" -dumpmachine))" >&2; exit 1 ;;
  esac
  FFI_OBJS=""
  for s in $FFI_SRC; do
    o="build/obj_ffi/$(echo "$s" | tr '/' '_').o"
    "$CC_" $OPT -fPIC -c "$s" $FFI_INC -o "$o"
    FFI_OBJS="$FFI_OBJS $o"
  done
  "$CXX" $PIL_CXXFLAGS $FFI_INC src/ext/ctypes/ctypes_core.cpp $FFI_OBJS -shared \
    -o build/Lib/_ctypes.pil
fi

# ---- complex 原生核插件 _complex.pil（2026-12-03 complex/cmath 迁移轮）----
# 语言层 stdlib/complex.pyl + stdlib/cmath.pyl 的前端；纯 C、仅依赖 libm。
# 与 _ctypes.pil 同型：产物落 build/Lib/（<exe>/Lib 槽发现），embed 单文件形态不含。
if pil_want build/Lib/_complex.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/complex/complex_core.cpp -lm -o build/Lib/_complex.pil
fi

# ---- base64 原生核插件 _base64.pil（2026-12-22 内核瘦身轮）----
# 从内置 runtime/base64_mod.cpp 迁出；语言层 stdlib/base64.pyl 前端零改动（import _base64）。
# 输出定长缓冲直写（先算准字节数再按下标写），不再经 std::string 逐字符累积。
if pil_want build/Lib/_base64.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/base64/base64_core.cpp -o build/Lib/_base64.pil
fi

# ---- csv 原生核插件 _csv.pil（2026-12-23 内核瘦身轮）----
# 从内置 runtime/csv_mod.cpp 迁出；语言层 stdlib/csv.pyl 前端零改动（import _csv）。
if pil_want build/Lib/_csv.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/csv/csv_core.cpp -o build/Lib/_csv.pil
fi

# ---- hashlib 原生核插件 _hashlib.pil（2026-12-03 hashlib 迁移轮）----
# 算法底座 third_party/hashlib/（MD5/SHA1/SHA224/SHA256/SHA384/SHA512，
# MANIFEST.sha256 锁定）；语言层 stdlib/hashlib.pyl 提供形状与 pbkdf2_hmac。
HASHLIB=third_party/hashlib
if ! (cd "$HASHLIB" && sha256sum -c MANIFEST.sha256 --quiet); then
  echo "FATAL: hashlib vendored tree checksum mismatch ($HASHLIB/MANIFEST.sha256)"; exit 1
fi
if pil_want build/Lib/_hashlib.pil; then
  # vendored 摘要实现保持 C 编译（对象复用），插件核按 C++ 链接。
  mkdir -p build/obj_hashlib
  HASH_OBJS=""
  for s in $HASHLIB/md5.c $HASHLIB/sha1.c $HASHLIB/sha256.c $HASHLIB/sha512.c; do
    o="build/obj_hashlib/$(echo "$s" | tr '/' '_').o"
    "$CC_" $OPT -fPIC -I$HASHLIB -c "$s" -o "$o"
    HASH_OBJS="$HASH_OBJS $o"
  done
  "$CXX" $PIL_CXXFLAGS -I$HASHLIB -shared src/ext/hashlib/hashlib_core.cpp $HASH_OBJS \
    $([ "$MINGW" = 1 ] && echo "" || echo "-ldl") \
    -o build/Lib/_hashlib.pil
fi

# ---- SSL 原生核插件 _ssl.pil（2026-12-03 网络标准库轮）----
# 不链接 OpenSSL：运行期从 .pil 同目录动态加载 libssl-3*/libcrypto-3*。
# 开发/测试期按目标架构把 tools/openssl-win-3.5/<arch>/bin 的 DLL 复制到 build/Lib。
if pil_want build/Lib/_ssl.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/ssl/ssl_core.cpp \
    $([ "$MINGW" = 1 ] && echo "-lws2_32 -lcrypt32" || echo "-ldl") \
    -o build/Lib/_ssl.pil
fi

# 复制 OpenSSL 运行库（存在才复制；x86 不使用）
SSL_TOOLS=tools/openssl-win-3.5
SSL_ARCH=""
case "$("$CC_" -dumpmachine)" in
  x86_64*)  SSL_ARCH=x64 ;;
  aarch64*) SSL_ARCH=arm64 ;;
esac
if [ -n "$SSL_ARCH" ] && [ -d "$SSL_TOOLS/$SSL_ARCH/bin" ]; then
  cp "$SSL_TOOLS/$SSL_ARCH/bin/"libssl-3-*.dll build/Lib/ 2>/dev/null || true
  cp "$SSL_TOOLS/$SSL_ARCH/bin/"libcrypto-3-*.dll build/Lib/ 2>/dev/null || true
fi

# ---- SQLite 原生核插件 _sqlite3.pil（2026-12-04 DB-API 轮）----
# 不链接 SQLite：运行期动态加载系统库（Windows: .pil/exe 同目录 sqlite3.dll →
# System32\winsqlite3.dll；POSIX: libsqlite3.so.0 → .so → .dylib）。Windows
# 开发/测试期按目标架构把 tools/sqlite3-win/<arch>/sqlite3.dll 复制到 build/Lib
# （与 _sqlite3.pil 同目录；该目录 .gitignore，非 vendored 源码）。
if pil_want build/Lib/_sqlite3.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/sqlite3/sqlite_core.cpp \
    $([ "$MINGW" = 1 ] && echo "" || echo "-ldl") \
    -o build/Lib/_sqlite3.pil
fi
SQLITE_TOOLS=tools/sqlite3-win
SQLITE_ARCH=""
case "$("$CC_" -dumpmachine)" in
  x86_64*)  SQLITE_ARCH=x64 ;;
  aarch64*) SQLITE_ARCH=arm64 ;;
esac
if [ -n "$SQLITE_ARCH" ] && [ -f "$SQLITE_TOOLS/$SQLITE_ARCH/sqlite3.dll" ]; then
  cp "$SQLITE_TOOLS/$SQLITE_ARCH/sqlite3.dll" build/Lib/
fi

# ---- GNU dbm / ndbm 原生核插件 _gdbm.pil / _dbm.pil（2027-01-02 dbm 模块轮）----
# 不链接 libgdbm：运行期动态加载系统库（POSIX: libgdbm.so.6 → .so → .dylib；
# ndbm 走 libgdbm_compat.so.4 → .so → .dylib / Berkeley libdb 候选；Windows: .pil/
# 可执行同目录 gdbm.dll / libgdbm_compat.dll → 系统搜索序）。缺库时模块入口抛
# ImportError，dbm.open() 自动跳过该后端（与 CPython 平台差异一致）。
if pil_want build/Lib/_gdbm.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/dbm/gdbm_core.cpp     $([ "$MINGW" = 1 ] && echo "" || echo "-ldl") \
    -o build/Lib/_gdbm.pil
fi
if pil_want build/Lib/_dbm.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/dbm/ndbm_core.cpp \
    $([ "$MINGW" = 1 ] && echo "" || echo "-ldl") \
    -o build/Lib/_dbm.pil
fi

# ---- MariaDB 原生核插件 _mariadb.pil（2026-12-04 MariaDB 驱动轮）----
# 不链接 libmariadb：运行期动态加载 MariaDB Connector/C（Windows: .pil/exe 同目录
# libmariadb.dll；macOS: libmariadb.3.dylib；POSIX: libmariadb.so.3）。Windows
# 开发/测试期按目标架构把 tools/mariadb-win/<arch>/ 下的 libmariadb.dll 与认证
# 插件目录 plugin/ 复制到 build/Lib（与 .pil 同目录；该目录 .gitignore，非 vendored）。
# 手写 ABI 的布局校验见 tests/ext/mariadb_abi_check.c（开发机单独编译，不进构建）。
if pil_want build/Lib/_mariadb.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/mariadb/mariadb_core.cpp src/ext/mariadb/mariadb_conv.cpp \
    src/ext/mariadb/mariadb_result.cpp src/ext/mariadb/mariadb_stmt.cpp src/ext/mariadb/mariadb_conn.cpp \
    $([ "$MINGW" = 1 ] && echo "" || echo "-ldl -lpthread") \
    -o build/Lib/_mariadb.pil
fi
MADB_TOOLS=tools/mariadb-win
MADB_ARCH=""
case "$("$CC_" -dumpmachine)" in
  x86_64*)  MADB_ARCH=x64 ;;
  aarch64*) MADB_ARCH=arm64 ;;
esac
if [ -n "$MADB_ARCH" ] && [ -f "$MADB_TOOLS/$MADB_ARCH/libmariadb.dll" ]; then
  cp "$MADB_TOOLS/$MADB_ARCH/libmariadb.dll" build/Lib/
  if [ -d "$MADB_TOOLS/$MADB_ARCH/plugin" ]; then
    rm -rf build/Lib/plugin
    cp -r "$MADB_TOOLS/$MADB_ARCH/plugin" build/Lib/
  fi
fi

# ---- MySQLdb 原生核插件 _mysqlclient.pil（mysqlclient 2.3.2 兼容驱动）----
# 与 _mariadb 共用 libmariadb.dll 与 plugin/（上方复制段）；动态加载、不链接导入库。
# 手写 ABI 的布局校验见 tests/ext/mysqlclient_abi_check.c（开发机单独编译，不进构建）。
if pil_want build/Lib/_mysqlclient.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/mysqlclient/mysqlclient_core.cpp \
    src/ext/mysqlclient/mysqlclient_conn.cpp src/ext/mysqlclient/mysqlclient_result.cpp \
    $([ "$MINGW" = 1 ] && echo "" || echo "-ldl -lpthread") \
    -o build/Lib/_mysqlclient.pil
fi

# ---- PostgreSQL 原生核插件 _psycopg.pil（2026-12-04 psycopg 驱动轮）----
# 不链接 libpq：运行期动态加载（Windows: .pil/exe 同目录 libpq.dll；macOS:
# libpq.dylib / libpq.5.dylib；POSIX: libpq.so.5 / libpq.so）。Windows 开发/测试期
# 按目标架构把 tools/postgresql-win/<arch>/ 下的 libpq.dll 及其非系统依赖
# libintl-8.dll、libiconv-2.dll 复制到 build/Lib（与 .pil 同目录；该目录 .gitignore）。
# libpq 的 libssl/libcrypto 依赖复用上面 _ssl 步骤复制的 tools/openssl-win-3.5（同名
# DLL，不能两份都拷）。手写 ABI 的校验程序见 tests/ext/psycopg_abi_{check,proto}.c
# （开发机单独编译，不进构建）。
if pil_want build/Lib/_psycopg.pil; then
  "$CXX" $PIL_CXXFLAGS -shared src/ext/psycopg/psycopg_core.cpp src/ext/psycopg/psycopg_conn.cpp \
    src/ext/psycopg/psycopg_result.cpp src/ext/psycopg/psycopg_cancel.cpp \
    $([ "$MINGW" = 1 ] && echo "" || echo "-ldl") \
    -o build/Lib/_psycopg.pil
fi
PG_TOOLS=tools/postgresql-win
PG_ARCH=""
case "$("$CC_" -dumpmachine)" in
  x86_64*)  PG_ARCH=x64 ;;
  aarch64*) PG_ARCH=arm64 ;;
esac
if [ -n "$PG_ARCH" ]; then
  for f in libpq.dll libintl-8.dll libiconv-2.dll; do
    if [ -f "$PG_TOOLS/$PG_ARCH/$f" ]; then cp "$PG_TOOLS/$PG_ARCH/$f" build/Lib/; fi
  done
fi

# ---- expat 原生核插件 pyexpat.pil（2026-12-03 网络标准库轮：xml 底座）----
# 来源 third_party/expat（CPython 3.15.2 Modules/expat），MANIFEST 锁定；
# 源集与 CPython PCbuild/pyexpat.vcxproj 一致（xcs/xmlparse/xmlrole/xmltok）。
EXPAT=third_party/expat
if ! (cd "$EXPAT" && sha256sum -c MANIFEST.sha256 --quiet); then
  echo "FATAL: expat vendored tree checksum mismatch ($EXPAT/MANIFEST.sha256)" >&2; exit 1
fi
if pil_want build/Lib/pyexpat.pil; then
  # vendored expat 保持 C 编译（对象复用），插件核按 C++ 链接。
  mkdir -p build/obj_expat
  EXPAT_OBJS=""
  for s in $EXPAT/xcs.c $EXPAT/xmlparse.c $EXPAT/xmlrole.c $EXPAT/xmltok.c; do
    o="build/obj_expat/$(echo "$s" | tr '/' '_').o"
    "$CC_" $OPT -fPIC -I$EXPAT -DXML_STATIC -c "$s" -o "$o"
    EXPAT_OBJS="$EXPAT_OBJS $o"
  done
  "$CXX" $PIL_CXXFLAGS -DXML_STATIC -I$EXPAT -shared \
    src/ext/expat/expat_core.cpp $EXPAT_OBJS -o build/Lib/pyexpat.pil
fi

# ---- aes-gcm-siv 原生核插件 _aes_gcm_siv.pil（第三方 LINE aes-gcm-siv 1.6.0）----
# 算法底座 third_party/aes-gcm-siv/（RFC 8452；generic + x86_64 + arm64 三后端，
# MANIFEST.sha256 锁定；唯一本地修改=移除进程级 CPU 特性缓存，见该目录 README）。
# USE_ROM_TABLES：用 const 表替代运行时生成的可写 AES 表（无进程共享可变全局量）。
# 硬件加速仅在具备运行时检测的目标上启用；Windows/ARM64 回退 generic（上游无检测实现）。
AES=third_party/aes-gcm-siv
if ! (cd "$AES" && sha256sum -c MANIFEST.sha256 --quiet); then
  echo "FATAL: aes-gcm-siv vendored tree checksum mismatch ($AES/MANIFEST.sha256)" >&2; exit 1
fi
if pil_want build/Lib/_aes_gcm_siv.pil; then
  AES_DEFS="-DUSE_ROM_TABLES"
  AES_ARCH=""
  case "$("$CC_" -dumpmachine)" in
    x86_64*)          AES_DEFS="$AES_DEFS -DUSE_INTRINSICS" ;;
    aarch64*-*-mingw*|aarch64*-w64-*) ;;  # Windows/ARM64：上游无运行时检测实现，走 generic
    aarch64*|arm64*)  AES_DEFS="$AES_DEFS -DUSE_INTRINSICS -DUSE_NEON"
                      AES_ARCH="-march=armv8-a+crypto" ;;
  esac
  # 算法底座保持 C 编译（对象复用；-std=gnu11 与上游要求一致），插件核按 C++ 链接。
  mkdir -p build/obj_aes
  AES_OBJS=""
  for s in $AES/src/aes_gcmsiv.c $AES/src/utils.c $AES/src/generic/*.c \
           $AES/src/x86_64/*.c $AES/src/arm64/*.c; do
    [ -f "$s" ] || continue
    o="build/obj_aes/$(echo "$s" | tr '/' '_').o"
    "$CC_" $OPT -fPIC -std=gnu11 -I$AES/include -I$AES/src \
      -I$AES/src/generic -I$AES/src/x86_64 -I$AES/src/arm64 $AES_DEFS $AES_ARCH \
      -c "$s" -o "$o"
    AES_OBJS="$AES_OBJS $o"
  done
  "$CXX" $PIL_CXXFLAGS -I$AES/include -I$AES/src \
    -I$AES/src/generic -I$AES/src/x86_64 -I$AES/src/arm64 $AES_DEFS -shared \
    src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp $AES_OBJS \
    -o build/Lib/_aes_gcm_siv.pil
fi

# ---- Redis 原生核插件 _redis.pil（2026-12-18 Redis 脚本库轮）----
# 协议/传输底座 third_party/hiredis（1.5.1，MANIFEST.sha256 锁定）；
# 脚本层 stdlib/redis/ 提供 redis-py 兼容客户端、连接池、Pipeline、PubSub。
# vendored hiredis 保持 C 编译（async.c 内部 #include dict.c，不单独编 dict.c）。
HIREDIS=third_party/hiredis
if ! (cd "$HIREDIS" && sha256sum -c MANIFEST.sha256 --quiet); then
  echo "FATAL: hiredis vendored tree checksum mismatch ($HIREDIS/MANIFEST.sha256)"; exit 1
fi
if pil_want build/Lib/_redis.pil; then
  mkdir -p build/obj_hiredis
  HIREDIS_OBJS=""
  for s in $HIREDIS/alloc.c $HIREDIS/async.c $HIREDIS/hiredis.c $HIREDIS/net.c \
           $HIREDIS/read.c $HIREDIS/sds.c $HIREDIS/sockcompat.c; do
    o="build/obj_hiredis/$(echo "$s" | tr '/' '_').o"
    "$CC_" $OPT -fPIC -std=gnu11 -I$HIREDIS -c "$s" -o "$o"
    HIREDIS_OBJS="$HIREDIS_OBJS $o"
  done
  "$CXX" $PIL_CXXFLAGS -I$HIREDIS -shared src/ext/redis/*.cpp $HIREDIS_OBJS \
    $([ "$MINGW" = 1 ] && echo "-lws2_32" || echo "-lpthread") \
    -o build/Lib/_redis.pil
fi

# ---- ctypes 测试靶 DLL（suite 317）：struct 按值全尺寸/位域/union/嵌套/回调/变参 ----
if [ "$MINGW" = 1 ]; then DEMO_EXT=dll; else DEMO_EXT=so; fi
"$CC_" $OPT -shared -fPIC tests/ctypes_demo.c -o "build/Lib/ctypes_demo.$DEMO_EXT"

# ---- 嵌入分发：静态库 + 动态库（第三方宿主两种引入形态）----
# 先删旧档：ar rcs 只替换同名成员，源集变化留下的陈旧成员不会被移除
rm -f build/libpylua.a
"$AR_" rcs build/libpylua.a $OBJS build/yyjson.o build/miniz.o $MPD_OBJS
if [ "$MINGW" = 1 ]; then
  # DLL 自含 CRT（-static-libgcc -static-libstdc++）免目标机装运行时；默认可见性全导出
  $CXX -shared -fPIC $OPT -static-libgcc -static-libstdc++ \
      -o build/pylua.dll $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $MIM_LIB $NET_LIBS \
      -Wl,--out-implib,build/libpylua.dll.a
  DYLIB="pylua.dll"
else
  $CXX -shared -fPIC $OPT -o build/libpylua.so $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $MIM_LIB $NET_LIBS
  DYLIB="libpylua.so"
fi

# ---- embed-kit 分发包：头件原相对布局（零头文件改动）+ 双库 ----
# 消费端：#include "host/pylua_api.h"（-Iembed-kit/include）
KIT=build/embed-kit
rm -rf "$KIT"
mkdir -p "$KIT/include/host/detail" "$KIT/lib"
cp src/pyl*.h "$KIT/include/"
cp src/host/pylua_api.h src/host/pylua_ext.h "$KIT/include/host/"
cp src/host/detail/*.h "$KIT/include/host/detail/"
cp build/libpylua.a "$KIT/lib/"
cp "build/$DYLIB" "$KIT/lib/"
[ "$MINGW" = 1 ] && cp build/libpylua.dll.a "$KIT/lib/"
# 可选覆盖库随包（MIMALLOC=1）：宿主自行决定是否链接（不链接即普通 CRT 堆）
if [ "$MIMALLOC" = "1" ]; then cp build/libmimalloc.a "$KIT/lib/"; fi
# v0.15 脚本标准库随包（.pyl 源；含 _prelude.pyl 与 db/、debugger/ 等包目录）。
# kit 内目录名用 stdlib/——🔴 Win 大小写不敏感，"Lib" 与 lib/（库存放）同目录会混装
mkdir -p "$KIT/stdlib" && cp -r stdlib/. "$KIT/stdlib/"
# _ctypes.pil 随包（ctypes 二进制底座；外置文件依赖——embed 单文件形态不含，文档明示）
cp build/Lib/_ctypes.pil "$KIT/stdlib/"
MIM_KIT_NOTE=""
MIM_KIT_LIB=""
if [ "$MIMALLOC" = "1" ]; then
  MIM_KIT_NOTE="本包为 MIMALLOC=1 构建：lib/libmimalloc.a 是全进程分配器覆盖库
（malloc/calloc/realloc/free/strdup 与 C++ new/delete → mimalloc 3.7.2）。
静态链接示例已追加它；不链接则 libpylua.a 仍走系统 CRT 堆（库本身不依赖 mimalloc）。
动态库已内含覆盖，仅作用于 DLL 内部；宿主若也要全量覆盖，请改用静态链接。"
  MIM_KIT_LIB=" lib/libmimalloc.a"
fi
cat > "$KIT/README.md" <<EOF
# PyLua embed-kit（v0.14.0）

第三方 C++ 宿主嵌入包。本包自含（静态库内已链 yyjson/miniz/libmpdec；动态库另自含 CRT）。
$MIM_KIT_NOTE

## 静态链接

    clang++ -std=c++20 my_app.cpp -Iinclude lib/libpylua.a$MIM_KIT_LIB -lws2_32 -static-libgcc -static-libstdc++

（POSIX 去 -lws2_32/-static-*）

## 动态链接（llvm-mingw）

    clang++ -std=c++20 my_app.cpp -Iinclude -Llib -lpylua
    PATH=\$PWD/lib:\$PATH ./a.exe        # 运行期找 lib/pylua.dll

（POSIX：-Llib -lpylua + LD_LIBRARY_PATH=\$PWD/lib）

## 最小示例

    #include "host/pylua_api.h"
    int main() {
      pylua::Engine eng;                 // vm_create + bootstrap（prelude/stdlib 就绪）
      eng.def("add", +[](int a, int b) { return a + b; });
      eng.run_source("print(add(2, 3))");
      return 0;
    }

完整 API/纪律（GC 根、线程模型、异常边界）见仓库 docs/嵌入指南.md。

## 脚本标准库（v0.15 文件化）

stdlib/ 为脚本标准库（顶层模块 .pyl + 包目录；含 _prelude.pyl 异常类层级与
db/、debugger/、email/、http/、urllib/、xml/ 等包）。放置两法：
  1. 文件放入宿主可执行旁的 Lib/ 目录（桌面经 <exe>/Lib 槽自动发现，零代码）；
  2. 移动端/自定义布局：vm_create 后 pyl_add_path(vm, "<目录绝对路径>") 再
     pyl_load_stdlib(vm) 补装载（幂等）。
可选内嵌构建（免放置）：./build.sh release embed（自动生成内嵌表并重编本库；
EMBED_GEN_FLAGS=--plc-only 纯字节码无明文源码形态）。.inc 存在本身不生效——
普通构建恒纯文件装载（prelude.cpp 宏守卫）。

注意：内核 -fexceptions -fno-rtti（内部错误经 PylThrown 展开）；宿主 C++ 异常不得穿越 pyl_* 边界。
MSVC 暂不支持（存量不兼容）；限 GCC/Clang（MinGW-w64 验证）。
EOF

# ---- 嵌入示例门禁（编译 + 运行；链接 build/libpylua.a 兼作静态库门禁）----
DEMO_STATIC=""
if [ "$MINGW" = 1 ]; then DEMO_STATIC="-static-libgcc -static-libstdc++"; fi
for demo in embed_demo stlconv_demo trycall_demo asyncio_embed_demo asyncio_host_demo vmcycle_demo apiguard_demo; do
  if ! $CXX $CORE_CXXFLAGS $INC -o "build/$demo" "examples/$demo.cpp" \
      build/libpylua.a $MIM_LIB $NET_LIBS $DEMO_STATIC; then
    echo "FAIL: example $demo compile" >&2
    exit 1
  fi
  demo_rc=0
  demo_out=$("./build/$demo" 2>&1) || demo_rc=$?
  if [ "$demo_rc" -ne 0 ] || ! printf '%s\n' "$demo_out" | grep -q "OK"; then
    echo "FAIL: example $demo run (rc=$demo_rc)" >&2
    printf '%s\n' "$demo_out" >&2
    exit 1
  fi
  echo "example $demo: OK"
done

# ---- 二进制扩展库测试插件（loadlib，v0.12）：suite 272 + tests/ext 门禁共用 ----
# 纯 C、仅含 src/host/pylua_ext.h（公共 ABI）——与宿主零符号耦合；.pil 为约定
# 扩展名（Windows 下即 dll、POSIX 下即 so，加载器按完整路径不挑扩展名）
if pil_want build/testext.pil; then
  "$CC_" $OPT -shared -fPIC -Isrc tests/ext/testext.c -o build/testext.pil
fi
# C++ 插件门禁：仅含公共 ABI 头 + 可选薄封装 pylua_ext.hpp
# （PinGuard / RootScope / IterGuard / RawBufOwner / CxxGuard 与 getiter/iternext 槽）
if pil_want build/testcxx.pil; then
  "$CXX" $CXXFLAGS -shared -fPIC -Isrc tests/ext/testcxx.cpp -o build/testcxx.pil
fi
# ABI 版本门禁负例（pyl_abi_version = 999 → loadlib 必须拒绝）
if pil_want build/badlayout.pil; then
  "$CC_" $OPT -shared -fPIC -Isrc tests/ext/badlayout.c -o build/badlayout.pil
fi
echo "== OK: pylua/pyluac/tests/testext.pil + build/testcxx.pil + build/badlayout.pil + Lib/_base64.pil + Lib/_csv.pil + Lib/_ctypes.pil + Lib/_complex.pil + Lib/_hashlib.pil + Lib/_aes_gcm_siv.pil + Lib/_socket.pil + Lib/_fibersocket.pil + Lib/_ssl.pil + Lib/pyexpat.pil + Lib/_sqlite3.pil + Lib/_gdbm.pil + Lib/_dbm.pil + Lib/_mariadb.pil + Lib/_mysqlclient.pil + Lib/_psycopg.pil + Lib/_redis.pil + libpylua.a + $DYLIB + embed-kit =="

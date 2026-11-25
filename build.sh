#!/usr/bin/env bash
# PyOnLua 构建脚本 — 产物：pylua/pyluac/tests 三可执行 + testext.pil 测试插件
#   + 嵌入分发双形态：build/libpylua.a（静态）/ build/pylua.dll|libpylua.so（动态）
#   + build/embed-kit/（第三方头件包：include/{pyl.h,host/*} + lib/*）
#   + 嵌入示例门禁（examples/*.cpp 编译运行）
# 用法：./build.sh [release|debug|apicheck|asan|trace] [embed]（embed = 内嵌标准库，见下方「内嵌标准库」段）
# 依赖：yyjson 0.13.0 + miniz 3.1.2 + libmpdec 2.5.1（vendored，构建期校验；见 third_party/*/README.md）
# （libuv 曾于 v0.7 引入、v0.8.1 移除——asyncio 为纯脚本无栈实现，无外部 I/O 依赖）
# 
# 事后压缩exe/dll等，这里仅做记录
# strip build/pylua.exe          # 去 debug 段+符号表
# objcopy --strip-debug build/pylua.exe   # 只去调试信息，保留符号表
set -e
cd "$(dirname "$0")"

CXX="${CXX:-g++}"
CC_="${CC:-gcc}"
MODE="${1:-release}"   # release | debug | apicheck | asan | trace
EMBED="${2:-}"         # embed = 内嵌标准库；缺省空 = 纯文件装载（缺省形态）
if [ -n "$3" ] || { [ -n "$EMBED" ] && [ "$EMBED" != "embed" ]; }; then
  echo "usage: ./build.sh [release|debug|apicheck|asan|trace] [embed]" >&2; exit 1
fi
OPT="-O2"; [ "$MODE" = "debug" ] && OPT="-O0 -g"
SAN=""; ASAN_LIB=""     # 仅 asan 档非空（见下方档位块）；其余档恒空 = 零影响
# apicheck 档（2026-11-22，Lua -DLUA_USE_APICHECK 同型）：栈协议/GC 不变式断言族全开
# ——发布零影响（全 #ifdef），回归一次复现即定位（./build.sh apicheck）
if [ "$MODE" = "apicheck" ]; then OPT="-O1 -g -DPYLUA_APICHECK"; fi
if [ "$MODE" = "trace" ]; then OPT="-O1 -g -DPYLUA_APICHECK -DPYL_VM_TRACE"; fi  # 法证临时档（勿提交）
# asan 档（2026-11-24，AddressSanitizer 内存错误检测）：纯 ASan 不叠 APICHECK（用户裁定：
# 归因干净；需要合体档手改一行叠 -DPYLUA_APICHECK 即可）。分配底座 realloc/free 直通
# （default_alloc 无 arena/自由链路，sweep 即真 free）⇒ ASan 原生拦截即覆盖 GC 全生命周期
# ——use-after-sweep 直接报 heap-use-after-free 带 alloc/free 双栈，quarantine 缓解"尸体
# 地址复用成活对象"的堆布局掩盖。🔴用户裁定（2026-11-24）：本档默认不跑——不进默认
# 验收矩阵，仅明确要求时构建执行（性能：每访存插桩+红区+隔离区，典型 2~3× 慢、2~3× 内存）。
# 边界（裁定）：vendored C 库（yyjson/miniz/libmpdec）不插桩——三处维持纯 $OPT；插件
# DLL（_ctypes.pil/testext/ctypes_demo+libffi，自带 dlmalloc）不插桩；pylua.dll 与
# embed-kit 本档跳过（防 ASan 依赖混入发布物）。libasan 随编译器发行版分发（非独立库）：
# scoop gcc 与 MSYS2 mingw64(msvcrt) 环境 gcc 均不含（实证 15.2/16.2 零 asan 文件）——
# MSYS2 的 GCC ASan 补丁只在 UCRT64 环境，须如
#   CXX=~/scoop/apps/msys2/current/ucrt64/bin/g++ \
#   CC=~/scoop/apps/msys2/current/ucrt64/bin/gcc ./build.sh asan
# （该工具链不在 PATH：ASAN_LIB 连带 -static-libgcc/-static-libstdc++ 保证 exe 自含）
if [ "$MODE" = "asan" ]; then
  OPT="-O1 -g"; SAN="-fsanitize=address -fno-omit-frame-pointer"
  ASAN_LIB="-static-libasan -static-libgcc -static-libstdc++"
  # 快速失败探针（-print-file-name 找不到时回显裸名）：当前 CXX 无 libasan 即给出可操作提示，
  # 免链接期才撞 "cannot find -lasan"
  if [ "$("$CXX" -print-file-name=libasan.a)" = "libasan.a" ]; then
    echo "FATAL: $CXX 不带 libasan（libasan 随编译器发行版分发，非独立可装库）。" >&2
    echo "  asan 档须用 MSYS2 ucrt64 工具链（GCC ASan 补丁仅在 UCRT64 环境），例如：" >&2
    echo "  CXX=\$HOME/scoop/apps/msys2/current/ucrt64/bin/g++ CC=\$HOME/scoop/apps/msys2/current/ucrt64/bin/gcc ./build.sh asan" >&2
    exit 1
  fi
fi
if [ "$MODE" = "check" ]; then  # 静态检查档（2026-11-23 计划 L4）：只跑 trav_check 不编译
  python tools/trav_check.py || exit 1
  echo "== check: trav_check PASS =="
  # 指针卫生门禁（2026-11-23 审计修复轮）：P1 释放后未置空仍引用 / P3 alloc_fn
  # 覆写旧指针 → FAIL；P2 成员无 NSDMI 仅提示（GC 结构体走构造点人工审计约定）
  python tools/check_ptr_hygiene.py || exit 1
  echo "== check: ptr_hygiene PASS =="
  # R16/R17 对照（2026-11-25 去句柄化轮）：两条新规则须"该报的报得出、不该报的不报"
  #（检测手段的"没报"与"没跑起来"外表一样——对照不绿即门禁失效）
  python -X utf8 tools/r16_r17_controls.py || exit 1
  echo "== check: R16/R17 controls PASS =="
  # getenv 编码门禁（2026-11-24 台账③）：中文 env 值端到端——CRT 的 ACP(如 cp936)
  # 字节必须经宽通道转码为 UTF-8 str（此前的缺陷形态：GBK 字节原样当 UTF-8 返回）。
  # 名保持 ASCII（bash 赋值位不收非 ASCII 名）；值走完整 ACP→UTF-8 路径
  if [ -x build/pylua ]; then
    if ! PYLUA_CHK_CN='路径值测试' build/pylua -c "import os; assert os.getenv('PYLUA_CHK_CN') == '路径值测试', 'getenv ACP→UTF-8 转码失效'" 2>/dev/null; then
      echo "FAIL: getenv 中文 env 转码门禁" >&2; exit 1
    fi
    echo "== check: getenv 中文转码 PASS =="
  fi
  exit 0
fi
CXXFLAGS="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized -Wno-clobbered -Wno-unused-function $OPT $SAN"
# 🔴 勿把 third_party/libmpdec 加进 INC：其内部头 io.h 与 CRT <io.h> 同名互撞
#（gc.cpp 的 _write 曾被遮蔽）——decimal 侧经相对路径引 mpdecimal.h（decimal_internal.h）
INC="-Isrc -Ithird_party/yyjson -Ithird_party/miniz"

# ---- 内嵌标准库（须显式第二参；2026-11-23 裁定：.inc 文件存在性不再生效）----
# embed = 自动跑 tools/embed_stdlib.py gen 产新鲜 src/runtime/prelude_src.inc + 定义
# PYLUA_EMBED_STDLIB（prelude.cpp 宏守卫的挂接条件）；普通构建零 python 依赖、恒纯文件
# 装载。遗留 .inc 在普通构建下被宏守卫忽略——仅提示，防陈旧产物静默翻转构建形态。
# 纯字节码无明文形态：EMBED_GEN_FLAGS=--plc-only ./build.sh release embed（须先逐模块 pyluac -o）。
if [ "$EMBED" = "embed" ]; then
  "${PY:-python}" tools/embed_stdlib.py gen $EMBED_GEN_FLAGS
  CXXFLAGS="$CXXFLAGS -DPYLUA_EMBED_STDLIB"
elif [ -f src/runtime/prelude_src.inc ]; then
  echo "note: src/runtime/prelude_src.inc 存在但被忽略（内嵌须显式 ./build.sh $MODE embed）"
fi

SRC=$(find src -name '*.cpp' | sort)
mkdir -p build build/obj build/tmp   # build/tmp：suite 155/160 的 os.mkdir 暂存父目录（非递归）
# v0.15 stdlib 文件库发现位：脚本标准库源头 = 仓库 stdlib/（每模块一个 .pyl）；
# 构建后拷入 build/Lib——可执行经 <exe>/Lib 槽命中（CWD 无关），部署=可执行+Lib 同放
mkdir -p build/Lib && cp stdlib/*.pyl build/Lib/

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
"$CC_" $OPT -c "$YY_C" -o build/yyjson.o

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
"$CC_" $OPT -Ithird_party/miniz -c "$MZ_C" -o build/miniz.o

# ---- libmpdec 2.5.1（C 库；vendored 剪枝集 → MANIFEST.sha256 锁定 → 编为 .a）----
# decimal/__decimal 模块底座（CPython _decimal 同源；third_party/libmpdec/README.md）。
# CONFIG_64=64 位配置；ASM=x64 gcc 内联汇编乘法（非 x86_64 平台不带——configure 同口径）。
# 库源不依赖 configure 的 config.h（平台配置=宏 + 已检入的生成头 mpdecimal.h）
MPD=third_party/libmpdec
if ! (cd "$MPD" && sha256sum -c MANIFEST.sha256 --quiet); then
  echo "FATAL: libmpdec vendored tree checksum mismatch ($MPD/MANIFEST.sha256)"; exit 1
fi
case "$("$CC_" -dumpmachine)" in
  x86_64*) MPD_DEFS="-DCONFIG_64 -DASM" ;;
  *)       MPD_DEFS="-DCONFIG_64" ;;
esac
mkdir -p build/obj_mpdec
MPD_OBJS=""
for s in "$MPD"/*.c; do
  o="build/obj_mpdec/$(basename "$s" .c).o"
  "$CC_" $OPT -std=c99 $MPD_DEFS -DNDEBUG -I"$MPD" -c "$s" -o "$o"
  MPD_OBJS="$MPD_OBJS $o"
done


echo "== PyLua build ($MODE, $CXX; yyjson 0.13.0, miniz 3.1.2) =="
# 平台网络库：aio.cpp（IOCP/epoll/kqueue/select）；Windows 仅环回监听（安全默认）
case "$("$CC_" -dumpmachine)" in
  *mingw*|*windows*) NET_LIBS="-lws2_32"; MINGW=1 ;;
  *)                NET_LIBS="";        MINGW=0 ;;
esac

# ---- 内核对象化编译（一次；-fPIC 兼顾静态/动态库两形态）----
for f in $SRC; do
  obj="build/obj/$(echo "$f" | tr '/' '_').o"
  $CXX $CXXFLAGS -fPIC $INC -c "$f" -o "$obj"
done
OBJS=$(find build/obj -name '*.o' | sort)

# ---- 三可执行（链接同一组对象）----
$CXX $CXXFLAGS $INC -o build/pylua  cli/pylua_main.cpp  $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $NET_LIBS $ASAN_LIB
$CXX $CXXFLAGS $INC -o build/pyluac cli/pyluac_main.cpp $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $NET_LIBS $ASAN_LIB
$CXX $CXXFLAGS $INC -o build/tests  tests/test_all.cpp  $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $NET_LIBS $ASAN_LIB

# ---- ASan canary 自检（仅 asan 档，秒级属构建自证非测试档）：故意 UAF 必须报出 ----
# 检测力阳性证明（防"未插桩假绿"——阳性测试才揪得出豁免过松）；canary 未报出 =
# 工具链未生效，构建红灯。产物落 build/tmp，不入常规交付物。
if [ "$MODE" = "asan" ]; then
  "$CC_" $SAN -o build/tmp/asan_canary tools/asan_canary.c
  if build/tmp/asan_canary 2>&1 | grep -q "ERROR: AddressSanitizer"; then
    echo "== asan canary: PASS（UAF 报出，检测力自证）=="
  else
    echo "FAIL: asan canary 未报出 UAF（工具链未生效？）" >&2; exit 1
  fi
fi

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
mkdir -p build/obj_ffi
# 🔴 dlmalloc.c 不单独编译：USE_DL_PREFIX/USE_LOCKS 等宏在 closures.c 的
# #include 前奏里定义——独立 TU 会导出未加前缀的 malloc/calloc/free/realloc，
# DLL 的 CRT 启动绑定后死循环（2026-11-23 实证：DllMain calloc 自递归）。它只作
# closures.c 的头文件式消费存在。
case "$("$CC_" -dumpmachine)" in
  *mingw*|*windows*)
    FFI_SRC="$FFI/src/prep_cif.c $FFI/src/types.c $FFI/src/closures.c $FFI/src/tramp.c $FFI/src/x86/ffiw64.c $FFI/src/x86/win64.S" ;;
  *)
    FFI_SRC="$FFI/src/prep_cif.c $FFI/src/types.c $FFI/src/closures.c $FFI/src/tramp.c $FFI/src/x86/ffi64.c $FFI/src/x86/unix64.S" ;;
esac
FFI_OBJS=""
for s in $FFI_SRC; do
  o="build/obj_ffi/$(echo "$s" | tr '/' '_').o"
  "$CC_" $OPT -c "$s" $FFI_INC -o "$o"
  FFI_OBJS="$FFI_OBJS $o"
done
"$CC_" $OPT -shared -fPIC -Isrc $FFI_INC src/ext/ctypes/ctypes_core.c $FFI_OBJS -o build/Lib/_ctypes.pil

# ---- ctypes 测试靶 DLL（suite 317）：struct 按值全尺寸/位域/union/嵌套/回调/变参 ----
if [ "$MINGW" = 1 ]; then DEMO_EXT=dll; else DEMO_EXT=so; fi
"$CC_" $OPT -shared -fPIC tests/ctypes_demo.c -o "build/Lib/ctypes_demo.$DEMO_EXT"

# ---- 嵌入分发：静态库 + 动态库（第三方宿主两种引入形态）----
ar rcs build/libpylua.a $OBJS build/yyjson.o build/miniz.o $MPD_OBJS
if [ "$MODE" = "asan" ]; then
  # asan 档跳过动态库与 embed-kit：插桩对象链出的 DLL/kit 带 ASan 运行时依赖，非发布
  # 产物（静态库照建——下方 embed 示例门禁消费；边界见顶部档位块注释）
  echo "note: asan 档跳过 pylua.dll/embed-kit（ASan 依赖不混入发布物；libpylua.a 照建）"
else
if [ "$MINGW" = 1 ]; then
  # DLL 自含 CRT（-static-libgcc -static-libstdc++）免目标机装运行时；默认可见性全导出
  $CXX -shared -fPIC $OPT -static-libgcc -static-libstdc++ \
      -o build/pylua.dll $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $NET_LIBS \
      -Wl,--out-implib,build/libpylua.dll.a
  DYLIB="pylua.dll"
else
  $CXX -shared -fPIC $OPT -o build/libpylua.so $OBJS build/yyjson.o build/miniz.o $MPD_OBJS $NET_LIBS
  DYLIB="libpylua.so"
fi

# ---- embed-kit 分发包：头件原相对布局（零头文件改动）+ 双库 ----
# 消费端：#include "host/pylua_api.h"（-Iembed-kit/include）
KIT=build/embed-kit
rm -rf "$KIT"
mkdir -p "$KIT/include/host" "$KIT/lib"
cp src/pyl.h "$KIT/include/pyl.h"
cp src/host/pylua_api.h src/host/pylua_ext.h "$KIT/include/host/"
cp build/libpylua.a "$KIT/lib/"
cp "build/$DYLIB" "$KIT/lib/"
[ "$MINGW" = 1 ] && cp build/libpylua.dll.a "$KIT/lib/"
# v0.15 脚本标准库随包（.pyl 源；含 _prelude.pyl）。kit 内目录名用 stdlib/——
# 🔴 Win 大小写不敏感，"Lib" 与 lib/（库存放）同目录会混装
mkdir -p "$KIT/stdlib" && cp stdlib/*.pyl "$KIT/stdlib/"
# _ctypes.pil 随包（ctypes 二进制底座；外置文件依赖——embed 单文件形态不含，文档明示）
cp build/Lib/_ctypes.pil "$KIT/stdlib/"
cat > "$KIT/README.md" <<EOF
# PyLua embed-kit（v0.14.0）

第三方 C++ 宿主嵌入包。本包自含（静态库内已链 yyjson/miniz/libmpdec；动态库另自含 CRT）。

## 静态链接

    g++ -std=c++20 my_app.cpp -Iinclude lib/libpylua.a -lws2_32 -static-libgcc -static-libstdc++

（POSIX 去 -lws2_32/-static-*）

## 动态链接（MinGW）

    g++ -std=c++20 my_app.cpp -Iinclude -Llib -lpylua
    PATH=$PWD/lib:$PATH ./a.exe        # 运行期找 lib/pylua.dll

（POSIX：-Llib -lpylua + LD_LIBRARY_PATH=$PWD/lib）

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

stdlib/ 为脚本标准库（每模块一个 .pyl；含 _prelude.pyl 异常类层级）。放置两法：
  1. 文件放入宿主可执行旁的 Lib/ 目录（桌面经 <exe>/Lib 槽自动发现，零代码）；
  2. 移动端/自定义布局：vm_create 后 pyl_add_path(vm, "<目录绝对路径>") 再
     pyl_load_stdlib(vm) 补装载（幂等）。
可选内嵌构建（免放置）：./build.sh release embed（自动生成内嵌表并重编本库；
EMBED_GEN_FLAGS=--plc-only 纯字节码无明文源码形态）。.inc 存在本身不生效——
普通构建恒纯文件装载（prelude.cpp 宏守卫）。

注意：内核 -fno-exceptions -fno-rtti；宿主 C++ 异常不得穿越 pyl_* 边界。
MSVC 暂不支持（存量不兼容）；限 GCC/Clang（MinGW-w64 验证）。
EOF

fi  # 外层 asan 跳过守卫收口（包住 pylua.dll 与 embed-kit 两段）

# ---- 嵌入示例门禁（编译 + 运行；链接 build/libpylua.a 兼作静态库门禁）----
# apiguard_demo（2026-11-26）：实参个数 / self 校验 / 返回值挂根 / __main__ 环境挂根
for demo in embed_demo stlconv_demo trycall_demo asyncio_embed_demo asyncio_host_demo vmcycle_demo apiguard_demo; do
  $CXX $CXXFLAGS $INC -o "build/$demo" "examples/$demo.cpp" \
      build/libpylua.a $NET_LIBS -static-libgcc -static-libstdc++ $ASAN_LIB
  "./build/$demo" | grep -q "OK" && echo "example $demo: OK"
done

# ---- 二进制扩展库测试插件（loadlib，v0.12）：suite 272 + tests/ext 门禁共用 ----
# 纯 C、仅含 src/host/pylua_ext.h（公共 ABI）——与宿主零符号耦合；.pil 为约定
# 扩展名（Windows 下即 dll、POSIX 下即 so，加载器按完整路径不挑扩展名）
"$CC_" $OPT -shared -fPIC -Isrc tests/ext/testext.c -o build/testext.pil
if [ "$MODE" = "asan" ]; then
  echo "== OK: pylua/pyluac/tests（asan 档）+ testext.pil + Lib/_ctypes.pil + libpylua.a（dll/embed-kit 跳过）=="
else
  echo "== OK: pylua/pyluac/tests/testext.pil + Lib/_ctypes.pil + libpylua.a + $DYLIB + embed-kit =="
fi

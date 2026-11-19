#!/usr/bin/env bash
# PyOnLua 构建脚本 — 三产物：pylua（运行/REPL）、pyluac（反汇编）、tests（C++ 单测）
# 依赖（vendored，构建期校验+解压；见各自 README）：
#   yyjson 0.13.0（third_party/yyjson）· libuv 1.53.0（third_party/libuv）
set -e
cd "$(dirname "$0")"

CXX="${CXX:-g++}"
CC_="${CC:-gcc}"
MODE="${1:-release}"   # release | debug
OPT="-O2"; [ "$MODE" = "debug" ] && OPT="-O0 -g"
CXXFLAGS="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized -Wno-clobbered -Wno-unused-function $OPT"

SRC=$(find src -name '*.cpp' | sort)
mkdir -p build

# ---- yyjson 0.13.0（C 库；SHA256 锁定 → 仅取 src 两文件 → C 编译器编为 .o）----
YY_TAR=third_party/yyjson/yyjson-0.13.0.tar.gz
YY_SHA=34e0f62a2bc11ab20d601e8ca1cc2b2079503aa45119a19133d89d19b94a0fae
if [ "$(sha256sum "$YY_TAR" | cut -d' ' -f1)" != "$YY_SHA" ]; then
  echo "FATAL: yyjson archive checksum mismatch ($YY_TAR)"; exit 1
fi
mkdir -p build/yyjson/src
tar xzf "$YY_TAR" -C build/yyjson/src --strip-components=1 \
    yyjson-0.13.0/src/yyjson.c yyjson-0.13.0/src/yyjson.h
"$CC_" $OPT -c build/yyjson/src/yyjson.c -o build/yyjson.o

# ---- libuv 1.53.0（SHA256 锁定 → 解压 → gcc 直接编 src + 平台源 → .a）----
UV_TAR=third_party/libuv/libuv-v1.53.0.tar.gz
UV_SHA=cb0d6dd2128d5a95bd242c6cc982a24fe608fa93da57b6b4ec763b0018c53e64
if [ "$(sha256sum "$UV_TAR" | cut -d' ' -f1)" != "$UV_SHA" ]; then
  echo "FATAL: libuv archive checksum mismatch ($UV_TAR)"; exit 1
fi
mkdir -p build/libuv/src build/libuv/objs
tar xzf "$UV_TAR" -C build/libuv/src --strip-components=1 libuv-v1.53.0
UV_MACHINE="$("$CC_" -dumpmachine)"
case "$UV_MACHINE" in
  *mingw*|*windows*)
    UV_PLATFORM_GLOB="build/libuv/src/src/win/*.c"
    UV_CDEFS="-D_WIN32_WINNT=0x0600"
    UV_LIBS="-lws2_32 -lpsapi -luser32 -liphlpapi -lsynchronization -ldbghelp -lole32 -lshell32 -luserenv"
    ;;
  *)
    UV_PLATFORM_GLOB="build/libuv/src/src/unix/*.c"
    UV_CDEFS=""
    UV_LIBS="-lpthread -ldl"
    ;;
esac
rm -f build/libuv/objs/*.o build/libuv.a
for f in build/libuv/src/src/*.c $UV_PLATFORM_GLOB; do
  "$CC_" $OPT -c "$f" -Ibuild/libuv/src/include -Ibuild/libuv/src/src $UV_CDEFS \
      -o "build/libuv/objs/$(basename "$f" .c).o"
done
ar rcs build/libuv.a build/libuv/objs/*.o

echo "== PyLua build ($MODE, $CXX; yyjson 0.13.0 + libuv 1.53.0) =="
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -Ibuild/libuv/src/include \
    -o build/pylua  cli/pylua_main.cpp  $SRC build/yyjson.o build/libuv.a $UV_LIBS
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -Ibuild/libuv/src/include \
    -o build/pyluac cli/pyluac_main.cpp $SRC build/yyjson.o build/libuv.a $UV_LIBS
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -Ibuild/libuv/src/include \
    -o build/tests  tests/test_all.cpp  $SRC build/yyjson.o build/libuv.a $UV_LIBS
echo "== OK: build/pylua build/pyluac build/tests =="

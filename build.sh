#!/usr/bin/env bash
# PyOnLua 构建脚本 — 三产物：pylua（运行/REPL）、pyluac（反汇编）、tests（C++ 单测）
# 依赖：yyjson 0.13.0 + miniz 3.0.2（vendored，构建期校验；见 third_party/*/README.md）
# （libuv 曾于 v0.7 引入、v0.8.1 移除——asyncio 为纯脚本无栈实现，无外部 I/O 依赖）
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

echo "== PyLua build ($MODE, $CXX; yyjson 0.13.0, miniz 3.1.2) =="
# 平台网络库：aio.cpp（IOCP/epoll/kqueue/select）；Windows 仅环回监听（安全默认）
UV_LIBS=""
case "$("$CC_" -dumpmachine)" in
  *mingw*|*windows*) NET_LIBS="-lws2_32" ;;
  *)                NET_LIBS="" ;;
esac
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -Ithird_party/miniz -o build/pylua  cli/pylua_main.cpp  $SRC build/yyjson.o build/miniz.o $NET_LIBS
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -Ithird_party/miniz -o build/pyluac cli/pyluac_main.cpp $SRC build/yyjson.o build/miniz.o $NET_LIBS
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -Ithird_party/miniz -o build/tests  tests/test_all.cpp  $SRC build/yyjson.o build/miniz.o $NET_LIBS

# ---- 二进制扩展库测试插件（loadlib，v0.12）：suite 272 + tests/ext 门禁共用 ----
# 纯 C、仅含 src/host/pylua_ext.h（公共 ABI）——与宿主零符号耦合；.pil 为约定
# 扩展名（Windows 下即 dll、POSIX 下即 so，加载器按完整路径不挑扩展名）
"$CC_" $OPT -shared -fPIC -Isrc tests/ext/testext.c -o build/testext.pil
echo "== OK: build/pylua build/pyluac build/tests build/testext.pil =="

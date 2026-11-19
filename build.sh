#!/usr/bin/env bash
# PyOnLua 构建脚本 — 三产物：pylua（运行/REPL）、pyluac（反汇编）、tests（C++ 单测）
# 依赖：yyjson 0.13.0（third_party 归档，构建期校验+解压+C 编译；见 third_party/yyjson/README.md）
set -e
cd "$(dirname "$0")"

CXX="${CXX:-g++}"
CC_="${CC:-gcc}"
MODE="${1:-release}"   # release | debug
OPT="-O2"; [ "$MODE" = "debug" ] && OPT="-O0 -g"
CXXFLAGS="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized -Wno-clobbered -Wno-unused-function $OPT"

SRC=$(find src -name '*.cpp' | sort)
mkdir -p build

# ---- yyjson（C 库；SHA256 锁定 → 仅取 src 两文件 → C 编译器编为 .o）----
YY_TAR=third_party/yyjson/yyjson-0.13.0.tar.gz
YY_SHA=34e0f62a2bc11ab20d601e8ca1cc2b2079503aa45119a19133d89d19b94a0fae
if [ "$(sha256sum "$YY_TAR" | cut -d' ' -f1)" != "$YY_SHA" ]; then
  echo "FATAL: yyjson archive checksum mismatch ($YY_TAR)"; exit 1
fi
mkdir -p build/yyjson/src
tar xzf "$YY_TAR" -C build/yyjson/src --strip-components=1 \
    yyjson-0.13.0/src/yyjson.c yyjson-0.13.0/src/yyjson.h
"$CC_" $OPT -c build/yyjson/src/yyjson.c -o build/yyjson.o

echo "== PyLua build ($MODE, $CXX; yyjson 0.13.0) =="
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -o build/pylua  cli/pylua_main.cpp  $SRC build/yyjson.o
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -o build/pyluac cli/pyluac_main.cpp $SRC build/yyjson.o
$CXX $CXXFLAGS -Isrc -Ibuild/yyjson/src -o build/tests  tests/test_all.cpp  $SRC build/yyjson.o
echo "== OK: build/pylua build/pyluac build/tests =="

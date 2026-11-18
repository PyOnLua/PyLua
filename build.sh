#!/usr/bin/env bash
# PyOnLua 构建脚本 — 三产物：pylua（运行/REPL）、pyluac（反汇编）、tests（C++ 单测）
set -e
cd "$(dirname "$0")"

CXX="${CXX:-g++}"
MODE="${1:-release}"   # release | debug
OPT="-O2"; [ "$MODE" = "debug" ] && OPT="-O0 -g"
CXXFLAGS="-std=c++20 -fno-exceptions -fno-rtti -Wall -Wextra -Wno-unused-parameter -Wno-maybe-uninitialized -Wno-clobbered -Wno-unused-function $OPT"

SRC=$(find src -name '*.cpp' | sort)
mkdir -p build

echo "== PyLua build ($MODE, $CXX) =="
$CXX $CXXFLAGS -Isrc -o build/pylua  cli/pylua_main.cpp  $SRC
$CXX $CXXFLAGS -Isrc -o build/pyluac cli/pyluac_main.cpp $SRC
$CXX $CXXFLAGS -Isrc -o build/tests  tests/test_all.cpp  $SRC
echo "== OK: build/pylua build/pyluac build/tests =="

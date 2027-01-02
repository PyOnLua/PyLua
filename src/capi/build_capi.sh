#!/usr/bin/env bash
# Build CPython 3.15 binary-compat libraries from src/capi (no headers/import libs shipped).
# Linux: build/capi/libpython3.15.so.1.0 (+ libpython3.15.so symlink)
# Windows (llvm-mingw): build/capi/python315.dll (using generated capi_exports.def)
set -euo pipefail
cd "$(dirname "$0")/../.."
ROOT="$(pwd)"
CXX="${CXX:-clang++}"
OPT="${OPT:--O2}"
MINGW=0
case "$("$CXX" -dumpmachine 2>/dev/null || echo "")" in
  *mingw*|*windows*) MINGW=1 ;;
esac
# Core objects come from a previous ./build.sh release/debug build.
if [ ! -d build/obj ] || [ ! -f build/yyjson.o ] || [ ! -f build/miniz.o ]; then
  echo "capi: core objects missing; running ./build.sh release ..." >&2
  ./build.sh release
fi
mkdir -p build/capi/obj
CAPI_FLAGS="$OPT -std=c++20 -fexceptions -fno-rtti -fPIC -Isrc"
if [ "$MINGW" = 1 ]; then
  CAPI_FLAGS="$CAPI_FLAGS -D_WIN32_WINNT=0x0602 -static-libgcc -static-libstdc++"
fi
for f in src/capi/*.cpp; do
  b="$(basename "$f" .cpp)"
  "$CXX" $CAPI_FLAGS -c "$f" -o "build/capi/obj/$b.o"
done
CORE_OBJS="$(find build/obj -name '*.o' | sort)"
MPD_OBJS="$(find build/obj_mpdec -name '*.o' 2>/dev/null | sort)"
EXTRA_LIBS=""
if [ "$MINGW" = 1 ]; then
  EXTRA_LIBS="-lws2_32"
else
  EXTRA_LIBS="-lpthread -ldl -lm"
fi
MIM_LIB=""
if [ -f build/libmimalloc.a ]; then
  MIM_LIB="build/libmimalloc.a"
fi
if [ "$MINGW" = 1 ]; then
  "$CXX" -shared $OPT -static-libgcc -static-libstdc++ \
    -o build/capi/python315.dll build/capi/obj/*.o $CORE_OBJS build/yyjson.o build/miniz.o $MPD_OBJS $MIM_LIB \
    src/capi/capi_exports.def $EXTRA_LIBS
  echo "== OK: build/capi/python315.dll =="
else
  "$CXX" -shared -fPIC $OPT \
    -o build/capi/libpython3.15.so.1.0 build/capi/obj/*.o $CORE_OBJS build/yyjson.o build/miniz.o $MPD_OBJS $MIM_LIB \
    $EXTRA_LIBS -Wl,--version-script=src/capi/capi_exports.map -Wl,-soname,libpython3.15.so.1.0
  ln -sf libpython3.15.so.1.0 build/capi/libpython3.15.so
  echo "== OK: build/capi/libpython3.15.so.1.0 (+ libpython3.15.so) =="
fi

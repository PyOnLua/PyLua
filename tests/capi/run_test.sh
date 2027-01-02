#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
CPY="${CPYTHON315_HOME:-$HOME/.local/share/uv/python/cpython-3.15.3-linux-x86_64-gnu}"
[ -f build/capi/libpython3.15.so ] || ./src/capi/build_capi.sh
TMP="build/tmp"
mkdir -p "$TMP"
clang -O1 -I"$CPY/include/python3.15" tests/capi/host_basic.c \
  -Lbuild/capi -lpython3.15 -Wl,-rpath,"$PWD/build/capi" -o "$TMP/host_basic"
OUT="$(LD_LIBRARY_PATH="$PWD/build/capi" "$TMP/host_basic" 2>&1)"
printf '%s\n' "$OUT"
echo "$OUT" | grep -q "ALL OK" || { echo "FAIL: host_basic" >&2; exit 1; }
echo "$OUT" | grep -q "\[pylua-capi\] unimplemented: PyEval_SetProfile (first call, returning placeholder)" || {
  echo "FAIL: stub first-call log" >&2; exit 1;
}
CNT="$(echo "$OUT" | grep -c "unimplemented: PyEval_SetProfile" || true)"
[ "$CNT" = "1" ] || { echo "FAIL: stub log count=$CNT" >&2; exit 1; }
echo "== capi host_basic OK =="

#!/usr/bin/env bash
# 并行跑一致性 suite：每个 shard 是独立 pylua 进程，按 PYLUA_SUITE_SHARD=i/n 分片。
# 用法：JOBS=4 tools/run_suite_parallel.sh [tests/suite]
# 退出码：任一 shard 失败/crash → 1。
set -u
cd "$(dirname "$0")/.." || exit 1
# 并行 shard 共享 build/Lib：关闭邻位 .plc 缓存写，避免多进程同时编译/写同一缓存文件。
# 读缓存不受影响——下面的单进程预编译先把“被 import 的模块”的 .plc 全部落好，shard 只读。
export PYLUA_NO_PLC_CACHE=1
# 300_plccache / 316_py_ext / 729_plc_many_protos 依赖邻位 .plc 写入，分片时跳过，末尾以缓存开启串行单跑。
export PYLUA_SUITE_SKIP=300_plccache,316_py_ext,729_plc_many_protos
SUITE="${1:-tests/suite}"
JOBS="${JOBS:-4}"
if [ -x ./build/pylua.exe ]; then BIN=./build/pylua.exe; else BIN=./build/pylua; fi
if [ ! -x "$BIN" ]; then
  echo "missing $BIN (build first: ./build.sh release)" >&2
  exit 2
fi
case "$JOBS" in
  ''|*[!0-9]*) echo "JOBS must be a positive integer" >&2; exit 2 ;;
esac
if [ "$JOBS" -lt 1 ]; then echo "JOBS must be >= 1" >&2; exit 2; fi

# ---- 单进程预编译（先于并行）----
# 只编“被 import 的模块”（无同名 .out 的 .pyl）与 build/Lib 全部模块，落邻位明文 .plc
# （mtime 新鲜则跳过）。suite 入口文件仍由 runner 每次源码编译——.plc 反序列化会改变
# 字符串常量身份（313/331/332/333 的 is 断言依赖编译期去重边界）。
# 之后 shard 读缓存即可；随运行生成的夹具 .plc 由 NO_PLC_CACHE 禁写，不会多进程争写。
"$BIN" --precompile-imports "$SUITE" || { echo "precompile failed: $SUITE" >&2; exit 2; }
if [ -d build/Lib ]; then
  "$BIN" --precompile-imports build/Lib || { echo "precompile failed: build/Lib" >&2; exit 2; }
fi

LOG_DIR=build/suite_parallel
mkdir -p "$LOG_DIR"
rm -f "$LOG_DIR"/shard_*.log
pids=""
for i in $(seq 0 $((JOBS - 1))); do
  PYLUA_SUITE_SHARD="$i/$JOBS" "$BIN" --test-suite "$SUITE" > "$LOG_DIR/shard_$i.log" 2>&1 &
  pids="$pids $!"
done
rc=0
for p in $pids; do
  if ! wait "$p"; then rc=1; fi
done
# 缓存专项：缓存写必须开启，且不能在分片里与其它进程抢同一文件。
unset PYLUA_NO_PLC_CACHE
unset PYLUA_SUITE_SKIP
PYLUA_SUITE_ONLY=300_plccache "$BIN" --test-suite "$SUITE" > "$LOG_DIR/plccache.log" 2>&1 || rc=1
# 316 同样要求缓存写（.py → 邻位 .plc 断言），缓存开启后串行单跑。
PYLUA_SUITE_ONLY=316_py_ext "$BIN" --test-suite "$SUITE" > "$LOG_DIR/py_ext.log" 2>&1 || rc=1
# 729 编译期生成 >4096 个 proto 的模块并断言 .plc 可重新载入，同样要求缓存写。
PYLUA_SUITE_ONLY=729_plc_many_protos "$BIN" --test-suite "$SUITE" > "$LOG_DIR/plc_many.log" 2>&1 || rc=1
echo "== shard summaries =="
grep -h '^== suite' "$LOG_DIR"/shard_*.log "$LOG_DIR/plccache.log" "$LOG_DIR/py_ext.log" "$LOG_DIR/plc_many.log" || echo "(missing summary — a shard may have crashed)"
echo "== failures =="
grep -h '^FAIL' "$LOG_DIR"/shard_*.log "$LOG_DIR/plccache.log" "$LOG_DIR/py_ext.log" "$LOG_DIR/plc_many.log" || echo "(none)"
awk -v jobs="$JOBS" '$1 == "==" && $2 ~ /^suite/ { p += $3; f += $5; h += $7 } END { printf "== parallel suite: %d passed, %d failed, %d helpers (jobs=%d) ==\n", p, f, h, jobs }' \
  "$LOG_DIR"/shard_*.log "$LOG_DIR/plccache.log" "$LOG_DIR/py_ext.log" "$LOG_DIR/plc_many.log"
exit "$rc"

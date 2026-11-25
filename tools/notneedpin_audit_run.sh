#!/usr/bin/env bash
# notneedpin 动态核验（2026-11-25；重入分类器的兜底验证）：在独立副本里用宏
# PYLUA_NOTNEEDPIN_AUDIT 构建，给每个可执行文件生成地址区间表，跑套件（常态 + stress）、
# 单测、嵌入示例。任何带标记（notneedpin）的函数出现在解释器调用栈上即 [audit] HIT + abort。
#
# 审计构建是 fail-closed 的：区间表没加载上（变量没设 / 文件打不开 / 表为空 / 回溯没走到
# 线程起点）一律 abort，不许"裸跑通过"。唯一的例外是下面的构建阶段——那时表还没生成。
#
# 用法（仓库根；先让所有 shell 离开 build/tmp/audit，副本目录要整删重建）：
#   bash tools/notneedpin_audit_run.sh [额外编译旗标...]
#   bash tools/notneedpin_audit_run.sh --positive 函数名 [额外编译旗标...]
#       阳性对照：在副本里给这个"会重入的函数"强行加上 notneedpin 标记，审计必须命中。
#       审计本身也要有对照——2026-11-25 连报三次"零命中"假绿，每次都是审计没真正跑起来：
#       表文件名多带 .exe、按帧指针回溯（GCC 15 mingw 不生成帧链）、回溯例程传错参数。
#   例：bash tools/notneedpin_audit_run.sh -fno-inline -fno-optimize-sibling-calls
#       （让被内联的小 static 函数也有独立帧——默认构建下它们不在核验范围内）
# 产物：build/tmp/audit/（独立副本，不污染常规构建）、build/tmp/audit_run.log（结果）。
# 退出码：0=全部通过；1=有命中 / 测试失败 / 某一轮审计没加载到表；阳性对照命中时为 0。
set -u
MAIN="$(pwd)"
A="$MAIN/build/tmp/audit"
LOG="$MAIN/build/tmp/audit_run.log"
POSITIVE=""
EXTRA=""
if [ "${1:-}" = "--positive" ]; then POSITIVE="$2"; shift 2; fi
EXTRA="$*"
rm -rf "$A"
if [ -e "$A" ]; then
  echo "AUDIT_SETUP_FAILED: cannot remove $A (a shell sitting in it?)"
  exit 1
fi
mkdir -p "$A"
for d in src cli tests tools stdlib third_party examples benchmarks; do
  cp -r "$MAIN/$d" "$A/"
done
cp "$MAIN/build.sh" "$MAIN/CMakeLists.txt" "$A/"
mkdir -p "$A/build/tmp"
: > "$LOG"
{
  echo "AUDIT_DIR=$A"
  echo "EXTRA_FLAGS=$EXTRA"
  echo "POSITIVE=${POSITIVE:-none}"
  cd "$A"
  if [ -n "$POSITIVE" ]; then
    # 给指定函数的定义行追加标记（只改副本）。匹配"返回类型 函数名("且以 { 结尾的定义行
    python - "$POSITIVE" <<'PYEOF'
import re, sys, glob
name = sys.argv[1]
done = 0
for p in glob.glob('src/**/*.cpp', recursive=True) + glob.glob('src/**/*.h', recursive=True):
    raw = open(p, 'rb').read()
    text = raw.decode('utf-8')
    lines = text.split('\n')
    for i, ln in enumerate(lines):
        if re.match(r'^[A-Za-z_][\w:<> *&]*\b' + re.escape(name) + r'\s*\(', ln) and ln.rstrip('\r').endswith('{'):
            lines[i] = ln.rstrip('\r').rstrip() + '  // notneedpin' + ('\r' if ln.endswith('\r') else '')
            done += 1
    if done:
        open(p, 'wb').write('\n'.join(lines).encode('utf-8'))
        print(f'POSITIVE marker added to {name} in {p}')
        break
if not done:
    print('POSITIVE marker NOT added'); sys.exit(1)
PYEOF
    [ $? -eq 0 ] || { echo "AUDIT_POSITIVE_SETUP_FAILED"; exit 1; }
  fi
  # 构建期表还没生成：显式放行（构建末尾的嵌入示例门禁会跑审计构建出来的 exe）。之后
  # 每一轮都必须带着表跑——内核在没有表时直接 abort。带 -g：区间表靠调试行信息把符号
  # 对回"文件 + 行区间"的带标记定义（按名字对会把构造算成析构、把没标的同名重载算成带标的）
  if ! PYLUA_AUDIT_OFF=1 CXX="g++ -g -DPYLUA_NOTNEEDPIN_AUDIT $EXTRA" bash build.sh release > "$A/build/tmp/build.out" 2>&1; then
    echo "AUDIT_BUILD_FAILED"
    tail -20 "$A/build/tmp/build.out"
    exit 1
  fi
  # 区间表按可执行文件各一份，文件名 = <exe 去掉扩展名>.ranges（内核加载器按这个规则找）。
  # 主程序 + 全部嵌入示例：漏了哪个，哪个一启动就 abort；生成失败同理
  for exe in build/*.exe; do
    python tools/notneedpin_audit.py "$exe" "${exe%.exe}.ranges" | head -1
    [ -f "${exe%.exe}.ranges" ] || { echo "AUDIT_RANGES_FAILED $exe"; exit 1; }
  done
  export PYLUA_AUDIT_DIR="$(cygpath -w "$A/build")"
  echo "AUDIT_DIR_ENV=$PYLUA_AUDIT_DIR"
  echo "==== suite (normal) ===="
  ./build/pylua.exe --test-suite tests/suite > "$A/build/tmp/suite_normal.out" 2>&1
  echo "SUITE_NORMAL_EXIT=$?"
  tail -3 "$A/build/tmp/suite_normal.out"
  echo "==== suite (stress) ===="
  PYLUA_GC_STRESS=1 ./build/pylua.exe --test-suite tests/suite > "$A/build/tmp/suite_stress.out" 2>&1
  echo "SUITE_STRESS_EXIT=$?"
  tail -3 "$A/build/tmp/suite_stress.out"
  echo "==== unit tests ===="
  ./build/tests.exe > "$A/build/tmp/unit.out" 2>&1
  echo "UNIT_EXIT=$?"
  grep -E 'FAIL|== tests|audit' "$A/build/tmp/unit.out" | tail -5
  echo "==== embed examples ===="
  : > "$A/build/tmp/ex_all.err"
  for x in build/*_demo.exe; do
    [ -x "$x" ] || continue
    "$x" > "$A/build/tmp/ex.out" 2> "$A/build/tmp/ex.err"
    rc=$?
    echo "example $(basename "$x"): rc=$rc audit-lines=$(grep -c 'audit' "$A/build/tmp/ex.err") $(grep 'audit' "$A/build/tmp/ex.err" | head -1)"
    cat "$A/build/tmp/ex.err" >> "$A/build/tmp/ex_all.err"
    echo "example $(basename "$x") rc=$rc" >> "$A/build/tmp/ex_all.out"
  done
  echo "==== summary ===="
  hits=$(cat "$A"/build/tmp/*.out "$A"/build/tmp/*.err 2>/dev/null | grep -c 'audit\] HIT')
  all_audit=$(cat "$A"/build/tmp/*.out "$A"/build/tmp/*.err 2>/dev/null | grep -c 'audit\]')
  loads=$(cat "$A"/build/tmp/*.out "$A"/build/tmp/*.err 2>/dev/null | grep -c 'marked ranges loaded')
  problems=$((all_audit - loads - hits))  # 命中行本身不算异常（阳性对照就该有）
  echo "audit hits: $hits"
  echo "exes without ranges file: $(for x in build/*.exe; do [ -f "${x%.exe}.ranges" ] || echo "$x"; done | wc -l)"
  # 每一轮都得看到表加载成功那一行：看不到 = 这一轮没在审计下跑（内核此时应当已经 abort）
  for f in suite_normal.out suite_stress.out unit.out ex_all.err; do
    echo "table loads in $f: $(grep -c 'marked ranges loaded' "$A/build/tmp/$f")"
  done
  echo "audit problems (any [audit] line other than a successful load): $problems"
  if [ -n "$POSITIVE" ]; then
    if [ "$hits" -ge 1 ] && [ "$problems" -eq 0 ]; then
      echo "AUDIT_POSITIVE_CONTROL=ENGAGED (hit as expected)"
    elif [ "$hits" -ge 1 ]; then
      echo "AUDIT_POSITIVE_CONTROL=ENGAGED_WITH_PROBLEMS ($problems audit problem line(s))"
    else
      echo "AUDIT_POSITIVE_CONTROL=FAILED (no hit: the audit is not engaged)"
    fi
  fi
} >> "$LOG" 2>&1
echo "AUDIT_DONE" >> "$LOG"
# 退出码：常规核验要求 零命中 + 零审计异常 + 测试全过；阳性对照要求命中
if grep -q 'AUDIT_POSITIVE_CONTROL=FAILED\|AUDIT_POSITIVE_CONTROL=ENGAGED_WITH_PROBLEMS\|AUDIT_BUILD_FAILED\|AUDIT_POSITIVE_SETUP_FAILED\|AUDIT_RANGES_FAILED' "$LOG"; then exit 1; fi
if grep -q 'AUDIT_POSITIVE_CONTROL=ENGAGED' "$LOG"; then echo "positive control: engaged"; exit 0; fi
if grep -q -E 'audit hits: [1-9]|audit problems .*: [1-9]|table loads in [a-z_.]+: 0|_EXIT=[1-9]|example .*: rc=[1-9]|exes without ranges file: [1-9]' "$LOG"; then
  echo "AUDIT FAILED — see $LOG"; exit 1
fi
echo "AUDIT PASS"

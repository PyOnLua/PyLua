#!/usr/bin/env python3
"""Safepoint 白名单门禁（newvm 精确根轮）。

规则：
  1. 只允许 src/core/gc.cpp 出现 gc_check( ——它是 GC 内部实现，外部只能经
     gc_safepoint（解释器重入/分配 handler 尾部、调用点、回边）或 pyl_gc_poll（native 长循环）进入。
  2. gc_safepoint( 只允许出现在 gc.cpp（定义）与 vm.cpp（解释器白名单：
     重入/分配 handler 尾部、precall 调用点、回边 poll）。
  3. pyl_gc_poll( 允许在任意 native/host 代码：长循环每 N 次显式轮询。

用法：python -X utf8 tools/safepoint_check.py
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "src"

GC_CHECK_ALLOW = {"core/gc.cpp"}
GC_SAFEPOINT_ALLOW = {"core/gc.cpp"}

errors = []
gc_check_sites = 0
gc_safepoint_sites = 0
poll_sites = 0

for p in sorted(SRC.rglob("*.cpp")):
    rel = p.relative_to(SRC).as_posix()
    text = p.read_text(encoding="utf-8", errors="replace")
    for no, line in enumerate(text.splitlines(), 1):
        code = line.split("//", 1)[0]
        if "gc_check(" in code:
            gc_check_sites += 1
            if rel not in GC_CHECK_ALLOW:
                errors.append(f"{rel}:{no}: gc_check( 只允许出现在 gc.cpp")
        if "gc_safepoint(" in code:
            gc_safepoint_sites += 1
            if rel not in GC_SAFEPOINT_ALLOW and not rel.startswith("vm/"):
                errors.append(f"{rel}:{no}: gc_safepoint( 只允许出现在 gc.cpp / vm/*.cpp")
        if "pyl_gc_poll(" in code:
            poll_sites += 1

if gc_check_sites == 0:
    errors.append("safepoint_check: 未发现 gc_check 定义/调用——门禁可能没跑到")
if gc_safepoint_sites == 0:
    errors.append("safepoint_check: 未发现 gc_safepoint 调用——safepoint 契约缺失")

if errors:
    print("safepoint_check: FAIL")
    for e in errors:
        print("  " + e)
    sys.exit(1)

print(f"safepoint_check: PASS (gc_check={gc_check_sites}, "
      f"gc_safepoint={gc_safepoint_sites}, pyl_gc_poll={poll_sites})")

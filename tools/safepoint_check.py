#!/usr/bin/env python3
"""Safepoint 白名单门禁（newvm 精确根轮）。

规则：
  1. 只允许 src/core/gc.cpp（定义）与 src/pyl.h（声明与 gc_safepoint 内联包装）出现 gc_check(。
  2. gc_safepoint( 只允许出现在 src/core/gc.cpp、src/pyl.h、src/vm/*.cpp 与 src/vm/vm_internal.h。
  3. gc_safepoint_blocked( 只允许出现在 src/vm/*.cpp 与 src/vm/vm_internal.h。
  4. pyl_gc_poll( 允许在任意 native/host 代码：长循环每 N 次显式轮询。

用法：python -X utf8 tools/safepoint_check.py
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
SRC = ROOT / "src"

GC_CHECK_ALLOW = {"core/gc.cpp", "pyl.h", "pyl_vm.h"}
GC_SAFEPOINT_ALLOW = {"core/gc.cpp", "pyl.h", "pyl_vm.h", "vm/vm_internal.h"}
GC_SAFEPOINT_BLOCKED_ALLOW = {"vm/vm_internal.h"}

errors = []
gc_check_sites = 0
gc_safepoint_sites = 0
gc_safepoint_blocked_sites = 0
poll_sites = 0

for p in sorted(list(SRC.rglob("*.cpp")) + list(SRC.rglob("*.h"))):
    rel = p.relative_to(SRC).as_posix()
    text = p.read_text(encoding="utf-8", errors="replace")
    for no, line in enumerate(text.splitlines(), 1):
        code = line.split("//", 1)[0]
        if "gc_check(" in code:
            gc_check_sites += 1
            if rel not in GC_CHECK_ALLOW:
                errors.append(f"{rel}:{no}: gc_check( 只允许出现在 core/gc.cpp / pyl.h")
        if "gc_safepoint(" in code:
            gc_safepoint_sites += 1
            if rel not in GC_SAFEPOINT_ALLOW and not rel.startswith("vm/"):
                errors.append(f"{rel}:{no}: gc_safepoint( 只允许出现在 core/gc.cpp / pyl.h / vm/*")
        if "gc_safepoint_blocked(" in code:
            gc_safepoint_blocked_sites += 1
            if rel not in GC_SAFEPOINT_BLOCKED_ALLOW and not (rel.startswith("vm/") and rel.endswith(".cpp")):
                errors.append(f"{rel}:{no}: gc_safepoint_blocked( 只允许出现在 vm/*.cpp / vm/vm_internal.h")
        if "pyl_gc_poll(" in code:
            poll_sites += 1

if gc_check_sites == 0:
    errors.append("safepoint_check: 未发现 gc_check 定义/调用——门禁可能没跑到")
if gc_safepoint_sites == 0:
    errors.append("safepoint_check: 未发现 gc_safepoint 调用——safepoint 契约缺失")
if gc_safepoint_blocked_sites == 0:
    errors.append("safepoint_check: 未发现 gc_safepoint_blocked 调用——safepoint 契约缺失")

if errors:
    print("safepoint_check: FAIL")
    for e in errors:
        print("  " + e)
    sys.exit(1)

print(f"safepoint_check: PASS (gc_check={gc_check_sites}, "
      f"gc_safepoint={gc_safepoint_sites}, "
      f"gc_safepoint_blocked={gc_safepoint_blocked_sites}, "
      f"pyl_gc_poll={poll_sites})")

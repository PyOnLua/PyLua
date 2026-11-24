#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""notneedpin_audit.py — 重入分类器的动态核验（一次性；宏 PYLUA_NOTNEEDPIN_AUDIT 构建）。

对带 `// notneedpin` 标记的函数生成地址区间表（RVA），供内核 pylV_execute 入口的
帧指针回溯检查使用：进入解释器（=即将执行脚本）时若 C 栈上存在被标记的函数，即
分类器漏判 → [audit] HIT + abort。静态分析（tools/reentry_map.py）的兜底验证。

用法：
  1) 审计构建（独立副本，勿污染常规产物）：
       CXX="g++ -fno-omit-frame-pointer -DPYLUA_NOTNEEDPIN_AUDIT" bash build.sh
  2) 生成本二进制的区间表：
       python tools/notneedpin_audit.py build/pylua.exe build/tmp/audit_ranges.txt
  3) 带表运行：PYLUA_AUDIT_RANGES=<绝对路径> build/pylua.exe --test-suite tests/suite

区间表不编进二进制（否则自指改变布局），运行期从文件读取。每个可执行文件各生成
一份（静态链接的内核在每个 exe 里地址不同）。
"""
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def marked_names():
    out = subprocess.run([sys.executable, "-B", str(ROOT / "tools/reentry_map.py"), "--dump-names"],
                         capture_output=True, text=True, cwd=str(ROOT), encoding="utf-8").stdout
    return set(out.split())


def image_base(exe):
    out = subprocess.run(["objdump", "-p", str(exe)], capture_output=True, text=True).stdout
    m = re.search(r"ImageBase\s+([0-9a-f]+)", out)
    return int(m.group(1), 16) if m else 0x140000000


def ident_of(demangled):
    m = re.match(r"^(?:.*::)?([A-Za-z_]\w*)\(", demangled)
    return m.group(1) if m else None


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    exe, out_path = Path(sys.argv[1]), Path(sys.argv[2])
    names = marked_names()
    base = image_base(exe)
    # PE 的符号表不存体积：须 --size-sort（nm 按"下一个符号地址之差"计算）才有大小列
    out = subprocess.run(["nm", "-S", "--size-sort", "--demangle", str(exe)], capture_output=True, text=True,
                         encoding="utf-8", errors="replace").stdout
    rows, seen = [], set()
    for ln in out.splitlines():
        m = re.match(r"^([0-9a-f]+)\s+([0-9a-f]+)\s+([tT])\s+(.*)$", ln)
        if not m or m.group(4).startswith("."):  # 跳过节符号（.text$_ZN... / .pdata$...）
            continue
        addr, size = int(m.group(1), 16), int(m.group(2), 16)
        ident = ident_of(m.group(4).strip())
        if ident in names and size > 0:
            rows.append((addr - base, addr - base + size, ident))
            seen.add(ident)
    rows.sort()
    # 重叠检查（同名静态函数在多个 TU 各有一份且不重叠 → 合法；真重叠=解析异常）
    for a, b in zip(rows, rows[1:]):
        if b[0] < a[1]:
            print(f"WARN overlapping ranges: {a} / {b}")
    out_path.write_text("".join(f"{lo:x} {hi:x} {name}\n" for lo, hi, name in rows), encoding="ascii")
    print(f"{exe.name}: image base {base:#x}; marked names {len(names)}; "
          f"ranges {len(rows)} covering {len(seen)} names "
          f"(unresolved-to-symbol: {len(names - seen)})")
    if names - seen:
        print("  marked but no own symbol (inlined/template/lambda-attributed): "
              + " ".join(sorted(names - seen)[:40]) + (" ..." if len(names - seen) > 40 else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())

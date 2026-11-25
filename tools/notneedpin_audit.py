#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""notneedpin_audit.py — 重入分类器的动态核验（一次性；宏 PYLUA_NOTNEEDPIN_AUDIT 构建）。

对带 `// notneedpin` 标记的函数生成地址区间表（RVA），供内核 pylV_execute 入口的
栈回溯检查使用：进入解释器（=即将执行脚本）时若 C 栈上存在被标记的函数，即
分类器漏判 → [audit] HIT + abort。静态分析（tools/reentry_map.py）的兜底验证。
回溯走 PE x64 展开表（RtlCaptureContext + RtlLookupFunctionEntry + RtlVirtualUnwind），
不依赖帧指针——GCC 15 的 mingw-w64 目标上 -fno-omit-frame-pointer 不生成帧链。

用法：
  一键（推荐）：bash tools/notneedpin_audit_run.sh [-fno-inline -fno-optimize-sibling-calls]
      —— 独立副本里构建、给每个 exe 生成区间表、跑套件/单测/示例，并核对每一轮都加载到了表；
      加 --positive 函数名 做阳性对照（给一个会重入的函数强行加标记，审计必须命中）。
  手动分步：
  1) 审计构建（独立副本，勿污染常规产物）：
       CXX="g++ -DPYLUA_NOTNEEDPIN_AUDIT" bash build.sh
  2) 生成本二进制的区间表。用 PYLUA_AUDIT_DIR 时文件名必须是 <exe 去掉扩展名>.ranges
     （内核加载器按这个名字找）：
       python tools/notneedpin_audit.py build/pylua.exe build/pylua.ranges
  3) 带表运行：
       PYLUA_AUDIT_RANGES=<绝对路径> build/pylua.exe --test-suite tests/suite
     或 PYLUA_AUDIT_DIR=<build 目录>。审计构建是 fail-closed 的：表没加载上（变量没设 /
     文件打不开 / 表为空 / 回溯没走到线程起点）直接 abort，不会裸跑通过。
     构建期例外（表还没生成），脚本用 PYLUA_AUDIT_OFF=1 显式放行构建阶段。

区间表不编进二进制（否则自指改变布局），运行期从文件读取。每个可执行文件各生成
一份（静态链接的内核在每个 exe 里地址不同）。
"""
import posixpath
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def marked_defs():
    """带标记函数：[(相对路径, 名行, 尾行, 名字)]，行号 1 基。"""
    out = subprocess.run([sys.executable, "-B", str(ROOT / "tools/reentry_map.py"), "--dump-marked"],
                         capture_output=True, text=True, cwd=str(ROOT), encoding="utf-8").stdout
    defs = []
    for ln in out.splitlines():
        p, a, b, name = ln.split("\t")
        defs.append((p, int(a), int(b), name))
    return defs


def image_base(exe):
    out = subprocess.run(["objdump", "-p", str(exe)], capture_output=True, text=True).stdout
    m = re.search(r"ImageBase\s+([0-9a-f]+)", out)
    return int(m.group(1), 16) if m else 0x140000000


def ident_of(demangled):
    """参数表前的那个标识符；析构保留 ~（构造与析构在源码里是两个函数）。"""
    m = re.search(r"(~?[A-Za-z_]\w*)\s*\(", demangled)
    return m.group(1) if m else None


def _norm(path):
    """统一分隔符、去掉盘符、消掉 `..`（addr2line 报的是 D:/.../src/runtime/../core/x.h 这种）。"""
    p = re.sub(r"^[A-Za-z]:", "", path.replace("\\", "/"))
    return posixpath.normpath(p)


def _same_file(dwarf_path, rel):
    p = _norm(dwarf_path)
    return p == rel or p.endswith("/" + rel)


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    exe, out_path = Path(sys.argv[1]), Path(sys.argv[2])
    defs = marked_defs()
    by_name = {}
    for d in defs:
        by_name.setdefault(d[3], []).append(d)
    base = image_base(exe)
    # PE 的符号表不存体积：须 --size-sort（nm 按"下一个符号地址之差"计算）才有大小列
    out = subprocess.run(["nm", "-S", "--size-sort", "--demangle", str(exe)], capture_output=True, text=True,
                         encoding="utf-8", errors="replace").stdout
    syms = []  # (addr, size, 标识符, 行)
    for ln in out.splitlines():
        m = re.match(r"^([0-9a-f]+)\s+([0-9a-f]+)\s+([tT])\s+(.*)$", ln)
        if not m or m.group(4).startswith("."):  # 跳过节符号（.text$_ZN... / .pdata$...）
            continue
        addr, size = int(m.group(1), 16), int(m.group(2), 16)
        if size > 0:
            syms.append([addr, size, ident_of(m.group(4).strip()), None])
    # 只对"名字撞得上带标记函数"的符号查起始行（addr2line 走 stdin，避开命令行长度上限）
    want = [s for s in syms if s[2] in by_name]
    al = subprocess.run(["addr2line", "-e", str(exe), "-f"], input="".join(f"{s[0]:x}\n" for s in want),
                        capture_output=True, text=True, encoding="utf-8", errors="replace").stdout.splitlines()
    noline = 0
    bases = {n: {posixpath.basename(d[0]) for d in ds} for n, ds in by_name.items()}
    for i, s in enumerate(want):
        loc = al[2 * i + 1] if 2 * i + 1 < len(al) else "??:0"
        m = re.match(r"^(.*):(\d+)$", loc)
        fname = m.group(1) if m else loc.rsplit(":", 1)[0]
        if fname in ("??", ""):
            noline += 1  # 连文件都不知道：说不清是不是我们的
        elif m is not None:
            s[3] = (fname, int(m.group(2)))
        elif posixpath.basename(fname) in bases[s[2]]:
            # 没行信息。文件名与带标记定义同名（没带 -g 时 addr2line 只报得出裸文件名），
            # 而 libstdc++ 里的同名符号报的是 rwlock.c 之类的别的文件
            noline += 1
    if noline:
        # 自己文件里的符号没有行信息就对不回定义：这时退回按名字匹配会把构造算成析构、
        # 把没标的同名重载算成带标的——宁可不出表
        print(f"{exe.name}: ERROR {noline} 个候选符号没有行信息（审计构建要带 -g）")
        return 1
    rows, seen, same_name_other_def, same_file = [], set(), 0, []
    for addr, size, ident, loc in syms:
        if ident not in by_name or loc is None:
            continue
        path, line = loc
        hit = [d for d in by_name[ident] if _same_file(path, d[0]) and d[1] <= line <= d[2]]
        if not hit:
            same_name_other_def += 1  # 同名但不是带标记的那个定义（构造 vs 析构、同名重载）
            if any(_same_file(path, d[0]) for d in by_name[ident]):
                same_file.append(f"{posixpath.basename(path)}:{line} {ident}")
            continue
        rows.append((addr - base, addr - base + size, ident))
        seen.add(ident)
    rows.sort()
    # 重叠检查（同名静态函数在多个 TU 各有一份且不重叠 → 合法；真重叠=解析异常）
    for a, b in zip(rows, rows[1:]):
        if b[0] < a[1]:
            print(f"WARN overlapping ranges: {a} / {b}")
    out_path.write_text("".join(f"{lo:x} {hi:x} {name}\n" for lo, hi, name in rows), encoding="ascii")
    print(f"{exe.name}: image base {base:#x}; marked defs {len(defs)}; "
          f"ranges {len(rows)} covering {len(seen)} names "
          f"(unresolved-to-symbol: {len(set(by_name) - seen)}); "
          f"same-name other definitions excluded: {same_name_other_def} "
          f"(of which in a marked function's own file: {len(same_file)})")
    if same_file:
        print("  same file, same name, outside the marked definition's lines: " + " | ".join(same_file[:12]))
    if set(by_name) - seen:
        print("  marked but no own symbol (inlined/template/lambda-attributed): "
              + " ".join(sorted(set(by_name) - seen)[:40]) + (" ..." if len(set(by_name) - seen) > 40 else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())

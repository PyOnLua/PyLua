#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""nth_sweep.py — PYLUA_ALLOC_FAIL_NTH 全谱扫描门禁（2026-11-23 NTH 收口轮）

背景：注入让本 VM 第 N 次分配返 NULL 一次。既有验证矩阵只覆盖运行期五个
pyl_realloc_checked 热位点；bootstrap 段（stdlib 急载 ~6000 次分配）从未扫过——
曾漏 NTH≈2000 存取违例 / NTH≈3000 fail-fast（docs/已知问题.md 记档，已收口）。

分类（每个 N 一个子进程）：
  PASS-自愈      stdout 与基线一致。（2026-11-24 移除 emergency GC 前=回收后重试成功；
                此后注入即抛预置 MemoryError 单例——本类只剩"注入点超出总分配数未
                 触发"或"失败点容忍 NULL"两种情形）
  PASS-干净致命  明确致命文案且无 CRASH/BACKTRACE（装载期 OOM 的合法终局，也是移除
                 emergency GC 后脚本体注入的常态终局——未捕获的 MemoryError 单例）：
                 "pylua: fatal: out of memory" / SyntaxError out of memory /
                 极早期 "exception class #N not initialized" / FATAL ... compilation
  FAIL-崩溃      CRASH/BACKTRACE 行或异常退出码（0xC0000005 族）——红灯
  FAIL-其他      非预期形态（无输出且无致命文案等）——需人工看

🔴 窗口提示（2026-11-24 预置单例轮）：--auto-window 用 `pass` 量引导段（≈8397），但带
print 等的脚本会懒加载更多标准库模块，装载期实际延伸到约 14400——默认区间大量落在
装载期，扫不到执行段。扫执行段须先把 start 抬到脚本首次编译之后（逐点试跑定位）。

用法：python tools/nth_sweep.py [--exe build/pylua] [--start 100] [--end 6500]
                                [--step 25] [--code "print(sum(range(5000)))"]
退出码：0=零崩溃；1=存在崩溃或异常形态。

🔴 窗口提示（2026-11-24 u32str 轮）：stdlib 文件化后引导段 ≈ 1.42 万次分配（上文
"~6000"为旧值）——`-c` 脚本**自身**的分配段在引导段之后；默认区间 100..6500 只覆盖
引导段前半，扫不到脚本体。扫特定代码路径前须先定位其分配窗口，并注意三点：
  1. 本工具只注入不投毒——验构造窗须在外层 shell 另设 PYLUA_GC_POISON=1（子进程
     继承；Windows 的 free 不投毒，悬垂读到的仍是旧值，不加投毒会骗绿）；
  2. 概率性异常（如 list.sort 归并缓冲错序约 1/4 命中）单次扫描会漏——同一 N 须重复；
  3. 不要同时开 PYLUA_GC_GUARD=1（guard_snap 扩容中止是假阳性）。
  4. 窗口随版本漂移，上文的数字只是当时的值（2026-11-25 实测引导段 ≈13945）。细扫之前
     先用粗步长（step 25~250）跑一遍，看"PASS-干净致命 → PASS-自愈"的边界在哪：全是
     自愈＝注入点根本没触发，等于空扫（2026-11-25 按旧窗口 14300..17000 扫了 2701 个
     探针全绿，实际一个都没触发）。要扫 GC 数组增长、终结器、弱引用这类路径，用会造
     大量对象 / 实例键字典 / __del__ / weakref 的脚本，它的分配段才有几万次。
详见 docs/已知问题.md 2026-11-24 u32str 轮。
"""
import argparse
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

CLEAN_FATAL_MARKS = (
    "pylua: fatal: out of memory",
    "out of memory",           # SyntaxError: out of memory（编译窗判空路径）
    "exception class #",       # 极早期 vm_create 冻结窗（异常类未建）
    "compilation failed",      # prelude FATAL 通道
    "pylua: out of memory",    # gc_alloc 硬 OOM fast-abort
)


def classify(res, baseline_out):
    err = res.stderr or ""
    out = res.stdout or ""
    if "CRASH code=" in err or "BACKTRACE" in err:
        return "FAIL-崩溃", "SEH 崩溃输出"
    rc = res.returncode
    if rc < 0 or rc >= 0x80000000:
        return "FAIL-崩溃", f"异常退出码 {rc}"
    if out == baseline_out:
        return "PASS-自愈", ""
    if any(m in err for m in CLEAN_FATAL_MARKS):
        return "PASS-干净致命", next(m for m in CLEAN_FATAL_MARKS if m in err)
    return "FAIL-其他", f"rc={rc} out={out[:40]!r} err={err[:80]!r}"


FORENSIC_SIGS = ("VALIDATE FAIL", "LEAK-PATH", "traverse dispatch failed", "CRASH code=",
                 "ERROR: AddressSanitizer")  # asan 档二进制跑法（2026-11-24）：自愈形态 stderr 渗出 ASan 报告即法证红灯


def bootstrap_allocs(exe):
    """--auto-window 用：二分定位引导段分配总数（= 对 'pass' 级脚本仍有注入效应的
    最大 N；u32str 轮实测 stdlib 文件化后 ≈1.42 万）。"""
    import os

    def affected(n):
        env = {**os.environ, "PYLUA_ALLOC_FAIL_NTH": str(n)}
        r = subprocess.run([exe, "-c", "pass"], capture_output=True, text=True,
                           timeout=60, cwd=ROOT, env=env)
        return r.returncode != 0 or bool(r.stderr)

    lo, hi = 1, 60000
    if affected(hi):
        return hi  # 引导段超上限（异常态——上限内应总能找到无效应点）
    while lo < hi:  # 找最后一个 affected=True 的 N（=分配总数）
        mid = (lo + hi + 1) // 2
        if affected(mid):
            lo = mid
        else:
            hi = mid - 1
    return lo


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default=str(ROOT / "build" / "pylua"))
    ap.add_argument("--start", type=int, default=100)
    ap.add_argument("--end", type=int, default=6500)
    ap.add_argument("--step", type=int, default=25)
    ap.add_argument("--code", default="print(sum(range(5000)))")
    # ---- C 组开关（2026-11-24 GC 中止定谳轮，方法论固化）----
    ap.add_argument("--poison", action="store_true",
                    help="子进程叠 PYLUA_GC_POISON=1（Win free 不投毒，悬垂读旧值会骗绿；"
                         "勿同时开 PYLUA_GC_GUARD——guard_snap 中止是假阳性）")
    ap.add_argument("--repeat", type=int, default=1,
                    help="同 N 重复次数（概率性异常如 list.sort 错序仅 ~1/4 命中，须 ≥4）")
    ap.add_argument("--forensics", action="store_true",
                    help="stderr 含 VALIDATE FAIL / LEAK-PATH / traverse dispatch failed "
                         "即 FAIL（gdb 掩盖型腐坏靠 validate 显影）")
    ap.add_argument("--auto-window", action="store_true",
                    help="先探引导段分配数，把 start 自动抬到脚本体窗口（默认区间只盖引导段）")
    args = ap.parse_args()

    import os
    child_env_base = dict(os.environ)
    if args.poison:
        child_env_base["PYLUA_GC_POISON"] = "1"
        child_env_base.pop("PYLUA_GC_GUARD", None)

    if args.auto_window:
        b = bootstrap_allocs(args.exe)
        print(f"[auto-window] 引导段 ≈{b} 次分配——start {args.start} → {max(args.start, b + 100)}")
        args.start = max(args.start, b + 100)

    base = subprocess.run([args.exe, "-c", args.code], capture_output=True,
                          text=True, timeout=60, cwd=ROOT, env=child_env_base)
    if base.returncode != 0:
        print(f"基线运行失败 rc={base.returncode}: {base.stderr[:200]}")
        return 2
    baseline_out = base.stdout

    stats = {}
    fails = []
    ns = list(range(args.start, args.end + 1, args.step))
    for n in ns:
        cat = why = None
        for rep in range(max(1, args.repeat)):
            try:
                r = subprocess.run([args.exe, "-c", args.code], capture_output=True,
                                   text=True, timeout=60, cwd=ROOT,
                                   env={**child_env_base, "PYLUA_ALLOC_FAIL_NTH": str(n)})
            except subprocess.TimeoutExpired:
                cat, why = "FAIL-其他", "超时"
            else:
                cat, why = classify(r, baseline_out)
                if cat == "PASS-自愈" and args.forensics and \
                        any(sg in r.stderr for sg in FORENSIC_SIGS):
                    cat, why = "FAIL-法证", next(sg for sg in FORENSIC_SIGS if sg in r.stderr)
            if cat.startswith("FAIL"):
                break  # 任一次重复失败即记（自愈须全 K 次一致）
        stats[cat] = stats.get(cat, 0) + 1
        mark = {"PASS-自愈": ".", "PASS-干净致命": "o",
                "FAIL-崩溃": "X", "FAIL-其他": "?", "FAIL-法证": "F"}[cat]
        print(f"N={n:<5} {mark} {cat}" + (f"  ({why})" if why else ""), flush=True)
        if cat.startswith("FAIL"):
            fails.append((n, cat, why))

    print(f"\n== nth_sweep {args.start}..{args.end} step {args.step} repeat={args.repeat}"
          f"{' +poison' if args.poison else ''}{' +forensics' if args.forensics else ''}："
          + " ".join(f"{k}={v}" for k, v in sorted(stats.items())))
    if fails:
        print("FAIL 清单：")
        for n, cat, why in fails:
            print(f"  N={n} {cat} {why}")
        return 1
    print("PASS：零崩溃零异常形态")
    return 0


if __name__ == "__main__":
    sys.exit(main())

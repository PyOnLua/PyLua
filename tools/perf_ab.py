#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""性能 A/B：多个解释器交错跑同一组基准，报每个的最小值 / 中位数 / 均值，以及相对第一个
条目（基线）的差。交错是为了抵消漂移；中位数与最小值一起看是为了识别单次抖动。

用法（仓库根）：
  python tools/perf_ab.py base=build/tmp/base_keep/pylua.exe new=build/pylua.exe \\
         pert1=build/tmp/pert_1/pylua.exe [--runs 8] [--bench bench_nativecall,bench_gc_churn]

条目写成 标签=解释器路径，第一个条目是基线。标签以 pert 开头的是"中性扰动变体"（同一份
新代码只在 gc.cpp 多一个不调用的空函数）：它们相对参照标签（--ref，缺省 new）的离散度是
布局噪声带，语义代价只有超出这个带才算数（docs/编码规范.md §9 的 A/B 判读）。

  --bench 名字逗号分隔；每项可写成 标签=脚本路径，否则取 benchmarks/<名>.pyl
  --selfcheck 每个条目每个基准只跑一次、打印解析出的时间后退出——先用它把两个 exe 的
              解析与运行走通，再正式上机（上轮 A/B 脚本连出三个错，每个白等一轮）

输出解析：基准的标准输出里按 "数字 + s" 逐行取时间（"… in 0.1234 s"），一个基准出多条
指标（[k] 为序号）。没有 "s" 后缀时退回取首行首个小数（bench_nativecall 的 "0.1234 456"）。
任一条目跑失败、或解析不出时间，直接报错退出——不许静默通过。
"""
import argparse
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TIME_RE = re.compile(r"(\d+\.\d+)\s*s\b")
FIRST_NUM_RE = re.compile(r"^\s*(\d+\.\d+)")


def parse_items(raw):
    items = []
    for it in raw:
        if "=" not in it:
            sys.exit(f"条目要写成 标签=路径：{it!r}")
        label, exe = it.split("=", 1)
        p = Path(exe)
        if not p.is_absolute():
            p = ROOT / p
        if not p.exists():
            sys.exit(f"找不到解释器：{p}（标签 {label}）")
        items.append((label, p))
    return items


def parse_benches(spec):
    out = []
    for e in spec.split(","):
        if "=" in e:
            name, script = e.split("=", 1)
        else:
            name, script = e, f"benchmarks/{e}.pyl"
        p = Path(script)
        if not p.is_absolute():
            p = ROOT / p
        if not p.exists():
            sys.exit(f"找不到基准脚本：{p}")
        out.append((name, p))
    return out


def metrics(out):
    ms = [float(x) for x in TIME_RE.findall(out)]
    if not ms:
        m = FIRST_NUM_RE.match(out.splitlines()[0]) if out else None
        if m:
            ms = [float(m.group(1))]
    return ms


def run_one(label, exe, script):
    r = subprocess.run([str(exe), str(script.relative_to(ROOT))], cwd=ROOT,
                       capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode != 0:
        sys.exit(f"[fail] {label} {script.name}: rc={r.returncode} err={(r.stderr or '')[:300]!r}")
    return r.stdout


def main():
    ap = argparse.ArgumentParser(description="交错 A/B 跑分")
    ap.add_argument("items", nargs="+", help="标签=解释器路径（第一个是基线）")
    ap.add_argument("--runs", type=int, default=8)
    ap.add_argument("--bench", default="bench_nativecall,bench_gc_churn,bench_keep,"
                                       "bench_str_dict,bench_method,bench_fib")
    ap.add_argument("--ref", default=None, help="噪声带相对哪个标签算（缺省：第二个条目）")
    ap.add_argument("--selfcheck", action="store_true")
    args = ap.parse_args()

    items = parse_items(args.items)
    benches = parse_benches(args.bench)
    ref = args.ref or (items[1][0] if len(items) > 1 else items[0][0])

    # 自检：每个解释器先独立跑通一次（标准库在 exe 旁——路径不对在这里就报）
    for label, p in items:
        r = subprocess.run([str(p), "-c", "import json, re, decimal; print('ok')"], cwd=ROOT,
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode != 0 or "ok" not in r.stdout:
            sys.exit(f"[selfcheck] {label}: 解释器跑不起来 rc={r.returncode} err={(r.stderr or '')[:200]!r}")

    res = {}   # (基准名, k, 标签) -> [秒]
    nmet = {}  # 基准名 -> 指标条数
    runs = 1 if args.selfcheck else args.runs
    t0 = time.monotonic()
    for name, script in benches:
        for _ in range(runs):
            for label, p in items:
                ms = metrics(run_one(label, p, script))
                if not ms:
                    sys.exit(f"[fail] {label} {name}: 解析不出时间——检查输出格式")
                if name in nmet and nmet[name] != len(ms):
                    sys.exit(f"[fail] {label} {name}: 指标条数变了（{len(ms)} != {nmet[name]}）")
                nmet[name] = len(ms)
                for k, v in enumerate(ms):
                    res.setdefault((name, k, label), []).append(v)
                if args.selfcheck:
                    print(f"[selfcheck] {label:10s} {name:18s} {ms}")
    if args.selfcheck:
        print(f"selfcheck OK：{len(items)} 个条目 × {len(benches)} 个基准，"
              f"耗时 {time.monotonic() - t0:.1f}s")
        return

    base = items[0][0]
    perts = [lb for lb, _ in items if lb.startswith("pert")]
    print(f"runs={runs}  条目={len(items)}  总耗时 {time.monotonic() - t0:.0f}s")
    print(f"{'metric':24s} {'label':10s} {'min':>8s} {'median':>8s} {'mean':>8s}  "
          f"{'d_min':>7s} {'d_med':>7s}")

    for name, _ in benches:
        for k in range(nmet[name]):
            key = f"{name}[{k}]"
            bv = res[(name, k, base)]
            bmin, bmed = min(bv), statistics.median(bv)
            for label, _ in items:
                v = res[(name, k, label)]
                mn, md = min(v), statistics.median(v)
                print(f"{key:24s} {label:10s} {mn:8.4f} {md:8.4f} {statistics.mean(v):8.4f}  "
                      f"{(mn / bmin - 1) * 100:+6.1f}% {(md / bmed - 1) * 100:+6.1f}%")
            if perts and (name, k, ref) in res:
                rmed = statistics.median(res[(name, k, ref)])
                ds = [statistics.median(res[(name, k, lb)]) / rmed - 1 for lb in perts]
                print(f"{key:24s} {'(pert band)':10s} 扰动变体相对 {ref} 的中位差："
                      f"{min(ds) * 100:+.1f}% .. {max(ds) * 100:+.1f}%")
        print()


if __name__ == "__main__":
    main()

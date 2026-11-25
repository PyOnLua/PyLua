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
              解析与运行走通，再正式上机（上轮 A/B 脚本连出三个错，每个白等一轮）。
              顺带报每项的打印分辨率：量不出来的项在这里就该去改基准。
  --raw 文件      原始计时每跑完一次就落盘。汇总崩了、中途有条目跑挂，数据都还在——
                  2026-11-25 一轮 12 分钟的计时因为汇总处一个除零全丢了。
  --from-raw 文件 不跑，只用落盘的原始计时出表（条目、--bench 照原样传）。

输出解析：基准的标准输出里按 "数字 + s" 逐行取时间（"… in 0.1234 s"），一个基准出多条
指标（[k] 为序号）。没有 "s" 后缀时退回取首行首个小数（bench_nativecall 的 "0.1234 456"）。
任一条目跑失败、或解析不出时间，直接报错退出——不许静默通过。

打印分辨率：从取值反推基准的量化步长。一项里最小的数不足步长的 20 倍时（印成 0.000 的、
几毫秒却只打印 3 位小数的），差值一栏写 n/r（不可判读）并在末尾列出——数字照印，百分比
不给（编码规范 §9：每项跑满 0.2 秒、打印 4 位小数）。
"""
import argparse
import json
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TIME_RE = re.compile(r"(\d+\.\d+)\s*s\b")
FIRST_NUM_RE = re.compile(r"^\s*(\d+\.\d+)")
RES_STEPS = (0.1, 0.01, 0.001)   # 只认粗的档；4 位小数的量化误差可以忽略
RES_TIMES = 20                   # 最小的数不足打印步长的这么多倍 → 差值不可判读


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


def quantum(vals):
    """一项指标的打印步长：全部取值都是它的整数倍的最粗一档。取值恰好全落在更粗的格子上
    （"0.2" 是 0.200 去掉了末尾的 0）会把步长估大——宁可多报一项，不漏报。"""
    for q in RES_STEPS:
        if all(abs(round(v / q) * q - v) < 1e-9 for v in vals):
            return q
    return 0.0001


def lowres(vals):
    """这项的差值量不出来：有取值印成了 0，或最小的数不足打印步长的 RES_TIMES 倍。"""
    return not vals or min(vals) < RES_TIMES * quantum(vals)


def metric_vals(res, name, k, items):
    return [v for lb, _ in items for v in res.get((name, k, lb), [])]


def dump_raw(path, res, nmet, done, total):
    data = {"done": done, "total": total, "nmet": nmet,
            "res": {json.dumps([n, k, lb]): v for (n, k, lb), v in res.items()}}
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
    tmp.replace(path)


def load_raw(path):
    d = json.loads(path.read_text(encoding="utf-8"))
    print(f"[from-raw] {path.name}：已完成 {d['done']}/{d['total']} 次运行")
    return {tuple(json.loads(key)): v for key, v in d["res"].items()}, d["nmet"]


def report(res, nmet, items, benches, base, ref, perts):
    print(f"{'metric':24s} {'label':10s} {'min':>8s} {'median':>8s} {'mean':>8s}  "
          f"{'d_min':>7s} {'d_med':>7s}")
    low = []
    for name, _ in benches:
        for k in range(nmet.get(name, 0)):
            key = f"{name}[{k}]"
            bv = res.get((name, k, base), [])
            if not bv:
                continue
            bmin, bmed = min(bv), statistics.median(bv)
            bad = lowres(metric_vals(res, name, k, items))
            if bad:
                low.append(key)

            def pct(a, b):
                return "   n/r" if bad or not b else f"{(a / b - 1) * 100:+6.1f}%"

            for label, _ in items:
                v = res.get((name, k, label))
                if not v:
                    print(f"{key:24s} {label:10s} {'-':>8s}")
                    continue
                mn, md = min(v), statistics.median(v)
                print(f"{key:24s} {label:10s} {mn:8.4f} {md:8.4f} {statistics.mean(v):8.4f}  "
                      f"{pct(mn, bmin)} {pct(md, bmed)}")
            if perts and (name, k, ref) in res:
                rmed = statistics.median(res[(name, k, ref)])
                band = "   n/r"
                if not bad and rmed:
                    ds = [statistics.median(res[(name, k, lb)]) / rmed - 1 for lb in perts
                          if res.get((name, k, lb))]
                    if ds:
                        band = f"{min(ds) * 100:+.1f}% .. {max(ds) * 100:+.1f}%"
                print(f"{key:24s} {'(pert band)':10s} 扰动变体相对 {ref} 的中位差：{band}")
        print()
    if low:
        print(f"⚠ {len(low)} 项低于打印分辨率，差值不可判读"
              f"（最小的数不足打印步长的 {RES_TIMES} 倍）：")
        print("  " + "、".join(low) + "——把基准的规模或小数位提上去（编码规范 §9）")
    return low


def main():
    ap = argparse.ArgumentParser(description="交错 A/B 跑分")
    ap.add_argument("items", nargs="+", help="标签=解释器路径（第一个是基线）")
    ap.add_argument("--runs", type=int, default=8)
    ap.add_argument("--bench", default="bench_nativecall,bench_gc_churn,bench_keep,"
                                       "bench_str_dict,bench_method,bench_fib")
    ap.add_argument("--ref", default=None, help="噪声带相对哪个标签算（缺省：第二个条目）")
    ap.add_argument("--selfcheck", action="store_true")
    ap.add_argument("--raw", default=None, help="原始计时每跑完一次就写到这个 JSON")
    ap.add_argument("--from-raw", default=None, help="不跑，用这个 JSON 里的原始计时出表")
    args = ap.parse_args()

    items = parse_items(args.items)
    benches = parse_benches(args.bench)
    base = items[0][0]
    ref = args.ref or (items[1][0] if len(items) > 1 else items[0][0])
    perts = [lb for lb, _ in items if lb.startswith("pert")]

    if args.from_raw:
        res, nmet = load_raw(Path(args.from_raw))
        report(res, nmet, items, benches, base, ref, perts)
        return

    # 自检：每个解释器先独立跑通一次（标准库在 exe 旁——路径不对在这里就报）
    for label, p in items:
        r = subprocess.run([str(p), "-c", "import json, re, decimal; print('ok')"], cwd=ROOT,
                           capture_output=True, text=True, encoding="utf-8", errors="replace")
        if r.returncode != 0 or "ok" not in r.stdout:
            sys.exit(f"[selfcheck] {label}: 解释器跑不起来 rc={r.returncode} err={(r.stderr or '')[:200]!r}")

    res = {}   # (基准名, k, 标签) -> [秒]
    nmet = {}  # 基准名 -> 指标条数
    runs = 1 if args.selfcheck else args.runs
    total = len(benches) * runs * len(items)
    done = 0
    t0 = time.monotonic()
    for name, script in benches:
        for r_ in range(runs):
            for label, p in items:
                ms = metrics(run_one(label, p, script))
                if not ms:
                    sys.exit(f"[fail] {label} {name}: 解析不出时间——检查输出格式")
                if name in nmet and nmet[name] != len(ms):
                    sys.exit(f"[fail] {label} {name}: 指标条数变了（{len(ms)} != {nmet[name]}）")
                nmet[name] = len(ms)
                for k, v in enumerate(ms):
                    res.setdefault((name, k, label), []).append(v)
                done += 1
                if args.selfcheck:
                    print(f"[selfcheck] {label:10s} {name:18s} {ms}")
                if args.raw:
                    dump_raw(Path(args.raw), res, nmet, done, total)
            if not args.selfcheck:
                print(f"  {name} 第 {r_ + 1}/{runs} 轮完成，累计 {done}/{total}，"
                      f"{time.monotonic() - t0:.0f}s", flush=True)

    if args.selfcheck:
        for name, _ in benches:
            for k in range(nmet[name]):
                vals = metric_vals(res, name, k, items)
                verdict = "低于分辨率——改基准" if lowres(vals) else "可判读"
                print(f"[selfcheck] {name}[{k}] 打印步长 {quantum(vals):g}，最小 {min(vals)}：{verdict}")
        print(f"selfcheck OK：{len(items)} 个条目 × {len(benches)} 个基准，"
              f"耗时 {time.monotonic() - t0:.1f}s")
        return

    print(f"runs={runs}  条目={len(items)}  总耗时 {time.monotonic() - t0:.0f}s")
    report(res, nmet, items, benches, base, ref, perts)


if __name__ == "__main__":
    main()

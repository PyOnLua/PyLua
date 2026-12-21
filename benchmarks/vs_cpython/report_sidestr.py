# -*- coding: utf-8 -*-
# report_sidestr — 由结果 JSON 生成《CPython str 对 PyOnLua str（开 / 不开码点位置侧表）》报告（由 CPython 运行）。
#
# 用法：
#   C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\run_compare.py --filter sidestr.cjk,utf8.cjk --report build\\tmp\\x.md --out build\\tmp\\compare_sidestr.json
#   C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\report_sidestr.py --in build\\tmp\\compare_sidestr.json
# §1–§4 由本脚本生成；文档末尾的“解读”一节为人工撰写，重跑本脚本会保留它。
import argparse
import json
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


def best(recs):
    oks = [r for r in recs if r['kind'] == 'ok']
    return min(oks, key=lambda r: r['ns']) if oks else recs[0]


def gmean(v):
    return math.exp(sum(math.log(x) for x in v) / len(v)) if v else float('nan')


def fr(r):
    return '%.0f×' % r if r >= 100 else ('%.1f×' % r if r >= 10 else '%.2f×' % r)


def ft(ns):
    us = ns / 1000.0
    return '%.2f ms' % (us / 1000.0) if us >= 1000 else ('%.2f µs' % us if us >= 1 else '%.0f ns' % us)


def per_op(path):
    """name -> (PyLua 每次纳秒, CPython 每次纳秒)，口径同 run_compare.summarize；path 可逗号分隔多份。"""
    out = {}
    d = None
    for p in path.split(','):
        d = json.load(open(p, encoding='utf-8'))
        for name, recs in d['res']['pylua'].items():
            pl = best(recs or [dict(kind='missing')])
            c = best(d['res']['cpython'].get(name) or [dict(kind='missing')])
            if pl['kind'] == 'ok' and c['kind'] == 'ok':
                out[name] = (pl['ns'] / pl['inner'], c['ns'] / c['inner'])
    return d, out


def main():
    ap = argparse.ArgumentParser(description='CPython str 对 PyLua str（侧表）报告生成器')
    ap.add_argument('--in', dest='inp', required=True, help='含 utf8.cjk* / sidestr.cjk* 用例的结果 JSON（可逗号分隔）')
    ap.add_argument('--out', default='', help='报告路径（默认 docs/str侧表对比CPython<版本>_<日期>.md）')
    a = ap.parse_args()
    d, res = per_op(a.inp)
    info, args = d['info'], d['args']
    cp, pl = info['cpython'], info['pylua']

    rows = []      # (name, PyLua 不开侧表, CPython, PyLua 开侧表)
    for name, (p, c) in res.items():
        if name.startswith('sidestr.') and 'utf8.' + name[len('sidestr.'):] in res:
            rows.append((name[len('sidestr.'):], res['utf8.' + name[len('sidestr.'):]][0], c, p))
    rows.sort()

    L = ['# CPython %s `str` 对 PyOnLua `str`（开 / 不开码点位置侧表）性能对比（%s）' % (cp.get('version', ''), info.get('date', '')), '']
    L.append('> §1–§4 由 `benchmarks/vs_cpython/report_sidestr.py` 从结果 JSON 生成；文末“解读”一节为人工撰写。\n')
    L.append('## 1. 环境\n')
    L.append('| 项 | 值 |')
    L.append('|---|---|')
    L.append('| 机器 | %s，%s 逻辑核 |' % (info.get('cpu'), info.get('cpus')))
    L.append('| 操作系统 | %s |' % info.get('os'))
    L.append('| CPython | %s（GIL 版=%s；JIT 可用=%s、启用=%s） |' % (
        cp.get('version'), cp.get('gil'), cp.get('jit_available'), cp.get('jit_enabled')))
    L.append('| PyLua | %s（VM %s / ABI %s）；构建档位 %s |' % (
        pl.get('version'), pl.get('vm_version'), pl.get('abi_version'), args.get('build')))
    L.append('| 计时 | `%s`；每用例两侧各起独立进程；进程内校准到约 %d ms 一轮、每轮计 %d 次取最小；'
             '两侧交错共 %d 轮，再取最小 |\n' % (args.get('clock'), int(args.get('target', 0.05) * 1000),
                                          args.get('reps'), args.get('rounds')))

    L.append('## 2. 口径\n')
    L.append('- **对比对象** CPython 原生 `str`（PEP 393 紧凑布局，CJK 为 2 或 4 字节宽）对 PyOnLua 的 UTF-8 `str`。')
    L.append('- **开侧表** PyLua 侧的源串在计时前调用 `_enable_side_table()`：只对非 ASCII 且不少于 64 字节的串建表，'
             '每个码点记一个 4 字节的字节偏移；之后码点下标与字节偏移的换算查表，不再从头数字节。建表在计时之外。')
    L.append('- **不开侧表** 同一负载、同样的串，不建表。操作产生的新串（切片、替换结果等）都不带侧表。')
    L.append('- **负载** 全部是 CJK 文本（`bench_cases_u32str.py` 里 `cjk*` 的 str 专属用例）：纯汉字，或“中文ab ”'
             '中英混排。用例名里的规模是源串的码点数；每个用例在 `fn()` 里按固定次数重复，“每次”是整段 `fn()` 的时间，'
             '各用例之间不能直接比绝对值，只看比值。')
    L.append('- **校验和** 每个用例返回整数校验和，两侧必须一致；本次 %d 个用例全部一致。\n' % len(rows))

    r0 = [r[1] / r[2] for r in rows]
    r1 = [r[3] / r[2] for r in rows]
    rs = [r[3] / r[1] for r in rows]
    L.append('## 3. 总览\n')
    L.append('| 统计 | 不开侧表 | 开侧表 |')
    L.append('|---|---:|---:|')
    L.append('| PyLua / CPython 几何平均 | **%s** | **%s** |' % (fr(gmean(r0)), fr(gmean(r1))))
    L.append('| 中位 | %s | %s |' % (fr(sorted(r0)[len(r0) // 2]), fr(sorted(r1)[len(r1) // 2])))
    L.append('| 1.5× 以内（接近 CPython） | %d | %d |' % (sum(1 for x in r0 if x < 1.5), sum(1 for x in r1 if x < 1.5)))
    L.append('| 慢 10× 以上 | %d | %d |' % (sum(1 for x in r0 if x >= 10), sum(1 for x in r1 if x >= 10)))
    L.append('\n开侧表后相对不开侧表：明显更快（>10%%）%d 个，基本不变 %d 个，更慢（>10%%）%d 个。\n' % (
        sum(1 for x in rs if x < 0.9), sum(1 for x in rs if 0.9 <= x <= 1.1), sum(1 for x in rs if x > 1.1)))
    L.append('PyLua / CPython 耗时比分布：\n')
    L.append('| 区间 | 不开侧表 | 开侧表 |')
    L.append('|---|---:|---:|')
    for lo, hi, lab in [(0, 1.0, '< 1×'), (1, 2, '1–2×'), (2, 5, '2–5×'), (5, 10, '5–10×'),
                        (10, 50, '10–50×'), (50, 1e9, '≥ 50×')]:
        L.append('| %s | %d | %d |' % (lab, sum(1 for x in r0 if lo <= x < hi), sum(1 for x in r1 if lo <= x < hi)))
    L.append('')

    L.append('## 4. 明细\n')
    L.append('“每次”= 整段 `fn()` 的耗时，3 位有效数字；`侧表 / 不开` 小于 1 表示开侧表更快。\n')
    L.append('| 用例 | CPython | PyLua 不开侧表 | 不开 / CPython | PyLua 开侧表 | 开 / CPython | 侧表 / 不开 |')
    L.append('|---|---:|---:|---:|---:|---:|---:|')
    for name, p0, c, p1 in sorted(rows, key=lambda r: r[3] / r[2]):
        L.append('| `%s` | %s | %s | %s | %s | %s | %s |' % (name, ft(c), ft(p0), fr(p0 / c), ft(p1), fr(p1 / c), fr(p1 / p0)))
    L.append('')
    L.append('## 5. 复现\n')
    L.append('```bat')
    L.append('C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\run_compare.py --filter sidestr.cjk,utf8.cjk --report build\\tmp\\x.md --out build\\tmp\\compare_sidestr.json   :: 测量')
    L.append('C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\report_sidestr.py --in build\\tmp\\compare_sidestr.json                                                :: 由 JSON 重建 §1–§4')
    L.append('```\n')

    out = a.out or os.path.join(ROOT, 'docs', 'str侧表对比CPython%s_%s.md' % (cp.get('version', ''), info.get('date', '')))
    tail = ''
    if os.path.exists(out):   # 保留人工撰写的“解读”
        old = open(out, encoding='utf-8').read()
        k = old.find('\n## 6. 解读')
        if k >= 0:
            tail = old[k:]
    with open(out, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(L).rstrip('\n') + '\n' + tail)
    print('report written: %s (%d cases)' % (out, len(rows)))
    return 0


if __name__ == '__main__':
    sys.exit(main())

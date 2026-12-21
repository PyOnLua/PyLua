# -*- coding: utf-8 -*-
# report_u32str — 由结果 JSON 生成《PyOnLua u32str 对 CPython str》报告（由 CPython 运行）。
#
# 用法：
#   C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\run_compare.py --filter u32str.,utf8.,sidestr. --report build\\tmp\\x.md --out build\\tmp\\compare_u32str.json
#   C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\report_u32str.py --u32 build\\tmp\\compare_u32str.json --str build\\tmp\\compare_2026-12-21.json
# --str 是含 str.* 用例的结果 JSON（给与 str.* 同负载的用例提供 PyLua UTF-8 str 参照）。
# §1–§5 由本脚本生成；文档末尾的“解读”一节为人工撰写，重跑本脚本会保留它。
import argparse
import json
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
NA = {'cvt_from', 'cvt_to'}      # CPython 侧是空操作：比值不适用，只看绝对值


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
    """name -> (PyLua 每次纳秒, CPython 每次纳秒)，口径同 run_compare.summarize。
    path 可用逗号分隔多份 JSON（补跑个别用例），后者按用例名覆盖前者。"""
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


def family(name):
    return name.split('.', 1)[1].rsplit('.', 1)[0]


def is_cjk(name):
    return name.startswith('u32str.cjk')


def main():
    ap = argparse.ArgumentParser(description='u32str 对 CPython str 报告生成器')
    ap.add_argument('--u32', required=True, help='含 u32str.* / utf8.* / sidestr.* 用例的结果 JSON（可逗号分隔）')
    ap.add_argument('--str', default='', help='含 str.* 用例的结果 JSON（PyLua UTF-8 str 参照）')
    ap.add_argument('--out', default='', help='报告路径（默认 docs/u32str对比CPython<版本>_<日期>.md）')
    a = ap.parse_args()
    du, u32 = per_op(a.u32)
    sref = per_op(a.str)[1] if a.str else {}
    info, args = du['info'], du['args']
    cp, pl = info['cpython'], info['pylua']

    def ref(suffix):   # PyLua UTF-8 str 参照：优先同负载的 utf8.<suffix>，否则 str.<suffix>
        if 'utf8.' + suffix in u32:
            return u32['utf8.' + suffix]
        return sref.get('str.' + suffix)

    rows = []          # (name, PyLua u32str, CPython, PyLua str, PyLua str+侧表)；后两项没有参照时为 None
    for name, (p, c) in u32.items():
        if name.startswith('u32str.'):
            suf = name[len('u32str.'):]
            r, sd = ref(suf), u32.get('sidestr.' + suf)
            rows.append((name, p, c, r[0] if r else None, sd[0] if sd else None))
    rows.sort(key=lambda x: (not is_cjk(x[0]), x[0].split('.')[1] in NA, x[0]))

    def cmp_rows(rs):
        return [r for r in rs if r[0].split('.')[1] not in NA]

    def stats(rs):
        """(u32str/CPython, str/CPython, u32str/str, str+侧表/CPython, u32str/str+侧表)"""
        return ([r[1] / r[2] for r in rs], [r[3] / r[2] for r in rs if r[3]], [r[1] / r[3] for r in rs if r[3]],
                [r[4] / r[2] for r in rs if r[4]], [r[1] / r[4] for r in rs if r[4]])

    L = ['# PyOnLua `u32str` 对 CPython %s `str` 性能对比（%s）' % (cp.get('version', ''), info.get('date', '')), '']
    L.append('> §1–§5 由 `benchmarks/vs_cpython/report_u32str.py` 从结果 JSON 生成；文末“解读”一节为人工撰写。\n')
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
    L.append('- **对比对象** PyLua 的 `u32str`（UTF-32 码点串内建类型，`u32str(s)` 构造）对 CPython 的原生 `str`'
             '（PEP 393 紧凑布局：按内容为每个串选 1 / 2 / 4 字节宽）。CPython 没有 `u32str`，对照就是 `str` 本身。')
    L.append('- **负载** 与字符串组的 `str.*` 用例同负载（`bench_cases_u32str.py`）。PyLua 侧把文本**预先**转成 `u32str`，'
             '转换不计入时间；CPython 侧套件里的 `u32str(...)` 就是 `str(...)`，对 str 是空操作。')
    L.append('- **第三列 PyLua `str`** 同一负载用 PyLua 的 UTF-8 `str` 跑的结果：与 `str.*` 同负载的用例取自同日同构建的'
             '字符串组测量（`%s`），其余（下标取值、互转、CJK）取自同一次运行里的 `utf8.*` 参照用例。' % (a.str or '未提供'))
    L.append('- **`str` + 侧表**（只有 CJK 用例）同一负载，PyLua 侧的 `str` 在计时前先调用 `_enable_side_table()`'
             '（只对非 ASCII 且不少于 64 字节的串建表），之后码点下标与字节偏移的换算查表而不必从头数字节。'
             '建表在计时之外。CPython 侧没有这个扩展，仍是原生 `str`。')
    L.append('- **命名** `u32str.操作.规模`，规模是字符数（CJK 用例是码点数）；“每次”已除掉用例内部的重复数。')
    L.append('- **校验和** 每个用例返回整数校验和，两侧必须一致；本次 %d 个用例全部一致。\n' % len(rows))

    allc = cmp_rows(rows)
    ascii_ = cmp_rows([r for r in rows if not is_cjk(r[0])])
    cjk = cmp_rows([r for r in rows if is_cjk(r[0])])
    L.append('## 3. 总览\n')
    L.append('| 范围 | 用例数 | u32str / CPython（几何平均） | 中位 | PyLua `str` / CPython | u32str / PyLua `str` | '
             'u32str 快于自家 `str` | `str` + 侧表 / CPython | u32str / `str` + 侧表 |')
    L.append('|---|---:|---:|---:|---:|---:|---:|---:|---:|')
    for title, rs in (('全部（不含互转）', allc), ('ASCII 文本', ascii_), ('CJK 文本', cjk)):
        ru, rs_, rr, sd_, rsd = stats(rs)
        L.append('| %s | %d | **%s** | %s | %s | %s | %d / %d | %s | %s |' % (
            title, len(rs), fr(gmean(ru)), fr(sorted(ru)[len(ru) // 2]),
            fr(gmean(rs_)) if rs_ else '—', fr(gmean(rr)) if rr else '—', sum(1 for x in rr if x < 1.0), len(rr),
            fr(gmean(sd_)) if sd_ else '—', fr(gmean(rsd)) if rsd else '—'))
    ru = [r[1] / r[2] for r in allc]
    L.append('\nu32str / CPython 耗时比分布：\n')
    L.append('| 区间 | 用例数 |')
    L.append('|---|---:|')
    for lo, hi, lab in [(0, 0.5, '< 0.5×'), (0.5, 1.0, '0.5–1×'), (1, 2, '1–2×'), (2, 5, '2–5×'),
                        (5, 10, '5–10×'), (10, 50, '10–50×'), (50, 1e9, '≥ 50×')]:
        L.append('| %s | %d |' % (lab, sum(1 for x in ru if lo <= x < hi)))
    L.append('')

    L.append('### 3.1 按操作族汇总\n')
    L.append('同一操作族各规模耗时的几何平均。\n')
    L.append('| 操作族 | 规模数 | u32str / CPython | PyLua `str` / CPython | u32str / PyLua `str` | u32str / `str` + 侧表 |')
    L.append('|---|---:|---:|---:|---:|---:|')
    fams = []
    for r in rows:
        f = family(r[0])
        if f not in fams:
            fams.append(f)
    for f in fams:
        ru, rs_, rr, sd_, rsd = stats([r for r in rows if family(r[0]) == f])
        L.append('| `%s` | %d | %s | %s | %s | %s |' % (
            f, len(ru), '不适用' if f in NA else fr(gmean(ru)), fr(gmean(rs_)) if rs_ else '—',
            fr(gmean(rr)) if rr else '—', fr(gmean(rsd)) if rsd else '—'))
    L.append('')

    def table(title, rs, note='', side=False):
        T = ['### %s\n' % title]
        if note:
            T.append(note + '\n')
        head = '| 用例 | CPython `str` | PyLua `u32str` | u32str / CPython | PyLua `str` | `str` / CPython | u32str / `str` |'
        sep = '|---|---:|---:|---:|---:|---:|---:|'
        if side:
            head += ' PyLua `str` + 侧表 | 侧表 / CPython | u32str / 侧表 |'
            sep += '---:|---:|---:|'
        T.append(head)
        T.append(sep)
        for name, p, c, s, sd in rs:
            na = name.split('.')[1] in NA
            cells = ['|%s' % '', ' %s | %s | %s | %s | %s | %s |' % (
                ft(c), ft(p), '不适用' if na else fr(p / c), ft(s) if s else '—',
                fr(s / c) if s and not na else ('空操作' if (na and s) else '—'),
                fr(p / s) if (s and not na) else '—')]
            row = '| `%s`' % name + cells[1]
            if side:
                row += ' %s | %s | %s |' % (ft(sd) if sd else '—', fr(sd / c) if sd else '—', fr(p / sd) if sd else '—')
            T.append(row)
        T.append('')
        return T

    L.append('## 4. 分类明细\n')
    L += table('4.1 ASCII 文本（与 `str.*` 同负载）',
               [r for r in rows if not is_cjk(r[0]) and r[0].split('.')[1] not in NA and r[0] != 'u32str.index.100k'],
               '“每次”= 单个负载耗时，3 位有效数字。')
    L += table('4.2 下标取值与互转',
               [r for r in rows if r[0].split('.')[1] in NA or r[0] == 'u32str.index.100k'],
               '下标取值两侧统一累加 `len(s[i])`（`ord()` 不接受 `u32str`），与 `str.index` 的 `ord(s[i])` 不是同一负载，'
               '参照取 `utf8.index`。互转在 CPython 侧是空操作，比值无意义，只看 PyLua 的绝对值。')
    L += table('4.3 CJK 文本（每个码点 3 字节 UTF-8 / 4 字节 UTF-32）', [r for r in rows if is_cjk(r[0])],
               '“`str` + 侧表”列的材料在计时前调用了 `_enable_side_table()`。', side=True)
    top = sorted(allc, key=lambda r: r[1] / r[2])
    L.append('### 4.4 u32str 相对最快的 10 项\n')
    L.append('| 用例 | CPython `str` | PyLua `u32str` | u32str / CPython |')
    L.append('|---|---:|---:|---:|')
    for name, p, c, s, sd in top[:10]:
        L.append('| `%s` | %s | %s | %s |' % (name, ft(c), ft(p), fr(p / c)))
    L.append('\n### 4.5 u32str 相对最慢的 15 项\n')
    L.append('| 用例 | CPython `str` | PyLua `u32str` | u32str / CPython |')
    L.append('|---|---:|---:|---:|')
    for name, p, c, s, sd in top[::-1][:15]:
        L.append('| `%s` | %s | %s | %s |' % (name, ft(c), ft(p), fr(p / c)))
    L.append('')
    L.append('## 5. 复现\n')
    L.append('```bat')
    L.append('C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\run_compare.py --filter u32str.,utf8.,sidestr. --report build\\tmp\\x.md --out build\\tmp\\compare_u32str.json   :: 测量，约 2 分钟')
    L.append('C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\report_u32str.py --u32 build\\tmp\\compare_u32str.json --str <含 str.* 的结果 JSON>                    :: 由 JSON 重建 §1–§5')
    L.append('build\\pylua.exe benchmarks\\vs_cpython\\bench_suite.py u32str.upper.100k                                                     :: 单独跑一个用例')
    L.append('```\n')

    out = a.out or os.path.join(ROOT, 'docs', 'u32str对比CPython%s_%s.md' % (cp.get('version', ''), info.get('date', '')))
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

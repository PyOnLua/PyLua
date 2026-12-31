# -*- coding: utf-8 -*-
# run_compare — 编排 PyOnLua vs CPython 3.15 性能对比并生成报告（由 CPython 运行）。
#
# 用法（在仓库任意位置执行；用参与对比的那个 CPython 解释器运行本脚本）：
#   C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\run_compare.py             正式：2 轮、每用例 3 次取最小，出报告
#   C:\\Python\\Python315\\python.exe -B benchmarks\\vs_cpython\\run_compare.py --smoke     冒烟：快速跑一遍，只报失败与校验和不一致
#   ... --filter str --rounds 1 --no-report        只跑名字含 str 的用例
#
# 做法：每个用例在两侧运行时各起一个独立进程（互不污染 GC / 堆状态），进程内校准迭代次数后计
# 时；两侧交错执行，共 rounds 轮，取各侧最小值。RESULT 行带校验和，两侧不一致会在报告里列出。
import argparse
import json
import math
import os
import platform
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
PYLUA = os.path.join(ROOT, 'build', 'pylua.exe' if os.name == 'nt' else 'pylua')
RUNTIMES = [('pylua', [PYLUA]), ('cpython', [sys.executable, '-B'])]
GROUP_ORDER = ['数值', '字符串', '正则', 'bytes', 'list', 'tuple', 'dict', 'set', '迭代器与生成器',
               '函数调用', '类与对象', '变量访问', '控制流与异常', 'collections', 'heapq/bisect',
               'array/struct', 'datetime', 'decimal', 'hashlib', 'base64', 'zlib', 'random', 'statistics',
               'csv/copy/io', 'JSON', '序列化', '文件IO', 'functools', 'operator', 'string', 'textwrap',
               'difflib', 'urllib.parse', 'ipaddress', 'fnmatch', 'shlex', 'configparser', 'tomllib',
               'hmac', 'binascii', 'uuid', 'gzip', 'pathlib/posixpath', 'pprint', 'colorsys', 'quopri',
               'email', 'html', 'math', 'sqlite3', 'utf8字符串比较', '多线程']
THREAD_GROUP = '多线程'


def is_thread_case(name, group=''):
    """线程用例只做 PyLua 自身纵向比较，不与 CPython 横向比较。"""
    return group == THREAD_GROUP or name.startswith('thread.')


def run(cmd, env=None, timeout=300, cwd=HERE):
    p = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)
    return p.returncode, p.stdout.decode('utf-8', 'replace'), p.stderr.decode('utf-8', 'replace')


def list_cases():
    _, out, _ = run([sys.executable, '-B', 'bench_suite.py', '--list'])
    cases = []
    for line in out.splitlines():
        parts = line.split('\t')
        if len(parts) == 2:
            cases.append((parts[0], parts[1]))
    return cases


def run_case(cmd, name, group, env, timeout):
    rec = {'name': name, 'group': group}
    t0 = time.time()
    try:
        rc, out, err = run(cmd + ['bench_suite.py', name], env, timeout)
    except subprocess.TimeoutExpired:
        return dict(rec, kind='crash', msg='timeout after %ss' % timeout, wall=timeout)
    rec['wall'] = time.time() - t0
    rec['rc'] = rc
    for line in out.splitlines():
        parts = line.split('\t')
        if parts[0] == 'RESULT' and len(parts) >= 9:
            rec.update(kind='ok', group=parts[2], inner=int(parts[3]), iters=int(parts[4]), ns=float(parts[5]),
                       chk=parts[6], spread=float(parts[8]) / max(float(parts[7]), 1e-9))
        elif parts[0] == 'ERROR':
            rec.update(kind='error', msg='\t'.join(parts[2:]))
        elif parts[0] == 'SKIP':
            rec.update(kind='skip', msg='\t'.join(parts[2:]))
    if 'kind' not in rec:
        tail = (err.strip() or out.strip()).splitlines() or ['no output']
        rec.update(kind='crash', msg='rc=%s %s' % (rc, tail[-1][:200]))
    return rec


def env_for(a, tmpdir):
    env = dict(os.environ)
    env['BENCH_TARGET'] = str(a.target)
    env['BENCH_REPS'] = str(a.reps)
    env['BENCH_TMPDIR'] = tmpdir
    env.pop('PYTHON_JIT', None)
    return env


# ---------------- 环境信息 ----------------

def cpu_name():
    try:
        import winreg
        k = winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r'HARDWARE\DESCRIPTION\System\CentralProcessor\0')
        return winreg.QueryValueEx(k, 'ProcessorNameString')[0].strip()
    except Exception:
        pass
    try:
        with open('/proc/cpuinfo', encoding='utf-8', errors='replace') as f:
            for line in f:
                if line.startswith('model name'):
                    return line.split(':', 1)[1].strip()
    except Exception:
        pass
    return platform.processor() or platform.machine() or 'unknown'


def cpython_info():
    code = ('import sys, json; j = getattr(sys, "_jit", None); '
            'print(json.dumps({"version": sys.version.split()[0], "bits": 64 if sys.maxsize > 2**32 else 32, '
            '"gil": sys._is_gil_enabled() if hasattr(sys, "_is_gil_enabled") else None, '
            '"jit_available": bool(j is not None and j.is_available()), '
            '"jit_enabled": bool(j is not None and j.is_enabled())}))')
    try:
        _, out, _ = run([sys.executable, '-B', '-c', code])
        return json.loads(out.strip().splitlines()[-1])
    except Exception:
        return {'version': platform.python_version(), 'gil': None, 'jit_available': None, 'jit_enabled': None}


def pylua_info():
    info = {}
    try:
        _, out, _ = run([PYLUA, '--version'])
        for line in out.splitlines():
            if ':' in line:
                k, v = line.split(':', 1)
                info[k.strip().lower().replace(' ', '_')] = v.strip()
            elif line.strip():
                info['version'] = line.split()[-1]
    except Exception:
        pass
    return info


# ---------------- 汇总与报告 ----------------

def fmt_time(us):
    if us >= 1000:
        return '%.2f ms' % (us / 1000.0)
    if us >= 1:
        return '%.2f µs' % us
    return '%.0f ns' % (us * 1000.0)


def fmt_ratio(r):
    if r >= 100:
        return '%.0f×' % r
    if r >= 10:
        return '%.1f×' % r
    return '%.2f×' % r


def gmean(vals):
    return math.exp(sum(math.log(v) for v in vals) / len(vals)) if vals else float('nan')


def best(recs):
    """一个运行时在一个用例上的最终记录：ok 里取最小 ns；没有 ok 取第一条非 ok。"""
    oks = [r for r in recs if r['kind'] == 'ok']
    if oks:
        return min(oks, key=lambda r: r['ns'])
    return recs[0]


def load_json(path):
    try:
        with open(path, encoding='utf-8') as f:
            return json.load(f)
    except Exception:
        return None


def resolve_baseline(a, out_path=''):
    """线程用例的 PyLua 纵向基线：--baseline 显式路径 / 'none' 关闭 / 缺省取 build/tmp 最新一份 JSON。"""
    val = (getattr(a, 'baseline', '') or '').strip()
    if val.lower() == 'none':
        return '', None
    if val:
        path = val if os.path.isabs(val) else os.path.join(ROOT, val)
        data = load_json(path)
        return path, data['res'] if data and 'res' in data else None
    base_dir = os.path.join(ROOT, 'build', 'tmp')
    if not os.path.isdir(base_dir):
        return '', None
    skip = set()
    # 注意：resolve_baseline 在测量/写盘之前调用；out_path 若已存在正是上一次运行的结果，应作为基线候选，
    # 不能因为与本次输出同名而跳过（否则同日第二次运行只剩更旧基线）。仅 --from-json 时跳过自身。
    if getattr(a, 'from_json', ''):
        skip.add(os.path.abspath(a.from_json))
    cands = []
    for fn in os.listdir(base_dir):
        if fn.startswith('compare_') and fn.endswith('.json'):
            p = os.path.join(base_dir, fn)
            if os.path.abspath(p) not in skip:
                cands.append(p)
    cands.sort(key=lambda p: os.path.getmtime(p), reverse=True)
    for p in cands:
        data = load_json(p)
        if not (data and isinstance(data.get('res'), dict)):
            continue
        pyl = data['res'].get('pylua') or {}
        if any(k.startswith('thread.') for k in pyl):
            return p, data['res']
    return '', None


def summarize(res, names, base_res=None):
    rows = []
    for name in names:
        p = best(res['pylua'].get(name) or [dict(kind='missing', msg='not run')])
        c_recs = res.get('cpython', {}).get(name)
        c = best(c_recs) if c_recs else dict(kind='n/a', msg='线程用例不与 CPython 比较')
        row = dict(name=name, p=p, c=c)
        grp = p.get('group') or c.get('group')
        if is_thread_case(name, grp):
            row['self_only'] = True
            if base_res:
                br = base_res.get('pylua', {}).get(name)
                if br:
                    prev = best(br)
                    row['prev'] = prev
                    if p['kind'] == 'ok' and prev['kind'] == 'ok':
                        row['self_ratio'] = ((p['ns'] / p['inner']) /
                                             (prev['ns'] / prev['inner']))
        else:
            if p['kind'] == 'ok' and c['kind'] == 'ok':
                row['ratio'] = (p['ns'] / p['inner']) / (c['ns'] / c['inner'])
                row['mismatch'] = p['chk'] != c['chk']
        rows.append(row)
    return rows


def group_table(L, title, rows, groups):
    L.append('### %s\n' % title)
    L.append('| 分组 | 用例数 | 几何平均耗时比 | 中位耗时比 | PyLua 更快 | 慢 1–10× | 慢 ≥10× | 不可比 |')
    L.append('|---|---:|---:|---:|---:|---:|---:|---:|')
    for g in groups:
        rs = [r for r in rows if r.get('group') == g]
        cmp_ = [r for r in rs if 'ratio' in r]
        ratios = sorted(r['ratio'] for r in cmp_)
        med = ratios[len(ratios) // 2] if ratios else float('nan')
        L.append('| %s | %d | %s | %s | %d | %d | %d | %d |' % (
            g, len(rs), fmt_ratio(gmean([r['ratio'] for r in cmp_])) if cmp_ else '—',
            fmt_ratio(med) if ratios else '—',
            sum(1 for r in cmp_ if r['ratio'] < 1.0),
            sum(1 for r in cmp_ if 1.0 <= r['ratio'] < 10.0), sum(1 for r in cmp_ if r['ratio'] >= 10.0),
            len(rs) - len(cmp_)))
    return L


def build_report(a, names, res, info, base_res=None, base_path=''):
    rows = summarize(res, names, base_res)
    for r in rows:   # 用例所属分组：优先取任一侧 RESULT 里带的分组
        r['group'] = r['p'].get('group') or r['c'].get('group')
    groups = [g for g in GROUP_ORDER if g != THREAD_GROUP and any(r['group'] == g for r in rows)]
    groups += sorted(set(r['group'] for r in rows
                         if r['group'] and r['group'] != THREAD_GROUP and r['group'] not in groups))
    cmp_ = [r for r in rows if 'ratio' in r]
    thread_rows = [r for r in rows if r.get('self_only')]
    ratios = sorted(r['ratio'] for r in cmp_)
    cp, pl = info['cpython'], info['pylua']

    L = []
    L.append('# PyOnLua 与 CPython %s 性能对比报告（%s）\n' % (cp.get('version', '3.15'), info['date']))
    L.append('> §1–§7 由 `benchmarks/vs_cpython/run_compare.py` 生成，§8 为人工撰写的结论。'
             '耗时比 = t(PyOnLua) / t(CPython)，**大于 1 表示 PyOnLua 更慢**；相对速度 = 1 / 耗时比。\n')

    L.append('## 1. 环境\n')
    L.append('| 项 | 值 |')
    L.append('|---|---|')
    L.append('| 机器 | %s，%s 逻辑核 |' % (info['cpu'], info['cpus']))
    L.append('| 操作系统 | %s |' % info['os'])
    L.append('| CPython | %s（GIL 版=%s；JIT 可用=%s、启用=%s；解释器=`%s`） |' % (
        cp.get('version'), cp.get('gil'), cp.get('jit_available'), cp.get('jit_enabled'), sys.executable))
    L.append('| PyLua | %s（VM %s / ABI %s）；构建档位 %s；`%s` |' % (
        pl.get('version'), pl.get('vm_version'), pl.get('abi_version'), a.build,
        os.path.relpath(PYLUA, ROOT).replace(os.sep, '/')))
    L.append('| 计时 | `%s`；每用例两侧各起独立进程；进程内校准到约 %d ms 一轮、每轮计 %d 次取最小；'
             '两侧交错共 %d 轮，再取最小 |' % (a.clock, int(a.target * 1000), a.reps, a.rounds))
    L.append('| 用例数 | %d（与 CPython 可比的 %d 个；线程用例 %d 个只做 PyLua 纵向比较，见 §5） |\n' % (
        len(rows), len(cmp_), len(thread_rows)))

    L.append('## 2. 口径\n')
    L.append('- **命名** `类别.操作.规模`：规模是元素数 / 字符数 / 字节数，或“每次调用的迭代次数”'
             '（如 `int.add.100k` = 10 万次加法）。表里的“每次”已除掉用例内部的重复数，即单个负载的时间。')
    L.append('- **校验和** 每个用例返回整数校验和，两侧必须一致；不一致或出错的用例列在 §6，不参与汇总。')
    L.append('- **序列化** PyOnLua 用内建 `serialize`（v4 二进制），CPython 用 `pickle`（默认协议）；'
             'JSON 两侧都是 `json.dumps/loads`，其中 dumps 显式传同一组分隔符 `(\', \', \': \')`'
             '（CPython 的默认值；PyOnLua 的默认值是紧凑的 `(\',\', \':\')`，不指定则两边输出字节数不同、负载不可比）。')
    L.append('- **线程** 模型不同（PyOnLua 每线程一个独立 VM、数据必须拷贝或走共享区；CPython 共享内存 + GIL），'
             '与 CPython 横向比较意义不大：线程用例**只在 PyLua 侧运行**，并与上一份基线 JSON 中的 PyLua 结果做纵向比较（见 §5）；'
             'CPython 侧不运行线程用例。用例包括：')
    L.append('  - `thread.spawn_join.*`（批量：先起 N 个再逐个 join）/ `spawn_join_seq.*`（顺序：起一个、join 一个）/'
             '`spawn_join_args.*`（带参数与返回值）：线程创建 + 回收的成本。')
    L.append('  - `thread.cpu_parallel.k`：起 k 个线程各算 10 万次迭代再全部 join（含起线程开销）；'
             '`thread.cpu_pool.k`：k 个预启动 worker 就绪后同时开跑，只计并行计算段。')
    L.append('  - `thread.channel_copy.*`：线程间**拷贝**传值（PyOnLua `threads.channel`，沿用序列化通道）。')
    L.append('  - `thread.result_copy.*`：spawn 传参 + join 取回大对象（PyOnLua `threads.join` 返回值拷贝；含起线程）。')
    L.append('  - `thread.sharedq_enq_*` / `sharedq_deq_*`：共享队列纯入队 / 纯出队（不跨线程等待），即数据拷贝成本；'
             '`sharedq_bytes_*`：有界（容量 64）生产者→消费者端到端；`sharedq_nowait_bytes_*`：容量充足、生产者不阻塞。')
    L.append('  - `thread.shared_array_*`：10 万个 int64 的共享数组，k 个线程各处理自己那段，只计计算段。')
    L.append('  - `thread.pingpong.100`：主线程 ↔ 子线程 100 次往返（每条消息的延迟）。\n')

    L.append('## 3. 总览\n')
    L.append('| 统计 | 值 |')
    L.append('|---|---|')
    L.append('| 可比较用例（与 CPython） | %d |' % len(cmp_))
    L.append('| 线程用例（只做 PyLua 纵向比较） | %d |' % len(thread_rows))
    L.append('| 几何平均耗时比（PyOnLua / CPython） | **%s**（相对速度 %.0f%%） |' % (
        fmt_ratio(gmean([r['ratio'] for r in cmp_])), 100.0 / gmean([r['ratio'] for r in cmp_])))
    L.append('| 中位耗时比 | %s |' % (fmt_ratio(ratios[len(ratios) // 2]) if ratios else '—'))
    L.append('| PyLua 更快（<1×） | %d |' % sum(1 for x in ratios if x < 1.0))
    L.append('| 持平（1–1.5×） | %d |' % sum(1 for x in ratios if 1.0 <= x < 1.5))
    L.append('| 慢（1.5–10×） | %d |' % sum(1 for x in ratios if 1.5 <= x < 10.0))
    L.append('| 很慢（≥10×） | %d |' % sum(1 for x in ratios if x >= 10.0))
    L.append('| PyLua 最快项 / 最慢项 | 见下 |\n')
    L.append('耗时比分布：\n')
    L.append('| 区间 | 用例数 |')
    L.append('|---|---:|')
    for lo, hi, lab in [(0, 0.5, '< 0.5×'), (0.5, 1.0, '0.5–1×'), (1, 2, '1–2×'), (2, 5, '2–5×'),
                        (5, 10, '5–10×'), (10, 50, '10–50×'), (50, 1e9, '≥ 50×')]:
        L.append('| %s | %d |' % (lab, sum(1 for x in ratios if lo <= x < hi)))
    L.append('')
    group_table(L, '3.1 按分组汇总', rows, groups)
    L.append('')
    top = sorted(cmp_, key=lambda r: r['ratio'])[:10]
    bot = sorted(cmp_, key=lambda r: -r['ratio'])[:15]
    L.append('### 3.2 PyLua 相对最快的 10 项\n')
    L.append('| 用例 | CPython | PyLua | 耗时比 |')
    L.append('|---|---:|---:|---:|')
    for r in top:
        L.append('| `%s` | %s | %s | %s |' % (r['name'], fmt_time(r['c']['ns'] / r['c']['inner'] / 1000.0),
                                           fmt_time(r['p']['ns'] / r['p']['inner'] / 1000.0), fmt_ratio(r['ratio'])))
    L.append('\n### 3.3 PyLua 相对最慢的 15 项\n')
    L.append('| 用例 | CPython | PyLua | 耗时比 |')
    L.append('|---|---:|---:|---:|')
    for r in bot:
        L.append('| `%s` | %s | %s | %s |' % (r['name'], fmt_time(r['c']['ns'] / r['c']['inner'] / 1000.0),
                                           fmt_time(r['p']['ns'] / r['p']['inner'] / 1000.0), fmt_ratio(r['ratio'])))
    L.append('')

    L.append('## 4. 分类明细\n')
    L.append('“每次”= 单个负载耗时（总耗时 / 用例内重复数），3 位有效数字；`—` 表示该侧不支持或未通过。'
             '多线程用例见 §5。\n')
    for g in groups:
        if g == '多线程':
            continue        # 线程用例单独在 §5 列表
        rs = [r for r in rows if r['group'] == g]
        L.append('### 4.%d %s（%d 项）\n' % (groups.index(g) + 1, g, len(rs)))
        L.append('| 用例 | CPython 每次 | PyLua 每次 | 耗时比 | PyLua 相对速度 |')
        L.append('|---|---:|---:|---:|---:|')
        for r in rs:
            if 'ratio' in r:
                L.append('| `%s` | %s | %s | %s | %.0f%% |' % (
                    r['name'], fmt_time(r['c']['ns'] / r['c']['inner'] / 1000.0),
                    fmt_time(r['p']['ns'] / r['p']['inner'] / 1000.0), fmt_ratio(r['ratio']),
                    100.0 / r['ratio']))
            else:
                L.append('| `%s` | %s | %s | — | — |' % (
                    r['name'],
                    fmt_time(r['c']['ns'] / r['c']['inner'] / 1000.0) if r['c']['kind'] == 'ok' else '—',
                    fmt_time(r['p']['ns'] / r['p']['inner'] / 1000.0) if r['p']['kind'] == 'ok' else '—'))
        L.append('')

    L.append('## 5. 线程（PyLua 纵向比较）\n')
    L.append('线程模型不同（PyOnLua 每线程独立 VM，跨线程必须经 channel 序列化拷贝或 thread_shared 共享区；'
             'CPython 共享内存 + GIL），两侧横向比值意义不大。按约定，**线程用例不与 CPython 比较**，'
             '只在 PyLua 自身与上一份基线 JSON 之间做纵向对照；基线：%s。\n' % (
                 ('`%s`' % base_path) if base_res else '无（本次没有可用的 PyLua 基线 JSON）'))
    L.append('| 用例 | PyLua 前次 | PyLua 本次 | 本次/前次 |')
    L.append('|---|---:|---:|---:|')
    for r in thread_rows:
        p = r['p']
        prev = r.get('prev')
        cur_s = fmt_time(p['ns'] / p['inner'] / 1000.0) if p['kind'] == 'ok' else ('—（%s）' % p['kind'])
        prev_s = fmt_time(prev['ns'] / prev['inner'] / 1000.0) if prev and prev['kind'] == 'ok' else '—'
        chg = fmt_ratio(r['self_ratio']) if 'self_ratio' in r else '—'
        L.append('| `%s` | %s | %s | %s |' % (r['name'], prev_s, cur_s, chg))
    L.append('')

    bad = [r for r in rows if (not r.get('self_only') and (r.get('mismatch') or 'ratio' not in r))
           or (r.get('self_only') and r['p']['kind'] != 'ok')]
    L.append('## 6. 校验和不一致 / 未通过 / 不支持的用例（%d）\n' % len(bad))
    L.append('| 用例 | 状态 | 说明 |')
    L.append('|---|---|---|')
    for r in bad:
        if r.get('mismatch'):
            L.append('| `%s` | 校验和不一致 | CPython=%s PyLua=%s |' % (r['name'], r['c']['chk'], r['p']['chk']))
        elif r.get('self_only'):
            L.append('| `%s` | 未通过 | PyLua: %s %s |' % (
                r['name'], r['p']['kind'], r['p'].get('msg', '')))
        else:
            why = []
            for side, k in (('CPython', 'c'), ('PyLua', 'p')):
                if r[k]['kind'] != 'ok':
                    why.append('%s: %s %s' % (side, r[k]['kind'], r[k].get('msg', '')))
            L.append('| `%s` | 不可比 | %s |' % (r['name'], '；'.join(why)))
    L.append('')
    L.append('## 7. 复现\n')
    py = sys.executable
    pl = os.path.relpath(PYLUA, ROOT).replace(os.sep, '/')
    L.append('```bash')
    L.append('%s -B benchmarks/vs_cpython/run_compare.py --rounds 2 --reps 3 --target 0.04   # 全量测量（%d 个用例），出报告' % (py, len(rows)))
    L.append('%s -B benchmarks/vs_cpython/run_compare.py --smoke                               # 冒烟：快速跑一遍，只报失败' % py)
    L.append('%s -B benchmarks/vs_cpython/run_compare.py --filter str --rounds 1 --no-report    # 只跑一部分' % py)
    L.append('%s -B benchmarks/vs_cpython/run_compare.py --baseline none                       # 线程用例不与基线比较（--baseline <json> 指定基线，缺省取 build/tmp 最新）' % py)
    L.append('%s -B benchmarks/vs_cpython/run_compare.py --from-json build/tmp/compare_2026-12-21.json   # 不重测，用已落盘的结果 JSON 重建 §1–§7（JSON 默认落在 build/tmp，未入库）' % py)
    L.append('%s benchmarks/vs_cpython/bench_suite.py list.append.10k                         # 单独跑一个用例' % pl)
    L.append('```')
    L.append('')
    L.append('套件在 `benchmarks/vs_cpython/`：`bench_cases_core.py`（内置类型与语言特性）、`bench_cases_lib.py`'
             '（标准库 / 序列化 / 文件 IO / 线程）、`bench_cases_modules.py`（functools/operator/string/textwrap/'
             'difflib/urllib.parse/ipaddress/fnmatch/shlex/configparser/tomllib/hmac/binascii/uuid/gzip/'
             'pathlib/pprint/colorsys/quopri/email/html/math）、`bench_cases_utf8.py`（UTF-8 字符串，CJK 用例先开侧表）'
             '定义用例，`bench_kit.py`（注册、数据、运行时适配）、'
             '`bench_workers.py`（线程 worker）、`bench_suite.py`（两侧通用的计时 harness）、`run_compare.py`（编排与报告）。'
             '同一份源码在两个运行时上运行，差异只在适配层。\n')
    return '\n'.join(L)


def report_path(a, info):
    return a.report or os.path.join(ROOT, 'docs', '性能对比_CPython%s_%s.md' % (info['cpython'].get('version', ''), info['date']))


def write_report(a, names, res, info, base_res=None, base_path=''):
    path = report_path(a, info)
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(build_report(a, names, res, info, base_res, base_path))
    print('report written: %s' % path)


def main():
    ap = argparse.ArgumentParser(description='PyOnLua vs CPython 性能对比编排器')
    ap.add_argument('--rounds', type=int, default=2, help='两侧交错执行的总轮数（默认 2）')
    ap.add_argument('--reps', type=int, default=3, help='进程内每用例计时次数，取最小（默认 3）')
    ap.add_argument('--target', type=float, default=0.05, help='进程内单轮计时目标秒（默认 0.05）')
    ap.add_argument('--filter', default='', help='只跑名字含该子串的用例（多个用逗号分隔，任一命中即可）')
    ap.add_argument('--timeout', type=float, default=300)
    ap.add_argument('--smoke', action='store_true', help='冒烟：1 轮、每用例 1 次、目标 10ms，不出报告')
    ap.add_argument('--no-report', action='store_true')
    ap.add_argument('--report', default='', help='报告路径（默认 docs/性能对比_CPython<版本>_<日期>.md）')
    ap.add_argument('--clock', default='time.monotonic')
    ap.add_argument('--build', default='release（-O2，mimalloc 默认开）',
                    help='报告里注明的 PyLua 构建档位（按实际构建填写）')
    ap.add_argument('--out', default='', help='原始结果 JSON 落盘路径（默认 build/tmp/compare_<日期>.json）')
    ap.add_argument('--baseline', default='',
                    help="线程用例的 PyLua 纵向基线 JSON；缺省自动取 build/tmp 最新 compare_*.json，'none' 关闭")
    ap.add_argument('--from-json', default='', help='不测量，直接用已有 JSON 重建报告')
    a = ap.parse_args()
    if a.from_json:
        with open(a.from_json, encoding='utf-8') as f:
            data = json.load(f)
        for k in ('rounds', 'reps', 'target', 'clock', 'build'):
            if k in data.get('args', {}):
                setattr(a, k, data['args'][k])
        a.baseline = data.get('args', {}).get('baseline', '')
        base_path, base_res = resolve_baseline(a)
        write_report(a, data['names'], data['res'], data['info'], base_res, base_path)
        return 0
    if a.smoke:
        a.rounds, a.reps, a.target = 1, 1, 0.01
        a.no_report = True
    out_planned = a.out or os.path.join(ROOT, 'build', 'tmp', 'compare_%s.json' % time.strftime('%Y-%m-%d'))
    base_path, base_res = resolve_baseline(a, out_planned)

    cases = list_cases()
    group_of = dict(cases)
    filters = [f for f in a.filter.split(',') if f]
    names = [n for n, g in cases if not filters or any(f in n for f in filters)]
    if not names:
        print('no cases matched', file=sys.stderr)
        return 2
    tmpdir = os.path.abspath(os.path.join(os.environ.get('TEMP') or os.environ.get('TMP') or '/tmp', 'pylua_bench'))
    shutil.rmtree(tmpdir, ignore_errors=True)
    os.makedirs(tmpdir, exist_ok=True)
    env = env_for(a, tmpdir)

    info = {'date': time.strftime('%Y-%m-%d'), 'cpu': cpu_name(), 'cpus': os.cpu_count(),
            'os': '%s %s' % (platform.system(), platform.version()),
            'cpython': cpython_info(), 'pylua': pylua_info()}
    print('cpu=%s x%s | cpython=%s gil=%s jit=%s | pylua=%s | cases=%d rounds=%d reps=%d target=%s | baseline=%s' % (
        info['cpu'], info['cpus'], info['cpython'].get('version'), info['cpython'].get('gil'),
        info['cpython'].get('jit_enabled'), info['pylua'].get('version'), len(names), a.rounds, a.reps, a.target,
        base_path or 'none'))

    res = {rt: {} for rt, _ in RUNTIMES}
    t_all = time.time()
    for rnd in range(a.rounds):
        order = RUNTIMES if rnd % 2 == 0 else RUNTIMES[::-1]
        for i, name in enumerate(names):
            line = ['[r%d %d/%d] %-40s' % (rnd + 1, i + 1, len(names), name)]
            for rt, cmd in order:
                if rt == 'cpython' and is_thread_case(name, group_of[name]):
                    continue        # 线程用例只跑 PyLua（纵向对比自身基线）
                rec = run_case(cmd, name, group_of[name], env, a.timeout)
                res[rt].setdefault(name, []).append(rec)
                line.append('%s=%s%s' % (rt, ('%.3gus' % (rec['ns'] / rec['inner'] / 1000.0)) if rec['kind'] == 'ok'
                                         else rec['kind'].upper(), '!' if rec['kind'] == 'ok' and rec['spread'] > 1.5 else ''))
            print(' '.join(line), flush=True)
    shutil.rmtree(tmpdir, ignore_errors=True)

    rows = summarize(res, names, base_res)
    for r in rows:
        r['group'] = r['p'].get('group') or r['c'].get('group')
    bad = [r for r in rows if (not r.get('self_only') and (r.get('mismatch') or 'ratio' not in r))
           or (r.get('self_only') and r['p']['kind'] != 'ok')]
    ratios = [r['ratio'] for r in rows if 'ratio' in r]
    n_thread = sum(1 for r in rows if r.get('self_only'))
    print('\ndone in %.0fs: %d comparable with cpython, geometric mean ratio (pylua/cpython) = %s, %d faster, '
          '%d thread self-only, %d problem cases' % (
              time.time() - t_all, len(ratios), fmt_ratio(gmean(ratios)), sum(1 for x in ratios if x < 1.0),
              n_thread, len(bad)))
    for r in bad:
        if r.get('mismatch'):
            print('  MISMATCH %s cpython=%s pylua=%s' % (r['name'], r['c']['chk'], r['p']['chk']))
        elif r.get('self_only'):
            print('  BAD      %s pylua=%s%s' % (
                r['name'], r['p']['kind'], ' (' + str(r['p'].get('msg', ''))[:120] + ')' if r['p']['kind'] != 'ok' else ''))
        else:
            print('  BAD      %s cpython=%s%s pylua=%s%s' % (
                r['name'], r['c']['kind'], ' (' + str(r['c'].get('msg', ''))[:120] + ')' if r['c']['kind'] != 'ok' else '',
                r['p']['kind'], ' (' + str(r['p'].get('msg', ''))[:120] + ')' if r['p']['kind'] != 'ok' else ''))
    if not a.no_report:
        out = out_planned
        os.makedirs(os.path.dirname(out), exist_ok=True)
        args = {k: getattr(a, k) for k in ('rounds', 'reps', 'target', 'clock', 'build')}
        args['baseline'] = base_path if base_res else 'none'
        with open(out, 'w', encoding='utf-8') as f:
            json.dump({'info': info, 'names': names, 'res': res, 'args': args}, f, ensure_ascii=False)
        print('results written: %s' % out)
        write_report(a, names, res, info, base_res, base_path)
    return 0


if __name__ == '__main__':
    sys.exit(main())

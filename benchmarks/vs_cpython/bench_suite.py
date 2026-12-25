# -*- coding: utf-8 -*-
# bench_suite — PyOnLua vs CPython 3.15 对比套件的进程内计时 harness（两侧运行时通用）。
#
# 用法：
#   python -B bench_suite.py --list                列出全部用例
#   python -B bench_suite.py <case> [<case> ...]   运行指定用例，每个用例输出一行 RESULT / ERROR
#   pylua bench_suite.py <case>
# 环境变量：BENCH_TARGET（单轮计时目标秒，默认 0.05）、BENCH_REPS（取最小值的轮数，默认 3）。
# 编排、汇总与报告生成见 run_compare.py。
import os
import sys

import bench_kit as K
from bench_kit import CASES, clock
import bench_cases_core
import bench_cases_lib
import bench_cases_modules
import bench_cases_utf8


def _run(fn, k):
    """调用 fn k 次，返回 (墙钟秒, 实测区段秒或 None, 最后一次返回值)。fn 返回 (校验和, 实测秒数) 时
    实测区段逐次累加（线程用例只计线程交互段，排除起线程 / join 的开销）。"""
    t0 = clock()
    r = None
    acc = 0.0
    for _ in range(k):
        r = fn()
        if isinstance(r, tuple):
            acc += r[1]
    wall = clock() - t0
    return wall, (acc if isinstance(r, tuple) else None), r


def measure(fn, target, reps):
    """先按墙钟校准迭代次数（约 target 秒一轮），再计 reps 轮取最小值。返回 (秒/次, 迭代数, 各轮秒, 校验和)。
    计时区段可能远小于墙钟（线程用例），所以迭代数按区段定、再受墙钟预算约束。"""
    _run(fn, 1)
    iters = 1
    while True:
        wall, inner, r = _run(fn, iters)
        if wall >= 0.02 or iters >= 1 << 20:
            break
        iters *= 10
    per = inner / iters if inner is not None else wall / iters
    wall_per = wall / iters
    n = int(target / per) + 1 if per > 0 else iters * 10
    if n < iters:
        n = iters
    if n > iters * 10:
        n = iters * 10
    budget = int(2.0 / wall_per) if wall_per > 0 else n     # 单轮墙钟不超过约 2 秒
    if budget < 1:
        budget = 1  # 单次 fn() 已超 2 秒时仍至少保留 1 次，避免 n=0 后 best/n 除零
    if n > budget:
        n = budget
    if n < 1:
        n = 1
    best = None
    times = []
    for _ in range(reps):
        wall, inner, r = _run(fn, n)
        dt = inner if inner is not None else wall
        times.append(dt)
        if best is None or dt < best:
            best = dt
    return best / n, n, times, r


def main(argv):
    if '--list' in argv:
        # 按 K.CASES 的插入顺序输出（与用例文件里的分组、规模升序一致）
        for name in CASES:
            print('%s\t%s' % (name, CASES[name][0]))
        return 0
    target = float(os.environ.get('BENCH_TARGET', '0.05'))
    reps = int(os.environ.get('BENCH_REPS', '3'))
    names = argv if argv else sorted(CASES)
    rc = 0
    for name in names:
        if name not in CASES:
            print('ERROR\t%s\tunknown case' % name)
            rc = 1
            continue
        group, make, n, inner = CASES[name]
        try:
            fn = make(n, inner) if n is not None else make(inner)
            secs, iters, times, r = measure(fn, target, reps)
            chk = r[0] if isinstance(r, tuple) else r
            # RESULT  用例  分组  inner  iters  纳秒/次(含 inner 遍)  校验和  最快轮秒  最慢轮秒
            print('RESULT\t%s\t%s\t%d\t%d\t%.1f\t%s\t%.5f\t%.5f' % (
                name, group, inner, iters, secs * 1e9, chk, min(times), max(times)))
        except K.Skip as e:
            print('SKIP\t%s\t%s' % (name, e))
        except BaseException as e:
            print('ERROR\t%s\t%s: %s' % (name, type(e).__name__, str(e)[:200]))
            rc = 1
    return rc


sys.exit(main(sys.argv[1:]))

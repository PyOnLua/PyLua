# -*- coding: utf-8 -*-
# u32str 用例：PyLua 的 u32str（UTF-32 码点串）对 CPython 的原生 str。
#
# 负载与 bench_cases_core 的 str.* 一一对应（用例名 u32str.X ↔ str.X），差别只在“串材料”：PyLua 侧把
# 文本预先转成 u32str（转换在计时之外），CPython 侧没有这个类型，u32str 即原生 str。
# utf8.* 是同一负载在两侧都用普通 str 跑的参照（PyLua 的 UTF-8 str 对 CPython），只给 str.* 里没有
# 同负载的用例注册（下标取值、互转、CJK）；其余用例的 UTF-8 str 参照直接取 str.X。
# 约定同 core：make(n, inner, cv) -> fn()；cv 是“串材料”构造器（u32str 或 str），fn 返回两侧一致的校验和。
from bench_kit import S, bind1, u32str, WORDS, txt, cjk, lines

GROUP = 'u32str'
Z1 = chr(0x4E00 + 17)                       # CJK 文本里每 5000 字出现一次
Z2 = chr(0x4E00 + 1234) + chr(0x4E00 + 1235)  # 相邻两字：首次出现在下标 1234


def budget(n, total=100000):
    return total // n if n < total else 1


def sidestr(s):
    """串材料：预先启用码点位置侧表的 str。PyLua 的 _enable_side_table() 只对非 ASCII 且 >= 64 字节的串建表
    （原地置位，建表在计时之外）；CPython 无此扩展，原样返回。"""
    getattr(s, '_enable_side_table', lambda: None)()
    return s


def _both(base, make, sizes, ref=False, inner=None, side=False):
    """u32str.<base>：仅当运行时还有 u32str 类型时注册（PyOnLua 已于 2026-12-22 删除）。
    ref=True 时再注册 utf8.<base>：同一负载两侧都用普通 str；CJK 负载按约定统一先开侧表（cv=sidestr）。
    side=True 时再注册 sidestr.<base>：同一负载，PyLua 侧 str 预先启用码点位置侧表。"""
    if u32str is not None:
        S('u32str.' + base, GROUP, bind1(make, u32str), sizes, inner)
    is_cjk_case = base.startswith('cjk_') or base == 'encode_cjk'
    if ref:
        S('utf8.' + base, GROUP, bind1(make, sidestr if is_cjk_case else str), sizes, inner)
    if side:
        S('sidestr.' + base, GROUP, bind1(make, sidestr), sizes, inner)


def _concat(n, inner, cv):
    def fn():
        acc = 0
        for _ in range(inner):
            s = cv('')
            for i in range(n):
                s += 'x'
            acc += len(s)
        return acc
    return fn


def _join(n, inner, cv):
    parts = [cv(WORDS[i % 26]) for i in range(n)]
    sep = cv(',')
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(sep.join(parts))
        return acc
    return fn


def _repeat(n, inner, cv):
    ab = cv('ab')
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(ab * n)
        return acc
    return fn


def _slice(n, inner, cv):
    s = cv(txt(100000))
    a, b = 50000, 50000 + n
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s[a:b])
        return acc
    return fn


def _index(n, inner, cv):
    # str.index 两侧累加 ord(s[i])；ord() 不接受 u32str，这里两侧统一累加 len(s[i])
    s = cv(txt(1024))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(s[i & 1023])
        return acc
    return fn


def _iter(n, inner, cv):
    s = cv(txt(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for c in s:
                if c == ' ':
                    acc += 1
        return acc
    return fn


def _find(n, inner, cv, hit):
    s = cv(txt(n) + 'zzzz' if hit else txt(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += s.find('zzzz')
        return acc
    return fn


def _count(n, inner, cv):
    s = cv(txt(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += s.count('the')
        return acc
    return fn


def _replace(n, inner, cv):
    s = cv(txt(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.replace('the', 'THE'))
        return acc
    return fn


def _split_space(n, inner, cv):
    s = cv(txt(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.split())
        return acc
    return fn


def _split_sep(n, inner, cv):
    s = cv(','.join([WORDS[i % 26] for i in range(n)]))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.split(','))
        return acc
    return fn


def _splitlines(n, inner, cv):
    s = cv('\n'.join((lines() * 10)[:n]))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.splitlines())
        return acc
    return fn


def _case(n, inner, cv, upper):
    s = cv(txt(n))
    if upper:
        def fn():
            acc = 0
            for _ in range(inner):
                acc += len(s.upper())
            return acc
    else:
        def fn():
            acc = 0
            for _ in range(inner):
                acc += len(s.lower())
            return acc
    return fn


def _translate(n, inner, cv):
    s = cv(txt(n))
    tbl = str.maketrans('abcde', 'xyzuv')
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.translate(tbl))
        return acc
    return fn


def _cmp(n, inner, cv):
    a, b = cv(txt(n)), cv(txt(n))
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += a == b
        return acc
    return fn


def _hash(n, inner, cv):
    ks = [cv(txt(1000)[i:i + n]) for i in range(0, 1000, 71)][:13]
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                h = hash(ks[i % 13])
                acc += 1 if h != -1 else 0
        return acc
    return fn


def _encode(n, inner, cv, is_cjk):
    s = cv(cjk(n) if is_cjk else txt(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.encode('utf-8'))
        return acc
    return fn


def _fmt_pct(n, inner, cv):
    a, f = 'name', 3.14159
    t = cv('%s=%d %.3f')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(t % (a, i, f))
        return acc
    return fn


def _fmt_method(n, inner, cv):
    a, f = 'name', 3.14159
    t = cv('{}={} {:.3f}')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(t.format(a, i, f))
        return acc
    return fn


def _fmt_arg(n, inner, cv):
    # u32str 作格式化实参（模板是普通 str）
    a, f, u = 'name', 3.14159, cv('value')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len('[%s|%r]' % (u, u))
        return acc
    return fn


def _isalpha(n, inner, cv):
    s = cv('abcdefghij')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += s.isalpha()
        return acc
    return fn


def _startswith(n, inner, cv):
    s = cv(txt(1000))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += s.startswith('zzz')
        return acc
    return fn


def _strip(n, inner, cv):
    s = cv('  hello world  ')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(s.strip())
        return acc
    return fn


def _zfill_center(n, inner, cv):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(cv(i).zfill(8)) + len(cv(i).center(11))
        return acc
    return fn


def _in_list(n, inner, cv):
    lst = [cv(w) for w in WORDS[:20]]
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += 'zzz' in lst
        return acc
    return fn


def _cvt_from(n, inner, cv):
    s = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n // 1000 or 1):
                acc += len(cv(s))
        return acc
    return fn


def _cvt_to(n, inner, cv):
    u = cv(txt(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n // 1000 or 1):
                acc += len(str(u))
        return acc
    return fn


def _cjk_index(n, inner, cv):
    s = cv(cjk(1024))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(s[i & 1023])
        return acc
    return fn


def _cjk_slice(n, inner, cv):
    s = cv(cjk(20000))
    a, b = 10000, 10000 + n
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s[a:b])
        return acc
    return fn


def _cjk_iter(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for c in s:
                if c == Z1:
                    acc += 1
        return acc
    return fn


def _cjk_find(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += s.find(Z2)
        return acc
    return fn


_both('concat_plus', _concat, (10, 1000))
_both('join', _join, (1, 10000))
_both('repeat', _repeat, (100, 100000))
_both('slice', _slice, (100, 10000))
_both('index', _index, (100000,), ref=True)
_both('iter', _iter, (10000, 100000))
_both('find_last', lambda n, k, cv: _find(n, k, cv, True), (10000, 100000))
_both('find_miss', lambda n, k, cv: _find(n, k, cv, False), (10000, 100000))
_both('count', _count, (10000, 100000))
_both('replace', _replace, (10000, 100000))
_both('split_space', _split_space, (10000, 100000))
_both('split_sep', _split_sep, (100, 10000))
_both('splitlines', _splitlines, (100, 10000))
_both('upper', lambda n, k, cv: _case(n, k, cv, True), (10000, 100000))
_both('lower', lambda n, k, cv: _case(n, k, cv, False), (10000, 100000))
_both('translate', _translate, (100, 10000))
_both('cmp', _cmp, (1, 100), inner=1)
_both('hash', _hash, (10, 100), inner=1)
_both('encode_ascii', lambda n, k, cv: _encode(n, k, cv, False), (10000, 100000))
_both('encode_cjk', lambda n, k, cv: _encode(n, k, cv, True), (100, 10000))
_both('fmt_pct', _fmt_pct, (10000,))
_both('fmt_method', _fmt_method, (10000,))
_both('fmt_arg', _fmt_arg, (10000,))
_both('isalpha', _isalpha, (100000,))
_both('startswith', _startswith, (100000,))
_both('strip', _strip, (100000,))
_both('zfill_center', _zfill_center, (10000,))
_both('in_list', _in_list, (10000,))
_both('cvt_from', _cvt_from, (10000, 100000), ref=True)
_both('cvt_to', _cvt_to, (10000, 100000), ref=True)
_both('cjk_index', _cjk_index, (100000,), ref=True, side=True)
_both('cjk_slice', _cjk_slice, (1000, 10000), ref=True, side=True)
_both('cjk_iter', _cjk_iter, (10000, 100000), ref=True, side=True)
_both('cjk_find', _cjk_find, (10000, 100000), ref=True, side=True)


# ---------------- str 专属的 CJK 负载：两侧基准是 CPython str；CJK 比较统一要求先开侧表 ----------------
# 侧表只在手动调用 _enable_side_table() 后生效（不自动建表），因此 utf8.cjk_* 与 sidestr.cjk_* 的
# PyLua 侧串都在计时前先调用 _enable_side_table()；CPython 无该扩展，getattr 回落为 no-op。
# 规模 n 是串的码点数；fn() 内部按固定次数重复（REP_*），两侧一致。
ZC = chr(0x4E00 + 45)          # CJK 文本里每 5000 字出现一次


def cmix(n):
    """中英混排文本前 n 个码点：“中文ab ” 6 个码点 9 字节。"""
    return ('中文ab ' * (n // 6 + 1))[:n]


def _sref(base, make, sizes, inner=None):
    """CJK 专用：utf8.<base> 与 sidestr.<base> 的 PyLua 侧 str 都预先启用码点位置侧表（手动 opt-in）。"""
    S('utf8.' + base, GROUP, bind1(make, sidestr), sizes, inner)
    S('sidestr.' + base, GROUP, bind1(make, sidestr), sizes, inner)


def _x_len(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += len(s)
        return acc
    return fn


def _x_index(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += len(s[i % n])
        return acc
    return fn


def _x_index_neg(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += len(s[-1 - (i % n)])
        return acc
    return fn


def _x_step(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s[::7])
        return acc
    return fn


def _x_reverse(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s[::-1])
        return acc
    return fn


def _x_rfind(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(1000):
                acc += s.rfind(ZC)
        return acc
    return fn


def _x_in(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += ZC in s
        return acc
    return fn


def _x_count(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += s.count(ZC)
        return acc
    return fn


def _x_replace(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s.replace(ZC, '文'))
        return acc
    return fn


def _x_split(n, inner, cv):
    s = cv(cmix(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s.split())
        return acc
    return fn


def _x_join(n, inner, cv):
    parts = [cjk(30000)[i:i + 3] for i in range(0, 30000, 3)][:n]
    sep = cv(' ')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(sep.join(parts))
        return acc
    return fn


def _x_case(n, inner, cv, upper):
    s = cv(cmix(n))
    m = s.upper if upper else s.lower
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(1000):
                acc += len(m())
        return acc
    return fn


def _x_startswith(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += s.startswith(ZC)
        return acc
    return fn


def _x_iter_ord(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += sum(map(ord, s)) % 1000
        return acc
    return fn


def _x_cmp(n, inner, cv):
    a, b = cv(cjk(n)), cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(10000):
                acc += a == b
        return acc
    return fn


def _x_hash(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += hash(s) != -1
        return acc
    return fn


_sref('cjk_len', _x_len, (100000,))
_sref('cjk_index10k', _x_index, (10000,))
_sref('cjk_index_neg', _x_index_neg, (10000,))
_sref('cjk_step', _x_step, (10000,))
_sref('cjk_reverse', _x_reverse, (10000,))
_sref('cjk_rfind', _x_rfind, (100000,))
_sref('cjk_in', _x_in, (10000,))
_sref('cjk_count', _x_count, (100000,))
_sref('cjk_replace', _x_replace, (10000,))
_sref('cjk_split', _x_split, (100000,))
_sref('cjk_join', _x_join, (10000,))
_sref('cjk_upper', lambda n, k, cv: _x_case(n, k, cv, True), (10000,))
_sref('cjk_lower', lambda n, k, cv: _x_case(n, k, cv, False), (10000,))
_sref('cjk_startswith', _x_startswith, (100000,))
_sref('cjk_iter_ord', _x_iter_ord, (10000,))
_sref('cjk_cmp', _x_cmp, (10000,))
_sref('cjk_hash', _x_hash, (100000,))

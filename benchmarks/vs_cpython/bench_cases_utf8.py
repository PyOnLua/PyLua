# -*- coding: utf-8 -*-
# UTF-8 字符串对比用例（原 u32str 组，u32str 类型已于 2026-12-22 删除）。
#
# 两侧都是原生 str：PyOnLua 为 UTF-8 str，CPython 为原生 Unicode str。
# 约定：所有 CJK / 非 ASCII 用例在计时前先调用 PyOnLua 的 _enable_side_table() 开启码点位置侧表
# （不自动建表，由用例显式开启；CPython 无此扩展，getattr 回退为无操作）；纯 ASCII 用例不建侧表。
# 约定同 core：make(n, inner, cv) -> fn()；cv 是串材料构造器。
from bench_kit import S, bind1, txt, cjk, with_side_table

GROUP = 'utf8字符串比较'
Z1 = chr(0x4E00 + 17)                         # CJK 文本里每 5000 字出现一次
Z2 = chr(0x4E00 + 1234) + chr(0x4E00 + 1235)  # 相邻两字：首次出现在下标 1234
ZC = chr(0x4E00 + 45)                         # CJK 文本里每 5000 字出现一次


def sidestr(s):
    """CJK 用例的串材料：计时前先启用码点位置侧表（手册 opt-in，不自动建表）。"""
    return with_side_table(s)


def _reg(base, make, sizes, inner=None, cjk_case=True):
    """注册 utf8.<base>；CJK 用例的 cv 统一为 sidestr（先开侧表）。"""
    S('utf8.' + base, GROUP, bind1(make, sidestr if cjk_case else str), sizes, inner)


# ---------------- 纯 ASCII（不建侧表） ----------------

def _index(n, inner, cv):
    s = cv(txt(1024))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(s[i & 1023])
        return acc
    return fn


_reg('index', _index, (100000,), cjk_case=False)


# ---------------- CJK（统一先开侧表） ----------------

def _cjk_len(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += len(s)
        return acc
    return fn


def _cjk_index10k(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += len(s[i % n])
        return acc
    return fn


def _cjk_index_neg(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += len(s[-1 - (i % n)])
        return acc
    return fn


def _cjk_step(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s[::7])
        return acc
    return fn


def _cjk_reverse(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s[::-1])
        return acc
    return fn


def _cjk_rfind(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(1000):
                acc += s.rfind(ZC)
        return acc
    return fn


def _cjk_in(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += ZC in s
        return acc
    return fn


def _cjk_count(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += s.count(ZC)
        return acc
    return fn


def _cjk_replace(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s.replace(ZC, '文'))
        return acc
    return fn


def cmix(n):
    """中英混排文本前 n 个码点：“中文ab ” 6 个码点 9 字节。"""
    return ('中文ab ' * (n // 6 + 1))[:n]


def _cjk_split(n, inner, cv):
    s = cv(cmix(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(s.split())
        return acc
    return fn


def _cjk_join(n, inner, cv):
    parts = [with_side_table(cjk(30000)[i:i + 3]) for i in range(0, 30000, 3)][:n]
    sep = cv(' ')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += len(sep.join(parts))
        return acc
    return fn


def _cjk_case(n, inner, cv, upper):
    s = cv(cmix(n))
    m = s.upper if upper else s.lower
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(1000):
                acc += len(m())
        return acc
    return fn


def _cjk_startswith(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += s.startswith(ZC)
        return acc
    return fn


def _cjk_iter_ord(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100):
                acc += sum(map(ord, s)) % 1000
        return acc
    return fn


def _cjk_cmp(n, inner, cv):
    a, b = cv(cjk(n)), cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(10000):
                acc += a == b
        return acc
    return fn


def _cjk_hash(n, inner, cv):
    s = cv(cjk(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += hash(s) != -1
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


_reg('cjk_len', _cjk_len, (100000,))
_reg('cjk_index10k', _cjk_index10k, (10000,))
_reg('cjk_index_neg', _cjk_index_neg, (10000,))
_reg('cjk_step', _cjk_step, (10000,))
_reg('cjk_reverse', _cjk_reverse, (10000,))
_reg('cjk_rfind', _cjk_rfind, (100000,))
_reg('cjk_in', _cjk_in, (10000,))
_reg('cjk_count', _cjk_count, (100000,))
_reg('cjk_replace', _cjk_replace, (10000,))
_reg('cjk_split', _cjk_split, (100000,))
_reg('cjk_join', _cjk_join, (10000,))
_reg('cjk_upper', lambda n, k, cv: _cjk_case(n, k, cv, True), (10000,))
_reg('cjk_lower', lambda n, k, cv: _cjk_case(n, k, cv, False), (10000,))
_reg('cjk_startswith', _cjk_startswith, (100000,))
_reg('cjk_iter_ord', _cjk_iter_ord, (10000,))
_reg('cjk_cmp', _cjk_cmp, (10000,))
_reg('cjk_hash', _cjk_hash, (100000,))
_reg('cjk_index', _cjk_index, (100000,))
_reg('cjk_slice', _cjk_slice, (1000, 10000))
_reg('cjk_iter', _cjk_iter, (10000, 100000))
_reg('cjk_find', _cjk_find, (10000, 100000))

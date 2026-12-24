# -*- coding: utf-8 -*-
# 核心语言与内置类型用例：数值 / 字符串与正则 / bytes / list / tuple / dict / set /
# 迭代器与生成器 / 函数调用与类 / 变量访问 / 控制流与异常。
#
# 约定：make(n, inner) 返回 fn()；fn 内部把工作负载重复 inner 遍并返回校验和（int）。
# 校验和两侧必须一致（编排器会比对），因此只累加整数 / 长度，不掺 hash、id、计时值。
import math

from bench_kit import S, F, bind1, rints, rfloats, ikeys, records, WORDS, txt, cjk_side, digits, lines
from bench_kit import BIG128, BIG1024


def pick(lst, n, seed=99):
    return [lst[i] for i in rints(n, len(lst), seed)]


def budget(n, total=100000):
    """“单次操作遍历 n 个元素”类用例的重复次数：总元素工作量固定约 total，n 越大次数越少。
    这类用例注册时一律 inner=1（重复由本函数决定）。"""
    return total // n if n < total else 1


# ================================ 数值 ================================

def _int_add(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc + i + 7) & 0xFFFFFFFF
        return acc
    return fn


def _int_mul(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc + i * 7) & 0xFFFFFFFF
        return acc
    return fn


def _int_divmod(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc + (i // 7) + (i % 7)) & 0xFFFFFFFF
        return acc
    return fn


def _int_bitops(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc ^ (((i << 3) & 0xFFFF) | 5)) & 0xFFFFFFFF
        return acc
    return fn


def _int_powmod(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc + pow(3, 65537, 1000000007)) & 0xFFFFFFFF
        return acc
    return fn


def _bigint_mul128(n, inner):
    a = BIG128
    b = (1 << 128) // 5
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc + ((a * b) >> 200)) & 0xFFFFFFFF
        return acc
    return fn


def _bigint_mul1024(n, inner):
    a = BIG1024
    b = (1 << 1024) // 5
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc + ((a * b) >> 2000)) & 0xFFFFFFFF
        return acc
    return fn


def _bigint_div(n, inner):
    a = BIG1024
    c = a * ((1 << 1024) // 5) // 7
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc = (acc + (c // a) + (c % a)) & 0xFFFFFFFF
        return acc
    return fn


def _bigint_tostr(n, inner):
    a = BIG1024
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(str(a)) + len(str(a * 1000003))
        return acc
    return fn


def _bigint_fromstr(n, inner):
    s = str(BIG1024)
    t = str(BIG1024 * 1000003)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += (int(s) + int(t)) & 0xFF
        return acc
    return fn


def _float_add(n, inner):
    def fn():
        acc = 0.0
        for _ in range(inner):
            for i in range(n):
                acc += 1.5
        return int(acc) % 1000000007
    return fn


def _float_mul(n, inner):
    def fn():
        acc = 0.0
        for _ in range(inner):
            for i in range(n):
                acc += i * 1.000001
        return int(acc) % 1000000007
    return fn


def _float_div(n, inner):
    def fn():
        acc = 0.0
        for _ in range(inner):
            for i in range(n):
                acc += i / 3.0
        return int(acc) % 1000000007
    return fn


def _float_mixed(n, inner):
    def fn():
        acc = 0.0
        for _ in range(inner):
            for i in range(n):
                acc += (i * 2 + 1) / 3.0
        return int(acc) % 1000000007
    return fn


def _float_sqrt(n, inner):
    fs = [float(i) + 1.0 for i in range(256)]
    sqrt = math.sqrt
    def fn():
        acc = 0.0
        for _ in range(inner):
            for i in range(n):
                acc += sqrt(fs[i & 255])
        return int(acc) % 1000000007
    return fn


def _float_trig(n, inner):
    fs = [float(i) + 1.0 for i in range(256)]
    sin, cos, exp, log = math.sin, math.cos, math.exp, math.log
    def fn():
        acc = 0.0
        for _ in range(inner):
            for i in range(n):
                f = fs[i & 255]
                acc += sin(f) + cos(f) + exp(f * 0.01) + log(f + 1.0)
        return int(acc) % 1000000007
    return fn


def _int_tostr(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(str(i * 7919))
        return acc
    return fn


def _int_fromstr(n, inner):
    s = '123456789012345'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += int(s) % 1000
        return acc
    return fn


def _float_fmt(n, inner, kind):
    f = 3.14159265358979
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                if kind == 0:
                    acc += len(str(f))
                elif kind == 1:
                    acc += len('%f' % f)
                elif kind == 2:
                    acc += len(f'{f:.3f}')
                else:
                    acc += len('{:.6e}'.format(f))
        return acc
    return fn


def _float_fromstr(n, inner):
    s = '3.14159265358979'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += int(float(s) * 1000) % 1000
        return acc
    return fn


S('int.add', '数值', _int_add, (100000,))
S('int.mul', '数值', _int_mul, (100000,))
S('int.divmod', '数值', _int_divmod, (100000,))
S('int.bitops', '数值', _int_bitops, (100000,))
S('int.powmod', '数值', _int_powmod, (10000,))
S('bigint.mul', '数值', _bigint_mul128, (10000,))
F('bigint.mul1024.1k', '数值', lambda inner: _bigint_mul1024(1000, inner))
F('bigint.div2048d1024.1k', '数值', lambda inner: _bigint_div(1000, inner))
F('bigint.to_str1024.1k', '数值', lambda inner: _bigint_tostr(1000, inner))
F('bigint.from_str1024.1k', '数值', lambda inner: _bigint_fromstr(1000, inner))
S('float.add', '数值', _float_add, (100000,))
S('float.mul', '数值', _float_mul, (100000,))
S('float.div', '数值', _float_div, (100000,))
S('float.mixed', '数值', _float_mixed, (100000,))
S('float.sqrt', '数值', _float_sqrt, (100000,))
S('float.trig', '数值', _float_trig, (10000,))
S('int.to_str', '数值', _int_tostr, (10000,))
S('int.from_str', '数值', _int_fromstr, (10000,))
F('float.str.10k', '数值', lambda inner: _float_fmt(10000, inner, 0))
F('float.fmt_f.10k', '数值', lambda inner: _float_fmt(10000, inner, 1))
F('float.fmt_3f.10k', '数值', lambda inner: _float_fmt(10000, inner, 2))
F('float.fmt_e.10k', '数值', lambda inner: _float_fmt(10000, inner, 3))
S('float.from_str', '数值', _float_fromstr, (10000,))


# ================================ 字符串 ================================

def _str_concat(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            s = ''
            for i in range(n):
                s += 'x'
            acc += len(s)
        return acc
    return fn


def _str_join(n, inner):
    parts = [WORDS[i % 26] for i in range(n)]
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(','.join(parts))
        return acc
    return fn


def _str_join_ints(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len('-'.join([str(i) for i in src]))
        return acc
    return fn


def _str_repeat(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len('ab' * n)
        return acc
    return fn


def _str_slice(n, inner):
    s = txt(100000)
    a = 50000
    b = 50000 + n
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s[a:b])
        return acc
    return fn


def _str_index(n, inner):
    s = txt(1024)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += ord(s[i & 1023])
        return acc
    return fn


def _str_iter(n, inner):
    s = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for c in s:
                if c == ' ':
                    acc += 1
        return acc
    return fn


def _str_iter_ord(n, inner):
    s = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += sum(map(ord, s)) % 1000
        return acc
    return fn


def _str_find(n, inner, hit):
    s = txt(n)
    if hit:
        s = s + 'zzzz'
    def fn():
        acc = 0
        for _ in range(inner):
            acc += s.find('zzzz')
        return acc
    return fn


def _str_count(n, inner):
    s = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += s.count('the')
        return acc
    return fn


def _str_replace(n, inner):
    s = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.replace('the', 'THE'))
        return acc
    return fn


def _str_split_space(n, inner):
    s = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.split())
        return acc
    return fn


def _str_split_sep(n, inner):
    s = ','.join([WORDS[i % 26] for i in range(n)])
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.split(','))
        return acc
    return fn


def _str_splitlines(n, inner):
    s = '\n'.join((lines() * 10)[:n])
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.splitlines())
        return acc
    return fn


def _str_case(n, inner, upper):
    s = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.upper() if upper else s.lower())
        return acc
    return fn


def _str_translate(n, inner):
    s = txt(n)
    tbl = str.maketrans('abcde', 'xyzuv')
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.translate(tbl))
        return acc
    return fn


def _str_cmp(n, inner):
    a = txt(n)
    b = txt(n)
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += a == b
        return acc
    return fn


def _str_hash(n, inner):
    ks = [txt(1000)[i:i + n] for i in range(0, 1000, 71)][:13]
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                h = hash(ks[i % 13])
                acc += 1 if h != -1 else 0
        return acc
    return fn


def _str_encode(n, inner, is_cjk):
    s = cjk_side(n) if is_cjk else txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(s.encode('utf-8'))
        return acc
    return fn


def _str_decode(n, inner, is_cjk):
    b = (cjk_side(n) if is_cjk else txt(n)).encode('utf-8')
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(b.decode('utf-8'))
        return acc
    return fn


def _str_fmt(n, inner, kind):
    a = 'name'
    f = 3.14159
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                if kind == 0:
                    acc += len('%s=%d %.3f' % (a, i, f))
                elif kind == 1:
                    acc += len('{}={} {:.3f}'.format(a, i, f))
                else:
                    acc += len(f'{a}={i} {f:.3f}')
        return acc
    return fn


def _str_fmt_align(n, inner):
    f = 3.14159
    a = 'name'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(f'{i:>8}|{f:>10.2f}|{a:<6}|{i:08x}')
        return acc
    return fn


def _str_pred(n, inner):
    s = 'abcdefghij'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += s.isalpha()
        return acc
    return fn


def _str_chr_ord(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += ord(chr(65 + (i & 63)))
        return acc
    return fn


def _str_in_list(n, inner):
    lst = WORDS[:20]
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += 'zzz' in lst
        return acc
    return fn


def _str_startswith(n, inner):
    s = txt(1000)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += s.startswith('zzz')
        return acc
    return fn


def _str_strip(n, inner):
    s = '  hello world  '
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(s.strip())
        return acc
    return fn


def _str_zfill_center(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(str(i).zfill(8)) + len(str(i).center(11))
        return acc
    return fn


S('str.concat_plus', '字符串', _str_concat, (10, 1000))
S('str.join', '字符串', _str_join, (1, 100, 10000))
S('str.join_ints', '字符串', _str_join_ints, (1, 100, 10000))
S('str.repeat', '字符串', _str_repeat, (100, 10000, 100000))
S('str.slice', '字符串', _str_slice, (1, 100, 10000))
S('str.index', '字符串', _str_index, (100000,))
S('str.iter', '字符串', _str_iter, (1, 100, 10000, 100000))
S('str.iter_ord', '字符串', _str_iter_ord, (100, 10000, 100000))
S('str.find_last', '字符串', lambda n, k: _str_find(n, k, True), (100, 10000, 100000))
S('str.find_miss', '字符串', lambda n, k: _str_find(n, k, False), (100, 10000, 100000))
S('str.count', '字符串', _str_count, (100, 10000, 100000))
S('str.replace', '字符串', _str_replace, (100, 10000, 100000))
S('str.split_space', '字符串', _str_split_space, (100, 10000, 100000))
S('str.split_sep', '字符串', _str_split_sep, (1, 100, 10000))
S('str.splitlines', '字符串', _str_splitlines, (1, 100, 10000))
S('str.upper', '字符串', lambda n, k: _str_case(n, k, True), (100, 10000, 100000))
S('str.lower', '字符串', lambda n, k: _str_case(n, k, False), (100, 10000, 100000))
S('str.translate', '字符串', _str_translate, (100, 10000))
S('str.cmp', '字符串', _str_cmp, (1, 100), 1)
S('str.hash', '字符串', _str_hash, (1, 10, 100), 1)
S('str.encode_ascii', '字符串', lambda n, k: _str_encode(n, k, False), (100, 10000, 100000))
S('str.encode_cjk', '字符串', lambda n, k: _str_encode(n, k, True), (100, 10000))
S('str.decode_ascii', '字符串', lambda n, k: _str_decode(n, k, False), (100, 10000, 100000))
S('str.decode_cjk', '字符串', lambda n, k: _str_decode(n, k, True), (100, 10000))
F('str.fmt_pct.10k', '字符串', lambda inner: _str_fmt(10000, inner, 0))
F('str.fmt_method.10k', '字符串', lambda inner: _str_fmt(10000, inner, 1))
F('str.fstring.10k', '字符串', lambda inner: _str_fmt(10000, inner, 2))
F('str.fstring_align.10k', '字符串', lambda inner: _str_fmt_align(10000, inner))
S('str.isalpha', '字符串', _str_pred, (100000,))
S('str.chr_ord', '字符串', _str_chr_ord, (100000,))
S('str.in_list', '字符串', _str_in_list, (10000,))
S('str.startswith', '字符串', _str_startswith, (100000,))
S('str.strip', '字符串', _str_strip, (100000,))
F('str.zfill_center.10k', '字符串', lambda inner: _str_zfill_center(10000, inner))


# ================================ 正则 ================================

def _re_search(n, inner, hit):
    import re
    pat = re.compile(r'(\w+)@(\w+)\.(com|org|net)')
    body = digits()[:n]
    text = body + ' mail: bob.smith@example.com end' if hit else body
    def fn():
        acc = 0
        for _ in range(inner):
            m = pat.search(text)
            acc += 1 if m is not None else 0
        return acc
    return fn


def _re_findall(n, inner):
    import re
    text = digits()[:n]
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(re.findall(r'\d+', text)) % 1000
        return acc
    return fn


def _re_sub(n, inner):
    import re
    text = txt(n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(re.sub(r'\s+', ' ', text))
        return acc
    return fn


def _re_split(n, inner):
    import re
    text = digits()[:n]
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(re.split(r'[ ,]+', text)) % 1000
        return acc
    return fn


def _re_compile(n, inner):
    import re
    pats = [r'^\d{4}-\d{2}-\d{2}$', r'([a-z]+)\s*=\s*(\d+)']
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += 1 if re.compile(pats[i & 1]) is not None else 0
        return acc
    return fn


def _re_match_log(n, inner):
    import re
    pat = re.compile(r'^(\S+) - - \[(\d+)\] "(\w+) (\S+)" (\d+)')
    log = '127.0.0.1 - - [1234567890] "GET /index.html?a=1" 200'
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                m = pat.match(log)
                acc += len(m.group(1)) + len(m.group(4))
        return acc
    return fn


S('re.search_hit', '正则', lambda n, k: _re_search(n, k, True), (100, 10000))
S('re.search_miss', '正则', lambda n, k: _re_search(n, k, False), (100, 10000))
S('re.findall', '正则', _re_findall, (100, 10000))
S('re.sub', '正则', _re_sub, (100, 10000))
S('re.split', '正则', _re_split, (100, 10000))
S('re.compile_cached', '正则', _re_compile, (10000,))
S('re.match_log', '正则', _re_match_log, (10000,))


# ================================ bytes / bytearray ================================

def _bytes_join(n, inner):
    parts = [w.encode('utf-8') for w in pick(WORDS, n)]
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(b','.join(parts))
        return acc
    return fn


def _bytes_repeat(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(b'ab' * n)
        return acc
    return fn


def _bytes_slice(n, inner):
    b = txt(100000).encode('utf-8')
    a = 50000
    c = 50000 + n
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(b[a:c])
        return acc
    return fn


def _bytes_index(n, inner):
    b = txt(1024).encode('utf-8')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += b[i & 1023]
        return acc
    return fn


def _bytes_iter(n, inner):
    b = txt(n).encode('utf-8')
    def fn():
        acc = 0
        for _ in range(inner):
            for x in b:
                acc += x & 1
        return acc
    return fn


def _bytes_sum(n, inner):
    b = txt(n).encode('utf-8')
    def fn():
        acc = 0
        for _ in range(inner):
            acc += sum(b) % 1000
        return acc
    return fn


def _bytes_find(n, inner):
    b = txt(n).encode('utf-8') + b'zzzz'
    def fn():
        acc = 0
        for _ in range(inner):
            acc += b.find(b'zzzz')
        return acc
    return fn


def _bytes_hex(n, inner):
    b = txt(n).encode('utf-8')
    h = b.hex()
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(b.hex())
        return acc
    return fn


def _bytes_fromhex(n, inner):
    h = txt(n).encode('utf-8').hex()
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(bytes.fromhex(h))
        return acc
    return fn


def _bytes_split(n, inner):
    b = b','.join([w.encode('utf-8') for w in pick(WORDS, n)])
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(b.split(b','))
        return acc
    return fn


def _bytes_replace(n, inner):
    b = txt(n).encode('utf-8')
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(b.replace(b'the', b'THE'))
        return acc
    return fn


def _bytes_build(n, inner):
    src = [i & 255 for i in range(n)]
    def fn():
        acc = 0
        for _ in range(inner):
            acc += bytes(src)[0]
        return acc
    return fn


def _int_tobytes(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += (i).to_bytes(4, 'little')[0]
        return acc
    return fn


def _int_frombytes(n, inner):
    b = (123456789).to_bytes(4, 'little')
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += int.from_bytes(b, 'little') & 1
        return acc
    return fn


def _bytearray_append(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            ba = bytearray()
            ap = ba.append
            for i in range(n):
                ap(i & 255)
            acc += len(ba)
        return acc
    return fn


def _bytearray_extend(n, inner):
    chunk = txt(64).encode('utf-8')
    cnt = max(1, n // 64)
    def fn():
        acc = 0
        for _ in range(inner):
            ba = bytearray()
            for i in range(cnt):
                ba += chunk
            acc += len(ba)
        return acc
    return fn


def _bytearray_index(n, inner):
    ba = bytearray(txt(1024).encode('utf-8'))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += ba[i & 1023]
        return acc
    return fn


def _bytearray_iter(n, inner):
    ba = bytearray(txt(n).encode('utf-8'))
    def fn():
        acc = 0
        for _ in range(inner):
            for x in ba:
                acc += x & 1
        return acc
    return fn


def _memoryview_iter(n, inner):
    mv = memoryview(txt(n).encode('utf-8'))
    def fn():
        acc = 0
        for _ in range(inner):
            for x in mv:
                acc += x & 1
        return acc
    return fn


S('bytes.join', 'bytes', _bytes_join, (1, 100, 10000))
S('bytes.repeat', 'bytes', _bytes_repeat, (100, 10000, 100000))
S('bytes.slice', 'bytes', _bytes_slice, (1, 100, 10000))
S('bytes.index', 'bytes', _bytes_index, (100000,))
S('bytes.iter', 'bytes', _bytes_iter, (100, 10000, 100000))
S('bytes.sum', 'bytes', _bytes_sum, (100, 10000, 100000))
S('bytes.find_last', 'bytes', _bytes_find, (100, 10000, 100000))
S('bytes.hex', 'bytes', _bytes_hex, (100, 10000, 100000))
S('bytes.fromhex', 'bytes', _bytes_fromhex, (100, 10000, 100000))
S('bytes.split', 'bytes', _bytes_split, (1, 100, 10000))
S('bytes.replace', 'bytes', _bytes_replace, (100, 10000, 100000))
S('bytes.from_list', 'bytes', _bytes_build, (1, 100, 10000))
S('int.to_bytes', 'bytes', _int_tobytes, (100000,))
S('int.from_bytes', 'bytes', _int_frombytes, (100000,))
S('bytearray.append', 'bytes', _bytearray_append, (1, 100, 10000))
S('bytearray.extend', 'bytes', _bytearray_extend, (100, 10000))
S('bytearray.index', 'bytes', _bytearray_index, (100000,))
S('bytearray.iter', 'bytes', _bytearray_iter, (100, 10000))
S('memoryview.iter', 'bytes', _memoryview_iter, (10000, 100000))


# ================================ list ================================

def _list_literal(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                l = [i, i + 1, i + 2, i + 3, i + 4, i + 5, i + 6, i + 7, i + 8, i + 9]
                acc += len(l)
        return acc
    return fn


def _list_range(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(list(range(n)))
        return acc
    return fn


def _list_append(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            l = []
            ap = l.append
            for i in range(n):
                ap(i)
            acc += len(l)
        return acc
    return fn


def _list_compr(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len([i * 2 + 1 for i in range(n)])
        return acc
    return fn


def _list_compr_cond(n, inner):
    m = n * 2
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len([i for i in range(m) if i & 1])
        return acc
    return fn


def _list_extend(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            l = []
            l.extend(src)
            acc += len(l)
        return acc
    return fn


def _list_iter(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for x in src:
                acc += x
        return acc % 1000000007
    return fn


def _list_sum(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += sum(src) % 1000000007
        return acc % 1000000007
    return fn


def _list_index(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += src[(i * 7919) % n]
        return acc & 0xFFFFFFFF
    return fn


def _list_slice_copy(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(src[:])
        return acc
    return fn


def _list_slice_step(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(src[::2])
        return acc
    return fn


def _list_stack(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            l = []
            ap = l.append
            pop = l.pop
            for i in range(n):
                ap(i)
                acc += pop()
        return acc & 0xFFFFFFFF
    return fn


def _list_insert0(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            l = []
            ins = l.insert
            for i in range(n):
                ins(0, i)
            acc += len(l)
        return acc
    return fn


def _list_pop0(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            l = src[:]
            while l:
                acc += l.pop(0)
        return acc & 0xFFFFFFFF
    return fn


def _list_in(n, inner, hit):
    src = list(range(n))
    probe = n - 1 if hit else -1
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += probe in src
        return acc
    return fn


def _list_index_m(n, inner):
    src = rints(n, 1000000)
    x = src[-1]
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += src.index(x) & 1
        return acc
    return fn


def _list_count(n, inner):
    src = rints(n, 16)
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += src.count(5)
        return acc
    return fn


def _list_reverse_slice(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(src[::-1])
        return acc
    return fn


def _list_reverse(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            l = src[:]
            l.reverse()
            acc += l[0]
        return acc
    return fn


def _sort_int(n, inner):
    src = rints(n)
    def fn():
        acc = 0
        for _ in range(inner):
            r = sorted(src)
            acc += r[0] + r[-1]
        return acc
    return fn


def _sort_float(n, inner):
    src = rfloats(n)
    def fn():
        acc = 0.0
        for _ in range(inner):
            r = sorted(src)
            acc += r[0] + r[-1]
        return int(acc * 1000) % 1000000007
    return fn


def _sort_str(n, inner):
    src = ['%s%d' % (WORDS[i % 26], i) for i in rints(n, 1000000)]
    def fn():
        acc = 0
        for _ in range(inner):
            r = sorted(src)
            acc += len(r[0]) + len(r[-1]) + len(r)
        return acc
    return fn


def _sort_presorted(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            r = sorted(src)
            acc += r[-1]
        return acc
    return fn


def _sort_revsorted(n, inner):
    src = list(range(n, 0, -1))
    def fn():
        acc = 0
        for _ in range(inner):
            r = sorted(src)
            acc += r[-1]
        return acc
    return fn


def _sort_key_lambda(n, inner):
    src = rints(n)
    def fn():
        acc = 0
        for _ in range(inner):
            r = sorted(src, key=lambda x: -x)
            acc += r[0]
        return acc
    return fn


def _sort_key_tuple(n, inner):
    rs = rints(n, 1000000)
    src = [(rs[i] % 13, rs[i]) for i in range(n)]
    def fn():
        acc = 0
        for _ in range(inner):
            r = sorted(src, key=lambda t: t[1])
            acc += r[0][1] + len(r)
        return acc
    return fn


def _sort_key_itemgetter(n, inner):
    import operator
    ig = operator.itemgetter(1)
    rs = rints(n, 1000000)
    src = [(rs[i] % 13, rs[i]) for i in range(n)]
    def fn():
        acc = 0
        for _ in range(inner):
            r = sorted(src, key=ig)
            acc += r[0][1] + len(r)
        return acc
    return fn


def _sort_inplace(n, inner):
    src = rints(n)
    def fn():
        acc = 0
        for _ in range(inner):
            l = src[:]
            l.sort()
            acc += l[-1]
        return acc
    return fn


def _list_minmax(n, inner):
    src = rints(n)
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += min(src) + max(src)
        return acc
    return fn


def _list_map(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            r = list(map(lambda x: x * 2, src))
            acc += len(r)
        return acc
    return fn


def _list_compr_call(n, inner):
    src = list(range(n))

    def f(x):
        return x * 2 + 1
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len([f(x) for x in src])
        return acc
    return fn


def _list_filter(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len([x for x in src if x & 1])
        return acc
    return fn


def _list_zip(n, inner):
    a = list(range(n))
    b = list(range(n, 0, -1))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(list(zip(a, b)))
        return acc
    return fn


def _list_enumerate(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(list(enumerate(src)))
        return acc
    return fn


def _list_copy(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(list(src))
        return acc
    return fn


def _list_mul(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len([0] * n)
        return acc
    return fn


def _list_unpack(n, inner):
    l10 = list(range(10))
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                a, b, c, d, e, f, g, h, j, k = l10
                acc += k
        return acc
    return fn


def _f_va(*args):
    return args[-1]


def _list_starargs(n, inner):
    l10 = list(range(10))
    f = _f_va
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += f(*l10)
        return acc
    return fn


def _list_del(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            l = src[:]
            for i in range(n):
                del l[0]
            acc += len(l)
        return acc
    return fn


S('list.literal10', 'list', _list_literal, (100000,))
S('list.from_range', 'list', _list_range, (1, 100, 10000, 100000))
S('list.append', 'list', _list_append, (1, 100, 10000, 100000))
S('list.compr', 'list', _list_compr, (1, 100, 10000, 100000))
S('list.compr_cond', 'list', _list_compr_cond, (100, 10000))
S('list.extend', 'list', _list_extend, (100, 10000, 100000))
S('list.iter', 'list', _list_iter, (100, 10000, 100000))
S('list.sum', 'list', _list_sum, (100, 10000, 100000))
S('list.index', 'list', _list_index, (100, 10000), 1)
S('list.slice_copy', 'list', _list_slice_copy, (100, 10000, 100000))
S('list.slice_step', 'list', _list_slice_step, (100, 10000, 100000))
S('list.stack', 'list', _list_stack, (100000,))
S('list.insert0', 'list', _list_insert0, (1, 100, 1000))
S('list.pop0', 'list', _list_pop0, (1, 100, 1000))
S('list.del0', 'list', _list_del, (1, 100, 1000))
S('list.in_last', 'list', lambda n, k: _list_in(n, k, True), (1, 100, 10000), 1)
S('list.in_miss', 'list', lambda n, k: _list_in(n, k, False), (1, 100, 10000), 1)
S('list.index_method', 'list', _list_index_m, (100, 10000), 1)
S('list.count', 'list', _list_count, (100, 10000), 1)
S('list.reverse_slice', 'list', _list_reverse_slice, (100, 10000, 100000))
S('list.reverse', 'list', _list_reverse, (100, 10000, 100000))
S('list.sort_int', 'list', _sort_int, (1, 100, 10000))
S('list.sort_float', 'list', _sort_float, (100, 10000))
S('list.sort_str', 'list', _sort_str, (100, 1000))
S('list.sort_presorted', 'list', _sort_presorted, (100, 10000))
S('list.sort_revsorted', 'list', _sort_revsorted, (100, 10000))
S('list.sort_key_lambda', 'list', _sort_key_lambda, (100, 1000))
S('list.sort_key_tuple', 'list', _sort_key_tuple, (100, 1000))
S('list.sort_key_itemgetter', 'list', _sort_key_itemgetter, (100, 1000))
S('list.sort_inplace', 'list', _sort_inplace, (100, 10000))
S('list.min_max', 'list', _list_minmax, (100, 10000, 100000), 1)
S('list.map_lambda', 'list', _list_map, (100, 10000))
S('list.compr_call', 'list', _list_compr_call, (100, 10000))
S('list.filter', 'list', _list_filter, (100, 10000, 100000))
S('list.zip', 'list', _list_zip, (100, 10000))
S('list.enumerate', 'list', _list_enumerate, (100, 10000))
S('list.copy', 'list', _list_copy, (100, 10000, 100000))
S('list.mul', 'list', _list_mul, (100, 10000, 100000))
S('list.unpack10', 'list', _list_unpack, (100000,))
S('list.starargs10', 'list', _list_starargs, (100000,))


# ================================ tuple ================================

def _tuple_literal(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                t = (i, i + 1, i + 2, i + 3, i + 4)
                acc += len(t)
        return acc
    return fn


def _tuple_build(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(tuple(src))
        return acc
    return fn


def _tuple_unpack(n, inner):
    t = (1, 2, 3, 4, 5)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                a, b, c, d, e = t
                acc += e
        return acc
    return fn


def _tuple_index(n, inner):
    t = (0, 1, 2, 3, 4, 5, 6, 7)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += t[i & 7]
        return acc
    return fn


def _tuple_iter(n, inner):
    tup = tuple(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for x in tup:
                acc += x
        return acc % 1000000007
    return fn


def _tuple_sum(n, inner):
    tup = tuple(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += sum(tup) % 1000000007
        return acc % 1000000007
    return fn


S('tuple.literal5', 'tuple', _tuple_literal, (100000,))
S('tuple.build', 'tuple', _tuple_build, (1, 100, 10000))
S('tuple.unpack5', 'tuple', _tuple_unpack, (100000,))
S('tuple.index', 'tuple', _tuple_index, (100000,))
S('tuple.iter', 'tuple', _tuple_iter, (100, 10000, 100000))
S('tuple.sum', 'tuple', _tuple_sum, (100, 10000, 100000))


# ================================ dict ================================

def _dict_literal(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                d = {'a': i, 'b': 2, 'c': 3, 'd': 4, 'e': 5}
                acc += len(d)
        return acc
    return fn


def _dict_build_int(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            d = {}
            for i in range(n):
                d[i] = i
            acc += len(d)
        return acc
    return fn


def _dict_build_str(n, inner):
    keys = ikeys(n)
    def fn():
        acc = 0
        for _ in range(inner):
            d = {}
            for k in keys:
                d[k] = 1
            acc += len(d)
        return acc
    return fn


def _dict_get(n, inner, strkeys):
    keys = ikeys(n) if strkeys else list(range(n))
    d = {}
    for k in keys:
        d[k] = 1
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += d[keys[i % n]]
        return acc
    return fn


def _dict_miss(n, inner, use_get):
    mkeys = ['x' + k for k in ikeys(n)]
    d = {}
    for k in ikeys(n):
        d[k] = 1
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                k = mkeys[i % n]
                if use_get:
                    acc += d.get(k, 0)
                elif k in d:
                    acc += 1
        return acc
    return fn


def _dict_set_overwrite(n, inner):
    keys = ikeys(n)
    d = {}
    for k in keys:
        d[k] = 1
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                d[keys[i % n]] = i
            acc += d[keys[0]]
        return acc & 0xFFFFFFFF
    return fn


def _dict_del_add(n, inner):
    keys = ikeys(n)
    src = {}
    for k in keys:
        src[k] = 1
    def fn():
        acc = 0
        for _ in range(inner):
            d = dict(src)
            for k in keys:
                del d[k]
            acc += len(d)
            for i, k in enumerate(keys):
                d[k] = i
            acc += len(d)
        return acc
    return fn


def _dict_iter(n, inner, kind):
    d = {}
    for i in range(n):
        d[i] = i
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for k in d:
                    acc += 1
            elif kind == 1:
                for v in d.values():
                    acc += v
            else:
                for k, v in d.items():
                    acc += v
        return acc % 1000000007
    return fn


def _dict_list_view(n, inner, items):
    keys = ikeys(n)
    d = {}
    for k in keys:
        d[k] = 1
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += len(list(d.items() if items else d.keys()))
        return acc
    return fn


def _dict_compr(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len({i: i * i for i in range(n)})
        return acc
    return fn


def _dict_zip(n, inner):
    keys = ikeys(n)
    vals = list(range(n))
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += len(dict(zip(keys, vals)))
        return acc
    return fn


def _dict_fromkeys(n, inner):
    keys = ikeys(n)
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += len(dict.fromkeys(keys))
        return acc
    return fn


def _dict_copy(n, inner):
    src = {}
    for i in range(n):
        src[i] = i
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(dict(src))
        return acc
    return fn


def _dict_update(n, inner):
    src = {}
    for i in range(n):
        src[i] = i
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                d = {}
                d.update(src)
                acc += len(d)
        return acc
    return fn


def _dict_merge(n, inner):
    a = {}
    b = {}
    for i in range(n):
        a[i] = i
        b[i + n] = i
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += len(a | b)
        return acc
    return fn


def _dict_setdefault(n, inner):
    m = 16
    def fn():
        acc = 0
        for _ in range(inner):
            d = {}
            for i in range(n):
                d.setdefault(i % m, []).append(i)
            acc += len(d)
        return acc
    return fn


def _dict_pop(n, inner):
    keys = ikeys(n)
    src = {}
    for k in keys:
        src[k] = 1
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                d = dict(src)
                for k in keys:
                    acc += d.pop(k)
        return acc
    return fn


def _dict_nested(n, inner):
    nd = {'a': {'b': {'c': 42}}}
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += nd['a']['b']['c']
        return acc & 0xFFFFFFFF
    return fn


def _dict_wordcount(n, inner):
    vocab = ikeys(1000)
    words = [vocab[i] for i in rints(n, 1000, 4242)]
    def fn():
        acc = 0
        for _ in range(inner):
            c = {}
            for w in words:
                c[w] = c.get(w, 0) + 1
            acc += len(c)
        return acc
    return fn


def _dict_len(n, inner):
    d = {}
    for i in range(1000):
        d[i] = i
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += len(d)
        return acc & 0xFFFFFFFF
    return fn


S('dict.literal5', 'dict', _dict_literal, (100000,))
S('dict.build_int', 'dict', _dict_build_int, (1, 100, 10000, 100000))
S('dict.build_str', 'dict', _dict_build_str, (1, 100, 10000, 100000))
S('dict.get_int', 'dict', lambda n, k: _dict_get(n, k, False), (1, 100, 10000), 1)
S('dict.get_str', 'dict', lambda n, k: _dict_get(n, k, True), (1, 100, 10000), 1)
S('dict.in_miss', 'dict', lambda n, k: _dict_miss(n, k, False), (1, 100, 10000), 1)
S('dict.get_default', 'dict', lambda n, k: _dict_miss(n, k, True), (1, 100, 10000), 1)
S('dict.set_overwrite', 'dict', _dict_set_overwrite, (1, 100, 10000), 1)
S('dict.del_add', 'dict', _dict_del_add, (1, 100, 10000))
S('dict.iter_keys', 'dict', lambda n, k: _dict_iter(n, k, 0), (1, 100, 10000, 100000))
S('dict.iter_values', 'dict', lambda n, k: _dict_iter(n, k, 1), (100, 10000, 100000))
S('dict.iter_items', 'dict', lambda n, k: _dict_iter(n, k, 2), (100, 10000, 100000))
S('dict.items_list', 'dict', lambda n, k: _dict_list_view(n, k, True), (1, 100, 10000), 1)
S('dict.keys_list', 'dict', lambda n, k: _dict_list_view(n, k, False), (1, 100, 10000), 1)
S('dict.compr', 'dict', _dict_compr, (1, 100, 10000))
S('dict.zip', 'dict', _dict_zip, (1, 100, 10000), 1)
S('dict.fromkeys', 'dict', _dict_fromkeys, (1, 100, 10000), 1)
S('dict.copy', 'dict', _dict_copy, (1, 100, 10000, 100000))
S('dict.update', 'dict', _dict_update, (1, 100, 10000), 1)
S('dict.merge_bar', 'dict', _dict_merge, (1, 100, 10000), 1)
S('dict.setdefault', 'dict', _dict_setdefault, (100, 1000))
S('dict.pop', 'dict', _dict_pop, (1, 100, 10000), 1)
S('dict.nested_access', 'dict', _dict_nested, (100000,))
S('dict.wordcount', 'dict', _dict_wordcount, (100, 10000))
S('dict.len', 'dict', _dict_len, (100000,))


# ================================ set ================================

def _set_literal(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                s = {i, 1, 2, 3, 4}
                acc += len(s)
        return acc
    return fn


def _set_build(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            s = set()
            add = s.add
            for i in range(n):
                add(i)
            acc += len(s)
        return acc
    return fn


def _set_from_list(n, inner):
    src = rints(n, n)
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len(set(src))
        return acc
    return fn


def _set_in(n, inner, miss, strkeys):
    keys = ikeys(n) if strkeys else list(range(n))
    s = set(keys)
    probe = ['x' + k for k in keys] if strkeys else [k + n for k in keys]
    if miss:
        keys = probe
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(100000):
                acc += keys[i % n] in s
        return acc
    return fn


def _set_discard(n, inner):
    src = list(range(n))
    half = src[:n // 2]
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                s = set(src)
                for x in half:
                    s.discard(x)
                acc += len(s)
        return acc
    return fn


def _set_iter(n, inner):
    s = set(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            for x in s:
                acc += x
        return acc % 1000000007
    return fn


def _set_op(n, inner, op):
    a = set(range(n))
    b = set(range(n // 2, n + n // 2))
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                if op == 0:
                    acc += len(a | b)
                elif op == 1:
                    acc += len(a & b)
                else:
                    acc += len(a - b)
        return acc
    return fn


def _set_compr(n, inner):
    m = n // 2
    def fn():
        acc = 0
        for _ in range(inner):
            acc += len({i % m for i in range(n)})
        return acc
    return fn


def _set_dedupe(n, inner):
    src = rints(n, n // 2)
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += len(set(src))
        return acc
    return fn


def _set_list(n, inner):
    s = set(range(n))
    reps = budget(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(reps):
                acc += len(list(s))
        return acc
    return fn


S('set.literal5', 'set', _set_literal, (100000,))
S('set.build', 'set', _set_build, (1, 100, 10000, 100000))
S('set.from_list', 'set', _set_from_list, (100, 10000, 100000))
S('set.in_int', 'set', lambda n, k: _set_in(n, k, False, False), (1, 100, 10000), 1)
S('set.in_miss', 'set', lambda n, k: _set_in(n, k, True, False), (1, 100, 10000), 1)
S('set.in_str', 'set', lambda n, k: _set_in(n, k, False, True), (100, 10000), 1)
S('set.discard_half', 'set', _set_discard, (100, 10000), 1)
S('set.iter', 'set', _set_iter, (100, 10000, 100000))
S('set.union', 'set', lambda n, k: _set_op(n, k, 0), (1, 100, 10000), 1)
S('set.intersection', 'set', lambda n, k: _set_op(n, k, 1), (1, 100, 10000), 1)
S('set.difference', 'set', lambda n, k: _set_op(n, k, 2), (1, 100, 10000), 1)
S('set.compr', 'set', _set_compr, (100, 10000))
S('set.dedupe', 'set', _set_dedupe, (100, 10000), 1)
S('set.list', 'set', _set_list, (100, 10000), 1)


# ================================ range / 迭代器 / 生成器 ================================

def _range_for(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += i
        return acc % 1000000007
    return fn


def _range_sum(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += sum(range(n)) % 1000000007
        return acc % 1000000007
    return fn


def _range_index(n, inner):
    r = range(1024)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += r[i & 1023]
        return acc & 0xFFFFFFFF
    return fn


def _gcount(n):
    for i in range(n):
        yield i


def _gchain(n):
    i = 0
    while i < n:
        e = i + 1000
        if e > n:
            e = n
        yield from range(i, e)
        i = e


def _gen(n, inner, kind):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                acc += sum(_gcount(n))
            elif kind == 1:
                acc += sum(x * x for x in range(n))
            elif kind == 2:
                acc += sum(_gchain(n))
            elif kind == 3:
                acc += sum(x * 2 for x in (y + 1 for y in range(n) if y & 1))
            elif kind == 4:
                acc += sum(map(lambda x: x + 1, src))
            else:
                acc += sum(filter(lambda x: x & 1, src))
        return acc % 1000000007
    return fn


def _iter_next(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            it = iter(src)
            for i in range(n):
                acc += next(it)
        return acc % 1000000007
    return fn


def _iter_pair(n, inner, kind):
    src = list(range(n))
    import itertools
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for i, x in enumerate(src):
                    acc += i + x
            elif kind == 1:
                for a, b in zip(src, src):
                    acc += a + b
            else:
                acc += sum(a * b for a, b in itertools.pairwise(src))
        return acc % 1000000007
    return fn


def _it(n, inner, kind):
    import itertools
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                acc += sum(itertools.chain(src, src))
            elif kind == 1:
                acc += sum(itertools.accumulate(src))
            elif kind == 2:
                acc += sum(itertools.islice(itertools.count(), n))
            elif kind == 3:
                acc += sum(itertools.repeat(7, n))
            elif kind == 4:
                acc += sum(1 for _ in itertools.permutations(range(n)))
            elif kind == 5:
                acc += sum(1 for _ in itertools.combinations(range(n), 4))
            elif kind == 6:
                acc += sum(1 for _ in itertools.product(range(n), repeat=3))
            else:
                for k, g in itertools.groupby(sorted(rints(n, n // 10 + 1, 5))):
                    acc += k + sum(g)
        return acc % 1000000007
    return fn


def _iter_reversed(n, inner):
    src = list(range(n))
    def fn():
        acc = 0
        for _ in range(inner):
            acc += sum(reversed(src))
        return acc % 1000000007
    return fn


def _iter_starmap(n, inner):
    import itertools
    pairs = [(i, i + 1) for i in range(n)]
    def fn():
        acc = 0
        for _ in range(inner):
            acc += sum(itertools.starmap(lambda a, b: a * b, pairs))
        return acc % 1000000007
    return fn


S('range.for', '迭代器与生成器', _range_for, (100, 10000, 100000))
S('range.sum', '迭代器与生成器', _range_sum, (100, 10000, 100000))
S('range.index', '迭代器与生成器', _range_index, (100000,))
S('gen.func', '迭代器与生成器', lambda n, k: _gen(n, k, 0), (100, 10000, 100000))
S('gen.exp', '迭代器与生成器', lambda n, k: _gen(n, k, 1), (100, 10000, 100000))
S('gen.yield_from', '迭代器与生成器', lambda n, k: _gen(n, k, 2), (100, 10000, 100000))
S('gen.pipeline', '迭代器与生成器', lambda n, k: _gen(n, k, 3), (100, 10000, 100000))
S('gen.map_lambda', '迭代器与生成器', lambda n, k: _gen(n, k, 4), (100, 10000, 100000))
S('gen.filter_lambda', '迭代器与生成器', lambda n, k: _gen(n, k, 5), (100, 10000, 100000))
S('iter.next', '迭代器与生成器', _iter_next, (100, 10000, 100000))
S('iter.enumerate', '迭代器与生成器', lambda n, k: _iter_pair(n, k, 0), (100, 10000, 100000))
S('iter.zip', '迭代器与生成器', lambda n, k: _iter_pair(n, k, 1), (100, 10000, 100000))
S('iter.pairwise', '迭代器与生成器', lambda n, k: _iter_pair(n, k, 2), (100, 10000, 100000))
S('itertools.chain', '迭代器与生成器', lambda n, k: _it(n, k, 0), (100, 10000, 100000))
S('itertools.accumulate', '迭代器与生成器', lambda n, k: _it(n, k, 1), (100, 10000))
S('itertools.islice_count', '迭代器与生成器', lambda n, k: _it(n, k, 2), (100, 10000, 100000))
S('itertools.repeat', '迭代器与生成器', lambda n, k: _it(n, k, 3), (100, 10000, 100000))
S('itertools.permutations', '迭代器与生成器', lambda n, k: _it(n, k, 4), (6,), 20)
S('itertools.permutations', '迭代器与生成器', lambda n, k: _it(n, k, 4), (8,), 1)
S('itertools.combinations', '迭代器与生成器', lambda n, k: _it(n, k, 5), (12,), 20)
S('itertools.combinations', '迭代器与生成器', lambda n, k: _it(n, k, 5), (20,), 2)
S('itertools.product', '迭代器与生成器', lambda n, k: _it(n, k, 6), (10,), 10)
S('itertools.product', '迭代器与生成器', lambda n, k: _it(n, k, 6), (30,), 1)
S('itertools.groupby', '迭代器与生成器', lambda n, k: _it(n, k, 7), (100, 1000), 1)
S('iter.reversed', '迭代器与生成器', _iter_reversed, (100, 10000, 100000))
S('iter.starmap', '迭代器与生成器', _iter_starmap, (100, 10000))


# ================================ 函数调用 ================================

def _f0():
    return 1


def _f3(a, b, c):
    return a + b + c


def _fkw(a, b=2, c=3):
    return a + b + c


def _fva(*args):
    return args[-1]


def _fvk(**kw):
    return kw['c']


def _fmix(a, *args, **kw):
    return a + args[-1] + kw['c']


def _inc(x):
    return x + 1


def _apply(f, x):
    return f(x)


def _make_closure():
    y = 10

    def g(x):
        return x + y
    return g


def _make_closure2():
    y = 10

    def mid():
        z = 5

        def g(x):
            return x + y + z
        return g
    return mid()


def _fib(n):
    if n < 2:
        return n
    return _fib(n - 1) + _fib(n - 2)


def _call(n, inner, kind):
    l10 = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10]
    g1 = _make_closure()
    g2 = _make_closure2()
    fs = [_inc, _inc, _inc, _inc]
    import functools
    p3 = functools.partial(_f3, 1, 2)
    cached = functools.lru_cache(maxsize=32)(_inc)

    def lam(x):
        return x + 1
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for i in range(n):
                    acc += _f0()
            elif kind == 1:
                for i in range(n):
                    acc += _f3(i, 2, 3)
            elif kind == 2:
                for i in range(n):
                    acc += _fkw(i, b=2, c=3)
            elif kind == 3:
                for i in range(n):
                    acc += _fkw(i)
            elif kind == 4:
                for i in range(n):
                    acc += _fva(1, 2, i)
            elif kind == 5:
                for i in range(n):
                    acc += _fvk(a=1, b=2, c=i)
            elif kind == 6:
                for i in range(n):
                    acc += _fmix(i, 2, 3, c=4)
            elif kind == 7:
                for i in range(n):
                    acc += (lambda x: x + 1)(i)
            elif kind == 8:
                for i in range(n):
                    acc += lam(i)
            elif kind == 9:
                for i in range(n):
                    acc += g1(i)
            elif kind == 10:
                for i in range(n):
                    acc += g2(i)
            elif kind == 11:
                for i in range(n):
                    acc += _apply(_inc, i)
            elif kind == 12:
                for i in range(n):
                    acc += len(l10)
            elif kind == 13:
                for i in range(n):
                    acc += isinstance(i, int)
            elif kind == 14:
                for i in range(n):
                    acc += fs[i & 3](i)
            elif kind == 15:
                for i in range(n):
                    acc += p3(i)
            else:
                for i in range(n):
                    acc += cached(i & 15)
        return acc & 0xFFFFFFFF
    return fn


def _recur(n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            acc += _fib(n)
        return acc
    return fn


_CALL_KINDS = [('noargs', 0), ('args3', 1), ('kwargs', 2), ('default', 3), ('varargs', 4), ('varkw', 5),
               ('mixed', 6), ('lambda_inline', 7), ('lambda_precall', 8), ('closure', 9), ('closure2', 10),
               ('higher_order', 11), ('builtin_len', 12), ('builtin_isinstance', 13), ('from_list', 14),
               ('partial', 15), ('lru_cache_hit', 16)]
for _name, _kind in _CALL_KINDS:
    S('call.' + _name, '函数调用', bind1(_call, _kind), (100000,))

S('call.recursion_fib', '函数调用', _recur, (20, 25), 1)


# ================================ 类与对象 ================================

class Point:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def get(self):
        return self.x

    def add(self, v):
        return self.x + v

    def sum(self):
        return self.x + self.y

    def dist(self, o):
        return (self.x - o.x) + (self.y - o.y)

    def __add__(self, o):
        return Point(self.x + o.x, self.y + o.y)

    def __getitem__(self, i):
        return self.x if i == 0 else self.y

    def __len__(self):
        return 2

    def __iter__(self):
        yield self.x
        yield self.y

    def __repr__(self):
        return 'Point(%r, %r)' % (self.x, self.y)

    def __eq__(self, o):
        return self.x == o.x and self.y == o.y

    def __call__(self):
        return self.x + self.y

    def __contains__(self, v):
        return v == self.x or v == self.y

    @classmethod
    def cm(cls, v):
        return v * 2

    @staticmethod
    def stat(v):
        return v + 1


class PSlots:
    __slots__ = ('x', 'y')

    def __init__(self, x, y):
        self.x = x
        self.y = y


class Base:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def sum(self):
        return self.x + self.y


class Child(Base):
    def sum(self):
        return super(Child, self).sum() + 1


class PProp:
    def __init__(self, x):
        self._x = x

    @property
    def x(self):
        return self._x

    @x.setter
    def x(self, v):
        self._x = v


class Ctx:
    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        return False


class MyErr(Exception):
    pass


_DCLS = {}


def _dpoint_cls():
    import dataclasses
    c = _DCLS.get('d')
    if c is None:
        @dataclasses.dataclass
        class DPoint:
            x: int
            y: int
        c = DPoint
        _DCLS['d'] = c
    return c


def _nt_cls():
    import collections
    c = _DCLS.get('nt')
    if c is None:
        c = collections.namedtuple('Point3', 'x y z')
        _DCLS['nt'] = c
    return c


def _obj(n, inner, kind):
    p = Point(3, 4)
    q = Point(3, 4)
    ps = PSlots(3, 4)
    ch = Child(3, 4)
    pp = PProp(3)
    dp = _dpoint_cls()(3, 4)
    pt = _nt_cls()(3, 4, 5)
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                objs = []
                for i in range(n):
                    objs.append(Point(i, i))
                acc += len(objs)
            elif kind == 1:
                for i in range(n):
                    acc += p.x + p.y
            elif kind == 2:
                for i in range(n):
                    p.x = i
            elif kind == 3:
                for i in range(n):
                    acc += getattr(p, 'x')
            elif kind == 4:
                for i in range(n):
                    setattr(p, 'x', i)
            elif kind == 5:
                for i in range(n):
                    acc += p.sum()
            elif kind == 6:
                for i in range(n):
                    acc += p.add(i)
            elif kind == 7:
                for i in range(n):
                    acc += p.dist(q)
            elif kind == 8:
                for i in range(n):
                    acc += pp.x
            elif kind == 9:
                for i in range(n):
                    pp.x = i
            elif kind == 10:
                for i in range(n):
                    acc += PSlots(i, i).x
            elif kind == 11:
                for i in range(n):
                    acc += ps.x
            elif kind == 12:
                for i in range(n):
                    acc += Child(i, 1).sum()
            elif kind == 13:
                for i in range(n):
                    acc += ch.sum()
            elif kind == 14:
                for i in range(n):
                    acc += (p + q).x
            elif kind == 15:
                for i in range(n):
                    acc += p[i & 1]
            elif kind == 16:
                for i in range(n):
                    acc += len(p)
            elif kind == 17:
                for i in range(n):
                    for x in p:
                        acc += x
            elif kind == 18:
                for i in range(n):
                    acc += len(repr(p))
            elif kind == 19:
                for i in range(n):
                    acc += len(str(p))
            elif kind == 20:
                for i in range(n):
                    acc += p == q
            elif kind == 21:
                for i in range(n):
                    acc += p()
            elif kind == 22:
                for i in range(n):
                    acc += 3 in p
            elif kind == 23:
                for i in range(n):
                    acc += Point.cm(i)
            elif kind == 24:
                for i in range(n):
                    acc += Point.stat(i)
            elif kind == 25:
                for i in range(n):
                    acc += isinstance(p, Point)
            elif kind == 26:
                for i in range(n):
                    acc += _dpoint_cls()(i, 1).x
            elif kind == 27:
                for i in range(n):
                    acc += dp.x
            elif kind == 28:
                for i in range(n):
                    acc += _nt_cls()(i, 1, 2).y
            elif kind == 29:
                for i in range(n):
                    acc += pt.y
            elif kind == 30:
                for i in range(n):
                    acc += (p.sum)()
            else:
                m = p.sum
                for i in range(n):
                    acc += m()
        return acc & 0xFFFFFFFF
    return fn


_OBJ_KINDS = [('create', 0, (100, 10000)), ('attr_get', 1, (100000,)), ('attr_set', 2, (100000,)),
              ('getattr', 3, (100000,)), ('setattr', 4, (100000,)), ('method_noargs', 5, (100000,)),
              ('method_args', 6, (100000,)), ('method_other', 7, (100000,)), ('property_get', 8, (100000,)),
              ('property_set', 9, (100000,)), ('slots_create', 10, (100, 10000)), ('slots_get', 11, (100000,)),
              ('inherit_create_call', 12, (100, 10000)), ('inherit_super_call', 13, (100000,)),
              ('dunder_add', 14, (100000,)), ('dunder_getitem', 15, (100000,)), ('dunder_len', 16, (100000,)),
              ('dunder_iter', 17, (10000,)), ('dunder_repr', 18, (10000,)), ('dunder_str', 19, (10000,)),
              ('dunder_eq', 20, (100000,)), ('dunder_call', 21, (100000,)), ('dunder_contains', 22, (100000,)),
              ('classmethod', 23, (100000,)), ('staticmethod', 24, (100000,)), ('isinstance', 25, (100000,)),
              ('dataclass_create', 26, (100, 10000)), ('dataclass_get', 27, (100000,)),
              ('namedtuple_create', 28, (100, 10000)), ('namedtuple_get', 29, (100000,)),
              ('bind_and_call', 30, (100000,)), ('bound_method', 31, (100000,))]
for _name, _kind, _sizes in _OBJ_KINDS:
    S('class.' + _name, '类与对象', bind1(_obj, _kind), _sizes)


# ================================ 变量访问 ================================

GV = 7


def _var(n, inner, kind):
    def fn():
        global GV
        acc = 0
        if kind == 0:
            for i in range(n):
                a = i
                b = a + 1
                acc += b
        elif kind == 1:
            for i in range(n):
                acc += GV
        elif kind == 2:
            for i in range(n):
                GV = i
            acc = GV
        else:
            for i in range(n):
                acc += math.pi > 3.0
        return acc & 0xFFFFFFFF
    return fn


S('var.local', '变量访问', lambda n, k: _var(n, k, 0), (100000,))
S('var.global_read', '变量访问', lambda n, k: _var(n, k, 1), (100000,))
S('var.global_write', '变量访问', lambda n, k: _var(n, k, 2), (100000,))
S('var.module_attr', '变量访问', lambda n, k: _var(n, k, 3), (100000,))


# ================================ 控制流 / 异常 ================================

def _flow(n, inner, kind):
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                i = 0
                while i < n:
                    acc += 1
                    i += 1
            elif kind == 1:
                for i in range(n):
                    pass
            elif kind == 2:
                for i in range(n):
                    v = i & 7
                    if v == 0:
                        acc += 1
                    elif v == 1:
                        acc += 2
                    elif v == 2:
                        acc += 3
                    elif v == 3:
                        acc += 4
                    elif v == 4:
                        acc += 5
                    elif v == 5:
                        acc += 6
                    elif v == 6:
                        acc += 7
                    else:
                        acc += 8
            elif kind == 3:
                for i in range(n):
                    acc += 1 if i & 1 else 2
            elif kind == 4:
                for i in range(n):
                    acc += (i and 2) or 3
            elif kind == 5:
                for i in range(n):
                    acc += 0 <= i <= 100
            else:
                for i in range(n):
                    if i & 1:
                        continue
                    if i > n:
                        break
                    acc += 1
        return acc & 0xFFFFFFFF
    return fn


def _flow_nested(outer, inner_n, inner):
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(outer):
                for j in range(inner_n):
                    acc += 1
        return acc
    return fn


def _exc(n, inner, kind):
    d = {'a': 1}
    l = [1, 2]
    ctx = Ctx()
    cm = None
    if kind == 11:
        import contextlib

        @contextlib.contextmanager
        def _cm():
            yield
        cm = _cm
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for i in range(n):
                    try:
                        acc += 1
                    except ValueError:
                        acc += 2
                    finally:
                        pass
            elif kind == 1:
                for i in range(n):
                    try:
                        acc += 1
                    finally:
                        pass
            elif kind == 2:
                for i in range(n):
                    try:
                        x = 1
                    except ValueError:
                        x = 2
                    else:
                        acc += x
            elif kind == 3:
                for i in range(n):
                    try:
                        raise ValueError('x')
                    except ValueError:
                        acc += 1
            elif kind == 4:
                for i in range(n):
                    try:
                        x = 1 // 0
                    except ZeroDivisionError:
                        acc += 1
            elif kind == 5:
                for i in range(n):
                    try:
                        x = d['zz']
                    except KeyError:
                        acc += 1
            elif kind == 6:
                for i in range(n):
                    try:
                        x = l[5]
                    except IndexError:
                        acc += 1
            elif kind == 7:
                for i in range(n):
                    try:
                        x = 1 + 'a'
                    except TypeError:
                        acc += 1
            elif kind == 8:
                for i in range(n):
                    try:
                        raise MyErr('x')
                    except MyErr:
                        acc += 1
            elif kind == 9:
                for i in range(n):
                    try:
                        raise ValueError(i)
                    except ValueError as e:
                        acc += e.args[0]
            elif kind == 10:
                for i in range(n):
                    with ctx:
                        acc += 1
            elif kind == 11:
                for i in range(n):
                    with cm():
                        acc += 1
            else:
                for i in range(n):
                    assert i >= 0
        return acc & 0xFFFFFFFF
    return fn


_FLOW_KINDS = [('while', 0), ('for_pass', 1), ('if_elif8', 2), ('ternary', 3), ('short_circuit', 4),
               ('chained_cmp', 5), ('break_continue', 6)]
for _name, _kind in _FLOW_KINDS:
    S('flow.' + _name, '控制流与异常', bind1(_flow, _kind), (100000,))
F('flow.nested_loop.100x1k', '控制流与异常', lambda inner: _flow_nested(100, 1000, inner))

_EXC_KINDS = [('try_no_exc', 0, (100000,)), ('try_finally', 1, (100000,)), ('try_else', 2, (100000,)),
              ('raise_valueerror', 3, (10000,)), ('zero_division', 4, (10000,)), ('keyerror', 5, (10000,)),
              ('indexerror', 6, (10000,)), ('typeerror', 7, (10000,)), ('raise_custom', 8, (10000,)),
              ('exc_args', 9, (10000,)), ('with_class', 10, (100000,)), ('with_contextmanager', 11, (10000,)),
              ('assert', 12, (100000,))]
for _name, _kind, _sizes in _EXC_KINDS:
    S('exc.' + _name, '控制流与异常', bind1(_exc, _kind), _sizes)

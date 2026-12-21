# -*- coding: utf-8 -*-
# 标准库 / 序列化 / 文件 IO / 多线程用例。
#
# 约定同 bench_cases_core：make(n, inner) 返回 fn()，fn 重复 inner 遍负载并返回校验和（int）。
# 线程用例的 fn 返回 (校验和, 实测秒数)：只计线程交互段，排除起线程 / join。
import os

import bench_kit as K
from bench_kit import S, F, Skip, bind1, bind2, clock, rints, rfloats, ikeys, records, txt, cjk, WORDS


# ================================ collections ================================

def _deque(n, inner, pushpop):
    from collections import deque
    d = deque()
    def fn():
        acc = 0
        for _ in range(inner):
            if pushpop:
                ap = d.append
                po = d.popleft
                for i in range(n):
                    ap(i)
                    acc += po()
            else:
                e = deque()
                ap = e.append
                for i in range(n):
                    ap(i)
                acc += e[-1]
        return acc & 0xFFFFFFFF
    return fn


def _defaultdict_group(n, inner):
    from collections import defaultdict
    def fn():
        acc = 0
        for _ in range(inner):
            dd = defaultdict(list)
            for i in range(n):
                dd[i % 32].append(i)
            acc += len(dd)
        return acc
    return fn


def _counter(n, inner, most):
    from collections import Counter
    vocab = [w + str(i) for w in WORDS for i in range(10)]
    words = [vocab[i] for i in rints(n, 260, 7)]
    def fn():
        acc = 0
        for _ in range(inner):
            c = Counter(words)
            acc += len(c.most_common(5)) if most else len(c)
        return acc
    return fn


S('deque.push_popleft', 'collections', lambda n, k: _deque(n, k, True), (100, 10000, 100000))
S('deque.append', 'collections', lambda n, k: _deque(n, k, False), (100, 10000, 100000))
S('defaultdict.group', 'collections', _defaultdict_group, (100, 10000))
S('counter.count', 'collections', lambda n, k: _counter(n, k, False), (100, 10000))
S('counter.most_common', 'collections', lambda n, k: _counter(n, k, True), (100, 10000))


# ================================ heapq / bisect ================================

def _heapq(n, inner, kind):
    import heapq
    src = rints(n)
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                h = []
                push = heapq.heappush
                pop = heapq.heappop
                for x in src:
                    push(h, x)
                for i in range(n):
                    acc += pop(h)
            elif kind == 1:
                l = src[:]
                heapq.heapify(l)
                acc += l[0]
            elif kind == 2:
                acc += heapq.nlargest(10, src)[-1]
        return acc & 0xFFFFFFFF
    return fn


def _bisect(n, inner, insort):
    import bisect
    src = rints(n)
    if not insort:
        srt = sorted(rints(n, 100000000, 3))
        probe = rints(10000, 100000000, 9)
        left = bisect.bisect_left
    def fn():
        acc = 0
        for _ in range(inner):
            if insort:
                l = []
                ins = bisect.insort
                for x in src:
                    ins(l, x)
                acc += l[0]
            else:
                for x in probe:
                    acc += left(srt, x)
        return acc & 0xFFFFFFFF
    return fn


S('heapq.push_pop', 'heapq/bisect', lambda n, k: _heapq(n, k, 0), (100, 1000, 10000))
S('heapq.heapify', 'heapq/bisect', lambda n, k: _heapq(n, k, 1), (100, 1000, 10000))
S('heapq.nlargest10', 'heapq/bisect', lambda n, k: _heapq(n, k, 2), (100, 1000, 10000))
S('bisect.insort', 'heapq/bisect', lambda n, k: _bisect(n, k, True), (100, 1000, 10000))
S('bisect.bisect_left', 'heapq/bisect', lambda n, k: _bisect(n, k, False), (1000, 10000), 1)


# ================================ array / struct ================================

def _array(n, inner, kind):
    from array import array
    ints = list(range(n))
    flts = rfloats(n)
    arr = array('q', list(range(1024)))
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                acc += len(array('q', ints))
            elif kind == 1:
                acc += len(array('d', flts))
            elif kind == 2:
                a = array('q', ints)
                s = 0
                for x in a:
                    s += x
                acc += s
            elif kind == 3:
                for i in range(100000):
                    acc += arr[i & 1023]
            else:
                a = array('q', bytes(8 * n))
                for i in range(n):
                    a[i] = i
                acc += a[-1]
        return acc & 0xFFFFFFFF
    return fn


def _struct(n, inner, pack):
    import struct
    buf = struct.pack('<3i', 7, 8, 9)
    pk = struct.pack
    up = struct.unpack
    def fn():
        acc = 0
        for _ in range(inner):
            if pack:
                for i in range(n):
                    acc += pk('<3i', i, i + 1, i + 2)[0]
            else:
                for i in range(n):
                    acc += up('<3i', buf)[0]
        return acc & 0xFFFFFFFF
    return fn


S('array.build_int', 'array/struct', lambda n, k: _array(n, k, 0), (100, 10000, 100000))
S('array.build_float', 'array/struct', lambda n, k: _array(n, k, 1), (100, 10000, 100000))
S('array.iter', 'array/struct', lambda n, k: _array(n, k, 2), (100, 10000, 100000))
S('array.index', 'array/struct', lambda n, k: _array(n, k, 3), (100000,))
S('array.store', 'array/struct', lambda n, k: _array(n, k, 4), (100, 10000, 100000))
S('struct.pack', 'array/struct', lambda n, k: _struct(n, k, True), (100000,))
S('struct.unpack', 'array/struct', lambda n, k: _struct(n, k, False), (100000,))


# ================================ datetime / decimal / fraction ================================

def _dt(n, inner, kind):
    import datetime
    dt = datetime.datetime(2026, 12, 21, 13, 45, 0)
    day = datetime.timedelta(days=1)
    d2 = dt + day * 40
    s = '2026-12-21 13:45:00'
    fromiso = datetime.datetime.fromisoformat
    strptime = datetime.datetime.strptime
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for i in range(n):
                    acc += len(dt.strftime('%Y-%m-%d %H:%M:%S'))
            elif kind == 1:
                for i in range(n):
                    acc += strptime(s, '%Y-%m-%d %H:%M:%S').hour
            elif kind == 2:
                for i in range(n):
                    acc += (dt + day).day
            elif kind == 3:
                for i in range(n):
                    acc += (d2 - dt).days
            elif kind == 4:
                for i in range(n):
                    acc += fromiso(s).hour
            else:
                for i in range(n):
                    acc += len(dt.isoformat())
        return acc & 0xFFFFFFFF
    return fn


S('datetime.strftime', 'datetime', lambda n, k: _dt(n, k, 0), (10000,))
S('datetime.strptime', 'datetime', lambda n, k: _dt(n, k, 1), (1000,))
S('datetime.add_timedelta', 'datetime', lambda n, k: _dt(n, k, 2), (100000,))
S('datetime.diff', 'datetime', lambda n, k: _dt(n, k, 3), (100000,))
S('datetime.fromisoformat', 'datetime', lambda n, k: _dt(n, k, 4), (10000,))
S('datetime.isoformat', 'datetime', lambda n, k: _dt(n, k, 5), (100000,))


def _dec(n, inner, kind):
    from decimal import Decimal
    a = Decimal('1.10')
    b = Decimal('3.25')
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for i in range(n):
                    acc += int(a + b)
            elif kind == 1:
                for i in range(n):
                    acc += int(a * b)
            else:
                for i in range(n):
                    acc += int(a / b)
        return acc & 0xFFFFFFFF
    return fn


def _frac(n, inner):
    from fractions import Fraction
    a = Fraction(1, 3)
    b = Fraction(2, 7)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(n):
                acc += (a + b).numerator
        return acc & 0xFFFFFFFF
    return fn


S('decimal.add', 'decimal', lambda n, k: _dec(n, k, 0), (10000,))
S('decimal.mul', 'decimal', lambda n, k: _dec(n, k, 1), (10000,))
S('decimal.div', 'decimal', lambda n, k: _dec(n, k, 2), (10000,))
S('fraction.add', 'decimal', _frac, (1000,))


# ================================ hashlib / base64 / zlib / random / statistics ================================

def _hash(n, inner, algo):
    import hashlib
    data = txt(n).encode('utf-8')
    def fn():
        acc = 0
        for _ in range(inner):
            if algo == 0:
                acc += len(hashlib.sha256(data).hexdigest())
            elif algo == 1:
                acc += len(hashlib.md5(data).hexdigest())
            else:
                acc += len(hashlib.sha1(data).hexdigest())
        return acc
    return fn


def _b64(n, inner, enc):
    import base64
    data = txt(n).encode('utf-8')
    coded = base64.b64encode(data)
    def fn():
        acc = 0
        for _ in range(inner):
            if enc:
                acc += len(base64.b64encode(data))
            else:
                acc += len(base64.b64decode(coded))
        return acc
    return fn


def _zlib(n, inner, kind):
    import zlib
    data = txt(n).encode('utf-8')
    packed = zlib.compress(data, 6)
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                acc += 1 if zlib.compress(data, 6) else 0      # 两侧压缩实现不同，不比长度
            elif kind == 1:
                acc += len(zlib.decompress(packed)) % 1000
            else:
                acc += zlib.crc32(data)
        return acc & 0xFFFFFFFF
    return fn


def _random(n, inner, kind):
    import random
    lst = list(range(10000))
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                for i in range(n):
                    acc += 1 if 0.0 <= random.random() < 1.0 else 1000   # 两侧随机序列不同，只校验范围
            elif kind == 1:
                for i in range(n):
                    acc += 1 if 1 <= random.randint(1, 100) <= 100 else 1000
            elif kind == 2:
                for i in range(n // 100 if n > 100 else 1):
                    l = lst[:]
                    random.shuffle(l)
                    acc += 1 if len(l) == 10000 else 1000
            else:
                for i in range(n):
                    acc += 1 if random.choice(lst) >= 0 else 1000
        return acc
    return fn


def _stats(n, inner, median):
    import statistics
    fs = rfloats(n)
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(10):
                if median:
                    acc += int(statistics.median(fs) * 1000)
                else:
                    acc += int(statistics.mean(fs) * 1000)
        return acc & 0xFFFFFFFF
    return fn


S('hashlib.sha256', 'hashlib', lambda n, k: _hash(n, k, 0), (1000, 100000))
S('hashlib.md5', 'hashlib', lambda n, k: _hash(n, k, 1), (1000, 100000))
S('hashlib.sha1', 'hashlib', lambda n, k: _hash(n, k, 2), (1000, 100000))
S('base64.encode', 'base64', lambda n, k: _b64(n, k, True), (1000, 100000))
S('base64.decode', 'base64', lambda n, k: _b64(n, k, False), (1000, 100000))
S('zlib.compress', 'zlib', lambda n, k: _zlib(n, k, 0), (1000, 100000))
S('zlib.decompress', 'zlib', lambda n, k: _zlib(n, k, 1), (1000, 100000))
S('zlib.crc32', 'zlib', lambda n, k: _zlib(n, k, 2), (1000, 100000))
S('random.random', 'random', lambda n, k: _random(n, k, 0), (100000,))
S('random.randint', 'random', lambda n, k: _random(n, k, 1), (100000,))
S('random.shuffle', 'random', lambda n, k: _random(n, k, 2), (1000, 10000))
S('random.choice', 'random', lambda n, k: _random(n, k, 3), (10000,))
S('statistics.mean', 'statistics', lambda n, k: _stats(n, k, False), (1000, 100000), 1)
S('statistics.median', 'statistics', lambda n, k: _stats(n, k, True), (1000, 100000), 1)


# ================================ csv / copy / io ================================

def _csv(n, inner, write):
    import csv
    import io
    rows = [['r%d' % i, str(i), str(i * 0.5), 'tag%d' % (i % 7)] for i in range(n)]
    ls = ('\r\n'.join([','.join(r) for r in rows])).splitlines()
    def fn():
        acc = 0
        for _ in range(inner):
            if write:
                sio = io.StringIO()
                csv.writer(sio).writerows(rows)
                acc += 1
            else:
                acc += sum([len(r) for r in csv.reader(ls)])
        return acc
    return fn


def _copy(n, inner, deep):
    import copy
    lst = list(range(n))
    nested = [[i, [i * 2, i * 3], (i, i + 1)] for i in range(n)]
    recs = records(n)
    def fn():
        acc = 0
        for _ in range(inner):
            if deep == 0:
                acc += len(copy.copy(lst))
            elif deep == 1:
                acc += len(copy.deepcopy(nested))
            else:
                acc += len(copy.deepcopy(recs))
        return acc
    return fn


def _io(n, inner, kind):
    import io
    ls = K.lines()[:n]
    blob = '\n'.join(ls)
    chunk = b'x' * 64
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                sio = io.StringIO()
                w = sio.write
                for line in ls:
                    w(line)
                acc += len(sio.getvalue()) % 1000
            elif kind == 1:
                b = io.BytesIO()
                for i in range(n):
                    b.write(chunk)
                acc += len(b.getvalue()) % 1000
            else:
                for line in io.StringIO(blob):
                    acc += 1
        return acc
    return fn


S('csv.writerows', 'csv/copy/io', lambda n, k: _csv(n, k, True), (100, 10000))
S('csv.reader', 'csv/copy/io', lambda n, k: _csv(n, k, False), (100, 10000))
S('copy.copy_list', 'csv/copy/io', lambda n, k: _copy(n, k, 0), (100, 10000, 100000))
S('copy.deepcopy_list', 'csv/copy/io', lambda n, k: _copy(n, k, 1), (100, 10000))
S('copy.deepcopy_records', 'csv/copy/io', lambda n, k: _copy(n, k, 2), (100, 10000))
S('io.stringio_write', 'csv/copy/io', lambda n, k: _io(n, k, 0), (100, 10000))
S('io.bytesio_write', 'csv/copy/io', lambda n, k: _io(n, k, 1), (100, 10000))
S('io.stringio_iter', 'csv/copy/io', lambda n, k: _io(n, k, 2), (100, 1000))


# ================================ JSON ================================

def _json(n, inner, pkind, op):
    import json
    if pkind == 0:
        obj = list(range(n))
    elif pkind == 1:
        obj = rfloats(n)
    elif pkind == 2:
        obj = ikeys(n)
    elif pkind == 3:
        obj = records(n)
    elif pkind == 4:
        obj = {}
        for i, k in enumerate(ikeys(n)):
            obj[k] = i
    else:
        obj = cjk(n) if pkind == 5 else txt(n)
    dumps = json.dumps
    loads = json.loads
    # 两侧显式用同一组分隔符（CPython 的默认值）：PyOnLua 的默认值是紧凑的 (',', ':')，
    # 不指定的话两边输出的字节数不同，dumps 的负载不可比。
    sep = (', ', ': ')
    s = dumps(obj, separators=sep)
    def fn():
        acc = 0
        for _ in range(inner):
            if op == 0:
                acc += 1 if dumps(obj, separators=sep) else 0            # 输出相同，不比长度
            elif op == 1:
                acc += len(loads(s)) % 1000
            elif op == 2:
                acc += 1 if dumps(obj, indent=2) else 0
            elif op == 3:
                acc += 1 if dumps(obj, sort_keys=True, separators=sep) else 0
            else:
                acc += len(loads(dumps(obj, separators=sep))) % 1000
        return acc
    return fn


_JP = [('ints', 0, (100, 10000, 100000)), ('floats', 1, (10000, 100000)), ('strs', 2, (100, 10000)),
       ('records', 3, (100, 10000)), ('dict', 4, (100, 10000, 100000)), ('cjk_text', 5, (1000, 10000)),
       ('ascii_text', 6, (1000, 100000))]
for _name, _pk, _sizes in _JP:
    S('json.dumps_' + _name, 'JSON', bind2(_json, _pk, 0), _sizes)
    S('json.loads_' + _name, 'JSON', bind2(_json, _pk, 1), _sizes)
S('json.dumps_indent_records', 'JSON', lambda n, k: _json(n, k, 3, 2), (100, 10000))
S('json.dumps_sortkeys_dict', 'JSON', lambda n, k: _json(n, k, 4, 3), (10000,))
S('json.roundtrip_records', 'JSON', lambda n, k: _json(n, k, 3, 4), (100, 10000))


# ================================ 序列化：PyOnLua serialize / CPython pickle ================================

class Rec:
    """可序列化实例：PyOnLua 的 serialize 要求自定义 __getstate__/__setstate__ + 无参构造
    （见 docs/标准库说明.md）；CPython 的 pickle 走同一套 state 协议，两侧负载对齐。"""

    def __init__(self, id=0, name='', score=0.0):
        self.id = id
        self.name = name
        self.score = score

    def __getstate__(self):
        return (self.id, self.name, self.score)

    def __setstate__(self, st):
        self.id, self.name, self.score = st


def _deep(depth):
    x = 0
    for _ in range(depth):
        x = [x]
    return x


def _ser(n, inner, pkind, op):
    if pkind == 0:
        obj = list(range(n))
    elif pkind == 1:
        obj = rfloats(n)
    elif pkind == 2:
        obj = ikeys(n)
    elif pkind == 3:
        obj = {}
        for i, k in enumerate(ikeys(n)):
            obj[k] = i
    elif pkind == 4:
        obj = bytes(n)
    elif pkind == 5:
        obj = records(n)
    elif pkind == 6:
        obj = tuple(range(n))
    elif pkind == 7:
        obj = [K.BIG128 + i for i in range(n)]
    elif pkind == 8:
        obj = _deep(200)
    elif pkind == 9:
        obj = {'a': 1, 'b': 'x', 'c': 2.5, 'd': [1, 2], 'e': {'f': 1}, 'g': True, 'h': None}
    elif pkind == 11:
        if K.PYLUA:
            import serialize
            serialize.register(Rec)
        obj = [Rec(i, 'name%d' % i, i * 0.5) for i in range(n)]
    else:
        obj = [[i, i + 1, i + 2] for i in range(n)]
    dumps = K.ser_dumps
    loads = K.ser_loads
    s = dumps(obj)
    def fn():
        acc = 0
        for _ in range(inner):
            if op == 0:
                acc += 1 if dumps(obj) else 0
            else:
                acc += len(loads(s if op == 1 else dumps(obj)))
        return acc
    return fn


_SP = [('ints', 0, (10000, 100000)), ('floats', 1, (100000,)), ('strs', 2, (10000,)),
       ('dict', 3, (10000, 100000)), ('bytes', 4, (65536, 1000000)), ('records', 5, (1000, 10000)),
       ('tuple', 6, (100000,)), ('bigints', 7, (1000,)), ('smalllists', 10, (10000,)),
       ('instances', 11, (1000, 10000))]
for _name, _pk, _sizes in _SP:
    S('ser.dumps_' + _name, '序列化', bind2(_ser, _pk, 0), _sizes)
    S('ser.loads_' + _name, '序列化', bind2(_ser, _pk, 1), _sizes)
F('ser.dumps_small', '序列化', lambda inner: _ser(1, inner, 9, 0), 200)
F('ser.loads_small', '序列化', lambda inner: _ser(1, inner, 9, 1), 200)
F('ser.dumps_deep200', '序列化', lambda inner: _ser(1, inner, 8, 0), 200)
F('ser.loads_deep200', '序列化', lambda inner: _ser(1, inner, 8, 1), 200)
S('ser.roundtrip_records', '序列化', lambda n, k: _ser(n, k, 5, 2), (1000, 10000))
S('ser.roundtrip_bytes', '序列化', lambda n, k: _ser(n, k, 4, 2), (1000000,))


# ================================ 文件 IO ================================

def _file(nlines, inner, kind):
    ls = K.lines()[:nlines]
    data = ''.join(ls).encode('utf-8')
    path = os.path.join(K.tmpdir(), 'bench_%s_%d.tmp' % (K.PID, kind))
    if kind in (1, 2, 4, 5):       # 读类用例：先落一份文件
        with open(path, 'wb') as f:
            f.write(data)
    def fn():
        acc = 0
        for _ in range(inner):
            if kind == 0:
                with open(path, 'w', encoding='utf-8') as f:
                    f.writelines(ls)
                acc += 1
            elif kind == 1:
                with open(path, 'r', encoding='utf-8') as f:
                    acc += len(f.read()) % 1000
            elif kind == 2:
                with open(path, 'r', encoding='utf-8') as f:
                    acc += len(f.readlines())
            elif kind == 3:
                with open(path, 'wb') as f:
                    f.write(data)
                acc += 1
            elif kind == 4:
                with open(path, 'rb') as f:
                    acc += len(f.read()) % 1000
            elif kind == 5:
                with open(path, 'r', encoding='utf-8') as f:
                    for line in f:
                        acc += 1
            else:
                with open(path, 'w', encoding='utf-8') as f:
                    for i in range(nlines):
                        print('line', i, 'x' * 90, file=f)
                acc += 1
        return acc
    return fn


_FK = [('write_text', 0), ('read_text', 1), ('readlines', 2), ('write_bin', 3),
       ('read_bin', 4), ('iter_lines', 5), ('print_to_file', 6)]
for _name, _kind in _FK:
    S('file.' + _name, '文件IO', bind1(_file, _kind), (1000, 10000))


# ================================ 多线程 ================================
# 两侧线程模型不同：PyOnLua 每线程独立 VM、数据经 serialize 拷贝；CPython 共享内存 GIL 线程。
# 对应关系见报告“线程与序列化口径”一节。

def _th_spawn(nth, inner, with_args):
    """批量：先起 nth 个线程，再逐个 join。"""
    def fn():
        acc = 0
        for _ in range(inner):
            hs = []
            for i in range(nth):
                if with_args:
                    hs.append(K.th_spawn('echo_args', args=(i, 7, 'hello')))
                else:
                    hs.append(K.th_spawn('nop'))
            for t in hs:
                acc += K.th_join(t)
        return acc
    return fn


def _th_spawn_seq(nth, inner):
    """顺序：起一个立刻 join 一个，再起下一个（线程创建→回收的单次延迟）。"""
    def fn():
        acc = 0
        for _ in range(inner):
            for i in range(nth):
                t = K.th_spawn('nop')
                acc += K.th_join(t)
        return acc
    return fn


CPU_N = 100000     # 并行计算用例每线程的迭代数


def _th_cpu(nth, inner):
    """起 nth 个线程各算一遍、全部 join：含每线程新建 VM 的开销。"""
    def fn():
        acc = 0
        for _ in range(inner):
            hs = [K.th_spawn('cpu', args=(CPU_N,)) for _ in range(nth)]
            for t in hs:
                acc += K.th_join(t)
        return acc & 0xFFFFFFFF
    return fn


def _th_cpu_pool(nth, inner):
    """预启动 nth 个 worker，等全部就绪后发“开跑”再收结果：只计并行计算段，排除起线程开销。"""
    def fn():
        acc = 0
        total = 0.0
        for _ in range(inner):
            ch_go, ch_back = K.th_pair()
            hs = [K.th_spawn('cpu_pool', channels=(ch_go, ch_back), args=(CPU_N,)) for _ in range(nth)]
            for _ in range(nth):
                K.th_recv(ch_back)
            t0 = clock()
            for _ in range(nth):
                K.th_send(ch_go, 1)
            for _ in range(nth):
                acc += K.th_recv(ch_back)
            total += clock() - t0
            for t in hs:
                K.th_join(t)
        return acc & 0xFFFFFFFF, total
    return fn


def _payload(kind, size):
    if kind == 'int':
        return 1234567
    if kind == 'str':
        return 'x' * size
    if kind == 'bytes':
        return bytes(size)
    if kind == 'list':
        return list(range(size))
    if kind == 'dict':
        d = {}
        for i, k in enumerate(ikeys(size)):
            d[k] = i
        return d
    return records(size)


def _th_channel(kind, size, nmsgs, inner, mode):
    if mode == 'ref' and K.PYLUA:
        raise Skip('PyOnLua 线程间不能传引用（每线程独立 VM）：只能经 channel 序列化拷贝或 thread_shared 共享区')
    payload = _payload(kind, size)
    def fn():
        acc = 0
        total = 0.0
        for _ in range(inner):
            ch_data, ch_back = K.th_pair()
            t = K.th_spawn('sink', channels=(ch_data, ch_back), args=(nmsgs, mode))
            ready = K.th_recv(ch_back)
            t0 = clock()
            for i in range(nmsgs):
                K.th_send_copy(ch_data, payload, mode)
            done = K.th_recv(ch_back)
            total += clock() - t0
            acc += ready + done + K.th_join(t)
        return acc, total
    return fn


def _th_sharedq(size, nmsgs, inner, bounded):
    """共享队列传 bytes。bounded=True 容量 64（生产者会等消费者腾位）；
    bounded=False 容量大于消息数（永不阻塞，只剩入队拷贝 + 出队拷贝）。"""
    cap = 64 if bounded else nmsgs + 1
    def fn():
        acc = 0
        total = 0.0
        for _ in range(inner):
            data = bytes(size)
            if K.PYLUA:
                q = K.ts.queue(cap, size)
                qid = K.ts.id(q)
            else:
                q = K.queue.Queue(maxsize=cap if bounded else 0)
                qid = q
            ch_back = K.th_channel()
            t = K.th_spawn('shared_sink', channels=(ch_back,), args=(qid, nmsgs))
            ready = K.th_recv(ch_back)
            t0 = clock()
            for i in range(nmsgs):
                q.put(data)
            done = K.th_recv(ch_back)
            total += clock() - t0
            acc += ready + done + K.th_join(t)
        return acc, total
    return fn


def _th_result(kind, size, inner):
    payload = _payload(kind, size)
    def fn():
        acc = 0
        for _ in range(inner):
            ch = K.th_channel()
            if K.PYLUA:
                arg = payload
            else:
                arg = K.pickle.dumps(payload)
            t = K.th_spawn('ret', channels=(ch,), args=('copy', arg))
            r = K.th_result(t, ch)
            acc += r if isinstance(r, int) else len(r)
        return acc
    return fn


def _th_shared_array(nth, inner, kind):
    """10 万个 int64 的共享数组，nth 个线程各处理自己那段。worker 就绪后发“开跑”，只计“开跑 → 全部回送”
    （就绪后直接计时的写法在 CPython 的 GIL 下无效：主线程拿不到 GIL，恢复时工作线程已经算完）。"""
    N = 100000
    def fn():
        acc = 0
        total = 0.0
        for _ in range(inner):
            if K.PYLUA:
                a = K.ts.id(K.ts.array('q', N))
            else:
                a = K.array.array('q', bytes(8 * N))
            ch_go, ch_back = K.th_pair()
            hs = [K.th_spawn('arr_write' if kind == 0 else 'arr_read', channels=(ch_go, ch_back),
                             args=(a, part, nth, N)) for part in range(nth)]
            for _ in range(nth):
                K.th_recv(ch_back)
            t0 = clock()
            for _ in range(nth):
                K.th_send(ch_go, 1)
            for _ in range(nth):
                acc += K.th_recv(ch_back)
            total += clock() - t0
            for t in hs:
                K.th_join(t)
        return acc & 0xFFFFFFFF, total
    return fn


def _tsq_enq(size, nmsgs, inner):
    """共享队列入队：本线程连放 nmsgs 条 size 字节消息，容量充足不阻塞 —— 纯入队拷贝成本。"""
    def fn():
        acc = 0
        total = 0.0
        for _ in range(inner):
            data = bytes(size)
            if K.PYLUA:
                q = K.ts.queue(nmsgs + 1, size)
                put = q.put
            else:
                q = K.queue.Queue()
                put = q.put
            t0 = clock()
            for i in range(nmsgs):
                put(data)
            total += clock() - t0
            acc += 1
        return acc, total
    return fn


def _tsq_deq(size, nmsgs, inner):
    """共享队列出队：先把 nmsgs 条消息放满，再全部取出 —— 纯出队拷贝成本。"""
    def fn():
        acc = 0
        for _ in range(inner):
            data = bytes(size)
            if K.PYLUA:
                q = K.ts.queue(nmsgs + 1, size)
            else:
                q = K.queue.Queue()
            for i in range(nmsgs):
                q.put(data)
            t0 = clock()
            if K.PYLUA:
                for i in range(nmsgs):
                    acc += len(q.recv(60.0))
            else:
                get = q.get
                for i in range(nmsgs):
                    acc += len(get())
            total = clock() - t0
        return acc, total
    return fn


def _th_pingpong(n, inner):
    def fn():
        acc = 0
        total = 0.0
        for _ in range(inner):
            ch_a, ch_b = K.th_pair()
            t = K.th_spawn('pong', channels=(ch_a, ch_b), args=(n,))
            t0 = clock()
            for i in range(n):
                K.th_send(ch_a, i)
                acc += K.th_recv(ch_b)
            total += clock() - t0
            acc += K.th_join(t)
        return acc, total
    return fn


def _chan_reg(kind, size, nmsgs, mode):
    return lambda inner: _th_channel(kind, size, nmsgs, inner, mode)


def _sharedq_reg(size, nmsgs, how):
    """how: True=有界（容量 64）/ False=容量充足不阻塞 / 'enq'=纯入队 / 'deq'=纯出队。"""
    if how == 'enq':
        return lambda inner: _tsq_enq(size, nmsgs, inner)
    if how == 'deq':
        return lambda inner: _tsq_deq(size, nmsgs, inner)
    return lambda inner: _th_sharedq(size, nmsgs, inner, how)


def _result_reg(kind, size):
    return lambda inner: _th_result(kind, size, inner)


S('thread.spawn_join', '多线程', lambda n, k: _th_spawn(n, k, False), (1, 10, 100), 5)
S('thread.spawn_join_seq', '多线程', _th_spawn_seq, (1, 10, 100), 1)
S('thread.spawn_join_args', '多线程', lambda n, k: _th_spawn(n, k, True), (1, 10, 100), 5)
S('thread.cpu_parallel', '多线程', _th_cpu, (1, 2, 4, 8), 1)
S('thread.cpu_pool', '多线程', _th_cpu_pool, (1, 2, 4, 8), 3)

_CH = [('int', 'int', 0, 1000), ('str1k', 'str', 1024, 100), ('bytes64k', 'bytes', 65536, 20),
       ('list10k', 'list', 10000, 20), ('dict10k', 'dict', 10000, 20), ('recs1k', 'recs', 1000, 10)]
for _name, _kind, _size, _nmsgs in _CH:
    F('thread.channel_copy.%s.%dmsgs' % (_name, _nmsgs), '多线程', _chan_reg(_kind, _size, _nmsgs, 'copy'), 3)
    F('thread.queue_ref.%s.%dmsgs' % (_name, _nmsgs), '多线程', _chan_reg(_kind, _size, _nmsgs, 'ref'), 3)

_SQ = [(1024, 1000), (65536, 20), (1000000, 5)]
for _size, _nmsgs in _SQ:
    F('thread.sharedq_enq.%s.%dmsgs' % (K.label(_size), _nmsgs), '多线程',
      _sharedq_reg(_size, _nmsgs, 'enq'), 3)
    F('thread.sharedq_deq.%s.%dmsgs' % (K.label(_size), _nmsgs), '多线程',
      _sharedq_reg(_size, _nmsgs, 'deq'), 3)
    F('thread.sharedq_bytes.%s.%dmsgs' % (K.label(_size), _nmsgs), '多线程', _sharedq_reg(_size, _nmsgs, True), 3)
    F('thread.sharedq_nowait_bytes.%s.%dmsgs' % (K.label(_size), _nmsgs), '多线程',
      _sharedq_reg(_size, _nmsgs, False), 3)

for _name, _kind, _size in [('bytes64k', 'bytes', 65536), ('list10k', 'list', 10000), ('recs1k', 'recs', 1000)]:
    F('thread.result_copy.' + _name, '多线程', _result_reg(_kind, _size), 3)

S('thread.shared_array_write', '多线程', lambda n, k: _th_shared_array(n, k, 0), (1, 4), 3)
S('thread.shared_array_read', '多线程', lambda n, k: _th_shared_array(n, k, 1), (1, 4), 3)
F('thread.pingpong.100', '多线程', lambda inner: _th_pingpong(100, inner), 3)

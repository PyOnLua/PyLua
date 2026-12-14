// 自动生成：本轮修复的回归用例源码（tests/test_all.cpp include）

static const char* kRegressMemory = R"PYLUA(# memoryview / array
b = bytearray(b'abcdef')
m = memoryview(b)
m[::-1] = b'123456'
assert bytes(b) == b'654321'
assert (memoryview(bytearray(b'a')) == 'a') is False

b2 = bytearray(16)
mi = memoryview(b2).cast('i')
mi[0] = 1
mi[1] = 2
mi[2] = 3
mi[3] = 4
mi[1:3] = mi[0:2]
assert list(mi) == [1, 1, 2, 4]
mi[::-1] = mi
assert list(mi) == [4, 2, 1, 1]

mv = memoryview(bytes(range(12))).cast('B', (3, 4))
n = mv[::2]
assert hash(n) == hash(bytes([0, 1, 2, 3, 8, 9, 10, 11]))

from array import array
a = array('i', [0, 1, 2, 3])
a[1:2] = a
assert list(a) == [0, 0, 1, 2, 3, 2, 3]
a = array('i')
a.reverse()
assert list(a) == []
a = array('i', [1, 2, 3])


def gg():
    yield 9
    while len(a):
        a.pop()
    yield 8


a[0:1] = gg()
assert list(a) == [9, 8]


class X:
    def __eq__(self, other):
        while len(a):
            a.pop()
        return True


a = array('i', [1, 2, 3])
try:
    a.remove(X())
    assert False
except ValueError:
    pass
assert list(a) == []

import ctypes
try:
    ctypes.create_string_buffer(b'hello', 3)
    assert False
except ValueError:
    pass
try:
    (ctypes.c_char * 2)(b'abc')
    assert False
except ValueError:
    pass
)PYLUA";

static const char* kRegressControl = R"PYLUA(# control flow
def f(v):
    match v:
        case [x, *mid, y]:
            return (x, mid, y)


assert f([10, 20, 30, 40]) == (10, [20, 30], 40)


def h(mode):
    log = []
    try:
        try:
            if mode == 1 or mode == 3:
                raise ValueError()
        except ValueError:
            if mode == 1:
                raise RuntimeError('except')
        else:
            if mode == 2:
                raise RuntimeError('else')
        finally:
            log.append('fin')
    except RuntimeError as e:
        return ('caught', str(e), log)
    return ('ok', log)


assert h(0) == ('ok', ['fin'])
assert h(1) == ('caught', 'except', ['fin'])
assert h(2) == ('caught', 'else', ['fin'])


def zz():
    r = [(q := i) for i in range(2) if (lambda: i)]
    return q, r


assert zz()[0] == 1 and 'q' not in globals()


def gen():
    yield 1
    raise StopIteration


try:
    list(gen())
    assert False
except RuntimeError:
    pass
seen = False
try:
    for v in gen():
        seen = True
except RuntimeError:
    pass
assert seen


class A:
    def __repr__(self):
        return self


try:
    repr(A())
    assert False
except TypeError:
    pass


def tail(n, acc=0):
    if n == 0:
        return acc
    return tail(n - 1, acc + n)


assert tail(50000) == 1250025000


def ann(x: int) -> str:
    return str(x)


assert ann.__annotations__['x'] is int
assert ann.__code__ is not None

# C-17：f-string 子表达式 arena 反复编译（独立编译单元，不应崩溃/累积）
for _i in range(50):
    exec("ff = f'{1 + 1}'")
assert ff == '2'
)PYLUA";

static const char* kRegressRuntime = R"PYLUA(# runtime semantics
from functools import lru_cache


@lru_cache(8)
def lf(n):
    return n * 2


assert lf(3) == 6 and lf.cache_info()[2] == 8


@lru_cache(maxsize=0)
def lg(n):
    return n


lg(1)
lg(1)
assert lg.cache_info()[3] == 0


@lru_cache(maxsize=128)
def fib(n):
    return n if n < 2 else fib(n - 1) + fib(n - 2)


assert fib(15) == 610 and fib.cache_info()[3] > 0
assert sum(filter(lambda x: False, range(100000))) == 0
assert round(9223372036854775807, -1) == 9223372036854775810
assert round(-9223372036854775808, -1) == -9223372036854775810
import math
assert math.floor(9.25e18) == 9250000000000000000
assert len(str(math.factorial(100))) == 158  # P-10：大整数累乘安全点回收后仍正确
assert math.factorial(100) % 10 ** 24 == 0 and math.factorial(100) % 10 ** 25 != 0
from decimal import Decimal
assert hash(Decimal('100000000000000000000000.0')) == hash(10 ** 23)
assert hash(Decimal('1E2000000')) == hash(10 ** 2000000)
d = {1: 2}
assert (1, 2) in d.items() and ((1, 3) in d.items()) is False
assert int('ff', 16) == 255 and int('777', 8) == 511 and int('101', 2) == 5
assert int('z', 36) == 35 and int('0x10', 0) == 16 and int('-ff', 16) == -255
assert int('9' * 100) == 10 ** 100 - 1
assert 'ΟΣ'.lower() == 'ος' and 'ΣΣ'.lower() == 'σς'
assert 'ΟΣ'.title() == 'Ος'
import re
assert re.search(r'(?<=abc)d', 'abcd') is not None
assert re.search(r'(?<=abc)d', 'xbc') is None
assert re.search(r'(?<=ab{2})c', 'abbc') is not None
import serialize
try:
    serialize.loads(b'\x05')
    assert False
except ValueError:
    pass
)PYLUA";

static const char* kRegressStdlib = R"PYLUA(# stdlib
from decimal import Decimal
import io
s = io.StringIO('ab')
s.write('12345')
s.seek(0)
assert s.read() == '12345'

import itertools
assert list(itertools.islice(range(10), 2, 5)) == [2, 3, 4]
assert list(itertools.islice(range(10), 2, 8, 2)) == [2, 4, 6]

from datetime import datetime, timedelta, timezone
tz = timezone(timedelta(hours=8))
dd = datetime(2020, 1, 1, 12, 0, 0, tzinfo=tz)
assert (dd + timedelta(hours=1)).hour == 13
assert datetime(2020, 1, 1) == datetime(2020, 1, 1)
assert hash(datetime(2020, 1, 1)) == hash(datetime(2020, 1, 1))
assert abs(datetime.fromtimestamp(-1).timestamp() + 1) < 1e-9
assert datetime.fromtimestamp(-0.5).microsecond == 500000
assert format(Decimal('-1.5'), '') == '-1.5'

from functools import total_ordering


@total_ordering
class G:
    def __init__(self, v):
        self.v = v
    def __eq__(self, o):
        return self.v == o.v
    def __ge__(self, o):
        return self.v >= o.v


assert (G(2) > G(1)) and (G(1) > G(2)) is False and (G(1) < G(2))

from contextlib import ExitStack
log = []
st = ExitStack()
st.push(lambda: log.append(1))
with st:
    pass
assert log == [1]

import cProfile
p = cProfile.Profile()
d2 = {}
p.runctx('pp = 5', d2, d2)
assert d2['pp'] == 5

from collections.abc import Callable, MutableMapping
assert str(Callable[[int], str]).startswith('collections.abc.Callable')


class MM(MutableMapping):
    def __init__(self):
        self.d = {}
    def __getitem__(self, k):
        return self.d[k]
    def __setitem__(self, k, v):
        self.d[k] = v
    def __delitem__(self, k):
        del self.d[k]
    def __iter__(self):
        return iter(self.d)
    def __len__(self):
        return len(self.d)


mm = MM()
mm['a'] = 1
assert mm.pop('a') == 1 and mm.pop('x', 9) == 9

assert list[int]([1, 2]) == [1, 2]
assert getattr(list[int], '__unpacked__') is False

from collections import deque, namedtuple, OrderedDict
assert list(deque(range(5), maxlen=3)) == [2, 3, 4]
dq = deque(maxlen=0)
dq.append(1)
assert list(dq) == []
P = namedtuple('P', 'x y', defaults=(5, 6))
assert tuple(P()) == (5, 6) and tuple(P(x=2, y=3)) == (2, 3)
od = OrderedDict()
od['a'] = 1
od['b'] = 2
od['c'] = 3
od.move_to_end('c', last=False)
assert list(od.keys()) == ['c', 'a', 'b']
od2 = OrderedDict()
od2['x'] = 1
od2['y'] = 2
assert od2.popitem() == ('y', 2)
od2['z'] = 3
assert od2.popitem(last=False) == ('x', 1)

import heapq
assert list(heapq.merge([3, 1], [4, 2], reverse=True)) == [4, 3, 2, 1]
assert list(heapq.merge([2, 1], [2, 0], reverse=True)) == [2, 2, 1, 0]

from pathlib import Path
pp = Path('a/b/c')
assert str(pp.parent) == 'a/b' and str(pp.parent.parent) == 'a'
assert str(Path('a').parent) == '.'

import csv
cbuf = io.StringIO()
cw = csv.DictWriter(cbuf, fieldnames=['a', 'b'])
cw.writeheader()
cw.writerow({'a': 1, 'b': 2})
assert cbuf.getvalue().startswith('a,b')
try:
    cw.writerow({'a': 1, 'z': 9})
    assert False
except ValueError:
    pass

from enum import IntEnum, Flag


class IE(IntEnum):
    A = 1
    B = 2


assert IE.A + IE.B == 3 and 1 + IE.A == 2


class FL(Flag):
    R = 1
    G = 2


assert (FL.R | FL.R) == FL.R and (FL.R | FL.G) == (FL.R | FL.G)

import inspect


class IA:
    x = 1


ia = IA()
ia.x = 2
assert inspect.getattr_static(ia, 'x') == 2 and inspect.getattr_static(IA, 'x') == 1

import warnings
with warnings.catch_warnings(record=True) as w:
    warnings.warn('hello')
    warnings.warn('world')
assert len(w) == 2 and w[0].message == 'hello'

import gzip, zipfile, os
import ctypes


class Point(ctypes.Structure):
    _fields_ = [('x', ctypes.c_int), ('y', ctypes.c_int)]


pt = Point(x=3, y=4)
assert pt.x == 3 and pt.y == 4


class SubPoint(Point):
    _fields_ = [('z', ctypes.c_double)]


assert ctypes.sizeof(SubPoint) > ctypes.sizeof(Point)
ci = ctypes.c_int(5)
pci = ctypes.cast(ctypes.byref(ci), ctypes.POINTER(ctypes.c_int))
assert pci[0] == 5
assert ctypes.cast(123, ctypes.c_void_p).value == 123

import typing
T0 = typing.TypeVar('T0')
T1 = typing.TypeVar('T1', default=None)
assert T0.has_default() is False and T1.has_default() and T1.__default__ is None


def tf(x: list[int]) -> str:
    return 'x'


assert typing.get_type_hints(tf)['x'] == list[int]

base = 'build/tmp/regress_s16'
try:
    os.mkdir(base)
except OSError:
    pass
gzp = base + '/a.gz'
gf = gzip.open(gzp, 'wb')
gf.write(b'hello gzip')
gf.close()
gr = gzip.open(gzp, 'rb')
assert gr.read() == b'hello gzip'
gr.close()
zp = base + '/a.zip'
zf = zipfile.ZipFile(zp, 'w')
zf.writestr('x.txt', 'payload')
zf.close()
zf = zipfile.ZipFile(zp, 'r')
assert zf.read('x.txt') == b'payload'
zf.close()

from pathlib import Path
pd = Path('build/tmp/regress_mkdir')
pd.mkdir(parents=True, exist_ok=True)
try:
    pd.mkdir(parents=True)
    assert False
except FileExistsError:
    pass

import logging
Path('build/tmp/regress_log').mkdir(parents=True, exist_ok=True)
lfh = logging.RotatingFileHandler('build/tmp/regress_log/app.log', maxBytes=20, backupCount=2)
lfh.emit(logging.LogRecord('x', logging.INFO, 'p.py', 1, 'a' * 15, (), None))
lfh.emit(logging.LogRecord('x', logging.INFO, 'p.py', 1, 'b' * 15, (), None))
assert os.path.exists('build/tmp/regress_log/app.log.1')

# astuple 不改容器类型（CPython 同）：list 仍是 list、dict 的键值递归但仍是 dict；只有 dataclass 本身转 tuple
from dataclasses import dataclass, astuple, asdict


@dataclass
class _DInner:
    a: int
    b: list


@dataclass
class _DOuter:
    x: int
    y: list
    z: tuple
    d: dict
    inner: _DInner


_do = _DOuter(1, [2, 3], (4, [5]), {'a': [6]}, _DInner(7, [8]))
_t = astuple(_do)
assert _t == (1, [2, 3], (4, [5]), {'a': [6]}, (7, [8]))
assert type(_t[1]) is list and type(_t[3]) is dict and type(_t[4]) is tuple and type(_t[4][1]) is list
assert type(_t[2][1]) is list
assert asdict(_do) == {'x': 1, 'y': [2, 3], 'z': (4, [5]), 'd': {'a': [6]}, 'inner': {'a': 7, 'b': [8]}}

# base85 对 memoryview：a85encode(pad=True) 的补零拼接、a85decode(adobe=True) 的框剥离此前抛异常
import base64
_mv85 = memoryview(b'hello')
assert base64.a85encode(_mv85) == b'BOu!rDZ'
assert base64.a85encode(memoryview(b'hello!!!'), pad=True) == b'BOu!rD]p8I'
assert base64.a85encode(_mv85, pad=True) == b'BOu!rDZBb;'
assert base64.a85decode(memoryview(b'87cURD]i,"Ebo80')) == b'Hello World!'
assert base64.a85decode(memoryview(b'<~87cURD]i,"Ebo80~>'), adobe=True) == b'Hello World!'
try:
    base64.a85decode(memoryview(b'87cURD]i,"Ebo80'), adobe=True)
    assert False
except ValueError:
    pass
)PYLUA";

// from 包 import 子模块（回归）：`from pkg.sub import deep` 此前直接取模块属性，子模块尚未导入时
// 报 AttributeError；CPython 的 IMPORT_FROM 在属性缺失且模块为包时回退导入子模块。
// 夹具包落 build/tmp/_relimp（每次重写源码；邻位 .plc 因更旧自动重编）
static const char* kRegressImportFrom = R"PYLUA(# ---- from 包 import 子模块 ----
import os
import sys

_base = 'build/tmp/_relimp'
for _d in (_base, _base + '/pkg', _base + '/pkg/sub'):
    try:
        os.mkdir(_d)
    except OSError:
        pass

_files = {
    'pkg/__init__.pyl': "NAME = 'pkg'\n",
    'pkg/sibling.pyl': "NAME = 'sibling'\n",
    'pkg/sub/__init__.pyl': "NAME = 'sub'\n",
    'pkg/sub/deep.pyl': "NAME = 'deep'\n",
    'pkg/mod.pyl': "NAME = 'mod'\n",
}
for _k, _v in _files.items():
    with open(_base + '/' + _k, 'w') as _f:
        _f.write(_v)

sys.path.insert(0, _base)
from pkg.sub import deep             # 孙子模块：属性尚不存在 → 回退导入
assert deep.NAME == 'deep'
from pkg import mod, sibling as sib  # 一条语句多个名字
assert mod.NAME == 'mod' and sib.NAME == 'sibling'
import pkg
assert pkg.mod is mod and pkg.sub.deep is deep  # 父包挂接照常
try:
    from pkg import nosuch
    assert False
except AttributeError:
    pass
)PYLUA";

// 相对导入（回归）：函数体/类体/生成器帧里的相对导入曾按 __main__ 解析而失败（嵌套 Proto 不带
// module_name，定基只看当前帧）；越级相对导入与 __main__ 里的相对导入曾静默回落成顶层导入。
// 夹具包落 build/tmp/_relimp_rel（与 kRegressImportFrom 的夹具分目录：同进程内毫秒级重写同名源码
// 会落在邻位 .plc 的同一时间戳粒度里，被当成新鲜缓存）
static const char* kRegressImport = R"PYLUA(# ---- 相对导入 ----
import os
import sys

_base = 'build/tmp/_relimp_rel'
for _d in (_base, _base + '/pkg', _base + '/pkg/sub'):
    try:
        os.mkdir(_d)
    except OSError:
        pass

_files = {
    'pkg/__init__.pyl': "NAME = 'pkg'\n",
    'pkg/sibling.pyl': "NAME = 'sibling'\n",
    'pkg/sub/__init__.pyl': "NAME = 'sub'\n",
    'pkg/sub/deep.pyl': (
        "def legal():\n"
        "    from .. import sub\n"
        "    from ..sub import deep\n"
        "    return (sub.NAME, deep.NAME)\n"
        "\n"
        "def beyond():\n"
        "    try:\n"
        "        from ... import os\n"
        "    except ImportError:\n"
        "        return 'ImportError'\n"
        "    return 'ok'\n"
        "\n"
        "NAME = 'deep'\n"
        "R2 = (legal(), beyond())\n"),
    'pkg/mod.pyl': (
        "from . import sibling\n"
        "\n"
        "def f():\n"
        "    from . import sibling as s\n"
        "    return s.NAME\n"
        "\n"
        "def g():\n"
        "    from .sibling import NAME\n"
        "    return NAME\n"
        "\n"
        "def h():\n"
        "    from .sub import deep\n"
        "    return deep.NAME\n"
        "\n"
        "class C:\n"
        "    from . import sibling as s2\n"
        "    v = s2.NAME\n"
        "\n"
        "def beyond():\n"
        "    try:\n"
        "        from .. import os\n"
        "    except ImportError:\n"
        "        return 'ImportError'\n"
        "    return 'ok'\n"
        "\n"
        "def gen():\n"
        "    from . import sibling as s3\n"
        "    yield s3.NAME\n"
        "\n"
        "def deep2():\n"
        "    def inner():\n"
        "        from .sub import deep\n"
        "        return deep.NAME\n"
        "    return inner()\n"
        "\n"
        "def called_from_main():\n"
        "    from . import sibling as s4\n"
        "    return s4.NAME\n"
        "\n"
        "R = (sibling.NAME, f(), g(), h(), C.v, beyond(), list(gen()), deep2())\n"),
}
for _k, _v in _files.items():
    with open(_base + '/' + _k, 'w') as _f:
        _f.write(_v)

sys.path.insert(0, _base)
try:
    from . import os as _o          # __main__：没有已知父包
    _main = 'ok'
except ImportError:
    _main = 'ImportError'
assert _main == 'ImportError'

import pkg.mod
import pkg.sub.deep
assert pkg.mod.R == ('sibling', 'sibling', 'sibling', 'deep', 'sibling', 'ImportError', ['sibling'], 'deep')
assert pkg.mod.called_from_main() == 'sibling'   # 调用方帧在 __main__：基包仍取被调函数所属模块
assert pkg.sub.deep.R2 == (('sub', 'deep'), 'ImportError')
)PYLUA";

// f-string 内海象（回归）：f-string 子表达式在 AST 里是源码串，作用域分析此前不下钻——其中的
// 海象目标不进包含作用域：函数内被写成全局（泄漏到 globals），推导式里同样泄漏且不走回落路径
static const char* kRegressFstring = R"PYLUA(# ---- f-string 内海象 ----
def _fw1():
    s = f"{(n1 := 1)}"
    return s, n1


def _fw2():
    r = [f"{(n2 := x)}" for x in (1, 2, 3)]
    return r, n2


def _fw3(xs):
    # 回落路径（内嵌生成器表达式）：海象目标经 upvalue 绑回包含作用域
    return [f"{(n3 := x)}{[y for y in (x,)]}" for x in xs], n3


def _fw4(c):
    return [x for x in c if f"{(n4 := x)}"], n4


def _fw5():
    return f"{(n5 := 2)} {n5 * 3}"


def _fw6():
    return f"{f'{(n6 := 4)}'}", n6


def _fw7():
    # f-string 内的 lambda / 生成器同样触发推导式回落
    return [f"{(lambda v: v)(x)}" for x in (1,)], [f"{[y for y in (x,)]}" for x in (2,)]


def _fw8():
    def inner():
        return f"{(n7 := 8)}"
    return inner(), n7


def _fw10(c):
    n9 = 0
    r = [f"{(n9 := x)}" for x in c]
    return r, n9


def _fw12():
    return f"{[(n10 := 5)] + [n10]}", n10


assert _fw1() == ('1', 1)
assert _fw2() == (['1', '2', '3'], 3)
assert _fw3((1, 2)) == (['1[1]', '2[2]'], 2)
assert _fw4((0, 1, 2)) == ([0, 1, 2], 2)
assert _fw5() == '2 6'
assert _fw6() == ('4', 4)
assert _fw7() == (['1'], ['[2]'])
assert _fw10((3, 4)) == (['3', '4'], 4)
assert _fw12() == ('[5, 5]', 5)
try:
    _fw8()          # 嵌套函数里的海象目标是它自己的局部，外层读不到
    assert False
except NameError:
    pass
for _name in ('n1', 'n2', 'n3', 'n4', 'n5', 'n6', 'n7', 'n9', 'n10'):
    assert _name not in globals(), _name
)PYLUA";

static const char* kRegressConcurrency = R"PYLUA(import asyncio
import threads


async def main():
    ch = threads.channel(2)

    async def w(tag):
        try:
            return (tag, await threads.arecv(ch))
        except threads.Closed:
            return (tag, 'closed')

    t1 = asyncio.ensure_future(w(1))
    t2 = asyncio.ensure_future(w(2))
    await asyncio.sleep(0.01)
    threads.send(ch, 'a')
    threads.send(ch, 'b')
    await asyncio.sleep(0.01)
    threads.close(ch)
    r = await asyncio.gather(t1, t2)
    r.sort()
    return r


assert asyncio.run(main()) == [(1, 'a'), (2, 'b')]
ch2 = threads.channel()
threads.close(ch2)
f = threads.arecv(ch2)
assert f.done()
try:
    f.result()
    assert False
except threads.Closed:
    pass
)PYLUA";

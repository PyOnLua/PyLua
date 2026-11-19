import re

# ===== dict 视图 =====
d = {'a': 1, 'b': 2}
ks = d.keys()
vs = d.values()
it = d.items()
print(ks, vs, it)
print(len(ks), len(vs), len(it))
d['c'] = 3
del d['a']
print(ks, it, len(ks))
print('b' in ks, 'z' in ks, 2 in vs, 9 in vs, ('b', 2) in it, ('b', 9) in it)
print(list(ks), sorted(vs), list(it))
print(ks == {'b', 'c'}, {'b', 'c'} == ks, ks == {'b'})
print(it == {('b', 2), ('c', 3)})
print(sorted(ks | {'z'}), sorted(ks & {'b', 'q'}), sorted(ks - {'b'}), sorted(ks ^ {'b', 'z'}))
print(dict(it), dict(d.items()) == d)
e = {'x': 1, 'y': 2}
print(e.values() == e.values())
f = {'x': 1}
g = {'x': 1}
print(f.values() == g.values())
h = {'x': 1, 'y': 2}
h2 = {'y': 2, 'x': 1}
print(h.keys() == h2.keys(), h.items() == h2.items())
for k in d.keys():
    print('iter', k)
d2 = {}
print(d2.keys(), d2.values(), d2.items(), len(d2.keys()))
kv = d.keys()
d.pop('b')
print(sorted(kv))

# ===== with 抑制边角 =====
class M:
    def __init__(self, n, log, sup=False, enter_fail=False, exit_raise=False):
        self.n = n; self.log = log; self.sup = sup
        self.enter_fail = enter_fail; self.exit_raise = exit_raise
    def __enter__(self):
        self.log.append('in:' + self.n)
        if self.enter_fail:
            raise RuntimeError('enter-fail:' + self.n)
        return self
    def __exit__(self, et, ev, tb):
        self.log.append('out:' + self.n + ':' + str(ev))
        if self.exit_raise:
            raise ValueError('exit-raise:' + self.n)
        return self.sup

log = []
with M('A', log), M('B', log, sup=True):
    raise KeyError('k')
print(log)

log2 = []
try:
    with M('A', log2), M('B', log2, enter_fail=True):
        print('BAD-body')
except RuntimeError as ex:
    print('caught:', ex, log2)

log3 = []
try:
    with M('outer', log3):
        with M('bad', log3, exit_raise=True):
            raise KeyError('orig')
except ValueError as ex:
    print('exit-raise wins:', ex, log3)

log4 = []
for i in range(3):
    with M('w' + str(i), log4):
        if i == 1:
            break
        log4.append('body' + str(i))
print(log4)

def f():
    log5 = []
    with M('r', log5):
        return log5, 42
print(f())

log7 = []
for i in range(3):
    with M('c' + str(i), log7):
        if i == 0:
            continue
        log7.append('body' + str(i))
print(log7)

log8 = []
try:
    with M('A', log8), M('B', log8, sup=True):
        raise KeyError('x')
    print('after-with reached')
except KeyError:
    print('BAD: not suppressed')
print(log8)

log9 = []
try:
    with M('A', log9), M('B', log9):
        raise KeyError('y')
except KeyError as ex:
    print('not suppressed propagates:', ex)
print(log9)

log10 = []
try:
    with M('A', log10):
        with M('B', log10, sup=True):
            raise IndexError('deep')
    print('nested-separate ok')
except IndexError:
    print('BAD')
print(log10)

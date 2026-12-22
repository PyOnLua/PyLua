# -*- coding: utf-8 -*-
# bench_kit — PyOnLua vs CPython 3.15 对比套件的公共部件：用例注册、尺寸、确定性数据、运行时适配。
#
# 本目录的文件一律用 .py 扩展名：CPython 需要按名导入同目录模块（没有 .pyl 的 import 钩子），
# PyLua 同样识别 .py。两侧跑的是同一份源码，差异只在运行时适配层。
import os
import time

clock = time.monotonic

# name -> (group, make, n, inner)；make(n, inner) 惰性执行（每个进程只跑一个用例）
CASES = {}


class Skip(Exception):
    """当前运行时不适用该用例（harness 输出 SKIP，报告里记为不支持）。"""


def label(n):
    if n >= 1000000:
        return '%dM' % (n // 1000000)
    if n >= 1000:
        return '%dk' % (n // 1000)
    return str(n)


def auto_inner(n):
    """单次 fn() 调用内重复多少遍工作负载，使一次调用 >= 约 20 微秒（摊薄 harness 调用开销）。"""
    if n <= 10:
        return 200
    if n <= 100:
        return 30
    if n <= 1000:
        return 3
    return 1


def S(base, group, make, sizes, inner=None):
    """按尺寸批量注册：用例名 '<base>.<size>'；make(n, inner) -> fn()（fn 返回校验和 int）。"""
    for n in sizes:
        k = auto_inner(n) if inner is None else inner
        CASES['%s.%s' % (base, label(n))] = (group, make, n, k)


def F(name, group, make, inner=1):
    """不定尺寸用例：make(inner) -> fn()。"""
    CASES[name] = (group, make, None, inner)


def bind1(make, a):
    """make(n, inner, a) 的注册器。循环里批量注册不能写 `lambda n, k, c=_kind: make(n, k, c)`：
    PyOnLua 当前对默认参数是调用时才求值（晚绑定），注册的 lambda 会全部拿到循环结束后的值
    （复现见 build/tmp/repro_default.py）；工厂函数的形参每次调用各自一份，不受影响。"""
    return lambda n, k: make(n, k, a)


def bind2(make, a, b):
    """make(n, inner, a, b) 的注册器（同 bind1）。"""
    return lambda n, k: make(n, k, a, b)


# 串材料构造器：原供 u32str 组用例（bench_cases_u32str）。PyOnLua 的 u32str 类型已于 2026-12-22 删除，
# CPython 本就没有这个类型——两边都没有时为 None，u32str.* 用例不再注册（utf8.* / sidestr.* 照常）。
# PyOnLua 未提供 builtins 模块（import builtins 会 ImportError），按缺失处理即可。
try:
    import builtins
    u32str = getattr(builtins, 'u32str', None)
except ImportError:
    u32str = None


# ---------------- 确定性数据（两侧输入逐位一致，不依赖 random / hash） ----------------

def rints(n, mod=1000000, seed=12345):
    x = seed
    out = []
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out.append(x % mod)
    return out


def rfloats(n, seed=777):
    x = seed
    out = []
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out.append(x / 2147483648.0)
    return out


def ikeys(n):
    return ['key%d' % i for i in range(n)]


def records(n):
    """典型记录行：5 字段 dict。"""
    return [{'id': i, 'name': 'name%d' % i, 'score': (i % 1000) * 0.25,
             'tags': ['t%d' % (i % 7), 't%d' % (i % 11)], 'ok': i % 2 == 0}
            for i in range(n)]


WORDS = ('alpha bravo charlie delta echo foxtrot golf hotel india juliett kilo lima mike '
         'november oscar papa quebec romeo sierra tango uniform victor whiskey xray yankee zulu').split()
BIG32 = (1 << 32) // 3
BIG128 = (1 << 128) // 7
BIG1024 = (1 << 1024) // 3

_CACHE = {}


def _cached(key, make):
    v = _CACHE.get(key)
    if v is None:
        v = make()
        _CACHE[key] = v
    return v


def txt(n):
    """ASCII 文本前 n 个字符（基底 1.35M 字符）。"""
    return _cached('base', lambda: 'The quick brown fox jumps over the lazy dog. ' * 30000)[:n]


def cjk(n):
    """CJK 文本前 n 个字符（基底 10 万个汉字，UTF-8 每字 3 字节）。"""
    return _cached('cjk', lambda: ''.join([chr(0x4E00 + (i % 5000)) for i in range(100000)]))[:n]


def digits():
    """约 90 万字符的空格分隔数字文本。"""
    return _cached('digits', lambda: ' '.join([str(i % 1000) for i in range(200000)]))


def lines():
    """1 万行、约 1MB 文本。"""
    return _cached('lines', lambda: ['line %d %s' % (i, 'x' * 90) for i in range(10000)])


def tmpdir():
    """文件 IO 用例的临时目录（编排器经 BENCH_TMPDIR 指定，缺省落到系统临时目录）。"""
    d = os.environ.get('BENCH_TMPDIR')
    if not d:
        import tempfile
        d = tempfile.gettempdir()
    return d


try:
    PID = os.getpid()
except BaseException:
    PID = 0

# ---------------- 运行时适配（线程 / 序列化） ----------------

try:
    import threads
    import thread_shared as ts
    PYLUA = True
except ImportError:
    PYLUA = False
    import pickle
    import queue
    import array
    import threading
    import bench_workers

_RET = {}       # CPython：线程 -> 返回值（对齐 PyOnLua join 取返回值的语义）


def _target(fn, args, out):
    out.append(fn(*args))


def th_channel():
    return threads.channel() if PYLUA else queue.Queue()


def th_pair():
    """新建 (数据通道, 回复通道)。PyOnLua 的 channel 在持有它的线程退出后关闭，每次迭代都要新建。"""
    return th_channel(), th_channel()


def th_spawn(fn, channels=(), args=()):
    """起线程：PyOnLua 以 'bench_workers.fn' 引用在新 VM 起线程，CPython 直接起 Thread 调同一函数。
    channels 排在参数之前传给 worker（两侧一致）。"""
    if PYLUA:
        return threads.spawn('bench_workers.' + fn, args=tuple(args), channels=tuple(channels))
    out = []
    t = threading.Thread(target=_target, args=(getattr(bench_workers, fn), tuple(channels) + tuple(args), out))
    _RET[t] = out
    t.start()
    return t


def th_join(t):
    """等待线程结束并取回返回值（PyOnLua 经 serialize 解码）。"""
    if PYLUA:
        return threads.join(t)
    t.join()
    out = _RET.pop(t)
    return out[0] if out else 0


def th_result(t, ch):
    """取回线程回传的结果对象（result_copy 用例）。"""
    if PYLUA:
        return threads.join(t)
    r = pickle.loads(ch.get())
    t.join()
    _RET.pop(t, None)
    return r


def th_send(ch, v):
    """通道发送（不附加 pickle）：PyOnLua 走 serialize 编码，CPython 直接 put 引用。"""
    if PYLUA:
        threads.send(ch, v)
    else:
        ch.put(v)


def th_recv(ch):
    if PYLUA:
        return threads.recv(ch, 300.0)
    return ch.get()


def th_send_copy(ch, v, mode):
    """发送数据消息。mode='copy'：线程间拷贝（PyOnLua channel 固有序列化；CPython pickle 往返）；
    mode='ref'：引用传递（CPython Queue 原生行为，PyOnLua 不适用）。"""
    if PYLUA:
        threads.send(ch, v)
    elif mode == 'copy':
        ch.put(pickle.dumps(v))
    else:
        ch.put(v)


def ser_dumps(v):
    if PYLUA:
        import serialize
        return serialize.dumps(v)
    return pickle.dumps(v)


def ser_loads(b):
    if PYLUA:
        import serialize
        return serialize.loads(b)
    return pickle.loads(b)

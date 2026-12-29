# -*- coding: utf-8 -*-
# 线程用例的模块级 worker（两侧运行时通用）。
#
# PyOnLua 的 threads.spawn 以 'module.func' 引用在新 VM 里起线程：worker 必须是可导入模块的模块级
# 函数，参数经 serialize 拷贝、channel 经 channels= 接线后排在参数之前。CPython 侧由 bench_kit.th_spawn
# 用 threading.Thread 直接调用同一批函数（参数顺序相同）。两侧 API 差异在 import 时分流。
try:
    import threads
    PYLUA = True
except ImportError:
    PYLUA = False
    import pickle

# thread_shared 只在真正使用共享区/共享队列/共享数组的 worker 里按需导入；
# 普通 worker（nop/echo_args/cpu/sink/pong/ret/cpu_pool 等）不加载它，
# 避免每次线程子 VM 启动都付出 thread_shared 的导入成本。
_ts = None


def _get_ts():
    global _ts
    if _ts is None:
        import thread_shared as ts
        _ts = ts
    return _ts


def w_send(ch, v):
    if PYLUA:
        threads.send(ch, v)
    else:
        ch.put(v)


def w_recv(ch):
    if PYLUA:
        return threads.recv(ch, 300.0)
    return ch.get()


def nop():
    return 0


def cpu(n):
    """纯计算负载：sum(i*i)。"""
    acc = 0
    for i in range(n):
        acc = (acc + i * i) & 0xFFFFFFFF
    return acc


def echo_args(a, b, s):
    """参数传入 + 结果回传。"""
    return a + b + len(s)


def sink(ch_data, ch_back, n, mode):
    """主→子单向数据流：先回 1 表示就绪，收满 n 条后回送累计值。
    mode='copy'：拷贝语义（PyOnLua channel 固有序列化；CPython pickle 往返）；
    mode='ref' ：引用传递（CPython Queue 原生行为）。"""
    w_send(ch_back, 1)
    acc = 0
    if PYLUA or mode != 'copy':
        for _ in range(n):
            v = w_recv(ch_data)
            acc += v if isinstance(v, int) else len(v)
    else:
        for _ in range(n):
            v = pickle.loads(ch_data.get())
            acc += v if isinstance(v, int) else len(v)
    w_send(ch_back, acc)
    return acc


def shared_sink(ch_back, q, n):
    """共享队列的消费者：PyOnLua 为 thread_shared 队列（q 是共享区 id），CPython 为 queue.Queue 传 bytes 引用。"""
    w_send(ch_back, 1)
    acc = 0
    if PYLUA:
        q = _get_ts().attach(q)
        for _ in range(n):
            acc += len(q.recv(300.0))
    else:
        for _ in range(n):
            acc += len(q.get())
    w_send(ch_back, acc)
    return acc


def ret(ch, mode, b):
    """把收到的负载原样回传（result_copy）：PyOnLua 经返回值 + join；CPython 经 pickle 往返后放入结果队列。"""
    if PYLUA:
        return b
    ch.put(pickle.dumps(pickle.loads(b)))
    return 0


def arr_write(ch_go, ch_back, a, part, parts, n):
    """共享数组：各线程写自己那段 [lo, hi)，返回元素数。a 在 PyOnLua 为共享区 id，CPython 为 array 对象。
    先回 1 表示已就绪，等到“开跑”信号才开始，写完回送结果（主线程只计开跑到结果之间的时间）。"""
    w_send(ch_back, 1)
    w_recv(ch_go)
    lo = n * part // parts
    hi = n * (part + 1) // parts
    if PYLUA:
        a = _get_ts().attach(a)
        for i in range(lo, hi):
            a.store(i, i)
    else:
        for i in range(lo, hi):
            a[i] = i
    w_send(ch_back, hi - lo)
    return hi - lo


def arr_read(ch_go, ch_back, a, part, parts, n):
    """共享数组：各线程求自己那段 [lo, hi) 的和（就绪 → 等开跑 → 计算 → 回送）。"""
    w_send(ch_back, 1)
    w_recv(ch_go)
    lo = n * part // parts
    hi = n * (part + 1) // parts
    acc = 0
    if PYLUA:
        a = _get_ts().attach(a)
        for i in range(lo, hi):
            acc += a.load(i)
    else:
        for i in range(lo, hi):
            acc += a[i]
    acc &= 0xFFFFFFFF
    w_send(ch_back, acc)
    return acc


def cpu_pool(ch_go, ch_back, n):
    """预启动的计算 worker：就绪后等一个“开跑”信号，算完回送结果（用来单独测并行计算，排除起线程开销）。"""
    w_send(ch_back, 1)
    w_recv(ch_go)
    acc = cpu(n)
    w_send(ch_back, acc)
    return acc


def pong(ch_a, ch_b, n):
    """乒乓：收到一条回一条。"""
    for _ in range(n):
        v = w_recv(ch_a)
        w_send(ch_b, v + 1)
    return n

// prelude.cpp — 内嵌 PyLua 预置脚本：异常类层级（VM 错误通道依赖）。
// 在 vm_bootstrap 时编译执行，产物直接注入 builtins。

#include "../pyl.h"

namespace pyl {

static const char* PRELUDE_SRC =
    "class BaseException:\n"
    "    def __init__(self, *args):\n"
    "        self.args = args\n"
    "    def __str__(self):\n"
    "        if len(self.args) == 1:\n"
    "            return str(self.args[0])\n"
    "        if len(self.args) == 0:\n"
    "            return ''\n"
    "        return str(tuple(self.args))\n"
    "    def __repr__(self):  # C16：CPython 形态 E('x')/E()（原 <E object>）\n"
    "        if len(self.args) == 0:\n"
    "            return type(self).__name__ + '()'\n"
    "        return type(self).__name__ + repr(tuple(self.args))\n"
    "    def __getattr__(self, name):  # raise-from（v0.13）：因果链三属性缺省\n"
    "        if name == '__cause__' or name == '__context__':\n"
    "            return None\n"
    "        if name == '__suppress_context__':\n"
    "            return False\n"
    "        raise AttributeError(type(self).__name__ + \" object has no attribute '\" + name + \"'\")\n"
    "class Exception(BaseException):\n"
    "    pass\n"
    "class ArithmeticError(Exception):\n"
    "    pass\n"
    "class AssertionError(Exception):\n"
    "    pass\n"
    "class AttributeError(Exception):\n"
    "    pass\n"
    "class ImportError(Exception):\n"
    "    pass\n"
    "class IndexError(Exception):\n"
    "    pass\n"
    "class IOError(Exception):\n"
    "    pass\n"
    "class OSError(IOError):\n"
    "    pass\n"
    "class KeyError(Exception):\n"
    "    pass\n"
    "class LookupError(Exception):\n"
    "    pass\n"
    "class IndexError(LookupError):\n"
    "    pass\n"
    "class KeyError(LookupError):\n"
    "    def __str__(self):\n"
    "        if len(self.args) == 1:\n"
    "            return repr(self.args[0])\n"
    "        return str(tuple(self.args))\n"
    "class NameError(Exception):\n"
    "    pass\n"
    "class OverflowError(ArithmeticError):\n"
    "    pass\n"
    "class RuntimeError(Exception):\n"
    "    pass\n"
    "class StopIteration(Exception):\n"
    "    pass\n"
    "class TypeError(Exception):\n"
    "    pass\n"
    "class ValueError(Exception):\n"
    "    pass\n"
    "class UnicodeError(ValueError):\n"     // v0.11 编码转换系（catch ValueError 兼容 CPython）
    "    pass\n"
    "class UnicodeEncodeError(UnicodeError):\n"
    "    pass\n"
    "class UnicodeDecodeError(UnicodeError):\n"
    "    pass\n"
    "class ZeroDivisionError(ArithmeticError):\n"
    "    pass\n"
    "class GeneratorExit(BaseException):\n"
    "    pass\n"
    "class StopAsyncIteration(Exception):\n"   // async for 终止哨兵（v0.12 async with/for）
    "    pass\n"
    "class CancelledError(BaseException):\n"
    "    pass\n"
    "class TimeoutError(OSError):\n"
    "    pass\n"
    // v0.12 yield from 重写（偏差详解 #3）：归一层——生成器/协程/带 send 的对象
    // 走原生 send 三态协议（send 透传 + return 值 + throw 注入透传）；普通 iterable
    // 包装为壳生成器（逐项转发、耗尽 return None——CPython yield from 普通迭代器
    // 表达式值恒 None 同义；send 注入值被壳忽略，简化记档）
    "def __yf_wrap(it):\n"
    "    for _item in it:\n"
    "        yield _item\n"
    "    return None\n"
    "def __yf_iter(x):\n"
    "    return x if hasattr(x, 'send') else __yf_wrap(iter(x))\n"
    // v0.12：os.stat 形状层（native __os_stat 产 10 元组底座；类放 builtins 域
    // 仅供 os.stat 包装——del 名后经 os.stat_result 仍可达）
    "import os\n"
    "class stat_result:\n"
    "    def __init__(self, t):\n"
    "        (self.st_mode, self.st_ino, self.st_dev, self.st_nlink, self.st_uid,\n"
    "         self.st_gid, self.st_size, self.st_atime, self.st_mtime, self.st_ctime) = t\n"
    "    def __getitem__(self, i):\n"
    "        return (self.st_mode, self.st_ino, self.st_dev, self.st_nlink, self.st_uid,\n"
    "                self.st_gid, self.st_size, self.st_atime, self.st_mtime, self.st_ctime)[i]\n"
    "    def __len__(self):\n"
    "        return 10\n"
    "os.stat_result = stat_result\n"
    "def _os_stat(p):\n"
    "    return os.stat_result(os.__os_stat(p))\n"  // 经模块属性——del builtins 名后仍可达
    "os.stat = _os_stat\n"
    "del _os_stat\n"
    "del stat_result\n"
    // v0.12 偏差#8：WeakValueDictionary（值弱引用字典，值死自动删键）——native 模块的
    // 脚本类扩展（os.stat_result 同款挂载法；ref callback 即删键钩子）
    "import weakref\n"
    "class _WVD:\n"
    "    def __init__(self):\n"
    "        self._data = {}\n"
    "    def __setitem__(self, k, v):\n"
    "        def _dead(ref, k=k):\n"
    "            cur = self._data.get(k)\n"
    "            if cur is ref:  # C1：同一性校验——覆写后的旧值回调不得误删活新条目\n"
    "                self._data.pop(k, None)\n"
    "        self._data[k] = weakref.ref(v, _dead)\n"
    "    def __getitem__(self, k):\n"
    "        r = self._data.get(k)\n"
    "        if r is None:\n"
    "            raise KeyError(k)\n"
    "        o = r()\n"
    "        if o is None:\n"
    "            raise KeyError(k)\n"
    "        return o\n"
    "    def get(self, k, d=None):\n"
    "        r = self._data.get(k)\n"
    "        if r is None:\n"
    "            return d\n"
    "        o = r()\n"
    "        return d if o is None else o\n"
    "    def __contains__(self, k):\n"
    "        r = self._data.get(k)\n"
    "        return r is not None and r() is not None\n"
    "    def __delitem__(self, k):\n"
    "        del self._data[k]\n"
    "    def __len__(self):\n"
    "        n = 0\n"
    "        for k in list(self._data.keys()):\n"
    "            r = self._data.get(k)\n"
    "            if r is not None and r() is not None:\n"
    "                n = n + 1\n"
    "        return n\n"
    "    def keys(self):\n"
    "        for k in list(self._data.keys()):\n"
    "            r = self._data.get(k)\n"
    "            if r is not None and r() is not None:\n"
    "                yield k\n"
    "weakref.WeakValueDictionary = _WVD\n"
    "del _WVD\n";

void rt_run_prelude(VM& vm) {
  if (getenv("PYLUA_NO_PRELUDE")) return;  // 调试开关：跳过 prelude（异常类不可用）
  Proto* p = pyl_compile(vm, PRELUDE_SRC, (uint32_t)strlen(PRELUDE_SRC), "<prelude>", "__prelude__");
  if (!p) {
    fprintf(stderr, "pylua: FATAL prelude compilation failed\n");
    abort();
  }
  // 环境直接绑定 builtins：类定义落入内建命名空间
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;  // 字段不归零：漏初始化 = bind_args 解引用垃圾指针（本轮教训）
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(vm.builtins);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
  static const struct { ExcKind k; const char* name; } EXC_MAP[] = {
    {EXC_BASE, "BaseException"}, {EXC_EXCEPTION, "Exception"}, {EXC_TYPE, "TypeError"},
    {EXC_VALUE, "ValueError"}, {EXC_NAME, "NameError"}, {EXC_ATTRIBUTE, "AttributeError"},
    {EXC_KEY, "KeyError"}, {EXC_INDEX, "IndexError"}, {EXC_ZERODIV, "ZeroDivisionError"},
    {EXC_OVERFLOW, "OverflowError"}, {EXC_ARITH, "ArithmeticError"}, {EXC_STOPITER, "StopIteration"},
    {EXC_RUNTIME, "RuntimeError"}, {EXC_ASSERT, "AssertionError"}, {EXC_IO, "IOError"},
    {EXC_IMPORT, "ImportError"}, {EXC_LOOKUP, "LookupError"},
    {EXC_UNICODE_ENC, "UnicodeEncodeError"}, {EXC_UNICODE_DEC, "UnicodeDecodeError"},
  };
  for (auto& e : EXC_MAP) {
    Value v;
    if (dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, e.name)), &v) && v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
      vm.exc_types[e.k] = (Type*)v_ptr(v);
    } else {
      fprintf(stderr, "pylua: FATAL prelude missing exception class %s\n", e.name);
      abort();
    }
  }
}

// ============================================================
// 脚本标准库模块（collections / itertools / functools）
// 以内嵌源码编译执行——与用户 .pyl 同一条语义路径（生成器/闭包/装饰器均可用）
// ============================================================

static const char* ITERTOOLS_SRC =
    "def count(start=0, step=1):\n"
    "    while True:\n"
    "        yield start\n"
    "        start = start + step\n"
    "def chain(*its):\n"
    "    for it in its:\n"
    "        for x in it:\n"
    "            yield x\n"
    "def islice(it, *args):\n"
    "    n = len(args)\n"
    "    if n == 1:\n"
    "        start, stop, step = 0, args[0], 1\n"
    "    elif n == 2:\n"
    "        start, stop, step = args[0], args[1], 1\n"
    "    elif n == 3:\n"
    "        start, stop, step = args[0], args[1], args[2]\n"
    "    else:\n"
    "        raise TypeError('islice expects 1-3 range args')\n"
    "    if step <= 0:\n"
    "        raise ValueError('step must be positive')\n"
    "    i = 0\n"
    "    for x in it:\n"
    "        if i >= stop:\n"
    "            return\n"
    "        if i >= start and (i - start) % step == 0:\n"
    "            yield x\n"
    "        i = i + 1\n"
    "def repeat(obj, times=None):\n"
    "    if times is None:\n"
    "        while True:\n"
    "            yield obj\n"
    "    else:\n"
    "        for _ in range(times):\n"
    "            yield obj\n"
    "def cycle(it):\n"
    "    saved = []  # C8：惰性收存（CPython 同型）——cycle(count()) 不再全量物化挂死\n"
    "    for x in it:\n"
    "        saved.append(x)\n"
    "        yield x\n"
    "    while saved:\n"
    "        for x in saved:\n"
    "            yield x\n"
    "def takewhile(pred, it):\n"
    "    for x in it:\n"
    "        if not pred(x):\n"
    "            return\n"
    "        yield x\n"
    "def dropwhile(pred, it):\n"
    "    dropping = True\n"
    "    for x in it:\n"
    "        if dropping and pred(x):\n"
    "            continue\n"
    "        dropping = False\n"
    "        yield x\n"
    "def filterfalse(pred, it):\n"
    "    for x in it:\n"
    "        if not pred(x):\n"
    "            yield x\n"
    "def zip_longest(*its, fillvalue=None):\n"
    "    iters = [iter(x) for x in its]\n"
    "    _miss = ('__zl__',)  # C2：内部哨兵——真值恰等于 fillvalue 的元素不再被误判耗尽\n"
    "    while True:\n"
    "        vals = []\n"
    "        active = False\n"
    "        for i in range(len(iters)):\n"
    "            v = next(iters[i], _miss)\n"
    "            if v is not _miss:\n"
    "                active = True\n"
    "                vals.append(v)\n"
    "            else:\n"
    "                vals.append(fillvalue)\n"
    "        if not active:\n"
    "            return\n"
    "        yield tuple(vals)\n"
    "def accumulate(it, func=None):\n"
    "    _unset = ('__acc__',)  # C8：哨兵初值——首元素为 None 不再被吞\n"
    "    total = _unset\n"
    "    for x in it:\n"
    "        if total is _unset:\n"
    "            total = x\n"
    "        elif func is None:\n"
    "            total = total + x\n"
    "        else:\n"
    "            total = func(total, x)\n"
    "        yield total\n"
    "def starmap(func, it):\n"
    "    for args in it:\n"
    "        yield func(*args)\n"
    "def product(*its):\n"
    "    pools = [list(p) for p in its]\n"
    "    if not pools:\n"
    "        yield ()\n"
    "        return\n"
    "    def walk(idx, prefix):\n"
    "        if idx == len(pools):\n"
    "            yield tuple(prefix)\n"
    "            return\n"
    "        for x in pools[idx]:\n"
    "            prefix.append(x)\n"
    "            for r in walk(idx + 1, prefix):\n"
    "                yield r\n"
    "            prefix.pop()\n"
    "    for r in walk(0, []):\n"
    "        yield r\n";

static const char* FUNCTOOLS_SRC =
    "class partial:\n"
    "    def __init__(self, fn, *a, **kw):\n"
    "        self._fn = fn\n"
    "        self._a = a\n"
    "        self._kw = kw\n"
    "    def __call__(self, *a2, **kw2):\n"
    "        merged = dict(self._kw)\n"
    "        merged.update(kw2)\n"
    "        return self._fn(*self._a, *a2, **merged)\n"
    "class _LruWrapper:  # C9：收 kwargs + maxsize 淘汰 + cache_info（原无界且拒 kw）\n"
    "    def __init__(self, fn, maxsize):\n"
    "        self._fn = fn\n"
    "        self._maxsize = maxsize\n"
    "        self._cache = {}\n"
    "        self._order = []\n"
    "        self._hits = 0\n"
    "        self._misses = 0\n"
    "    def __call__(self, *a, **kw):\n"
    "        items = list(kw.items())\n"
    "        items.sort()\n"
    "        key = (a, tuple(items))\n"
    "        if key in self._cache:\n"
    "            self._hits = self._hits + 1\n"
    "            return self._cache[key]\n"
    "        self._misses = self._misses + 1\n"
    "        r = self._fn(*a, **kw)\n"
    "        self._cache[key] = r\n"
    "        self._order.append(key)\n"
    "        if self._maxsize is not None and len(self._order) > self._maxsize:\n"
    "            old = self._order.pop(0)\n"
    "            del self._cache[old]\n"
    "        return r\n"
    "    def cache_info(self):\n"
    "        return (self._hits, self._misses, len(self._cache), self._maxsize)\n"
    "    def cache_clear(self):\n"
    "        self._cache = {}\n"
    "        self._order = []\n"
    "        self._hits = 0\n"
    "        self._misses = 0\n"
    "def lru_cache(fn=None, maxsize=128):\n"
    "    def deco(f):\n"
    "        return _LruWrapper(f, maxsize)\n"
    "    if fn is None:\n"
    "        return deco\n"
    "    return deco(fn)\n";

static const char* COLLECTIONS_SRC =
    "class Counter:\n"
    "    def __init__(self, it=None):\n"
    "        self._d = {}\n"
    "        if it is not None:\n"
    "            self.update(it)\n"
    "    def __getitem__(self, k):\n"
    "        return self._d.get(k, 0)\n"
    "    def __setitem__(self, k, v):\n"
    "        self._d[k] = v\n"
    "    def __contains__(self, k):\n"
    "        return k in self._d\n"
    "    def __len__(self):\n"
    "        return len(self._d)\n"
    "    def __iter__(self):\n"
    "        return iter(list(self._d.keys()))\n"
    "    def update(self, it):\n"
    "        if hasattr(it, 'keys'):  # C3：mapping 按值累计（原一律按 +1 计——计数值被丢）\n"
    "            for k in it.keys():\n"
    "                self._d[k] = self._d.get(k, 0) + it[k]\n"
    "            return\n"
    "        for x in it:\n"
    "            self._d[x] = self._d.get(x, 0) + 1\n"
    "    def most_common(self, n=None):\n"
    "        items = list(self._d.items())\n"
    "        items.sort(key=lambda kv: kv[1], reverse=True)\n"
    "        if n is None:\n"
    "            return items\n"
    "        return items[:n]\n"
    "    def keys(self):\n"
    "        return self._d.keys()\n"
    "class defaultdict:\n"
    "    def __init__(self, factory=None):  # 无参构造不再必炸（缺键 KeyError，CPython 同）\n"
    "        self.default_factory = factory  # 公开属性名（CPython 同名）\n"
    "        self._d = {}\n"
    "    def __getitem__(self, k):\n"
    "        if k not in self._d:\n"
    "            if self.default_factory is None:\n"
    "                raise KeyError(k)\n"
    "            self._d[k] = self.default_factory()\n"
    "        return self._d[k]\n"
    "    def __setitem__(self, k, v):\n"
    "        self._d[k] = v\n"
    "    def __len__(self):\n"
    "        return len(self._d)\n"
    "    def __iter__(self):\n"
    "        return iter(list(self._d.keys()))\n"
    "    def keys(self):\n"
    "        return self._d.keys()\n"
    "    def items(self):\n"
    "        return self._d.items()\n"
    "    def get(self, k, d=None):\n"
    "        return self._d.get(k, d)\n"
    "class deque:\n"
    "    # C13：头索引实现——appendleft/popleft 均摊 O(1)（原 insert(0)/pop(0) 为 O(n)）\n"
    "    def __init__(self, it=None):\n"
    "        self._q = list(it) if it is not None else []\n"
    "        self._h = 0\n"
    "    def _live(self):\n"
    "        if self._h:\n"
    "            self._q = self._q[self._h:]\n"
    "            self._h = 0\n"
    "    def append(self, x):\n"
    "        self._q.append(x)\n"
    "    def appendleft(self, x):\n"
    "        self._h = self._h - 1\n"
    "        if self._h >= 0:\n"
    "            self._q[self._h] = x\n"
    "        else:\n"
    "            self._q.insert(0, x)\n"
    "            self._h = 0\n"
    "    def pop(self):\n"
    "        self._live()\n"
    "        return self._q.pop()\n"
    "    def popleft(self):\n"
    "        if self._h >= len(self._q):\n"
    "            raise IndexError('pop from an empty deque')\n"
    "        v = self._q[self._h]\n"
    "        self._h = self._h + 1\n"
    "        if self._h * 2 >= len(self._q):\n"
    "            self._live()\n"
    "        return v\n"
    "    def extend(self, it):\n"
    "        self._live()\n"
    "        self._q.extend(it)\n"
    "    def extendleft(self, it):\n"
    "        for x in it:\n"
    "            self.appendleft(x)\n"
    "    def rotate(self, n=1):\n"
    "        self._live()\n"
    "        if not self._q:\n"
    "            return\n"
    "        n = n % len(self._q)\n"
    "        if n:\n"
    "            self._q = self._q[-n:] + self._q[:-n]\n"
    "    def clear(self):\n"
    "        self._q = []\n"
    "        self._h = 0\n"
    "    def __len__(self):\n"
    "        return len(self._q) - self._h\n"
    "    def __iter__(self):\n"
    "        return iter(list(self._q[self._h:]))\n"
    "def namedtuple(name, fields):\n"
    "    if isinstance(fields, str):\n"
    "        fl = fields.replace(',', ' ').split()\n"
    "    else:\n"
    "        fl = list(fields)\n"
    "    def __init__(self, *vals):\n"
    "        if len(vals) != len(fl):\n"
    "            raise TypeError(name + ' expects ' + str(len(fl)) + ' values')\n"
    "        for i in range(len(fl)):\n"
    "            setattr(self, fl[i], vals[i])\n"
    "    def __repr__(self):\n"
    "        parts = []\n"
    "        for f in fl:\n"
    "            parts.append(f + '=' + repr(getattr(self, f)))\n"
    "        return name + '(' + ', '.join(parts) + ')'\n"
    "    def _asdict(self):\n"
    "        d = {}\n"
    "        for f in fl:\n"
    "            d[f] = getattr(self, f)\n"
    "        return d\n"
    "    def __eq__(self, other):  # C10：值相等（原按身份比较，值相同的两实例 != ）\n"
    "        try:\n"
    "            for f in fl:\n"
    "                if getattr(self, f) != getattr(other, f):\n"
    "                    return False\n"
    "            return True\n"
    "        except Exception:\n"
    "            return False\n"
    "    def __hash__(self):\n"
    "        return hash(tuple([getattr(self, f) for f in fl]))\n"
    "    ns = {'__init__': __init__, '__repr__': __repr__, '__eq__': __eq__, '__hash__': __hash__,\n"
    "          '_fields': tuple(fl), '_asdict': _asdict}\n"
    "    return __create_class__(name, (), ns)\n";

// ============================================================
static const char* ASYNCIO_SRC = R"PYL(
# asyncio 核心（v0.8.1）——**无栈 async/await 协程模型**：
# async 函数编译为生成器（帧即状态机，await=yield 挂起点，协程间以 send 值传递），
# 无独立执行栈；Task 为驱动器，事件循环为纯调度器。
# v0.12 取消基建：CancelledError/TimeoutError 自 builtins re-export（CPython asyncio
# 同名导出）；Task.cancel/_fut_waiter/_must_cancel + wait_for/shield + TaskGroup 传播。
CancelledError = CancelledError
TimeoutError = TimeoutError
# 分层重构对齐 CPython 3.12 asyncio 底层结构（Lib/asyncio/{events,futures,tasks,
# base_events}.py 映射）：Handle/TimerHandle → loop-attached Future（get_loop/
# _schedule_callbacks）→ Task.__step/__wakeup → call_soon/call_at/_run_once →
# Runner 语义 run()。无 I/O（无 libuv 依赖——曾引入、v0.8.1 移除）；
# 对拍验收见 tests/suite/230（与 CPython 3.12 asyncio 同脚本逐行一致）。

import time

# ---------- events.py：Handle / TimerHandle（回调抽象；cancel 后静默跳过）----------
class Handle:
    def __init__(self, callback, args, loop):
        self._callback = callback
        self._args = args
        self._loop = loop
        self._cancelled = False
        self._when = None          # TimerHandle 置到期时刻（epoch 秒）
    def cancel(self):
        self._cancelled = True
    def _run(self):
        if not self._cancelled:
            self._callback(*self._args)

# ---------- futures.py：Future（loop-attached；完成回调经 loop.call_soon 派发）----------
class Future:
    def __init__(self, *, loop=None):
        self._loop = loop if loop is not None else get_event_loop()
        self._done = False
        self._result = None
        self._exc = None
        self._cancelled = False  # C12：显式状态位（原按异常类型判定——正常失败
        self._callbacks = []     # set_exception(CancelledError()) 会被误判为已取消）
    def get_loop(self):
        return self._loop
    def done(self):
        return self._done
    def set_result(self, v):
        if self._done:
            raise RuntimeError('future already done')
        self._result = v
        self._done = True
        self._schedule_callbacks()
    def set_exception(self, e):
        if self._done:
            raise RuntimeError('future already done')
        self._exc = e
        self._done = True
        self._schedule_callbacks()
    def result(self):
        if not self._done:
            raise RuntimeError('future not done')
        if self._exc is not None:
            raise self._exc
        return self._result
    def exception(self):
        if not self._done:
            raise RuntimeError('future not done')
        return self._exc
    def add_done_callback(self, fn):
        if self._done:
            self._loop.call_soon(fn, self)
        else:
            self._callbacks.append(fn)
    def cancel(self):
        """PENDING -> CANCELLED（_exc 持 CancelledError 实例）；已 done 返回 False。
        set_result/set_exception 的 already-done 防御天然拦截取消后的写入"""
        if self._done:
            return False
        self._exc = CancelledError()
        self._cancelled = True
        self._done = True
        self._schedule_callbacks()
        return True
    def cancelled(self):
        return self._cancelled
    def _schedule_callbacks(self):
        # C13：整批换出（原 pop(0) 逐个——每回调 O(n)）
        cbs = self._callbacks
        self._callbacks = []
        for fn in cbs:
            self._loop.call_soon(fn, self)
    def __await__(self):
        yield self                    # 挂起：Task.__step 收到本 Future
        return self.result()          # 恢复：await 表达式值（异常在此抛出）
    def __str__(self):
        if self._exc is not None:
            return '<Future done exception=' + type(self._exc).__name__ + '>'
        if self._done:
            return '<Future done result=' + repr(self._result) + '>'
        return '<Future pending>'

# 3.12 futures._set_result_unless_cancelled：timer/loop 完成路径共用
#（v0.12 起 Future.cancel 落地：取消后的 set 经 not done 防御拦截）
def _set_result_unless_cancelled(fut, res):
    if not fut.done():
        fut.set_result(res)

# ---------- tasks.py：Task（无栈协程驱动器；__step/__wakeup）----------
class Task(Future):
    def __init__(self, coro, *, loop=None):
        Future.__init__(self, loop=loop)
        self._coro = coro
        self._fut_waiter = None       # v0.12 取消基建：挂起中的 await 目标（cancel 注入点）
        self._must_cancel = False     # 就绪期间收到 cancel → 下次 __step 以 throw 开场
        self._loop.call_soon(self.__step, None)
    def cancel(self):
        """请求取消。挂起中 → 取消其 fut_waiter（__wakeup 走取消路径注入 CancelledError
        于 await 点）；就绪中 → 置 _must_cancel 延迟到下一 __step。返回 False 仅当已终结"""
        if self._done:
            return False
        if self._fut_waiter is not None:
            if self._fut_waiter.cancel():
                return True
        self._must_cancel = True
        return True
    def __step(self, v):
        if self._done:
            return
        self._fut_waiter = None
        try:
            if self._must_cancel:
                self._must_cancel = False
                r = self._coro.throw(CancelledError())   # 就绪期取消：throw 开场
            else:
                r = self._coro.send(v)
        except CancelledError as e:   # 先于 Exception：CancelledError 属 BaseException 不被下支捕获
            self.set_exception(e)    # 任务取消终结
            self._cancelled = True   # C12：状态位随终结置位（Task 经 throw/cancel 路径不经 Future.cancel）
            return
        except Exception as e:        # 协程终结于异常 → Task 失败
            self.set_exception(e)
            return
        except BaseException as e:   # C12：GeneratorExit 等非 Exception 终结不再穿出打断循环
            self.set_exception(e)
            return
        self._post(r)
    def _post(self, r):
        # 驱动后三态（send/throw 共用）：alive → r 为挂起 Future；!alive → r 为 return 值
        if __co_alive(self._coro):
            if not (isinstance(r, Future)):
                self.set_exception(RuntimeError(
                    'coroutine yielded non-Future: ' + type(r).__name__))
                return
            if self._must_cancel:    # 挂起瞬间又收到 cancel（竞态）：取消新挂目标
                self._must_cancel = False
                r.cancel()
            r.add_done_callback(self.__wakeup)
            self._fut_waiter = r
        else:
            self.set_result(r)
    def __wakeup(self, fut):
        e = fut.exception()
        if e is not None:
            try:
                r = self._coro.throw(e)  # 注入 await 点（异常穿透；含被取消 fut 的 CancelledError）
            except CancelledError as e2:
                self.set_exception(e2)   # 取消注入未被协程捕获 → 任务取消终结
                self._cancelled = True   # C12：状态位随终结置位
                return
            except Exception as e2:
                self.set_exception(e2)
                return
            except BaseException as e2:  # C12：非 Exception 终结兜底
                self.set_exception(e2)
                return
            self._post(r)               # 三态同 send：捕获后续跑 / 挂新 Future / return
            return
        self.__step(fut.result())

# ---------- base_events.py：事件循环（_ready FIFO + _scheduled 定时器堆语义）----------
class _EventLoop:
    def __init__(self):
        self._ready = []              # Handle FIFO（append 尾进 + _ri 游标读——C13 免 pop(0) 搬移）
        self._ri = 0                  # 读游标（已消费前缀；过半即压缩）
        self._scheduled = []          # TimerHandle 列表（heap 语义：每次取 _when 最小）
        self._stopping = False
        self._running = False
    def time(self):
        return time.time()
    def create_future(self):
        return Future(loop=self)
    def _call_soon(self, callback, args):
        self._ready.append(Handle(callback, args, self))
    def _compact_ready(self):
        if self._ri > 32 and self._ri * 2 >= len(self._ready):
            self._ready = self._ready[self._ri:]
            self._ri = 0
    def call_soon(self, callback, *args):
        self._call_soon(callback, args)
    def call_later(self, delay, callback, *args):
        return self.call_at(self.time() + delay, callback, *args)
    def call_at(self, when, callback, *args):
        h = Handle(callback, args, self)
        h._when = when
        self._scheduled.append(h)
        return h
    def _run_once(self):
        if _threads_drain is not None:
            _threads_drain()   # threads（v0.10）：收割就绪的线程/channel 等待（非阻塞）
        now = self.time()
        rest = []
        nearest = None         # C13：未到期 timer 的最近时刻——分区循环顺带求出
        for h in self._scheduled:
            if h._cancelled:
                continue
            if h._when <= now:
                self._ready.append(h)
            else:
                rest.append(h)
                if nearest is None or h._when < nearest:
                    nearest = h._when
        self._scheduled = rest
        self._compact_ready()
        if self._ri >= len(self._ready):
            # 空转点（v0.9）：有挂起的 async socket 操作 → 底层 poll（平台最优
            # 后端：Win=IOCP / Linux=epoll / macOS,BSD,iOS=kqueue / 其余 select）
            # 阻塞至最早 timer 到期或首个完成；事件即刻注入回调队列
            timeout_ms = -1
            if nearest is not None:
                d = (nearest - now) * 1000
                timeout_ms = int(d) if d > 0 else 0
            if __aio_pending() > 0 or (_threads_waiting is not None and _threads_waiting()):
                # threads 挂起等待时同样走 poll：跨线程唤醒（Win=PQCS / POSIX=self-pipe）
                # 使其提前返回，回到本方法顶部的 drain 收割
                for ev in __aio_poll_take(timeout_ms):
                    _aio_dispatch(ev)
                return
            if nearest is not None:
                d = nearest - self.time()
                if d > 0:
                    time.sleep(d)     # 纯脚本段：空转至最近到期（无 I/O 句柄）
                return
            raise RuntimeError('Event loop is empty (deadlock: no ready/timer callbacks)')
        h = self._ready[self._ri]
        self._ri = self._ri + 1
        h._run()
    def is_running(self):
        return self._running
    def run_forever(self):
        self._running = True
        try:
            while not self._stopping:
                self._run_once()
        finally:
            self._running = False
            self._stopping = False
    def stop(self):
        self._stopping = True
    def run_until_complete(self, aw):
        if not isinstance(aw, Future):
            aw = Task(aw, loop=self)  # 协程 → Task（挂本循环）
        self._running = True
        try:
            while not aw.done():
                self._run_once()
        finally:
            self._running = False
        return aw.result()

# ---------- runners.py：get_event_loop/get_running_loop/run（Runner 语义）----------
_loop = None
_running_loop = None
# threads 模块注入（v0.10）：每轮 _run_once 收割就绪等待（非阻塞）/ 是否有挂起的
# 线程·channel 等待（空转判定——有等待时走 poll 由跨线程唤醒提前返回）
_threads_drain = None
_threads_waiting = None

def get_event_loop():
    global _loop
    if _loop is None:
        _loop = _EventLoop()
    return _loop

def get_running_loop():
    if _running_loop is None:
        raise RuntimeError('no running event loop')
    return _running_loop

def run(coro):
    # 3.12 Runner：每次新循环；running 标记供 get_running_loop（体内 Task 挂此循环）
    global _loop, _running_loop
    loop = _EventLoop()
    _loop = loop
    _running_loop = loop
    try:
        r = loop.run_until_complete(coro)
    finally:
        _running_loop = None
        _loop = None
    return r

def create_task(coro):
    return Task(coro)

# ---------- tasks.sleep（3.12 同构：timer → _set_result_unless_cancelled）----------
async def sleep(delay, result=None):
    loop = get_event_loop()
    future = loop.create_future()
    if delay <= 0:
        loop.call_soon(_set_result_unless_cancelled, future, result)
    else:
        loop.call_later(delay, _set_result_unless_cancelled, future, result)
    await future
    return result

# ---------- tasks.gather（返回值列表；首异常传播）----------
def gather(*aws):
    fs = []
    for a in aws:
        if isinstance(a, Future):
            fs.append(a)
        else:
            fs.append(Task(a))
    gf = Future()
    state = {'left': len(fs), 'results': [None] * len(fs), 'err': None}
    def _mk(i):
        def _cb(fut):
            if state['err'] is not None:
                return
            e = fut.exception()
            if e is not None:
                state['err'] = e
                gf.set_exception(e)
                return
            state['results'][i] = fut.result()
            state['left'] = state['left'] - 1
            if state['left'] == 0:
                gf.set_result(state['results'])
        return _cb
    for i in range(len(fs)):
        fs[i].add_done_callback(_mk(i))
    if len(fs) == 0:
        gf.set_result([])
    return gf

def ensure_future(aw):
    if isinstance(aw, Future):
        return aw
    return Task(aw)

# ---------- tasks.wait_for / shield（v0.12 取消基建之上；3.10 语义子集）----------
async def wait_for(aw, timeout):
    """等待 aw 至多 timeout 秒：超时 → task.cancel() 并 raise TimeoutError（若取消
    生效）；任务先行完成/失败 → 结果/异常原样透传（取消与完成的赛跑以任务终态裁决）"""
    loop = get_event_loop()
    if timeout is None:
        return await aw
    task = ensure_future(aw)
    if task.done() and not task.cancelled():
        return task.result()
    fut = loop.create_future()
    state = {'timed_out': False}
    timer = [None]
    def _on_done(t):
        if timer[0] is not None:
            timer[0].cancel()          # 完成侧撤销定时器（Handle.cancel）
        if not fut.done():
            fut.set_result(None)
    def _on_timeout():
        if task.done():
            return                     # 赛跑落败：任务已终结（timed_out 保持 False）
        state['timed_out'] = True
        task.cancel()
    task.add_done_callback(_on_done)
    if timeout <= 0:
        _on_timeout()
        if not fut.done():             # cancel 需经 yield 点生效 → 等任务终结回调
            await fut
    else:
        timer[0] = loop.call_later(timeout, _on_timeout)
        await fut
    if state['timed_out'] and task.cancelled():
        raise TimeoutError()
    return task.result()               # 完成先于取消 → 原结果；失败 → 原异常在此抛

async def shield(aw):
    """外层取消不传染内层任务：shield 自身被 cancel 时内层继续跑完（结果弃置），
    正常完成/失败照常透传"""
    inner = ensure_future(aw)
    if inner.done():
        return inner.result()
    loop = get_event_loop()
    fut = loop.create_future()
    def _on_done(t):
        if fut.cancelled():
            return                     # 外层已取消：内层结果弃置（shield 本义）
        e = t.exception()
        if e is not None:
            fut.set_exception(e)
        else:
            fut.set_result(t.result())
    inner.add_done_callback(_on_done)
    return await fut

# ---------- async socket（v0.9：core/aio.cpp 平台最优后端桥）----------
# token 表：完成事件 (token, status, payload) → Future 注入。
# status：0=ok / 1=eof / 2=err；close 后的 ABORTED 事件因 token 已摘除而静默丢弃
_AIO_REG = {}

def _aio_dispatch(ev):
    tok, st, payload = ev[0], ev[1], ev[2]
    ent = _AIO_REG.pop(tok, None)
    if ent is None:
        return                                # close 触发的取消完成：丢弃
    fut, kind = ent[0], ent[1]
    if st == 2:
        fut.set_exception(OSError(payload))
    elif st == 1:
        fut.set_result(b'')                   # recv EOF：空 bytes（CPython 语义）
    elif kind == 'accept':
        fut.set_result(int(payload.decode()))
    elif kind == 'send':
        fut.set_result(int(payload.decode()))
    else:
        fut.set_result(payload)               # connect:b'' / recv:bytes（v0.10）

def sock_close(fd):
    __net_close(fd)

async def open_connection(host, port):
    """TCP 连接（底层 ConnectEx/非阻塞 connect）；返回 sock（int fd）"""
    sfd = __net_socket()
    tok = __net_connect(sfd, host, port)
    fut = get_event_loop().create_future()
    _AIO_REG[tok] = (fut, 'connect')
    await fut
    return sfd

async def sock_recv(fd, maxlen=65536):
    """接收一次（完成时返回 bytes；EOF 返回 b''）"""
    tok = __net_recv(fd, maxlen)
    fut = get_event_loop().create_future()
    _AIO_REG[tok] = (fut, 'recv')
    return await fut

async def sock_sendall(fd, data):
    """全部发出（IOCP WSASend 全量重叠 / POSIX 先同步试发+残余 watch）；
    data: str|bytes（str 按 UTF-8 字节原样发）"""
    tok = __net_send(fd, data)
    fut = get_event_loop().create_future()
    _AIO_REG[tok] = (fut, 'send')
    return await fut

def start_server(port=0):
    """环回监听（安全默认：仅 127.0.0.1）；返回 (listener_fd, 实际端口)"""
    lfd = __net_listen(port)
    if lfd < 0:
        raise OSError('cannot listen on port ' + str(port))
    return lfd, __net_port(lfd)

async def sock_accept(lfd):
    """接受一个连接；返回 conn fd"""
    tok = __net_accept(lfd)
    fut = get_event_loop().create_future()
    _AIO_REG[tok] = (fut, 'accept')
    return await fut

# ---- streams（v0.11）：fd 的文本/字节流封装（CPython StreamReader/Writer 形状子集）----
class StreamReader:
    def __init__(self, fd, encoding=None, errors='strict'):
        self._fd = fd
        self._enc = encoding
        self._err = errors
        self._buf = b''
        self._eof = False
    async def read(self, n=-1):
        """读至 EOF 全量（n 忽略，简化）；encoding 非空产 str"""
        out = bytearray(self._buf)
        self._buf = b''
        while True:
            b = await sock_recv(self._fd)
            if b == b'':
                self._eof = True
                break
            out.extend(b)
        data = bytes(out)
        if self._enc is not None:
            return data.decode(self._enc, self._err)
        return data
    async def readline(self):
        """行读（多字节编码 trail 域不含 0x0A，字节行界安全；utf-16/32 不适用）"""
        while b'\n' not in self._buf and not self._eof:
            b = await sock_recv(self._fd)
            if b == b'':
                self._eof = True
                break
            self._buf = self._buf + b
        i = 0
        while i < len(self._buf) and self._buf[i:i+1] != b'\n':
            i += 1
        if i >= len(self._buf):
            line = self._buf
            self._buf = b''
        else:
            line = self._buf[:i+1]
            self._buf = self._buf[i+1:]
        if self._enc is not None:
            return line.decode(self._enc, self._err)
        return line

class StreamWriter:
    def __init__(self, fd, encoding=None, errors='strict'):
        self._fd = fd
        self._enc = encoding
        self._err = errors
    async def write(self, data):
        """发出全部（encoding 非空收 str；bytes 族直发）；drain 语义并入（sendall 即全量）"""
        if self._enc is not None and not isinstance(data, (bytes, bytearray)):
            data = data.encode(self._enc, self._err)
        await sock_sendall(self._fd, data)
    async def drain(self):
        return None  # sock_sendall 已等待全部完成，无缓冲可冲
    def close(self):
        sock_close(self._fd)

async def open_stream(host, port, encoding=None, errors='strict'):
    """TCP 文本/字节流（v0.11）→ (StreamReader, StreamWriter)；
    encoding 非空（如 'gbk'）时 read/readline 产 str、write 收 str。
    open_connection 保持返回裸 fd 不变（既有契约）"""
    fd = await open_connection(host, port)
    return (StreamReader(fd, encoding, errors), StreamWriter(fd, encoding, errors))

# ---- TaskGroup（v0.12）：结构化并发（3.11 形状子集）----
# 形状差异（语言已有 async with/for 与取消基建——本类仍为显式 join 收口）：
#     tg = asyncio.TaskGroup()
#     tg.create_task(c1()); tg.create_task(c2())
#     await tg.join()
# 语义：任一任务失败 → cancel 其余兄弟，全部结束后抛 ExceptionGroup（join 文档串
# 同口径；旧注"失败不中断兄弟"为取消基建落地前的陈迹）
class ExceptionGroup(Exception):
    """异常组（3.11 内建类的脚本级对应物；无 except* 语法——常规 except 捕获）"""
    def __init__(self, message, exceptions):
        Exception.__init__(self, message)
        self.message = message
        self.exceptions = list(exceptions)
    def __str__(self):
        n = len(self.exceptions)
        return self.message + ' (' + str(n) + (' sub-exception' if n == 1 else ' sub-exceptions') + ')'
    def __repr__(self):
        return '<ExceptionGroup(' + repr(self.message) + ', ' + repr(self.exceptions) + ')>'

class TaskGroup:
    def __init__(self, loop=None):
        self._loop = loop if loop is not None else get_event_loop()
        self._tasks = []
        self._errors = []
        self._joined = False
    def create_task(self, coro):
        """登记并启动子任务（未 join 前至少创建一个，否则 join 为空转）"""
        t = self._loop.create_task(coro) if hasattr(self._loop, 'create_task') else create_task(coro)
        self._tasks.append(t)
        return t
    async def join(self):
        """等待全部子任务（回调驱动：任一失败 → 立即取消其余——顺序 await 会把
        后位任务的失败延迟到前位结束才感知，v0.12 首版即此缺陷）；全部终结后抛
        ExceptionGroup（≥1 即抛；因组内传播被取消的 CancelledError 不入组）"""
        if self._joined:
            raise RuntimeError('TaskGroup join() called twice')
        self._joined = True
        done_fut = self._loop.create_future()
        state = {'left': len(self._tasks)}
        def _mk(t):
            def _cb(ft):
                e = ft.exception()
                if e is not None and not isinstance(e, CancelledError):
                    self._errors.append(e)
                    for other in self._tasks:      # 传播：首个失败 → 取消全部未终结者
                        if not other.done():
                            other.cancel()
                state['left'] -= 1
                if state['left'] == 0 and not done_fut.done():
                    done_fut.set_result(None)
            return _cb
        for t in self._tasks:
            t.add_done_callback(_mk(t))
        if state['left'] == 0:                     # 空组直接放行
            done_fut.set_result(None)
        await done_fut
        if self._errors:
            raise ExceptionGroup('unhandled errors in a TaskGroup', self._errors)
)PYL";

// datetime 模块（v0.10，D9 纯计算走语言库）：timedelta/timezone/datetime 全集——
// 构造/算术/比较/时区（固定偏移）/ISO 解析。native 底座仅 time.localtime/gmtime/
// mktime 三平台函数。兼容 v0.4 native 最小集：now/fromtimestamp 属性 year..second、
// timestamp()/weekday()/__str__（160 套件原样通过）
static const char* SUBPROCESS_SRC = R"PYL(
# subprocess 子集（v0.11，用户裁定启用）：Python 兼容形状——run/getoutput/
# getstatusoutput/check_output + PIPE/DEVNULL/CREATE_NO_WINDOW 常量 +
# CompletedProcess/CalledProcessError。底座 __sub_spawn(cmd, mode[, encoding,
# errors])（builtins，native：显式进程创建 + 临时文件捕获）。恒 shell 语义
#（= CPython shell=True，传 str；列表形态 v1 不支持）；输出默认字节原样入 str
# 不转码，encoding='gbk' 等则按编码解码（v0.11；Windows 控制台 cp936 场景）。
PIPE = -1
DEVNULL = -3
CREATE_NO_WINDOW = 0x08000000  # Windows creationflags 同值

class CompletedProcess:
    def __init__(self, rc, out, err):
        self.returncode = rc
        self.stdout = out
        self.stderr = err
    def __repr__(self):
        return 'CompletedProcess(returncode=' + str(self.returncode) + ')'
    def check_returncode(self):
        if self.returncode != 0:
            raise CalledProcessError(self.returncode)

class CalledProcessError(Exception):
    def __init__(self, rc):
        Exception.__init__(self, 'Command returned non-zero exit status ' + str(rc))
        self.returncode = rc

def run(cmd, capture_output=False, hide=False, stdout=None, stderr=None,
        creationflags=0, check=False, encoding=None, errors=None):
    """执行 cmd（恒 shell 语义）→ CompletedProcess。
    capture_output=True 同 stdout/stderr=PIPE；hide 或 creationflags 含
    CREATE_NO_WINDOW → 不建窗（输出若未捕获则丢弃）；check=True 非零抛
    CalledProcessError。stdout/stderr 另可 DEVNULL。encoding（v0.11）非 None
    时捕获输出按编码解码（如 'gbk'——Windows 控制台输出）。"""
    mode = 0
    if capture_output:
        stdout = PIPE
        stderr = PIPE
    if stdout == PIPE:
        mode |= 1
    elif stdout == DEVNULL:
        mode |= 8
    if stderr == PIPE:
        mode |= 2
    elif stderr == DEVNULL:
        mode |= 16
    if hide or (creationflags & CREATE_NO_WINDOW):
        mode |= 4
    rc, out, err = __sub_spawn(cmd, mode, encoding, errors)
    if check and rc != 0:
        raise CalledProcessError(rc)
    return CompletedProcess(rc, out, err)

def getoutput(cmd, encoding=None, errors=None):
    """stdout+stderr 合并（shell 2>&1 保交错序）→ str（含尾换行）"""
    return __sub_spawn(cmd + ' 2>&1', 1, encoding, errors)[1]

def getstatusoutput(cmd, encoding=None, errors=None):
    """→ (exit_code, output)；output 去尾换行（CPython 语义）"""
    rc, out, e = __sub_spawn(cmd + ' 2>&1', 1, encoding, errors)
    return (rc, out.rstrip('\n'))

def check_output(cmd, encoding=None, errors=None):
    """→ stdout（str）；非零退出码抛 CalledProcessError"""
    rc, out, e = __sub_spawn(cmd, 1, encoding, errors)
    if rc != 0:
        raise CalledProcessError(rc)
    return out
)PYL";

// codecs 薄模块（v0.11）：str.encode/bytes.decode/str 构造器/open 的统一编码入口
// 汇聚层（D9 语言库原则——转换本体在 native codec 底座，此处只做形状兼容）。
static const char* CODECS_SRC = R"PYL(
# codecs：标准库形状子集。能力 = str.encode/bytes.decode 全集（手写变形 UTF +
# GBK/Big5/Shift-JIS/GB18030 内置表 + 平台透传名）；lookup 的 CodecInfo 为
# 最小形状（name/encode/decode 四字段，CPython 六字段子集）。
def encode(obj, encoding='utf-8', errors='strict'):
    """obj(str|bytes 族) → 编码 bytes（str 经 encode；bytes 族校验后透传）"""
    if isinstance(obj, str):
        return obj.encode(encoding, errors)
    if isinstance(obj, (bytes, bytearray)):
        return bytes(obj)
    raise TypeError('encode() argument must be str or bytes-like')

def decode(obj, encoding='utf-8', errors='strict'):
    """obj(bytes 族|str) → 解码 str（bytes 族经 decode；str 透传）"""
    if isinstance(obj, (bytes, bytearray)):
        return obj.decode(encoding, errors)
    if isinstance(obj, str):
        return obj
    raise TypeError('decode() argument must be bytes-like or str')

class CodecInfo:
    def __init__(self, name):
        self.name = name
        self._name = name  # CPython 兼容别名（规范化名同值）
    def encode(self, obj, errors='strict'):
        # 无状态编码器协议（CPython 同形）：返回 (bytes, 消耗字符数)
        return (encode(obj, self.name, errors), len(obj))
    def decode(self, obj, errors='strict'):
        # 无状态解码器协议（CPython 同形）：返回 (str, 消耗字节数)
        return (decode(obj, self.name, errors), len(obj))

def lookup(encoding):
    """编码名 → CodecInfo（校验名有效；未知名 LookupError——与 encode/decode 同源）"""
    if not isinstance(encoding, str):
        raise TypeError('lookup() argument must be str')
    try:
        ''.encode(encoding)
    except LookupError:
        raise
    return CodecInfo(encoding)

_open = open  # 先捕获全局 open（本模块 def open 会遮蔽；此处回退 builtins 命中）

def open(file, mode='r', encoding=None, errors='strict', buffering=None):
    """codecs.open 形状：encoding 必填语义（None 报 TypeError，同 CPython）；
    委托全局 open（kw 透传）；'b' 模式与 CPython 一致返回原始 file"""
    if 'b' in mode:
        return _open(file, mode)
    if encoding is None:
        raise TypeError("codecs.open() requires an encoding")
    return _open(file, mode, encoding=encoding, errors=errors)
)PYL";

static const char* DATETIME_SRC = R"PYL(
import time

_US_DAY = 86400000000  # 一日微秒数（int48 界外→堆 Int64，精确）

def _days_from_civil(y, m, d):
    # proleptic Gregorian：日序（1970-01-01 = 0；Howard Hinnant 算法）
    y2 = y - (1 if m <= 2 else 0)
    era = (y2 if y2 >= 0 else y2 - 399) // 400
    yoe = y2 - era * 400
    doy = (153 * (m + (-3 if m > 2 else 9)) + 2) // 5 + d - 1
    doe = yoe * 365 + yoe // 4 - yoe // 100 + doy
    return era * 146097 + doe - 719468

def _civil_from_days(z):
    z2 = z + 719468
    era = (z2 if z2 >= 0 else z2 - 146096) // 146097
    doe = z2 - era * 146097
    yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
    y = yoe + era * 400
    doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
    mp = (5 * doy + 2) // 153
    d = doy - (153 * mp + 2) // 5 + 1
    m = mp + (3 if mp < 10 else -9)
    return (y + (1 if m <= 2 else 0), m, d)

class timedelta:
    """时间差：内部 _us 总微秒（int）。days/seconds/microseconds 构造期物化
    （只读约定——@property 类体内触编译缺陷，规避）"""
    def __init__(self, days=0, seconds=0, microseconds=0, milliseconds=0,
                 minutes=0, hours=0, weeks=0):
        us = ((weeks * 604800 + days * 86400 + hours * 3600 +
               minutes * 60 + seconds) * 1000000 +
              milliseconds * 1000 + microseconds)
        self._us = us
        self.days = us // _US_DAY
        self.seconds = (us // 1000000) % 86400
        self.microseconds = us % 1000000
    def total_seconds(self):
        return self._us / 1000000
    def _mk(us):
        return timedelta(microseconds=us)
    def __add__(self, other):
        if isinstance(other, timedelta):
            return timedelta._mk(self._us + other._us)
        return NotImplemented
    def __sub__(self, other):
        if isinstance(other, timedelta):
            return timedelta._mk(self._us - other._us)
        return NotImplemented
    def __neg__(self):
        return timedelta._mk(-self._us)
    def __abs__(self):
        return timedelta._mk(self._us if self._us >= 0 else -self._us)
    def __mul__(self, n):
        if isinstance(n, int):
            return timedelta._mk(self._us * n)
        # C10：float 乘四舍五入到偶（CPython 同型；原向零截断——3µs*0.5 得 1 非 2）
        v = self._us * n
        f = int(v)
        r = v - f
        if r > 0.5 or (r == 0.5 and f % 2 != 0):
            f = f + 1
        elif r < -0.5 or (r == -0.5 and f % 2 != 0):
            f = f - 1
        return timedelta._mk(f)
    def __rmul__(self, n):
        return self.__mul__(n)
    def __floordiv__(self, other):
        if isinstance(other, timedelta):
            return self._us // other._us
        return timedelta._mk(self._us // other)
    def __eq__(self, other):
        return isinstance(other, timedelta) and self._us == other._us
    def _ck(self, other, op):
        if not isinstance(other, timedelta):
            raise TypeError("'" + op + "' not supported between instances of 'timedelta' and '" + type(other).__name__ + "'")
        return other._us
    def __lt__(self, other):
        return self._us < self._ck(other, '<')
    def __le__(self, other):
        return self._us <= self._ck(other, '<=')
    def __gt__(self, other):
        return self._us > self._ck(other, '>')
    def __ge__(self, other):
        return self._us >= self._ck(other, '>=')
    def __str__(self):
        us = self._us
        if us == 0:
            return '0:00:00'
        # 地板分解（CPython 形态）：负差 = 负天数 + 正余量（-5h → -1 day, 19:00:00；
        # us<0 ⇒ days≤-1，符号由天数携带）；微秒恒 6 位（3.12 不去尾零）
        days = us // _US_DAY
        rem = us - days * _US_DAY
        secs, mus = divmod(rem, 1000000)
        h, r = divmod(secs, 3600)
        mi, s = divmod(r, 60)
        head = ''
        if days:
            head = str(days) + ' day' + ('s' if days != 1 and days != -1 else '') + ', '
        if mus:
            return head + '%d:%02d:%02d.%06d' % (h, mi, s, mus)
        return head + '%d:%02d:%02d' % (h, mi, s)
    def __repr__(self):
        # 零分量省略（CPython 形态）；全零 → datetime.timedelta(0)
        parts = []
        if self.days:
            parts.append('days=%d' % self.days)
        if self.seconds:
            parts.append('seconds=%d' % self.seconds)
        if self.microseconds:
            parts.append('microseconds=%d' % self.microseconds)
        if not parts:
            return 'datetime.timedelta(0)'
        return 'datetime.timedelta(' + ', '.join(parts) + ')'

class timezone:
    """固定偏移时区（|offset| < 24h）；timezone.utc 即零偏移"""
    def __init__(self, offset):
        if not isinstance(offset, timedelta):
            raise TypeError('offset must be a timedelta')
        if offset._us <= -_US_DAY or offset._us >= _US_DAY:
            raise ValueError('offset must be strictly between -timedelta(hours=24) and timedelta(hours=24)')
        self._offset = offset._us
    def utcoffset(self, dt=None):
        return timedelta(microseconds=self._offset)
    def tzname(self, dt=None):
        return str(self)
    def __str__(self):
        us = self._offset
        if us == 0:
            return 'UTC'  # 零偏移特例（CPython）
        sign = '+' if us >= 0 else '-'
        if us < 0:
            us = -us
        # C5：秒位在非零时保留、微秒走小数点（CPython：带微秒恒显秒位）
        secs, mus = divmod(us, 1000000)
        h = secs // 3600
        mi = (secs // 60) % 60
        ss = secs % 60
        if mus:
            return 'UTC%s%02d:%02d:%02d.%06d' % (sign, h, mi, ss, mus)
        if ss:
            return 'UTC%s%02d:%02d:%02d' % (sign, h, mi, ss)
        return 'UTC%s%02d:%02d' % (sign, h, mi)
    def __repr__(self):
        return 'datetime.timezone(datetime.timedelta(seconds=%d))' % (self._offset // 1000000)

timezone.utc = timezone(timedelta(0))

# 模块级便捷入口（v0.4 native 最小集兼容层：datetime.fromtimestamp/now 原为
# 模块函数；CPython 对应为 datetime.datetime.*——两形态并存）
def now(tz=None):
    return datetime.now(tz)

def fromtimestamp(ts, tz=None):
    return datetime.fromtimestamp(ts, tz)

class datetime:
    """naive（tz=None，墙钟本地系）或 aware（固定偏移 tz）。内部字段即公历分量"""
    def __init__(self, year, month, day, hour=0, minute=0, second=0,
                 microsecond=0, tzinfo=None):
        if not (1 <= month <= 12 and 1 <= day <= 31):
            raise ValueError('invalid date')
        # C10：时分秒/微秒分量范围校验（原可构造 hour=99 / microsecond=1e6）
        if not (0 <= hour <= 23 and 0 <= minute <= 59 and
                0 <= second <= 59 and 0 <= microsecond <= 999999):
            raise ValueError('hour/minute/second/microsecond out of range')
        if _civil_from_days(_days_from_civil(year, month, day)) != (year, month, day):
            raise ValueError('day is out of range for month')  # 如 2 月 29 日平年
        self.year = year
        self.month = month
        self.day = day
        self.hour = hour
        self.minute = minute
        self.second = second
        self.microsecond = microsecond
        self.tzinfo = tzinfo
    # ---------- 换算核心 ----------
    def _total_us(self):
        # naive：墙钟微秒；aware：绝对 UTC 微秒
        days = _days_from_civil(self.year, self.month, self.day)
        us = (days * 86400 + self.hour * 3600 + self.minute * 60 +
              self.second) * 1000000 + self.microsecond
        if self.tzinfo is not None:
            us = us - self.tzinfo._offset
        return us
    @staticmethod
    def _from_total_us(us, tz):
        days, rem = divmod(us, _US_DAY)
        y, m, d = _civil_from_days(days)
        secs, mus = divmod(rem, 1000000)
        return datetime(y, m, d, secs // 3600, (secs // 60) % 60, secs % 60,
                        mus, tz)
    # ---------- 类方法构造 ----------
    @classmethod
    def now(cls, tz=None):
        ts = time.time()
        return cls.fromtimestamp(ts, tz)
    @classmethod
    def fromtimestamp(cls, ts, tz=None):
        whole = int(ts)
        mus = int((ts - whole) * 1000000 + (0.5 if ts >= 0 else -0.5))
        if mus >= 1000000:  # C10：四舍五入进位（原可产出 microsecond=1000000）
            whole = whole + 1
            mus = mus - 1000000
        if tz is None:
            lt = time.localtime(whole)
            return cls(lt['year'], lt['month'], lt['day'], lt['hour'],
                       lt['minute'], lt['second'], mus, None)
        # C4：aware 字段取 tz 当地墙钟（UTC + 偏移），配 _total_us 的 −offset 还原
        # 绝对时刻（原直用 gmtime 分量贴 tz——.timestamp() 差 −offset、.hour 显 UTC）
        off = getattr(tz, '_offset', 0)
        gt = time.gmtime(whole + off // 1000000)
        return cls(gt['year'], gt['month'], gt['day'], gt['hour'],
                   gt['minute'], gt['second'], mus, tz)
    @classmethod
    def fromisoformat(cls, s):
        if type(s).__name__ != 'str' or len(s) < 10:
            raise ValueError('Invalid isoformat string: ' + str(s))
        y = int(s[0:4])
        mo = int(s[5:7])
        d = int(s[8:10])
        h = mi = sec = us = 0
        if len(s) > 10:
            if len(s) < 16 or s[10] not in (' ', 'T') or s[13] != ':':
                raise ValueError('Invalid isoformat string: ' + str(s))
            h = int(s[11:13])
            mi = int(s[14:16])
            if len(s) >= 19:
                if s[16] != ':':
                    raise ValueError('Invalid isoformat string: ' + str(s))
                sec = int(s[17:19])
                if len(s) > 19:
                    if s[19] != '.' or len(s) < 21:
                        raise ValueError('Invalid isoformat string: ' + str(s))
                    fp = (s[20:] + '000000')[:6]
                    us = int(fp)
            elif len(s) != 16:
                raise ValueError('Invalid isoformat string: ' + str(s))
        return cls(y, mo, d, h, mi, sec, us)
    # ---------- 实例协议 ----------
    def utcoffset(self):
        if self.tzinfo is None:
            return None
        return timedelta(microseconds=self.tzinfo._offset)
    def timestamp(self):
        if self.tzinfo is None:
            return time.mktime(self.year, self.month, self.day, self.hour,
                               self.minute, self.second) + self.microsecond / 1000000
        return self._total_us() / 1000000
    def weekday(self):
        return (_days_from_civil(self.year, self.month, self.day) + 3) % 7
    def __add__(self, other):
        if isinstance(other, timedelta):
            return datetime._from_total_us(self._total_us() + other._us,
                                           self.tzinfo)
        return NotImplemented
    def __sub__(self, other):
        if isinstance(other, timedelta):
            return datetime._from_total_us(self._total_us() - other._us,
                                           self.tzinfo)
        if isinstance(other, datetime):
            if (self.tzinfo is None) != (other.tzinfo is None):
                raise TypeError("can't subtract offset-naive and offset-aware datetimes")
            return timedelta._mk(self._total_us() - other._total_us())
        return NotImplemented
    def __eq__(self, other):
        if not isinstance(other, datetime):
            return False
        if (self.tzinfo is None) != (other.tzinfo is None):
            return False
        return self._total_us() == other._total_us()
    def _ck(self, other, op):
        if not isinstance(other, datetime):
            raise TypeError("'" + op + "' not supported between instances of 'datetime' and '" + type(other).__name__ + "'")
        if (self.tzinfo is None) != (other.tzinfo is None):
            raise TypeError("can't compare offset-naive and offset-aware datetimes")
        return other._total_us()
    def __lt__(self, other):
        return self._total_us() < self._ck(other, '<')
    def __le__(self, other):
        return self._total_us() <= self._ck(other, '<=')
    def __gt__(self, other):
        return self._total_us() > self._ck(other, '>')
    def __ge__(self, other):
        return self._total_us() >= self._ck(other, '>=')
    def __str__(self):
        head = '%04d-%02d-%02d %02d:%02d:%02d' % (
            self.year, self.month, self.day, self.hour, self.minute, self.second)
        if self.microsecond:
            head = head + '.' + '%06d' % self.microsecond  # 恒 6 位（3.12 不去尾零）
        if self.tzinfo is not None:
            us = self.tzinfo._offset
            sign = '+' if us >= 0 else '-'
            if us < 0:
                us = -us
            # C5：秒/微秒口径与 timezone.__str__ 对齐（原恒 hh:mm 且微秒被吞）
            secs, mus = divmod(us, 1000000)
            h = secs // 3600
            mi = (secs // 60) % 60
            ss = secs % 60
            if mus:
                head = head + '%s%02d:%02d:%02d.%06d' % (sign, h, mi, ss, mus)
            elif ss:
                head = head + '%s%02d:%02d:%02d' % (sign, h, mi, ss)
            else:
                head = head + '%s%02d:%02d' % (sign, h, mi)
        return head
    def __repr__(self):
        return ('datetime.datetime(%d, %d, %d, %d, %d, %d' %
                (self.year, self.month, self.day, self.hour, self.minute,
                 self.second)) + (', %d' % self.microsecond if self.microsecond else '') + ')'

)PYL";

// threads 模块（v0.10）：Lua 式单线程多 universe 并发（native 底座 core/channel.cpp，
// rt_register_threads 注入 __th_* natives；PYLUA_NO_PRELUDE 时模块不建、natives 跳过）
static const char* THREADS_SRC = R"PYL(
import serialize
import asyncio

class Closed(Exception):
    'channel 已关闭且已排空（recv 侧 EOF）'

# v0.11 实例跨 VM：类还原走 serialize VM 级全局注册表（serialize.register 维护，
# loads 缺省自动查表；threads 无独立注册入口）。worker 模块级类另经
# __th_mod_classes 自动收集（__th_main 合成：全局表 ∪ 模块类，同名以子侧为准）。
def _cls_table(m):
    t = {}
    g = serialize.registry()          # 全局表基底（只读）
    for k in g:
        t[k] = g[k]
    auto = __th_mod_classes(m)
    for k in auto:
        t[k] = auto[k]
    return t

def channel(cap=0):
    '创建 channel（cap>0 有界：满则 send 等待至腾位/超时）'
    return __th_channel(cap)

def send(ch, v, timeout=None):
    ms = -1 if timeout is None else int(timeout * 1000)
    if not __th_send(ch, serialize.dumps(v), ms):
        raise ValueError('send on closed channel')

def recv(ch, timeout=None):
    ms = -1 if timeout is None else int(timeout * 1000)
    r = __th_recv(ch, ms)
    if r is None:
        raise Closed('channel closed')
    if r is False:
        raise RuntimeError('recv timeout')
    return serialize.loads(r)

def try_recv(ch):
    r = __th_recv(ch, 0)
    if r is None or r is False:
        return None
    return serialize.loads(r)

def close(ch):
    __th_close(ch)

def spawn(ref, args=(), channels=(), daemon=False):
    i = ref.rfind('.')
    if i <= 0 or i == len(ref) - 1:
        raise ValueError("spawn expects 'module.func' reference")
    if not isinstance(args, tuple):
        args = tuple(args)
    return __th_spawn(ref[:i], ref[i + 1:], serialize.dumps(args),
                      list(channels), daemon)

def join(t, timeout=None):
    ms = -1 if timeout is None else int(timeout * 1000)
    if not __th_join(t, ms):
        raise RuntimeError('join timeout')
    r = __th_result(t)
    if r is None:
        raise RuntimeError('thread has no result')
    ok, payload = r
    if not ok:
        raise RuntimeError('thread failed: ' + payload)
    return serialize.loads(payload)

def is_alive(t):
    return __th_alive(t)

# C14：曾在此处存在一版 _WATCH/_drain/_waiting/async ajoin 的先行定义（随后即被
# 下方实现整体覆写——纯死代码，且 async def 形态恰是下述 bootstrap 约束所禁），
# 已删；live 实现自下方 _WATCH 起
# 设计：本模块**零 async def**——arecv/ajoin 为纯同步函数，直接返回（可能已完成
# 的）Future：就绪路径立即 set_result/set_exception（await 一拍后恢复）；挂起路径
# 登记 _WATCH[obj] = (fut, kind)，由 _drain 在事件循环轮首做结果变换并完成 Future。
# 目标函数调用经 native __th_call 展开、接线经 __th_wrap_list——均为压缩 bootstrap
# 末模块的编译足迹（规避存量 codegen 跨编译单元寄存器基址泄漏缺陷，
# 见 tests/await_regs_bug_repro.pyl；模块内 async def/星号调用/推导式会把泄漏
# 基址推过阈值，污染本 VM 后续所有编译单元）
_WATCH = {}

def _drain():
    for obj in list(_WATCH.keys()):
        ent = _WATCH.pop(obj)
        fut, kind = ent[0], ent[1]
        if fut.done():
            continue
        r = __th_watch(obj)
        if r is None:
            _WATCH[obj] = ent
            continue
        if kind == 'c':
            if r is False:
                fut.set_exception(Closed('channel closed'))
            else:
                fut.set_result(serialize.loads(r))
        else:
            if not r[0]:
                fut.set_exception(RuntimeError('thread failed: ' + r[1]))
            else:
                fut.set_result(serialize.loads(r[1]))

def _waiting():
    return len(_WATCH) > 0

asyncio._threads_drain = _drain
asyncio._threads_waiting = _waiting

def arecv(ch):
    'await 接收：channel 有消息或关闭（threads.Closed）时恢复（返回 Future）'
    r = __th_watch(ch)
    fut = asyncio.get_event_loop().create_future()
    if r is None:
        _WATCH[ch] = (fut, 'c')
    elif r is False:
        raise Closed('channel closed')
    else:
        fut.set_result(serialize.loads(r))
    return fut

def ajoin(t):
    'await 等待线程结束并返回其结果（返回 Future；失败以 RuntimeError 传播）'
    r = __th_watch(t)
    fut = asyncio.get_event_loop().create_future()
    if r is None:
        _WATCH[t] = (fut, 't')
    elif not r[0]:
        raise RuntimeError('thread failed: ' + r[1])
    else:
        fut.set_result(serialize.loads(r[1]))
    return fut

def __th_main(mod, qual, args_ser, cids):
    m = __import__(mod)
    argv = __th_wrap_list(cids)
    argv.extend(list(serialize.loads(args_ser, _cls_table(m))))
    return serialize.dumps(__th_call(getattr(m, qual), argv))
)PYL";

// argparse 模块（v0.12）：CLI 参数解析——CPython 观感子集（位置参数、-f/--flag、
// store/store_true/store_false/store_const/append/count/help、type/choices/default/
// required/dest/metavar、--flag=value、add_subparsers/set_defaults、format_usage/
// format_help、nargs 全型（?/*/+/N，v0.12 #9 交付——本行旧注"不支持 nargs"为陈迹）。
// 不支持：长选项前缀缩写、互斥组、parse_known_args、-fvalue 连写。
// error() → stderr + exit(2)（硬退出，CLI 观感一致）；依赖 sys.argv（CLI 填充）
// v0.12：io 模块——StringIO/BytesIO 内存流（D9 纯内存走语言库）+ IOBase 形状 +
// open 别名 + SEEK 常量。简化差异（对 CPython）：seek 超尾钳到 [0,len]（CPython
// 允许越界+填充）、truncate 不补 \0、readlines 的 hint 忽略、脚本层 write 拼接 O(n)
// v0.12：typing 薄壳 + @typed 运行时校验（全脚本层，D9）。注解为源码串形态
//（PEP 563 同型）——@typed 解析串做校验：内置名单/Optional/Union/容器外壳（只验
// 容器类型不验参数化元素）/Callable/Any；**未知类型名恒通过**（宽松——自定义类
// 校验列后续）；None 接受 NoneType
static const char* TYPING_SRC = R"PYL(
class _T:
    def __init__(self, name):
        self._n = name
    def __getitem__(self, arg):
        return _T(self._n + '[' + (repr(arg) if not isinstance(arg, _T) else arg._n) + ']')
    def __repr__(self):
        return self._n
    def __or__(self, other):
        return _T(self._n + ' | ' + repr(other))
Any = _T('Any')
List = _T('List'); Dict = _T('Dict'); Tuple = _T('Tuple'); Set = _T('Set')
FrozenSet = _T('FrozenSet'); Optional = _T('Optional'); Union = _T('Union')
Callable = _T('Callable'); Iterable = _T('Iterable'); Sequence = _T('Sequence')
Mapping = _T('Mapping')

def _split_top(s):
    parts = []
    cur = ''
    depth = 0
    for ch in s:
        if ch == '[':
            depth += 1
        elif ch == ']':
            depth -= 1
        if ch in ',|' and depth == 0:
            parts.append(cur)
            cur = ''
        else:
            cur += ch
    if cur:
        parts.append(cur)
    return parts

def _tnames(t):
    # 类型源码串 → 可接受类型名集合。参数化外壳只验头（元素不校验，文档化简化）；
    # Optional/Union 展开元素；字面量引号剥壳
    t = t.strip()
    if len(t) >= 2 and t[0] == t[-1] and t[0] in (chr(34), chr(39)):
        t = t[1:-1].strip()
    if not t:
        return set()
    if t in ('Any', 'object', '...'):
        return {'Any'}
    i = t.find('[')
    if i > 0 and t.endswith(']'):
        head = t[:i].strip()
        inner = t[i + 1:-1]
        if head in ('Optional', 'Union'):
            names = set()
            for part in _split_top(inner):
                names |= _tnames(part.strip())
            if head == 'Optional':
                names.add('None')
            return names
        return {head}
    if '|' in t:
        names = set()
        for part in _split_top(t):
            names |= _tnames(part.strip())
        return names
    return {t}

_KNOWN = {'int', 'str', 'float', 'bool', 'list', 'dict', 'tuple', 'set', 'frozenset',
          'bytes', 'bytearray', 'None', 'Any', 'object', 'Callable', 'List', 'Dict',
          'Tuple', 'Set', 'FrozenSet', 'Iterable', 'Sequence', 'Mapping'}

def _base_ok(v, tn):
    vn = type(v).__name__
    if tn in ('Any', 'object'):
        return True
    if tn == 'None':
        return v is None
    if tn in ('Callable',):
        return callable(v)
    if tn == 'int' and vn == 'bool':
        return True
    if tn in ('List', 'Iterable', 'Sequence') and vn in ('list', 'tuple'):
        return True
    if tn in ('Set',) and vn in ('set', 'frozenset'):
        return True
    if tn in ('Mapping', 'Dict') and vn == 'dict':
        return True
    if tn == 'float' and vn == 'int':
        return True
    if tn not in _KNOWN:
        return True   # 未知/自定义类型名：宽松通过（校验自定义类列后续）
    return vn == tn

def _check(v, t, who):
    if not isinstance(t, str):
        return
    for tn in _tnames(t):  # 集合语义：任一类型名匹配即通过（Union/Optional 语义）
        if _base_ok(v, tn):
            return
    raise TypeError(who + ': expect ' + t + ', got ' + type(v).__name__)

def typed(fn):
    ann = fn.__annotations__
    if not ann:
        return fn
    names = [k for k in ann if k != 'return']
    def wrapper(*a, **kw):
        for i in range(len(a)):
            if i < len(names) and names[i] in ann:
                _check(a[i], ann[names[i]], names[i])
        for k in kw:
            if k in ann:
                _check(kw[k], ann[k], k)
        r = fn(*a, **kw)
        if 'return' in ann:
            _check(r, ann['return'], 'return')
        return r
    return wrapper
)PYL";

static const char* IO_SRC = R"PYL(
SEEK_SET = 0
SEEK_CUR = 1
SEEK_END = 2

class UnsupportedOperation(IOError, ValueError):
    pass

class IOBase:
    def __init__(self):
        self._closed = False
    @property
    def closed(self):
        return self._closed
    def readable(self):
        return False
    def writable(self):
        return False
    def seekable(self):
        return False
    def flush(self):
        self._chk()
    def fileno(self):
        raise UnsupportedOperation('fileno: not a real file')
    def close(self):
        self._closed = True
    def _chk(self):
        if self._closed:
            raise ValueError('I/O operation on closed file')
    def __enter__(self):
        return self
    def __exit__(self, *e):
        self.close()
        return False

class StringIO(IOBase):
    def __init__(self, initial_value=''):
        IOBase.__init__(self)
        if initial_value is None:
            initial_value = ''
        self._b = str(initial_value)
        self._p = 0
    def readable(self):
        return True
    def writable(self):
        return True
    def seekable(self):
        return True
    def getvalue(self):
        self._chk()
        return self._b
    def read(self, size=-1):
        self._chk()
        if size is None or size < 0:
            r = self._b[self._p:]
            self._p = len(self._b)
            return r
        r = self._b[self._p:self._p + size]
        self._p = self._p + len(r)
        return r
    def readline(self, size=-1):
        self._chk()
        i = self._p
        n = len(self._b)
        while i < n and self._b[i] != '\n':
            i = i + 1
        end = i + 1 if i < n else n
        if size is not None and size >= 0 and end - self._p > size:
            end = self._p + size
        r = self._b[self._p:end]
        self._p = end
        return r
    def readlines(self, hint=-1):
        self._chk()
        out = []
        while True:
            line = self.readline()
            if line == '':
                return out
            out.append(line)
    def write(self, s):
        self._chk()
        s = str(s)
        if self._p >= len(self._b):
            self._b = self._b + s
        else:
            self._b = self._b[:self._p] + s + self._b[self._p + len(s):]
        self._p = self._p + len(s)
        return len(s)
    def writelines(self, lines):
        self._chk()
        for s in lines:
            self.write(s)
    def seek(self, pos, whence=0):
        self._chk()
        if whence == 0:
            p = pos
        elif whence == 1:
            p = self._p + pos
        elif whence == 2:
            p = len(self._b) + pos
        else:
            raise ValueError('invalid whence')
        if p < 0:
            raise ValueError('negative seek position')
        n = len(self._b)
        self._p = p if p < n else n
        return self._p
    def tell(self):
        self._chk()
        return self._p
    def truncate(self, size=None):
        self._chk()
        n = self._p if size is None else size
        if n < 0:
            raise ValueError('negative truncate size')
        if n < len(self._b):
            self._b = self._b[:n]
        return len(self._b)
    def __iter__(self):
        self._chk()
        while True:
            line = self.readline()
            if line == '':
                return
            yield line

class BytesIO(IOBase):
    def __init__(self, initial_bytes=None):
        IOBase.__init__(self)
        if initial_bytes is None:
            initial_bytes = b''
        if not isinstance(initial_bytes, bytes) and not isinstance(initial_bytes, bytearray):
            raise TypeError('BytesIO expects bytes')
        self._b = bytes(initial_bytes)
        self._p = 0
    def readable(self):
        return True
    def writable(self):
        return True
    def seekable(self):
        return True
    def getvalue(self):
        self._chk()
        return self._b
    def read(self, size=-1):
        self._chk()
        if size is None or size < 0:
            r = self._b[self._p:]
            self._p = len(self._b)
            return r
        r = self._b[self._p:self._p + size]
        self._p = self._p + len(r)
        return r
    def readline(self, size=-1):
        self._chk()
        i = self._p
        n = len(self._b)
        while i < n and self._b[i:i + 1] != b'\n':
            i = i + 1
        end = i + 1 if i < n else n
        if size is not None and size >= 0 and end - self._p > size:
            end = self._p + size
        r = self._b[self._p:end]
        self._p = end
        return r
    def readlines(self, hint=-1):
        self._chk()
        out = []
        while True:
            line = self.readline()
            if line == b'':
                return out
            out.append(line)
    def write(self, s):
        self._chk()
        if not isinstance(s, bytes) and not isinstance(s, bytearray):
            raise TypeError('BytesIO.write expects bytes')
        s = bytes(s)
        if self._p >= len(self._b):
            self._b = self._b + s
        else:
            self._b = self._b[:self._p] + s + self._b[self._p + len(s):]
        self._p = self._p + len(s)
        return len(s)
    def writelines(self, lines):
        self._chk()
        for s in lines:
            self.write(s)
    def seek(self, pos, whence=0):
        self._chk()
        if whence == 0:
            p = pos
        elif whence == 1:
            p = self._p + pos
        elif whence == 2:
            p = len(self._b) + pos
        else:
            raise ValueError('invalid whence')
        if p < 0:
            raise ValueError('negative seek position')
        n = len(self._b)
        self._p = p if p < n else n
        return self._p
    def tell(self):
        self._chk()
        return self._p
    def truncate(self, size=None):
        self._chk()
        n = self._p if size is None else size
        if n < 0:
            raise ValueError('negative truncate size')
        if n < len(self._b):
            self._b = self._b[:n]
        return len(self._b)
    def __iter__(self):
        self._chk()
        while True:
            line = self.readline()
            if line == b'':
                return
            yield line

# io.open = builtins open（右侧查 builtins；与 CPython io.open 同为 open 的引用）
open = open
)PYL";

static const char* ARGPARSE_SRC = R"PYL(
import sys

class ArgumentError(Exception):
    pass

class Namespace:
    def __init__(self):
        self._order = []
    def _set(self, key, value):
        if not hasattr(self, key):
            self._order.append(key)
        setattr(self, key, value)
    def __repr__(self):
        parts = []
        for k in sorted(self._order):
            parts.append('%s=%r' % (k, getattr(self, k)))
        return 'Namespace(' + ', '.join(parts) + ')'

class _Arg:
    """一个参数槽（选项或位置）"""
    def __init__(self, names, action='store', const=None, default=None,
                 type=None, choices=None, required=False, help=None,
                 metavar=None, dest=None, nargs=None):
        self.names = list(names)
        self.nargs = nargs
        self.action = action
        self.const = const
        self.default = default
        self.type = type
        self.choices = choices
        self.required = required
        self.help = help
        self.metavar = metavar
        self.is_option = len(self.names) > 0 and self.names[0].startswith('-')
        if dest is not None:
            self.dest = dest
        elif self.is_option:
            long = None
            for n in self.names:
                if n.startswith('--'):
                    long = n
            base = long if long is not None else self.names[0]
            self.dest = base.lstrip('-').replace('-', '_')
        else:
            self.dest = self.names[0]
    def takes_value(self):
        return self.action in ('store', 'append')
    def metavar_or(self):
        return self.metavar if self.metavar is not None else self.dest.upper()
    def usage_str(self):
        if not self.is_option:
            return self.metavar_or()
        if self.takes_value():
            return self.names[0] + ' ' + self.metavar_or()
        return self.names[0]

def _is_negative_number(tok):
    body = tok[1:]
    return len(body) > 0 and body.isdigit()

def _help_section(items):
    """(label, help) 列表 → 对齐的帮助段"""
    w = 0
    for label, h in items:
        if len(label) > w:
            w = len(label)
    lines = []
    for label, h in items:
        if h:
            lines.append(label + ' ' * (w - len(label) + 2) + h)
        else:
            lines.append(label)
    return '\n'.join(lines) + '\n'

class _SubParsers:
    def __init__(self, parser, dest, help):
        self._parser = parser
        self.dest = dest
        self.map = {}
        self.help = help
    def add_parser(self, name, help=None, description=None):
        child = ArgumentParser(prog=self._parser.prog + ' ' + name,
                               description=description)
        self.map[name] = child
        return child

class ArgumentParser:
    def __init__(self, prog=None, description=None, epilog=None, add_help=True):
        if prog is not None:
            self.prog = prog
        elif len(sys.argv) > 0 and sys.argv[0]:
            base = sys.argv[0]
            i = base.rfind('/')
            j = base.rfind('\\')
            k = i if i > j else j
            self.prog = base[k + 1:] if k >= 0 else base
        else:
            self.prog = 'prog'
        self.description = description
        self.epilog = epilog
        self._positionals = []
        self._optionals = []
        self._opts_by_name = {}
        self._defaults = {}
        self._sub = None
        if add_help:
            self.add_argument('-h', '--help', action='help',
                              help='show this help message and exit')

    def add_argument(self, *names, **kw):
        if len(names) == 0:
            raise ValueError('add_argument: no name given')
        a = _Arg(names,
                 action=kw.get('action', 'store'),
                 const=kw.get('const', None),
                 default=kw.get('default', None),
                 type=kw.get('type', None),
                 choices=kw.get('choices', None),
                 required=kw.get('required', False),
                 help=kw.get('help', None),
                 metavar=kw.get('metavar', None),
                 dest=kw.get('dest', None),
                 nargs=kw.get('nargs', None))
        if a.action not in ('store', 'store_true', 'store_false', 'store_const',
                            'append', 'count', 'help'):
            raise ValueError("add_argument: unknown action '%s'" % a.action)
        nn = a.nargs
        ok = nn is None or nn == '?' or nn == '*' or nn == '+' or \
             (isinstance(nn, int) and nn >= 0)
        if not ok:
            raise ValueError("add_argument: invalid nargs: %r" % (nn,))
        if a.is_option:
            for n in a.names:
                if n in self._opts_by_name:
                    raise ValueError("add_argument: conflicting option '%s'" % n)
                self._opts_by_name[n] = a
            self._optionals.append(a)
        else:
            if len(names) != 1:
                raise ValueError('positional argument takes exactly one name')
            if a.action not in ('store', 'append'):
                raise ValueError("positional argument can't use action '%s'" % a.action)
            self._positionals.append(a)
        return a

    def add_subparsers(self, dest=None, help=None):
        if self._sub is not None:
            raise ValueError('add_subparsers called twice')
        self._sub = _SubParsers(self, dest if dest is not None else 'command', help)
        return self._sub

    def set_defaults(self, **kw):
        for k in kw:
            self._defaults[k] = kw[k]

    def _store(self, ns, a, value):
        if a.type is not None:
            try:
                value = a.type(value)
            except (ValueError, TypeError):
                who = a.names[0] if a.is_option else a.dest
                self.error("argument %s: invalid value: '%s'" % (who, value))
        if a.choices is not None and value not in a.choices:
            who = a.names[0] if a.is_option else a.dest
            valid = ', '.join([repr(c) for c in a.choices])
            self.error("argument %s: invalid choice: '%s' (choose from %s)"
                       % (who, value, valid))
        if a.action == 'append':
            cur = getattr(ns, a.dest, None)
            if not isinstance(cur, list):
                cur = []
                ns._set(a.dest, cur)
            cur.append(value)
        elif a.nargs is not None:
            ns._set(a.dest, [value])
        else:
            ns._set(a.dest, value)

    # v0.12 #9：nargs 消费——返回 (vals, next_i)。遇选项 token / 耗尽 / 达上限停；
    # '+' 下限 1（不足由调用方 error）；N 恰好 N（不足 error）。
    # C6：'?' 亦拒选项样式 token（原无条件吞下一个 '--other'）；reserve 为后续
    # 位置槽的最少需求数——'*' 贪婪上限扣除之（给后续必填位置留位，CPython 回溯近似）
    def _take_nargs(self, argv, i, a, reserve=0):
        nn = a.nargs
        if nn == '?':
            if i < len(argv):
                t = argv[i]
                if not (t.startswith('-') and len(t) > 1 and not _is_negative_number(t)):
                    return [t], i + 1
            return [], i
        mn = 1 if nn == '+' else 0
        mx = len(argv) - i - (0 if isinstance(nn, int) else reserve)
        if isinstance(nn, int):
            mn = nn
            mx = nn
        if mx < 0:
            mx = 0
        vals = []
        j = i
        while j < len(argv) and len(vals) < mx:
            t = argv[j]
            if t.startswith('-') and len(t) > 1 and not _is_negative_number(t):
                break
            vals.append(t)
            j += 1
        if len(vals) < mn:
            if isinstance(nn, int) or nn == '+':
                self.error('argument %s: expected %s argument%s'
                           % (a.dest, mn, '' if mn == 1 else 's'))
        return vals, j

    def _store_nargs(self, ns, a, vals):
        # '?'：单值语义（vals 恒 0/1）；其余收集为 list（逐值过 type/choices）
        out = []
        for v in vals:
            out.append(self._store_single(ns, a, v))
        if a.nargs == '?':
            if len(vals) == 1:
                ns._set(a.dest, out[0])
            elif a.const is not None:  # 选项出现但无值 → const（CPython；否则 default 预填）
                ns._set(a.dest, a.const)
            return
        if a.action == 'append':  # C29 杂项：append × nargs 追加整个列表（原覆盖）
            cur = getattr(ns, a.dest, None)
            if not isinstance(cur, list):
                cur = []
                ns._set(a.dest, cur)
            cur.append(out)
            return
        ns._set(a.dest, out)

    def _store_single(self, ns, a, value):
        # 仅校验+type 转换，返回转换值（nargs 列表整体落）
        if a.type is not None:
            try:
                value = a.type(value)
            except (ValueError, TypeError):
                who = a.names[0] if a.is_option else a.dest
                self.error("argument %s: invalid value: '%s'" % (who, value))
        if a.choices is not None and value not in a.choices:
            who = a.names[0] if a.is_option else a.dest
            valid = ', '.join([repr(c) for c in a.choices])
            self.error("argument %s: invalid choice: '%s' (choose from %s)"
                       % (who, value, valid))
        return value

    def _fire(self, ns, a):
        if a.action == 'store_true':
            ns._set(a.dest, True)
        elif a.action == 'store_false':
            ns._set(a.dest, False)
        elif a.action == 'store_const':
            ns._set(a.dest, a.const)
        elif a.action == 'count':
            v = getattr(ns, a.dest, None)
            v = (v + 1) if isinstance(v, int) else 1
            ns._set(a.dest, v)

    def parse_args(self, args=None, namespace=None):
        ns = namespace if namespace is not None else Namespace()
        argv = list(args) if args is not None else list(sys.argv)[1:]
        # 默认值预填（append 家族复制默认列表防共享；store_true/false 隐含默认）
        for a in self._positionals:
            ns._set(a.dest, a.default)
        for a in self._optionals:
            if a.action == 'append':
                if isinstance(a.default, list):
                    ns._set(a.dest, list(a.default))
                elif isinstance(a.default, tuple):
                    ns._set(a.dest, list(a.default))
                elif a.default is None:
                    ns._set(a.dest, [])
                else:
                    ns._set(a.dest, [a.default])
            elif a.action == 'store_true' and a.default is None:
                ns._set(a.dest, False)
            elif a.action == 'store_false' and a.default is None:
                ns._set(a.dest, True)
            else:
                ns._set(a.dest, a.default)
        pi = 0
        i = 0
        only_pos = False
        n = len(argv)
        while i < n:
            tok = argv[i]
            if not only_pos and tok == '--':
                only_pos = True
                i += 1
                continue
            if not only_pos and tok.startswith('--') and len(tok) > 2:
                name, eq, inline = tok[2:].partition('=')
                key = '--' + name
                if key not in self._opts_by_name:
                    self.error('unrecognized arguments: %s' % tok)
                a = self._opts_by_name[key]
                if a.action == 'help':
                    print(self.format_help())
                    sys.exit(0)
                if a.takes_value():
                    if a.nargs is not None and eq == '=' and a.nargs != '?':
                        self.error("argument %s: ignored explicit argument '%s'"
                                   % (a.names[0], inline))
                    if a.nargs is not None:
                        if eq == '=':
                            vals = [inline]
                            i += 1
                        else:
                            vals, i = self._take_nargs(argv, i + 1, a)
                        self._store_nargs(ns, a, vals)
                        continue
                    if eq == '=':
                        value = inline
                        i += 1
                    elif i + 1 < n:
                        value = argv[i + 1]
                        i += 2
                    else:
                        self.error('argument %s: expected one argument' % a.names[0])
                    self._store(ns, a, value)
                else:
                    if eq == '=':
                        self.error("argument %s: ignored explicit argument '%s'"
                                   % (a.names[0], inline))
                    self._fire(ns, a)
                    i += 1
                continue
            if not only_pos and tok.startswith('-') and len(tok) > 1 \
                    and not _is_negative_number(tok):
                if tok not in self._opts_by_name:
                    # 短串聚类（-vvv/-abc）：全部字符须为已注册的无值短选项
                    clustered = len(tok) > 2
                    if clustered:
                        for ch in tok[1:]:
                            a2 = self._opts_by_name.get('-' + ch, None)
                            if a2 is None or a2.takes_value():
                                clustered = False
                                break
                    if clustered:
                        for ch in tok[1:]:
                            a = self._opts_by_name['-' + ch]
                            if a.action == 'help':
                                print(self.format_help())
                                sys.exit(0)
                            self._fire(ns, a)
                        i += 1
                        continue
                    self.error('unrecognized arguments: %s' % tok)
                a = self._opts_by_name[tok]
                if a.action == 'help':
                    print(self.format_help())
                    sys.exit(0)
                if a.takes_value():
                    if a.nargs is not None:
                        vals, i = self._take_nargs(argv, i + 1, a)
                        self._store_nargs(ns, a, vals)
                        continue
                    if i + 1 < n:
                        value = argv[i + 1]
                        i += 2
                    else:
                        self.error('argument %s: expected one argument' % a.names[0])
                    self._store(ns, a, value)
                else:
                    self._fire(ns, a)
                    i += 1
                continue
            # 位置参数（含子命令委派——位置槽耗尽后首个剩余 token）
            if pi < len(self._positionals):
                a = self._positionals[pi]
                pi += 1
                if a.nargs is not None:
                    reserve = 0  # C6：后续位置槽最少需求（'*' 上限扣除——末位留给必填槽）
                    for q in range(pi, len(self._positionals)):
                        np2 = self._positionals[q].nargs
                        if np2 is None or np2 == '+':
                            reserve = reserve + 1
                        elif isinstance(np2, int):
                            reserve = reserve + np2
                    vals, i = self._take_nargs(argv, i, a, reserve)
                    self._store_nargs(ns, a, vals)
                    continue
                self._store(ns, a, tok)
                i += 1
                continue
            if self._sub is not None:
                child = self._sub.map.get(tok, None)
                if child is None:
                    valid = ', '.join(sorted(self._sub.map.keys()))
                    self.error("argument %s: invalid choice: '%s' (choose from %s)"
                               % (self._sub.dest, tok, valid))
                ns._set(self._sub.dest, tok)
                child.parse_args(argv[i + 1:], ns)
                return self._finish(ns)
            self.error('unrecognized arguments: %s' % tok)
        # v0.12 #9：无剩余 token 时的可选位置槽空值消费（'?' 保持 default 预填；
        # '*' 无 default 得 []——CPython 同）；其后仍有非可选槽才 required
        while pi < len(self._positionals):
            a = self._positionals[pi]
            if a.nargs == '?':
                pi += 1
            elif a.nargs == '*':
                if a.default is None:
                    ns._set(a.dest, [])
                pi += 1
            else:
                break
        need = len(self._positionals) - pi
        names = [a.dest.upper() for a in self._positionals[pi:]]
        if self._sub is not None and len(self._sub.map) > 0:
            need += 1
            names.append(self._sub.dest)
        if need > 0:
            self.error('the following arguments are required: %s' % ', '.join(names))
        return self._finish(ns)

    def _finish(self, ns):
        for k in self._defaults:
            if not hasattr(ns, k):
                ns._set(k, self._defaults[k])
        return ns

    def error(self, message):
        sys.stderr.write(self.format_usage())
        sys.stderr.write('%s: error: %s\n' % (self.prog, message))
        sys.exit(2)

    def format_usage(self):
        items = []
        for a in self._optionals:
            if a.action == 'help':
                items.append('[-h]')
            else:
                items.append('[%s]' % a.usage_str())
        for a in self._positionals:
            items.append(a.usage_str())
        if self._sub is not None and len(self._sub.map) > 0:
            items.append('{%s}' % ','.join(sorted(self._sub.map.keys())))
        return 'usage: %s %s\n' % (self.prog, ' '.join(items))

    def format_help(self):
        out = self.format_usage() + '\n'
        if self.description:
            out = out + self.description + '\n\n'
        if len(self._positionals) > 0 or self._sub is not None:
            items = [(('  ' + a.metavar_or()), a.help or '') for a in self._positionals]
            if self._sub is not None:
                valid = ', '.join(sorted(self._sub.map.keys()))
                items.append(('  ' + self._sub.dest,
                              (self._sub.help or '') + ' (%s)' % valid if valid else (self._sub.help or '')))
            out = out + 'positional arguments:\n' + _help_section(items)
        items = []
        for a in self._optionals:
            label = ', '.join(a.names)
            if a.takes_value():
                label = label + ' ' + a.metavar_or()
            items.append(('  ' + label, a.help or ''))
        if items:
            out = out + 'options:\n' + _help_section(items)
        if self.epilog:
            out = out + self.epilog + '\n'
        return out
)PYL";

// pathlib 模块（v0.12）：Path 路径对象——CPython 观感子集。/ 拼接、name/stem/suffix/
// parent/parts（__init__ 预计算——避开 @property 历史编译坑；不可变子集）、exists/
// is_file/is_dir、cwd/iterdir/joinpath、read_text/write_text/read_bytes/write_bytes、
// mkdir(exist_ok=)。分隔符统一归一为 '/'（输入 '\\' 同样切分）；不支持：盘符、
// resolve/glob/match、open(Path) 直开（经 _s 字符串——用 read_* 或 str(p)）
static const char* PATHLIB_SRC = R"PYL(
import os

def _split_parts(s):
    parts = []
    cur = ''
    for c in s:
        if c == '/' or c == '\\':
            if cur:
                parts.append(cur)
                cur = ''
        else:
            cur += c
    if cur:
        parts.append(cur)
    return parts

class Path:
    def __init__(self, *args):
        raw = []
        abs = False
        for a in args:
            if isinstance(a, Path):
                if a._abs:  # C7：绝对 Path 段重置先前累积（CPython 同；并修 '/' 重复拼）
                    abs = True
                    raw = []
                raw.extend(list(a.parts[1:] if a._abs else a.parts))
            elif isinstance(a, str):
                if a.startswith('/') or a.startswith('\\'):
                    abs = True
                    raw = []  # C7：绝对段重置（CPython：Path('a','/b') → '/b'）
                raw.extend(_split_parts(a))
            else:
                raise TypeError('Path() argument must be str or Path, not %s'
                                % type(a).__name__)
        parts = [p for p in raw if p != '.']
        self._abs = abs
        self.parts = tuple((['/'] if abs else []) + parts)
        self._s = ('/' + '/'.join(parts)) if abs else ('/'.join(parts) if parts else '.')
        pl = self.parts
        rest = pl[1:] if abs else pl
        last = rest[len(rest) - 1] if len(rest) > 0 else ''
        self.name = last
        # C7：CPython 判据——点须非首且非尾（'..'/ 'a.' → ''；原 Path('..').suffix='.'）
        di = last.rfind('.')
        if 0 < di and di < len(last) - 1:
            self.suffix = last[di:]
            self.stem = last[:di]
        else:
            self.suffix = ''
            self.stem = last
        # parent：''. / '.' / '/' 自亲（CPython 同）；'a' → '.'（'.' 又自亲——递归必止）
        if len(rest) == 0:
            self.parent = self
        else:
            pretail = rest[:len(rest) - 1]
            if len(pretail) > 0:
                self.parent = Path('/' + '/'.join(pretail)) if abs else Path('/'.join(pretail))
            else:
                self.parent = Path('/') if abs else Path('.')

    def resolve(self):  # v0.12 #10：绝对化（CPython 另展开符号链接——差异记档）
        return Path(os.path.abspath(str(self)))

    def glob(self, pattern):  # v0.12 #10：* ? [..] 不跨 /；** 段=递归含零层
        import re as _re
        def seg_rx(seg):
            out = []
            i = 0
            while i < len(seg):
                c = seg[i]
                if c == '*':
                    if i + 1 < len(seg) and seg[i + 1] == '*':
                        out.append('.*')
                        i += 2
                    else:
                        out.append('[^/]*')
                        i += 1
                elif c == '?':
                    out.append('[^/]')
                    i += 1
                elif c == '[':
                    j = seg.find(']', i + 1)
                    if j < 0:
                        out.append(_re.escape(c))
                        i += 1
                    else:
                        body = seg[i + 1:j]
                        if body.startswith('!'):
                            body = '^' + body[1:]
                        out.append('[' + body + ']')
                        i = j + 1
                else:
                    out.append(_re.escape(c))
                    i += 1
            return ''.join(out)
        base = str(self)
        segs = pattern.split('/')
        # '**' 段 = 零或多层目录（(?:[^/]+/)*，CPython glob 语义——**/*.txt 含根层）；
        # C7：** 作尾段时改编译 (?:[^/]+/)*[^/]*——原尾 / 使任何候选（无尾 /）不匹配，
        # p.glob('**') 恒空
        parts = []
        for si, s in enumerate(segs):
            if s == '**':
                if si == len(segs) - 1:
                    parts.append('(?:[^/]+/)*[^/]*')
                else:
                    parts.append('(?:[^/]+/)*')   # 自含尾 /
            else:
                parts.append(seg_rx(s))
        full = ''
        for i, prt in enumerate(parts):
            if i > 0 and parts[i - 1] != '(?:[^/]+/)*':
                full += '/'                    # 普通段间补分隔（** 段自带尾 /）
            full += prt
        rx = _re.compile('^' + full + '$')
        if '**' in pattern:
            for root, dirs, files in os.walk(base):
                dirs.sort()
                names = sorted(dirs + files)
                for nm in names:
                    if root == base:
                        cand = nm
                    else:
                        cand = root[len(base):].replace(os.sep, '/').lstrip('/') + '/' + nm
                    if rx.match(cand):
                        yield Path(base + '/' + cand)
        else:
            cur = ['']
            for k, sg in enumerate(segs):
                rxs = _re.compile('^' + seg_rx(sg) + '$')
                nxt = []
                for d in cur:
                    try:
                        entries = sorted(os.listdir(base + '/' + d if d else base))
                    except OSError:
                        continue
                    for e in entries:
                        p = (d + '/' + e) if d else e
                        if not rxs.match(e):
                            continue
                        if k == len(segs) - 1:
                            nxt.append(p)
                        else:
                            try:
                                if os.path.isdir(base + '/' + p):
                                    nxt.append(p)
                            except OSError:
                                pass
                cur = nxt
            for p in cur:
                yield Path((base + '/' + p) if base else p)

    def __truediv__(self, other):
        if isinstance(other, str) and (other.startswith('/') or other.startswith('\\')):
            return Path(other)   # 绝对右操作数重置（CPython 语义）
        return Path(self, other)

    def __str__(self):
        return self._s

    def __repr__(self):
        kind = 'WindowsPath' if os.name == 'nt' else 'PosixPath'
        return kind + "('" + self._s + "')"

    def __eq__(self, other):
        return isinstance(other, Path) and other._s == self._s

    def __hash__(self):
        return hash(self._s)

    def joinpath(self, *ps):
        r = self
        for p in ps:
            r = r / p
        return r

    def exists(self):
        return os.path.exists(self._s)

    def is_file(self):
        return os.path.isfile(self._s)

    def is_dir(self):
        return os.path.isdir(self._s)

    @classmethod
    def cwd(cls):
        return cls(os.getcwd())

    def iterdir(self):
        for e in os.listdir(self._s):
            yield self / e

    def read_text(self, encoding=None, errors='strict'):
        if encoding is None:
            f = open(self._s, 'r')
        else:
            f = open(self._s, 'r', encoding=encoding, errors=errors)
        try:
            return f.read()
        finally:
            f.close()

    def write_text(self, text, encoding=None, errors='strict'):
        if encoding is None:
            f = open(self._s, 'w')
        else:
            f = open(self._s, 'w', encoding=encoding, errors=errors)
        try:
            f.write(text)
        finally:
            f.close()

    def read_bytes(self):
        f = open(self._s, 'rb')
        try:
            return f.read()
        finally:
            f.close()

    def write_bytes(self, data):
        f = open(self._s, 'wb')
        try:
            f.write(data)
        finally:
            f.close()

    def mkdir(self, exist_ok=False, parents=False):
        if os.path.isdir(self._s):
            if exist_ok:
                return
        elif self.exists():  # C7 杂项：存在的是文件——CPython FileExistsError（原静默返回）
            raise OSError("File exists: '%s'" % str(self))
        if parents:  # v0.12 #10：逐层建（os 无 makedirs）
            cur = []
            for part in str(self).replace(os.sep, '/').split('/'):
                if not part:
                    cur.append('')
                    continue
                cur.append(part)
                d = '/'.join(cur) if len(cur) != 1 else cur[0]
                if d and not os.path.isdir(d):
                    os.mkdir(d)
            return
        os.mkdir(self._s)
)PYL";

// logging 模块（v0.12）：日志——CPython 观感子集。Logger/getLogger 树（propagate）、
// 级别常量与过滤、debug..critical/log、Formatter（%(asctime)s/%(name)s/%(levelname)s/
// %(levelno)s/%(message)s + datefmt 手写替换——无 strftime 底座）、StreamHandler/
// FileHandler/RotatingFileHandler（maxBytes/backupCount 轮转）、basicConfig。
// 降级：exception() 无 traceback 基建按 ERROR 输出；%(module)s 近似为 name
static const char* LOGGING_SRC = R"PYL(
import sys, os, time

CRITICAL = 50
ERROR = 40
WARNING = 30
INFO = 20
DEBUG = 10
NOTSET = 0

_LEVEL_NAMES = {CRITICAL: 'CRITICAL', ERROR: 'ERROR', WARNING: 'WARNING',
                INFO: 'INFO', DEBUG: 'DEBUG', NOTSET: 'NOTSET'}

def getLevelName(lv):
    return _LEVEL_NAMES.get(lv, 'Level %d' % lv)

class LogRecord:
    def __init__(self, name, level, msg, args):
        self.name = name
        self.levelno = level
        self.levelname = getLevelName(level)
        self.msg = msg
        self.args = args
        self.message = (msg % tuple(args)) if args else msg
        t = time.time()
        self.lt = time.localtime(int(t))
        self.msecs = int((t - int(t)) * 1000)  # C11：真毫秒（原恒 '000'）
        self.asctime = '%04d-%02d-%02d %02d:%02d:%02d,%03d' % (
            self.lt['year'], self.lt['month'], self.lt['day'],
            self.lt['hour'], self.lt['minute'], self.lt['second'], self.msecs)

class Formatter:
    def __init__(self, fmt=None, datefmt=None):
        self._fmt = fmt if fmt is not None else '%(message)s'
        self._datefmt = datefmt
    def formatTime(self, record):
        if self._datefmt is None:
            return record.asctime
        lt = record.lt
        s = self._datefmt
        s = s.replace('%Y', '%04d' % lt['year'])
        s = s.replace('%m', '%02d' % lt['month'])
        s = s.replace('%d', '%02d' % lt['day'])
        s = s.replace('%H', '%02d' % lt['hour'])
        s = s.replace('%M', '%02d' % lt['minute'])
        s = s.replace('%S', '%02d' % lt['second'])
        return s
    def format(self, record):
        # C11：消息最后落位（一次性占位）——原顺序 replace 会让消息文本里的
        # %(levelname)s 等被二次展开（CPython %-字典格式化无二次展开）
        s = self._fmt
        s = s.replace('%(message)s', '\x00MSG\x00')
        s = s.replace('%(name)s', record.name)
        s = s.replace('%(levelname)s', record.levelname)
        s = s.replace('%(levelno)s', str(record.levelno))
        s = s.replace('%(asctime)s', self.formatTime(record))
        s = s.replace('%(module)s', record.name)
        s = s.replace('%(msecs)s', '%03d' % record.msecs)
        return s.replace('\x00MSG\x00', record.message)

class Handler:
    def __init__(self, level=NOTSET):
        self.level = level
        self.formatter = None
    def setFormatter(self, f):
        self.formatter = f
    def setLevel(self, lv):
        self.level = lv
    def format(self, record):
        f = self.formatter if self.formatter is not None else _default_formatter
        return f.format(record)
    def handle(self, record):
        if record.levelno >= self.level:
            self.emit(self.format(record))
    def flush(self):
        pass
    def close(self):
        pass
    def emit(self, message):
        raise NotImplementedError('Handler.emit must be overridden')

class StreamHandler(Handler):
    def __init__(self, stream=None):
        Handler.__init__(self)
        self.stream = stream if stream is not None else sys.stderr
    def emit(self, message):
        self.stream.write(message + '\n')
        self.stream.flush()
    def flush(self):
        self.stream.flush()
    def close(self):
        pass   # std 流禁关；外设流由 GC/显式 close 负责

class FileHandler(StreamHandler):
    def __init__(self, filename, mode='a', encoding=None):
        Handler.__init__(self)
        self._filename = filename
        self._encoding = encoding
        if encoding is None:
            self.stream = open(filename, mode)
        else:
            self.stream = open(filename, mode, encoding=encoding)
    def _reopen(self):
        if self._encoding is None:
            self.stream = open(self._filename, 'a')
        else:
            self.stream = open(self._filename, 'a', encoding=self._encoding)
    def emit(self, message):
        self.stream.write(message + '\n')
        self.stream.flush()
    def flush(self):
        if self.stream is not None:  # close 后 stream=None（shutdown 顺序 flush→close 容忍）
            self.stream.flush()
    def close(self):
        if self.stream is not None:
            self.stream.close()
            self.stream = None

class RotatingFileHandler(FileHandler):
    """maxBytes/backupCount 轮转：写入前判定，超限 → .1..N 依序改名（最老删除），
    重开新文件（单条可超 maxBytes——CPython 同口径）"""
    def __init__(self, filename, mode='a', maxBytes=0, backupCount=0, encoding=None):
        FileHandler.__init__(self, filename, mode, encoding)
        self.maxBytes = maxBytes
        self.backupCount = backupCount
    def shouldRollover(self, message):
        if self.maxBytes <= 0:
            return False
        try:
            sz = os.path.getsize(self._filename)
        except IOError:
            return False
        return sz + len(message) + 1 > self.maxBytes
    def doRollover(self):
        self.stream.close()
        if self.backupCount > 0:
            for i in range(self.backupCount - 1, 0, -1):
                src = '%s.%d' % (self._filename, i)
                dst = '%s.%d' % (self._filename, i + 1)
                if os.path.exists(src):
                    os.rename(src, dst)
            os.rename(self._filename, self._filename + '.1')
        else:
            os.remove(self._filename)
        self._reopen()
    def emit(self, message):
        if self.shouldRollover(message):
            self.doRollover()
        self.stream.write(message + '\n')
        self.stream.flush()

class Logger:
    def __init__(self, name):
        self.name = name
        self.level = NOTSET
        self.handlers = []
        self.parent = None
        self.propagate = True
    def setLevel(self, lv):
        self.level = lv
    def addHandler(self, h):
        if h not in self.handlers:
            self.handlers.append(h)
    def removeHandler(self, h):
        if h in self.handlers:
            self.handlers.remove(h)
    def getEffectiveLevel(self):
        lg = self
        while lg is not None:
            if lg.level != NOTSET:
                return lg.level
            lg = lg.parent
        return WARNING
    def isEnabledFor(self, lv):
        return lv >= self.getEffectiveLevel()
    def _log(self, lv, msg, args):
        if not self.isEnabledFor(lv):
            return
        self._callHandlers(LogRecord(self.name, lv, msg, args))
    def _callHandlers(self, rec):
        lg = self
        while lg is not None:
            for h in lg.handlers:
                h.handle(rec)
            if not lg.propagate:
                break
            lg = lg.parent
    def debug(self, msg, *args):
        self._log(DEBUG, msg, args)
    def info(self, msg, *args):
        self._log(INFO, msg, args)
    def warning(self, msg, *args):
        self._log(WARNING, msg, args)
    def error(self, msg, *args):
        self._log(ERROR, msg, args)
    def critical(self, msg, *args):
        self._log(CRITICAL, msg, args)
    def exception(self, msg, *args):
        self._log(ERROR, msg, args)   # 无 traceback 基建：按 ERROR 输出
    def log(self, lv, msg, *args):
        if not isinstance(lv, int):  # C29 杂项：非法级别报错（原静默忽略）
            raise TypeError('Logger.log() level must be an int, not %s'
                            % type(lv).__name__)
        self._log(lv, msg, args)

_root = Logger('root')
_registry = {'root': _root}
_default_formatter = Formatter('%(levelname)s:%(name)s:%(message)s')

def getLogger(name=None):
    if name is None or name == 'root':
        return _root
    lg = _registry.get(name, None)
    if lg is None:
        lg = Logger(name)
        lg.parent = _root
        _registry[name] = lg
    return lg

def basicConfig(level=WARNING, format=None, datefmt=None,
                filename=None, filemode='a', encoding=None, stream=None):
    """root 配置；已有 handler 则不重复（CPython 口径）。stream 与 filename
    互斥（filename 优先）；缺省流 sys.stderr（CPython 同）"""
    if len(_root.handlers) > 0:
        return
    if filename is not None:
        h = FileHandler(filename, filemode, encoding)
    else:
        h = StreamHandler(stream)
    h.setFormatter(Formatter(format, datefmt))
    _root.addHandler(h)
    _root.setLevel(level)

def shutdown():
    for lg in _registry.values():
        for h in lg.handlers:
            h.flush()
            h.close()
)PYL";

// socket 模块（v0.12）：同步（阻塞）TCP——CLI 工具/简单客户端的低门槛形态
//（asyncio 为异步形态；两者各自独立）。fd 式底座（__sock_*）+ socket.socket 对象
// 观感：connect/send/sendall/recv/close/accept；listen(host, port) 支持任意地址
//（host='' 全接口 INADDR_ANY / 本机 IP / '127.0.0.1'；port=0 自动分配返回实际口）
//——与 asyncio.start_server 的回环安全默认不同：同步侧显式放开（裁定 2026-11-20）。
// 限制：IPv4 + SOCK_STREAM；无超时/无 settimeout（阻塞直至完成或对端关闭）
static const char* SOCKET_SRC = R"PYL(
class socket:
    """同步 TCP 套接字（客户端经 connect；服务端经模块级 listen() 工厂）"""
    def __init__(self, fd=None):
        self.fd = fd
        self._closed = fd is None
    def connect(self, host, port):
        self.fd = __sock_connect(host, port)
        self._closed = False
    def fileno(self):
        return self.fd
    def send(self, data):
        """发一次（str 以 UTF-8 字节）→ 实发字节数"""
        return __sock_send(self.fd, data)
    def sendall(self, data):
        """发全部（分次补齐）；str 自动 UTF-8 化"""
        if isinstance(data, str):
            data = data.encode()
        total = 0
        n = len(data)
        while total < n:
            k = __sock_send(self.fd, data[total:])
            if k <= 0:
                raise IOError('socket send failed')
            total += k
        return None
    def recv(self, size=4096):
        """收至多 size 字节 → bytes；b'' = 对端关闭"""
        return __sock_recv(self.fd, size)
    def accept(self):
        """阻塞等连接 → 新 socket（服务端；先经模块级 listen() 建监听套接字）"""
        return socket(__sock_accept(self.fd))
    def close(self):
        if not self._closed and self.fd is not None:
            __sock_close(self.fd)
            self._closed = True
            self.fd = None
    def __enter__(self):
        return self
    def __exit__(self, *exc):
        self.close()
        return None

def create_connection(host, port):
    """CPython 便捷形态：连好即返的客户端套接字"""
    s = socket()
    s.connect(host, port)
    return s

def listen(port=0, host='127.0.0.1'):
    """建监听套接字 → (socket, 实际端口)。host='' = 全接口（INADDR_ANY）、
    本机 IP 或 '127.0.0.1'；port=0 自动分配。返回的 socket.accept() 收连接"""
    fd, actual = __sock_listen(host, port)
    return (socket(fd), actual)
)PYL";

// v0.13：gzip 模块（纯语言层，over zlib natives——D9 非核心走语言库）。容器协议
// RFC 1952：头 10 字节（FLG=0、mtime=0 定值、OS=255）+ raw deflate + LE CRC32 +
// LE ISIZE。解压侧（多成员/头域跳过/CRC·ISIZE 校验）全在 zlib 底座
// （zlib.decompress(data, 31)），本层零字节手术。
static const char* GZIP_SRC = R"PYL(
import zlib
import io

_bopen = open  # capture 内建 open（须在下方 def open 之前——方法体内裸写 open 会
               # 解析到模块级 gzip.open → 与 _GzReader/_GzWriter 无限互递归；挂死
               # 而非爆栈（TCO 复用帧）。CPython gzip.py 同款 _builtin_open 处理）

class BadGzipFile(Exception):
    pass

def compress(data, compresslevel=9):
    # 容器协议 RFC 1952 在 zlib 底座（wbits=31：头 10 字节 FLG=0/mtime=0/OS=255 +
    # raw deflate + LE CRC32 + LE ISIZE）——本层零字节手术
    if not isinstance(data, bytes) and not isinstance(data, bytearray):
        raise TypeError('gzip.compress expects bytes')
    return zlib.compress(bytes(data), compresslevel, 31)

def decompress(data):
    try:
        return zlib.decompress(data, 31)
    except zlib.error as e:
        raise BadGzipFile(str(e))

class _GzReader:   # gzip.open('rb')：整缓冲解压，包 BytesIO（带 name）
    def __init__(self, path):
        f = _bopen(path, 'rb')
        b = f.read()
        f.close()
        self.name = path
        self._buf = io.BytesIO(decompress(b))
        self.closed = False  # C15：公开 closed 属性（原 _closed——f.closed 即 AttributeError）
    def readable(self):
        return True
    def seekable(self):
        return True  # C15：底座 BytesIO 本就可 seek（整缓冲形态）
    def writable(self):
        return False
    def read(self, size=-1):
        return self._buf.read(size)
    def readline(self, size=-1):
        return self._buf.readline(size)
    def readlines(self, hint=-1):
        return self._buf.readlines(hint)
    def seek(self, *a):
        return self._buf.seek(*a)
    def tell(self):
        return self._buf.tell()
    def __iter__(self):
        return iter(self._buf.readlines())
    def close(self):
        self._buf.close()
        self.closed = True
    def __enter__(self):
        return self
    def __exit__(self, *e):
        self.close()
        return False

class _GzWriter:   # gzip.open('wb')：缓冲全量、close 一次落盘（v0.13 无流式分块）
    def __init__(self, path, compresslevel=9):
        self._path = path
        self._lvl = compresslevel
        self._b = bytearray()
        self.closed = False
    def writable(self):
        return True
    def write(self, data):
        if self.closed:
            raise ValueError('I/O operation on closed file')
        self._b.extend(data)
        return len(data)  # C15：返回字节数（CPython 同；原返回 None）
    def close(self):
        if self.closed:
            return
        self.closed = True
        f = _bopen(self._path, 'wb')
        f.write(compress(bytes(self._b), self._lvl))
        f.close()
    def __enter__(self):
        return self
    def __exit__(self, *e):
        self.close()
        return False

class _GzTextReader:  # C15：gzip.open('rt')——整缓冲解压 + 解码包 StringIO
    def __init__(self, path, encoding='utf-8'):
        r = _GzReader(path)
        self.name = path
        self._buf = io.StringIO(r.read().decode(encoding))
        r.close()
        self.closed = False
    def readable(self):
        return True
    def writable(self):
        return False
    def read(self, size=-1):
        return self._buf.read(size)
    def readline(self, size=-1):
        return self._buf.readline(size)
    def readlines(self, hint=-1):
        return self._buf.readlines(hint)
    def seek(self, *a):
        return self._buf.seek(*a)
    def tell(self):
        return self._buf.tell()
    def __iter__(self):
        return iter(self._buf.readlines())
    def close(self):
        self.closed = True
    def __enter__(self):
        return self
    def __exit__(self, *e):
        self.close()
        return False

class _GzTextWriter:  # C15：gzip.open('wt')——编码后走 _GzWriter
    def __init__(self, path, encoding='utf-8', compresslevel=9):
        self._w = _GzWriter(path, compresslevel)
        self._enc = encoding
        self.name = path
        self.closed = False
    def writable(self):
        return True
    def write(self, s):
        n = self._w.write(s.encode(self._enc))
        self.closed = self._w.closed
        return n
    def close(self):
        self._w.close()
        self.closed = True
    def __enter__(self):
        return self
    def __exit__(self, *e):
        self.close()
        return False

def open(path, mode='rb', compresslevel=9, encoding='utf-8'):
    if mode == 'rb':
        return _GzReader(path)
    if mode == 'wb':
        return _GzWriter(path, compresslevel)
    if mode == 'rt':
        return _GzTextReader(path, encoding)
    if mode == 'wt':
        return _GzTextWriter(path, encoding, compresslevel)
    raise ValueError("gzip.open mode must be 'rb', 'wb', 'rt' or 'wt'")
)PYL";

// v0.13：zipfile 模块（脚本形状层 over native 底座 __zip_*/__zipw_*——core/zip.cpp）。
// 读（namelist/infolist/getinfo/read）+ 写（writestr/write，stored+deflate）+ with；
// ZipInfo 形状对齐 CPython 子集（date_time 由底座 time_t 展开，无历法换算）。
static const char* ZIPFILE_SRC = R"PYL(
import os

ZIP_STORED = 0
ZIP_DEFLATED = 8

class BadZipFile(Exception):
    pass

class ZipInfo:
    def __init__(self, name, method=0, crc=0, csize=0, usize=0, date_time=(1980, 1, 1, 0, 0, 0)):
        self.filename = name
        self.compress_type = method
        self.CRC = crc
        self.compress_size = csize
        self.file_size = usize
        self.date_time = date_time
    def __repr__(self):
        return '<ZipInfo %r type=%d size=%d>' % (self.filename, self.compress_type, self.file_size)

class ZipFile:
    def __init__(self, path, mode='r', compression=ZIP_STORED):
        self._p = path
        self._mode = mode
        self._compression = compression  # C15：write() 跟随（原恒 DEFLATED，CPython 缺省 STORED）
        self._closed = False
        self._names = []
        self._infos = {}
        if mode == 'r':
            if not os.path.exists(path):
                raise IOError("No such file: '%s'" % path)
            try:
                rows = __zip_stat(path)
            except ValueError as e:
                raise BadZipFile(str(e))
            for r in rows:
                name, method, crc, csize, usize, dt = r
                self._names.append(name)
                self._infos[name] = ZipInfo(name, method, crc, csize, usize, dt)
        elif mode == 'w':
            try:
                __zipw_begin(path)
            except ValueError as e:
                raise BadZipFile(str(e))
        else:
            raise ValueError("ZipFile mode must be 'r' or 'w'")
    def _chk_open(self):
        if self._closed:
            raise ValueError('I/O operation on closed file')
    def namelist(self):
        return self._names[:]  # CPython：close 后走缓存不报错
    def infolist(self):
        return [self._infos[n] for n in self._names]
    def getinfo(self, name):
        if name not in self._infos:
            raise KeyError("There is no item named '%s' in the archive" % name)
        return self._infos[name]
    def read(self, name):
        self._chk_open()
        if self._mode != 'r':
            raise ValueError("read() requires mode 'r'")
        try:
            b = __zip_read(self._p, name)
        except ValueError as e:
            raise BadZipFile(str(e))
        if b is None:
            raise KeyError("There is no item named '%s' in the archive" % name)
        return b
    def writestr(self, name, data, compress_type=ZIP_STORED):
        self._chk_open()
        if self._mode != 'w':
            raise ValueError("writestr() requires mode 'w'")
        if compress_type == ZIP_STORED:
            lvl = 0
        elif compress_type == ZIP_DEFLATED:
            lvl = 6
        else:
            raise ValueError('compress_type must be ZIP_STORED or ZIP_DEFLATED')
        if isinstance(data, str):
            data = data.encode('utf-8')
        try:
            __zipw_add(self._p, name, bytes(data), lvl)
        except ValueError as e:
            raise BadZipFile(str(e))
    def write(self, path, arcname=None):
        self._chk_open()
        if arcname is None:
            arcname = path.replace('\\', '/')  # CPython：保留相对目录（规范化分隔符/去 ./）
            if arcname.startswith('./'):
                arcname = arcname[2:]
        f = open(path, 'rb')
        b = f.read()
        f.close()
        self.writestr(arcname, b, self._compression)
    def close(self):
        if self._closed:
            return
        self._closed = True
        if self._mode == 'r':
            __zip_close(self._p)  # 释放常开读者（Windows 持句柄不可删/改文件）
        else:
            try:
                __zipw_end(self._p)
            except ValueError as e:
                raise BadZipFile(str(e))
    def __enter__(self):
        return self
    def __exit__(self, *e):
        self.close()
        return False
)PYL";

// 以独立模块 env 编译执行内嵌源码；产物注册进 vm.modules（import 直接命中）
static void run_script_module(VM& vm, const char* name, const char* src) {
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = pyl_str_c(vm, name);
  m->globals = pyl_new_dict(vm);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "__name__")), v_ptrv(m->name));
  dict_set(vm, vm.modules, v_ptrv(m->name), v_ptrv(m));
  char chunk[64];
  snprintf(chunk, sizeof(chunk), "<std:%s>", name);
  Proto* p = pyl_compile(vm, src, (uint32_t)strlen(src), chunk, name);
  if (!p) {
    fprintf(stderr, "pylua: FATAL std module '%s' compilation failed\n", name);
    abort();
  }
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(m->globals);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  pyl_call(vm, v_ptrv(fn), nullptr, 0);
}

Value n_reduce(VM& vm, uint32_t args_base, int nargs, Dict* kw);  // runtime.cpp


void rt_run_script_modules(VM& vm) {
  if (getenv("PYLUA_NO_PRELUDE")) return;
  run_script_module(vm, "itertools", ITERTOOLS_SRC);
  run_script_module(vm, "functools", FUNCTOOLS_SRC);
  run_script_module(vm, "collections", COLLECTIONS_SRC);
  run_script_module(vm, "asyncio", ASYNCIO_SRC);      // v0.8：async/await 核心（无 I/O；libuv 后置段）
  run_script_module(vm, "codecs", CODECS_SRC);        // v0.11：encode/decode/lookup/open 形状层（本体在 native codec 底座）
  run_script_module(vm, "datetime", DATETIME_SRC);
  run_script_module(vm, "subprocess", SUBPROCESS_SRC);  // v0.11：os.system 直通 + 捕获/隐藏（Python 兼容形状子集）    // v0.10：timedelta/timezone/datetime（D9 迁语言库）
  run_script_module(vm, "argparse", ARGPARSE_SRC);      // v0.12：CLI 参数解析（CPython 子集）
  run_script_module(vm, "io", IO_SRC);                  // v0.12：StringIO/BytesIO + IOBase 形状
  run_script_module(vm, "typing", TYPING_SRC);           // v0.12：薄壳 + @typed 校验
  run_script_module(vm, "pathlib", PATHLIB_SRC);        // v0.12：Path 路径对象
  run_script_module(vm, "logging", LOGGING_SRC);        // v0.12：日志（级别/格式/轮转）
  run_script_module(vm, "socket", SOCKET_SRC);          // v0.12：同步 TCP（底座 __sock_*）
  run_script_module(vm, "gzip", GZIP_SRC);              // v0.13：gzip 容器层（over zlib）
  run_script_module(vm, "zipfile", ZIPFILE_SRC);        // v0.13：zip 读写（底座 __zip_*）
  // threads 模块懒加载（v0.10）：首次 import threads 时经 import.cpp 内建脚本模块
  // 挂点编译注入（pyl_run_threads_module）——不 import 的程序保持 bootstrap 基线
  // 编译足迹（规避存量 codegen 跨编译单元寄存器基址泄漏，tests/await_regs_bug_repro.pyl）
  // reduce 为 native（性能 + 语义精确）：注入 functools 模块
  {
    Value mv;
    if (dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "functools")), &mv) &&
        v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE) {
      Module* fm = (Module*)v_ptr(mv);
      Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
      n->name = pyl_str_c(vm, "reduce");
      n->fn = n_reduce;
      n->user = nullptr;
      dict_set(vm, fm->globals, v_ptrv(n->name), v_ptrv(n));
    }
  }
}

// threads 模块懒加载（v0.10）：import.cpp 挂点调用——编译 THREADS_SRC + 注入 natives
void pyl_run_threads_module(VM& vm) {
  if (getenv("PYLUA_NO_PRELUDE")) return;
  Value mv;
  if (dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "threads")), &mv))
    return;  // 已加载
  run_script_module(vm, "threads", THREADS_SRC);
  rt_register_threads(vm);
}

}  // namespace pyl

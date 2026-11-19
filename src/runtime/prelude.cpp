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
    "    def __repr__(self):\n"
    "        return '<' + type(self).__name__ + ' object>'\n"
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
    "class ZeroDivisionError(ArithmeticError):\n"
    "    pass\n"
    "class GeneratorExit(BaseException):\n"
    "    pass\n";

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
    {EXC_IMPORT, "ImportError"},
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
    "    saved = list(it)\n"
    "    while True:\n"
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
    "    while True:\n"
    "        vals = []\n"
    "        active = False\n"
    "        for i in range(len(iters)):\n"
    "            v = next(iters[i], fillvalue)\n"
    "            if v is not fillvalue:\n"
    "                active = True\n"
    "            vals.append(v)\n"
    "        if not active:\n"
    "            return\n"
    "        yield tuple(vals)\n"
    "def accumulate(it, func=None):\n"
    "    total = None\n"
    "    for x in it:\n"
    "        if total is None:\n"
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
    "def lru_cache(fn):\n"
    "    cache = {}\n"
    "    def wrapper(*a):\n"
    "        key = a\n"
    "        if key in cache:\n"
    "            return cache[key]\n"
    "        r = fn(*a)\n"
    "        cache[key] = r\n"
    "        return r\n"
    "    return wrapper\n";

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
    "    def __init__(self, factory):\n"
    "        self._factory = factory\n"
    "        self._d = {}\n"
    "    def __getitem__(self, k):\n"
    "        if k not in self._d:\n"
    "            self._d[k] = self._factory()\n"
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
    "    def __init__(self, it=None):\n"
    "        self._q = list(it) if it is not None else []\n"
    "    def append(self, x):\n"
    "        self._q.append(x)\n"
    "    def appendleft(self, x):\n"
    "        self._q.insert(0, x)\n"
    "    def pop(self):\n"
    "        return self._q.pop()\n"
    "    def popleft(self):\n"
    "        return self._q.pop(0)\n"
    "    def extend(self, it):\n"
    "        self._q.extend(it)\n"
    "    def clear(self):\n"
    "        self._q.clear()\n"
    "    def __len__(self):\n"
    "        return len(self._q)\n"
    "    def __iter__(self):\n"
    "        return iter(list(self._q))\n"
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
    "    ns = {'__init__': __init__, '__repr__': __repr__, '_fields': tuple(fl), '_asdict': _asdict}\n"
    "    return __create_class__(name, (), ns)\n";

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

}  // namespace pyl

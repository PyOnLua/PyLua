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
    "class UnicodeError(ValueError):\n"     // v0.11 编码转换系（catch ValueError 兼容 CPython）
    "    pass\n"
    "class UnicodeEncodeError(UnicodeError):\n"
    "    pass\n"
    "class UnicodeDecodeError(UnicodeError):\n"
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

// ============================================================
// v0.4 脚本库：csv / toml / hashutil
// 纯文本处理与纯计算——按"非核心功能走语言库"原则以 PyLua 源实现
// （datetime/os.path 依赖平台时间与文件系统 API，保留 native）。
// raw string literal（R"PYL(...)PYL"）承载源码：免数百行引号转义。
// 行为契约：错误消息与 tests/suite/155 冻结期望逐字一致。
// ============================================================

static const char* CSV_SRC = R"PYL(
def parse(text):
    rows = []
    row = []
    field = []
    in_quotes = False
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if in_quotes:
            if c == '"':
                if i + 1 < n and text[i + 1] == '"':
                    field.append('"')
                    i = i + 2
                else:
                    in_quotes = False
                    i = i + 1
            else:
                field.append(c)
                i = i + 1
        elif c == '"':
            in_quotes = True
            i = i + 1
        elif c == ',':
            row.append(''.join(field))
            field = []
            i = i + 1
        elif c == '\n' or c == '\r':
            if c == '\r' and i + 1 < n and text[i + 1] == '\n':
                i = i + 1
            row.append(''.join(field))
            field = []
            rows.append(row)
            row = []
            i = i + 1
        else:
            field.append(c)
            i = i + 1
    if field or row:
        row.append(''.join(field))
        rows.append(row)
    return rows

def format(rows):
    out = []
    first_row = True
    for row in rows:
        if not first_row:
            out.append('\r\n')
        first_row = False
        first_col = True
        for item in row:
            if not first_col:
                out.append(',')
            first_col = False
            f = str(item)
            need_q = False
            for c in f:
                if c == ',' or c == '"' or c == '\n' or c == '\r':
                    need_q = True
                    break
            if need_q:
                out.append('"' + f.replace('"', '""') + '"')
            else:
                out.append(f)
    return ''.join(out)
)PYL";

static const char* TOML_SRC = R"PYL(
class _P:
    def __init__(self, src):
        self.s = src
        self.i = 0
        self.n = len(src)
    def fail(self, msg):
        raise ValueError('toml: ' + msg)
    def ws(self):
        while self.i < self.n and (self.s[self.i] == ' ' or self.s[self.i] == '\t'):
            self.i = self.i + 1
    def comment(self):
        if self.i < self.n and self.s[self.i] == '#':
            while self.i < self.n and self.s[self.i] != '\n':
                self.i = self.i + 1
    def wsnl(self):
        while True:
            self.ws()
            self.comment()
            if self.i < self.n and (self.s[self.i] == '\n' or self.s[self.i] == '\r'):
                self.i = self.i + 1
                continue
            break
    def _bare(self, c):
        return (c >= '0' and c <= '9') or (c >= 'a' and c <= 'z') or \
               (c >= 'A' and c <= 'Z') or c == '_' or c == '-'
    def string(self):
        q = self.s[self.i]
        self.i = self.i + 1
        if q == "'":
            j = self.i
            while self.i < self.n and self.s[self.i] != "'":
                self.i = self.i + 1
            if self.i >= self.n:
                self.fail('unterminated literal string')
            r = self.s[j:self.i]
            self.i = self.i + 1
            return r
        out = []
        while self.i < self.n and self.s[self.i] != '"':
            c = self.s[self.i]
            if c == '\n':
                self.fail('newline in basic string')
            if c == '\\':
                self.i = self.i + 1
                if self.i >= self.n:
                    self.fail('bad escape')
                e = self.s[self.i]
                if e == 'n':
                    out.append('\n')
                elif e == 't':
                    out.append('\t')
                elif e == 'r':
                    out.append('\r')
                elif e == '"':
                    out.append('"')
                elif e == '\\':
                    out.append('\\')
                elif e == 'u':
                    if self.n - self.i < 5:
                        self.fail('bad \\u')
                    cp = 0
                    for k in range(1, 5):
                        h = self.s[self.i + k]
                        if h >= '0' and h <= '9':
                            d = ord(h) - 48
                        elif h >= 'a' and h <= 'f':
                            d = ord(h) - 87
                        elif h >= 'A' and h <= 'F':
                            d = ord(h) - 55
                        else:
                            self.fail('bad \\u')
                        cp = cp * 16 + d
                    self.i = self.i + 4
                    out.append(chr(cp))
                else:
                    self.fail('bad escape')
                self.i = self.i + 1
            else:
                out.append(c)
                self.i = self.i + 1
        if self.i >= self.n:
            self.fail('unterminated string')
        self.i = self.i + 1
        return ''.join(out)
    def key_part(self):
        if self.i < self.n and (self.s[self.i] == '"' or self.s[self.i] == "'"):
            return self.string()
        j = self.i
        while self.i < self.n and self._bare(self.s[self.i]):
            self.i = self.i + 1
        if j == self.i:
            self.fail('expected key')
        return self.s[j:self.i]
    def value(self):
        self.ws()
        if self.i >= self.n:
            self.fail('expected value')
        c = self.s[self.i]
        if c == '"' or c == "'":
            return self.string()
        if c == '[':
            return self.array()
        if c == '{':
            return self.inline()
        if c == 't' and self.n - self.i >= 4 and self.s[self.i:self.i + 4] == 'true':
            self.i = self.i + 4
            return True
        if c == 'f' and self.n - self.i >= 5 and self.s[self.i:self.i + 5] == 'false':
            self.i = self.i + 5
            return False
        return self.number()
    def _digits(self):
        got = False
        while self.i < self.n:
            c = self.s[self.i]
            if (c >= '0' and c <= '9') or c == '_':
                self.i = self.i + 1
                got = True
            else:
                break
        return got
    def number(self):
        j = self.i
        if self.i < self.n and (self.s[self.i] == '+' or self.s[self.i] == '-'):
            self.i = self.i + 1
        got = self._digits()
        isf = False
        if self.i < self.n and self.s[self.i] == '.':
            isf = True
            self.i = self.i + 1
            if self._digits():
                got = True
        if self.i < self.n and (self.s[self.i] == 'e' or self.s[self.i] == 'E'):
            isf = True
            self.i = self.i + 1
            if self.i < self.n and (self.s[self.i] == '+' or self.s[self.i] == '-'):
                self.i = self.i + 1
            self._digits()
        if not got:
            self.fail('invalid value')
        if self.i < self.n and self.s[self.i] == '-':
            self.fail('datetime values not supported')
        t = self.s[j:self.i].replace('_', '')
        if t[0] == '+':
            t = t[1:]
        if isf:
            return float(t)
        return int(t)
    def array(self):
        self.i = self.i + 1
        l = []
        self.wsnl()
        if self.i < self.n and self.s[self.i] == ']':
            self.i = self.i + 1
            return l
        while True:
            l.append(self.value())
            self.wsnl()
            if self.i < self.n and self.s[self.i] == ',':
                self.i = self.i + 1
                self.wsnl()
                if self.i < self.n and self.s[self.i] == ']':
                    break
                continue
            break
        if self.i >= self.n or self.s[self.i] != ']':
            self.fail("expected ']'")
        self.i = self.i + 1
        return l
    def inline(self):
        self.i = self.i + 1
        d = {}
        self.ws()
        if self.i < self.n and self.s[self.i] == '}':
            self.i = self.i + 1
            return d
        while True:
            self.entry(d)
            self.ws()
            if self.i < self.n and self.s[self.i] == ',':
                self.i = self.i + 1
                self.ws()
                continue
            break
        if self.i >= self.n or self.s[self.i] != '}':
            self.fail("expected '}'")
        self.i = self.i + 1
        return d
    def entry(self, d):
        keys = [self.key_part()]
        self.ws()
        while self.i < self.n and self.s[self.i] == '.':
            self.i = self.i + 1
            self.ws()
            keys.append(self.key_part())
            self.ws()
        if self.i >= self.n or self.s[self.i] != '=':
            self.fail("expected '='")
        self.i = self.i + 1
        v = self.value()
        t = d
        for k in keys[:-1]:
            sub = t.get(k)
            if not isinstance(sub, dict):
                sub = {}
                t[k] = sub
            t = sub
        last = keys[-1]
        if last in t:
            self.fail('duplicate key')
        t[last] = v
    def parse(self):
        root = {}
        cur = root
        while True:
            self.ws()
            self.comment()
            while self.i < self.n and (self.s[self.i] == '\n' or self.s[self.i] == '\r'):
                self.i = self.i + 1
            if self.i >= self.n:
                break
            if self.s[self.i] == '[':
                arr = False
                self.i = self.i + 1
                if self.i < self.n and self.s[self.i] == '[':
                    arr = True
                    self.i = self.i + 1
                self.ws()
                path = [self.key_part()]
                self.ws()
                while self.i < self.n and self.s[self.i] == '.':
                    self.i = self.i + 1
                    self.ws()
                    path.append(self.key_part())
                    self.ws()
                if self.i >= self.n or self.s[self.i] != ']':
                    self.fail("expected ']'")
                self.i = self.i + 1
                if arr:
                    if self.i >= self.n or self.s[self.i] != ']':
                        self.fail("expected ']]'")
                    self.i = self.i + 1
                t = root
                for k in path[:-1]:
                    sub = t.get(k)
                    if not isinstance(sub, dict):
                        sub = {}
                        t[k] = sub
                    t = sub
                last = path[-1]
                leaf = t.get(last)
                if arr:
                    if leaf is None:
                        arrl = []
                        t[last] = arrl
                    elif isinstance(leaf, list):
                        arrl = leaf
                    else:
                        self.fail('conflicting table definition')
                    cur = {}
                    arrl.append(cur)
                else:
                    if leaf is not None:
                        self.fail('duplicate table definition')
                    cur = {}
                    t[last] = cur
            else:
                self.entry(cur)
                self.ws()
                self.comment()
        return root

def _enc_str(s):
    out = ['"']
    for c in s:
        if c == '"':
            out.append('\\"')
        elif c == '\\':
            out.append('\\\\')
        elif c == '\n':
            out.append('\\n')
        elif c == '\t':
            out.append('\\t')
        elif c == '\r':
            out.append('\\r')
        else:
            out.append(c)
    out.append('"')
    return ''.join(out)

def _enc_key(k):
    bare = len(k) > 0
    for c in k:
        if not ((c >= '0' and c <= '9') or (c >= 'a' and c <= 'z') or \
                (c >= 'A' and c <= 'Z') or c == '_' or c == '-'):
            bare = False
            break
    if bare:
        return k
    return _enc_str(k)

def _enc_val(v, depth):
    if depth > 32:
        raise ValueError('toml: too deep')
    if v is None:
        raise ValueError('toml: cannot dump None')
    if v is True:
        return 'true'
    if v is False:
        return 'false'
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return str(v)
    if isinstance(v, str):
        return _enc_str(v)
    if isinstance(v, list):
        parts = []
        for x in v:
            parts.append(_enc_val(x, depth + 1))
        return '[' + ', '.join(parts) + ']'
    if isinstance(v, dict):
        parts = []
        for k in v:
            if not isinstance(k, str):
                raise ValueError('toml: keys must be str')
            parts.append(_enc_key(k) + ' = ' + _enc_val(v[k], depth + 1))
        return '{' + ', '.join(parts) + '}'
    raise ValueError("toml: unsupported value '" + type(v).__name__ + "'")

def _is_table_array(v):
    if not isinstance(v, list) or len(v) == 0:
        return False
    for x in v:
        if not isinstance(x, dict):
            return False
    return True

def _dump_table(d, out, path, depth):
    if depth > 32:
        raise ValueError('toml: too deep')
    for k in d:
        if not isinstance(k, str):
            raise ValueError('toml: keys must be str')
        v = d[k]
        if isinstance(v, dict) or _is_table_array(v):
            continue
        out.append(_enc_key(k) + ' = ' + _enc_val(v, 0) + '\n')
    for k in d:
        v = d[k]
        if isinstance(v, dict):
            path.append(_enc_key(k))
            out.append('\n[' + '.'.join(path) + ']\n')
            _dump_table(v, out, path, depth + 1)
            path.pop()
        elif _is_table_array(v):
            path.append(_enc_key(k))
            for t in v:
                out.append('\n[[' + '.'.join(path) + ']]\n')
                _dump_table(t, out, path, depth + 1)
            path.pop()

def loads(s):
    return _P(str(s)).parse()

def loads_file(path):
    fp = open(path, 'r')
    try:
        return loads(fp.read())
    finally:
        fp.close()

def dumps(d):
    if not isinstance(d, dict):
        raise TypeError('dumps expects dict')
    out = []
    _dump_table(d, out, [], 0)
    r = ''.join(out)
    if r and r[-1] == '\n':
        r = r[:-1]
    return r
)PYL";

static const char* HASHUTIL_SRC = R"PYL(
_B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'

# 字符串 → UTF-8 字节序列（PyLua str 为字符级语义：len/下标/迭代均按字符；
# 哈希/编码按 UTF-8 字节流——与 CPython bytes(s, 'utf-8') 对齐）
def _utf8bytes(s):
    out = []
    for ch in s:
        c = ord(ch)
        if c < 0x80:
            out.append(c)
        elif c < 0x800:
            out.append(0xC0 | (c >> 6))
            out.append(0x80 | (c & 0x3F))
        elif c < 0x10000:
            out.append(0xE0 | (c >> 12))
            out.append(0x80 | ((c >> 6) & 0x3F))
            out.append(0x80 | (c & 0x3F))
        else:
            out.append(0xF0 | (c >> 18))
            out.append(0x80 | ((c >> 12) & 0x3F))
            out.append(0x80 | ((c >> 6) & 0x3F))
            out.append(0x80 | (c & 0x3F))
    return out

def b64encode(s):
    b = _utf8bytes(str(s))
    out = []
    n = len(b)
    i = 0
    while i + 3 <= n:
        v = (b[i] << 16) | (b[i + 1] << 8) | b[i + 2]
        out.append(_B64[(v >> 18) & 63])
        out.append(_B64[(v >> 12) & 63])
        out.append(_B64[(v >> 6) & 63])
        out.append(_B64[v & 63])
        i = i + 3
    if n - i == 1:
        v = b[i] << 16
        out.append(_B64[(v >> 18) & 63])
        out.append(_B64[(v >> 12) & 63])
        out.append('==')
    elif n - i == 2:
        v = (b[i] << 16) | (b[i + 1] << 8)
        out.append(_B64[(v >> 18) & 63])
        out.append(_B64[(v >> 12) & 63])
        out.append(_B64[(v >> 6) & 63])
        out.append('=')
    return ''.join(out)

def b64decode(s):
    s = str(s)
    n = len(s)
    while n > 0 and s[n - 1] == '=':
        n = n - 1
    out = []
    acc = 0
    bits = 0
    for i in range(n):
        c = s[i]
        if c >= 'A' and c <= 'Z':
            d = ord(c) - 65
        elif c >= 'a' and c <= 'z':
            d = ord(c) - 71
        elif c >= '0' and c <= '9':
            d = ord(c) + 4
        elif c == '+':
            d = 62
        elif c == '/':
            d = 63
        elif c == '\n' or c == '\r' or c == ' ':
            continue
        else:
            raise ValueError('b64decode: invalid character')
        acc = (acc << 6) | d
        bits = bits + 6
        if bits >= 8:
            bits = bits - 8
            out.append(chr((acc >> bits) & 0xFF))
    return ''.join(out)

def _make_crc_table():
    t = []
    for i in range(256):
        c = i
        for _ in range(8):
            if c & 1:
                c = (c >> 1) ^ 0xEDB88320
            else:
                c = c >> 1
        t.append(c)
    return t

_CRC_TABLE = _make_crc_table()

def crc32(s):
    b = _utf8bytes(str(s))
    c = 0xFFFFFFFF
    for x in b:
        c = _CRC_TABLE[(c ^ x) & 0xFF] ^ (c >> 8)
    return c ^ 0xFFFFFFFF

_SHA_K = [0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
          0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
          0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
          0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
          0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
          0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
          0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
          0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
          0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
          0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
          0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2]

def _rotr32(x, n):
    return ((x >> n) | (x << (32 - n))) & 0xFFFFFFFF

def sha256_hex(s):
    b = _utf8bytes(str(s))
    n = len(b)
    bits = n * 8
    total = n + 1
    while total % 64 != 56:
        total = total + 1
    total = total + 8
    def byteat(i):
        if i < n:
            return b[i]
        if i == n:
            return 0x80
        if i >= total - 8:
            return (bits >> ((total - 1 - i) * 8)) & 0xFF
        return 0
    h = [0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19]
    K = _SHA_K
    off = 0
    while off < total:
        w = [0 for _ in range(64)]
        for i in range(16):
            w[i] = (byteat(off + i * 4) << 24) | (byteat(off + i * 4 + 1) << 16) | \
                   (byteat(off + i * 4 + 2) << 8) | byteat(off + i * 4 + 3)
        for i in range(16, 64):
            s0 = _rotr32(w[i - 15], 7) ^ _rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3)
            s1 = _rotr32(w[i - 2], 17) ^ _rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10)
            w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & 0xFFFFFFFF
        a = h[0]
        b2 = h[1]
        c = h[2]
        d = h[3]
        e = h[4]
        f = h[5]
        g = h[6]
        hh = h[7]
        for i in range(64):
            S1 = _rotr32(e, 6) ^ _rotr32(e, 11) ^ _rotr32(e, 25)
            ch = (e & f) ^ ((~e) & g)
            t1 = (hh + S1 + ch + K[i] + w[i]) & 0xFFFFFFFF
            S0 = _rotr32(a, 2) ^ _rotr32(a, 13) ^ _rotr32(a, 22)
            maj = (a & b2) ^ (a & c) ^ (b2 & c)
            t2 = S0 + maj
            hh = g
            g = f
            f = e
            e = (d + t1) & 0xFFFFFFFF
            d = c
            c = b2
            b2 = a
            a = (t1 + t2) & 0xFFFFFFFF
        h[0] = (h[0] + a) & 0xFFFFFFFF
        h[1] = (h[1] + b2) & 0xFFFFFFFF
        h[2] = (h[2] + c) & 0xFFFFFFFF
        h[3] = (h[3] + d) & 0xFFFFFFFF
        h[4] = (h[4] + e) & 0xFFFFFFFF
        h[5] = (h[5] + f) & 0xFFFFFFFF
        h[6] = (h[6] + g) & 0xFFFFFFFF
        h[7] = (h[7] + hh) & 0xFFFFFFFF
        off = off + 64
    out = []
    for x in h:
        out.append('%08x' % x)
    return ''.join(out)
)PYL";


static const char* ASYNCIO_SRC = R"PYL(
# asyncio 核心（v0.8.1）——**无栈 async/await 协程模型**：
# async 函数编译为生成器（帧即状态机，await=yield 挂起点，协程间以 send 值传递），
# 无独立执行栈；Task 为驱动器，事件循环为纯调度器。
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
        self._callbacks = []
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
    def _schedule_callbacks(self):
        while len(self._callbacks) > 0:
            fn = self._callbacks.pop(0)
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
#（本子集无 Future.cancel——unless_cancelled 退化为 not done 防御）
def _set_result_unless_cancelled(fut, res):
    if not fut.done():
        fut.set_result(res)

# ---------- tasks.py：Task（无栈协程驱动器；__step/__wakeup）----------
class Task(Future):
    def __init__(self, coro, *, loop=None):
        Future.__init__(self, loop=loop)
        self._coro = coro
        self._loop.call_soon(self.__step, None)
    def __step(self, v):
        if self._done:
            return
        try:
            r = self._coro.send(v)
        except Exception as e:        # 协程终结于异常 → Task 失败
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
            r.add_done_callback(self.__wakeup)
        else:
            self.set_result(r)
    def __wakeup(self, fut):
        e = fut.exception()
        if e is not None:
            try:
                r = self._coro.throw(e)  # 注入 await 点（异常穿透）
            except Exception as e2:
                self.set_exception(e2)
                return
            self._post(r)               # 三态同 send：捕获后续跑 / 挂新 Future / return
            return
        self.__step(fut.result())

# ---------- base_events.py：事件循环（_ready FIFO + _scheduled 定时器堆语义）----------
class _EventLoop:
    def __init__(self):
        self._ready = []              # Handle FIFO（deque 语义：pop(0)）
        self._scheduled = []          # TimerHandle 列表（heap 语义：每次取 _when 最小）
        self._stopping = False
        self._running = False
    def time(self):
        return time.time()
    def create_future(self):
        return Future(loop=self)
    def _call_soon(self, callback, args):
        self._ready.append(Handle(callback, args, self))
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
        for h in self._scheduled:
            if h._cancelled:
                continue
            if h._when <= now:
                self._ready.append(h)
            else:
                rest.append(h)
        self._scheduled = rest
        if len(self._ready) == 0:
            # 空转点（v0.9）：有挂起的 async socket 操作 → 底层 poll（平台最优
            # 后端：Win=IOCP / Linux=epoll / macOS,BSD,iOS=kqueue / 其余 select）
            # 阻塞至最早 timer 到期或首个完成；事件即刻注入回调队列
            timeout_ms = -1
            if len(self._scheduled) > 0:
                d = (self._scheduled[0]._when - now) * 1000
                for h in self._scheduled:
                    d2 = (h._when - now) * 1000
                    if d2 < d:
                        d = d2
                timeout_ms = int(d) if d > 0 else 0
            if __aio_pending() > 0 or (_threads_waiting is not None and _threads_waiting()):
                # threads 挂起等待时同样走 poll：跨线程唤醒（Win=PQCS / POSIX=self-pipe）
                # 使其提前返回，回到本方法顶部的 drain 收割
                for ev in __aio_poll_take(timeout_ms):
                    _aio_dispatch(ev)
                return
            if len(self._scheduled) > 0:
                nearest = self._scheduled[0]._when
                for h in self._scheduled:
                    if h._when < nearest:
                        nearest = h._when
                d = nearest - self.time()
                if d > 0:
                    time.sleep(d)     # 纯脚本段：空转至最近到期（无 I/O 句柄）
                return
            raise RuntimeError('Event loop is empty (deadlock: no ready/timer callbacks)')
        self._ready.pop(0)._run()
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
# 语言无 async with → 显式 join 收口：
#     tg = asyncio.TaskGroup()
#     tg.create_task(c1()); tg.create_task(c2())
#     await tg.join()
# 语义差异（无取消基建）：失败不中断兄弟任务，全部结束后抛 ExceptionGroup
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
        """等待全部子任务；任一失败 → 全部结束后抛 ExceptionGroup（≥1 即抛）"""
        if self._joined:
            raise RuntimeError('TaskGroup join() called twice')
        self._joined = True
        while self._tasks:
            t = self._tasks[0]
            try:
                await t
            except BaseException as e:
                self._errors.append(e)
            self._tasks.pop(0)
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
        return timedelta._mk(int(self._us * n))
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
        secs, mus = divmod(us, 1000000)
        h = secs // 3600
        mi = (secs // 60) % 60
        if mus:
            return 'UTC%s%02d:%02d:%06d' % (sign, h, mi, mus)
        return 'UTC%s%02d:%02d' % (sign, h, mi)
    def __repr__(self):
        return 'datetime.timezone(timedelta(seconds=%d))' % (self._offset // 1000000)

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
        if tz is None:
            lt = time.localtime(whole)
            return cls(lt['year'], lt['month'], lt['day'], lt['hour'],
                       lt['minute'], lt['second'], mus, None)
        gt = time.gmtime(whole)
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
            h = us // 3600000000
            mi = (us // 60000000) % 60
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

_WATCH = {}

def _drain():
    for obj in list(_WATCH.keys()):
        r = __th_watch(obj)
        if r is not None:
            fut = _WATCH.pop(obj)
            if not fut.done():
                fut.set_result(r)

def _waiting():
    return len(_WATCH) > 0

asyncio._threads_drain = _drain
asyncio._threads_waiting = _waiting

async def ajoin(t):
    r = __th_watch(t)
    if r is None:
        fut = asyncio.get_event_loop().create_future()
        _WATCH[t] = fut
        r = await fut
    if not r[0]:
        raise RuntimeError('thread failed: ' + r[1])
    return serialize.loads(r[1])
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
// format_help）。不支持：nargs、长选项前缀缩写、互斥组、parse_known_args、-fvalue
// 连写。error() → stderr + exit(2)（硬退出，CLI 观感一致）；依赖 sys.argv（CLI 填充）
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
                 metavar=None, dest=None):
        self.names = list(names)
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
                 dest=kw.get('dest', None))
        if a.action not in ('store', 'store_true', 'store_false', 'store_const',
                            'append', 'count', 'help'):
            raise ValueError("add_argument: unknown action '%s'" % a.action)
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
        else:
            ns._set(a.dest, value)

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
                raw.extend(list(a.parts))
                if a._abs:
                    abs = True
            elif isinstance(a, str):
                if a.startswith('/') or a.startswith('\\'):
                    abs = True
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
        if last != '' and '.' in last[1:]:
            di = last.rfind('.')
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

    def mkdir(self, exist_ok=False):
        if exist_ok and self.exists():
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
        self.lt = time.localtime(int(time.time()))
        self.asctime = '%04d-%02d-%02d %02d:%02d:%02d' % (
            self.lt['year'], self.lt['month'], self.lt['day'],
            self.lt['hour'], self.lt['minute'], self.lt['second'])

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
        s = self._fmt
        s = s.replace('%(message)s', record.message)
        s = s.replace('%(name)s', record.name)
        s = s.replace('%(levelname)s', record.levelname)
        s = s.replace('%(levelno)s', str(record.levelno))
        s = s.replace('%(asctime)s', self.formatTime(record))
        s = s.replace('%(module)s', record.name)
        s = s.replace('%(msecs)s', '000')
        return s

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
        if isinstance(lv, int):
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
  run_script_module(vm, "csv", CSV_SRC);          // v0.4：纯文本/纯计算走脚本库
  run_script_module(vm, "toml", TOML_SRC);
  run_script_module(vm, "hashutil", HASHUTIL_SRC);
  run_script_module(vm, "asyncio", ASYNCIO_SRC);      // v0.8：async/await 核心（无 I/O；libuv 后置段）
  run_script_module(vm, "codecs", CODECS_SRC);        // v0.11：encode/decode/lookup/open 形状层（本体在 native codec 底座）
  run_script_module(vm, "datetime", DATETIME_SRC);
  run_script_module(vm, "subprocess", SUBPROCESS_SRC);  // v0.11：os.system 直通 + 捕获/隐藏（Python 兼容形状子集）    // v0.10：timedelta/timezone/datetime（D9 迁语言库）
  run_script_module(vm, "argparse", ARGPARSE_SRC);      // v0.12：CLI 参数解析（CPython 子集）
  run_script_module(vm, "pathlib", PATHLIB_SRC);        // v0.12：Path 路径对象
  run_script_module(vm, "logging", LOGGING_SRC);        // v0.12：日志（级别/格式/轮转）
  run_script_module(vm, "socket", SOCKET_SRC);          // v0.12：同步 TCP（底座 __sock_*）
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

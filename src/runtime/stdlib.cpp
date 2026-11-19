// stdlib.cpp — 标准库模块（native 实现）：math / time / random / sys / os / json / gc。
// 各模块构造为 Module 对象并预填 vm.modules（import 命中缓存）。

#include "../pyl.h"
#include <cmath>
#include <ctime>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/time.h>
#include <unistd.h>
#endif

namespace pyl {

// ---------------- 模块注册助手 ----------------
static Module* new_module(VM& vm, const char* name) {
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = pyl_str_c(vm, name);
  m->globals = pyl_new_dict(vm);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "__name__")), v_ptrv(m->name));
  dict_set(vm, vm.modules, v_ptrv(m->name), v_ptrv(m));
  return m;
}
static void mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set(vm, m->globals, v_ptrv(n->name), v_ptrv(n));
}
static void mod_num(VM& vm, Module* m, const char* name, double v) {
  // 先界检后转换：inf/nan 直接 (int64_t) 是 UB（math.inf 常量会走到这里）
  bool as_int = v >= -9.2e18 && v <= 9.2e18 && v == (double)(int64_t)v;
  Value val = as_int ? pyl_int(vm, (int64_t)v) : v_dblv(v);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, name)), val);
}

#define ARG(i) (vm.co->stack[args_base + (i)])
#define NA1() do { if (nargs < 1) pyl_error(vm, EXC_TYPE, "missing argument"); } while (0)

// ---------------- math ----------------
static double argd(VM& vm, uint32_t args_base, int i) { return v_as_double(vm, vm.co->stack[args_base + i]); }

#define MATH1(NAME, EXPR)                                                    \
  static Value mm_##NAME(VM& vm, uint32_t args_base, int nargs, Dict*) {     \
    NA1();                                                                    \
    double x = argd(vm, args_base, 0);                                        \
    (void)x;                                                                  \
    return v_dblv(EXPR);                                                      \
  }
MATH1(sqrt, sqrt(x))
MATH1(sin, sin(x))
MATH1(cos, cos(x))
MATH1(tan, tan(x))
MATH1(exp, exp(x))
MATH1(log, log(x))
MATH1(log2, log2(x))
MATH1(log10, log10(x))
MATH1(floor, (double)floor(x))
MATH1(ceil, (double)ceil(x))
MATH1(fabs, fabs(x))
MATH1(asin, asin(x))
MATH1(acos, acos(x))
MATH1(atan, atan(x))
static Value mm_atan2(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  return v_dblv(atan2(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_pow(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  return pyl_arith(vm, OP_POW, ARG(0), ARG(1));
}
static Value mm_fmod(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  return v_dblv(fmod(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_isnan(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  return (v_is_double(ARG(0)) && v_dbl(ARG(0)) != v_dbl(ARG(0))) ? VAL_TRUE : VAL_FALSE;
}
static Value mm_isinf(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  return (v_is_double(ARG(0)) && (v_dbl(ARG(0)) == HUGE_VAL || v_dbl(ARG(0)) == -HUGE_VAL)) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- time ----------------
static double now_sec() {
#ifdef _WIN32
  static LARGE_INTEGER freq = {};
  static BOOL ok = QueryPerformanceFrequency(&freq);
  (void)ok;  // 初始化即完成，返回值无需检查（QPF 在 Vista+ 恒成功）
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart / (double)freq.QuadPart;
#else
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
#endif
}
static Value tm_time(VM& vm, uint32_t args_base, int nargs, Dict*) { (void)vm; (void)args_base; (void)nargs; return v_dblv(now_sec()); }
static Value tm_sleep(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  double sec = argd(vm, args_base, 0);
  if (sec < 0) sec = 0;
  if (sec > 3600) sec = 3600;  // 上限防滥用
#ifdef _WIN32
  Sleep((DWORD)(sec * 1000.0));
#else
  usleep((useconds_t)(sec * 1000000.0));
#endif
  return VAL_NONE;
}
static Value tm_clock(VM& vm, uint32_t args_base, int nargs, Dict*) { (void)args_base; (void)nargs; return v_dblv((double)clock() / CLOCKS_PER_SEC); }

// ---------------- random — xorshift64* ----------------
static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rng_next() {
  rng_state ^= rng_state >> 12;
  rng_state ^= rng_state << 25;
  rng_state ^= rng_state >> 27;
  return rng_state * 0x2545F4914F6CDD1Dull;
}
static Value rd_random(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)vm; (void)args_base; (void)nargs;
  return v_dblv((double)(rng_next() >> 11) / (double)(1ull << 53));
}
static Value rd_randint(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  int64_t lo, hi;
  if (!v_as_int64(vm, ARG(0), &lo) || !v_as_int64(vm, ARG(1), &hi))
    pyl_error(vm, EXC_TYPE, "randint expects ints");
  if (lo > hi) pyl_error(vm, EXC_VALUE, "randint: empty range");
  return pyl_int(vm, lo + (int64_t)(rng_next() % (uint64_t)(hi - lo + 1)));
}
static Value rd_seed(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  int64_t s;
  if (!v_as_int64(vm, ARG(0), &s)) s = (int64_t)(uintptr_t)&rng_state;
  rng_state = (uint64_t)s ? (uint64_t)s : 0x9E3779B97F4A7C15ull;
  return VAL_NONE;
}
static Value rd_choice(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  List* l = pyl_new_list(vm);
  Value it = pyl_getiter(vm, ARG(0)), out;
  while (pyl_iternext(vm, it, &out)) list_push(vm, l, out);
  if (l->size == 0) pyl_error(vm, EXC_INDEX, "choice from empty sequence");
  return l->items[rng_next() % l->size];
}
static Value rd_shuffle(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "shuffle expects list");
  List* l = (List*)v_ptr(ARG(0));
  for (int64_t i = l->size - 1; i > 0; i--) {
    int64_t j = (int64_t)(rng_next() % (uint64_t)(i + 1));
    Value t = l->items[i];
    l->items[i] = l->items[j];
    l->items[j] = t;
  }
  return VAL_NONE;
}

// ---------------- sys ----------------
static Value sy_exit(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)vm;
  int64_t code = 0;
  if (nargs >= 1) v_as_int64(vm, vm.co->stack[args_base], &code);
  exit((int)code);
}

// ---------------- os（最小集） ----------------
static Value os_getenv(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "getenv expects str");
  const char* v = getenv(((Str*)v_ptr(ARG(0)))->data);
  if (!v) return VAL_NONE;
  return v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
}
static Value os_sep(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)vm; (void)args_base; (void)nargs;
#ifdef _WIN32
  return v_ptrv(pyl_str_new(vm, "\\", 1, true));
#else
  return v_ptrv(pyl_str_new(vm, "/", 1, true));
#endif
}
static Value os_system(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "system expects str");
  // 受限执行：仅允许白名单命令形态（echo/dir/ls 等）→ v1 直接禁止，避免命令注入
  pyl_error(vm, EXC_RUNTIME, "os.system is disabled in this build");
}
static Value os_remove(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "remove expects str");
  Str* p = (Str*)v_ptr(ARG(0));
  // Windows：句柄未关闭时删除失败。先做一次全量回收，令已不可达的
  // File 对象（如 open(...).readline() 临时文件）确定性地 fclose，再删。
  gc_full(vm);
  if (remove(p->data) != 0)
    pyl_error(vm, EXC_IO, "cannot remove '%s'", p->data);
  return VAL_NONE;
}

// ---------------- json（encode/decode） ----------------
static void json_encode_val(VM& vm, Value v, StrBuf& sb, int depth);

static void json_encode_str(VM& vm, Str* s, StrBuf& sb) {
  sb.putc1(vm, '"');
  for (uint32_t i = 0; i < s->len; i++) {
    unsigned char c = (unsigned char)s->data[i];
    switch (c) {
      case '"': sb.put(vm, "\\\"", 2); break;
      case '\\': sb.put(vm, "\\\\", 2); break;
      case '\n': sb.put(vm, "\\n", 2); break;
      case '\t': sb.put(vm, "\\t", 2); break;
      case '\r': sb.put(vm, "\\r", 2); break;
      default:
        if (c < 0x20) sb.printfmt(vm, "\\u%04x", c);
        else sb.putc1(vm, (char)c);
    }
  }
  sb.putc1(vm, '"');
}

static void json_encode_val(VM& vm, Value v, StrBuf& sb, int depth) {
  if (depth > 64) { sb.put(vm, "null", 4); return; }
  if (v == VAL_NONE) { sb.put(vm, "null", 4); return; }
  if (v == VAL_TRUE) { sb.put(vm, "true", 4); return; }
  if (v == VAL_FALSE) { sb.put(vm, "false", 5); return; }
  if (v_is_int(v)) { sb.printfmt(vm, "%lld", (long long)v_int(v)); return; }
  if (v_is_double(v)) {
    double d = v_dbl(v);
    if (d != d || d == HUGE_VAL || d == -HUGE_VAL) { sb.put(vm, "null", 4); return; }
    Str* r = dbl_repr(vm, d);
    sb.put(vm, r->data, r->len);
    return;
  }
  if (!v_is_ptr(v)) { sb.put(vm, "null", 4); return; }
  GCObject* o = v_ptr(v);
  // 元素可为自定义实例：pyl_strvalue 触发脚本 __str__ → GC 安全线；
  // 容器在递归编码期间挂根（C 局部链不受根集保护）
  uint32_t pin = gc_pin(vm, v);
  switch (o->tt) {
    case T_STR: {
      json_encode_str(vm, (Str*)o, sb);
      break;
    }
    case T_LIST: {
      List* l = (List*)o;
      sb.putc1(vm, '[');
      for (uint32_t i = 0; i < l->size; i++) {
        if (i) sb.putc1(vm, ',');
        json_encode_val(vm, l->items[i], sb, depth + 1);
      }
      sb.putc1(vm, ']');
      break;
    }
    case T_TUPLE: {
      Tuple* t = (Tuple*)o;
      sb.putc1(vm, '[');
      for (uint32_t i = 0; i < t->len; i++) {
        if (i) sb.putc1(vm, ',');
        json_encode_val(vm, t->items[i], sb, depth + 1);
      }
      sb.putc1(vm, ']');
      break;
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      sb.putc1(vm, '{');
      bool first = true;
      for (uint32_t i = 0; i < d->esize; i++) {
        if (d->entries[i].k == VAL_UNDEF) continue;
        if (!first) sb.putc1(vm, ',');
        first = false;
        Str* k = pyl_strvalue(vm, d->entries[i].k);
        json_encode_str(vm, k, sb);
        sb.putc1(vm, ':');
        json_encode_val(vm, d->entries[i].v, sb, depth + 1);
      }
      sb.putc1(vm, '}');
      break;
    }
    default: {
      Str* r = pyl_strvalue(vm, v);
      json_encode_str(vm, r, sb);
      break;
    }
  }
  gc_unpin(vm, pin);
}

struct JsonParser {
  VM& vm;
  const char* p;
  const char* end;
  JsonParser(VM& v, const char* s, const char* e) : vm(v), p(s), end(e) {}
  void ws() { while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++; }
  Value parse() {
    ws();
    if (p >= end) pyl_error(vm, EXC_VALUE, "json: empty input");
    switch (*p) {
      case '{': return parse_obj();
      case '[': return parse_arr();
      case '"': return v_ptrv(parse_str());
      case 't':
        expect("true");
        return VAL_TRUE;
      case 'f':
        expect("false");
        return VAL_FALSE;
      case 'n':
        expect("null");
        return VAL_NONE;
      default: return parse_num();
    }
  }
  void expect(const char* lit) {
    size_t n = strlen(lit);
    if ((size_t)(end - p) < n || memcmp(p, lit, n) != 0)
      pyl_error(vm, EXC_VALUE, "json: invalid literal");
    p += n;
  }
  Str* parse_str() {
    p++;  // "
    StrBuf sb;
    sb.init();
    while (p < end && *p != '"') {
      if (*p == '\\') {
        p++;
        if (p >= end) break;
        switch (*p) {
          case 'n': sb.putc1(vm, '\n'); break;
          case 't': sb.putc1(vm, '\t'); break;
          case 'r': sb.putc1(vm, '\r'); break;
          case '"': sb.putc1(vm, '"'); break;
          case '\\': sb.putc1(vm, '\\'); break;
          case '/': sb.putc1(vm, '/'); break;
          case 'u': {
            if (end - p < 5) pyl_error(vm, EXC_VALUE, "json: bad \\u");
            uint32_t cp = 0;
            for (int i = 1; i <= 4; i++) {
              char h = p[i];
              int d = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10
                                                : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
              if (d < 0) pyl_error(vm, EXC_VALUE, "json: bad \\u");
              cp = cp * 16 + (uint32_t)d;
            }
            p += 4;
            char ub[4];
            uint32_t un = 0;
            if (cp < 0x80) ub[un++] = (char)cp;
            else if (cp < 0x800) {
              ub[un++] = (char)(0xC0 | (cp >> 6));
              ub[un++] = (char)(0x80 | (cp & 0x3F));
            } else {
              ub[un++] = (char)(0xE0 | (cp >> 12));
              ub[un++] = (char)(0x80 | ((cp >> 6) & 0x3F));
              ub[un++] = (char)(0x80 | (cp & 0x3F));
            }
            sb.put(vm, ub, un);
            break;
          }
          default: pyl_error(vm, EXC_VALUE, "json: bad escape");
        }
        p++;
      } else {
        sb.putc1(vm, *p);
        p++;
      }
    }
    if (p >= end) pyl_error(vm, EXC_VALUE, "json: unterminated string");
    p++;  // "
    return sb.finish(vm, false);
  }
  Value parse_num() {
    char* e = nullptr;
    double d = strtod(p, &e);
    if (e == p) pyl_error(vm, EXC_VALUE, "json: invalid number");
    p = e;
    // 先界检后转换（超大值直接 (int64_t) 是 UB）
    if (fabs(d) < 9.2e18 && d == (double)(int64_t)d) return pyl_int(vm, (int64_t)d);
    return v_dblv(d);
  }
  Value parse_arr() {
    p++;  // [
    List* l = pyl_new_list(vm);
    ws();
    if (p < end && *p == ']') { p++; return v_ptrv(l); }
    while (p < end) {
      list_push(vm, l, parse());
      ws();
      if (p < end && *p == ',') { p++; ws(); continue; }
      break;
    }
    if (p >= end || *p != ']') pyl_error(vm, EXC_VALUE, "json: expected ']'");
    p++;
    return v_ptrv(l);
  }
  Value parse_obj() {
    p++;  // {
    Dict* d = pyl_new_dict(vm);
    ws();
    if (p < end && *p == '}') { p++; return v_ptrv(d); }
    while (p < end) {
      ws();
      if (p >= end || *p != '"') pyl_error(vm, EXC_VALUE, "json: expected key");
      Str* k = parse_str();
      ws();
      if (p >= end || *p != ':') pyl_error(vm, EXC_VALUE, "json: expected ':'");
      p++;
      Value v = parse();
      dict_set(vm, d, v_ptrv(k), v);
      ws();
      if (p < end && *p == ',') { p++; continue; }
      break;
    }
    if (p >= end || *p != '}') pyl_error(vm, EXC_VALUE, "json: expected '}'");
    p++;
    return v_ptrv(d);
  }
};

static Value js_dumps(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  StrBuf sb;
  sb.init();
  json_encode_val(vm, ARG(0), sb, 0);
  return v_ptrv(sb.finish(vm, false));
}
static Value js_loads(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* s = pyl_strvalue(vm, ARG(0));
  JsonParser jp(vm, s->data, s->data + s->len);
  return jp.parse();
}

// ---------------- gc 模块 ----------------
static Value gc_collect(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  gc_full(vm);
  return VAL_NONE;
}
static Value gc_stats(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  Dict* d = pyl_new_dict(vm);
  dict_set(vm, d, v_ptrv(pyl_str_c(vm, "objects_bytes")), pyl_int(vm, (int64_t)vm.gc.total_bytes));
  uint32_t cnt = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) cnt++;
  dict_set(vm, d, v_ptrv(pyl_str_c(vm, "objects")), pyl_int(vm, cnt));
  return v_ptrv(d);
}
static Value gc_stress_on(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  vm.gc.stress = 1;
  return VAL_NONE;
}
static Value gc_stress_off(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  vm.gc.stress = 0;
  return VAL_NONE;
}

void rt_register_stdlib(VM& vm) {
  Module* math = new_module(vm, "math");
  mod_fn(vm, math, "sqrt", mm_sqrt);
  mod_fn(vm, math, "sin", mm_sin);
  mod_fn(vm, math, "cos", mm_cos);
  mod_fn(vm, math, "tan", mm_tan);
  mod_fn(vm, math, "asin", mm_asin);
  mod_fn(vm, math, "acos", mm_acos);
  mod_fn(vm, math, "atan", mm_atan);
  mod_fn(vm, math, "atan2", mm_atan2);
  mod_fn(vm, math, "exp", mm_exp);
  mod_fn(vm, math, "log", mm_log);
  mod_fn(vm, math, "log2", mm_log2);
  mod_fn(vm, math, "log10", mm_log10);
  mod_fn(vm, math, "floor", mm_floor);
  mod_fn(vm, math, "ceil", mm_ceil);
  mod_fn(vm, math, "fabs", mm_fabs);
  mod_fn(vm, math, "pow", mm_pow);
  mod_fn(vm, math, "fmod", mm_fmod);
  mod_fn(vm, math, "isnan", mm_isnan);
  mod_fn(vm, math, "isinf", mm_isinf);
  mod_num(vm, math, "pi", 3.141592653589793);
  mod_num(vm, math, "e", 2.718281828459045);
  mod_num(vm, math, "inf", HUGE_VAL);

  Module* time = new_module(vm, "time");
  mod_fn(vm, time, "time", tm_time);
  mod_fn(vm, time, "clock", tm_clock);
  mod_fn(vm, time, "sleep", tm_sleep);

  Module* random = new_module(vm, "random");
  mod_fn(vm, random, "random", rd_random);
  mod_fn(vm, random, "randint", rd_randint);
  mod_fn(vm, random, "seed", rd_seed);
  mod_fn(vm, random, "choice", rd_choice);
  mod_fn(vm, random, "shuffle", rd_shuffle);

  Module* sys = new_module(vm, "sys");
  mod_fn(vm, sys, "exit", sy_exit);
  {
    List* path = pyl_new_list(vm);
    const char* env = getenv("PYLUAPATH");
    if (env) list_push(vm, path, v_ptrv(pyl_str_new(vm, env, (uint32_t)strlen(env), false)));
    list_push(vm, path, v_ptrv(pyl_str_new(vm, ".", 1, true)));
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "path")), v_ptrv(path));
  }
  dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "argv")), v_ptrv(pyl_new_list(vm)));

  Module* os = new_module(vm, "os");
  mod_fn(vm, os, "getenv", os_getenv);
  mod_fn(vm, os, "sep", os_sep);
  mod_fn(vm, os, "system", os_system);
  mod_fn(vm, os, "remove", os_remove);

  Module* json = new_module(vm, "json");
  mod_fn(vm, json, "dumps", js_dumps);
  mod_fn(vm, json, "loads", js_loads);

  Module* gcm = new_module(vm, "gc");
  mod_fn(vm, gcm, "collect", gc_collect);
  mod_fn(vm, gcm, "stats", gc_stats);
  mod_fn(vm, gcm, "stress_on", gc_stress_on);
  mod_fn(vm, gcm, "stress_off", gc_stress_off);
}

}  // namespace pyl

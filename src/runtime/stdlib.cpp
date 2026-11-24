// stdlib.cpp — 标准库模块（native 实现）：math / time / random / sys / os / json / gc
//   + v0.4：datetime / os.path（依赖平台时间/文件系统 API）。
// 纯计算模块（itertools/functools/collections 等）走脚本库
// ——prelude.cpp 内嵌源码（"非核心功能走语言库"原则，技术方案 D9）。
// json 例外：效率优先裁定保留内置实现（数据交换热路径，不迁语言库——D9）。
// 各模块构造为 Module 对象并预填 vm.modules（import 命中缓存）。

#include "../pyl.h"
#include <cmath>
#include <ctime>
#include <string>
#include <vector>
#include <algorithm>
#include <unordered_set>
#include <unordered_map>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>        // v0.12：os.chdir（_chdir）
#include <sys/utime.h>     // v0.12：os.utime（_utime）
#include <sys/stat.h>      // v0.12：os.stat（_stat64）
#else
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>
#include <sys/stat.h>
#endif

namespace pyl {

// ---------------- 模块注册助手 ----------------
static Module* new_module(VM& vm, const char* name) {
  // B 级（2026-11-23 NTH 收口轮）：构造窗挂根（exec_std_module 同口径）——m 注册
  // 进 modules 前为裸对象，emergency GC 可扫（悬垂 Module 进 modules 缓存）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  Rooted<Module*> rm(vm, m);
  m->name = nullptr;  // 先清（2026-11-23）：半建窗 emergency traverse 安全
  m->globals = nullptr;
  m->name = pyl_str_c(vm, name);
  m->globals = pyl_new_dict(vm);
  Str* kname = pyl_str_c(vm, "__name__");
  Rooted<Str*> rk(vm, kname);  // 临时键跨 dict_set rehash 窗
  dict_set(vm, m->globals, v_ptrv(kname), v_ptrv(m->name));
  dict_set(vm, vm.modules, v_ptrv(m->name), v_ptrv(m));  // 注册（m 转 modules 生根）
  return m;
}
static void mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {
  // B 级（2026-11-23 NTH 收口轮）：构造窗挂根（reg_native 同型；m 已由调用方注册生根）
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  Rooted<Native*> rn(vm, n);
  n->name = nullptr;  // 先清（2026-11-23）：半建窗 emergency traverse 安全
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
// ---- 2026-11-22 借鉴轮 B：gcd/lcm/isqrt/factorial/hypot ----
static int64_t u64_gcd(int64_t a, int64_t b) {
  uint64_t x = (uint64_t)(a < 0 ? -(a + 1) + 1 : a), y = (uint64_t)(b < 0 ? -(b + 1) + 1 : b);
  while (y) {
    uint64_t t = x % y;
    x = y;
    y = t;
  }
  return (int64_t)x;
}
static Value mm_gcd(VM& vm, uint32_t args_base, int nargs, Dict*) {
  int64_t r = 0;
  for (int i = 0; i < nargs; i++) {
    int64_t v;
    if (!v_as_int64(vm, ARG(i), &v)) pyl_error(vm, EXC_TYPE, "gcd expects integers");
    r = u64_gcd(r, v);
  }
  return pyl_int(vm, r);
}
static Value mm_lcm(VM& vm, uint32_t args_base, int nargs, Dict*) {
  int64_t r = 1;
  for (int i = 0; i < nargs; i++) {
    int64_t v;
    if (!v_as_int64(vm, ARG(i), &v)) pyl_error(vm, EXC_TYPE, "lcm expects integers");
    if (v == 0) return pyl_int(vm, 0);
    int64_t g = u64_gcd(r, v);
    int64_t o = v < 0 ? -(v + 1) + 1 : v;
    r = r / g * o;
  }
  return pyl_int(vm, r);
}
static Value mm_isqrt(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  int64_t v;
  if (!v_as_int64(vm, ARG(0), &v)) pyl_error(vm, EXC_TYPE, "isqrt expects int");
  if (v < 0) pyl_error(vm, EXC_VALUE, "isqrt() argument must be nonnegative");
  int64_t r = (int64_t)sqrt((double)v);
  while (r > 0 && r * r > v) r--;
  while ((r + 1) * (r + 1) <= v) r++;
  return pyl_int(vm, r);
}
static Value mm_factorial(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  int64_t v;
  if (!v_as_int64(vm, ARG(0), &v)) pyl_error(vm, EXC_TYPE, "factorial expects int");
  if (v < 0) pyl_error(vm, EXC_VALUE, "factorial() not defined for negative values");
  if (v > 20) {  // 超 i64 界走 bigint 幂乘（21! 仍 i64；>20 委托 big_pow_i 阶乘循环）
    Value b = v_ptrv(bi_from_i64(vm, 1));
    uint32_t pb = gc_pin(vm, b);
    for (int64_t i = 2; i <= v; i++) {
      Value nb = big_arith(vm, OP_MUL, bi_of_value(vm, b), bi_from_i64(vm, i));
      gc_unpin(vm, pb);
      b = nb;
      pb = gc_pin(vm, b);
    }
    gc_unpin(vm, pb);
    return b;
  }
  int64_t r = 1;
  for (int64_t i = 2; i <= v; i++) r *= i;
  return pyl_int(vm, r);
}
static Value mm_hypot(VM& vm, uint32_t args_base, int nargs, Dict*) {
  double s = 0;
  for (int i = 0; i < nargs; i++) {
    double d = argd(vm, args_base, i);
    s += d * d;
  }
  return v_dblv(sqrt(s));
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
  // epoch 挂钟（CPython time.time 语义）。v0.9 误用 QPC（开机单调钟）——相对
  // 计时（asyncio sleep/timer）不受影响故未暴露；datetime 脚本库（v0.10）按
  // 纪元解释时间戳即得 1970 域错误，实测定位。QPC 语义应为 monotonic（未提供）
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return (double)(u.QuadPart - 116444736000000000ull) / 1e7;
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
static Value tm_monotonic(VM& vm, uint32_t args_base, int nargs, Dict*) {
  // 2026-11-22 借鉴轮 B：steady_clock——单调计时（不受系统时钟调整影响；超时/基准场景）
  (void)vm; (void)args_base; (void)nargs;
  using namespace std::chrono;
  return v_dblv(duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count());
}

// ---------------- random — xorshift64* ----------------
// thread_local（2026-11-23 线程隔离审计）：多 universe 一线程一 VM，per-thread 状态
// 消除跨线程数据竞争与序列交错；残余=同线程多 VM/VM 重建共享余态（codegen sub_arena
// 同口径，接受）。seed() 的 &rng_state 兜底熵随 TLS 实例地址天然逐线程不同。
static thread_local uint64_t rng_state = 0x9E3779B97F4A7C15ull;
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
  // v0.12：无参 seed() 用时间熵（CPython 语义）；0 视为重新默认播种
  if (nargs >= 1) {
    int64_t s;
    if (!v_as_int64(vm, ARG(0), &s)) s = (int64_t)(uintptr_t)&rng_state;
    rng_state = (uint64_t)s ? (uint64_t)s : 0x9E3779B97F4A7C15ull;
  } else {
    rng_state = (uint64_t)(now_sec() * 1e6) ^ (uint64_t)(uintptr_t)&rng_state;
    if (!rng_state) rng_state = 0x9E3779B97F4A7C15ull;
  }
  return VAL_NONE;
}
static Value rd_choice(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Rooted<List*> l(vm, pyl_new_list(vm));  // L3：物化挂根（同 rd_sample——OOM 构造窗）
  IterGuard ig(vm, ARG(0));  // it 挂根（2026-11-24 csv 轮审计：n_sorted 同修收编）
  Value out;
  while (ig.next(&out)) list_push(vm, l, out);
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

// ---- v0.12 补全：randrange / uniform / sample / getrandbits（xorshift64* 同源）----
// randrange(stop) / randrange(start, stop[, step])：CPython 语义（空区间 ValueError）
static Value rd_randrange(VM& vm, uint32_t args_base, int nargs, Dict*) {
  int64_t start = 0, stop = 0, step = 1;
  if (nargs == 1) {
    if (!v_as_int64(vm, ARG(0), &stop)) pyl_error(vm, EXC_TYPE, "randrange expects ints");
  } else {
    NA1();
    if (!v_as_int64(vm, ARG(0), &start) || !v_as_int64(vm, ARG(1), &stop))
      pyl_error(vm, EXC_TYPE, "randrange expects ints");
    if (nargs >= 3 && !v_as_int64(vm, ARG(2), &step))
      pyl_error(vm, EXC_TYPE, "randrange step must be int");
  }
  if (step == 0) pyl_error(vm, EXC_VALUE, "randrange() arg 3 must not be zero");
  int64_t width = stop - start;
  int64_t n;
  if (step > 0) {
    if (width <= 0) pyl_error(vm, EXC_VALUE, "empty range for randrange()");
    n = (width + step - 1) / step;
  } else {
    if (width >= 0) pyl_error(vm, EXC_VALUE, "empty range for randrange()");
    n = (width + step + 1) / step;
  }
  if (n <= 0) pyl_error(vm, EXC_VALUE, "empty range for randrange()");
  return pyl_int(vm, start + step * (int64_t)(rng_next() % (uint64_t)n));
}
// uniform(a, b)：[a, b) 均匀浮点（int 实参自动升 float）
static Value rd_uniform(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  double a = argd(vm, args_base, 0), b = argd(vm, args_base, 1);
  double r = (double)(rng_next() >> 11) / (double)(1ull << 53);
  return v_dblv(a + (b - a) * r);
}
// sample(pop, k)：k 个不重复样本（部分 Fisher-Yates，前 k 位即样本）
static Value rd_sample(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  int64_t k;
  if (!v_as_int64(vm, ARG(1), &k) || k < 0)
    pyl_error(vm, EXC_VALUE, "sample: k must be non-negative int");
  List* l = pyl_new_list(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(l));  // 物化跨 iternext（可入脚本 __next__ 触发 GC）
  IterGuard ig(vm, ARG(0));  // it 挂根（2026-11-24 csv 轮审计收编）
  Value out;
  while (ig.next(&out)) list_push(vm, l, out);
  if (k > (int64_t)l->size) {
    gc_unpin(vm, pin);
    pyl_error(vm, EXC_VALUE, "sample larger than population");
  }
  for (int64_t i = 0; i < k; i++) {
    int64_t j = i + (int64_t)(rng_next() % (uint64_t)(l->size - (uint32_t)i));
    Value t = l->items[i];
    l->items[i] = l->items[j];
    l->items[j] = t;
  }
  l->size = (uint32_t)k;
  gc_unpin(vm, pin);
  return v_ptrv(l);
}
// getrandbits(k)：k∈[1,63]（无符号 64 位需 BigInt，暂不提供——上限 63 避符号位）
static Value rd_getrandbits(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  int64_t k;
  if (!v_as_int64(vm, ARG(0), &k) || k < 1 || k > 63)
    pyl_error(vm, EXC_VALUE, "getrandbits: k must be in 1..63");
  return pyl_int(vm, (int64_t)(rng_next() >> (64 - k)));
}

// ---------------- sys ----------------
static Value sy_exit(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)vm;
  int64_t code = 0;
  if (nargs >= 1) v_as_int64(vm, vm.co->stack[args_base], &code);  // None/非int → 0（CPython None→0 同）
  // 注：进程级硬退出（与 CPython 差距：不可 except SystemExit 捕获——顶层语义等价）
  exit((int)code);
}

// v0.12：sys.getsizeof(obj)——GC 对象返回分配尺寸（o->size，含内联数据）；list/dict
// 追加独立分配的 payload（items/entries 数组）；NaN-box 标量（int/float/None/bool）
// 返回 8（Value 槽位）。与 CPython 数值不同（无 CPython 对象头开销），只保证相对
// 语义（大对象 > 小对象）
static Value sy_getsizeof(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "getsizeof() requires an argument");
  Value v = vm.co->stack[args_base];
  if (!v_is_ptr(v)) return pyl_int(vm, 8);
  GCObject* o = v_ptr(v);
  int64_t sz = o->size;
  if (o->tt == T_LIST) sz += (int64_t)((List*)o)->cap * (int64_t)sizeof(Value);
  else if (o->tt == T_DICT) {
    Dict* d = (Dict*)o;
    sz += (int64_t)d->esize * (int64_t)sizeof(Entry) + (int64_t)d->ecap * 4;
  }
  return pyl_int(vm, sz);
}
static Value sy_getdefaultencoding(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)vm; (void)args_base; (void)nargs;
  return v_ptrv(pyl_str_c(vm, "utf-8"));  // str 恒 UTF-8（语言不变量）
}

// v0.13：locale.getpreferredencoding() native 底座（__locale 模块）——系统首选
// 编码，进程级缓存（codec.cpp pyl_preferred_encoding；Win=GetACP"cp936" 形态 /
// POSIX=nl_langinfo(CODESET)）。边界编码契约事实源：文件名/环境变量按该编码与
// 内部 UTF-8 互转（os 族/open 已按此实现）
static Value loc_getpreferredencoding(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;  // 容忍可选哑参（CPython do_setlocale 形参，忽略）
  return v_ptrv(pyl_str_c(vm, pyl_preferred_encoding()));
}

// v0.12 venv（消费端）：pyvenv.cfg 解析 + site-packages 入 sys.path + prefix 重设。
// 创建端走 python -m venv 或手工目录（pyvenv.cfg + Lib/site-packages）。cfg 为 INI
// 行（key = value）：取 home（基础解释器目录）与 include-system-site-packages
static bool init_venv_impl(VM& vm, const char* root) {
  std::string cfg_path = std::string(root) + "/pyvenv.cfg";
  uint32_t len = 0;
  char* txt = pyl_read_file(cfg_path.c_str(), &len);
  if (!txt) return false;  // 非 venv 目录——静默（启动探测的常态路径）
  std::string home;
  bool include_system = false;
  {
    std::string body(txt, len);
    size_t pos = 0;
    while (pos <= body.size()) {
      size_t nl = body.find('\n', pos);
      std::string line = body.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      size_t eq = line.find('=');
      if (eq != std::string::npos) {
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        if (k == "home") home = v;
        if (k == "include-system-site-packages") include_system = (v == "true");
      }
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
  }
  free(txt);
  txt = nullptr;  // R12：规范 §8 释放后置空
  namespace fs = std::filesystem;
  // site-packages 候选：Win Lib/、POSIX lib/python3.10/、本仓简形 lib/
  const char* TAILS[3] = {"Lib/site-packages", "lib/site-packages"};
  std::vector<std::string> adds;
  // 每 root 只取首个命中形态：大小写不敏感 FS（Win）下 Lib/ 与 lib/ 同目录，
  // 多形态同命中会把同一 site-packages 加两遍（字面查重拦不住大小写异形）
  for (const char* t : TAILS) {
    std::string cand = std::string(root) + "/" + t;
    if (fs::exists(cand)) { adds.push_back(cand); break; }
  }
  if (include_system && !home.empty())
    for (const char* t : TAILS) {
      std::string cand = home + "/" + t;
      if (fs::exists(cand)) { adds.push_back(cand); break; }
    }
  // 落 sys：prefix 重设 + path 查重后插在 "." 之前（script_dir 首位不动）
  Value sv;
  if (!dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "sys")), &sv) ||
      !v_is_ptr(sv) || v_ptr(sv)->tt != T_MODULE)
    return false;
  Module* sys = (Module*)v_ptr(sv);
  Str* root_s = pyl_str_new(vm, root, (uint32_t)strlen(root), false);
  dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "prefix")), v_ptrv(root_s));
  if (!home.empty())
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "base_prefix")),
             v_ptrv(pyl_str_new(vm, home.data(), (uint32_t)home.size(), false)));
  Value pv;
  if (dict_get(vm, sys->globals, v_ptrv(pyl_str_c(vm, "path")), &pv) &&
      v_is_ptr(pv) && v_ptr(pv)->tt == T_LIST) {
    List* path = (List*)v_ptr(pv);
    uint32_t dot_at = path->size;  // "." 位置（无则尾）
    for (uint32_t i = 0; i < path->size; i++)
      if (v_is_ptr(path->items[i]) && v_ptr(path->items[i])->tt == T_STR &&
          str_eq((Str*)v_ptr(path->items[i]), pyl_str_c(vm, "."))) {
        dot_at = i;
        break;
      }
    for (auto& a : adds) {
      Str* as = pyl_str_new(vm, a.data(), (uint32_t)a.size(), false);
      bool dup = false;
      for (uint32_t i = 0; i < path->size; i++)
        if (v_is_ptr(path->items[i]) && v_ptr(path->items[i])->tt == T_STR &&
            str_eq((Str*)v_ptr(path->items[i]), as)) { dup = true; break; }
      if (dup) continue;
      list_push(vm, path, v_ptrv(as));  // 尾保容量（size+1）
      memmove(path->items + dot_at + 1, path->items + dot_at,
              (path->size - dot_at - 1) * sizeof(Value));
      path->items[dot_at] = v_ptrv(as);
      dot_at++;  // 多项时依次后移
    }
  }
  return true;
}
static Value sys_init_venv(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "_init_venv expects str path");
  Str* root = (Str*)v_ptr(ARG(0));
  std::string r(root->data, root->len);
  if (!init_venv_impl(vm, r.c_str()))
    pyl_error(vm, EXC_VALUE, "_init_venv: no pyvenv.cfg under '%s'", r.c_str());
  return VAL_NONE;
}

// v0.12：CLI 填充 sys.argv（注册期为空表；全量重置）。sys 模块在 vm.modules
// 根集内，argv list 挂其 globals——无需 pin
void pyl_set_argv(VM& vm, int argc, char** argv) {  // notneedpin
  Value v;
  if (!dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "sys")), &v) ||
      !v_is_ptr(v) || v_ptr(v)->tt != T_MODULE)
    return;
  Dict* g = ((Module*)v_ptr(v))->globals;
  Value av;
  if (!dict_get(vm, g, v_ptrv(pyl_str_c(vm, "argv")), &av) ||
      !v_is_ptr(av) || v_ptr(av)->tt != T_LIST)
    return;
  List* l = (List*)v_ptr(av);
  l->size = 0;
  for (int i = 0; i < argc; i++)
    list_push(vm, l, v_ptrv(pyl_str_new(vm, argv[i], (uint32_t)strlen(argv[i]), false)));
}

// ---- weakref（v0.12）：ref(obj[, callback]) ----
// 仅堆对象可弱引用（标量无堆身份）；清除/回调链见 gc.cpp。挂 per-VM 链头
//（WeakRef 建即年轻，callback 经 trav 正常追——无需写屏障）
static Value wk_ref(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  NA1();
  Value target = ARG(0);
  if (!v_is_ptr(target))
    pyl_error(vm, EXC_TYPE, "cannot create weak reference to '%s' object",
              pyl_type_name(vm, target));
  // 构造窗修复（2026-11-23）：weak_head 非根——原顺序先建 w 再解析 kw，
  // "callback" 首驻留分配的 emergency GC 可收 w（514 写尸 / 返回悬垂）。
  // 重排：全部可分配点（kw 键查找）移到 w 创建之前。
  Value cb = VAL_NONE;
  if (nargs >= 2 && !v_is_none(ARG(1))) cb = ARG(1);
  if (kw) {
    Value k;
    if (dict_get(vm, kw, v_ptrv(pyl_str_c(vm, "callback")), &k) && !v_is_none(k))
      cb = k;
  }
  WeakRef* w = (WeakRef*)gc_alloc(vm, T_WEAKREF, sizeof(WeakRef));
  w->referent = target;
  w->callback = VAL_NONE;
  w->next = vm.weak_head;
  vm.weak_head = w;
  if (cb != VAL_NONE) {
    w->callback = cb;
    gc_barrier(vm, (GCObject*)w, cb);  // 防极端时序（建即 OLD 场景不存在，防御性）
  }
  return v_ptrv(w);
}

// ---- cProfile 采样器（v0.12）：pc 安全点（gc_check）采样顶帧 proto 名直方图 ----
// 自研 VM 优势：无需插桩——热点函数直出。ProfState 为 C++ 堆 pimpl（aio_state
// 先例；VM struct 本体禁容器纪律不涉）；counts 键拷贝 std::string（不持 GC 指针）
struct ProfState {
  bool enabled = false;
  uint32_t countdown = 64;  // 采样间隔（gc_check 调用数）
  std::unordered_map<std::string, uint64_t> counts;
  uint64_t total = 0;
};
static ProfState* prof_get(VM& vm, bool create) {
  if (!vm.prof && create) vm.prof = new ProfState();
  return (ProfState*)vm.prof;
}
void prof_sample(VM& vm) {  // notneedpin
  ProfState* p = (ProfState*)vm.prof;
  if (!p || !p->enabled) return;
  if (--p->countdown > 0) return;
  p->countdown = 64;
  CallInfo* ci = vm.co->ci;
  Proto* pr = ci ? ci->proto : nullptr;
  const char* name = (pr && pr->name) ? pr->name->data : "<anon>";
  p->counts[name]++;
  p->total++;
}
void prof_destroy(VM& vm) {  // notneedpin
  delete (ProfState*)vm.prof;
  vm.prof = nullptr;
}
static Value pf_enable(VM& vm, uint32_t, int, Dict*) {
  ProfState* p = prof_get(vm, true);
  p->enabled = true;
  p->countdown = 1;  // 首样本即采
  return VAL_NONE;
}
static Value pf_disable(VM& vm, uint32_t, int, Dict*) {
  ProfState* p = prof_get(vm, false);
  if (p) p->enabled = false;
  return VAL_NONE;
}
static Value pf_reset(VM& vm, uint32_t, int, Dict*) {
  ProfState* p = prof_get(vm, false);
  if (p) {
    p->counts.clear();
    p->total = 0;
  }
  return VAL_NONE;
}
static Value pf_counts(VM& vm, uint32_t, int, Dict*) {
  ProfState* p = prof_get(vm, false);
  Dict* d = pyl_new_dict(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(d));
  if (p)
    for (auto& kv : p->counts)
      dict_set(vm, d, v_ptrv(pyl_str_new(vm, kv.first.data(), (uint32_t)kv.first.size(), false)),
               pyl_int(vm, (int64_t)kv.second));
  gc_unpin(vm, pin);
  return v_ptrv(d);
}
// print_stats(top=20)：样本数降序直出（自研形态——cProfile 的最小观感对应物）
static Value pf_print_stats(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ProfState* p = prof_get(vm, false);
  int64_t top = 20;
  if (nargs >= 1 && !v_as_int64(vm, vm.co->stack[args_base], &top)) top = 20;
  if (top < 1) top = 1;
  if (!p || p->total == 0) {
    fputs("cProfile: no samples (enable() first, run, then print_stats)\n", vm.out);
    return VAL_NONE;
  }
  std::vector<std::pair<uint64_t, const std::string*>> rows;
  for (auto& kv : p->counts) rows.push_back({kv.second, &kv.first});
  std::sort(rows.begin(), rows.end(),
            [](auto& a, auto& b) { return a.first != b.first ? a.first > b.first : *a.second < *b.second; });
  fprintf(vm.out, "cProfile: %llu samples\n", (unsigned long long)p->total);
  int64_t shown = 0;
  for (auto& r : rows) {
    if (shown++ >= top) break;
    fprintf(vm.out, "  %6.2f%% %8llu  %s\n",
            100.0 * (double)r.first / (double)p->total,
            (unsigned long long)r.first, r.second->c_str());
  }
  return VAL_NONE;
}

// ---------------- os（最小集） ----------------
static Value os_getenv(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "getenv expects str");
  Str* name = (Str*)v_ptr(ARG(0));
#ifdef _WIN32
  // v0.13 台账③：CRT getenv 返回 ACP(如 cp936) 字节原样入 str 会破坏 UTF-8 不变量
  //（中文 Windows 曾因此把 GBK 字节当 UTF-8 灌进路径层）→ 宽通道取值后转码 UTF-8
  wchar_t* wn = pyl_u8_to_wide(name->data, name->len);
  if (!wn) return VAL_NONE;
  const wchar_t* wv = _wgetenv(wn);
  free(wn);
  wn = nullptr;  // R12：规范 §8 释放后置空
  if (!wv) return VAL_NONE;
  char* v = pyl_wide_to_u8(wv, (uint32_t)wcslen(wv));
  if (!v) return VAL_NONE;
  Value r = v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
  free(v);
  return r;
#else
  // POSIX：preferred 编码（UTF-8 locale 直通；否则尽力转码——编码驱动边界层）
  const char* v = getenv(name->data);
  if (!v) return VAL_NONE;
  if (pyl_boundary_is_utf8()) return v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
  char* u = pyl_boundary_to_u8(v, strlen(v));
  Value r = v_ptrv(pyl_str_new(vm, u ? u : v, (uint32_t)strlen(u ? u : v), false));
  free(u);
  return r;
#endif
}
static Value os_sep(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)vm; (void)args_base; (void)nargs;
#ifdef _WIN32
  return v_ptrv(pyl_str_new(vm, "\\", 1, true));
#else
  return v_ptrv(pyl_str_new(vm, "/", 1, true));
#endif
}
// os.sep 为字符串常量（v0.4 修正：此前误注册为 0 参函数）
// v0.12 补全（getpid/environ/walk/abspath/常量）：实现在 arg_str/fs 别名之后（osp_abspath 邻域）
// ---- 进程执行底座（v0.11 启用，用户裁定撤销原禁用策略）----
// 统一显式进程创建（Win: CreateProcessW + "cmd.exe /c"；POSIX: fork +
// execl(_PATH_BSHELL,"-c")——paths.h：Linux/macOS/BSD=/bin/sh、Android=
// /system/bin/sh、iOS 编译期拒绝），不经 C 运行库 system()/popen()——语义同源、
// 进程/句柄可控。捕获用临时文件重定向（免双管道死锁；等完成读回，字节原样
// 入 str 不转码——Windows 控制台非 UTF-8 代码页时乱码风险与 CPython 不指定
// encoding 时一致，文档注明）。
// mode 位：1=捕获 stdout 2=捕获 stderr 4=隐藏窗口（Win: CREATE_NO_WINDOW；
//          直通+隐藏组合输出无处去=丢弃，文档注明）8=stdout→丢弃 16=stderr→丢弃
// 返回 (rc, stdout, stderr)；未捕获流为 ''。rc：Win=退出码；POSIX=退出码
//（正）或 128+信号——os.system 的 POSIX wait-status 原值差异记入已知问题。
static Value pyl_spawn_run(VM& vm, Str* cmd, int64_t mode, Str* enc = nullptr,
                           Str* errs = nullptr);

static Value os_system(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "system expects str");
  Str* cmd = (Str*)v_ptr(ARG(0));
  // CPython os.system 语义：直通父进程 stdio，返回退出码。mode=0：不捕获不
  // 隐藏——Windows 子进程共享父 console（console 程序下无新窗）
  Value r = pyl_spawn_run(vm, cmd, 0);
  return ((Tuple*)v_ptr(r))->items[0];
}

// subprocess 底座（prelude SUBPROCESS_SRC 经 builtins 注入调用）
// v0.11：可选 3/4 参 encoding/errors——捕获输出按其解码（None = 字节原样入 str）
static Value sub_spawn(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__sub_spawn expects (str, int)");
  int64_t mode = 0;
  v_as_int64(vm, ARG(1), &mode);
  Str* enc = nullptr;
  Str* errs = nullptr;
  if (nargs >= 3 && !v_is_none(ARG(2))) {
    if (!(v_is_ptr(ARG(2)) && v_ptr(ARG(2))->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "__sub_spawn encoding must be str");
    enc = (Str*)v_ptr(ARG(2));
  }
  if (nargs >= 4 && !v_is_none(ARG(3))) {
    if (!(v_is_ptr(ARG(3)) && v_ptr(ARG(3))->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "__sub_spawn errors must be str");
    errs = (Str*)v_ptr(ARG(3));
  }
  return pyl_spawn_run(vm, (Str*)v_ptr(ARG(0)), mode, enc, errs);
}

#ifdef _WIN32
static Value pyl_spawn_run(VM& vm, Str* cmd, int64_t mode, Str* enc, Str* errs) {
  // 命令行 "cmd.exe /c <cmd>"（UTF-8 → UTF-16；前缀长取运行时 size——
  // 曾按字面数 12 写偏一位致 NUL 截断命令行、cmd 空跑恒 rc=0）
  int wn = MultiByteToWideChar(CP_UTF8, 0, cmd->data, (int)cmd->len + 1, nullptr, 0);
  std::wstring line(L"cmd.exe /c ");
  size_t plen = line.size();  // = 11
  line.resize(plen + (size_t)wn - 1);
  MultiByteToWideChar(CP_UTF8, 0, cmd->data, (int)cmd->len + 1,
                      line.data() + plen, wn);
  bool useo = (mode & (1 | 8)) != 0, usee = (mode & (2 | 16)) != 0;
  wchar_t to[MAX_PATH] = L"", te[MAX_PATH] = L"";
  HANDLE ho = INVALID_HANDLE_VALUE, he = INVALID_HANDLE_VALUE;
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  if (useo) {  // 可继承临时文件句柄（捕获读回 / 丢弃即弃）
    wchar_t dir[MAX_PATH];
    if (GetTempPathW(MAX_PATH, dir) && GetTempFileNameW(dir, L"pl", 0, to))
      ho = CreateFileW(to, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, &sa,
                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  }
  if (usee) {
    wchar_t dir[MAX_PATH];
    if (GetTempPathW(MAX_PATH, dir) && GetTempFileNameW(dir, L"pl", 0, te))
      he = CreateFileW(te, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, &sa,
                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  }
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);
  bool use_handles = useo || usee;
  if (use_handles) {
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = useo ? ho : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = usee ? he : GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  }
  // 捕获/丢弃（无 console 输出需求）或显式隐藏 → 不建新窗；纯直通 → 共享父
  // console（CPython os.system 行为）
  DWORD flags = (use_handles || (mode & 4)) ? CREATE_NO_WINDOW : 0;
  int64_t rc = -1;
  if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, flags,
                     nullptr, nullptr, &si, &pi)) {
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    rc = (int64_t)code;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
  }
  auto readback = [&](HANDLE h) {  // 读回临时文件（句柄以读写打开，seek 0 重读）
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    char buf[8192];
    DWORD got;
    StrBuf sb;
    sb.init();
    pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0)
      sb.put(vm, buf, got);
    Str* _sb_r = sb.finish(vm, false);
    pyl_sb_unregister(vm, &sb);
    return _sb_r;
  };
  uint32_t pin_o = gc_pin(vm, VAL_NONE), pin_e = gc_pin(vm, VAL_NONE);
  Value out = v_ptrv(pyl_str_new(vm, "", 0, false));
  Value errv = v_ptrv(pyl_str_new(vm, "", 0, false));
  if (ho != INVALID_HANDLE_VALUE) {
    if (mode & 1) {
      Str* raw = readback(ho);  // v0.11：enc 非空按编码解码（如 Windows 控制台 cp936）
      uint32_t pr = gc_pin(vm, v_ptrv(raw));  // 构造窗（2026-11-23）：raw 无根跨 decode 分配窗
      out = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                       : raw);
      gc_unpin(vm, pr);
      vm.co->stack[pin_o] = out;
    }
    CloseHandle(ho);
    if (to[0]) DeleteFileW(to);
  }
  if (he != INVALID_HANDLE_VALUE) {
    if (mode & 2) {
      Str* raw = readback(he);
      uint32_t pr = gc_pin(vm, v_ptrv(raw));  // 构造窗（2026-11-23）：同上
      errv = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                        : raw);
      gc_unpin(vm, pr);
      vm.co->stack[pin_e] = errv;
    }
    CloseHandle(he);
    if (te[0]) DeleteFileW(te);
  }
  Value items[3] = {pyl_int(vm, rc), out, errv};
  Value r = v_ptrv(pyl_new_tuple(vm, items, 3));
  gc_unpin(vm, pin_e);
  gc_unpin(vm, pin_o);
  return r;
}
#else  // POSIX：fork + 临时文件 dup2 + shell -c；mode&4（隐藏）无窗口概念忽略
// 平台矩阵（v0.11）：
//   Linux/macOS/BSD：_PATH_BSHELL（paths.h——glibc/musl/Bionic/BSD 全提供）
//   Android：Bionic 的 _PATH_BSHELL = /system/bin/sh（无 /bin/sh——曾硬编码
//     "/bin/sh" 在 Android 必失败退 127）
//   iOS：应用沙箱禁 exec 外部二进制（App Store 政策）——编译期拒绝（CPython
//     on iOS 同样不可用 subprocess）
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
static Value pyl_spawn_run(VM& vm, Str*, int64_t, Str*, Str*) {
  pyl_error(vm, EXC_RUNTIME,
            "subprocess/os.system is not available on iOS (sandbox)");
}
#else
#include <paths.h>
#include <errno.h>
static Value pyl_spawn_run(VM& vm, Str* cmd, int64_t mode, Str* enc, Str* errs) {
  bool useo = (mode & (1 | 8)) != 0, usee = (mode & (2 | 16)) != 0;
  char po[64] = "", pe[64] = "";
  int fo = -1, fe = -1;
  if (useo) {
    snprintf(po, sizeof(po), "/tmp/pylua_sub_XXXXXX");
    fo = mkstemp(po);
  }
  if (usee) {
    snprintf(pe, sizeof(pe), "/tmp/pylua_sub_XXXXXX");
    fe = mkstemp(pe);
  }
  pid_t pid = fork();
  if (pid == 0) {  // 子：重定向后 exec（失败 _exit 127）
    if (useo) dup2(fo, STDOUT_FILENO);
    if (usee) dup2(fe, STDERR_FILENO);
    execl(_PATH_BSHELL, "sh", "-c", cmd->data, (char*)nullptr);
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}  // 信号中断重试
  int64_t rc = WIFEXITED(status) ? WEXITSTATUS(status)
                                 : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
  auto readfd = [&](int fd) {
    lseek(fd, 0, SEEK_SET);
    char buf[8192];
    ssize_t got;
    StrBuf sb;
    sb.init();
    pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
    while ((got = read(fd, buf, sizeof(buf))) > 0) sb.put(vm, buf, (uint32_t)got);
    Str* _sb_r = sb.finish(vm, false);
    pyl_sb_unregister(vm, &sb);
    return _sb_r;
  };
  uint32_t pin_o = gc_pin(vm, VAL_NONE), pin_e = gc_pin(vm, VAL_NONE);
  Value out = v_ptrv(pyl_str_new(vm, "", 0, false));
  Value errv = v_ptrv(pyl_str_new(vm, "", 0, false));
  if (fo >= 0) {
    if (mode & 1) {
      Str* raw = readfd(fo);  // v0.11：enc 非空按编码解码
      uint32_t pr = gc_pin(vm, v_ptrv(raw));  // 构造窗（2026-11-23）：raw 无根跨 decode 分配窗
      out = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                       : raw);
      gc_unpin(vm, pr);
      vm.co->stack[pin_o] = out;
    }
    close(fo);
    if (po[0]) unlink(po);
  }
  if (fe >= 0) {
    if (mode & 2) {
      Str* raw = readfd(fe);
      uint32_t pr = gc_pin(vm, v_ptrv(raw));  // 构造窗（2026-11-23）：同上
      errv = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                        : raw);
      gc_unpin(vm, pr);
      vm.co->stack[pin_e] = errv;
    }
    close(fe);
    if (pe[0]) unlink(pe);
  }
  Value items[3] = {pyl_int(vm, rc), out, errv};
  Value r = v_ptrv(pyl_new_tuple(vm, items, 3));
  gc_unpin(vm, pin_e);
  gc_unpin(vm, pin_o);
  return r;
}
#endif  // TARGET_OS_IPHONE
#endif  // _WIN32 / POSIX
// 路径边界层前向声明（定义在 os 扩容段 arg_str 后——v0.13 台账④）
#ifdef _WIN32
static std::wstring path_wide(Str* p);
#else
static std::string path_narrow(Str* p);
#endif
static Value os_remove(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "remove expects str");
  Str* p = (Str*)v_ptr(ARG(0));
  // Windows：句柄未关闭时删除失败。先做一次全量回收，令已不可达的
  // File 对象（如 open(...).readline() 临时文件）确定性地 fclose，再删。
  gc_full(vm);
#ifdef _WIN32
  if (_wremove(path_wide(p).c_str()) != 0)  // v0.13 台账④：宽通道（窄版按 ACP 误读 UTF-8）
#else
  if (remove(path_narrow(p).c_str()) != 0)
#endif
    pyl_error(vm, EXC_IO, "cannot remove '%s'", p->data);
  return VAL_NONE;
}
// v0.12：os.chdir——工作目录切换（失败 OSError；CPython 同族）
static Value os_chdir(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs; NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "chdir expects str");
  Str* p = (Str*)v_ptr(ARG(0));
#ifdef _WIN32
  if (_wchdir(path_wide(p).c_str()) != 0)  // v0.13 台账④：宽通道
#else
  if (chdir(path_narrow(p).c_str()) != 0)
#endif
    pyl_error(vm, EXC_IO, "cannot chdir to '%s'", p->data);
  return VAL_NONE;
}

// v0.12：__os_stat(path)——10 元组底座（mode/ino/dev/nlink/uid/gid/size/atime/mtime/
// ctime）；os.stat 形状层（stat_result 属性访问）在 prelude 包装。Windows 字段按
// CRT _stat64 语义（ino 恒 0、uid/gid 恒 0——CPython Windows 同）
static Value os_raw_stat(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs; NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "stat expects str");
  Str* p = (Str*)v_ptr(ARG(0));
#ifdef _WIN32
  struct _stat64 st;
  if (_wstat64(path_wide(p).c_str(), &st) != 0)  // v0.13 台账④：宽通道（中文目录不再 ACP 误读）
#else
  struct stat st;
  if (stat(path_narrow(p).c_str(), &st) != 0)
#endif
    pyl_error(vm, EXC_IO, "cannot stat '%s'", p->data);
  Value t[10] = {
      pyl_int(vm, (int64_t)st.st_mode),  pyl_int(vm, (int64_t)st.st_ino),
      pyl_int(vm, (int64_t)st.st_dev),   pyl_int(vm, (int64_t)st.st_nlink),
      pyl_int(vm, (int64_t)st.st_uid),   pyl_int(vm, (int64_t)st.st_gid),
      pyl_int(vm, (int64_t)st.st_size),  pyl_int(vm, (int64_t)st.st_atime),
      pyl_int(vm, (int64_t)st.st_mtime), pyl_int(vm, (int64_t)st.st_ctime),
  };
  // 超 int48 字段（巨文件 st_size 等）经 pyl_int 落堆 Int64——fresh 无根跨元组 ctor 窗
  //（2026-11-24 GC 中止定谳轮同族窗口；常态全 int48 即时量 → 零 pin 零开销）
  uint32_t tp[10];
  int np = 0;
  for (int i = 0; i < 10; i++)
    if (v_is_ptr(t[i])) { tp[i] = gc_pin(vm, t[i]); np++; }
  Value r = v_ptrv(pyl_new_tuple(vm, t, 10));
  if (np)
    for (int i = 0; i < 10; i++)
      if (v_is_ptr(t[i])) gc_unpin(vm, tp[i]);
  return r;
}

// v0.12：os.utime(path, times)——times=None → 当前时间（utime 语义）；(atime, mtime)
// 元组 → 设定（float 截断为秒——CPython 支持小数秒，本仓简化）
static Value os_utime(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs; NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "utime expects str path");
  Str* p = (Str*)v_ptr(ARG(0));
#ifdef _WIN32
  struct _utimbuf buf, *bp = nullptr;
#else
  struct utimbuf buf, *bp = nullptr;
#endif
  if (nargs >= 2 && v_is_ptr(ARG(1))) {
    if (v_ptr(ARG(1))->tt != T_TUPLE)
      pyl_error(vm, EXC_TYPE, "utime: times must be (atime, mtime) tuple or None");
    Tuple* t = (Tuple*)v_ptr(ARG(1));
    if (t->len != 2) pyl_error(vm, EXC_TYPE, "utime: times must be a 2-tuple");
    buf.actime = (time_t)v_as_double(vm, t->items[0]);
    buf.modtime = (time_t)v_as_double(vm, t->items[1]);
    bp = &buf;
  }
#ifdef _WIN32
  if (_wutime(path_wide(p).c_str(), bp) != 0)  // v0.13 台账④：宽通道
#else
  if (utime(path_narrow(p).c_str(), bp) != 0)
#endif
    pyl_error(vm, EXC_IO, "cannot utime '%s'", p->data);
  return VAL_NONE;
}

// ---------------- json（yyjson 0.13.0 桥；D9 效率优先裁定保留 native） ----------------
// 桥职责：PyLua 值 ↔ yyjson 树互转；yyjson 负责结构解析/转义/数字读写。
// PyLua 语义保留：dict 键 str() 化（可重入脚本 → pin 纪律）、实例 __str__ 降级为
// 字符串、深度 64 截断为 null、浮点打印沿用 dbl_repr 口径（经 raw 写出）。
// v0.5 增益：loads 整数超 i64 界 → bigint 精确解析（BIGNUM_AS_RAW + bi_from_dec）；
// dumps 对 Int64/bigint 精确输出（原 Int64 曾降级 str() 文本）。
#include "yyjson.h"  // third_party/yyjson（两文件直接检入；build.sh -Ithird_party/yyjson）

// VM 统一分配器 ↔ yyjson 自定义分配器（json 内存进 VM 记账；宿主自定义分配器同样生效）
static void* yy_alc_malloc(void* ctx, size_t size) {
  VM* vm = (VM*)ctx;
  return vm->alloc_fn(vm->alloc_ud, nullptr, 0, size);
}
static void yy_alc_free(void* ctx, void* ptr) {
  VM* vm = (VM*)ctx;
  vm->alloc_fn(vm->alloc_ud, ptr, 0, 0);
}
static void* yy_alc_realloc(void* ctx, void* ptr, size_t old, size_t size) {
  VM* vm = (VM*)ctx;
  return vm->alloc_fn(vm->alloc_ud, ptr, old, size);
}
static yyjson_alc yy_alc_of(VM& vm) {
  yyjson_alc alc;
  alc.malloc = yy_alc_malloc;
  alc.realloc = yy_alc_realloc;
  alc.free = yy_alc_free;
  alc.ctx = &vm;
  return alc;
}

// yyjson 树 → PyLua 值（递归；容器跨子树分配挂根；深度上限防 C 栈溢出）
static Value json_from_yy(VM& vm, yyjson_val* node, int depth) {
  if (depth > 1024) pyl_error(vm, EXC_VALUE, "json: too deeply nested");
  switch (yyjson_get_type(node)) {
    case YYJSON_TYPE_NULL: return VAL_NONE;
    case YYJSON_TYPE_BOOL: return yyjson_get_bool(node) ? VAL_TRUE : VAL_FALSE;
    case YYJSON_TYPE_RAW: {  // BIGNUM_AS_RAW：超界数（v0.5：整数走 bigint 精确）
      const char* r = yyjson_get_raw(node);
      size_t rl = yyjson_get_len(node);
      bool ok;
      BigInt* b = bi_from_dec(vm, r, (uint32_t)rl, &ok);
      if (ok) return bi_canonical(vm, b);
      double d;  // 超界浮点（如 1e999）→ double（inf；CPython 同型）
      if (str_to_double(r, (uint32_t)rl, &d)) return v_dblv(d);
      pyl_error(vm, EXC_VALUE, "json: invalid number");
    }
    case YYJSON_TYPE_NUM: {
      switch (yyjson_get_subtype(node)) {
        case YYJSON_SUBTYPE_UINT: {
          uint64_t u = yyjson_get_uint(node);
          if (u <= (uint64_t)INT64_MAX) return pyl_int(vm, (int64_t)u);
          char buf[24];  // > i64max 的 u64 → bigint
          snprintf(buf, sizeof(buf), "%llu", (unsigned long long)u);
          bool ok;
          BigInt* b = bi_from_dec(vm, buf, (uint32_t)strlen(buf), &ok);
          return bi_canonical(vm, b);
        }
        case YYJSON_SUBTYPE_SINT: return pyl_int(vm, yyjson_get_sint(node));
        default: return v_dblv(yyjson_get_real(node));
      }
    }
    case YYJSON_TYPE_STR:
      return v_ptrv(pyl_str_new(vm, yyjson_get_str(node), yyjson_get_len(node), false));
    case YYJSON_TYPE_ARR: {
      List* l = pyl_new_list(vm);
      uint32_t pin = gc_pin(vm, v_ptrv(l));
      size_t n = yyjson_arr_size(node);
      yyjson_val* it = yyjson_arr_get_first(node);
      for (size_t k = 0; k < n && it; k++) {
        list_push(vm, l, json_from_yy(vm, it, depth + 1));
        it = unsafe_yyjson_get_next(it);
      }
      gc_unpin(vm, pin);
      return v_ptrv(l);
    }
    case YYJSON_TYPE_OBJ: {
      Dict* d = pyl_new_dict(vm);
      uint32_t pin = gc_pin(vm, v_ptrv(d));
      yyjson_obj_iter it;
      yyjson_obj_iter_init(node, &it);
      yyjson_val* key = nullptr;  // R12：规范 §8 创建即 nullptr
      while ((key = yyjson_obj_iter_next(&it))) {
        uint32_t kpin =
            gc_pin(vm, v_ptrv(pyl_str_new(vm, yyjson_get_str(key), yyjson_get_len(key), false)));
        Value v = json_from_yy(vm, yyjson_obj_iter_get_val(key), depth + 1);
        dict_set(vm, d, vm.co->stack[kpin], v);
        gc_unpin(vm, kpin);
      }
      gc_unpin(vm, pin);
      return v_ptrv(d);
    }
    default:
      pyl_error(vm, EXC_VALUE, "json: invalid value");
  }
}

// PyLua 值 → yyjson mut 树（全部经拷贝构造：strncpy/rawncpy——doc 为 C 内存，
// GC 不可见，不得零拷贝引用 GC Str；strvalue/迭代可重入脚本 → 每层 pin）
// v0.11 dumps 三档：ctx.default= 钩子（不可序列化类型接管）/ 循环引用检测（list/dict，
// 替代静默 null——tuple 不可变不作环根，同 serialize 口径）/ sort_keys。
struct JCtx {
  Value deflt = VAL_NONE;             // default= 钩子（T_FUNCTION/T_NATIVE）
  bool has_default = false;
  bool sort_keys = false;
  std::unordered_set<GCObject*> active;  // 递归在栈容器（循环检测）
};
static yyjson_mut_val* json_to_yy(VM& vm, yyjson_mut_doc* doc, Value v, int depth, JCtx& ctx) {
  if (depth > 1024) pyl_error(vm, EXC_VALUE, "json: too deeply nested");  // 与 loads 对称（原 64 层静默 null——静默丢数据面，CPython 对齐清除；1024 量级栈护栏 loads 侧已证）
  if (v == VAL_NONE) return yyjson_mut_null(doc);
  if (v == VAL_TRUE) return yyjson_mut_true(doc);
  if (v == VAL_FALSE) return yyjson_mut_false(doc);
  if (v_is_double(v)) {
    double d = v_dbl(v);
    if (d != d || d == HUGE_VAL || d == -HUGE_VAL) return yyjson_mut_null(doc);
    Str* r = dbl_repr(vm, d);  // 沿用既有浮点口径（非 yyjson dtoa）
    uint32_t pin = gc_pin(vm, v_ptrv(r));
    yyjson_mut_val* out = yyjson_mut_rawncpy(doc, r->data, r->len);
    gc_unpin(vm, pin);
    return out;
  }
  int64_t i;
  if (v_as_int64(vm, v, &i)) return yyjson_mut_int(doc, i);  // int48 + Int64 全域
  if (v_is_bigint(v)) {  // v0.5：大整数精确数字输出
    Str* r = bi_to_str(vm, (BigInt*)v_ptr(v));
    uint32_t pin = gc_pin(vm, v_ptrv(r));
    yyjson_mut_val* out = yyjson_mut_rawncpy(doc, r->data, r->len);
    gc_unpin(vm, pin);
    return out;
  }
  if (!v_is_ptr(v)) return yyjson_mut_null(doc);
  uint32_t pin = gc_pin(vm, v);
  GCObject* o = v_ptr(v);
  yyjson_mut_val* out = nullptr;
  switch (o->tt) {
    case T_STR: {
      Str* s = (Str*)o;
      out = yyjson_mut_strncpy(doc, s->data, s->len);
      break;
    }
    case T_LIST: case T_TUPLE: {
      if (ctx.active.count(o)) {  // ② 循环引用（v0.11，CPython 语义替代静默 null）
        gc_unpin(vm, pin);
        pyl_error(vm, EXC_VALUE, "Circular reference detected");
      }
      if (o->tt == T_LIST) ctx.active.insert(o);
      out = yyjson_mut_arr(doc);
      // UAF 修复（2026-11-23）：list 的 items/size 不得缓存跨轮——递归内
      // __json__/default=/键 __str__ 是用户代码，对同一 list append 触发
      // realloc 即释放旧 items（确定性 UAF，无需 GC）。tuple 内联柔性数组
      // 不可变，直读安全。（与下方 T_DICT 分支每轮重读 entries 同型）
      if (o->tt == T_LIST) {
        for (uint32_t k = 0; k < ((List*)o)->size; k++) {
          Value e = ((List*)o)->items[k];
          yyjson_mut_arr_add_val(out, json_to_yy(vm, doc, e, depth + 1, ctx));
        }
      } else {
        Tuple* tp = (Tuple*)o;
        for (uint32_t k = 0; k < tp->len; k++)
          yyjson_mut_arr_add_val(out, json_to_yy(vm, doc, tp->items[k], depth + 1, ctx));
      }
      if (o->tt == T_LIST) ctx.active.erase(o);
      break;
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      if (ctx.active.count(o)) {  // ② 循环引用（同 list）
        gc_unpin(vm, pin);
        pyl_error(vm, EXC_VALUE, "Circular reference detected");
      }
      ctx.active.insert(o);
      out = yyjson_mut_obj(doc);
      if (!ctx.sort_keys) {
        for (uint32_t k = 0; k < d->esize; k++) {
          Value kv0 = d->entries[k].k;  // 位级先拷贝：strvalue 重入（用户 __str__）可
          if (kv0 == VAL_UNDEF) continue;  // rehash/增删——重入后 entries 下标 k 不可信
          uint32_t kpin = gc_pin(vm, kv0);
          Str* ks = pyl_strvalue(vm, kv0);  // 键 str() 化（可重入脚本）
          uint32_t spin = gc_pin(vm, v_ptrv(ks));
          yyjson_mut_val* kv = yyjson_mut_strncpy(doc, ks->data, ks->len);
          gc_unpin(vm, spin);
          // 值经 dict_get 重取（键对象位级不变=同键，取现值位；键被重入删除 → 跳过
          // ——dict_get 重验+restart 同型，CPython 迭代中增删的宽松近似）
          Value cur;
          bool live = dict_get(vm, d, kv0, &cur);
          yyjson_mut_val* vv = live ? json_to_yy(vm, doc, cur, depth + 1, ctx) : nullptr;
          gc_unpin(vm, kpin);
          if (vv) yyjson_mut_obj_add(out, kv, vv);
        }
      } else {  // ③ sort_keys：键 str() 化后按字典序。
        // 2026-11-23 pin 审计·json 另案收口：k 位级先拷贝 + 原键钉到发码毕（重入可
        // 删键+GC——下标复读错位与键对象失根后 dict_get 判据悬垂两类窗）；值改发码
        // 时 dict_get 重取现值（键被删 → 跳过；与非 sort_keys 分支同口径，且值不再
        // 滞留 C++ vector 跨后续键 __str__ 重入——原实现两窗俱在）
        struct KV { Str* k; Value key; uint32_t spin; uint32_t kp; };  // spin=键串/kp=原键保活槽
        std::vector<KV> kvs;
        kvs.reserve(d->elive);
        for (uint32_t k = 0; k < d->esize; k++) {
          Value kv0 = d->entries[k].k;  // 位级先拷贝（同上：重入后下标失效）
          if (kv0 == VAL_UNDEF) continue;
          uint32_t kp = v_is_ptr(kv0) ? gc_pin(vm, kv0) : 0;  // 原键先钉（重入可删键+GC）
          Str* ks = pyl_strvalue(vm, kv0);
          uint32_t sp = gc_pin(vm, v_ptrv(ks));
          kvs.push_back({ks, kv0, sp, kp});
        }
        std::sort(kvs.begin(), kvs.end(), [](const KV& a, const KV& b) {
          uint32_t n = a.k->len < b.k->len ? a.k->len : b.k->len;
          int c = memcmp(a.k->data, b.k->data, n);
          return c != 0 ? c < 0 : a.k->len < b.k->len;
        });
        for (auto& e2 : kvs) {
          Value cur;
          if (!dict_get(vm, d, e2.key, &cur)) continue;  // 键被重入删除 → 跳过
          yyjson_mut_val* key = yyjson_mut_strncpy(doc, e2.k->data, e2.k->len);
          yyjson_mut_val* vv = json_to_yy(vm, doc, cur, depth + 1, ctx);
          yyjson_mut_obj_add(out, key, vv);
        }
        for (auto& e2 : kvs) { if (e2.kp) gc_unpin(vm, e2.kp); gc_unpin(vm, e2.spin); }
      }
      ctx.active.erase(o);
      break;
    }
    default: {  // 实例/set/bytes 等：① __json__ 实例协议（2026-11-22 借鉴轮 B：dataclass 零样板）
      // ② default 钩子或 TypeError（v0.11 对齐 CPython；原为实例 __str__ 降级字符串——170 同步）
      if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Value hj = type_find_attr(vm, ((Instance*)v_ptr(v))->type, pyl_str_c(vm, "__json__"));
        if (hj != VAL_UNDEF) {
          Value r = pyl_call(vm, hj, &v, 1);
          vm.co->stack[pin] = v;  // 钩子可触发 GC——回写保活槽
          if (r == v) {
            gc_unpin(vm, pin);
            pyl_error(vm, EXC_VALUE, "__json__() returned self (infinite recursion)");
          }
          uint32_t pr = gc_pin(vm, r);
          out = json_to_yy(vm, doc, r, depth + 1, ctx);
          gc_unpin(vm, pr);
          break;
        }
      }
      if (ctx.has_default) {
        Value dv = pyl_call(vm, ctx.deflt, &v, 1);
        vm.co->stack[pin] = v;  // 回调可触发 GC——回写保活槽后递归
        // 钩子产物不再过钩子（CPython 语义——防自返回死循环）；仍不可序列化则 TypeError
        ctx.has_default = false;
        out = json_to_yy(vm, doc, dv, depth + 1, ctx);
        ctx.has_default = true;
        break;
      }
      gc_unpin(vm, pin);
      pyl_error(vm, EXC_TYPE, "Object of type %s is not JSON serializable",
                pyl_type_name(vm, v));
    }
  }
  gc_unpin(vm, pin);
  return out;
}

// dumps(obj, *, default=None, indent=None, ensure_ascii=True, sort_keys=False)
// v0.11 三档：① default 钩子/TypeError ② 循环引用 ValueError ③ 输出参数。
// indent 仅 None/2/4（yyjson 0.13 flag 形态无任意缩进；pretty 格式为 yyjson 形态，
// 与 CPython separators 语义有格式差异——文档化）；ensure_ascii=True 默认（UTF-16
// 转义，既有口径）False 走原样输出；sort_keys 按键 str() 化后字典序。
static Value js_dumps(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  NA1();
  JCtx ctx;
  yyjson_write_flag wflg = 0;
  if (kw) {
    Value v;
    if (dict_get(vm, kw, v_ptrv(pyl_str_c(vm, "default")), &v) && !v_is_none(v)) {
      if (!v_is_ptr(v) || (v_ptr(v)->tt != T_FUNCTION && v_ptr(v)->tt != T_NATIVE &&
                           v_ptr(v)->tt != T_TYPE))  // T_TYPE：str/int 等类型可构造调用
        pyl_error(vm, EXC_TYPE, "default must be callable");
      ctx.deflt = v;
      ctx.has_default = true;
    }
    if (dict_get(vm, kw, v_ptrv(pyl_str_c(vm, "indent")), &v) && !v_is_none(v)) {
      int64_t n;
      if (!v_as_int64(vm, v, &n) || (n != 2 && n != 4))
        pyl_error(vm, EXC_VALUE, "indent must be None, 2 or 4 (yyjson flag form)");
      wflg |= n == 2 ? YYJSON_WRITE_PRETTY_TWO_SPACES : YYJSON_WRITE_PRETTY;
    }
    if (dict_get(vm, kw, v_ptrv(pyl_str_c(vm, "ensure_ascii")), &v)) {
      // CPython 收 bool；此处宽松收 truthy——False/None 即关转义
      if (!v_truthy_raw(v)) wflg &= ~yyjson_write_flag(YYJSON_WRITE_ESCAPE_UNICODE);
      else wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
    } else {
      wflg |= YYJSON_WRITE_ESCAPE_UNICODE;  // 默认 True（既有 UTF-16 转义口径）
    }
    if (dict_get(vm, kw, v_ptrv(pyl_str_c(vm, "sort_keys")), &v) && v_truthy_raw(v))
      ctx.sort_keys = true;
  } else {
    wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
  }
  yyjson_alc alc = yy_alc_of(vm);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(&alc);
  uint32_t pin = gc_pin(vm, ARG(0));
  // longjmp 清理（2026-11-23，serial.cpp:500-511 范式移植）：json_to_yy 内多处
  // noreturn pyl_error（深度/循环引用/不可序列化/__json__ 自返回）会跳过
  // yyjson_mut_doc_free → mut 树（VM 记账 C 内存）整体泄漏——先释放再重抛
  jmp_buf dp_jb;
  jmp_buf* volatile dp_saved = vm.recover;
  if (setjmp(dp_jb)) {
    vm.recover = dp_saved;
    gc_unpin(vm, pin);
    yyjson_mut_doc_free(doc);
    pyl_throw(vm, vm.err);
  }
  vm.recover = &dp_jb;
  yyjson_mut_val* root = json_to_yy(vm, doc, ARG(0), 0, ctx);
  vm.recover = dp_saved;
  gc_unpin(vm, pin);
  yyjson_mut_doc_set_root(doc, root);
  size_t len = 0;
  char* txt = yyjson_mut_write_opts(doc, wflg, &alc, &len, nullptr);
  yyjson_mut_doc_free(doc);
  if (!txt)
    // 2026-11-24：OOM 映射口径对齐 CPython（dumps 分配失败 → MemoryError；此前 ValueError
    // ——分配失败注入扫描记档项）。yyjson 写侧失败实际即分配失败（无其它 null 通路）
    pyl_error(vm, EXC_MEMORY, "json: dumps failed (out of memory)");
  Str* out = pyl_str_raw(vm, txt, (uint32_t)len);
  alc.free(alc.ctx, txt);
  return v_ptrv(out);
}

static Value js_loads(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* s = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t dec_pin = UINT32_MAX;
  if (v_is_byteslike(ARG(0))) {
    // v0.11：收 bytes/bytearray——BOM 嗅探（CPython 语义），无 BOM 默认 UTF-8。
    // utf-16/32 嗅探后统一走无后缀名（解码器自识别方向并剥 BOM）；
    // UTF-8 BOM 手剥（其在 utf-8 中解为 U+FEFF 会留串首，yyjson 不识）
    const uint8_t* p = v_bl_data(ARG(0));
    uint32_t n = v_bl_len(ARG(0));
    const char* enc = "utf-8";
    uint32_t skip = 0;
    if (n >= 4 && p[0] == 0xFF && p[1] == 0xFE && p[2] == 0 && p[3] == 0) enc = "utf-32";
    else if (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0xFE && p[3] == 0xFF) enc = "utf-32";
    else if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) skip = 3;
    else if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) enc = "utf-16";
    else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) enc = "utf-16";
    s = pyl_codec_decode(vm, p + skip, n - skip, pyl_str_c(vm, enc), nullptr);
    dec_pin = gc_pin(vm, v_ptrv(s));  // 解码产物存活至 doc 释放
  } else {
    s = pyl_strvalue(vm, ARG(0));
  }
  yyjson_alc alc = yy_alc_of(vm);
  yyjson_read_err err;
  // BIGNUM_AS_RAW：超 i64/u64 的整数与超 double 的浮点保留原文（桥层分流）
  yyjson_doc* doc = yyjson_read_opts(s->data, s->len, YYJSON_READ_BIGNUM_AS_RAW, &alc, &err);
  if (!doc) {
    // 2026-11-24：OOM 与解析错误分流（对齐 CPython——分配失败 → MemoryError，其余 ValueError；
    // 此前共路恒 ValueError，注入扫描记档项）。yyjson 内存错误码 = 2（msg "failed to allocate memory"）
    if (err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION)
      pyl_error(vm, EXC_MEMORY, "json: out of memory");
    pyl_error(vm, EXC_VALUE, "json: %s at position %u", err.msg, (unsigned)err.pos);
  }
  uint32_t pin = gc_pin(vm, v_ptrv(s));  // 零拷贝串引用输入缓冲，doc 存活期保活
  // longjmp 清理（2026-11-23，serial.cpp:500-511 范式移植）：json_from_yy 内
  // noreturn pyl_error（深度/非法数/非法值）会跳过 yyjson_doc_free → doc 泄漏
  jmp_buf ld_jb;
  jmp_buf* volatile ld_saved = vm.recover;
  if (setjmp(ld_jb)) {
    vm.recover = ld_saved;
    gc_unpin(vm, pin);
    if (dec_pin != UINT32_MAX) gc_unpin(vm, dec_pin);
    yyjson_doc_free(doc);
    pyl_throw(vm, vm.err);
  }
  vm.recover = &ld_jb;
  Value r = json_from_yy(vm, yyjson_doc_get_root(doc), 0);
  vm.recover = ld_saved;
  gc_unpin(vm, pin);
  if (dec_pin != UINT32_MAX) gc_unpin(vm, dec_pin);
  yyjson_doc_free(doc);
  return r;
}

// （uv 模块：libuv 曾于 v0.7 引入、v0.8.1 移除——asyncio 为纯脚本无栈实现）

// ---------------- gc 模块 ----------------

static Value gc_collect(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  gc_full(vm);
  return VAL_NONE;
}
static Value gc_stats(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  Rooted<Dict*> d(vm, pyl_new_dict(vm));  // L3：构造窗挂根（dict_set 重入形态）
  dict_set(vm, d, v_ptrv(pyl_str_c(vm, "objects_bytes")), pyl_int(vm, (int64_t)vm.gc.total_bytes));
  uint32_t cnt = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) cnt++;
  dict_set(vm, d, v_ptrv(pyl_str_c(vm, "objects")), pyl_int(vm, cnt));
  dict_set(vm, d, v_ptrv(pyl_str_c(vm, "phase")),  // 增量状态机（v0.10）：0=空闲
           pyl_int(vm, vm.gc.phase));
  dict_set(vm, d, v_ptrv(pyl_str_c(vm, "gray")), pyl_int(vm, vm.gc.gray_n));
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
// 关键区禁 GC（2026-11-24）：CPython gc.disable/enable/isenabled 同名同口径——禁用期
// 不自动回收，显式 gc.collect() 仍执行；嵌套计数。禁用期内存只涨不收，调用方用
// try/finally 恢复
static Value gc_disable(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  pyl_gc_disable(vm);
  return VAL_NONE;
}
static Value gc_enable(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  pyl_gc_enable(vm);
  return VAL_NONE;
}
static Value gc_isenabled(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base; (void)nargs;
  return pyl_gc_is_disabled(vm) ? VAL_FALSE : VAL_TRUE;
}
// v0.12 P3：分代/步进调参（Lua pause/stepmul 同型；CPython set_threshold 签名兼容）。
// threshold0=幼年阈值占比%（默认 25，即 total/4）；threshold1=步进预算倍率%
// （默认 50，即债/2）。越界钳到 [1,10000]/[1,100000]
static Value gc_set_threshold(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs >= 1) {
    int64_t a = 0;
    if (!v_as_int64(vm, vm.co->stack[args_base], &a))
      pyl_error(vm, EXC_TYPE, "threshold0 must be int (minor fraction %%)");
    if (a < 1) a = 1;
    if (a > 10000) a = 10000;
    vm.gc.minor_frac_pct = (uint32_t)a;
  }
  if (nargs >= 2) {
    int64_t b = 0;
    if (!v_as_int64(vm, vm.co->stack[args_base + 1], &b))
      pyl_error(vm, EXC_TYPE, "threshold1 must be int (step mul %%)");
    if (b < 1) b = 1;
    if (b > 100000) b = 100000;
    vm.gc.stepmul_pct = (uint32_t)b;
  }
  return VAL_NONE;
}

// ============================================================
// v0.4 模块：datetime / os.path
// v0.10：datetime 迁脚本库（prelude DATETIME_SRC——D9 纯计算走语言库）；
//   native 仅留 datetime 所需的三个平台函数（time.localtime/gmtime/mktime）
// ============================================================

// ---------------- time 平台扩展（datetime 脚本库底座，v0.10）----------------
static Value tm_dict(VM& vm, const struct tm* t) {
  Rooted<Dict*> d(vm, pyl_new_dict(vm));  // L3：构造窗挂根（dict_set 重入形态）
  struct { const char* k; int v; } F[] = {
      {"year", t->tm_year + 1900}, {"month", t->tm_mon + 1},  {"day", t->tm_mday},
      {"hour", t->tm_hour},         {"minute", t->tm_min},     {"second", t->tm_sec},
      {"wday", (t->tm_wday + 6) % 7},  // Monday=0
  };
  for (auto& f : F) dict_set(vm, d, v_ptrv(pyl_str_c(vm, f.k)), pyl_int(vm, f.v));
  return v_ptrv(d);
}
static Value tm_localtime(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  int64_t ts;
  if (!v_as_int64(vm, ARG(0), &ts)) pyl_error(vm, EXC_TYPE, "localtime expects int");
  time_t tt = (time_t)ts;
  struct tm* lt = localtime(&tt);
  if (!lt) pyl_error(vm, EXC_VALUE, "timestamp out of range");
  return tm_dict(vm, lt);
}
static Value tm_gmtime(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  int64_t ts;
  if (!v_as_int64(vm, ARG(0), &ts)) pyl_error(vm, EXC_TYPE, "gmtime expects int");
  time_t tt = (time_t)ts;
  struct tm* gt = gmtime(&tt);
  if (!gt) pyl_error(vm, EXC_VALUE, "timestamp out of range");
  return tm_dict(vm, gt);
}
static Value tm_mktime(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  int64_t a[6];
  for (int i = 0; i < 6; i++)
    if (!(nargs > i && v_as_int64(vm, ARG(i), &a[i])))
      pyl_error(vm, EXC_TYPE, "mktime expects (y, mo, d, h, mi, s)");
  struct tm t;
  memset(&t, 0, sizeof(t));
  t.tm_year = (int)a[0] - 1900;
  t.tm_mon = (int)a[1] - 1;
  t.tm_mday = (int)a[2];
  t.tm_hour = (int)a[3];
  t.tm_min = (int)a[4];
  t.tm_sec = (int)a[5];
  t.tm_isdst = -1;  // DST 未知 → libc 按本地规则判定
  return pyl_int(vm, (int64_t)mktime(&t));
}

// ---------------- os 扩容 + os.path（std::filesystem，error_code 重载防异常） ----------------
namespace fs = std::filesystem;
static Str* arg_str(VM& vm, uint32_t args_base, int i, const char* who) {
  if (!(v_is_ptr(ARG(i)) && v_ptr(ARG(i))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s expects str", who);
  return (Str*)v_ptr(ARG(i));
}
// ---- v0.13 台账④：路径边界层（编码驱动，内部恒 UTF-8 → OS 原生表示）----
//   Windows：u8→wide（W API 消费，尽力 U+FFFD——非法输入报"查无此文件"而非挂死）
//   POSIX：preferred 编码字节级（UTF-8 locale 直通零拷贝，否则 iconv 转码）
// 转换失败防御性回退窄通道（仅 OOM/超长场景，不静默换路径语义）
#ifdef _WIN32
static std::wstring u8s_to_wide(const std::string& s) {
  if (wchar_t* t = pyl_u8_to_wide(s.data(), (uint32_t)s.size())) {
    std::wstring w(t, wcslen(t));
    free(t);
    return w;
  }
  return std::wstring(s.begin(), s.end());
}
static std::wstring path_wide(Str* p) { return u8s_to_wide(std::string(p->data, p->len)); }
// wide 结果（listdir 名/getcwd/walk 根）→ UTF-8；失败按 US-ASCII 直落
static std::string wide_result_u8(const std::wstring& w) {
  if (char* u = pyl_wide_to_u8(w.c_str(), (uint32_t)w.size())) {
    std::string s(u, strlen(u));
    free(u);
    return s;
  }
  return std::string(w.begin(), w.end());
}
#else
static std::string u8s_to_narrow(const std::string& s) {
  if (pyl_boundary_is_utf8()) return s;
  if (char* t = pyl_boundary_from_u8(s.data(), s.size())) {
    std::string r(t, strlen(t));
    free(t);
    return r;
  }
  return s;
}
static std::string path_narrow(Str* p) { return u8s_to_narrow(std::string(p->data, p->len)); }
static std::string narrow_result_u8(const std::string& s) {
  if (pyl_boundary_is_utf8()) return s;
  if (char* u = pyl_boundary_to_u8(s.data(), s.size())) {
    std::string r(u, strlen(u));
    free(u);
    return r;
  }
  return s;
}
#endif
static Value os_getcwd(VM& vm, uint32_t, int, Dict*) {
  std::error_code ec;
#ifdef _WIN32
  // v0.13 台账④：wide 通道取值（原 .string() 按 ACP 回转 → 中文 cwd 变 GBK 乱码回灌）
  std::string s = wide_result_u8(fs::current_path(ec).wstring());
#else
  std::string s = narrow_result_u8(fs::current_path(ec).string());
#endif
  if (ec) pyl_error(vm, EXC_IO, "getcwd failed");
  return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}
static Value os_listdir(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Str* dirarg = nargs >= 1 ? arg_str(vm, args_base, 0, "listdir") : nullptr;
  const char* dir = dirarg ? dirarg->data : ".";
  std::error_code ec;
#ifdef _WIN32
  fs::path fp = dirarg ? fs::path(path_wide(dirarg)) : fs::path(L".");
#else
  fs::path fp = dirarg ? fs::path(path_narrow(dirarg)) : fs::path(".");
#endif
  if (!fs::is_directory(fp, ec)) pyl_error(vm, EXC_IO, "listdir: not a directory '%s'", dir);
  List* l = pyl_new_list(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(l));
  std::vector<std::string> names;  // 目录句柄存活期间不产生 GC 对象 → 先收集再入表
  for (fs::directory_iterator it(fp, ec), end; !ec && it != end; it.increment(ec)) {
#ifdef _WIN32
    names.push_back(wide_result_u8(it->path().filename().wstring()));
#else
    names.push_back(narrow_result_u8(it->path().filename().string()));
#endif
  }
  if (ec) pyl_error(vm, EXC_IO, "listdir failed '%s'", dir);
  std::sort(names.begin(), names.end());  // 平台序不稳定 → 排序保证可测
  for (auto& n : names) list_push(vm, l, v_ptrv(pyl_str_new(vm, n.data(), (uint32_t)n.size(), false)));
  gc_unpin(vm, pin);
  return v_ptrv(l);
}
static Value os_mkdir(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
#ifdef _WIN32
  if (!fs::create_directory(fs::path(path_wide(arg_str(vm, args_base, 0, "mkdir"))), ec) || ec)
#else
  if (!fs::create_directory(fs::path(path_narrow(arg_str(vm, args_base, 0, "mkdir"))), ec) || ec)
#endif
    pyl_error(vm, EXC_IO, "mkdir failed");
  return VAL_NONE;
}
static Value os_rmdir(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
#ifdef _WIN32
  if (!fs::remove(fs::path(path_wide(arg_str(vm, args_base, 0, "rmdir"))), ec) || ec)
#else
  if (!fs::remove(fs::path(path_narrow(arg_str(vm, args_base, 0, "rmdir"))), ec) || ec)
#endif
    pyl_error(vm, EXC_IO, "rmdir failed");
  return VAL_NONE;
}
static Value os_rename(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  // Windows：源句柄未关闭时 MoveFileW 失败（如 open(...).read() 临时 File 未回收）。
  // 同 remove 纪律：先全量回收令不可达 File 确定性 fclose
  gc_full(vm);
  std::error_code ec;
#ifdef _WIN32
  fs::path a(path_wide(arg_str(vm, args_base, 0, "rename"))), b(path_wide(arg_str(vm, args_base, 1, "rename")));
#else
  fs::path a(path_narrow(arg_str(vm, args_base, 0, "rename"))), b(path_narrow(arg_str(vm, args_base, 1, "rename")));
#endif
  fs::rename(a, b, ec);
  if (ec) pyl_error(vm, EXC_IO, "rename failed");
  return VAL_NONE;
}
// os.path（Module 子对象）
static fs::path osp_path(Str* p) {
#ifdef _WIN32
  return fs::path(path_wide(p));
#else
  return fs::path(path_narrow(p));
#endif
}
static bool osp_exists_impl(VM& vm, uint32_t args_base, const char* who) {
  std::error_code ec;
  return fs::exists(osp_path(arg_str(vm, args_base, 0, who)), ec);
}
static Value osp_exists(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  return osp_exists_impl(vm, args_base, "exists") ? VAL_TRUE : VAL_FALSE;
}
static Value osp_isfile(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
  fs::path p = osp_path(arg_str(vm, args_base, 0, "isfile"));
  return (fs::exists(p, ec) && fs::is_regular_file(p, ec)) ? VAL_TRUE : VAL_FALSE;
}
static Value osp_isdir(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
  return fs::is_directory(osp_path(arg_str(vm, args_base, 0, "isdir")), ec) ? VAL_TRUE : VAL_FALSE;
}
// join(a, b, ...)：'/' 归一拼接（Windows 亦接受 /）；空段忽略；不做根路径重置
static Value osp_join(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  StrBuf sb;
  sb.init();
  pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
  for (int i = 0; i < nargs; i++) {
    Str* part = arg_str(vm, args_base, i, "join");
    if (!part->len) continue;
    if (sb.len) sb.putc1(vm, '/');
    uint32_t n = part->len;
    while (n && (part->data[n - 1] == '/' || part->data[n - 1] == '\\')) n--;  // 去尾斜杠
    if (n) sb.put(vm, part->data, n);
  }
  Value _sb_r = v_ptrv(sb.finish(vm, false));  // 空输入 → 空串
  pyl_sb_unregister(vm, &sb);
  return _sb_r;
}
// 路径切分（'/' 与 '\\' 皆认；末分隔符右侧为 basename）
static void osp_split(Str* p, uint32_t* sep_pos) {
  uint32_t last = 0;
  for (uint32_t i = 0; i < p->len; i++)
    if (p->data[i] == '/' || p->data[i] == '\\') last = i + 1;
  *sep_pos = last;
}
static Value osp_basename(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* p = arg_str(vm, args_base, 0, "basename");
  uint32_t s;
  osp_split(p, &s);
  return v_ptrv(pyl_str_new(vm, p->data + s, p->len - s, false));
}
static Value osp_dirname(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* p = arg_str(vm, args_base, 0, "dirname");
  uint32_t s;
  osp_split(p, &s);
  if (s <= 1) return v_ptrv(pyl_str_c(vm, ""));
  return v_ptrv(pyl_str_new(vm, p->data, s - 1, false));  // 去末分隔符
}
static Value osp_splitext(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* p = arg_str(vm, args_base, 0, "splitext");
  uint32_t s;
  osp_split(p, &s);
  // basename 内最后一个 '.'（前导 '.' 不算扩展名，如 ".bashrc"）
  int64_t dot = -1;
  for (uint32_t i = p->len; i > s; i--)
    if (p->data[i - 1] == '.') {
      if (i - 1 == s) break;  // 名首即点：无扩展名
      dot = i - 1;
      break;
    }
  Value items[2];
  if (dot < 0) {
    items[0] = v_ptrv(p);
    items[1] = v_ptrv(pyl_str_c(vm, ""));
  } else {
    items[0] = v_ptrv(pyl_str_new(vm, p->data, (uint32_t)dot, false));
    items[1] = v_ptrv(pyl_str_new(vm, p->data + dot, p->len - (uint32_t)dot, false));
  }
  // R9 建即钉（2026-11-24 定谳轮）：dot 分支两 fresh 子串跨元组 ctor 窗（"" 分支的
  // 驻留空串同覆盖——短串驻留池非根，新驻留实例同样可被 emergency 扫走）
  uint32_t pi0 = gc_pin(vm, items[0]);
  uint32_t pi1 = gc_pin(vm, items[1]);
  Value r = v_ptrv(pyl_new_tuple(vm, items, 2));
  gc_unpin(vm, pi1);
  gc_unpin(vm, pi0);
  return r;
}
static Value osp_getsize(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
  uintmax_t sz = fs::file_size(osp_path(arg_str(vm, args_base, 0, "getsize")), ec);
  if (ec) pyl_error(vm, EXC_IO, "getsize failed");
  return pyl_int(vm, (int64_t)sz);
}
// ---- v0.12 补全：getpid / environ 快照 / walk / abspath / 常量 ----
static Value os_getpid(VM& vm, uint32_t, int, Dict*) {
#ifdef _WIN32
  return pyl_int(vm, (int64_t)GetCurrentProcessId());
#else
  return pyl_int(vm, (int64_t)getpid());
#endif
}

#ifndef _WIN32
extern char** environ;
#endif
// environ：进程启动时快照 dict（变更不回写进程环境——CPython 需 putenv 同步，本仓
// 不提供写路径；os.getenv 取实时值仍可读）
static Dict* make_environ(VM& vm) {
  Dict* d = pyl_new_dict(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(d));
#ifdef _WIN32
  // v0.13 台账③：宽通道取全表（原 GetEnvironmentStringsA 的 ACP 字节直灌废除）
  LPWCH env = GetEnvironmentStringsW();
  if (env) {
    for (wchar_t* p = env; *p; p += wcslen(p) + 1) {
      wchar_t* eq = wcschr(p, L'=');
      if (eq && eq != p) {  // 跳过 Windows 兼容层以 '=' 开头的伪条目
        char* kb = pyl_wide_to_u8(p, (uint32_t)(eq - p));
        Str* k = pyl_str_new(vm, kb ? kb : "", kb ? (uint32_t)strlen(kb) : 0, false);
        free(kb);
        kb = nullptr;  // R12：规范 §8 释放后置空
        Rooted<Str*> rk(vm, k);  // NTH 存量案：k 裸跨 v 的创建窗（d 已 pin 不遮 k）
        char* vb = pyl_wide_to_u8(eq + 1, (uint32_t)wcslen(eq + 1));
        Str* v = pyl_str_new(vm, vb ? vb : "", vb ? (uint32_t)strlen(vb) : 0, false);
        free(vb);
        vb = nullptr;  // R12：规范 §8 释放后置空
        dict_set(vm, d, v_ptrv(k), v_ptrv(v));
      }
    }
    FreeEnvironmentStringsW(env);
  }
#else
  // POSIX：值按 preferred 编码边界转码（UTF-8 locale 直通；键惯例 ASCII 保留原样）
  for (char** e = environ; e && *e; e++) {
    char* eq = strchr(*e, '=');
    if (eq && eq != *e) {
      Str* k = pyl_str_new(vm, *e, (uint32_t)(eq - *e), false);
      Rooted<Str*> rk(vm, k);  // NTH 存量案：k 裸跨 v 的创建窗（d 已 pin 不遮 k）
      const char* rv = eq + 1;
      size_t rn = strlen(rv);
      char* rb = pyl_boundary_is_utf8() ? nullptr : pyl_boundary_to_u8(rv, rn);
      const char* fv = rb ? rb : rv;
      Str* v = pyl_str_new(vm, fv, (uint32_t)(rb ? strlen(rb) : rn), false);
      free(rb);
      rb = nullptr;  // R12：规范 §8 释放后置空
      dict_set(vm, d, v_ptrv(k), v_ptrv(v));
    }
  }
#endif
  gc_unpin(vm, pin);
  return d;
}

// walk_rows：纯 C++ 递归物化（目录句柄存活期间不产 GC 对象——listdir 纪律）；
// 符号链接目录列出但不递归（CPython followlinks=False 口径）
struct WalkRow { std::string root; std::vector<std::string> dirs, files; };
static void walk_rows(const fs::path& dir, std::vector<WalkRow>& rows) {
  std::vector<std::string> files, dirs, descend;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e2;
#ifdef _WIN32
    std::wstring wname = it->path().filename().wstring();
    std::string name = wide_result_u8(wname);
#else
    std::string name = narrow_result_u8(it->path().filename().string());
#endif
    if (it->is_symlink(e2)) {
      dirs.push_back(name);               // 链接目录：列出、不递归
    } else if (it->is_directory(e2)) {
      dirs.push_back(name);
      descend.push_back(name);
    } else {
      files.push_back(name);
    }
  }
  std::sort(dirs.begin(), dirs.end());
  std::sort(files.begin(), files.end());
#ifdef _WIN32
  rows.push_back(WalkRow{wide_result_u8(dir.wstring()), dirs, files});
#else
  rows.push_back(WalkRow{narrow_result_u8(dir.string()), dirs, files});
#endif
#ifdef _WIN32
  for (auto& s : descend) walk_rows(dir / fs::path(u8s_to_wide(s)), rows);
#else
  for (auto& s : descend) walk_rows(dir / fs::path(u8s_to_narrow(s)), rows);
#endif
}
// os.walk(top)：自顶向下 (root, dirs, files) 元组列表；访问失败子树跳过（onerror=None）
static Value os_walk(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* toparg = arg_str(vm, args_base, 0, "walk");
  fs::path top = osp_path(toparg);
  if (!fs::is_directory(top))
    pyl_error(vm, EXC_IO, "walk: not a directory '%s'", toparg->data);
  std::vector<WalkRow> rows;
  walk_rows(top, rows);
  List* out = pyl_new_list(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(out));
  for (auto& r : rows) {
    List* dl = pyl_new_list(vm);
    uint32_t pd = gc_pin(vm, v_ptrv(dl));  // 建即钉（2026-11-24 R5b）：fl 的 ctor 分配窗会收走 dl
    List* fl = pyl_new_list(vm);
    uint32_t pfl = gc_pin(vm, v_ptrv(fl));
    for (auto& d : r.dirs) list_push(vm, dl, v_ptrv(pyl_str_new(vm, d.data(), (uint32_t)d.size(), false)));
    for (auto& f : r.files) list_push(vm, fl, v_ptrv(pyl_str_new(vm, f.data(), (uint32_t)f.size(), false)));
    Value items[3] = {v_ptrv(pyl_str_new(vm, r.root.data(), (uint32_t)r.root.size(), false)),
                      v_ptrv(dl), v_ptrv(fl)};
    uint32_t pr = gc_pin(vm, items[0]);  // 建即钉（2026-11-24 GC 中止定谳轮）：行元组的
    list_push(vm, out, v_ptrv(pyl_new_tuple(vm, items, 3)));  // ctor 窗会收走 fresh 根路径串
    gc_unpin(vm, pr);
    gc_unpin(vm, pfl);  // 行元组已入根容器 out——本轮 dl/fl 可交还槽位
    gc_unpin(vm, pd);
  }
  gc_unpin(vm, pin);
  return v_ptrv(out);
}

// v0.12：绝对化 + 词法规范化（CPython abspath ≈ normpath(join(cwd, p))）
static Value osp_abspath(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
  fs::path p = fs::absolute(osp_path(arg_str(vm, args_base, 0, "abspath")), ec)
                   .lexically_normal();
#ifdef _WIN32
  std::string s = wide_result_u8(p.wstring());
#else
  std::string s = narrow_result_u8(p.string());
#endif
  return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}

// 依赖平台时间与文件系统 API，保留 native）

// 本进程可执行文件所在目录（v0.14 抽出共用）：sys.prefix 基点 + Win sys.path
// 默认第三槽（<exe目录>/Lib）。取不到 → "."（相对语义兜底）
static std::string current_exe_dir() {
  char exe[MAX_PATH];
#ifdef _WIN32
  DWORD nn = GetModuleFileNameA(nullptr, exe, sizeof exe);
  if (nn > 0 && nn < sizeof exe) {
    std::string ep(exe, nn);
    size_t sl = ep.find_last_of("/\\");
    return sl == std::string::npos ? "." : ep.substr(0, sl);
  }
#else
  ssize_t nn = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (nn > 0) {
    std::string ep(exe, nn);
    size_t sl = ep.find_last_of('/');
    return sl == std::string::npos ? "." : ep.substr(0, sl);
  }
#endif
  return ".";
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
  mod_fn(vm, math, "gcd", mm_gcd);        // 2026-11-22 借鉴轮 B
  mod_fn(vm, math, "lcm", mm_lcm);
  mod_fn(vm, math, "isqrt", mm_isqrt);
  mod_fn(vm, math, "factorial", mm_factorial);
  mod_fn(vm, math, "hypot", mm_hypot);
  mod_fn(vm, math, "fmod", mm_fmod);
  mod_fn(vm, math, "isnan", mm_isnan);
  mod_fn(vm, math, "isinf", mm_isinf);
  mod_num(vm, math, "pi", 3.141592653589793);
  mod_num(vm, math, "e", 2.718281828459045);
  mod_num(vm, math, "inf", HUGE_VAL);

  Module* time = new_module(vm, "time");
  mod_fn(vm, time, "time", tm_time);
  mod_fn(vm, time, "clock", tm_clock);
  mod_fn(vm, time, "monotonic", tm_monotonic);  // 2026-11-22 借鉴轮 B
  mod_fn(vm, time, "sleep", tm_sleep);
  mod_fn(vm, time, "localtime", tm_localtime);  // datetime 脚本库底座（v0.10）
  mod_fn(vm, time, "gmtime", tm_gmtime);
  mod_fn(vm, time, "mktime", tm_mktime);

  Module* random = new_module(vm, "random");
  mod_fn(vm, random, "random", rd_random);
  mod_fn(vm, random, "randint", rd_randint);
  mod_fn(vm, random, "seed", rd_seed);
  mod_fn(vm, random, "choice", rd_choice);
  mod_fn(vm, random, "shuffle", rd_shuffle);
  mod_fn(vm, random, "randrange", rd_randrange);      // v0.12 补全
  mod_fn(vm, random, "uniform", rd_uniform);
  mod_fn(vm, random, "sample", rd_sample);
  mod_fn(vm, random, "getrandbits", rd_getrandbits);

  Module* sys = new_module(vm, "sys");
  mod_fn(vm, sys, "exit", sy_exit);
  {
    List* path = pyl_new_list(vm);
    Rooted<List*> rpath(vm, path);  // NTH 存量案：PYLUAPATH 拆分/默认序填装窗（挂 sys 前裸 List）
    const char* env = getenv("PYLUAPATH");
    if (env) {  // v0.12：按 pathsep 拆分（Win ';' / POSIX ':'）——多路径真数据源
      std::string p = env;
      size_t pos = 0;
      while (pos <= p.size()) {
#ifdef _WIN32
        size_t nx = p.find(';', pos);
#else
        size_t nx = p.find(':', pos);
#endif
        std::string one = p.substr(pos, nx == std::string::npos ? std::string::npos : nx - pos);
        if (!one.empty())
          list_push(vm, path, v_ptrv(pyl_str_new(vm, one.data(), (uint32_t)one.size(), false)));
        if (nx == std::string::npos) break;
        pos = nx + 1;
      }
    }
    // v0.14：四平台默认序（PYLUAPATH 拆分项之后追加；旧小写 "lib" 项移除）——
    //   Win：. → Lib → <exe目录>/Lib；POSIX 桌面：. → Lib → <exe目录>/Lib →
    //   /usr/lib/pylua<版本>（v0.15：POSIX 补 exe 相对槽——stdlib 文件化后 build/Lib
    //   为装载发现位，桌面两平台一致）；iOS/Android：. → Lib（沙盒无系统库槽——
    //   随包资源位由宿主 pyl_add_path 注入，推荐布局见 docs/嵌入指南.md）
    list_push(vm, path, v_ptrv(pyl_str_new(vm, ".", 1, true)));
    list_push(vm, path, v_ptrv(pyl_str_c(vm, "Lib")));
#if defined(_WIN32)
    {
      std::string wlib = current_exe_dir() + "/Lib";
      list_push(vm, path, v_ptrv(pyl_str_new(vm, wlib.data(), (uint32_t)wlib.size(), false)));
    }
#elif (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
    // 移动端：不追加系统槽（宿主 pyl_add_path 注入随包资源位；stdlib 缺位可
    // pyl_add_path 后 pyl_load_stdlib 补装载）
#else
    {
      std::string xlib = current_exe_dir() + "/Lib";
      list_push(vm, path, v_ptrv(pyl_str_new(vm, xlib.data(), (uint32_t)xlib.size(), false)));
    }
    list_push(vm, path, v_ptrv(pyl_str_c(vm, "/usr/lib/pylua" PYLUA_VERSION)));
#endif
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "path")), v_ptrv(path));
  }
  {  // NTH 存量案：argv 裸表跨键首现分配窗
    List* av = pyl_new_list(vm);
    Rooted<List*> rav(vm, av);
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "argv")), v_ptrv(av));
  }
  {  // v0.12：sys.stdout / sys.stderr——std 标记 File（fp 恒空，实流运行时解析
     // vm.out/vm.errout——suite 捕获重定向兼容；禁 close，print(file=)/write 可用）
    File* so = pyl_new_file(vm, nullptr, true, false, nullptr, nullptr,
                            pyl_str_c(vm, "stdout"), pyl_str_c(vm, "w"));
    so->std = 1;
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "stdout")), v_ptrv(so));
    File* se = pyl_new_file(vm, nullptr, true, false, nullptr, nullptr,
                            pyl_str_c(vm, "stderr"), pyl_str_c(vm, "w"));
    se->std = 2;
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "stderr")), v_ptrv(se));
  }
  {  // v0.12：sys.stdin——std=3（file_stream 解析 vm.in，null=真 stdin；可 readline/read）
    File* si = pyl_new_file(vm, nullptr, false, false, nullptr, nullptr,
                            pyl_str_c(vm, "stdin"), pyl_str_c(vm, "r"));
    si->std = 3;
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "stdin")), v_ptrv(si));
  }
  // v0.12：sys 属性面（CPython 对齐）——modules 活字典 / version 串 / version_info
  // 元组（3.12.16=语言兼容级别；2026-11-24 裁定改报 3.12，原 3.10.0 废止）/
  // platform（win32=CPython Windows 同值）/ maxsize（int64 上限，CPython 64 位同值）/
  // byteorder / executable（解释器自身路径）
  dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "modules")), v_ptrv(vm.modules));
  {  // NTH 存量案：值串裸跨 "version" 键首现分配窗
    Str* vs = pyl_str_c(vm, "3.12.16 (PyOnLua v" PYLUA_VERSION ")");
    Rooted<Str*> rvs(vm, vs);
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "version")), v_ptrv(vs));
  }
  {
    Str* fin = pyl_str_c(vm, "final");
    Rooted<Str*> rfin(vm, fin);  // NTH 存量案：裸跨 pyl_new_tuple 分配窗
    Value vi5[5] = { pyl_int(vm, 3), pyl_int(vm, 12), pyl_int(vm, 16),
                     v_ptrv(fin), pyl_int(vm, 0) };
    Tuple* vi = pyl_new_tuple(vm, vi5, 5);
    Rooted<Tuple*> rvi(vm, vi);  // NTH 存量案：裸跨 "version_info" 键首现分配窗
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "version_info")), v_ptrv(vi));
  }
  {  // sys.pylua_version_info——项目自身版本三元组（PyPy sys.pypy_version_info 同型）。
     // version_info 报 3.12.16=语言兼容级别（2026-11-24 裁定，推翻 v0.12 的 3.10.0
     // 旧裁定；库代码 >= (3,x) 门控按 py3 通过）；此处从 PYLUA_VERSION 宏运行期解析保单一来源
    int vmaj = 0, vmin = 0, vpat = 0;
    std::sscanf(PYLUA_VERSION, "%d.%d.%d", &vmaj, &vmin, &vpat);
    Value pv3[3] = { pyl_int(vm, vmaj), pyl_int(vm, vmin), pyl_int(vm, vpat) };
    Tuple* pv = pyl_new_tuple(vm, pv3, 3);
    Rooted<Tuple*> rpv(vm, pv);  // NTH 存量案：裸跨键首现分配窗（元素均 int48 即时量）
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "pylua_version_info")), v_ptrv(pv));
  }
#ifdef _WIN32
  {  // NTH 存量案：键/值双首现互为裸窗——键先建挂根
    Str* k = pyl_str_c(vm, "platform");
    Rooted<Str*> rk(vm, k);
    dict_set(vm, sys->globals, v_ptrv(k), v_ptrv(pyl_str_c(vm, "win32")));
  }
#else
  {
    Str* k = pyl_str_c(vm, "platform");
    Rooted<Str*> rk(vm, k);
    dict_set(vm, sys->globals, v_ptrv(k), v_ptrv(pyl_str_c(vm, "linux")));
  }
#endif
  {  // NTH 存量案：maxsize 超 int48 走堆 Int64——裸跨键首现分配窗
    Value mx = pyl_int(vm, (int64_t)9223372036854775807LL);
    PinGuard pmx(vm, mx);
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "maxsize")), mx);
  }
  {
    uint16_t bo = 1;
    bool little = *(const uint8_t*)&bo == 1;  // 运行期检测（跨平台不硬编）
    Str* k = pyl_str_c(vm, "byteorder");      // NTH 存量案：键/值双首现互为裸窗
    Rooted<Str*> rk(vm, k);
    dict_set(vm, sys->globals, v_ptrv(k),
             v_ptrv(pyl_str_c(vm, little ? "little" : "big")));
  }
  {
    char exe[MAX_PATH];
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(nullptr, exe, sizeof exe);
#else
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
#endif
    if (n > 0 && n < sizeof exe) {
      Str* ex = pyl_str_new(vm, exe, (uint32_t)n, false);
      Rooted<Str*> rex(vm, ex);  // NTH 存量案：裸跨 "executable" 键首现分配窗
      dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "executable")), v_ptrv(ex));
    } else {
      dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "executable")),
               v_ptrv(pyl_str_c(vm, "pylua")));
    }
  }
  mod_fn(vm, sys, "getsizeof", sy_getsizeof);          // v0.12
  mod_fn(vm, sys, "getdefaultencoding", sy_getdefaultencoding);  // v0.12
  mod_fn(vm, sys, "_init_venv", sys_init_venv);        // v0.12：venv 消费端
  {
    // v0.12：prefix 三属性（无 venv 时 = exe 目录，CPython 安装目录近似）+ 自动探测
    std::string exe_dir = current_exe_dir();  // v0.14：抽出共用（sys.path Win 第三槽同源）
    Str* dir_s = pyl_str_new(vm, exe_dir.data(), (uint32_t)exe_dir.size(), false);
    Rooted<Str*> rds(vm, dir_s);  // NTH 存量案：三连 dict_set 键首现分配窗
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "prefix")), v_ptrv(dir_s));
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "base_prefix")), v_ptrv(dir_s));
    dict_set(vm, sys->globals, v_ptrv(pyl_str_c(vm, "exec_prefix")), v_ptrv(dir_s));
    const char* venv_env = getenv("PYLUAVENV");  // 显式指定 → 否则 exe 目录 pyvenv.cfg
    if (venv_env && *venv_env)
      init_venv_impl(vm, venv_env);
    else
      init_venv_impl(vm, exe_dir.c_str());  // 无 cfg 时 impl 内部静默返回
  }

  Module* os = new_module(vm, "os");
  mod_fn(vm, os, "getenv", os_getenv);
  {  // NTH 存量案：os_sep 首现分配，值裸跨 "sep" 键首现分配窗
     // 字符串常量（v0.4 修正：原为 0 参函数）
    Value sep = os_sep(vm, 0, 0, nullptr);
    PinGuard psep(vm, sep);
    dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "sep")), sep);
  }
  mod_fn(vm, os, "system", os_system);
  mod_fn(vm, os, "remove", os_remove);
  mod_fn(vm, os, "getcwd", os_getcwd);
  mod_fn(vm, os, "listdir", os_listdir);
  mod_fn(vm, os, "mkdir", os_mkdir);
  mod_fn(vm, os, "rmdir", os_rmdir);
  mod_fn(vm, os, "rename", os_rename);
  mod_fn(vm, os, "getpid", os_getpid);                     // v0.12 补全
  mod_fn(vm, os, "walk", os_walk);
  mod_fn(vm, os, "chdir", os_chdir);       // v0.12
  mod_fn(vm, os, "__os_stat", os_raw_stat);  // v0.12：底座（os.stat 形状层在 prelude）
  mod_fn(vm, os, "utime", os_utime);       // v0.12
  {  // v0.12：SEEK 常量（io 模块同款；f.seek whence 值）
    dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "SEEK_SET")), pyl_int(vm, 0));
    dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "SEEK_CUR")), pyl_int(vm, 1));
    dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "SEEK_END")), pyl_int(vm, 2));
  }
  {  // NTH 存量案：make_environ 返回值裸跨 "environ" 键首现分配窗
    Dict* envd = make_environ(vm);
    Rooted<Dict*> renv(vm, envd);
    dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "environ")), v_ptrv(envd));
  }
#ifdef _WIN32
  {  // NTH 存量案：键/值双首现互为裸窗——键先建挂根
    Str* k = pyl_str_c(vm, "name");
    Rooted<Str*> rk(vm, k);
    dict_set(vm, os->globals, v_ptrv(k), v_ptrv(pyl_str_new(vm, "nt", 2, true)));
  }
  {
    Str* k = pyl_str_c(vm, "pathsep");
    Rooted<Str*> rk(vm, k);
    dict_set(vm, os->globals, v_ptrv(k), v_ptrv(pyl_str_new(vm, ";", 1, true)));
  }
#else
  {
    Str* k = pyl_str_c(vm, "name");
    Rooted<Str*> rk(vm, k);
    dict_set(vm, os->globals, v_ptrv(k), v_ptrv(pyl_str_new(vm, "posix", 5, true)));
  }
  {
    Str* k = pyl_str_c(vm, "pathsep");
    Rooted<Str*> rk(vm, k);
    dict_set(vm, os->globals, v_ptrv(k), v_ptrv(pyl_str_new(vm, ":", 1, true)));
  }
#endif
  dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "curdir")), v_ptrv(pyl_str_new(vm, ".", 1, true)));
  dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "pardir")), v_ptrv(pyl_str_new(vm, "..", 2, true)));
  {  // os.path：Module 子对象（挂 os 模块 globals）
    Module* osp = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
    // B 级（2026-11-23 NTH 存量案 N=1050）：此处不经 new_module（不进 modules
    // 注册），挂 os 前为裸 Module——mod_fn(osp,…) 内部分配触发 emergency GC
    // 即扫走 osp 及 globals 子树，野 d 传入 dict_set（行级定谳 stdlib.cpp:1868）
    Rooted<Module*> rop(vm, osp);
    osp->name = nullptr;    // 先清：半建窗 emergency traverse 安全
    osp->globals = nullptr;
    osp->name = pyl_str_c(vm, "os.path");
    osp->globals = pyl_new_dict(vm);
    dict_set(vm, osp->globals, v_ptrv(pyl_str_c(vm, "__name__")), v_ptrv(osp->name));
    mod_fn(vm, osp, "exists", osp_exists);
    mod_fn(vm, osp, "isfile", osp_isfile);
    mod_fn(vm, osp, "isdir", osp_isdir);
    mod_fn(vm, osp, "join", osp_join);
    mod_fn(vm, osp, "basename", osp_basename);
    mod_fn(vm, osp, "dirname", osp_dirname);
    mod_fn(vm, osp, "splitext", osp_splitext);
    mod_fn(vm, osp, "getsize", osp_getsize);
    mod_fn(vm, osp, "abspath", osp_abspath);  // v0.12
    dict_set(vm, os->globals, v_ptrv(pyl_str_c(vm, "path")), v_ptrv(osp));
  }

  // datetime 模块已迁脚本库（prelude DATETIME_SRC，v0.10——D9 纯计算走语言库；
  // native 底座为 time.localtime/gmtime/mktime 三平台函数）

  Module* json = new_module(vm, "json");
  mod_fn(vm, json, "dumps", js_dumps);
  mod_fn(vm, json, "loads", js_loads);

  {  // subprocess 底座入 builtins（v0.11；prelude SUBPROCESS_SRC 经全局名消费，
     // 同 __net_* 口径——模块私有 native 以 __ 前缀挂 builtins）
    Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    Rooted<Native*> rn(vm, n);  // B 级（2026-11-23 NTH 存量案）：name 赋值窗（mod_fn 同型漏网位）
    n->name = nullptr;  // 先清：半建窗 emergency traverse 安全
    n->name = pyl_str_c(vm, "__sub_spawn");
    n->fn = sub_spawn;
    n->user = nullptr;
    dict_set(vm, vm.builtins, v_ptrv(n->name), v_ptrv(n));
  }

  {  // v0.11：serialize 迁 native（serialize.cpp；协议 v2 s 字节口径，错误消息同脚本版）
    Module* sm = new_module(vm, "serialize");
    mod_fn(vm, sm, "dumps", pyl_ser_dumps);
    mod_fn(vm, sm, "loads", pyl_ser_loads);
    mod_fn(vm, sm, "register", pyl_ser_register);   // v0.11：VM 级全局注册表
    mod_fn(vm, sm, "registry", pyl_ser_registry);   // 只读取表（threads 合成基底等）
  }

  {  // v0.13 台账轮：__locale native 底座——系统首选编码事实源（codec.cpp 进程级
     // 缓存）；脚本包 stdlib/locale.pyl 薄包装（LAZY 懒载，embed 经清单嵌入）
    Module* lm = new_module(vm, "__locale");
    mod_fn(vm, lm, "getpreferredencoding", loc_getpreferredencoding);
  }

  Module* gcm = new_module(vm, "gc");
  mod_fn(vm, gcm, "collect", gc_collect);
  mod_fn(vm, gcm, "stats", gc_stats);
  mod_fn(vm, gcm, "stress_on", gc_stress_on);
  mod_fn(vm, gcm, "stress_off", gc_stress_off);
  mod_fn(vm, gcm, "set_threshold", gc_set_threshold);  // v0.12 P3
  mod_fn(vm, gcm, "disable", gc_disable);              // 关键区禁 GC（2026-11-24，CPython 同名）
  mod_fn(vm, gcm, "enable", gc_enable);
  mod_fn(vm, gcm, "isenabled", gc_isenabled);

  {  // v0.12：weakref——ref(obj[, callback])（弱引用对象可调用 = deref；
     // GC 清理/回调 drain 见 gc.cpp gc_clear_weakrefs / gc_drain_weak_callbacks）
    Module* wm = new_module(vm, "weakref");
    mod_fn(vm, wm, "ref", wk_ref);
  }

  {  // v0.12：cProfile 采样器（gc_check 安全点采样顶帧 proto 名直方图）
    Module* pm = new_module(vm, "cProfile");
    mod_fn(vm, pm, "enable", pf_enable);
    mod_fn(vm, pm, "disable", pf_disable);
    mod_fn(vm, pm, "reset", pf_reset);
    mod_fn(vm, pm, "counts", pf_counts);
    mod_fn(vm, pm, "print_stats", pf_print_stats);
  }

  // v0.13：zipfile 底座 natives——先于 prelude 脚本层（zipfile 模块经全局名消费）。
  // zlib 模块注册在 vm_bootstrap（rt_run_prelude 之后——error 类需 __create_class__，
  // 仿 re 模块时序）
  rt_register_zip(vm);
}

}  // namespace pyl


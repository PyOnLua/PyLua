// stdlib.cpp — 标准库模块（native 实现）：math / time / random / sys / os / json / gc
//   + v0.4：datetime / os.path（依赖平台时间/文件系统 API）。
// 纯计算模块（itertools/functools/collections 等）走脚本库
// ——prelude.cpp 内嵌源码（"非核心功能走语言库"原则，技术方案 D9）。
// json 例外：效率优先裁定保留内置实现（数据交换热路径，不迁语言库——D9）。
// 各模块构造为 Module 对象并预填 vm.modules（import 命中缓存）。

#include "../pyl.h"
#include "../nat_args.h"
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
#define MAX_PATH 4096     // 可执行文件路径缓冲上限（Win 侧由 windows.h 给出；g++ 下未定义即编译错）
#endif

namespace pyl {

// ---------------- 模块注册助手 ----------------
static Module* new_module(VM& vm, const char* name) {
  // 建并注册进 vm.modules 的统一入口（loadlib.cpp native_register_module 唯一实身）
  return (Module*)v_ptr(native_register_module(vm, name));
}
static void mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {
  pyl_reg_native(vm, m->globals, name, fn);
}
static void mod_num(VM& vm, Module* m, const char* name, double v) {
  // 先界检后转换：inf/nan 直接 (int64_t) 是 UB（math.inf 常量会走到这里）
  bool as_int = v >= -9.2e18 && v <= 9.2e18 && v == (double)(int64_t)v;
  Value val = as_int ? pyl_int(vm, (int64_t)v) : v_dblv(v);
  dict_set_str(vm, m->globals, pyl_str_c(vm, name), val);
}

// fs error_code → generic errno（2026-11-28 OSError 接线轮）：default_error_condition 把
// Win32 错误码映射进 generic 类别（ENOENT/EACCES/…）；实现未映射时（类别不符）落 EIO
// 兜底——CPython 的 OSError.errno 恒是 POSIX 域值，绝不透出 win32 裸码
static int ec_errno(const std::error_code& ec) {
  std::error_condition c = ec.default_error_condition();
  return (int)(c.category() == std::generic_category() ? c.value() : EIO);
}
#define NA1() do { if (nargs < 1) pyl_error(vm, EXC_TYPE, "missing argument"); } while (0)
// 两参函数的最少实参数（2026-11-26，审核报告高危 27：原先只查 NA1() 却读 ARG(1)——缺参时把残留值当第二个参数）
#define NA2() do { if (nargs < 2) pyl_error(vm, EXC_TYPE, "missing argument (need 2 arguments)"); } while (0)

// ---------------- math ----------------
static double argd(VM& vm, uint32_t args_base, int i) {
  // 非数值报 TypeError（2026-11-25，审核报告"高危 4"）：此前 v_as_double 静默给 0.0——
  // math.sqrt("abc") 得 0.0、math.fabs("12") 得 0.0。CPython：must be real number, not str
  double d;
  if (!v_as_double_chk(vm, vm.co->stack[args_base + i], &d))
    pyl_error(vm, EXC_TYPE, "must be real number, not %s", pyl_type_name(vm, vm.co->stack[args_base + i]));
  return d;
}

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
// floor/ceil 返回 int（CPython 同；2026-11-26 修复：原走 MATH1 出 float——math.floor(2.7) 得 2.0，
// 作列表下标即 TypeError）。inf → OverflowError、nan → ValueError（CPython 同）
#define MATH1_INT(NAME, FN)                                                      \
  static Value mm_##NAME(VM& vm, uint32_t args_base, int nargs, Dict*) {                \
    NA1();                                                                       \
    double x = argd(vm, args_base, 0);                                           \
    if (x != x) pyl_error(vm, EXC_VALUE, "cannot convert float NaN to integer"); \
    if (!(x > -9.3e18 && x < 9.3e18))                                            \
      pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");          \
    return pyl_int(vm, (int64_t)FN(x));                                          \
  }
MATH1_INT(floor, floor)
MATH1_INT(ceil, ceil)
MATH1(fabs, fabs(x))
MATH1(asin, asin(x))
MATH1(acos, acos(x))
MATH1(atan, atan(x))
static Value mm_atan2(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA2();
  return v_dblv(atan2(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_pow(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA2();
  return pyl_arith(vm, OP_POW, ARG(0), ARG(1));
}
// ---- 2026-11-22 借鉴轮 B：gcd/lcm/isqrt/factorial/hypot ----
// 2026-11-26（中低危清单）：gcd / lcm 的有符号溢出——gcd(INT64_MIN, 0) 返回负数（|INT64_MIN| = 2^63
// 塞不进 i64）；lcm 的 r / g * o 回绕成负数
static uint64_t u64_gcd(uint64_t x, uint64_t y) {
  while (y) {
    uint64_t t = x % y;
    x = y;
    y = t;
  }
  return x;
}
static uint64_t gcd_u128(unsigned __int128 x, uint64_t y) {
  while (y) {
    uint64_t t = (uint64_t)(x % y);
    x = y;
    y = t;
  }
  return (uint64_t)x;
}
static uint64_t i64_mag(int64_t v) { return v < 0 ? ~(uint64_t)v + 1 : (uint64_t)v; }  // |v|：INT64_MIN → 2^63
// 无符号 64 位 → 值：放得下 i64 给 int，否则升 bigint
static Value int_u64_val(VM& vm, uint64_t u) {
  return u <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)u) : v_ptrv(bi_from_u64(vm, u));
}
// 无符号 128 位 → 值：超过 i64 的部分经 pyl_arith 逐段拼装（出口规范化）
static Value int_u128_val(VM& vm, unsigned __int128 m) {
  if (m <= (unsigned __int128)INT64_MAX) return pyl_int(vm, (int64_t)m);
  Value r = v_ptrv(bi_from_u64(vm, (uint64_t)(m >> 64)));
  Value k32 = v_ptrv(bi_from_u64(vm, 1ull << 32));
  r = pyl_arith(vm, OP_MUL, r, k32);
  r = pyl_arith(vm, OP_MUL, r, k32);
  r = pyl_arith(vm, OP_ADD, r, v_ptrv(bi_from_u64(vm, (uint64_t)m)));
  return r;
}
static Value mm_gcd(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint64_t r = 0;
  for (int i = 0; i < nargs; i++) {
    int64_t v;
    if (!v_as_int64(vm, ARG(i), &v)) pyl_error(vm, EXC_TYPE, "gcd expects integers");
    r = u64_gcd(r, i64_mag(v));
  }
  return int_u64_val(vm, r);
}
static Value mm_lcm(VM& vm, uint32_t args_base, int nargs, Dict*) {
  unsigned __int128 r = 1;  // 最小公倍数的绝对值：每个实数 ≤ 2^63，乘积可超 64 位
  for (int i = 0; i < nargs; i++) {
    int64_t v;
    if (!v_as_int64(vm, ARG(i), &v)) pyl_error(vm, EXC_TYPE, "lcm expects integers");
    if (v == 0) return pyl_int(vm, 0);
    uint64_t m = i64_mag(v);
    uint64_t g = gcd_u128(r, m);
    if (r / g > ~(unsigned __int128)0 / m)
      pyl_error(vm, EXC_OVERFLOW, "math.lcm: result too large");
    r = r / g * m;
  }
  return int_u128_val(vm, r);
}
static Value mm_isqrt(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  int64_t v;
  if (!v_as_int64(vm, ARG(0), &v)) pyl_error(vm, EXC_TYPE, "isqrt expects int");
  if (v < 0) pyl_error(vm, EXC_VALUE, "isqrt() argument must be nonnegative");
  int64_t r = (int64_t)sqrt((double)v);
  // 用除法判平方（2026-11-26，中低危清单）：(r+1)*(r+1) 在 v 接近 INT64_MAX 时回绕成负数，
  // 循环条件恒真 → 假死
  while (r > 0 && r > v / r) r--;
  while (r + 1 <= v / (r + 1)) r++;
  return pyl_int(vm, r);
}
static Value mm_factorial(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  int64_t v;
  if (!v_as_int64(vm, ARG(0), &v)) pyl_error(vm, EXC_TYPE, "factorial expects int");
  if (v < 0) pyl_error(vm, EXC_VALUE, "factorial() not defined for negative values");
  if (v > 20) {  // 超 i64 界走 bigint 累乘（21! 仍 i64）。循环体内只有 big_arith/bi_*（不重入）
    // ——没有 GC 点，中间值无需 pin
    Value b = v_ptrv(bi_from_i64(vm, 1));
    for (int64_t i = 2; i <= v; i++)
      b = big_arith(vm, OP_MUL, bi_of_value(vm, b), bi_from_i64(vm, i));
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
  NA2();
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
  if (!(sec >= 0.0)) sec = 0.0;  // 拦截 NaN 与负数，避免 (DWORD)/(useconds_t) 强转 UB（High-11）
  if (sec > 3600.0) sec = 3600.0;  // 上限防滥用
#ifdef _WIN32
  Sleep((DWORD)(sec * 1000.0));
#else
  struct timespec ts;
  ts.tv_sec = (time_t)sec;
  ts.tv_nsec = (long)((sec - (double)ts.tv_sec) * 1e9);
  if (ts.tv_nsec < 0) ts.tv_nsec = 0;
  if (ts.tv_nsec >= 1000000000L) ts.tv_nsec = 999999999L;
  nanosleep(&ts, nullptr);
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
  NA2();
  int64_t lo, hi;
  if (!v_as_int64(vm, ARG(0), &lo) || !v_as_int64(vm, ARG(1), &hi))
    pyl_error(vm, EXC_TYPE, "randint expects ints");
  if (lo > hi) pyl_error(vm, EXC_VALUE, "randint: empty range");
  // 区间宽度按无符号算（2026-11-26，审核报告高危 28）：原先 (uint64_t)(hi - lo + 1) 先做有符号
  // 加法——randint(-2**63, 2**63-1) 回绕成 0，整数除零直接崩。宽度为 2^64（无符号回绕成 0）
  // 即整个 i64 域，直接取随机数
  uint64_t span = (uint64_t)hi - (uint64_t)lo + 1;
  if (span == 0) return pyl_int(vm, (int64_t)rng_next());
  return pyl_int(vm, (int64_t)((uint64_t)lo + rng_next() % span));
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
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  if (l->size == 0) pyl_error(vm, EXC_INDEX, "choice from empty sequence");
  return l->items[rng_next() % l->size];
}
static Value rd_shuffle(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "shuffle expects list");
  List* l = (List*)v_ptr(ARG(0));
  if (l->size < 2) return VAL_NONE;  // 空表：l->size - 1 是 uint32 运算，回绕成 2^32-1 再转 int64——
  // 循环照样进入并解引用 items[4294967295]（空表 items == nullptr）。单元素无需洗（2026-11-25，审核报告"致命 24"）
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
    NA2();  // randrange(start, stop[, step])：无参同样落这里（2026-11-26，审核报告高危 27）
    if (!v_as_int64(vm, ARG(0), &start) || !v_as_int64(vm, ARG(1), &stop))
      pyl_error(vm, EXC_TYPE, "randrange expects ints");
    if (nargs >= 3 && !v_as_int64(vm, ARG(2), &step))
      pyl_error(vm, EXC_TYPE, "randrange step must be int");
  }
  if (step == 0) pyl_error(vm, EXC_VALUE, "randrange() arg 3 must not be zero");
  // 宽度与元素个数按 128 位算（2026-11-26，中低危清单）：stop - start 与 (width + step - 1) / step
  // 在 i64 里回绕——randrange(-(2**62), 2**62) 被判成空区间
  __int128 width = (__int128)stop - start;
  unsigned __int128 n;
  if (step > 0) {
    if (width <= 0) pyl_error(vm, EXC_VALUE, "empty range for randrange()");
    n = (unsigned __int128)((width + step - 1) / step);
  } else {
    if (width >= 0) pyl_error(vm, EXC_VALUE, "empty range for randrange()");
    n = (unsigned __int128)((width + step + 1) / step);
  }
  if (n == 0) pyl_error(vm, EXC_VALUE, "empty range for randrange()");
  // 区间落在 i64 定义域内 → 元素数不超过 2^64 - 1，64 位随机数取模即可
  unsigned __int128 k = rng_next() % (uint64_t)n;
  __int128 val = (__int128)start + (__int128)step * (__int128)k;  // 落在 [start, stop) 内：必在 i64 域
  return pyl_int(vm, (int64_t)val);
}
// uniform(a, b)：[a, b) 均匀浮点（int 实参自动升 float）
static Value rd_uniform(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA2();
  double a = argd(vm, args_base, 0), b = argd(vm, args_base, 1);
  double r = (double)(rng_next() >> 11) / (double)(1ull << 53);
  return v_dblv(a + (b - a) * r);
}
// sample(pop, k)：k 个不重复样本（部分 Fisher-Yates，前 k 位即样本）
static Value rd_sample(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA2();
  int64_t k;
  if (!v_as_int64(vm, ARG(1), &k) || k < 0)
    pyl_error(vm, EXC_VALUE, "sample: k must be non-negative int");
  Rooted<List*> l(vm, pyl_new_list(vm));  // 物化跨 iternext（可入脚本 __next__ 触发 GC）
  IterGuard ig(vm, ARG(0));  // it 挂根（2026-11-24 csv 轮审计收编）
  Value out;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  if (k > (int64_t)l->size)
    pyl_error(vm, EXC_VALUE, "sample larger than population");
  for (int64_t i = 0; i < k; i++) {
    int64_t j = i + (int64_t)(rng_next() % (uint64_t)(l->size - (uint32_t)i));
    Value t = l->items[i];
    l->items[i] = l->items[j];
    l->items[j] = t;
  }
  l->size = (uint32_t)k;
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
// randbytes(n)（A3，互操作规范审计轮 2026-11-28）：批量产 n 随机字节。脚本层原先
// bytes([getrandbits(8) for _ in range(n)])——每字节一次跨界调用；内核单次调用
// 内循环填充，每轮 rng_next 出 8 字节小端（序列与 CPython Mersenne 本就不同源）
static Value rd_randbytes(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
  int64_t n;
  if (!v_as_int64(vm, ARG(0), &n) || n < 0)
    pyl_error(vm, EXC_VALUE, "randbytes: n must be >= 0");
  if (n > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "randbytes: too large");
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  bytearray_reserve(vm, b, (uint32_t)n);
  uint32_t filled = 0;
  while (filled < (uint64_t)n) {
    uint64_t r = rng_next();
    uint32_t chunk = (uint64_t)n - filled < 8 ? (uint32_t)((uint64_t)n - filled) : 8;
    for (uint32_t k = 0; k < chunk; k++) b->data[filled + k] = (uint8_t)(r >> (8 * k));
    filled += chunk;
  }
  b->size = (uint32_t)n;
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}

// ---------------- sys ----------------
static Value sy_exit(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)vm;
  int64_t code = 0;
  if (nargs >= 1) v_as_int64(vm, vm.co->stack[args_base], &code);  // None/非int → 0（CPython None→0 同）
  // 注：进程级硬退出（与 CPython 差距：不可 except SystemExit 捕获——顶层语义等价）
  exit((int)code);
}

// sys._getframemodulename(depth)（typing 轮 3d-4；CPython 同型）：自调用本函数的那一帧起沿帧链
// 上溯 depth 层，返回那一帧的函数所在模块名（= 函数 __module__：环境 upvalue 即全局表的 __name__）；
// 上面没有帧了、或取不到名字，返回 None。depth 为负留在当前帧。原生调用不压帧，所以 vm.co->ci
// 就是调用方帧；生成器 / 协程帧接到恢复者的帧链上（同 CPython）。typing._caller() 靠它取调用方模块名
//（NamedTuple / TypedDict 的 __module__）——本解释器不提供 sys._getframe，这是它的替代入口。
// 已知差异：尾调用被本解释器复用成同一帧（TCO），尾位置调用时层数比 CPython 少一层
static Value sy_getframemodulename(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs > 1)
    pyl_error(vm, EXC_TYPE, "_getframemodulename() takes at most 1 argument (%d given)", nargs);
  int64_t depth = 0;
  if (nargs == 1) {
    Value dv = vm.co->stack[args_base];
    if (v_is_double(dv) || !v_as_int64(vm, dv, &depth))
      pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, dv));
  }
  Coroutine* co = vm.co;
  CallInfo* ci = co->ci;
  while (depth-- > 0 && ci) {
    // 下一帧：本协程内的上一帧；到链头则接恢复者协程的当前帧（CPython：生成器帧挂在恢复它的那一帧
    // 之下，f_previous）。co->prev 每次恢复时刷新，协程运行期间有效；主协程恒空
    if (ci->prev && ci->prev != &co->base_ci) {
      ci = ci->prev;
    } else if (co->prev && co->prev->ci && co->prev->ci != &co->prev->base_ci) {
      co = co->prev;
      ci = co->ci;
    } else {
      ci = nullptr;
    }
  }
  if (!ci || ci == &co->base_ci || !ci->func) return VAL_NONE;
  Value fv = *ci->func;
  if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION)) return VAL_NONE;
  Function* fn = (Function*)v_ptr(fv);
  Value ev = fn->nupvals > 0 && fn->upvals[0] ? *fn->upvals[0]->slot : VAL_NONE;
  if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT) {
    Value mn;
    if (dict_get_str(vm, (Dict*)v_ptr(ev), pyl_str_c(vm, "__name__"), &mn)) return mn;
  }
  return VAL_NONE;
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

// v0.13：locale.getpreferredencoding() native 底座（_locale 模块）——系统首选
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
  //（2026-11-26，审核报告高危 26：原声明为 TAILS[3] 只给 2 项，第 3 项是 nullptr——前两种形态都
  // 不存在时执行 std::string(root) + "/" + nullptr，含 pyvenv.cfg 而无 site-packages 的目录即崩溃）
  const char* TAILS[2] = {"Lib/site-packages", "lib/site-packages"};
  std::vector<std::string> adds;
  // 每 root 只取首个命中形态：大小写不敏感 FS（Win）下 Lib/ 与 lib/ 同目录，
  // 多形态同命中会把同一 site-packages 加两遍（字面查重拦不住大小写异形）
  std::error_code fec;  // fs 调用一律 ec 重载（2026-11-26，审核报告高危 29）：抛异常重载在本构建下 std::terminate
  for (const char* t : TAILS) {
    std::string cand = std::string(root) + "/" + t;
    if (fs::exists(cand, fec)) { adds.push_back(cand); break; }
  }
  if (include_system && !home.empty())
    for (const char* t : TAILS) {
      std::string cand = home + "/" + t;
      if (fs::exists(cand, fec)) { adds.push_back(cand); break; }
    }
  // 落 sys：prefix 重设 + path 查重后插在 "." 之前（script_dir 首位不动）
  Value sv;
  if (!dict_get_str(vm, vm.modules, pyl_str_c(vm, "sys"), &sv) ||
      !v_is_ptr(sv) || v_ptr(sv)->tt != T_MODULE)
    return false;
  Module* sys = (Module*)v_ptr(sv);
  Str* root_s = pyl_str_new(vm, root, (uint32_t)strlen(root), false);
  dict_set_str(vm, sys->globals, pyl_str_c(vm, "prefix"), v_ptrv(root_s));
  if (!home.empty())
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "base_prefix"),
             v_ptrv(pyl_str_new(vm, home.data(), (uint32_t)home.size(), false)));
  Value pv;
  if (dict_get_str(vm, sys->globals, pyl_str_c(vm, "path"), &pv) &&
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
void pyl_set_argv(VM& vm, int argc, char** argv) {
  Value v;
  if (!dict_get_str(vm, vm.modules, pyl_str_c(vm, "sys"), &v) ||
      !v_is_ptr(v) || v_ptr(v)->tt != T_MODULE)
    return;
  Dict* g = ((Module*)v_ptr(v))->globals;
  Value av;
  if (!dict_get_str(vm, g, pyl_str_c(vm, "argv"), &av) ||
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
  // kw 解析（"callback" 键查找）放在 w 创建之前：w 从分配到挂链之间只填字段，不穿插分配
  Value cb = VAL_NONE;
  if (nargs >= 2 && !v_is_none(ARG(1))) cb = ARG(1);
  if (kw) {
    Value k;
    if (dict_get_str(vm, kw, pyl_str_c(vm, "callback"), &k) && !v_is_none(k))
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
void prof_sample(VM& vm) {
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
void prof_destroy(VM& vm) {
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
  if (p)
    for (auto& kv : p->counts)
      dict_set_str(vm, d, pyl_str_new(vm, kv.first.data(), (uint32_t)kv.first.size(), false),
               pyl_int(vm, (int64_t)kv.second));
  return v_ptrv(d);
}

// print_stats 在脚本前端（stdlib/cProfile.pyl）——报表是展示逻辑，不占原生。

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
  NA2();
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
  // out/errv 仅存 C 局部直到元组构造；其间只有读回/解码/关句柄（不跑用户代码）——没有
  // GC 点，无需 pin（2026-11-25 起的判据）
  Value out = v_ptrv(pyl_str_new(vm, "", 0, false));
  Value errv = v_ptrv(pyl_str_new(vm, "", 0, false));
  if (ho != INVALID_HANDLE_VALUE) {
    if (mode & 1) {
      Str* raw = readback(ho);  // v0.11：enc 非空按编码解码（如 Windows 控制台 cp936）
      out = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                       : raw);
    }
    CloseHandle(ho);
    if (to[0]) DeleteFileW(to);
  }
  if (he != INVALID_HANDLE_VALUE) {
    if (mode & 2) {
      Str* raw = readback(he);
      errv = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                        : raw);
    }
    CloseHandle(he);
    if (te[0]) DeleteFileW(te);
  }
  // notupin: out/errv 产自 pyl_codec_decode（不重入）；到元组构造之间无 GC 点
  Value items[3] = {pyl_int(vm, rc), out, errv};
  return v_ptrv(pyl_new_tuple(vm, items, 3));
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
  // out/errv 仅存 C 局部直到元组构造；其间只有读回/解码/关句柄（不跑用户代码）——没有
  // GC 点，无需 pin（2026-11-25 起的判据）
  Value out = v_ptrv(pyl_str_new(vm, "", 0, false));
  Value errv = v_ptrv(pyl_str_new(vm, "", 0, false));
  if (fo >= 0) {
    if (mode & 1) {
      Str* raw = readfd(fo);  // v0.11：enc 非空按编码解码
      out = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                       : raw);
    }
    close(fo);
    if (po[0]) unlink(po);
  }
  if (fe >= 0) {
    if (mode & 2) {
      Str* raw = readfd(fe);
      errv = v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)raw->data, raw->len, enc, errs)
                        : raw);
    }
    close(fe);
    if (pe[0]) unlink(pe);
  }
  // notupin: out/errv 产自 pyl_codec_decode（不重入）；到元组构造之间无 GC 点
  Value items[3] = {pyl_int(vm, rc), out, errv};
  return v_ptrv(pyl_new_tuple(vm, items, 3));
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
    pyl_os_error(vm, errno, p);  // OSError errno 接线（2026-11-28）：FileNotFoundError 族 + errno/strerror/filename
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
    pyl_os_error(vm, errno, p);
  return VAL_NONE;
}

// v0.12：_os_stat(path)——10 元组底座（E3：__os_stat 更名单下划线）（mode/ino/dev/nlink/uid/gid/size/atime/mtime/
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
    pyl_os_error(vm, errno, p);
  Value t[10] = {
      pyl_int(vm, (int64_t)st.st_mode),  pyl_int(vm, (int64_t)st.st_ino),
      pyl_int(vm, (int64_t)st.st_dev),   pyl_int(vm, (int64_t)st.st_nlink),
      pyl_int(vm, (int64_t)st.st_uid),   pyl_int(vm, (int64_t)st.st_gid),
      pyl_int(vm, (int64_t)st.st_size),  pyl_int(vm, (int64_t)st.st_atime),
      pyl_int(vm, (int64_t)st.st_mtime), pyl_int(vm, (int64_t)st.st_ctime),
  };
  // 超 int48 字段（巨文件 st_size 等）经 pyl_int 落堆 Int64；到元组 ctor 之间只有分配——
  // 不是 GC 点，无需 pin（2026-11-25 起的判据）
  return v_ptrv(pyl_new_tuple(vm, t, 10));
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
    double at, mt;
    if (!v_as_double_chk(vm, t->items[0], &at) || !v_as_double_chk(vm, t->items[1], &mt))
      pyl_error(vm, EXC_TYPE, "utime: times must be numbers");  // 此前非数值静默当 0
    buf.actime = (time_t)at;
    buf.modtime = (time_t)mt;
    bp = &buf;
  }
#ifdef _WIN32
  if (_wutime(path_wide(p).c_str(), bp) != 0)  // v0.13 台账④：宽通道
#else
  if (utime(path_narrow(p).c_str(), bp) != 0)
#endif
    pyl_os_error(vm, errno, p);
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
      size_t n = yyjson_arr_size(node);
      yyjson_val* it = yyjson_arr_get_first(node);
      for (size_t k = 0; k < n && it; k++) {  // nokeep: 不跑用户代码；产物即结果，随父容器可达
        list_push(vm, l, json_from_yy(vm, it, depth + 1));
        it = unsafe_yyjson_get_next(it);
      }
      return v_ptrv(l);
    }
    case YYJSON_TYPE_OBJ: {
      Rooted<Dict*> d(vm, pyl_new_dict(vm));
      yyjson_obj_iter it;
      yyjson_obj_iter_init(node, &it);
      yyjson_val* key = nullptr;  // R12：规范 §8 创建即 nullptr
      while ((key = yyjson_obj_iter_next(&it))) {  // nokeep: 不跑用户代码；产物即结果，随父容器可达
        // 键串跨递归 json_from_yy 保活（守卫形态；原"钉后从槽读回"改为直接持有）
        Rooted<Str*> rk(vm, pyl_str_new(vm, yyjson_get_str(key), yyjson_get_len(key), false));
        Value v = json_from_yy(vm, yyjson_obj_iter_get_val(key), depth + 1);
        dict_set(vm, d, v_ptrv(rk), v);
      }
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
    yyjson_mut_val* out = yyjson_mut_rawncpy(doc, r->data, r->len);
    return out;
  }
  int64_t i;
  if (v_as_int64(vm, v, &i)) return yyjson_mut_int(doc, i);  // int48 + Int64 全域
  if (v_is_bigint(v)) {  // v0.5：大整数精确数字输出
    Str* r = bi_to_str(vm, (BigInt*)v_ptr(v));
    yyjson_mut_val* out = yyjson_mut_rawncpy(doc, r->data, r->len);
    return out;
  }
  if (!v_is_ptr(v)) return yyjson_mut_null(doc);
  // dict / list / tuple 子类实例（带内建载荷，typing 轮阶段 4）：按载荷编码（CPython：json 把它们当作
  // 裸容器）。实例换成载荷后只存于本地——钉住它，载荷靠它保活
  PinGuard pins(vm, v);
  v = pyl_payload(vm, v, 0xFF);
  PinGuard pin(vm, v);  // v 跨下方各分支的重入（__json__/default/__str__ 钩子、递归）保活
  GCObject* o = v_ptr(v);
  yyjson_mut_val* out = nullptr;
  switch (o->tt) {
    case T_STR: {
      Str* s = (Str*)o;
      out = yyjson_mut_strncpy(doc, s->data, s->len);
      break;
    }
    case T_LIST: case T_TUPLE: {
      if (ctx.active.count(o))  // ② 循环引用（v0.11，CPython 语义替代静默 null）
        pyl_error(vm, EXC_VALUE, "Circular reference detected");
      if (o->tt == T_LIST) ctx.active.insert(o);
      out = yyjson_mut_arr(doc);
      // UAF 修复（2026-11-23）：list 的 items/size 不得缓存跨轮——递归内
      // __json__/default=/键 __str__ 是用户代码，对同一 list append 触发
      // realloc 即释放旧 items（确定性 UAF，无需 GC）。tuple 内联柔性数组
      // 不可变，直读安全。（与下方 T_DICT 分支每轮重读 entries 同型）
      if (o->tt == T_LIST) {
        for (uint32_t k = 0; k < ((List*)o)->size; k++) {
          KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：一个元素一轮
          Value e = ((List*)o)->items[k];
          yyjson_mut_arr_add_val(out, json_to_yy(vm, doc, e, depth + 1, ctx));
        }
      } else {
        Tuple* tp = (Tuple*)o;
        for (uint32_t k = 0; k < tp->len; k++) {
          KeepRelease kr(vm);  // 保活表释放点：一个元素一轮
          yyjson_mut_arr_add_val(out, json_to_yy(vm, doc, tp->items[k], depth + 1, ctx));
        }
      }
      if (o->tt == T_LIST) ctx.active.erase(o);
      break;
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      if (ctx.active.count(o))  // ② 循环引用（同 list）
        pyl_error(vm, EXC_VALUE, "Circular reference detected");
      ctx.active.insert(o);
      out = yyjson_mut_obj(doc);
      if (!ctx.sort_keys) {
        for (uint32_t k = 0; k < d->esize; k++) {
          KeepRelease kr(vm);  // 保活表释放点：一个条目一轮
          Value kv0 = d->entries[k].k;  // 位级先拷贝：strvalue 重入（用户 __str__）可
          if (kv0 == VAL_UNDEF) continue;  // rehash/增删——重入后 entries 下标 k 不可信
          PinGuard kpin(vm, kv0);
          Str* ks = pyl_strvalue(vm, kv0);  // 键 str() 化（可重入脚本）
          yyjson_mut_val* kv = yyjson_mut_strncpy(doc, ks->data, ks->len);
          // 值经 dict_get 重取（键对象位级不变=同键，取现值位；键被重入删除 → 跳过
          // ——dict_get 重验+restart 同型，CPython 迭代中增删的宽松近似）
          Value cur;
          bool live = dict_get(vm, d, kv0, &cur);
          yyjson_mut_val* vv = live ? json_to_yy(vm, doc, cur, depth + 1, ctx) : nullptr;
          if (vv) yyjson_mut_obj_add(out, kv, vv);
        }
      } else {  // ③ sort_keys：键 str() 化后按字典序。
        // 2026-11-23 pin 审计·json 另案收口：k 位级先拷贝 + 原键钉到发码毕（重入可
        // 删键+GC——下标复读错位与键对象失根后 dict_get 判据悬垂两类窗）；值改发码
        // 时 dict_get 重取现值（键被删 → 跳过；与非 sort_keys 分支同口径，且值不再
        // 滞留 C++ vector 跨后续键 __str__ 重入——原实现两窗俱在）。
        // 2026-11-25 去句柄化：原键与键串的根进作用域（原 KV::spin / KV::kp 两个句柄
        // 与末尾逐个摘根退役）
        RootScope scope(vm);
        struct KV { Str* k; Value key; };
        std::vector<KV> kvs;
        kvs.reserve(d->elive);
        for (uint32_t k = 0; k < d->esize; k++) {
          KeepRelease kr(vm);  // 保活表释放点：一个条目一轮（键与键串已由 scope 显式挂根）
          Value kv0 = d->entries[k].k;  // 位级先拷贝（同上：重入后下标失效）
          if (kv0 == VAL_UNDEF) continue;
          if (v_is_ptr(kv0)) scope.keep(kv0);  // 原键先钉（重入可删键+GC）
          Str* ks = pyl_strvalue(vm, kv0);
          scope.keep(v_ptrv(ks));
          kvs.push_back({ks, kv0});
        }
        std::sort(kvs.begin(), kvs.end(), [](const KV& a, const KV& b) {
          uint32_t n = a.k->len < b.k->len ? a.k->len : b.k->len;
          int c = memcmp(a.k->data, b.k->data, n);
          return c != 0 ? c < 0 : a.k->len < b.k->len;
        });
        for (auto& e2 : kvs) {
          KeepRelease kr(vm);  // 保活表释放点：一个条目一轮
          Value cur;
          if (!dict_get(vm, d, e2.key, &cur)) continue;  // 键被重入删除 → 跳过
          yyjson_mut_val* key = yyjson_mut_strncpy(doc, e2.k->data, e2.k->len);
          yyjson_mut_val* vv = json_to_yy(vm, doc, cur, depth + 1, ctx);
          yyjson_mut_obj_add(out, key, vv);
        }
      }
      ctx.active.erase(o);
      break;
    }
    default: {  // 实例/set/bytes 等：① __json__ 实例协议（2026-11-22 借鉴轮 B：dataclass 零样板）
      // ② default 钩子或 TypeError（v0.11 对齐 CPython；原为实例 __str__ 降级字符串——170 同步）
      //（v 自身由函数入口的 PinGuard 保活——原两处"回写保活槽"是同值重写，等价空操作）
      RootScope scope(vm);
      if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Value hj = type_find_attr(vm, ((Instance*)v_ptr(v))->type, pyl_str_c(vm, "__json__"));
        if (hj != VAL_UNDEF) {
          Value r = pyl_call(vm, hj, &v, 1);
          if (r == v)
            pyl_error(vm, EXC_VALUE, "__json__() returned self (infinite recursion)");
          // 回调产物跨递归继续使用——真正需要根的就是这一种
          scope.keep(r);
          out = json_to_yy(vm, doc, r, depth + 1, ctx);
          break;
        }
      }
      if (ctx.has_default) {
        Value dv = pyl_call(vm, ctx.deflt, &v, 1);
        // 钩子产物不再过钩子（CPython 语义——防自返回死循环）；仍不可序列化则 TypeError
        ctx.has_default = false;
        out = json_to_yy(vm, doc, dv, depth + 1, ctx);
        ctx.has_default = true;
        break;
      }
      pyl_error(vm, EXC_TYPE, "Object of type %s is not JSON serializable",
                pyl_type_name(vm, v));
    }
  }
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
  PinGuard pdef(vm, VAL_NONE);  // 跨 default/__json__/__str__ 回调保活 ctx.deflt（第二轮审核 Crit-1）
  yyjson_write_flag wflg = 0;
  if (kw) {
    Value v;
    if (dict_get_str(vm, kw, pyl_str_c(vm, "default"), &v) && !v_is_none(v)) {
      if (!v_is_ptr(v) || (v_ptr(v)->tt != T_FUNCTION && v_ptr(v)->tt != T_NATIVE &&
                           v_ptr(v)->tt != T_TYPE))  // T_TYPE：str/int 等类型可构造调用
        pyl_error(vm, EXC_TYPE, "default must be callable");
      ctx.deflt = v;
      ctx.has_default = true;
      pdef.rebind(v);
    }
    if (dict_get_str(vm, kw, pyl_str_c(vm, "indent"), &v) && !v_is_none(v)) {
      int64_t n;
      if (!v_as_int64(vm, v, &n) || (n != 2 && n != 4))
        pyl_error(vm, EXC_VALUE, "indent must be None, 2 or 4 (yyjson flag form)");
      wflg |= n == 2 ? YYJSON_WRITE_PRETTY_TWO_SPACES : YYJSON_WRITE_PRETTY;
    }
    if (dict_get_str(vm, kw, pyl_str_c(vm, "ensure_ascii"), &v)) {
      // CPython 收 bool；此处宽松收 truthy——False/None 即关转义
      if (!v_truthy_raw(v)) wflg &= ~yyjson_write_flag(YYJSON_WRITE_ESCAPE_UNICODE);
      else wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
    } else {
      wflg |= YYJSON_WRITE_ESCAPE_UNICODE;  // 默认 True（既有 UTF-16 转义口径）
    }
    if (dict_get_str(vm, kw, pyl_str_c(vm, "sort_keys"), &v) && v_truthy_raw(v))
      ctx.sort_keys = true;
  } else {
    wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
  }
  yyjson_alc alc = yy_alc_of(vm);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(&alc);
  if (!doc) pyl_error(vm, EXC_MEMORY, "json: out of memory");
  // 实参 ARG(0) 在协程栈上本就是根——无需再 pin（2026-11-25）
  // longjmp 清理（2026-11-23 + High-10）：json_to_yy 与 pyl_str_raw 均可能抛错，
  // 落点统一释放未释放的 doc / txt 并清空 ctx.seen（防止 std::vector 堆内存泄漏）
  jmp_buf dp_jb;
  jmp_buf* volatile dp_saved = vm.recover;
  Coroutine* volatile dp_co = vm.co;
  CallInfo* volatile dp_ci = vm.co->ci;
  uint32_t volatile dp_top = vm.co->stack_top;
  uint32_t volatile dp_hc = vm.host_calls;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  yyjson_mut_doc* volatile dp_doc = doc;
  char* volatile dp_txt = nullptr;
  if (setjmp(dp_jb)) {
    pyl_land_recover(vm, &dp_jb, dp_saved, dp_co, dp_ci, dp_top, dp_hc, pause_d0);
    if (dp_doc) yyjson_mut_doc_free(dp_doc);
    if (dp_txt) alc.free(alc.ctx, dp_txt);
    std::unordered_set<GCObject*>().swap(ctx.active);
    pyl_throw(vm, vm.err);
  }
  vm.recover = &dp_jb;
  yyjson_mut_val* root = json_to_yy(vm, doc, ARG(0), 0, ctx);
  if (!root) pyl_error(vm, EXC_MEMORY, "json: out of memory");
  yyjson_mut_doc_set_root(doc, root);
  size_t len = 0;
  char* txt = yyjson_mut_write_opts(doc, wflg, &alc, &len, nullptr);
  dp_doc = nullptr;
  yyjson_mut_doc_free(doc);
  if (!txt)
    pyl_error(vm, EXC_MEMORY, "json: dumps failed (out of memory)");
  dp_txt = txt;
  if (len > 0x7FFFFFFFu)
    pyl_error(vm, EXC_MEMORY, "json: output too large");
  Str* out = pyl_str_raw(vm, txt, (uint32_t)len);
  vm.recover = dp_saved;
  dp_txt = nullptr;
  alc.free(alc.ctx, txt);
  return v_ptrv(out);
}

static Value js_loads(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* s = nullptr;  // R12：规范 §8 创建即 nullptr
  if (v_is_memview(ARG(0)))
    pyl_error(vm, EXC_TYPE, "the JSON object must be str, bytes or bytearray, not memoryview");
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
  // doc 零拷贝引用 s->data。s 到 doc 释放前无需 pin：其间只有 yyjson_read_opts 与
  // json_from_yy（纯解码，不跑用户代码）——没有 GC 点（2026-11-25 起的判据）
  // longjmp 清理（2026-11-23，serial.cpp:500-511 范式移植）：json_from_yy 内
  // noreturn pyl_error（深度/非法数/非法值）会跳过 yyjson_doc_free → doc 泄漏
  jmp_buf ld_jb;
  jmp_buf* volatile ld_saved = vm.recover;
  Coroutine* volatile ld_co = vm.co;
  CallInfo* volatile ld_ci = vm.co->ci;
  uint32_t volatile ld_top = vm.co->stack_top;
  uint32_t volatile ld_hc = vm.host_calls;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(ld_jb)) {
    pyl_land_recover(vm, &ld_jb, ld_saved, ld_co, ld_ci, ld_top, ld_hc, pause_d0);
    yyjson_doc_free(doc);
    pyl_throw(vm, vm.err);
  }
  vm.recover = &ld_jb;
  Value r = json_from_yy(vm, yyjson_doc_get_root(doc), 0);
  vm.recover = ld_saved;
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
  Dict* d = pyl_new_dict(vm);
  dict_set_str(vm, d, pyl_str_c(vm, "objects_bytes"), pyl_int(vm, (int64_t)vm.gc.total_bytes));
  uint32_t cnt = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) cnt++;
  dict_set_str(vm, d, pyl_str_c(vm, "objects"), pyl_int(vm, cnt));
  dict_set_str(vm, d, pyl_str_c(vm, "phase"),  // 增量状态机（v0.10）：0=空闲
           pyl_int(vm, vm.gc.phase));
  dict_set_str(vm, d, pyl_str_c(vm, "gray"), pyl_int(vm, vm.gc.gray_n));
  dict_set_str(vm, d, pyl_str_c(vm, "keep"), pyl_int(vm, vm.keep_n));  // 保活表当前项数（2026-11-25）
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
  Dict* d = pyl_new_dict(vm);
  struct { const char* k; int v; } F[] = {
      {"year", t->tm_year + 1900}, {"month", t->tm_mon + 1},  {"day", t->tm_mday},
      {"hour", t->tm_hour},         {"minute", t->tm_min},     {"second", t->tm_sec},
      {"wday", (t->tm_wday + 6) % 7},  // Monday=0
  };
  for (auto& f : F) dict_set_str(vm, d, pyl_str_c(vm, f.k), pyl_int(vm, f.v));
  return v_ptrv(d);
}
// 线程安全的时间拆分（2026-11-26，中低危清单）：localtime/gmtime 返回进程级静态缓冲，threads 模块下
// 各线程并发调用会互踩；Windows 的 _s 版本出错时把 tm 清零并返回非零，POSIX 的 _r 版本出错返回空
static bool tm_split(time_t tt, bool local, struct tm* out) {
#ifdef _WIN32
  return local ? localtime_s(out, &tt) == 0 : gmtime_s(out, &tt) == 0;
#else
  return local ? localtime_r(&tt, out) != nullptr : gmtime_r(&tt, out) != nullptr;
#endif
}
static Value tm_localtime(VM& vm, uint32_t args_base, int nargs, Dict*) {
  // 无参 = 当前时间（CPython 同；2026-11-26，审核报告高危 27：原先不查个数，无参时读到残留值）
  time_t tt = time(nullptr);
  if (nargs >= 1) {
    int64_t ts;
    if (!v_as_int64(vm, ARG(0), &ts)) pyl_error(vm, EXC_TYPE, "localtime expects int");
    tt = (time_t)ts;
  }
  struct tm tmbuf;
  if (!tm_split(tt, true, &tmbuf)) pyl_error(vm, EXC_VALUE, "timestamp out of range");
  return tm_dict(vm, &tmbuf);
}
static Value tm_gmtime(VM& vm, uint32_t args_base, int nargs, Dict*) {
  // 无参 = 当前时间（CPython 同；2026-11-26，审核报告高危 27：原先不查个数，无参时读到残留值）
  time_t tt = time(nullptr);
  if (nargs >= 1) {
    int64_t ts;
    if (!v_as_int64(vm, ARG(0), &ts)) pyl_error(vm, EXC_TYPE, "gmtime expects int");
    tt = (time_t)ts;
  }
  struct tm tmbuf;
  if (!tm_split(tt, false, &tmbuf)) pyl_error(vm, EXC_VALUE, "timestamp out of range");
  return tm_dict(vm, &tmbuf);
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
    // E2（2026-11-28 互操作规范审计轮）：与脚本侧 ntpath/posixpath 的 _check_str
    // 同文（CPython genericpath "func() argument must be str, not X" 形）——原先
    // "join expects str" 与同命名空间 relpath()/normcase() 的文案两制并存，
    // 报哪种取决于函数落在哪层。os.path 只收 str 为既有裁定（不虚标 bytes/PathLike）
    pyl_error(vm, EXC_TYPE, "%s() argument must be str, not %s", who,
              pyl_type_name(vm, ARG(i)));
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
  if (ec) pyl_os_error(vm, ec_errno(ec));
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
  if (!fs::is_directory(fp, ec)) pyl_os_error(vm, ec ? ec_errno(ec) : ENOTDIR, dirarg);
  Rooted<List*> l(vm, pyl_new_list(vm));
  std::vector<std::string> names;  // 目录句柄存活期间不产生 GC 对象 → 先收集再入表
  for (fs::directory_iterator it(fp, ec), end; !ec && it != end; it.increment(ec)) {  // nokeep: 只做路径转码并建串，建出的串随即入列表
#ifdef _WIN32
    names.push_back(wide_result_u8(it->path().filename().wstring()));
#else
    names.push_back(narrow_result_u8(it->path().filename().string()));
#endif
  }
  if (ec) pyl_os_error(vm, ec_errno(ec), dirarg);
  std::sort(names.begin(), names.end());  // 平台序不稳定 → 排序保证可测
  for (auto& n : names) list_push(vm, l, v_ptrv(pyl_str_new(vm, n.data(), (uint32_t)n.size(), false)));
  return v_ptrv(l);
}
static Value os_mkdir(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* pdir = arg_str(vm, args_base, 0, "mkdir");
  std::error_code ec;
#ifdef _WIN32
  if (!fs::create_directory(fs::path(path_wide(pdir)), ec) || ec)
#else
  if (!fs::create_directory(fs::path(path_narrow(pdir)), ec) || ec)
#endif
    pyl_os_error(vm, ec ? ec_errno(ec) : EEXIST, pdir);  // 返回 false 且 ec 空 = 已存在 → EEXIST（CPython 同）
  return VAL_NONE;
}
static Value os_rmdir(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* pdir = arg_str(vm, args_base, 0, "rmdir");
  std::error_code ec;
#ifdef _WIN32
  if (!fs::remove(fs::path(path_wide(pdir)), ec) || ec)
#else
  if (!fs::remove(fs::path(path_narrow(pdir)), ec) || ec)
#endif
    pyl_os_error(vm, ec ? ec_errno(ec) : ENOENT, pdir);  // false 且 ec 空 = 不存在 → ENOENT（CPython FileNotFoundError 同）
  return VAL_NONE;
}
static Value os_rename(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA2();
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
  if (ec) pyl_os_error(vm, ec_errno(ec), arg_str(vm, args_base, 0, "rename"));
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

// ---- os.path 热路径小函数（join/basename/dirname/splitext/abspath）：保留原生 ----
// 2026-11-26 os 模块外置轮实测：脚本版 join 7.2µs / basename 5.5µs（原生 0.41 / 0.15）——逐字符
// 循环与切片在 VM 里贵（切片 0.31µs/次）。这五个是 pathlib 等处的高频小函数，留原生并按 CPython
// 语义（反斜杠输出）；normcase/isabs/split/splitroot/normpath/relpath 等冷函数在 stdlib/ntpath.pyl。

// os.path.join：按 CPython ntpath.join / posixpath.join 语义（2026-11-26 中低危清单修正；同日 os 模块外置轮：
// 2026-11-26（中低危清单）：此前"不做根路径重置 + 去尾斜杠"——join("/", "a") 得 'a'、
// join("C:/x", "D:/y") 得 'C:/x/D:/y'、join("a", "b/") 丢掉尾斜杠
#ifdef _WIN32
// 路径段切分，同 ntpath.splitroot（/ 与 \ 都当分隔符）：drv = 盘符（任意单字符 + 冒号）或 UNC /
// 设备头（两个分隔符开头；主机名或共享名后面没有分隔符时整体是盘符）；root = 至多一个分隔符
static void osp_splitroot_win(const char* p, uint32_t n, std::string& drv, std::string& root,
                              std::string& tail) {
  auto issep = [](char c) { return c == '/' || c == '\\'; };
  drv.clear();
  root.clear();
  tail.clear();
  if (n >= 1 && issep(p[0])) {
    if (n >= 2 && issep(p[1])) {
      int index = -1, index2 = -1;  // 主机名后的分隔符 / 共享名后的分隔符
      for (uint32_t i = 2; i < n && index < 0; i++)
        if (issep(p[i])) index = (int)i;
      for (uint32_t i = (uint32_t)(index + 1); index >= 0 && i < n && index2 < 0; i++)
        if (issep(p[i])) index2 = (int)i;
      if (index < 0 || index2 < 0) {  // "//"、"//host"、"//host/share"：整体是盘符
        drv.assign(p, n);
        return;
      }
      drv.assign(p, (size_t)index2);
      root.assign(p + index2, 1);
      tail.assign(p + index2 + 1, n - (size_t)index2 - 1);
      return;
    }
    root.assign(p, 1);  // 有根、无盘符
    tail.assign(p + 1, n - 1);
    return;
  }
  if (n >= 2 && p[1] == ':') {
    drv.assign(p, 2);
    if (n >= 3 && issep(p[2])) {
      root.assign(p + 2, 1);
      tail.assign(p + 3, n - 3);
    } else {
      tail.assign(p + 2, n - 2);
    }
    return;
  }
  tail.assign(p, n);
}
#endif
static Value osp_join(VM& vm, uint32_t args_base, int nargs, Dict*) {
  NA1();
#ifdef _WIN32
  std::string drv, root, body;
  auto same_drive = [](const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t q = 0; q < a.size(); q++)
      if (tolower((unsigned char)a[q]) != tolower((unsigned char)b[q])) return false;
    return true;
  };
  for (int i = 0; i < nargs; i++) {
    Str* part = arg_str(vm, args_base, i, "join");
    std::string pd, pr, pt;
    osp_splitroot_win(part->data, part->len, pd, pr, pt);
    if (i == 0) {
      drv = pd;
      root = pr;
      body = pt;
      continue;
    }
    if (!pr.empty()) {  // 绝对路径（有根）：根与余部换掉；带盘符或原本无盘符时连盘符一起换
      if (!pd.empty() || drv.empty()) drv = pd;
      root = pr;
      body = pt;
      continue;
    } else if (!pd.empty() && pd != drv) {  // 相对路径但带盘符
      if (!same_drive(pd, drv)) {            // 另一个盘：整段换掉
        drv = pd;
        root = pr;
        body = pt;
        continue;
      }
      drv = pd;  // 同一个盘、大小写不同：以本段为准
    }
    if (!body.empty() && body.back() != '\\' && body.back() != '/') body += '\\';
    body += pt;
  }
  std::string out = drv;  // 余部非空、无根、盘符不以冒号或分隔符结尾（UNC 头）→ 中间补一个分隔符
  if (!body.empty() && root.empty() && !drv.empty() && drv.back() != ':' && drv.back() != '/' &&
      drv.back() != '\\')
    out += '\\';  // CPython ntpath.join：分隔符为反斜杠（2026-11-26 起；原为 '/'）
  out += root;
  out += body;
#else
  std::string body;
  for (int i = 0; i < nargs; i++) {
    Str* part = arg_str(vm, args_base, i, "join");
    std::string piece;
    piece.assign(part->data, part->len);
    if (i == 0) {
      body = piece;
      continue;
    }
    if (!piece.empty() && piece[0] == '/') body = piece;  // 绝对路径：整段换掉
    else if (body.empty() || body.back() == '/') body += piece;
    else body += "/" + piece;
  }
  std::string out = body;
#endif
  return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
#ifdef _WIN32
#define OSP_SEPS "/\\"
#else
#define OSP_SEPS "/"
#endif
static inline bool osp_issep(char c) {
#ifdef _WIN32
  return c == '/' || c == '\\';
#else
  return c == '/';
#endif
}
// basename/dirname 按 CPython ntpath.split / posixpath.split：先切出盘符·根（prefix），
// 只在余部（tail）里找末分隔符；dirname = prefix + 余部头去尾分隔符（根保留——
// dirname("C:/a") 得 "C:/"、dirname("/") 得 "/"）。2026-11-26 改（原整串扫描：根与
// 盘符相对路径算错——basename("a:b") 曾得 "a:b"、dirname("/") 曾得 ""）
static void osp_tail(Str* p, std::string& prefix, std::string& tail) {
#ifdef _WIN32
  std::string drv, root;
  osp_splitroot_win(p->data, p->len, drv, root, tail);
  prefix = drv + root;
#else
  tail.clear();
  if (p->len && p->data[0] == '/') {
    prefix = "/";
    tail.assign(p->data + 1, p->len - 1);
  } else {
    prefix.clear();
    tail.assign(p->data, p->len);
  }
#endif
}
static Value osp_basename(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::string prefix, tail;
  osp_tail(arg_str(vm, args_base, 0, "basename"), prefix, tail);
  size_t i = tail.find_last_of(OSP_SEPS);
  std::string out = i == std::string::npos ? tail : tail.substr(i + 1);
  return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
static Value osp_dirname(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::string prefix, tail;
  osp_tail(arg_str(vm, args_base, 0, "dirname"), prefix, tail);
  size_t i = tail.find_last_of(OSP_SEPS);
  std::string head = i == std::string::npos ? std::string() : tail.substr(0, i);
  while (!head.empty() && osp_issep(head.back())) head.pop_back();
  std::string out = prefix + head;
  return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
static Value osp_splitext(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* p = arg_str(vm, args_base, 0, "splitext");
  // 文件名内最后一个 '.'；名首到点之间若全是点（".bashrc"、".."）不算扩展名
  //（CPython genericpath._splitext；2026-11-26 改——原只排除"点紧跟分隔符"，"..") 曾切成 (".", ".")）
  size_t sep = p->len;
  while (sep > 0 && !osp_issep(p->data[sep - 1])) sep--;
  size_t dot = p->len;
  while (dot > sep && p->data[dot - 1] != '.') dot--;
  bool has_ext = false;  // 点之前（文件名内）有非点字符才算扩展名
  for (size_t i = sep; dot > sep && i < dot - 1; i++)
    if (p->data[i] != '.') {
      has_ext = true;
      break;
    }
  Value items[2];
  if (!has_ext) {
    items[0] = v_ptrv(p);
    items[1] = v_ptrv(pyl_str_c(vm, ""));
  } else {
    items[0] = v_ptrv(pyl_str_new(vm, p->data, (uint32_t)(dot - 1), false));
    items[1] = v_ptrv(pyl_str_new(vm, p->data + dot - 1, p->len - (uint32_t)(dot - 1), false));
  }
  return v_ptrv(pyl_new_tuple(vm, items, 2));
}

// v0.12：绝对化 + 词法规范化（CPython abspath ≈ normpath(join(cwd, p))）
// 2026-11-26 对齐 CPython：空串 → 当前目录；去尾分隔符（根 "D:\" / "/" / UNC 头保留——
// abspath("x/") 得 "...\x"，原样保留 lexically_normal 的尾斜杠）
static Value osp_abspath(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
  Str* in = arg_str(vm, args_base, 0, "abspath");
  fs::path p = fs::absolute(osp_path(in->len ? in : pyl_str_c(vm, ".")), ec).lexically_normal();
#ifdef _WIN32
  std::string s = wide_result_u8(p.wstring());
  // CPython ntpath.abspath 输出反斜杠：lexically_normal 产出的 '/' 统一改写（2026-11-26）
  for (auto& ch : s)
    if (ch == '/') ch = '\\';
  // 去尾分隔符到根为止（CPython：abspath("x/") 得 "...\\x"；根 "D:\\"、"\\"、
  // UNC 头 "\\\\host\\share\\" 保留）。rootlen = 根长度
  size_t rootlen = 0;
  if (s.size() >= 2 && s[1] == ':') rootlen = (s.size() >= 3 && s[2] == '\\') ? 3 : 2;
  else if (s.size() >= 2 && s[0] == '\\' && s[1] == '\\') {
    rootlen = 2;
    int n = 0;
    for (size_t k = 2; k < s.size() && n < 2; k++)
      if (s[k] == '\\') {
        n++;
        rootlen = k + 1;
      }
  } else if (!s.empty() && s[0] == '\\')
    rootlen = 1;
  while (s.size() > rootlen && s.back() == '\\') s.pop_back();
#else
  std::string s = narrow_result_u8(p.string());
  while (s.size() > 1 && s.back() == '/') s.pop_back();
#endif
  return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}

static Value osp_getsize(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  std::error_code ec;
  uintmax_t sz = fs::file_size(osp_path(arg_str(vm, args_base, 0, "getsize")), ec);
  if (ec) pyl_os_error(vm, ec_errno(ec), arg_str(vm, args_base, 0, "getsize"));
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

// environ：进程启动时快照 dict（变更不回写进程环境——CPython 需 putenv 同步，本仓
// 不提供写路径；os.getenv 取实时值仍可读）
static Dict* make_environ(VM& vm) {
  Dict* d = pyl_new_dict(vm);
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
        char* vb = pyl_wide_to_u8(eq + 1, (uint32_t)wcslen(eq + 1));
        Str* v = pyl_str_new(vm, vb ? vb : "", vb ? (uint32_t)strlen(vb) : 0, false);
        free(vb);
        vb = nullptr;  // R12：规范 §8 释放后置空
        dict_set_str(vm, d, k, v_ptrv(v));
      }
    }
    FreeEnvironmentStringsW(env);
  }
#else
  // POSIX：值按 preferred 编码边界转码（UTF-8 locale 直通；键惯例 ASCII 保留原样）。
  // environ 取全局符号（<unistd.h> 声明）——原先在命名空间内另写 extern，声明出的是
  // pyl::environ，g++ 链接期未定义（2026-11-26 实测）
  for (char** e = ::environ; e && *e; e++) {
    char* eq = strchr(*e, '=');
    if (eq && eq != *e) {
      Str* k = pyl_str_new(vm, *e, (uint32_t)(eq - *e), false);
      const char* rv = eq + 1;
      size_t rn = strlen(rv);
      char* rb = pyl_boundary_is_utf8() ? nullptr : pyl_boundary_to_u8(rv, rn);
      const char* fv = rb ? rb : rv;
      Str* v = pyl_str_new(vm, fv, (uint32_t)(rb ? strlen(rb) : rn), false);
      free(rb);
      rb = nullptr;  // R12：规范 §8 释放后置空
      dict_set_str(vm, d, k, v_ptrv(v));
    }
  }
#endif
  return d;
}

// walk_rows：纯 C++ 递归物化（目录句柄存活期间不产 GC 对象——listdir 纪律）；
// 符号链接目录列出但不递归（CPython followlinks=False 口径）
struct WalkRow { std::string root; std::vector<std::string> dirs, files; };
static void walk_rows(const fs::path& dir, std::vector<WalkRow>& rows) {
  std::vector<std::string> files, dirs, descend;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {  // nokeep: 纯 C++ 目录遍历，不产 GC 对象（wide_result_u8 只转码）
    std::error_code e2;
#ifdef _WIN32
    std::wstring wname = it->path().filename().wstring();
    std::string name = wide_result_u8(wname);
#else
    std::string name = narrow_result_u8(it->path().filename().string());
#endif
    if (it->is_symlink(e2)) {
      // 链接：指向目录的进 dirs 且不递归（followlinks=False）；指向文件的进 files（CPython 同。
      // 2026-11-26，中低危清单：此前任何链接都进 dirs）
      if (it->is_directory(e2)) dirs.push_back(name);
      else files.push_back(name);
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
  // nokeep: 纯 C++ 目录遍历，不产 GC 对象（见函数头注）
  for (auto& s : descend) walk_rows(dir / fs::path(u8s_to_wide(s)), rows);
#else
  // nokeep: 同上
  for (auto& s : descend) walk_rows(dir / fs::path(u8s_to_narrow(s)), rows);
#endif
}
// os.walk(top)：自顶向下 (root, dirs, files) 元组列表；访问失败子树跳过（onerror=None）
static Value os_walk(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  NA1();
  Str* toparg = arg_str(vm, args_base, 0, "walk");
  fs::path top = osp_path(toparg);
  std::error_code dec;
  if (!fs::is_directory(top, dec))  // ec 重载（审核报告高危 29）
    pyl_os_error(vm, dec ? ec_errno(dec) : ENOTDIR, toparg);
  std::vector<WalkRow> rows;
  walk_rows(top, rows);
  List* out = pyl_new_list(vm);
  for (auto& r : rows) {
    List* dl = pyl_new_list(vm);
    List* fl = pyl_new_list(vm);
    for (auto& d : r.dirs) list_push(vm, dl, v_ptrv(pyl_str_new(vm, d.data(), (uint32_t)d.size(), false)));
    for (auto& f : r.files) list_push(vm, fl, v_ptrv(pyl_str_new(vm, f.data(), (uint32_t)f.size(), false)));
    Value items[3] = {v_ptrv(pyl_str_new(vm, r.root.data(), (uint32_t)r.root.size(), false)),
                      v_ptrv(dl), v_ptrv(fl)};
    list_push(vm, out, v_ptrv(pyl_new_tuple(vm, items, 3)));  // ctor 窗会收走 fresh 根路径串
  }
  return v_ptrv(out);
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

Value n_reduce(VM& vm, uint32_t args_base, int nargs, Dict* kw);  // runtime.cpp：挂 _functools.reduce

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

  // 模块名 _random（单下划线=原生内核：xorshift64* 的 9 个热小函数）；import random 走
  // stdlib/random.pyl 前端（原样转出 + CPython random.py 的 Random 类/choices/分布函数）
  Module* random = new_module(vm, "_random");
  mod_fn(vm, random, "random", rd_random);
  mod_fn(vm, random, "randint", rd_randint);
  mod_fn(vm, random, "seed", rd_seed);
  mod_fn(vm, random, "choice", rd_choice);
  mod_fn(vm, random, "shuffle", rd_shuffle);
  mod_fn(vm, random, "randrange", rd_randrange);      // v0.12 补全
  mod_fn(vm, random, "uniform", rd_uniform);
  mod_fn(vm, random, "sample", rd_sample);
  mod_fn(vm, random, "getrandbits", rd_getrandbits);
  mod_fn(vm, random, "randbytes", rd_randbytes);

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
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "path"), v_ptrv(path));
  }
  {  // NTH 存量案：argv 裸表跨键首现分配窗
    List* av = pyl_new_list(vm);
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "argv"), v_ptrv(av));
  }
  {  // v0.12：sys.stdout / sys.stderr——std 标记 File（fp 恒空，实流运行时解析
     // vm.out/vm.errout——suite 捕获重定向兼容；禁 close，print(file=)/write 可用）
    File* so = pyl_new_file(vm, nullptr, true, false, nullptr, nullptr,
                            pyl_str_c(vm, "stdout"), pyl_str_c(vm, "w"));
    so->std = 1;
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "stdout"), v_ptrv(so));
    File* se = pyl_new_file(vm, nullptr, true, false, nullptr, nullptr,
                            pyl_str_c(vm, "stderr"), pyl_str_c(vm, "w"));
    se->std = 2;
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "stderr"), v_ptrv(se));
  }
  {  // v0.12：sys.stdin——std=3（file_stream 解析 vm.in，null=真 stdin；可 readline/read）
    File* si = pyl_new_file(vm, nullptr, false, false, nullptr, nullptr,
                            pyl_str_c(vm, "stdin"), pyl_str_c(vm, "r"));
    si->std = 3;
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "stdin"), v_ptrv(si));
  }
  // v0.12：sys 属性面（CPython 对齐）——modules 活字典 / version 串 / version_info
  // 元组（3.15.2=语言兼容级别；2026-11-27 typing 轮裁定改报 3.15.2，对齐 typing 移植基准，
  // 推翻 2026-11-24 的 3.12.16）/
  // platform（win32=CPython Windows 同值）/ maxsize（int64 上限，CPython 64 位同值）/
  // byteorder / executable（解释器自身路径）
  dict_set_str(vm, sys->globals, pyl_str_c(vm, "modules"), v_ptrv(vm.modules));
  {  // NTH 存量案：值串裸跨 "version" 键首现分配窗
    Str* vs = pyl_str_c(vm, "3.15.2 (PyOnLua v" PYLUA_VERSION ")");
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "version"), v_ptrv(vs));
  }
  {
    Str* fin = pyl_str_c(vm, "final");
    Value vi5[5] = { pyl_int(vm, 3), pyl_int(vm, 15), pyl_int(vm, 2),
                     v_ptrv(fin), pyl_int(vm, 0) };
    Tuple* vi = pyl_new_tuple(vm, vi5, 5);
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "version_info"), v_ptrv(vi));
  }
  {  // sys.pylua_version_info——项目自身版本三元组（PyPy sys.pypy_version_info 同型）。
     // version_info 报 3.15.2=语言兼容级别（2026-11-27 裁定，推翻 2026-11-24 的 3.12.16；
     // 库代码 >= (3,x) 门控按 py3 通过）；此处从 PYLUA_VERSION 宏运行期解析保单一来源
    int vmaj = 0, vmin = 0, vpat = 0;
    std::sscanf(PYLUA_VERSION, "%d.%d.%d", &vmaj, &vmin, &vpat);
    Value pv3[3] = { pyl_int(vm, vmaj), pyl_int(vm, vmin), pyl_int(vm, vpat) };
    Tuple* pv = pyl_new_tuple(vm, pv3, 3);
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "pylua_version_info"), v_ptrv(pv));
  }
#ifdef _WIN32
  dict_set_str(vm, sys->globals, pyl_str_c(vm, "platform"), v_ptrv(pyl_str_c(vm, "win32")));
#else
  dict_set_str(vm, sys->globals, pyl_str_c(vm, "platform"), v_ptrv(pyl_str_c(vm, "linux")));
#endif
  // maxsize 超 int48 走堆 Int64（pyl_int 分配）——到入表之间只有分配，不是 GC 点
  dict_set_str(vm, sys->globals, pyl_str_c(vm, "maxsize"),
               pyl_int(vm, (int64_t)9223372036854775807LL));
  {
    uint16_t bo = 1;
    bool little = *(const uint8_t*)&bo == 1;  // 运行期检测（跨平台不硬编）
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "byteorder"),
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
      dict_set_str(vm, sys->globals, pyl_str_c(vm, "executable"), v_ptrv(ex));
    } else {
      dict_set_str(vm, sys->globals, pyl_str_c(vm, "executable"),
               v_ptrv(pyl_str_c(vm, "pylua")));
    }
  }
  mod_fn(vm, sys, "getsizeof", sy_getsizeof);          // v0.12
  mod_fn(vm, sys, "getdefaultencoding", sy_getdefaultencoding);  // v0.12
  mod_fn(vm, sys, "_init_venv", sys_init_venv);        // v0.12：venv 消费端
  mod_fn(vm, sys, "_getframemodulename", sy_getframemodulename);  // typing 轮 3d-4（typing._caller 用）
  {
    // v0.12：prefix 三属性（无 venv 时 = exe 目录，CPython 安装目录近似）+ 自动探测
    std::string exe_dir = current_exe_dir();  // v0.14：抽出共用（sys.path Win 第三槽同源）
    Str* dir_s = pyl_str_new(vm, exe_dir.data(), (uint32_t)exe_dir.size(), false);
    // dir_s 只在下面三条 dict_set_str 里使用——其间只有分配，无需挂根（2026-11-25）
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "prefix"), v_ptrv(dir_s));
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "base_prefix"), v_ptrv(dir_s));
    dict_set_str(vm, sys->globals, pyl_str_c(vm, "exec_prefix"), v_ptrv(dir_s));
    const char* venv_env = getenv("PYLUAVENV");  // 显式指定 → 否则 exe 目录 pyvenv.cfg
    if (venv_env && *venv_env)
      init_venv_impl(vm, venv_env);
    else
      init_venv_impl(vm, exe_dir.c_str());  // 无 cfg 时 impl 内部静默返回
  }

  // 模块名 _os（单下划线=原生内核：系统调用 + 平台常量 + os.stat 底座）；import os 走
  // stdlib/os.pyl 前端（转出内核 + os.path = ntpath/posixpath）。prelude 期直接 import _os
  Module* os = new_module(vm, "_os");
  mod_fn(vm, os, "getenv", os_getenv);
  {  // 字符串常量（v0.4 修正：原为 0 参函数）
    Value sep = os_sep(vm, 0, 0, nullptr);
    dict_set_str(vm, os->globals, pyl_str_c(vm, "sep"), sep);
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
  mod_fn(vm, os, "_os_stat", os_raw_stat);   // v0.12 底座（os.stat 形状层在 prelude）；E3（2026-11-28）：单下划线私有名——dunder 形态会泄漏进公共面被误当协议
  mod_fn(vm, os, "utime", os_utime);       // v0.12
  {  // v0.12：SEEK 常量（io 模块同款；f.seek whence 值）
    dict_set_str(vm, os->globals, pyl_str_c(vm, "SEEK_SET"), pyl_int(vm, 0));
    dict_set_str(vm, os->globals, pyl_str_c(vm, "SEEK_CUR"), pyl_int(vm, 1));
    dict_set_str(vm, os->globals, pyl_str_c(vm, "SEEK_END"), pyl_int(vm, 2));
  }
  dict_set_str(vm, os->globals, pyl_str_c(vm, "environ"), v_ptrv(make_environ(vm)));
#ifdef _WIN32
  dict_set_str(vm, os->globals, pyl_str_c(vm, "name"), v_ptrv(pyl_str_new(vm, "nt", 2, true)));
  dict_set_str(vm, os->globals, pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ";", 1, true)));
#else
  dict_set_str(vm, os->globals, pyl_str_c(vm, "name"), v_ptrv(pyl_str_new(vm, "posix", 5, true)));
  dict_set_str(vm, os->globals, pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ":", 1, true)));
#endif
  dict_set_str(vm, os->globals, pyl_str_c(vm, "curdir"), v_ptrv(pyl_str_new(vm, ".", 1, true)));
  dict_set_str(vm, os->globals, pyl_str_c(vm, "pardir"), v_ptrv(pyl_str_new(vm, "..", 2, true)));
  {  // os.path：Module 子对象（挂 os 模块 globals）
    Module* osp = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
    // 不经 new_module（不进 modules 注册）：挂进 os->globals 之前只有分配（mod_fn 登记
    // 全是不重入的构造）——不是 GC 点，无需挂根（2026-11-25 起）；字段先清（gc_alloc 不清零）
    osp->name = nullptr;
    osp->globals = nullptr;
    osp->name = pyl_str_c(vm, "_os.path");
    osp->globals = pyl_new_dict(vm);
    dict_set_str(vm, osp->globals, pyl_str_c(vm, "__name__"), v_ptrv(osp->name));
    // 热小函数（join/basename/dirname/splitext/abspath）与访问文件系统的谓词都在此；
    // normcase/isabs/split/splitroot/normpath/relpath 等冷函数在 stdlib/ntpath.pyl / posixpath.pyl
    mod_fn(vm, osp, "exists", osp_exists);
    mod_fn(vm, osp, "isfile", osp_isfile);
    mod_fn(vm, osp, "isdir", osp_isdir);
    mod_fn(vm, osp, "join", osp_join);
    mod_fn(vm, osp, "basename", osp_basename);
    mod_fn(vm, osp, "dirname", osp_dirname);
    mod_fn(vm, osp, "splitext", osp_splitext);
    mod_fn(vm, osp, "getsize", osp_getsize);
    mod_fn(vm, osp, "abspath", osp_abspath);
    dict_set_str(vm, os->globals, pyl_str_c(vm, "path"), v_ptrv(osp));
  }

  // datetime 模块已迁脚本库（prelude DATETIME_SRC，v0.10——D9 纯计算走语言库；
  // native 底座为 time.localtime/gmtime/mktime 三平台函数）

  Module* json = new_module(vm, "json");
  mod_fn(vm, json, "dumps", js_dumps);
  mod_fn(vm, json, "loads", js_loads);

  // subprocess 底座入 builtins（v0.11；prelude SUBPROCESS_SRC 经全局名消费，
  // 同 __net_* 口径——模块私有 native 以 __ 前缀挂 builtins）
  pyl_reg_native(vm, vm.builtins, "__sub_spawn", sub_spawn);

  {  // v0.11：serialize 迁 native（serialize.cpp；协议 v2 s 字节口径，错误消息同脚本版）
    Module* sm = new_module(vm, "serialize");
    mod_fn(vm, sm, "dumps", pyl_ser_dumps);
    mod_fn(vm, sm, "loads", pyl_ser_loads);
    mod_fn(vm, sm, "register", pyl_ser_register);   // v0.11：VM 级全局注册表
    mod_fn(vm, sm, "registry", pyl_ser_registry);   // 只读取表（threads 合成基底等）
  }

  {  // v0.13 台账轮：_locale native 底座——系统首选编码事实源（codec.cpp 进程级
     // 缓存）；脚本包 stdlib/locale.pyl 薄包装（LAZY 懒载，embed 经清单嵌入）
    Module* lm = new_module(vm, "_locale");
    mod_fn(vm, lm, "getpreferredencoding", loc_getpreferredencoding);
  }

  {  // _functools：原生 reduce（2026-11-26 急载→懒载轮；CPython 的 _functools C 模块同型分层——
     // functools.pyl 前端 `from _functools import reduce`。原实现是启动脚本模块装载完后向
     // 急载的 functools 模块注入，functools 转懒载后启动期模块表里没有它，故改挂独立原生模块）
    Module* ft = new_module(vm, "_functools");
    mod_fn(vm, ft, "reduce", n_reduce);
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
    // 模块名 _cProfile（单下划线=原生内核）；import cProfile 走 stdlib/cProfile.pyl 前端
    Module* pm = new_module(vm, "_cProfile");
    mod_fn(vm, pm, "enable", pf_enable);
    mod_fn(vm, pm, "disable", pf_disable);
    mod_fn(vm, pm, "reset", pf_reset);
    mod_fn(vm, pm, "counts", pf_counts);
  }

  // v0.13：zipfile 底座 natives——先于 prelude 脚本层（zipfile 模块经全局名消费）。
  // zlib 模块注册在 vm_bootstrap（rt_run_prelude 之后——error 类需 __create_class__，
  // 仿 re 模块时序）
  rt_register_zip(vm);
}

}  // namespace pyl


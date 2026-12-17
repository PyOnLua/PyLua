// stdlib.cpp — 标准库模块（native 实现）：math / time / random / sys / os / json / gc + v0.4：datetime / os.path（依赖平台时间/文件系统 API）。纯计算模块（itertools/functools/collections 等）走脚本库——prelude.cpp 内嵌源码。json 例外：效率优先裁定保留内置实现。各模块构造为 Module 对象并预填 vm.modules（import 命中缓存）。

#include "../pyl.h"
#include "../nat_args.h"
#include <cmath>
#include <ctime>
#include <string>
#include <vector>
#include <algorithm>
#include <mutex>
#include <system_error>
#include <unordered_set>
#include <unordered_map>
#include <filesystem>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <direct.h>
#include <sys/utime.h>
#include <sys/stat.h>
#else
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>
#include <sys/stat.h>
#include <fcntl.h>
#define MAX_PATH 4096     // 可执行文件路径缓冲上限（Win 侧由 windows.h 给出；g++ 下未定义即编译错）
#endif

namespace pyl {

// ---------------- 模块注册助手 ----
static Module* new_module(VM& vm, const char* name) {
  // 建并注册进 vm.modules 的统一入口（loadlib.cpp native_register_module 唯一实身）
  return (Module*)v_ptr(native_register_module(vm, name));
}
static void mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {
  pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}
static void mod_num(VM& vm, Module* m, const char* name, double v) {
  // 先界检后转换：inf/nan 直接 (int64_t) 是 UB（math.inf 常量会走到这里）
  bool as_int = v >= -9.2e18 && v <= 9.2e18 && v == (double)(int64_t)v;
  Value val = as_int ? pyl_int(vm, (int64_t)v) : v_dblv(v);
  dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, name), val);
}

// fs error_code → generic errno
static int ec_errno(const std::error_code& ec) {
  std::error_condition c = ec.default_error_condition();
  return (int)(c.category() == std::generic_category() ? c.value() : EIO);
}
#define NA1() do { if (nargs < 1) pyl_error(vm, EXC_TYPE, "missing argument"); } while (0)
// 两参函数的最少实参数
#define NA2() do { if (nargs < 2) pyl_error(vm, EXC_TYPE, "missing argument (need 2 arguments)"); } while (0)

// ---------------- math ----
static double argd(VM& vm, uint32_t args_base, int i) {
  double d;
  if (!v_as_double_chk(vm, vm.co->stack[args_base + i], &d))
    pyl_error(vm, EXC_TYPE, "must be real number, not %s", pyl_type_name(vm, vm.co->stack[args_base + i]));
  return d;
}

#define MATH1(NAME, EXPR)                                                    \
  static Value mm_##NAME(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {     \
    NA1();                                                                    \
    double x = argd(vm, args_base, 0);                                        \
    (void)x;                                                                  \
    return v_dblv(EXPR);                                                      \
  }
// 有限输入溢出到 inf → OverflowError（CPython math 同型）
#define MATH1_OVF(NAME, EXPR)                                                \
  static Value mm_##NAME(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {     \
    NA1();                                                                    \
    double x = argd(vm, args_base, 0);                                        \
    double y = EXPR;                                                          \
    if (std::isinf(y) && std::isfinite(x))                                    \
      pyl_error(vm, EXC_OVERFLOW, "math range error");                        \
    return v_dblv(y);                                                         \
  }
#define MATH1_DOM(NAME, EXPR, CHK, MSG)                                     \
  static Value mm_##NAME(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {     \
    NA1();                                                                    \
    double x = argd(vm, args_base, 0);                                        \
    if (CHK) pyl_error(vm, EXC_VALUE, MSG);                                   \
    return v_dblv(EXPR);                                                      \
  }
MATH1_DOM(sqrt, sqrt(x), x < 0, "math domain error")
MATH1(sin, sin(x))
MATH1(cos, cos(x))
MATH1(tan, tan(x))
MATH1_OVF(exp, exp(x))
MATH1_DOM(log2, log2(x), x <= 0, "math domain error")
MATH1_DOM(log10, log10(x), x <= 0, "math domain error")
// floor/ceil 返回 int。inf → OverflowError、nan → ValueError（CPython 同）；超 i64 域升 bigint
#define MATH1_INT(NAME, FN)                                                      \
  static Value mm_##NAME(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {                \
    NA1();                                                                       \
    double x = argd(vm, args_base, 0);                                           \
    if (x != x) pyl_error(vm, EXC_VALUE, "cannot convert float NaN to integer"); \
    if (x == HUGE_VAL || x == -HUGE_VAL) pyl_error(vm, EXC_OVERFLOW, "cannot convert float infinity to integer"); \
    double y = FN(x);                                                            \
    if (y >= -9223372036854775808.0 && y < 9223372036854775808.0)                \
      return pyl_int(vm, (int64_t)y);                                            \
    char buf[400];                                                               \
    snprintf(buf, sizeof buf, "%.0f", y);                                        \
    bool ok = false;                                                             \
    return bi_canonical(vm, bi_from_dec(vm, buf, (uint32_t)strlen(buf), &ok));   \
  }
MATH1_INT(floor, floor)
MATH1_INT(ceil, ceil)
MATH1(fabs, fabs(x))
MATH1_DOM(asin, asin(x), x < -1.0 || x > 1.0, "math domain error")
MATH1_DOM(acos, acos(x), x < -1.0 || x > 1.0, "math domain error")
MATH1(atan, atan(x))
static Value mm_atan2(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  return v_dblv(atan2(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_pow(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1);
  if (x == 0.0 && y < 0.0) pyl_error(vm, EXC_VALUE, "math domain error");
  if (x < 0.0 && std::floor(y) != y) pyl_error(vm, EXC_VALUE, "math domain error");
  return v_dblv(pow(x, y));  // CPython math.pow 恒返回 float
}
// ---- 2026-11-22 借鉴轮 B：gcd/lcm/isqrt/factorial/hypot ----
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
static Value mm_gcd(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  uint64_t r = 0;
  for (int i = 0; i < nargs; i++) {
    int64_t v;
    if (!v_as_int64(vm, ARG(i), &v)) pyl_error(vm, EXC_TYPE, "gcd expects integers");
    r = u64_gcd(r, i64_mag(v));
  }
  return int_u64_val(vm, r);
}
static Value mm_lcm(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
static Value mm_isqrt(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  int64_t v;
  if (!v_as_int64(vm, ARG(0), &v)) pyl_error(vm, EXC_TYPE, "isqrt expects int");
  if (v < 0) pyl_error(vm, EXC_VALUE, "isqrt() argument must be nonnegative");
  int64_t r = (int64_t)sqrt((double)v);
  // 用除法判平方：(r+1)*(r+1) 在 v 接近 INT64_MAX 时回绕成负数，循环条件恒真 → 假死
  while (r > 0 && r > v / r) r--;
  while (r + 1 <= v / (r + 1)) r++;
  return pyl_int(vm, r);
}
static Value mm_factorial(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  int64_t v;
  if (!v_as_int64(vm, ARG(0), &v)) pyl_error(vm, EXC_TYPE, "factorial expects int");
  if (v < 0) pyl_error(vm, EXC_VALUE, "factorial() not defined for negative values");
  if (v > 20) {  // 超 i64 界走 bigint 累乘；周期性安全点回收中间大整数（旧版全链常驻 → O(v² log v) 峰值）
    Value b = v_ptrv(bi_from_i64(vm, 1));
    LocalPin pb(vm, b);  // 累乘器跨周期性 pyl_gc_poll 自动更新
    for (int64_t i = 2; i <= v; i++) {
      Value nb = big_arith(vm, OP_MUL, bi_of_value(vm, b), bi_from_i64(vm, i));
      b = nb;
      if ((i & 127) == 0) pyl_gc_poll(vm);
    }
    return b;
  }
  int64_t r = 1;
  for (int64_t i = 2; i <= v; i++) r *= i;
  return pyl_int(vm, r);
}
static Value mm_hypot(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  // 先按最大绝对值缩放再平方求和：朴素的 d*d 在 1e200 时先溢出为 inf。
  double mx = 0;
  double nan_v = 0.0;
  bool has_nan = false;
  for (int i = 0; i < nargs; i++) {
    double raw = argd(vm, args_base, i);
    if (raw != raw) {
      has_nan = true;
      nan_v = raw;
    }
    double d = fabs(raw);
    if (d > mx) mx = d;
  }
  if (has_nan && mx != HUGE_VAL) return v_dblv(nan_v);  // 任一参数 NaN → NaN；inf 优先（M16）
  if (mx == 0.0) return v_dblv(0.0);
  if (mx == HUGE_VAL) return v_dblv(HUGE_VAL);
  double s = 0;
  for (int i = 0; i < nargs; i++) {
    double d = argd(vm, args_base, i) / mx;
    s += d * d;
  }
  return v_dblv(mx * sqrt(s));
}
static Value mm_fmod(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  return v_dblv(fmod(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_isnan(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  return (v_is_double(ARG(0)) && v_dbl(ARG(0)) != v_dbl(ARG(0))) ? VAL_TRUE : VAL_FALSE;
}
static Value mm_isinf(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  return (v_is_double(ARG(0)) && (v_dbl(ARG(0)) == HUGE_VAL || v_dbl(ARG(0)) == -HUGE_VAL)) ? VAL_TRUE : VAL_FALSE;
}
static Value mm_isfinite(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  Value a = ARG(0);
  if (v_is_double(a)) {
    double d = v_dbl(a);
    return (d == d && d != HUGE_VAL && d != -HUGE_VAL) ? VAL_TRUE : VAL_FALSE;
  }
  int64_t x;
  return (v_as_int64(vm, a, &x) || v_is_bigint(a)) ? VAL_TRUE : VAL_FALSE;
}

// ---- 2026-12-03：CPython 3.15 math 完整面补齐（不要求逐位全兼容） ----
static bool mm_kw_double(VM& vm, Handle<Dict> kw, const char* name, double* out) {
  if (!kw) return false;
  Value v;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), &v)) return false;
  if (!v_as_double_chk(vm, v, out))
    pyl_error(vm, EXC_TYPE, "%s must be real number, not %s", name,
              pyl_type_name(vm, v));
  return true;
}
static bool mm_kw_value(VM& vm, Handle<Dict> kw, const char* name, Value* out) {
  if (!kw) return false;
  return dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), out);
}

static Value mm_log(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  double x = argd(vm, args_base, 0);
  if (x <= 0) pyl_error(vm, EXC_VALUE, "math domain error");
  if (nargs >= 2) {
    double b = argd(vm, args_base, 1);
    if (b <= 0) pyl_error(vm, EXC_VALUE, "math domain error");
    if (b == 1.0) pyl_error(vm, EXC_ZERODIV, "division by zero");
    return v_dblv(std::log(x) / std::log(b));
  }
  return v_dblv(std::log(x));
}

MATH1_DOM(acosh, std::acosh(x), x < 1.0, "math domain error")
MATH1(asinh, std::asinh(x))
MATH1_DOM(atanh, std::atanh(x), x <= -1.0 || x >= 1.0, "math domain error")
MATH1_DOM(log1p, std::log1p(x), x <= -1.0, "math domain error")
MATH1(cbrt, std::cbrt(x))
MATH1_OVF(cosh, std::cosh(x))
MATH1_OVF(sinh, std::sinh(x))
MATH1(tanh, std::tanh(x))
MATH1(degrees, x * (180.0 / 3.14159265358979323846))
MATH1(radians, x * (3.14159265358979323846 / 180.0))
MATH1(erf, std::erf(x))
MATH1(erfc, std::erfc(x))
MATH1_OVF(exp2, std::exp2(x))
MATH1_OVF(expm1, std::expm1(x))
MATH1_INT(trunc, std::trunc)

static Value mm_copysign(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  return v_dblv(std::copysign(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_ldexp(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  double x = argd(vm, args_base, 0);
  int64_t n;
  if (!v_as_int64(vm, ARG(1), &n)) pyl_error(vm, EXC_TYPE, "ldexp() exponent must be an integer");
  if (n > INT_MAX || n < INT_MIN) pyl_error(vm, EXC_OVERFLOW, "math range error");
  double y = std::ldexp(x, (int)n);
  if (std::isinf(y) && std::isfinite(x)) pyl_error(vm, EXC_OVERFLOW, "math range error");
  return v_dblv(y);
}
static Value mm_nextafter(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  return v_dblv(std::nextafter(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_remainder(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1);
  if (y == 0.0) pyl_error(vm, EXC_VALUE, "math domain error");
  return v_dblv(std::remainder(x, y));
}
static Value mm_fma(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 3) pyl_error(vm, EXC_TYPE, "fma() takes exactly 3 arguments");
  double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1), z = argd(vm, args_base, 2);
  double r = std::fma(x, y, z);
  if (std::isinf(r) && std::isfinite(x) && std::isfinite(y) && std::isfinite(z))
    pyl_error(vm, EXC_OVERFLOW, "math range error");
  return v_dblv(r);
}
static Value mm_gamma(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  double x = argd(vm, args_base, 0);
  if (x == 0.0 || (x < 0.0 && std::floor(x) == x))
    pyl_error(vm, EXC_VALUE, "math domain error");
  double y = std::tgamma(x);
  if (std::isinf(y) && std::isfinite(x)) pyl_error(vm, EXC_OVERFLOW, "math range error");
  return v_dblv(y);
}
static Value mm_lgamma(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  double x = argd(vm, args_base, 0);
  if (x == 0.0 || (x < 0.0 && std::floor(x) == x))
    pyl_error(vm, EXC_VALUE, "math domain error");
  return v_dblv(std::lgamma(x));
}
static Value mm_frexp(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  int e = 0;
  double m = std::frexp(argd(vm, args_base, 0), &e);
  Value items[2] = {v_dblv(m), pyl_int(vm, e)};
  return v_ptrv(pyl_new_tuple(vm, items, 2));
}
static Value mm_modf(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  double ip = 0.0;
  double fp = std::modf(argd(vm, args_base, 0), &ip);
  Value items[2] = {v_dblv(fp), v_dblv(ip)};
  return v_ptrv(pyl_new_tuple(vm, items, 2));
}
static Value mm_ulp(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  double x = argd(vm, args_base, 0);
  if (std::isnan(x)) return v_dblv(x);
  if (std::isinf(x)) return v_dblv(std::fabs(x));
  if (x == 0.0) return v_dblv(4.9406564584124654e-324);
  double ax = std::fabs(x);
  return v_dblv(std::nextafter(ax, HUGE_VAL) - ax);
}
static Value mm_isclose(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NA2();
  PinGuard pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1);
  double rel = 1e-09, abst = 0.0;
  if (nargs >= 3) rel = argd(vm, args_base, 2);
  if (nargs >= 4) abst = argd(vm, args_base, 3);
  if (KW()) {
    mm_kw_double(vm, KW(), "rel_tol", &rel);
    mm_kw_double(vm, KW(), "abs_tol", &abst);
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Dict* kwc = KW().operator->();
      Value kk = kwc->entries[i].k;
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* kn = (Str*)v_ptr(kk);
      if (!(str_eq(kn, pyl_str_c(vm, "rel_tol")) || str_eq(kn, pyl_str_c(vm, "abs_tol"))))
        pyl_error(vm, EXC_TYPE, "isclose() got an unexpected keyword argument '%s'", kn->data);
    }
  }
  if (rel < 0.0 || abst < 0.0) pyl_error(vm, EXC_VALUE, "tolerances must be non-negative");
  if (x == y) return VAL_TRUE;
  if (std::isinf(x) || std::isinf(y)) return VAL_FALSE;
  if (std::isnan(x) || std::isnan(y)) return VAL_FALSE;
  double diff = std::fabs(x - y);
  if (diff <= std::fabs(rel) * std::fmax(std::fabs(x), std::fabs(y))) return VAL_TRUE;
  return diff <= abst ? VAL_TRUE : VAL_FALSE;
}
static Value mm_dist(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  RootScope scope(vm);
  // 迭代器与元素都经根槽持有：pyl_iternext 会跑用户 __next__，可搬类型会被重定位
  RootScope::Slot si1 = scope.slot(pyl_getiter(vm, ARG(0)));
  RootScope::Slot si2 = scope.slot(pyl_getiter(vm, ARG(1)));
  RootScope::Slot s1 = scope.slot(VAL_NONE);
  RootScope::Slot s2 = scope.slot(VAL_NONE);
  double acc = 0.0;
  while (true) {
    Value v1, v2;
    bool a = pyl_iternext(vm, scope.get(si1), &v1);
    if (a) scope.set(s1, v1);
    bool b = pyl_iternext(vm, scope.get(si2), &v2);
    if (a != b)
      pyl_error(vm, EXC_VALUE, "both points must have the same number of dimensions");
    if (!a) break;
    v1 = scope.get(s1);  // 第二次 iternext 可能搬迁刚刚取出的 v1
    scope.set(s2, v2);
    double d1, d2;
    if (!v_as_double_chk(vm, v1, &d1))  // __float__ 回调里也可能搬迁
      pyl_error(vm, EXC_TYPE, "dist() requires real numbers");
    if (!v_as_double_chk(vm, scope.get(s2), &d2))
      pyl_error(vm, EXC_TYPE, "dist() requires real numbers");
    acc = std::hypot(acc, d1 - d2);
  }
  return v_dblv(acc);
}
static Value mm_fsum(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  RootScope scope(vm);
  Value it = pyl_getiter(vm, ARG(0));
  LocalPin lpit(vm, it);
  double sum = 0.0, c = 0.0;
  bool pos_inf = false, neg_inf = false, has_nan = false;
  Value v;
  while (true) {
    if (!pyl_iternext(vm, it, &v)) break;
    double x;
    if (!v_as_double_chk(vm, v, &x))
      pyl_error(vm, EXC_TYPE, "fsum() requires real numbers");
    if (std::isnan(x)) { has_nan = true; continue; }
    if (std::isinf(x)) {
      if (x > 0) pos_inf = true; else neg_inf = true;
      continue;
    }
    double t = sum + x;
    if (std::isinf(t) && std::isfinite(sum) && std::isfinite(x))
      pyl_error(vm, EXC_OVERFLOW, "intermediate overflow in fsum");
    if (std::fabs(sum) >= std::fabs(x)) c += (sum - t) + x;
    else c += (x - t) + sum;
    sum = t;
  }
  if (has_nan) return v_dblv(HUGE_VAL - HUGE_VAL);
  if (pos_inf && neg_inf) return v_dblv(HUGE_VAL - HUGE_VAL);
  if (pos_inf) return v_dblv(HUGE_VAL);
  if (neg_inf) return v_dblv(-HUGE_VAL);
  return v_dblv(sum + c);
}
static Value mm_prod(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NA1();
  RootScope scope(vm);
  PinGuard pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  RootScope::Slot sacc = scope.slot(VAL_NONE);
  Value start = pyl_int(vm, 1);
  if (nargs >= 2) start = ARG(1);
  else if (KW()) mm_kw_value(vm, KW(), "start", &start);
  scope.set(sacc, start);  // 先钉：getiter 可跑 __iter__（搬迁 GC）
  RootScope::Slot sit = scope.slot(pyl_getiter(vm, ARG(0)));
  Value v;
  while (true) {
    if (!pyl_iternext(vm, scope.get(sit), &v)) break;
    Value acc = scope.get(sacc);  // iternext 可能搬迁累加器
    acc = pyl_arith(vm, OP_MUL, acc, v);
    scope.set(sacc, acc);
  }
  return scope.get(sacc);
}
static Value mm_sumprod(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  RootScope scope(vm);
  RootScope::Slot si1 = scope.slot(pyl_getiter(vm, ARG(0)));
  RootScope::Slot si2 = scope.slot(pyl_getiter(vm, ARG(1)));
  RootScope::Slot s1 = scope.slot(VAL_NONE);
  RootScope::Slot s2 = scope.slot(VAL_NONE);
  RootScope::Slot sp = scope.slot(VAL_NONE);
  RootScope::Slot sa = scope.slot(pyl_int(vm, 0));
  while (true) {
    Value v1, v2;
    bool a = pyl_iternext(vm, scope.get(si1), &v1);
    if (a) scope.set(s1, v1);
    bool b = pyl_iternext(vm, scope.get(si2), &v2);
    if (a != b) pyl_error(vm, EXC_VALUE, "Inputs are not the same length");
    if (!a) break;
    v1 = scope.get(s1);  // 第二次 iternext 可能搬迁刚刚取出的 v1
    scope.set(s2, v2);
    Value p = pyl_arith(vm, OP_MUL, v1, v2);
    scope.set(sp, p);
    p = scope.get(sp);   // __mul__ 回调里可能发生搬迁
    Value acc = pyl_arith(vm, OP_ADD, scope.get(sa), p);
    scope.set(sa, acc);
  }
  return scope.get(sa);
}
static uint64_t gcd_u128(uint64_t a, uint64_t b) {
  while (b) {
    uint64_t t = a % b;
    a = b;
    b = t;
  }
  return a;
}
static Value mm_comb(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  int64_t n, k;
  if (!v_as_int64(vm, ARG(0), &n)) pyl_error(vm, EXC_TYPE, "comb() arguments must be integers");
  if (!v_as_int64(vm, ARG(1), &k)) pyl_error(vm, EXC_TYPE, "comb() arguments must be integers");
  if (n < 0) pyl_error(vm, EXC_VALUE, "n must be a non-negative integer");
  if (k < 0) pyl_error(vm, EXC_VALUE, "k must be a non-negative integer");
  if (k > n) return pyl_int(vm, 0);
  if (k > n - k) k = n - k;
  unsigned __int128 r = 1;
  for (int64_t i = 1; i <= k; i++) {
    uint64_t num = (uint64_t)(n - k + i);
    // 乘后再除：中间 r*num 可超 INT64_MAX 而最终结果不超（math.comb(66,33)；L18）
    if (r > (~(unsigned __int128)0) / num)
      pyl_error(vm, EXC_OVERFLOW, "math.comb: result too large");
    r = r * num / (uint64_t)i;
    if (r > (unsigned __int128)0xFFFFFFFFFFFFFFFFull)
      pyl_error(vm, EXC_OVERFLOW, "math.comb: result too large");
  }
  return int_u64_val(vm, (uint64_t)r);
}
static Value mm_perm(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  int64_t n, k;
  if (!v_as_int64(vm, ARG(0), &n)) pyl_error(vm, EXC_TYPE, "perm() arguments must be integers");
  if (!v_as_int64(vm, ARG(1), &k)) pyl_error(vm, EXC_TYPE, "perm() arguments must be integers");
  if (n < 0) pyl_error(vm, EXC_VALUE, "n must be a non-negative integer");
  if (k < 0) pyl_error(vm, EXC_VALUE, "k must be a non-negative integer");
  if (k > n) return pyl_int(vm, 0);
  unsigned __int128 r = 1;
  for (int64_t i = 0; i < k; i++) {
    uint64_t f = (uint64_t)(n - i);
    if (r > (unsigned __int128)INT64_MAX / f)
      pyl_error(vm, EXC_OVERFLOW, "math.perm: result too large");
    r = r * f;
  }
  return int_u64_val(vm, (uint64_t)r);
}

// ---------------- time ----
static double now_sec() {
#ifdef _WIN32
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
static Value tm_time(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) { (void)vm; (void)args_base; (void)nargs; return v_dblv(now_sec()); }
static Value tm_time_ns(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  using namespace std::chrono;
  auto ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
  return pyl_int(vm, (int64_t)ns);
}
static Value tm_sleep(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  double sec = argd(vm, args_base, 0);
  if (!(sec >= 0.0)) sec = 0.0;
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
static Value tm_clock(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) { (void)args_base; (void)nargs; return v_dblv((double)clock() / CLOCKS_PER_SEC); }
static Value tm_monotonic(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)vm; (void)args_base; (void)nargs;
  using namespace std::chrono;
  return v_dblv(duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count());
}

// ---------------- random — xorshift64* ----
// per-VM 状态：同线程多 VM / 多线程多 VM 各自独立，互不串序列（初值沿用历史常量）
static uint64_t rng_next(VM& vm) {
  vm.rng_state ^= vm.rng_state >> 12;
  vm.rng_state ^= vm.rng_state << 25;
  vm.rng_state ^= vm.rng_state >> 27;
  return vm.rng_state * 0x2545F4914F6CDD1Dull;
}
static Value rd_random(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)vm; (void)args_base; (void)nargs;
  return v_dblv((double)(rng_next(vm) >> 11) / (double)(1ull << 53));
}
static Value rd_randint(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  int64_t lo, hi;
  if (!v_as_int64(vm, ARG(0), &lo) || !v_as_int64(vm, ARG(1), &hi))
    pyl_error(vm, EXC_TYPE, "randint expects ints");
  if (lo > hi) pyl_error(vm, EXC_VALUE, "randint: empty range");
  uint64_t span = (uint64_t)hi - (uint64_t)lo + 1;
  if (span == 0) return pyl_int(vm, (int64_t)rng_next(vm));
  return pyl_int(vm, (int64_t)((uint64_t)lo + rng_next(vm) % span));
}
static Value rd_seed(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs >= 1) {
    int64_t s;
    if (v_as_int64(vm, ARG(0), &s)) {
      vm.rng_state = (uint64_t)s ? (uint64_t)s : 0x9E3779B97F4A7C15ull;
    } else {
      // u64 正域补充（str 多项式哈希可落 [2^63, 2^64)，超 i64 正域成 BigInt）
      uint64_t u;
      if (v_is_bigint(ARG(0)) && bi_as_u64((BigInt*)v_ptr(ARG(0)), &u))
        vm.rng_state = u ? u : 0x9E3779B97F4A7C15ull;
      else
        pyl_error(vm, EXC_TYPE,
                  "seed expects int (str/float seeding is handled by the random front-end)");
    }
  } else {
    vm.rng_state = (uint64_t)(now_sec() * 1e6) ^ (uint64_t)(uintptr_t)&vm.rng_state;
    if (!vm.rng_state) vm.rng_state = 0x9E3779B97F4A7C15ull;
  }
  return VAL_NONE;
}
static Value rd_choice(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  // range 快路径：不物化（元素数可到 2^64）；直接按下标取元素
  if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_RANGE) {
    Range* r = (Range*)v_ptr(ARG(0));
    __int128 span = r->step > 0 ? (__int128)r->stop - r->start
                                : (__int128)r->start - r->stop;
    if (span <= 0) pyl_error(vm, EXC_INDEX, "choice from empty sequence");
    unsigned __int128 d = r->step > 0 ? (unsigned __int128)r->step
                                      : (unsigned __int128)(-(__int128)r->step);
    unsigned __int128 cnt = ((unsigned __int128)span + d - 1) / d;
    unsigned __int128 k = (unsigned __int128)rng_next(vm) % cnt;
    __int128 val = (__int128)r->start + (__int128)r->step * (__int128)k;  // 必落在 [start, stop) 的 i64 域
    return pyl_int(vm, (int64_t)val);
  }
  Rooted<List*> l(vm, pyl_new_list(vm));  // L3：物化挂根（同 rd_sample——OOM 构造窗）
  IterGuard ig(vm, ARG(0));
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  if (l->size == 0) pyl_error(vm, EXC_INDEX, "choice from empty sequence");
  return l->items[rng_next(vm) % l->size];
}
static Value rd_shuffle(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "shuffle expects list");
  List* l = (List*)v_ptr(ARG(0));
  if (l->size < 2) return VAL_NONE;  // 空表：l->size - 1 是 uint32 运算，回绕成 2^32-1 再转 int64
  for (int64_t i = l->size - 1; i > 0; i--) {
    int64_t j = (int64_t)(rng_next(vm) % (uint64_t)(i + 1));
    Value t = l->items[i];
    l->items[i] = l->items[j];
    l->items[j] = t;
  }
  return VAL_NONE;
}

// ---- v0.12 补全：randrange / uniform / sample / getrandbits（xorshift64* 同源） ----
// randrange(stop) / randrange(start, stop[, step])：CPython 语义（空区间 ValueError）
static Value rd_randrange(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  int64_t start = 0, stop = 0, step = 1;
  if (nargs == 1) {
    if (!v_as_int64(vm, ARG(0), &stop)) pyl_error(vm, EXC_TYPE, "randrange expects ints");
  } else {
    NA2();
    if (!v_as_int64(vm, ARG(0), &start) || !v_as_int64(vm, ARG(1), &stop))
      pyl_error(vm, EXC_TYPE, "randrange expects ints");
    if (nargs >= 3 && !v_as_int64(vm, ARG(2), &step))
      pyl_error(vm, EXC_TYPE, "randrange step must be int");
  }
  if (step == 0) pyl_error(vm, EXC_VALUE, "randrange() arg 3 must not be zero");
  // 宽度与元素个数按 128 位算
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
  unsigned __int128 k = rng_next(vm) % (uint64_t)n;
  __int128 val = (__int128)start + (__int128)step * (__int128)k;  // 落在 [start, stop) 内：必在 i64 域
  return pyl_int(vm, (int64_t)val);
}
// uniform(a, b)：[a, b) 均匀浮点（int 实参自动升 float）
static Value rd_uniform(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  double a = argd(vm, args_base, 0), b = argd(vm, args_base, 1);
  double r = (double)(rng_next(vm) >> 11) / (double)(1ull << 53);
  return v_dblv(a + (b - a) * r);
}
// sample(pop, k)：k 个不重复样本（部分 Fisher-Yates，前 k 位即样本）
static Value rd_sample(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA2();
  int64_t k;
  if (!v_as_int64(vm, ARG(1), &k) || k < 0)
    pyl_error(vm, EXC_VALUE, "sample: k must be non-negative int");
  // range 快路径：隐式下标空间上的部分 Fisher-Yates（O(k) 内存/时间），不物化整个种群。
  // 种群数超 int64 与 CPython 同：先算 len(population) 抛 OverflowError，不再回落物化挂死。
  if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_RANGE) {
    Range* r = (Range*)v_ptr(ARG(0));
    __int128 span = r->step > 0 ? (__int128)r->stop - r->start
                                : (__int128)r->start - r->stop;
    unsigned __int128 cnt = 0;
    if (span > 0) {
      unsigned __int128 d = r->step > 0 ? (unsigned __int128)r->step
                                        : (unsigned __int128)(-(__int128)r->step);
      cnt = ((unsigned __int128)span + d - 1) / d;
    }
    if (cnt > (unsigned __int128)INT64_MAX)
      pyl_error(vm, EXC_OVERFLOW, "Python int too large to convert to C ssize_t");
    if (k > 0 && (unsigned __int128)k > cnt)
      pyl_error(vm, EXC_VALUE, "sample larger than population");
    if (cnt <= (unsigned __int128)INT64_MAX) {
      Rooted<List*> out(vm, pyl_new_list(vm));
      if (k == 0) return v_ptrv(out.get());
      int64_t n64 = (int64_t)cnt;
      Rooted<Dict*> sel(vm, pyl_new_dict(vm));  // 下标 → 实际取用下标（隐式交换）
      for (int64_t i = 0; i < k; i++) {
        int64_t j = i + (int64_t)(rng_next(vm) % (uint64_t)(n64 - i));
        Value kj = pyl_int(vm, j), ki = pyl_int(vm, i);
        Value vj = kj, vi = ki;
        dict_get(vm, ::pyl::root_arg(vm, sel.get()), kj, &vj);  // 未命中时保持 kj（= 下标自身）
        dict_get(vm, ::pyl::root_arg(vm, sel.get()), ki, &vi);
        dict_set(vm, ::pyl::root_arg(vm, sel.get()), kj, vi);
        dict_set(vm, ::pyl::root_arg(vm, sel.get()), ki, vj);
        int64_t idx = 0;
        v_as_int64(vm, vj, &idx);
        __int128 val = (__int128)r->start + (__int128)r->step * (__int128)idx;
        list_push(vm, out.get(), pyl_int(vm, (int64_t)val));
      }
      return v_ptrv(out.get());
    }
  }
  Rooted<List*> l(vm, pyl_new_list(vm));  // 物化跨 iternext（可入脚本 __next__ 触发 GC）
  IterGuard ig(vm, ARG(0));
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    list_push(vm, l, out);
  }
  if (k > (int64_t)l->size)
    pyl_error(vm, EXC_VALUE, "sample larger than population");
  for (int64_t i = 0; i < k; i++) {
    int64_t j = i + (int64_t)(rng_next(vm) % (uint64_t)(l->size - (uint32_t)i));
    Value t = l->items[i];
    l->items[i] = l->items[j];
    l->items[j] = t;
  }
  l->size = (uint32_t)k;
  return v_ptrv(l);
}
// getrandbits(k)：k∈[1,63]（无符号 64 位需 BigInt，暂不提供——上限 63 避符号位）
static Value rd_getrandbits(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  int64_t k;
  if (!v_as_int64(vm, ARG(0), &k) || k < 1 || k > 63)
    pyl_error(vm, EXC_VALUE, "getrandbits: k must be in 1..63");
  return pyl_int(vm, (int64_t)(rng_next(vm) >> (64 - k)));
}
static Value rd_randbytes(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  int64_t n;
  if (!v_as_int64(vm, ARG(0), &n) || n < 0)
    pyl_error(vm, EXC_VALUE, "randbytes: n must be >= 0");
  if (n > (int64_t)0x7FFFFFFF) pyl_error(vm, EXC_OVERFLOW, "randbytes: too large");
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  bytearray_reserve(vm, b, (uint32_t)n);
  uint32_t filled = 0;
  while (filled < (uint64_t)n) {
    uint64_t r = rng_next(vm);
    uint32_t chunk = (uint64_t)n - filled < 8 ? (uint32_t)((uint64_t)n - filled) : 8;
    for (uint32_t k = 0; k < chunk; k++) b->data[filled + k] = (uint8_t)(r >> (8 * k));
    filled += chunk;
  }
  b->size = (uint32_t)n;
  return v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}

// ---------------- sys ----
static Value sy_exit(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  // 抛出 SystemExit（可捕获）；未捕获时由 pyl_run_function 转成进程退出码。
  Value* ap = nargs >= 1 ? &vm.co->stack[args_base] : nullptr;
  pyl_throw_system_exit(vm, ap, nargs >= 1 ? 1u : 0u);
}

// sys.audit：CPython 审计钩子；本仓无钩子，接口桩（http.client 等调用）
static Value sy_audit(VM&, uint32_t, int, Handle<Dict>) { return VAL_NONE; }

// sys._getframemodulename(depth)：走 Frame 实现（f_globals['__name__']；越界/无帧仍返回 None）
static Value sy_getframemodulename(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs > 1)
    pyl_error(vm, EXC_TYPE, "_getframemodulename() takes at most 1 argument (%d given)", nargs);
  int64_t depth = 0;
  if (nargs == 1) {
    Value dv = vm.co->stack[args_base];
    if (v_is_double(dv) || !v_as_int64(vm, dv, &depth))
      pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, dv));
  }
  Value fv = mon_frame_at_depth(vm, depth);
  if (!v_is_ptr(fv)) return VAL_NONE;
  Value gv;
  if (!mon_frame_getattr(vm, (FrameObj*)v_ptr(fv), pyl_str_c(vm, "f_globals"), &gv)) return VAL_NONE;
  if (v_is_ptr(gv) && v_ptr(gv)->tt == T_DICT) {
    Value mn;
    if (dict_get_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(gv)), pyl_str_c(vm, "__name__"), &mn)) return mn;
  }
  return VAL_NONE;
}

// sys._getframeinfo(depth=0) → (filename, lineno, funcname, module)
// Phase C 扩展（非 CPython API）；调试体系轮起走 Frame 实现，输出口径不变。
static Value sy_getframeinfo(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs > 1)
    pyl_error(vm, EXC_TYPE, "_getframeinfo() takes at most 1 argument (%d given)", nargs);
  int64_t depth = 0;
  if (nargs == 1) {
    Value dv = vm.co->stack[args_base];
    if (v_is_double(dv) || !v_as_int64(vm, dv, &depth))
      pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, dv));
  }
  Value fv = mon_frame_at_depth(vm, depth);
  if (!v_is_ptr(fv)) return VAL_NONE;
  FrameObj* f = (FrameObj*)v_ptr(fv);
  if (!f->proto) return VAL_NONE;
  Proto* p = f->proto;
  Value lv;
  uint32_t lineno = 0;
  if (mon_frame_getattr(vm, f, pyl_str_c(vm, "f_lineno"), &lv) && v_is_int(lv))
    lineno = (uint32_t)v_int(lv);
  Value vals[4];
  vals[0] = p->source ? v_ptrv(p->source) : VAL_NONE;
  vals[1] = pyl_int(vm, (int64_t)lineno);
  vals[2] = p->name ? v_ptrv(p->name) : VAL_NONE;
  Value gv = VAL_NONE;
  Value mn = VAL_NONE;
  if (mon_frame_getattr(vm, f, pyl_str_c(vm, "f_globals"), &gv) && v_is_ptr(gv) &&
      v_ptr(gv)->tt == T_DICT)
    dict_get_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(gv)), pyl_str_c(vm, "__name__"), &mn);
  vals[3] = mn;
  return v_ptrv(pyl_new_tuple(vm, vals, 4));
}

static Value sy_getsizeof(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "getsizeof() requires an argument");
  Value v = vm.co->stack[args_base];
  if (!v_is_ptr(v)) return pyl_int(vm, 8);
  GCObject* o = v_ptr(v);
  // 字符串族按逻辑长度报大小：分配尺寸会按 8 字节对齐，短串（''/'abc'）会得到同一数字，
  // 违背 getsizeof 的单调语义。
  int64_t sz;
  if (o->tt == T_STR) sz = (int64_t)sizeof(Str) + (int64_t)((Str*)o)->len + 1;
  else if (o->tt == T_BYTES) sz = (int64_t)sizeof(Bytes) + (int64_t)((Bytes*)o)->len;
  else sz = o->size;
  if (o->tt == T_LIST) sz += (int64_t)((List*)o)->cap * (int64_t)sizeof(Value);
  else if (o->tt == T_DICT) {
    Dict* d = (Dict*)o;
    sz += (int64_t)d->esize * (int64_t)sizeof(Entry) + (int64_t)d->ecap * 4;
  }
  return pyl_int(vm, sz);
}
static Value sy_getdefaultencoding(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)vm; (void)args_base; (void)nargs;
  return v_ptrv(pyl_str_c(vm, "utf-8"));  // str 恒 UTF-8（语言不变量）
}
// ---- Phase A：sys 运行时元信息面 ----
static Value sy_intern(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "intern() argument must be str, not %s", pyl_type_name(vm, ARG(0)));
  Str* s = (Str*)v_ptr(ARG(0));
  return v_ptrv(pyl_str_new(vm, s->data, s->len, true));  // 同串表复用；非驻留长串分配驻留副本
}
static Value sy_getrecursionlimit(VM& vm, uint32_t, int, Handle<Dict>) {
  return pyl_int(vm, (int64_t)vm.recursion_limit);
}
static Value sy_setrecursionlimit(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  int64_t n;
  if (!v_as_int64(vm, ARG(0), &n))
    pyl_error(vm, EXC_TYPE, "an integer is required (got type %s)", pyl_type_name(vm, ARG(0)));
  if (n < 1) pyl_error(vm, EXC_VALUE, "recursion limit must be greater or equal than 1");
  if (n > 1000000000ll) pyl_error(vm, EXC_OVERFLOW, "recursion limit too large");
  vm.recursion_limit = (uint32_t)n;  // 记录用：实际栈上限仍由 PYL_MAX_STACK 把守（见已知问题）
  return VAL_NONE;
}
static Value sy_exc_info(VM& vm, uint32_t, int, Handle<Dict>) {
  Value t = VAL_NONE, v = VAL_NONE, tb = VAL_NONE;
  Value e = vm.last_exc;
  if (v_is_ptr(e) && v_ptr(e)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(e);
    t = v_ptrv(in->type);
    v = e;
    Value tv;
    if (in->attrs && dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_rstr(vm, RID_TRACEBACK), &tv))
      tb = tv;
  } else if (e != VAL_NONE) {
    v = e;
  }
  Value a[3] = {t, v, tb};
  return v_ptrv(pyl_new_tuple(vm, a, 3));
}
static Value sy_exception(VM& vm, uint32_t, int, Handle<Dict>) {  // Python 3.11+
  return vm.last_exc == VAL_NONE ? VAL_NONE : vm.last_exc;
}
static Value sy_getrefcount(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  (void)args_base;
  return pyl_int(vm, 1);  // GC 引擎无引用计数；接口桩（见已知问题）
}

static Value loc_getpreferredencoding(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;  // 容忍可选哑参（CPython do_setlocale 形参，忽略）
  return v_ptrv(pyl_str_c(vm, pyl_preferred_encoding()));
}

static bool init_venv_impl(VM& vm, const char* root) {
  std::string cfg_path = std::string(root) + "/pyvenv.cfg";
  CxxGuard<std::string> gcfg(vm, &cfg_path);  // 下方 sys 落表会分配/触发 GC（OOM 异常）
  uint32_t len = 0;
  char* txt = pyl_read_file(cfg_path.c_str(), &len);
  if (!txt) return false;  // 非 venv 目录——静默（启动探测的常态路径）
  std::string home;
  CxxGuard<std::string> ghome(vm, &home);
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
  const char* TAILS[2] = {"Lib/site-packages", "lib/site-packages"};
  std::vector<std::string> adds;
  CxxGuard<std::vector<std::string>> gadds(vm, &adds);
  // 每 root 只取首个命中形态：大小写不敏感 FS（Win）下 Lib/ 与 lib/ 同目录，多形态同命中会把同一 site-packages 加两遍（字面查重拦不住大小写异形）
  std::error_code fec;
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
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) ||
      !v_is_ptr(sv) || v_ptr(sv)->tt != T_MODULE)
    return false;
  Module* sys = (Module*)v_ptr(sv);
  Str* root_s = pyl_str_new(vm, root, (uint32_t)strlen(root), false);
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "prefix"), v_ptrv(root_s));
  if (!home.empty())
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "base_prefix"),
             v_ptrv(pyl_str_new(vm, home.data(), (uint32_t)home.size(), false)));
  Value pv;
  if (dict_get_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "path"), &pv) &&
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
static Value sys_init_venv(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "_init_venv expects str path");
  Str* root = (Str*)v_ptr(ARG(0));
  std::string r(root->data, root->len);
  CxxGuard<std::string> gr(vm, &r);  // init_venv_impl 落表分配可抛异常
  if (!init_venv_impl(vm, r.c_str()))
    pyl_error(vm, EXC_VALUE, "_init_venv: no pyvenv.cfg under '%s'", r.c_str());
  return VAL_NONE;
}

void pyl_set_argv(VM& vm, int argc, char** argv) {
  Value v;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &v) ||
      !v_is_ptr(v) || v_ptr(v)->tt != T_MODULE)
    return;
  Dict* g = ((Module*)v_ptr(v))->globals;
  Value av;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, g), pyl_str_c(vm, "argv"), &av) ||
      !v_is_ptr(av) || v_ptr(av)->tt != T_LIST)
    return;
  List* l = (List*)v_ptr(av);
  l->size = 0;
  for (int i = 0; i < argc; i++)
    list_push(vm, l, v_ptrv(pyl_str_new(vm, argv[i], (uint32_t)strlen(argv[i]), false)));
}

// ---- weakref：ref(obj[, callback]) ----
// 仅堆对象可弱引用（标量无堆身份）
static Value wk_ref(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NA1();
  Value target = ARG(0);
  LocalPin lptarget(vm, target);  // kw 查询可重入搬迁目标
  if (!v_is_ptr(target))
    pyl_error(vm, EXC_TYPE, "cannot create weak reference to '%s' object",
              pyl_type_name(vm, target));
  // kw 解析（"callback" 键查找）放在 w 创建之前：w 从分配到挂链之间只填字段，不穿插分配
  Value cb = VAL_NONE;
  LocalPin lpcb(vm, cb);
  PinGuard pkw(vm, kw.value());
  if (nargs >= 2 && !v_is_none(ARG(1))) cb = ARG(1);
  if (v_is_ptr(pkw.get()) && v_ptr(pkw.get())->tt == T_DICT) {
    Dict* kwc = (Dict*)v_ptr(pkw.get());
    Value k;
    if (dict_get_str(vm, ::pyl::root_arg(vm, kwc), pyl_str_c(vm, "callback"), &k) && !v_is_none(k))
      cb = k;
  }
  WeakRef* w = (WeakRef*)gc_alloc(vm, T_WEAKREF, sizeof(WeakRef));
  w->referent = target;
  w->callback = VAL_NONE;
  w->prev = nullptr;
  w->next = vm.weak_head;
  if (vm.weak_head) vm.weak_head->prev = w;
  vm.weak_head = w;
  if (cb != VAL_NONE) {
    w->callback = cb;
    gc_barrier(vm, (GCObject*)w, cb);  // 防极端时序（建即 OLD 场景不存在，防御性）
  }
  return v_ptrv(w);
}

// ---- cProfile 采样器：pc 安全点（gc_check）采样顶帧 proto 名直方图 ----
// 自研 VM 优势：无需插桩——热点函数直出。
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
static Value pf_enable(VM& vm, uint32_t, int, Handle<Dict>) {
  ProfState* p = prof_get(vm, true);
  p->enabled = true;
  p->countdown = 1;  // 首样本即采
  return VAL_NONE;
}
static Value pf_disable(VM& vm, uint32_t, int, Handle<Dict>) {
  ProfState* p = prof_get(vm, false);
  if (p) p->enabled = false;
  return VAL_NONE;
}
static Value pf_reset(VM& vm, uint32_t, int, Handle<Dict>) {
  ProfState* p = prof_get(vm, false);
  if (p) {
    p->counts.clear();
    p->total = 0;
  }
  return VAL_NONE;
}
static Value pf_counts(VM& vm, uint32_t, int, Handle<Dict>) {
  ProfState* p = prof_get(vm, false);
  Dict* d = pyl_new_dict(vm);
  if (p)
    for (auto& kv : p->counts)
      dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_new(vm, kv.first.data(), (uint32_t)kv.first.size(), false),
               pyl_int(vm, (int64_t)kv.second));
  return v_ptrv(d);
}

// print_stats 在脚本前端（stdlib/cProfile.pyl）——报表是展示逻辑，不占原生。

// ---------------- os（最小集） ----
static Value os_getenv(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1 || nargs > 2)
    pyl_error(vm, EXC_TYPE, "getenv() takes 1 or 2 arguments (%d given)", nargs);
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "getenv expects str");
  Str* name = (Str*)v_ptr(ARG(0));
  if (memchr(name->data, '\0', name->len))
    pyl_error(vm, EXC_VALUE, "getenv(): embedded null character in name");
  Value dflt = nargs >= 2 ? ARG(1) : VAL_NONE;
#ifdef _WIN32
  wchar_t* wn = pyl_u8_to_wide(name->data, name->len);
  if (!wn) return dflt;
  const wchar_t* wv = _wgetenv(wn);
  free(wn);
  wn = nullptr;  // R12：规范 §8 释放后置空
  if (!wv) return dflt;
  char* v = pyl_wide_to_u8(wv, (uint32_t)wcslen(wv));
  if (!v) return dflt;
  RawBufOwner vo;
  vo.p = v;
  CxxGuard<RawBufOwner> gvo(vm, &vo);  // pyl_str_new OOM 异常时释放（审计-11 H15）
  Value r = v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
  free(v);
  v = nullptr;
  vo.p = nullptr;
  return r;
#else
  // POSIX：preferred 编码（UTF-8 locale 直通；否则尽力转码——编码驱动边界层）
  const char* v = getenv(name->data);
  if (!v) return dflt;
  if (pyl_boundary_is_utf8()) return v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
  char* u = pyl_boundary_to_u8(v, strlen(v));
  RawBufOwner uo;
  uo.p = u;
  CxxGuard<RawBufOwner> guo(vm, &uo);  // pyl_str_new OOM 异常时释放（审计-11 H15）
  Value r = v_ptrv(pyl_str_new(vm, u ? u : v, (uint32_t)strlen(u ? u : v), false));
  free(u);
  u = nullptr;
  uo.p = nullptr;
  return r;
#endif
}
static Value os_putenv(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA2();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) ||
      !(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "putenv expects (str, str)");
  Str* k = (Str*)v_ptr(ARG(0));
  Str* v = (Str*)v_ptr(ARG(1));
  if (k->len == 0 || memchr(k->data, '=', k->len) || memchr(k->data, '\0', k->len) ||
      memchr(v->data, '\0', v->len))
    pyl_error(vm, EXC_VALUE, "putenv: illegal value");
#ifdef _WIN32
  wchar_t* wk = pyl_u8_to_wide(k->data, k->len);
  wchar_t* wv = pyl_u8_to_wide(v->data, v->len);
  int ok = 0;
  if (wk && wv) {
    // _wputenv 同时更新 PEB 与 CRT（os.getenv 走 _wgetenv）；SetEnvironmentVariableW 只改 PEB。
    std::wstring kv(wk);
    kv.push_back(L'=');
    kv.append(wv);
    ok = _wputenv(kv.c_str()) == 0;
  }
  free(wk);
  free(wv);
  wk = nullptr;
  wv = nullptr;
#else
  std::string ks(k->data, k->len), vs(v->data, v->len);
  int ok = setenv(ks.c_str(), vs.c_str(), 1) == 0;
#endif
  if (!ok) pyl_error(vm, EXC_VALUE, "putenv failed");
  return VAL_NONE;
}

static Value os_unsetenv(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "unsetenv expects str");
  Str* k = (Str*)v_ptr(ARG(0));
  if (k->len == 0 || memchr(k->data, '=', k->len) ||
      memchr(k->data, '\0', k->len))  // 内嵌 NUL 会被 C 串接口静默截断
    pyl_error(vm, EXC_VALUE, "unsetenv: illegal name");
#ifdef _WIN32
  wchar_t* wk = pyl_u8_to_wide(k->data, k->len);
  int ok = 0;
  if (wk) {
    // CRT 语义：name= 删除变量；_wputenv 同步 PEB 与 CRT。
    std::wstring kv(wk);
    kv.push_back(L'=');
    ok = _wputenv(kv.c_str()) == 0;
  }
  free(wk);
  wk = nullptr;
#else
  std::string ks(k->data, k->len);
  int ok = unsetenv(ks.c_str()) == 0;
#endif
  if (!ok) pyl_error(vm, EXC_VALUE, "unsetenv failed");
  return VAL_NONE;
}
static Value os_sep(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)vm; (void)args_base; (void)nargs;
#ifdef _WIN32
  return v_ptrv(pyl_str_new(vm, "\\", 1, true));
#else
  return v_ptrv(pyl_str_new(vm, "/", 1, true));
#endif
}
// ---- 进程执行底座 ----
// 统一显式进程创建（Win: CreateProcessW + "cmd.exe /c"；POSIX: fork + execl(_PATH_BSHELL,"-c")——paths.h：Linux/macOS/BSD=/bin/sh、Android= /system/bin/sh、iOS 编译期拒绝），不经 C 运行库 system/popen——语义同源、进程/句柄可控。捕获用临时文件重定向（免双管道死锁；等完成读回，字节原样入 str 不转码——Windows 控制台非 UTF-8 代码页时乱码风险与 CPython 不指定encoding 时一致，文档注明）。mode 位：1=捕获 stdout 2=捕获 stderr 4=隐藏窗口（Win: CREATE_NO_WINDOW；直通+隐藏组合输出无处去=丢弃，文档注明）8=stdout→丢弃 16=stderr→丢弃返回 (rc, stdout, stderr)；未捕获流为 ''。rc：Win=退出码；POSIX=退出码（正）或 128+信号——os.system 的 POSIX wait-status 原值差异记入已知问题。
// 子进程环境：env 为 None 时继承；否则用脚本层拼好的 "K=V" 列表整体替换。
struct SpawnEnv {
  bool set = false;
  std::vector<std::string> entries;
};

static Value pyl_spawn_run(VM& vm, Str* cmd, int64_t mode, Str* enc = nullptr,
                           Str* errs = nullptr, const SpawnEnv* env = nullptr);

static Value os_system(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "system expects str");
  Str* cmd = (Str*)v_ptr(ARG(0));
  // CPython os.system 语义：直通父进程 stdio，返回退出码。
  Value r = pyl_spawn_run(vm, cmd, 0);
  return ((Tuple*)v_ptr(r))->items[0];
}

// subprocess 底座（prelude SUBPROCESS_SRC 经 builtins 注入调用）v0.11
static Value sub_spawn(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA2();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "__sub_spawn expects (str, int)");
  if (memchr(((Str*)v_ptr(ARG(0)))->data, '\0', ((Str*)v_ptr(ARG(0)))->len))
    pyl_error(vm, EXC_VALUE, "__sub_spawn: embedded null character in command");  // 审计-11 H15
  int64_t mode = 0;
  if (!v_as_int64(vm, ARG(1), &mode))
    pyl_error(vm, EXC_TYPE, "__sub_spawn mode must be int");  // 审计-11 M12：静默按 0 处理会错走捕获路径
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
  SpawnEnv se;
  CxxGuard<SpawnEnv> gse(vm, &se);
  const SpawnEnv* envp = nullptr;
  if (nargs >= 5 && !v_is_none(ARG(4))) {
    if (!(v_is_ptr(ARG(4)) && v_ptr(ARG(4))->tt == T_LIST))
      pyl_error(vm, EXC_TYPE, "__sub_spawn env must be list[str] or None");
    List* L = (List*)v_ptr(ARG(4));
    se.set = true;
    for (uint32_t i = 0; i < L->size; i++) {
      Value e = L->items[i];
      if (!(v_is_ptr(e) && v_ptr(e)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__sub_spawn env entries must be str");
      Str* s = (Str*)v_ptr(e);
      // 环境条目必须是 KEY=VALUE：拒绝空串、内嵌 NUL、空键与缺等号（M31）
      const void* eq = s->len ? memchr(s->data, '=', s->len) : nullptr;
      if (s->len == 0 || memchr(s->data, '\0', s->len) || !eq || eq == (const void*)s->data)
        pyl_error(vm, EXC_VALUE, "__sub_spawn env entry must be 'KEY=VALUE'");
      se.entries.emplace_back(s->data, s->len);
    }
    envp = &se;
  }
  return pyl_spawn_run(vm, (Str*)v_ptr(ARG(0)), mode, enc, errs, envp);
}

#ifdef _WIN32
// spawn 重定向临时文件属主：readback 内 OOM 异常时经清理链善后（关句柄 + 删临时文件）。
// 旧实现的 CloseHandle / DeleteFileW 全在 readback 之后，被异常展开跳过（C 调用无清理）——每次泄漏一个句柄与一个 pl*.tmp。
// 正常出口手动关闭/删除后把成员复位，析构即无事可做
struct SpawnTmp {
  HANDLE h = INVALID_HANDLE_VALUE;
  wchar_t path[MAX_PATH] = {};
  ~SpawnTmp() {
    if (h != INVALID_HANDLE_VALUE) {
      CloseHandle(h);
      h = INVALID_HANDLE_VALUE;
    }
    if (path[0]) {
      DeleteFileW(path);
      path[0] = 0;
    }
  }
};
// PROC_THREAD_ATTRIBUTE_HANDLE_LIST 资源属主（M31）：异常路径经 CxxGuard 释放
struct SubAttrListHold {
  LPPROC_THREAD_ATTRIBUTE_LIST p = nullptr;
  bool init = false;
  ~SubAttrListHold() {
    if (init) DeleteProcThreadAttributeList(p);
    if (p) free(p);
  }
};

static Value pyl_spawn_run(VM& vm, Str* cmd, int64_t mode, Str* enc, Str* errs,
                           const SpawnEnv* env) {
  if (memchr(cmd->data, '\0', cmd->len))
    pyl_error(vm, EXC_VALUE, "embedded null character in command");
  int wn = MultiByteToWideChar(CP_UTF8, 0, cmd->data, (int)cmd->len + 1, nullptr, 0);
  // 非法 UTF-8（宿主直传）时 MultiByteToWideChar 返回 0：下方 (size_t)wn-1 会无符号下溢成
  // 巨大 resize（审计-11 H15）。
  if (wn <= 0)
    pyl_error(vm, EXC_VALUE, "subprocess: command contains invalid UTF-8");
  // 用系统目录下的 cmd.exe 全路径：env= 整体替换时子进程 PATH 可能没有系统目录，
  // 靠 lpApplicationName=NULL 的搜索会失败（CPython 的 comspec 处理同因）。
  std::wstring line;
  wchar_t sysdir[MAX_PATH];
  UINT sl = GetSystemDirectoryW(sysdir, MAX_PATH);
  if (sl > 0 && sl < MAX_PATH) {
    line.assign(sysdir, sl);
    line += L"\\cmd.exe /c ";
  } else {
    line = L"cmd.exe /c ";
  }
  CxxGuard<std::wstring> gline(vm, &line);
  size_t plen = line.size();
  line.resize(plen + (size_t)wn - 1);
  if (MultiByteToWideChar(CP_UTF8, 0, cmd->data, (int)cmd->len + 1,
                          line.data() + plen, wn) != wn)
    pyl_error(vm, EXC_VALUE, "subprocess: command contains invalid UTF-8");
  bool useo = (mode & (1 | 8)) != 0, usee = (mode & (2 | 16)) != 0;
  SpawnTmp oo, oe;  // stdout / stderr 重定向（R12：句柄创建即 INVALID_HANDLE_VALUE）
  CxxGuard<SpawnTmp> goo(vm, &oo), goe(vm, &oe);
  SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
  if (useo) {  // 可继承临时文件句柄（捕获读回 / 丢弃即弃）；创建失败必须报错（M31）
    wchar_t dir[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"pl", 0, oo.path) ||
        (oo.h = CreateFileW(oo.path, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, &sa,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE)
      pyl_error(vm, EXC_IO, "subprocess: cannot create temporary stdout file");
  }
  if (usee) {
    wchar_t dir[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"pl", 0, oe.path) ||
        (oe.h = CreateFileW(oe.path, GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ, &sa,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) == INVALID_HANDLE_VALUE)
      pyl_error(vm, EXC_IO, "subprocess: cannot create temporary stderr file");
  }
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);
  bool use_handles = useo || usee;
  if (use_handles) {
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = useo ? oo.h : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = usee ? oe.h : GetStdHandle(STD_ERROR_HANDLE);
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  }
  // 捕获/丢弃（无 console 输出需求）或显式隐藏 → 不建新窗；纯直通 → 共享父console（CPython os.system 行为）
  DWORD flags = (use_handles || (mode & 4)) ? CREATE_NO_WINDOW : 0;
  // 自定义环境块是 UTF-16，必须带 CREATE_UNICODE_ENVIRONMENT，否则系统按 ANSI
  // 解释并对宽字符块报 ERROR_INVALID_PARAMETER (87)。
  flags |= CREATE_UNICODE_ENVIRONMENT;
  // env 给出时整体替换环境块（"K=V\0...\0\0"）；CxxGuard 管内存，含转换失败路径。
  std::wstring envblock;
  CxxGuard<std::wstring> genv(vm, &envblock);
  LPVOID env_ptr = nullptr;
  if (env && env->set) {
    // CreateProcessW 要求环境块按名称（不区分大小写）排序。
    std::vector<std::wstring> evs;
    CxxGuard<std::vector<std::wstring>> gevs(vm, &evs);
    for (const std::string& e : env->entries) {
      wchar_t* we = pyl_u8_to_wide(e.data(), (uint32_t)e.size());
      if (!we) pyl_error(vm, EXC_VALUE, "subprocess: bad environment entry");
      evs.emplace_back(we);
      free(we);
      we = nullptr;  // R12：规范 §8 释放后置空
    }
    std::sort(evs.begin(), evs.end(), [](const std::wstring& a, const std::wstring& b) {
      return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    for (const std::wstring& w : evs) {
      envblock.append(w);
      envblock.push_back(0);
    }
    envblock.push_back(0);
    env_ptr = (LPVOID)envblock.data();
  }
  int64_t rc = -1;
  // 无重定向不继承任何句柄；有重定向时用句柄白名单只继承显式标准句柄（M31）
  BOOL inherit = use_handles ? TRUE : FALSE;
  STARTUPINFOEXW siEx;
  memset(&siEx, 0, sizeof(siEx));
  STARTUPINFOW* psi = &si;
  SubAttrListHold attr;
  CxxGuard<SubAttrListHold> gattr(vm, &attr);
  DWORD cp_flags = flags;
  if (use_handles) {
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &asz);
    if (!asz) pyl_error(vm, EXC_RUNTIME, "subprocess: attribute list size failed");
    attr.p = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(asz);
    if (!attr.p) {
      vm.gc.oom_pending = 1;
      pyl_throw_oom(vm, asz);
    }
    if (!InitializeProcThreadAttributeList(attr.p, 1, 0, &asz))
      pyl_error(vm, EXC_RUNTIME, "subprocess: attribute list init failed");
    attr.init = true;
    HANDLE inherit_list[5];
    DWORD inherit_n = 0;
    auto add_handle = [&](HANDLE h) {
      if (!h || h == INVALID_HANDLE_VALUE) return;
      // 句柄列表只允许可继承的真实句柄：未设 HANDLE_FLAG_INHERIT 的 std 句柄与控制台
      // 伪句柄会让 CreateProcessW 报 ERROR_INVALID_PARAMETER。
      DWORD info = 0;
      if (!GetHandleInformation(h, &info) || !(info & HANDLE_FLAG_INHERIT)) return;
      DWORD cmode = 0;
      if (GetConsoleMode(h, &cmode)) return;  // 控制台句柄由子进程共享父控制台，不入白名单
      for (DWORD k = 0; k < inherit_n; k++)
        if (inherit_list[k] == h) return;
      inherit_list[inherit_n++] = h;
    };
    add_handle(si.hStdInput);
    add_handle(si.hStdOutput);
    add_handle(si.hStdError);
    add_handle(oo.h);
    add_handle(oe.h);
    if (!UpdateProcThreadAttribute(attr.p, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit_list,
                                   inherit_n * sizeof(HANDLE), nullptr, nullptr))
      pyl_error(vm, EXC_RUNTIME, "subprocess: handle list setup failed");
    siEx.StartupInfo = si;
    siEx.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    siEx.lpAttributeList = attr.p;
    psi = &siEx.StartupInfo;
    cp_flags |= EXTENDED_STARTUPINFO_PRESENT;
  }
  if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, inherit, cp_flags,
                     env_ptr, nullptr, psi, &pi)) {
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    rc = (int64_t)code;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
  } else {
    DWORD e = GetLastError();
    pyl_error(vm, EXC_IO, "subprocess: CreateProcessW failed (GetLastError=%lu)",
              (unsigned long)e);
  }
  auto readback = [&](HANDLE h) {  // 读回临时文件（句柄以读写打开，seek 0 重读）
    SetFilePointer(h, 0, nullptr, FILE_BEGIN);
    char buf[8192];
    DWORD got;
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0)
      sb.put(vm, buf, got);
    Str* _sb_r = sb.finish(vm, false);
    return _sb_r;
  };
  // 先读回并关闭句柄/删临时文件，再做解码——解码可抛（异常跳过后续 CloseHandle/DeleteFile）；
  // readback 自身的 OOM 异常（sb.put/sb.finish 分配失败）由上方 CxxGuard 登记的属主善后
  Str* rawo = nullptr;  // R12：规范 §8 创建即 nullptr
  Str* rawe = nullptr;
  if (oo.h != INVALID_HANDLE_VALUE) {
    if (mode & 1) rawo = readback(oo.h);
    CloseHandle(oo.h);
    oo.h = INVALID_HANDLE_VALUE;
    if (oo.path[0]) {
      DeleteFileW(oo.path);
      oo.path[0] = 0;
    }
  }
  if (oe.h != INVALID_HANDLE_VALUE) {
    if (mode & 2) rawe = readback(oe.h);
    CloseHandle(oe.h);
    oe.h = INVALID_HANDLE_VALUE;
    if (oe.path[0]) {
      DeleteFileW(oe.path);
      oe.path[0] = 0;
    }
  }
  Value dummy = v_ptrv(pyl_str_new(vm, "", 0, false));
  Value out = rawo ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)rawo->data, rawo->len, enc, errs)
                                 : rawo)
                          : dummy;
  Value errv = rawe ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)rawe->data, rawe->len, enc, errs)
                                 : rawe)
                           : dummy;
  // notupin: out/errv 产自 pyl_codec_decode（不重入）；到元组构造之间无 GC 点
  Value items[3] = {pyl_int(vm, rc), out, errv};
  return v_ptrv(pyl_new_tuple(vm, items, 3));
}
#else
// 平台矩阵：Linux/macOS/BSD
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
static Value pyl_spawn_run(VM& vm, Str*, int64_t, Str*, Str*, const SpawnEnv*) {
  pyl_error(vm, EXC_RUNTIME,
            "subprocess/os.system is not available on iOS (sandbox)");
}
#else
#include <paths.h>
#include <errno.h>
// spawn 重定向临时文件属主（Windows 版 SpawnTmp 同型）：readfd 内 OOM 异常时经清理链善后
// （关 fd + 删临时文件）。正常出口手动关闭/删除后把成员复位，析构即无事可做
// 重定向临时 fd 必须 >=3：若父进程 stdin/stdout/stderr 有已关闭者，mkstemp 可能拿到 0/1/2，
// 子进程先 dup2 一侧会覆写另一侧仍要 dup2 的 fd（L18）；F_DUPFD 抬到 >=3 后再重定向。
static bool spawn_fd_ge3(int* fdp) {
  if (*fdp < 0) return false;
  while (*fdp < 3) {
    int nf = fcntl(*fdp, F_DUPFD, 3);
    if (nf < 0) return false;
    close(*fdp);
    *fdp = nf;
  }
  return true;
}
struct SpawnTmp {
  int fd = -1;
  char path[64] = "";
  ~SpawnTmp() {
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
    if (path[0]) {
      unlink(path);
      path[0] = 0;
    }
  }
};
static Value pyl_spawn_run(VM& vm, Str* cmd, int64_t mode, Str* enc, Str* errs,
                           const SpawnEnv* env) {
  if (memchr(cmd->data, '\0', cmd->len))  // execv 以 C 串收尾：内嵌 NUL 会静默截断命令
    pyl_error(vm, EXC_VALUE, "embedded null character in command");
  bool useo = (mode & (1 | 8)) != 0, usee = (mode & (2 | 16)) != 0;
  SpawnTmp oo, oe;  // stdout / stderr 重定向
  CxxGuard<SpawnTmp> goo(vm, &oo), goe(vm, &oe);
  if (useo) {
    snprintf(oo.path, sizeof(oo.path), "/tmp/pylua_sub_XXXXXX");
    oo.fd = mkstemp(oo.path);
    if (oo.fd < 0) { oo.path[0] = 0; pyl_os_error(vm, errno); }  // guard 负责关另一侧/清路径
    if (!spawn_fd_ge3(&oo.fd)) { int e = errno; pyl_os_error(vm, e); }
  }
  if (usee) {
    snprintf(oe.path, sizeof(oe.path), "/tmp/pylua_sub_XXXXXX");
    oe.fd = mkstemp(oe.path);
    if (oe.fd < 0) { oe.path[0] = 0; pyl_os_error(vm, errno); }
    if (!spawn_fd_ge3(&oe.fd)) { int e = errno; pyl_os_error(vm, e); }
  }
  // env= 整体替换：envp 必须在 fork 前构造——fork 后子进程不得再分配（多线程下 malloc 锁
  // 可死锁；审计-11 H15）。字符串本体在 fork 的 COW 副本里，子进程只填指针数组。
  char** envp = nullptr;
  if (env && env->set) {
    size_t n = env->entries.size();
    envp = (char**)malloc((n + 1) * sizeof(char*));
    if (!envp) {
      vm.gc.oom_pending = 1;
      pyl_throw_oom(vm, (n + 1) * sizeof(char*));
    }
    for (size_t i = 0; i < n; i++) envp[i] = const_cast<char*>(env->entries[i].c_str());
    envp[n] = nullptr;
  }
  pid_t pid = fork();
  if (pid < 0) {
    free(envp);
    pyl_os_error(vm, errno);  // 原实现落到 waitpid(-1) 把 status=0 误判为成功
  }
  if (pid == 0) {  // 子：重定向后 exec（失败 _exit 127）
    if (useo) {
      dup2(oo.fd, STDOUT_FILENO);
      if (oo.fd != STDOUT_FILENO) close(oo.fd);  // 子进程不继承临时文件 fd
    }
    if (usee) {
      dup2(oe.fd, STDERR_FILENO);
      if (oe.fd != STDERR_FILENO) close(oe.fd);
    }
    if (envp) {
      char* argv[] = {(char*)"sh", (char*)"-c", cmd->data, (char*)nullptr};
      execve(_PATH_BSHELL, argv, envp);
    } else {
      execl(_PATH_BSHELL, "sh", "-c", cmd->data, (char*)nullptr);
    }
    _exit(127);
  }
  free(envp);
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
    SbGuard sbg(vm, sb);
    while ((got = read(fd, buf, sizeof(buf))) > 0) sb.put(vm, buf, (uint32_t)got);
    Str* _sb_r = sb.finish(vm, false);
    return _sb_r;
  };
  // out/errv 仅存 C 局部直到元组构造；其间只有读回/解码/关句柄（不跑用户代码）——没有GC 点，无需 pin。
  // readfd 自身的 OOM 异常（sb.put/sb.finish 分配失败）由上方 CxxGuard 登记的属主善后
  Str* rawo = nullptr;
  Str* rawe = nullptr;
  if (oo.fd >= 0) {
    if (mode & 1) rawo = readfd(oo.fd);
    close(oo.fd);
    oo.fd = -1;
    if (oo.path[0]) {
      unlink(oo.path);
      oo.path[0] = 0;
    }
  }
  if (oe.fd >= 0) {
    if (mode & 2) rawe = readfd(oe.fd);
    close(oe.fd);
    oe.fd = -1;
    if (oe.path[0]) {
      unlink(oe.path);
      oe.path[0] = 0;
    }
  }
  // 句柄已关/临时文件已删，再解码（编码错误异常不再泄漏 fd/文件）
  Value dummy = v_ptrv(pyl_str_new(vm, "", 0, false));
  Value out = rawo ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)rawo->data, rawo->len, enc, errs)
                                 : rawo)
                          : dummy;
  Value errv = rawe ? v_ptrv(enc ? pyl_codec_decode(vm, (const uint8_t*)rawe->data, rawe->len, enc, errs)
                                 : rawe)
                           : dummy;
  // notupin: out/errv 产自 pyl_codec_decode（不重入）；到元组构造之间无 GC 点
  Value items[3] = {pyl_int(vm, rc), out, errv};
  return v_ptrv(pyl_new_tuple(vm, items, 3));
}
#endif  // TARGET_OS_IPHONE
#endif  // _WIN32 / POSIX
// 路径边界层前向声明
#ifdef _WIN32
static std::wstring path_wide(Str* p);
#else
static std::string path_narrow(Str* p);
#endif
static Value os_remove(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "remove expects str");
  Str* p = (Str*)v_ptr(ARG(0));
  if (memchr(p->data, '\0', p->len))
    pyl_error(vm, EXC_VALUE, "remove(): embedded null character in path");
#ifdef _WIN32
  std::wstring wp = path_wide(p);
  CxxGuard<std::wstring> gwp(vm, &wp);
  if (_wremove(wp.c_str()) != 0) {
    // Windows：句柄未关闭时删除可能失败，仅权限/占用失败时触发一次 gc_full 重试
    if (errno == EACCES || errno == EBUSY || errno == EPERM) {
      gc_full(vm);
      if (_wremove(wp.c_str()) == 0) return VAL_NONE;
    }
    pyl_os_error(vm, errno, p);
  }
#else
  if (unlink(path_narrow(p).c_str()) != 0)
    pyl_os_error(vm, errno, p);
#endif
  return VAL_NONE;
}
static Value os_chdir(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs; NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "chdir expects str");
  Str* p = (Str*)v_ptr(ARG(0));
  if (memchr(p->data, '\0', p->len))
    pyl_error(vm, EXC_VALUE, "chdir(): embedded null character in path");
#ifdef _WIN32
  if (_wchdir(path_wide(p).c_str()) != 0)
#else
  if (chdir(path_narrow(p).c_str()) != 0)
#endif
    pyl_os_error(vm, errno, p);
  return VAL_NONE;
}

static Value os_raw_stat(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs; NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "stat expects str");
  Str* p = (Str*)v_ptr(ARG(0));
  if (memchr(p->data, '\0', p->len))
    pyl_error(vm, EXC_VALUE, "stat(): embedded null character in path");
#ifdef _WIN32
  struct _stat64 st;
  if (_wstat64(path_wide(p).c_str(), &st) != 0)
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
  // 超 int48 字段（巨文件 st_size 等）经 pyl_int 落堆 Int64
  return v_ptrv(pyl_new_tuple(vm, t, 10));
}

static Value os_utime(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs; NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "utime expects str path");
  Str* p = (Str*)v_ptr(ARG(0));
  if (memchr(p->data, '\0', p->len))
    pyl_error(vm, EXC_VALUE, "utime(): embedded null character in path");
#ifdef _WIN32
  struct _utimbuf buf, *bp = nullptr;
#else
  struct utimbuf buf, *bp = nullptr;
#endif
  if (nargs >= 2 && !v_is_none(ARG(1))) {
    // 非 None 的 times 必须是二元组：指针型无效值（如 int/str）此前被静默忽略并改成"当前时间"
    // （审计-11 M12）
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_TUPLE))
      pyl_error(vm, EXC_TYPE, "utime: times must be (atime, mtime) tuple or None");
    Tuple* t = (Tuple*)v_ptr(ARG(1));
    if (t->len != 2) pyl_error(vm, EXC_TYPE, "utime: times must be a 2-tuple");
    double at, mt;
    if (!v_as_double_chk(vm, t->items[0], &at) || !v_as_double_chk(vm, t->items[1], &mt))
      pyl_error(vm, EXC_TYPE, "utime: times must be numbers");
    // 浮点→time_t 越界/NaN 是 UB：先界检（±9.2e18 覆盖 64 位 time_t）
    if (!(at == at) || at < -9.2e18 || at > 9.2e18 ||
        !(mt == mt) || mt < -9.2e18 || mt > 9.2e18)
      pyl_error(vm, EXC_OVERFLOW, "utime: times out of range");
    buf.actime = (time_t)at;
    buf.modtime = (time_t)mt;
    bp = &buf;
  }
#ifdef _WIN32
  if (_wutime(path_wide(p).c_str(), bp) != 0)
#else
  if (utime(path_narrow(p).c_str(), bp) != 0)
#endif
    pyl_os_error(vm, errno, p);
  return VAL_NONE;
}

// ---------------- json ----
// 桥职责：PyLua 值 ↔ yyjson 树互转
// yyjson.h 的 inline 实现里有 alc.free(...) 成员调用：mimalloc-override.h 的 free(p)
// 宏会把两参调用误判成宏参数。这里只在本头解析期临时撤掉 free 宏。
#pragma push_macro("free")
#undef free
#include "yyjson.h"  // third_party/yyjson（两文件直接检入；build.sh -Ithird_party/yyjson）
#pragma pop_macro("free")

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

// yyjson 树 → PyLua 值（显式栈迭代，不受 C 栈深度限制；转换期不跑用户代码、无 safepoint）
static Value json_from_yy(VM& vm, yyjson_val* node) {
  struct FromYYFrame {
    uint8_t kind = 0;  // 0=待求值节点 1=数组 2=对象
    yyjson_val* node = nullptr;
    List* list = nullptr;
    Dict* dict = nullptr;
    yyjson_val* arr_next = nullptr;
    size_t arr_rem = 0;
    yyjson_obj_iter it{};
    Str* pending_key = nullptr;
  };
  std::vector<FromYYFrame> st;
  CxxGuard<std::vector<FromYYFrame>> gst(vm, &st);
  auto prim = [&](yyjson_val* n) -> Value {
    switch (yyjson_get_type(n)) {
      case YYJSON_TYPE_NULL: return VAL_NONE;
      case YYJSON_TYPE_BOOL: return yyjson_get_bool(n) ? VAL_TRUE : VAL_FALSE;
      case YYJSON_TYPE_RAW: {
        const char* r = yyjson_get_raw(n);
        size_t rl = yyjson_get_len(n);
        bool ok;
        BigInt* b = bi_from_dec(vm, r, (uint32_t)rl, &ok);
        if (ok) return bi_canonical(vm, b);
        double d;  // 超界浮点（如 1e999）→ double（inf；CPython 同型）
        if (str_to_double(r, (uint32_t)rl, &d)) return v_dblv(d);
        pyl_error(vm, EXC_VALUE, "json: invalid number");
      }
      case YYJSON_TYPE_NUM: {
        switch (yyjson_get_subtype(n)) {
          case YYJSON_SUBTYPE_UINT: {
            uint64_t u = yyjson_get_uint(n);
            if (u <= (uint64_t)INT64_MAX) return pyl_int(vm, (int64_t)u);
            char buf[24];  // > i64max 的 u64 → bigint
            snprintf(buf, sizeof(buf), "%llu", (unsigned long long)u);
            bool ok;
            BigInt* b = bi_from_dec(vm, buf, (uint32_t)strlen(buf), &ok);
            return bi_canonical(vm, b);
          }
          case YYJSON_SUBTYPE_SINT: return pyl_int(vm, yyjson_get_sint(n));
          default: return v_dblv(yyjson_get_real(n));
        }
      }
      case YYJSON_TYPE_STR:
        return v_ptrv(pyl_str_new(vm, yyjson_get_str(n), yyjson_get_len(n), false));
      default:
        pyl_error(vm, EXC_VALUE, "json: invalid value");
    }
  };
  FromYYFrame root;
  root.node = node;
  st.push_back(root);
  Value ret = VAL_NONE;
  bool ret_ready = false;
  while (!st.empty()) {
    FromYYFrame& fr = st.back();
    if (fr.kind == 0) {
      yyjson_val* n = fr.node;
      int tp = yyjson_get_type(n);
      if (tp == YYJSON_TYPE_ARR) {
        List* l = pyl_new_list(vm);
        st.pop_back();
        FromYYFrame nf;
        nf.kind = 1;
        nf.list = l;
        nf.arr_next = yyjson_arr_get_first(n);
        nf.arr_rem = yyjson_arr_size(n);
        st.push_back(nf);
        continue;
      }
      if (tp == YYJSON_TYPE_OBJ) {
        Dict* d = pyl_new_dict(vm);
        st.pop_back();
        FromYYFrame nf;
        nf.kind = 2;
        nf.dict = d;
        yyjson_obj_iter_init(n, &nf.it);
        st.push_back(nf);
        continue;
      }
      ret = prim(n);
      st.pop_back();
      ret_ready = true;
      continue;
    }
    if (fr.kind == 1) {
      if (ret_ready) {
        list_push(vm, fr.list, ret);
        ret_ready = false;
      }
      if (!fr.arr_next || fr.arr_rem == 0) {
        ret = v_ptrv(fr.list);
        st.pop_back();
        ret_ready = true;
        continue;
      }
      yyjson_val* child = fr.arr_next;
      fr.arr_next = unsafe_yyjson_get_next(child);
      fr.arr_rem--;
      FromYYFrame cf;
      cf.node = child;
      st.push_back(cf);
      continue;
    }
    if (ret_ready) {
      dict_set(vm, ::pyl::root_arg(vm, fr.dict), v_ptrv(fr.pending_key), ret);
      ret_ready = false;
      fr.pending_key = nullptr;
    }
    yyjson_val* key = yyjson_obj_iter_next(&fr.it);
    if (!key) {
      ret = v_ptrv(fr.dict);
      st.pop_back();
      ret_ready = true;
      continue;
    }
    fr.pending_key = pyl_str_new(vm, yyjson_get_str(key), yyjson_get_len(key), false);
    yyjson_val* val = yyjson_obj_iter_get_val(key);
    FromYYFrame cf;
    cf.node = val;
    st.push_back(cf);
  }
  return ret;
}

// PyLua 值 → yyjson mut 树（全部经拷贝构造：strncpy/rawncpy——doc 为 C 内存，GC 不可见，不得零拷贝引用 GC Str；strvalue/迭代可重入脚本 → 每层 pin）v0.11 dumps 三档：ctx.default= 钩子（不可序列化类型接管）/ 循环引用检测（list/dict，替代静默 null——tuple 不可变不作环根，同 serialize 口径）/ sort_keys。
struct JCtx {
  Value deflt = VAL_NONE;             // default= 钩子（T_FUNCTION/T_NATIVE）
  bool has_default = false;
  bool sort_keys = false;
  bool allow_nan = true;              // CPython：默认输出 NaN/Infinity；False 则 ValueError
  bool skipkeys = false;
  bool check_circular = true;
  std::unordered_set<uint64_t> active;  // 递归在栈容器 uid（循环检测；地址跨搬不稳定）
};
static yyjson_mut_val* jy_chk(VM& vm, yyjson_mut_val* v) {
  if (!v) pyl_error(vm, EXC_MEMORY, "json: out of memory");  // M32：嵌套节点 OOM 必须显式报错
  return v;
}
static void jy_ok(VM& vm, bool ok) {
  if (!ok) pyl_error(vm, EXC_MEMORY, "json: out of memory");
}
static yyjson_mut_val* json_to_yy(VM& vm, yyjson_mut_doc* doc, Value v, int depth, JCtx& ctx) {
  if (depth > 1024) pyl_error(vm, EXC_VALUE, "json: too deeply nested");
  if (v == VAL_NONE) return jy_chk(vm, yyjson_mut_null(doc));
  if (v == VAL_TRUE) return jy_chk(vm, yyjson_mut_true(doc));
  if (v == VAL_FALSE) return jy_chk(vm, yyjson_mut_false(doc));
  if (v_is_double(v)) {
    double d = v_dbl(v);
    if (d != d || d == HUGE_VAL || d == -HUGE_VAL) {
      if (!ctx.allow_nan)
        pyl_error(vm, EXC_VALUE, "Out of range float values are not JSON compliant");
      const char* lit = (d != d) ? "NaN" : (d == HUGE_VAL ? "Infinity" : "-Infinity");
      return jy_chk(vm, yyjson_mut_rawncpy(doc, lit, strlen(lit)));
    }
    Str* r = dbl_repr(vm, d);  // 沿用既有浮点口径（非 yyjson dtoa）
    yyjson_mut_val* out = jy_chk(vm, yyjson_mut_rawncpy(doc, r->data, r->len));
    return out;
  }
  int64_t i;
  if (v_as_int64(vm, v, &i)) return jy_chk(vm, yyjson_mut_int(doc, i));  // int48 + Int64 全域
  if (v_is_bigint(v)) {
    Str* r = bi_to_str(vm, (BigInt*)v_ptr(v));
    yyjson_mut_val* out = jy_chk(vm, yyjson_mut_rawncpy(doc, r->data, r->len));
    return out;
  }
  if (!v_is_ptr(v)) return jy_chk(vm, yyjson_mut_null(doc));
  // dict / list / tuple 子类实例：按载荷编码（CPython：json 把它们当作裸容器）。
  PinGuard pins(vm, v);  // pinlocal: 原 owner 由 pins 保活；下方 v 改为 payload 并由 LocalPin 更新
  v = pyl_payload(vm, v, 0xFF);
  LocalPin pin(vm, v);  // v 跨下方各分支的重入（__json__/default/__str__ 钩子、递归）自动更新
  GCObject* o = v_ptr(v);
  yyjson_mut_val* out = nullptr;
  switch (o->tt) {
    case T_STR: {
      Str* s = (Str*)o;
      out = jy_chk(vm, yyjson_mut_strncpy(doc, s->data, s->len));
      break;
    }
    case T_LIST: case T_TUPLE: {
      if (ctx.check_circular && ctx.active.count(gc_obj_uid(vm, o)))
        pyl_error(vm, EXC_VALUE, "Circular reference detected");
      if (o->tt == T_LIST && ctx.check_circular) ctx.active.insert(gc_obj_uid(vm, o));
      out = jy_chk(vm, yyjson_mut_arr(doc));
      // list/tuple 本体会随递归搬迁：每轮从 pin 槽重取 v/o，items/size 不缓存跨轮。
      for (uint32_t k = 0;; k++) {
        GCObject* o2 = v_ptr(v);
        if (!o2) break;
        Value e;
        if (o2->tt == T_LIST) {
          List* l = (List*)o2;
          if (k >= l->size) break;
          e = l->items[k];
        } else if (o2->tt == T_TUPLE) {
          Tuple* tp = (Tuple*)o2;
          if (k >= tp->len) break;
          e = tp->items[k];
        } else {
          break;
        }
        jy_ok(vm, yyjson_mut_arr_add_val(out, json_to_yy(vm, doc, e, depth + 1, ctx)));
      }
      { GCObject* o2 = v_ptr(v); if (o2 && o2->tt == T_LIST && ctx.check_circular) ctx.active.erase(gc_obj_uid(vm, o2)); }
      break;
    }
    case T_DICT: {
      GCObject* od = v_ptr(v);
      if (!od || od->tt != T_DICT) break;
      if (ctx.check_circular && ctx.active.count(gc_obj_uid(vm, od)))  // ② 循环引用（同 list）
        pyl_error(vm, EXC_VALUE, "Circular reference detected");
      if (ctx.check_circular) ctx.active.insert(gc_obj_uid(vm, od));
      out = jy_chk(vm, yyjson_mut_obj(doc));
      if (!ctx.sort_keys) {
        for (uint32_t k = 0;; k++) {
          GCObject* oc = v_ptr(v);
          if (!oc || oc->tt != T_DICT) break;
          Dict* d = (Dict*)oc;
          if (k >= d->esize) break;
          Value kv0 = d->entries[k].k;  // 位级先拷贝：strvalue 重入（用户 __str__）可
          if (kv0 == VAL_UNDEF) continue;  // rehash/增删——重入后 entries 下标 k 不可信
          if (!((v_is_ptr(kv0) && v_ptr(kv0)->tt == T_STR) || v_is_int(kv0) ||
                v_is_double(kv0) || v_is_bool(kv0) || v_is_none(kv0))) {
            if (ctx.skipkeys) continue;
            pyl_error(vm, EXC_TYPE, "keys must be str, int, float, bool or None, not %s",
                      pyl_type_name(vm, kv0));
          }
          LocalPin kpin(vm, kv0);  // 键随搬迁自动更新
          Str* ks = pyl_strvalue(vm, kv0);  // 键 str 化（可重入脚本）
          yyjson_mut_val* kv = jy_chk(vm, yyjson_mut_strncpy(doc, ks->data, ks->len));
          // 值经 dict_get 重取（键对象位级不变=同键，取现值位；键被重入删除 → 跳过——dict_get 重验+restart 同型，CPython 迭代中增删的宽松近似）
          Value cur;
          GCObject* oc2 = v_ptr(v);
          if (!oc2 || oc2->tt != T_DICT) break;
          bool live = dict_get(vm, ::pyl::root_arg(vm, (Dict*)oc2), kv0, &cur);
          yyjson_mut_val* vv = live ? json_to_yy(vm, doc, cur, depth + 1, ctx) : nullptr;
          if (vv) jy_ok(vm, yyjson_mut_obj_add(out, kv, vv));
        }
      } else {  // ③ sort_keys：键 str 化后按字典序。
        RootScope scope(vm);
        struct KV { Str* k; RootScope::Slot key; };
        std::vector<KV> kvs;
        CxxGuard<std::vector<KV>> gkvs(vm, &kvs);  // 值递归/strvalue 重入可抛异常
        {
          GCObject* oc = v_ptr(v);
          kvs.reserve(oc && oc->tt == T_DICT ? ((Dict*)oc)->elive : 0);
        }
        for (uint32_t k = 0;; k++) {
          GCObject* oc = v_ptr(v);
          if (!oc || oc->tt != T_DICT) break;
          Dict* dcur = (Dict*)oc;
          if (k >= dcur->esize) break;
          Value kv0 = dcur->entries[k].k;  // 位级先拷贝（同上：重入后下标失效）
          if (kv0 == VAL_UNDEF) continue;
          if (!((v_is_ptr(kv0) && v_ptr(kv0)->tt == T_STR) || v_is_int(kv0) ||
                v_is_double(kv0) || v_is_bool(kv0) || v_is_none(kv0))) {
            if (ctx.skipkeys) continue;
            pyl_error(vm, EXC_TYPE, "keys must be str, int, float, bool or None, not %s",
                      pyl_type_name(vm, kv0));
          }
          RootScope::Slot ks0 = scope.slot(kv0);  // 原键先钉（重入可删键+GC）
          Str* ks = pyl_strvalue(vm, kv0);
          scope.pin(v_ptrv(ks));
          kvs.push_back({ks, ks0});
        }
        std::sort(kvs.begin(), kvs.end(), [](const KV& a, const KV& b) {
          uint32_t n = a.k->len < b.k->len ? a.k->len : b.k->len;
          int c = memcmp(a.k->data, b.k->data, n);
          return c != 0 ? c < 0 : a.k->len < b.k->len;
        });
        for (auto& e2 : kvs) {
          GCObject* oc = v_ptr(v);
          if (!oc || oc->tt != T_DICT) break;
          Value cur;
          if (!dict_get(vm, ::pyl::root_arg(vm, (Dict*)oc), scope.get(e2.key), &cur)) continue;  // 键被重入删除 → 跳过
          yyjson_mut_val* key = jy_chk(vm, yyjson_mut_strncpy(doc, e2.k->data, e2.k->len));
          yyjson_mut_val* vv = json_to_yy(vm, doc, cur, depth + 1, ctx);
          jy_ok(vm, yyjson_mut_obj_add(out, key, vv));
        }
      }
      { GCObject* oc = v_ptr(v); if (oc && oc->tt == T_DICT && ctx.check_circular) ctx.active.erase(gc_obj_uid(vm, oc)); }
      break;
    }
    default: {
      // ② default 钩子或 TypeError（v 自身由函数入口的 PinGuard 保活——原两处"回写保活槽"是同值重写，等价空操作）
      RootScope scope(vm);
      if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Value hj = type_find_attr(vm, ((Instance*)v_ptr(v))->type, pyl_str_c(vm, "__json__"));
        if (hj != VAL_UNDEF) {
          Value r = pyl_call(vm, hj, &v, 1);
          if (r == v)
            pyl_error(vm, EXC_VALUE, "__json__() returned self (infinite recursion)");
          // 回调产物跨递归继续使用——真正需要根的就是这一种
          scope.pin(r);
          out = json_to_yy(vm, doc, r, depth + 1, ctx);
          break;
        }
      }
      if (ctx.has_default) {
        Value dv = pyl_call(vm, ctx.deflt, &v, 1);
        scope.pin(dv);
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

// 纯内建对象图判定：可走显式栈迭代编码（不跑用户钩子/不重入，因而无搬迁风险）
static bool json_plain_tree(VM& vm, Value root) {
  std::vector<Value> st;
  std::unordered_set<GCObject*> seen;
  st.push_back(root);
  while (!st.empty()) {
    Value v = st.back();
    st.pop_back();
    if (v == VAL_NONE || v == VAL_TRUE || v == VAL_FALSE || v_is_double(v) || v_is_bigint(v))
      continue;
    int64_t iv = 0;
    if (v_as_int64(vm, v, &iv)) continue;
    if (!v_is_ptr(v)) return false;
    GCObject* o = v_ptr(v);
    if (o->tt == T_STR) continue;
    if (o->tt == T_LIST || o->tt == T_TUPLE) {
      if (!seen.insert(o).second) return false;  // 共享/环：回退递归路径保持原语义
      if (o->tt == T_LIST) {
        List* l = (List*)o;
        for (uint32_t i = 0; i < l->size; i++) st.push_back(l->items[i]);
      } else {
        Tuple* t = (Tuple*)o;
        for (uint32_t i = 0; i < t->len; i++) st.push_back(t->items[i]);
      }
      continue;
    }
    if (o->tt == T_DICT) {
      if (!seen.insert(o).second) return false;
      Dict* d = (Dict*)o;
      for (uint32_t i = 0; i < d->esize; i++) {
        Entry& e = d->entries[i];
        if (e.k == VAL_UNDEF) continue;
        Value k = e.k;
        if (!((v_is_ptr(k) && v_ptr(k)->tt == T_STR) || v_is_int(k) || v_is_double(k) ||
              v_is_bool(k) || v_is_none(k)))
          return false;
        st.push_back(e.v);
      }
      continue;
    }
    return false;
  }
  return true;
}

// 纯内建对象图编码：显式帧栈，支持任意深度（无 1024 递归上限/C 栈风险）
static yyjson_mut_val* json_to_yy_iter(VM& vm, yyjson_mut_doc* doc, Value root, JCtx& ctx) {
  struct Frame {
    uint8_t kind = 0;  // 0=待求值值 1=list/tuple 2=dict
    Value v = VAL_NONE;
    yyjson_mut_val* out = nullptr;
    uint32_t idx = 0;
    yyjson_mut_val* key = nullptr;
    uint64_t uid = 0;
    bool active = false;
  };
  std::vector<Frame> st;
  CxxGuard<std::vector<Frame>> gst(vm, &st);
  Frame rf;
  rf.v = root;
  st.push_back(rf);
  yyjson_mut_val* retp = nullptr;
  bool ret_ready = false;
  while (!st.empty()) {
    Frame& fr = st.back();
    if (fr.kind == 0) {
      Value v = fr.v;
      if (!v_is_ptr(v)) {
        retp = json_to_yy(vm, doc, v, 0, ctx);
        st.pop_back();
        ret_ready = true;
        continue;
      }
      GCObject* o = v_ptr(v);
      if (o->tt == T_LIST || o->tt == T_TUPLE) {
        uint64_t uid = 0;
        if (ctx.check_circular) {
          uid = gc_obj_uid(vm, o);
          if (ctx.active.count(uid))
            pyl_error(vm, EXC_VALUE, "Circular reference detected");
        }
        bool active_added = ctx.check_circular && o->tt == T_LIST;
        if (active_added) ctx.active.insert(uid);
        yyjson_mut_val* arr = jy_chk(vm, yyjson_mut_arr(doc));
        st.pop_back();
        Frame nf;
        nf.kind = 1;
        nf.v = v;
        nf.out = arr;
        nf.uid = uid;
        nf.active = active_added;
        st.push_back(nf);
        continue;
      }
      if (o->tt == T_DICT) {
        uint64_t uid = 0;
        if (ctx.check_circular) {
          uid = gc_obj_uid(vm, o);
          if (ctx.active.count(uid))
            pyl_error(vm, EXC_VALUE, "Circular reference detected");
          ctx.active.insert(uid);
        }
        yyjson_mut_val* obj = jy_chk(vm, yyjson_mut_obj(doc));
        st.pop_back();
        Frame nf;
        nf.kind = 2;
        nf.v = v;
        nf.out = obj;
        nf.uid = uid;
        nf.active = ctx.check_circular;
        st.push_back(nf);
        continue;
      }
      retp = json_to_yy(vm, doc, v, 0, ctx);
      st.pop_back();
      ret_ready = true;
      continue;
    }
    if (fr.kind == 1) {
      if (ret_ready) {
        jy_ok(vm, yyjson_mut_arr_add_val(fr.out, retp));
        ret_ready = false;
      }
      GCObject* o = v_ptr(fr.v);
      uint32_t n = o->tt == T_LIST ? ((List*)o)->size : ((Tuple*)o)->len;
      if (fr.idx >= n) {
        if (fr.active) ctx.active.erase(fr.uid);
        retp = fr.out;
        st.pop_back();
        ret_ready = true;
        continue;
      }
      Value e = o->tt == T_LIST ? ((List*)o)->items[fr.idx] : ((Tuple*)o)->items[fr.idx];
      fr.idx++;
      Frame cf;
      cf.v = e;
      st.push_back(cf);
      continue;
    }
    if (ret_ready) {
      jy_ok(vm, yyjson_mut_obj_add(fr.out, fr.key, retp));
      ret_ready = false;
      fr.key = nullptr;
    }
    GCObject* o = v_ptr(fr.v);
    Dict* d = (Dict*)o;
    bool found = false;
    Value ekey = VAL_NONE, eval = VAL_NONE;
    while (fr.idx < d->esize) {
      Entry& e = d->entries[fr.idx++];
      if (e.k == VAL_UNDEF) continue;
      ekey = e.k;
      eval = e.v;
      found = true;
      break;
    }
    if (!found) {
      if (fr.active) ctx.active.erase(fr.uid);
      retp = fr.out;
      st.pop_back();
      ret_ready = true;
      continue;
    }
    Str* ks = (v_is_ptr(ekey) && v_ptr(ekey)->tt == T_STR) ? (Str*)v_ptr(ekey)
                                                          : pyl_strvalue(vm, ekey);
    fr.key = jy_chk(vm, yyjson_mut_strncpy(doc, ks->data, ks->len));
    Frame cf;
    cf.v = eval;
    st.push_back(cf);
  }
  return retp;
}

// dumps(obj, *, default=None, indent=None, ensure_ascii=True, sort_keys=False) v0.11 三档
static Value js_dumps(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NA1();
  JCtx ctx;
  // default 回调存在 JCtx 结构里：pdef 只保活、不更新这份副本。T_FUNCTION/T_BOUND 可搬，
  // 钩子调用后 ctx.deflt 会陈旧——用 LocalPin 挂地址，GC 就地写回（同 pyl.h LocalPin 口径）。
  LocalPin lp_deflt(vm, ctx.deflt);
  PinGuard pdef(vm, VAL_NONE);  // default 回调跨 抛错窗保活；槽在 entry_top 之下，落点必重抛时析构跳过即无残留（自愈）
  PinGuard psep_item(vm, VAL_NONE), psep_key(vm, VAL_NONE);
  yyjson_write_flag wflg = 0;
  bool has_sep = false;
  Str* sep_item = nullptr;
  Str* sep_key = nullptr;
  if (kw) {
    auto KWD = [&]() -> Handle<Dict> { return kw; };
    Value v;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "separators"), &v) && !v_is_none(v)) {
      uint32_t n = 0;
      Value* items = nullptr;
      if (v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE) {
        items = ((Tuple*)v_ptr(v))->items;
        n = ((Tuple*)v_ptr(v))->len;
      } else if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
        items = ((List*)v_ptr(v))->items;
        n = ((List*)v_ptr(v))->size;
      } else {
        pyl_error(vm, EXC_TYPE, "separators must be a tuple or list");
      }
      if (n != 2 || !(v_is_ptr(items[0]) && v_ptr(items[0])->tt == T_STR) ||
          !(v_is_ptr(items[1]) && v_ptr(items[1])->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "separators must be a 2-tuple of strings");
      has_sep = true;
      sep_item = (Str*)v_ptr(items[0]);
      sep_key = (Str*)v_ptr(items[1]);
      psep_item.rebind(items[0]);
      psep_key.rebind(items[1]);
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "default"), &v) && !v_is_none(v)) {
      bool ok = false;
      if (v_is_ptr(v)) {
        switch (v_ptr(v)->tt) {
          case T_NATIVE: case T_FUNCTION: case T_BOUND: case T_TYPE: case T_LRU:
            ok = true; break;
          case T_WRAPPER:
            ok = ((Wrapper*)v_ptr(v))->kind == W_STATICMETHOD; break;
          case T_INSTANCE:
            ok = type_find_attr(vm, ((Instance*)v_ptr(v))->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF;
            break;
          default: break;
        }
      }
      if (!ok) pyl_error(vm, EXC_TYPE, "default must be callable");
      ctx.deflt = v;
      ctx.has_default = true;
      pdef.rebind(v);
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "indent"), &v) && !v_is_none(v)) {
      int64_t n;
      if (!v_as_int64(vm, v, &n) || (n != 2 && n != 4))
        pyl_error(vm, EXC_VALUE, "indent must be None, 2 or 4 (yyjson flag form)");
      wflg |= n == 2 ? YYJSON_WRITE_PRETTY_TWO_SPACES : YYJSON_WRITE_PRETTY;
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "ensure_ascii"), &v)) {
      // CPython 收 bool；此处宽松收 truthy——False/None 即关转义
      if (!v_truthy_raw(v)) wflg &= ~yyjson_write_flag(YYJSON_WRITE_ESCAPE_UNICODE);
      else wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
    } else {
      wflg |= YYJSON_WRITE_ESCAPE_UNICODE;  // 默认 True（既有 UTF-16 转义口径）
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "sort_keys"), &v) && v_truthy_raw(v))
      ctx.sort_keys = true;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "allow_nan"), &v) && !v_truthy_raw(v))
      ctx.allow_nan = false;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "skipkeys"), &v)) ctx.skipkeys = v_truthy_raw(v);
    if (dict_get_str(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "check_circular"), &v))
      ctx.check_circular = v_truthy_raw(v);
    for (uint32_t i = 0; i < KWD()->esize; i++) {
      Dict* kwc = KWD().operator->();
      Value kk = kwc->entries[i].k;
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* kn = (Str*)v_ptr(kk);
      if (!(str_eq(kn, pyl_str_c(vm, "separators")) || str_eq(kn, pyl_str_c(vm, "default")) ||
            str_eq(kn, pyl_str_c(vm, "indent")) || str_eq(kn, pyl_str_c(vm, "ensure_ascii")) ||
            str_eq(kn, pyl_str_c(vm, "sort_keys")) || str_eq(kn, pyl_str_c(vm, "allow_nan")) ||
            str_eq(kn, pyl_str_c(vm, "skipkeys")) ||
            str_eq(kn, pyl_str_c(vm, "check_circular"))))
        pyl_error(vm, EXC_TYPE, "dumps() got an unexpected keyword argument '%s'", kn->data);
    }
  } else {
    wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
  }
  yyjson_alc alc = yy_alc_of(vm);
  yyjson_mut_doc* doc = yyjson_mut_doc_new(&alc);
  if (!doc) pyl_error(vm, EXC_MEMORY, "json: out of memory");
  // 实参 ARG(0) 在协程栈上本就是根
  Coroutine* volatile dp_co = vm.co;
  CallInfo* volatile dp_ci = vm.co->ci;
  uint32_t volatile dp_top = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_d0 = vm.pause_n;
  uint32_t volatile localpin_n0 = vm.local_pin_n;
  yyjson_mut_doc* volatile dp_doc = doc;
  char* volatile dp_txt = nullptr;
  try {
  yyjson_mut_val* root = (!ctx.sort_keys && json_plain_tree(vm, ARG(0)))
                             ? json_to_yy_iter(vm, doc, ARG(0), ctx)
                             : json_to_yy(vm, doc, ARG(0), 0, ctx);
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
  if (has_sep) {
    // yyjson 不提供自定义分隔符：在字符串外把结构逗号/冒号替换成 separators。
    // 冒号后的既有空格（PRETTY 形态 ": "）先吞掉，再写 key_sep；逗号后的换行/缩进保留。
    std::string out;
    CxxGuard<std::string> gout(vm, &out);
    out.reserve(len + 16);
    bool instr = false, esc = false;
    for (size_t i = 0; i < len; i++) {
      char c = txt[i];
      if (instr) {
        out.push_back(c);
        if (esc) esc = false;
        else if (c == '\\') esc = true;
        else if (c == '"') instr = false;
        continue;
      }
      if (c == '"') { instr = true; out.push_back(c); continue; }
      if (c == ',') { out.append(sep_item->data, sep_item->len); continue; }
      if (c == ':') {
        out.append(sep_key->data, sep_key->len);
        while (i + 1 < len && txt[i + 1] == ' ') i++;
        continue;
      }
      out.push_back(c);
    }
    if (out.size() > 0x7FFFFFFFu)
      pyl_error(vm, EXC_MEMORY, "json: output too large");
    Str* so = pyl_str_new(vm, out.data(), (uint32_t)out.size(), false);
    dp_txt = nullptr;
    (alc.free)(alc.ctx, txt);
    return v_ptrv(so);
  }
  Str* out = pyl_str_raw(vm, txt, (uint32_t)len);
  dp_txt = nullptr;
  (alc.free)(alc.ctx, txt);
  return v_ptrv(out);
  } catch (const PylThrown&) {
    pyl_land_recover(vm, dp_co, dp_ci, dp_top, entry_roots_n, pause_d0,
                     localpin_n0);
    if (dp_doc) yyjson_mut_doc_free(dp_doc);
    if (dp_txt) (alc.free)(alc.ctx, dp_txt);
    std::unordered_set<uint64_t>().swap(ctx.active);
    throw;
  } catch (...) {
    pyl_land_recover(vm, dp_co, dp_ci, dp_top, entry_roots_n, pause_d0,
                     localpin_n0);
    if (dp_doc) yyjson_mut_doc_free(dp_doc);
    if (dp_txt) (alc.free)(alc.ctx, dp_txt);
    std::unordered_set<uint64_t>().swap(ctx.active);
    if (!vm.err_pending)
      pyl_set_pending_error(vm, v_is_ptr(vm.mem_err) ? vm.mem_err
                                                     : pyl_make_exc(vm, EXC_MEMORY, "out of memory"));
    throw PylThrown{};
  }
}

static Value js_loads(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  Str* s = nullptr;  // R12：规范 §8 创建即 nullptr
  if (v_is_memview(ARG(0)))
    pyl_error(vm, EXC_TYPE, "the JSON object must be str, bytes or bytearray, not memoryview");
  if (v_is_byteslike(ARG(0))) {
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
  } else if (v_is_ptr(ARG(0)) &&
             (v_ptr(ARG(0))->tt == T_STR || v_ptr(ARG(0))->tt == T_U32STR)) {
    s = pyl_strvalue(vm, ARG(0));
  } else {
    pyl_error(vm, EXC_TYPE, "the JSON object must be str, bytes or bytearray, not %s",
              pyl_type_name(vm, ARG(0)));
  }
  yyjson_alc alc = yy_alc_of(vm);
  yyjson_read_err err;
  // BIGNUM_AS_RAW：超 i64/u64 的整数与超 double 的浮点保留原文（桥层分流）
  yyjson_doc* doc = yyjson_read_opts(s->data, s->len, YYJSON_READ_BIGNUM_AS_RAW, &alc, &err);
  if (!doc) {
    if (err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION)
      pyl_error(vm, EXC_MEMORY, "json: out of memory");
    pyl_error(vm, EXC_VALUE, "json: %s at position %u", err.msg, (unsigned)err.pos);
  }
  Coroutine* volatile ld_co = vm.co;
  CallInfo* volatile ld_ci = vm.co->ci;
  uint32_t volatile ld_top = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_d0 = vm.pause_n;
  uint32_t volatile localpin_n0 = vm.local_pin_n;
  try {
  Value r = json_from_yy(vm, yyjson_doc_get_root(doc));
  yyjson_doc_free(doc);
  return r;
  } catch (const PylThrown&) {
    pyl_land_recover(vm, ld_co, ld_ci, ld_top, entry_roots_n, pause_d0,
                     localpin_n0);
    yyjson_doc_free(doc);
    throw;
  } catch (...) {
    pyl_land_recover(vm, ld_co, ld_ci, ld_top, entry_roots_n, pause_d0,
                     localpin_n0);
    yyjson_doc_free(doc);
    if (!vm.err_pending)
      pyl_set_pending_error(vm, v_is_ptr(vm.mem_err) ? vm.mem_err
                                                     : pyl_make_exc(vm, EXC_MEMORY, "out of memory"));
    throw PylThrown{};
  }
}

// ---------------- gc 模块 ----

static Value gc_collect(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  gc_full(vm);
  return VAL_NONE;
}
static const char* gc_resize_status_str(uint8_t s) {
  switch (s) {
    case GCRS_IDLE: return "idle";
    case GCRS_APPLIED: return "applied";
    case GCRS_REJECTED: return "rejected";
    case GCRS_OOM: return "oom";
    default: return "unknown";
  }
}
static const char* gc_resize_reason_str(uint8_t r) {
  switch (r) {
    case GCRR_NONE: return "none";
    case GCRR_MANUAL: return "manual";
    case GCRR_GROW: return "grow";
    case GCRR_SHRINK: return "shrink";
    case GCRR_OFF: return "off";
    case GCRR_OOM: return "oom";
    default: return "unknown";
  }
}
static Value gc_stats(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  uint32_t roots_now = vm.co->roots_n;  // 入口快照：不把本函数 root_arg 临时根计入
  Dict* d = pyl_new_dict(vm);
  GC& g = vm.gc;
  mm::HeapStats hs{};
  if (g.heap) hs = g.heap->stats();
  struct Cnt { VM* vm; uint32_t total; uint32_t young; } cnt{&vm, 0, 0};
  if (g.heap) {
    auto cb = [](void* p, GCObject* o) {
      auto* c = static_cast<Cnt*>(p);
      ++c->total;
      if (c->vm->gc.heap->is_young(o)) ++c->young;
    };
    g.heap->for_each_object(cb, &cnt);
  }
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "objects_bytes"),
               pyl_int(vm, (int64_t)(hs.young_used + hs.old_bytes)));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "payload_bytes"), pyl_int(vm, (int64_t)g.payload_bytes));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "payload_peak"), pyl_int(vm, (int64_t)g.payload_peak));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "objects"), pyl_int(vm, cnt.total));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_used"), pyl_int(vm, (int64_t)hs.young_used));
  // young_cap：配置预算（requested 优先）；kernel 实际 Immix 容量另见 young_cap_effective。
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_cap"),
               pyl_int(vm, (int64_t)(g.young_target ? g.young_target : hs.young_capacity)));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_cap_effective"),
               pyl_int(vm, (int64_t)hs.young_capacity));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_objects"), pyl_int(vm, cnt.young));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_requested"),
               pyl_int(vm, (int64_t)(g.young_target ? g.young_target : g.minor_threshold)));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_peak"), pyl_int(vm, (int64_t)hs.young_capacity));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_auto"), g.young_auto ? VAL_TRUE : VAL_FALSE);
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "resize_status"),
               v_ptrv(pyl_str_c(vm, gc_resize_status_str(g.resize_status))));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "last_resize_reason"),
               v_ptrv(pyl_str_c(vm, gc_resize_reason_str(g.resize_reason))));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "resize_count"), pyl_int(vm, g.resize_count));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "survivor_bytes"), pyl_int(vm, (int64_t)hs.promoted_bytes));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_bytes"), pyl_int(vm, (int64_t)hs.old_bytes));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_limit"), pyl_int(vm, (int64_t)g.old_limit_bytes));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "old_limit_hits"), pyl_int(vm, g.old_limit_hits));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_frac_pct"),
               pyl_int(vm, g.minor_frac_pct ? g.minor_frac_pct : 25));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_count"), pyl_int(vm, hs.minor_count));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_count"), pyl_int(vm, hs.major_count));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "moved"), pyl_int(vm, (int64_t)hs.moved_bytes));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "promoted"), pyl_int(vm, (int64_t)hs.promoted_bytes));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "remembered"),
               pyl_int(vm, (int64_t)(g.heap ? g.heap->remembered_count() : 0)));
  {
    uint32_t pool_out = 0, pool_slabs = 0;
    for (uint32_t ci = 0; ci < GC_POOL_CLASSES; ci++) {
      const GcPoolClass& pc = g.pool[ci];
      pool_out += pc.outstanding;
      for (GcPoolSlab* s = pc.slabs; s; s = s->next) pool_slabs++;
    }
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "pool_outstanding"), pyl_int(vm, pool_out));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "pool_slabs"), pyl_int(vm, pool_slabs));
  }
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_scanned"), pyl_int(vm, g.co_scanned));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_skipped"), pyl_int(vm, g.co_skipped));
  {
    size_t co_bytes = 0;
    for (uint32_t i = 0; i < g.co_roots_n; i++) {
      Coroutine* co = (Coroutine*)g.co_roots[i];
      co_bytes += (size_t)co->stacksize * sizeof(Value);
    }
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "co_stack_bytes"), pyl_int(vm, (int64_t)co_bytes));
  }
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_threshold"), pyl_int(vm, (int64_t)g.minor_threshold));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_trigger"), pyl_int(vm, (int64_t)g.young_trigger));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "stepmul_pct"),
               pyl_int(vm, g.stepmul_pct ? g.stepmul_pct : 50));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_fill_pct"),
               pyl_int(vm, g.young_fill_pct ? g.young_fill_pct : 90));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "young_threshold"), pyl_int(vm, (int64_t)g.minor_threshold));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_growth_pct"),
               pyl_int(vm, g.major_growth_pct ? g.major_growth_pct : 200));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_min_minors"),
               pyl_int(vm, g.major_min_minors ? g.major_min_minors : 16));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "major_min_bytes"),
               pyl_int(vm, (int64_t)(g.major_min_bytes ? g.major_min_bytes : (1024 * 1024))));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "minor_since_major"), pyl_int(vm, g.minor_since_major));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "live_bytes_last_major"),
               pyl_int(vm, (int64_t)g.live_bytes_last_major));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "large_obj_max"), pyl_int(vm, 8192));
  {
    uint8_t phase_code = GCS_PAUSE;
    if (g.heap) {
      switch (g.heap->phase()) {
        case mm::Heap::Phase::Idle: case mm::Heap::Phase::MinorMark: phase_code = GCS_PAUSE; break;
        case mm::Heap::Phase::MajorPropagate: phase_code = GCS_PROPAGATE; break;
        case mm::Heap::Phase::MajorAtomic: phase_code = GCS_ATOMIC; break;
        case mm::Heap::Phase::MajorSweep: phase_code = GCS_SWEEP; break;
      }
    }
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "phase"), pyl_int(vm, phase_code));
  }
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "gray"),
               pyl_int(vm, (int64_t)(g.heap ? g.heap->gray_count() : 0)));
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "roots"), pyl_int(vm, roots_now));
  return v_ptrv(d);
}

static Value gc_stress_on(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  vm.gc.stress = 1;
  return VAL_NONE;
}
static Value gc_stress_off(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  vm.gc.stress = 0;
  return VAL_NONE;
}
// 关键区禁 GC：CPython gc.disable/enable/isenabled 同名同口径——禁用期不自动回收，显式 gc.collect 仍执行
static Value gc_disable(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  pyl_gc_disable(vm);
  return VAL_NONE;
}
static Value gc_enable(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  pyl_gc_enable(vm);
  return VAL_NONE;
}
static Value gc_isenabled(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  return pyl_gc_is_disabled(vm) ? VAL_FALSE : VAL_TRUE;
}
static Value gc_set_threshold(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs >= 1) {
    int64_t a = 0;
    if (!v_as_int64(vm, vm.co->stack[args_base], &a))
      pyl_error(vm, EXC_TYPE, "threshold0 must be int (minor fraction %%)");
    if (a < 1) a = 1;
    if (a > 10000) a = 10000;
    vm.gc.minor_frac_pct = (uint32_t)a;
    gc_update_thresholds(vm);  // safepoint 门用缓存阈值：setter 必须刷新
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
static Value gc_get_threshold(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  Value vals[2] = {pyl_int(vm, vm.gc.minor_frac_pct ? vm.gc.minor_frac_pct : 25),
                   pyl_int(vm, vm.gc.stepmul_pct ? vm.gc.stepmul_pct : 50)};
  return v_ptrv(pyl_new_tuple(vm, vals, 2));
}
static Value gc_set_young(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "set_young() missing required argument");
  int64_t a = 0;
  if (!v_as_int64(vm, vm.co->stack[args_base], &a))
    pyl_error(vm, EXC_TYPE, "set_young() argument must be int");
  if (a < 0) pyl_error(vm, EXC_VALUE, "set_young() size must be >= 0");
  if (vm.gc.pool_off)
    pyl_error(vm, EXC_RUNTIME, "young is disabled (custom allocator/PYLUA_NO_POOL)");
  if (!pyl_gc_set_young(vm, (size_t)a)) pyl_throw_oom(vm, (size_t)a);
  return VAL_NONE;
}
static Value gc_get_young(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  return pyl_int(vm, (int64_t)pyl_gc_get_young(vm));
}
static Value gc_set_young_fill(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "set_young_fill() missing required argument");
  int64_t a = 0;
  if (!v_as_int64(vm, vm.co->stack[args_base], &a))
    pyl_error(vm, EXC_TYPE, "set_young_fill() argument must be int");
  if (a < 1 || a > 100) pyl_error(vm, EXC_VALUE, "set_young_fill() must be 1..100");
  pyl_gc_set_young_fill(vm, (uint32_t)a);
  return VAL_NONE;
}
static Value gc_get_young_fill(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  return pyl_int(vm, vm.gc.young_fill_pct ? vm.gc.young_fill_pct : 90);
}
static Value gc_set_old_limit(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "set_old_limit() missing required argument");
  int64_t a = 0;
  if (!v_as_int64(vm, vm.co->stack[args_base], &a))
    pyl_error(vm, EXC_TYPE, "set_old_limit() argument must be int");
  if (a < 0) pyl_error(vm, EXC_VALUE, "set_old_limit() size must be >= 0");
  pyl_gc_set_old_limit(vm, (size_t)a);
  return VAL_NONE;
}
static Value gc_get_old_limit(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  return pyl_int(vm, (int64_t)vm.gc.old_limit_bytes);
}
static Value gc_set_major_threshold(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "set_major_threshold() missing growth percent");
  int64_t g = 0, mm = 0, mb = 0;
  if (!v_as_int64(vm, vm.co->stack[args_base], &g))
    pyl_error(vm, EXC_TYPE, "growth percent must be int");
  if (g < 1 || g > 100000)
    pyl_error(vm, EXC_VALUE, "growth percent must be 1..100000");
  uint32_t cur_mm = vm.gc.major_min_minors ? vm.gc.major_min_minors : 16;
  size_t cur_mb = vm.gc.major_min_bytes ? vm.gc.major_min_bytes : (1024 * 1024);
  if (nargs >= 2) {
    if (!v_as_int64(vm, vm.co->stack[args_base + 1], &mm))
      pyl_error(vm, EXC_TYPE, "min minors must be int");
    if (mm < 1 || mm > 1000000)
      pyl_error(vm, EXC_VALUE, "min minors must be 1..1000000");
    cur_mm = (uint32_t)mm;
  }
  if (nargs >= 3) {
    if (!v_as_int64(vm, vm.co->stack[args_base + 2], &mb))
      pyl_error(vm, EXC_TYPE, "min bytes must be int");
    if (mb < 0) pyl_error(vm, EXC_VALUE, "min bytes must be >= 0");
    cur_mb = (size_t)mb;
  }
  pyl_gc_set_major_policy(vm, (uint32_t)g, cur_mm, cur_mb);
  return VAL_NONE;
}
static Value gc_get_major_threshold(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  Value vals[3] = {pyl_int(vm, vm.gc.major_growth_pct ? vm.gc.major_growth_pct : 200),
                   pyl_int(vm, vm.gc.major_min_minors ? vm.gc.major_min_minors : 16),
                   pyl_int(vm, (int64_t)(vm.gc.major_min_bytes ? vm.gc.major_min_bytes
                                                               : (1024 * 1024)))};
  return v_ptrv(pyl_new_tuple(vm, vals, 3));
}
static Value gc_set_young_auto(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "set_young_auto() missing required argument");
  pyl_gc_set_young_auto(vm, pyl_truthy(vm, vm.co->stack[args_base]));
  return VAL_NONE;
}
static Value gc_get_young_auto(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)args_base; (void)nargs;
  return vm.gc.young_auto ? VAL_TRUE : VAL_FALSE;  // 占位：自动调参已退役，写入原样读回
}

// ============================================================

// ---------------- time 平台扩展 ----
// 原生 _time 返回 CPython struct_time 的 9 元组底座
// (year, mon, mday, hour, min, sec, wday(Mon=0), yday(1-based), isdst)；
// struct_time 类由脚本层 stdlib/time.pyl 提供（Phase A time 拆分）。
static Value tm_seq(VM& vm, const struct tm* t) {
  Value a[9] = {
      pyl_int(vm, t->tm_year + 1900), pyl_int(vm, t->tm_mon + 1),
      pyl_int(vm, t->tm_mday),        pyl_int(vm, t->tm_hour),
      pyl_int(vm, t->tm_min),         pyl_int(vm, t->tm_sec),
      pyl_int(vm, (t->tm_wday + 6) % 7),  // Monday=0
      pyl_int(vm, t->tm_yday + 1),    pyl_int(vm, t->tm_isdst),
  };
  return v_ptrv(pyl_new_tuple(vm, a, 9));
}
// 线程安全的时间拆分：localtime/gmtime 返回进程级静态缓冲，threads 模块下各线程并发调用会互踩
#ifdef _WIN32
// Windows CRT localtime_s/gmtime_s 拒收负 timestamp；按 CPython _PyTime_windows_filetime
// 走 FILETIME（1601 起 100ns）→ SYSTEMTIME → 本地时区规则，支持 1970 前历史日期。
static bool tm_split_windows_neg(time_t tt, bool local, struct tm* out) {
  const ULONGLONG SECS_BETWEEN_EPOCHS = 11644473600ULL;
  if (tt < -(time_t)SECS_BETWEEN_EPOCHS) return false;
  ULONGLONG ticks = ((ULONGLONG)tt + SECS_BETWEEN_EPOCHS) * 10000000ULL;
  FILETIME ft;
  ft.dwLowDateTime = (DWORD)ticks;
  ft.dwHighDateTime = (DWORD)(ticks >> 32);
  SYSTEMTIME sutc, sres;
  if (!FileTimeToSystemTime(&ft, &sutc)) return false;
  if (local) {
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &sutc, &sres)) return false;
  } else {
    sres = sutc;
  }
  static const int cum[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  int y = sres.wYear;
  bool leap = (y % 4 == 0) && ((y % 100 != 0) || (y % 400 == 0));
  int yday = cum[sres.wMonth - 1] + (int)sres.wDay;
  if (leap && sres.wMonth > 2) yday++;
  out->tm_year = (int)sres.wYear - 1900;
  out->tm_mon = (int)sres.wMonth - 1;
  out->tm_mday = (int)sres.wDay;
  out->tm_hour = (int)sres.wHour;
  out->tm_min = (int)sres.wMinute;
  out->tm_sec = (int)sres.wSecond;
  out->tm_wday = (int)sres.wDayOfWeek;
  out->tm_yday = yday - 1;  // CRT tm_yday 为 0 基（tm_seq 再 +1 成 struct_time 口径）
  out->tm_isdst = local ? -1 : 0;
  return true;
}
#endif
static bool tm_split(time_t tt, bool local, struct tm* out) {
#ifdef _WIN32
  if (tt >= 0) return local ? localtime_s(out, &tt) == 0 : gmtime_s(out, &tt) == 0;
  return tm_split_windows_neg(tt, local, out);
#else
  return local ? localtime_r(&tt, out) != nullptr : gmtime_r(&tt, out) != nullptr;
#endif
}
static Value tm_localtime(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  time_t tt = time(nullptr);
  if (nargs >= 1) {
    int64_t ts;
    if (!v_as_int64(vm, ARG(0), &ts)) pyl_error(vm, EXC_TYPE, "localtime expects int");
    tt = (time_t)ts;
  }
  struct tm tmbuf;
  if (!tm_split(tt, true, &tmbuf)) pyl_error(vm, EXC_VALUE, "timestamp out of range");
  return tm_seq(vm, &tmbuf);
}
static Value tm_gmtime(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  time_t tt = time(nullptr);
  if (nargs >= 1) {
    int64_t ts;
    if (!v_as_int64(vm, ARG(0), &ts)) pyl_error(vm, EXC_TYPE, "gmtime expects int");
    tt = (time_t)ts;
  }
  struct tm tmbuf;
  if (!tm_split(tt, false, &tmbuf)) pyl_error(vm, EXC_VALUE, "timestamp out of range");
  return tm_seq(vm, &tmbuf);
}
// 单实参序列 → int64 字段（struct_time / tuple / list 均可；脚本层传 tuple）
static int tm_seq_args(VM& vm, const Value& v, int64_t a[9]) {
  int n = 0;
  if (v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE) {
    Tuple* t = (Tuple*)v_ptr(v);
    for (; n < 9 && n < (int)t->len; n++)
      if (!v_as_int64(vm, t->items[n], &a[n])) pyl_error(vm, EXC_TYPE, "time field must be int");
  } else if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
    List* l = (List*)v_ptr(v);
    for (; n < 9 && n < (int)l->size; n++)
      if (!v_as_int64(vm, l->items[n], &a[n])) pyl_error(vm, EXC_TYPE, "time field must be int");
  } else {
    pyl_error(vm, EXC_TYPE, "expected a 9-sequence (struct_time), not %s", pyl_type_name(vm, v));
  }
  return n;
}
static void tm_from_seq(VM& vm, Value v, struct tm* t) {
  int64_t a[9] = {0, 1, 1, 0, 0, 0, 0, 1, -1};
  int n = tm_seq_args(vm, v, a);
  if (n < 6) pyl_error(vm, EXC_TYPE, "expected a 9-sequence (struct_time)");
  for (int i = 0; i < n; i++)  // CPython PyArg_ParseTuple "i" 同型：C int 放不下即 OverflowError
    if (a[i] < (int64_t)INT_MIN || a[i] > (int64_t)INT_MAX)
      pyl_error(vm, EXC_OVERFLOW, "time field out of range");
  if (a[0] < (int64_t)INT_MIN + 1900) pyl_error(vm, EXC_OVERFLOW, "year out of range");
  if (a[1] < (int64_t)INT_MIN + 1) pyl_error(vm, EXC_OVERFLOW, "month out of range");
  if (n >= 8 && a[7] < (int64_t)INT_MIN + 1)
    pyl_error(vm, EXC_OVERFLOW, "day of year out of range");
  memset(t, 0, sizeof(*t));
  // 全部在 int64 中完成再收窄：避免 INT_MIN - 1 等有符号溢出 UB（M16）
  t->tm_year = (int)(a[0] - 1900);
  t->tm_mon = (int)(a[1] - 1);
  t->tm_mday = (int)a[2];
  t->tm_hour = (int)a[3];
  t->tm_min = (int)a[4];
  t->tm_sec = (int)a[5];
  if (n >= 7) {
    // Python 周一=0 → C 周日=0（CPython timemodule.c gettmarg 同型：tm_wday = (wday+1)%7）。
    // 缺此转换时 strftime("%A"/"%w") 星期整体错一天（审计-11 C6）。
    int64_t wd = (a[6] + 1) % 7;
    if (wd < 0) pyl_error(vm, EXC_VALUE, "day of week out of range");
    t->tm_wday = (int)wd;
  } else {
    t->tm_wday = 0;  // 缺省：C 周日（与 memset 等价，显式写出）
  }
  if (n >= 8) t->tm_yday = (int)(a[7] - 1);
  t->tm_isdst = n >= 9 ? (int)a[8] : -1;  // 缺省 DST 未知 → libc 按本地规则判定
}
// CPython timemodule.c checktm 同型：strftime 前校验各字段。CRT 会按这些下标直接索引
// 星期/月份名表，越界值是越界读甚至 invalid-parameter 终止（审计-11 C6）。
// 0 值按 CPython 语义夹到最低合法值（-1 的月/年日视作缺省）。
static void tm_check_fields(VM& vm, struct tm* buf) {
  if (buf->tm_mon == -1) buf->tm_mon = 0;
  else if (buf->tm_mon < 0 || buf->tm_mon > 11) pyl_error(vm, EXC_VALUE, "month out of range");
  if (buf->tm_mday == 0) buf->tm_mday = 1;
  else if (buf->tm_mday < 0 || buf->tm_mday > 31) pyl_error(vm, EXC_VALUE, "day of month out of range");
  if (buf->tm_hour < 0 || buf->tm_hour > 23) pyl_error(vm, EXC_VALUE, "hour out of range");
  if (buf->tm_min < 0 || buf->tm_min > 59) pyl_error(vm, EXC_VALUE, "minute out of range");
  if (buf->tm_sec < 0 || buf->tm_sec > 61) pyl_error(vm, EXC_VALUE, "seconds out of range");
  if (buf->tm_wday < 0 || buf->tm_wday > 6) pyl_error(vm, EXC_VALUE, "day of week out of range");
  if (buf->tm_yday == -1) buf->tm_yday = 0;
  else if (buf->tm_yday < 0 || buf->tm_yday > 365) pyl_error(vm, EXC_VALUE, "day of year out of range");
}
static Value tm_mktime(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  struct tm t;
  tm_from_seq(vm, ARG(0), &t);
  return pyl_int(vm, (int64_t)mktime(&t));
}
#ifdef _WIN32
// UCRT 对非法 % 指令/越界 tm 走 invalid-parameter handler（默认直接终止进程）。
// MinGW 只暴露进程级入口（无 _set_thread_local_*），临时替换为静默处理器后恢复；
// 调用窗口极短，其它线程即使撞上非法参数也只会得到 errno 而非终止。
static void pyl_iph_silent(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {}
// fd 原语的 CRT 调用同样可能因无效 fd/mode/flags 触发 IPH：短窗抑制后再报 errno。
#if defined(_MSC_VER)
// MSVC 有线程局部入口：不干扰其他线程（M29）
struct IphGuard {
  _invalid_parameter_handler old;
  IphGuard() : old(_set_thread_local_invalid_parameter_handler(pyl_iph_silent)) {}
  ~IphGuard() { _set_thread_local_invalid_parameter_handler(old); }
  IphGuard(const IphGuard&) = delete;
  IphGuard& operator=(const IphGuard&) = delete;
};
#else
// MinGW 无 _set_thread_local_*：以互斥串行化进程级 handler 替换，异常路径析构恢复（M29）
static std::mutex g_iph_mu;
struct IphGuard {
  std::unique_lock<std::mutex> lk;
  _invalid_parameter_handler old;
  IphGuard() : lk(g_iph_mu), old(_set_invalid_parameter_handler(pyl_iph_silent)) {}
  ~IphGuard() { _set_invalid_parameter_handler(old); }
  IphGuard(const IphGuard&) = delete;
  IphGuard& operator=(const IphGuard&) = delete;
};
#endif
#endif
static Value tm_strftime(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "strftime() argument 1 must be str, not %s", pyl_type_name(vm, ARG(0)));
  Str* fmt = (Str*)v_ptr(ARG(0));
  // 内嵌 NUL：CRT 只看 C 串，整串语义被静默截断——拒绝（审计-11 C6）
  if (memchr(fmt->data, '\0', fmt->len)) pyl_error(vm, EXC_VALUE, "embedded null character");
  std::string fs(fmt->data, fmt->len);
  CxxGuard<std::string> gfs(vm, &fs);
  struct tm t;
  if (nargs >= 2) {
    tm_from_seq(vm, ARG(1), &t);
    tm_check_fields(vm, &t);
  } else {
    time_t now = time(nullptr);
    if (!tm_split(now, true, &t)) pyl_error(vm, EXC_VALUE, "timestamp out of range");
  }
#ifdef _WIN32
  // CPython 仅在这些平台限制 strftime 年份范围（MSVC/Android/...；libc 不支持更早年份）
  if (t.tm_year + 1900 < 1 || t.tm_year + 1900 > 9999)
    pyl_error(vm, EXC_VALUE, "strftime() requires year in [1; 9999]");
#endif
#ifdef _WIN32
  IphGuard iph;  // RAII：任何异常出口都恢复旧 handler（M29）
#endif
  // 输出缓冲动态扩容（CPython time_strftime1 同型）：固定 1024 在合法长输出下会失败。
  std::vector<char> buf;
  CxxGuard<std::vector<char>> gbuf(vm, &buf);
  size_t grow_lim = 256 * (fs.size() ? fs.size() : 1);
  if (grow_lim > (size_t)(16u << 20)) grow_lim = (size_t)(16u << 20);
  size_t cap = 1024, outlen = 0;
  bool bad_fmt = false;
  for (;;) {
    buf.resize(cap);
    errno = 0;
    size_t r = strftime(buf.data(), cap, fs.c_str(), &t);
    if (r == 0 && errno == EINVAL) {  // 非法 % 指令（UCRT/msvcrt 同报 EINVAL）
      bad_fmt = true;
      break;
    }
    if (r == 0 && cap < grow_lim) { cap *= 2; continue; }
    outlen = r;  // 0 且无 EINVAL：格式产生空结果（CPython 返回空串）
    break;
  }
  if (bad_fmt) pyl_error(vm, EXC_VALUE, "Invalid format string");
  return v_ptrv(pyl_str_new(vm, buf.data(), (uint32_t)outlen, false));
}

// ---------------- os 扩容 + os.path（std::filesystem，error_code 重载防异常） ----
namespace fs = std::filesystem;
static Str* arg_str(VM& vm, uint32_t args_base, int i, const char* who) {
  if (!(v_is_ptr(ARG(i)) && v_ptr(ARG(i))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s() argument must be str, not %s", who,
              pyl_type_name(vm, ARG(i)));
  Str* s = (Str*)v_ptr(ARG(i));
  // 路径参数统一拒绝内嵌 NUL（CRT/POSIX 只看 C 串会静默截断；审计-11 H15）
  if (memchr(s->data, '\0', s->len))
    pyl_error(vm, EXC_VALUE, "%s(): embedded null character in path", who);
  return s;
}
// ---- v0.13 台账④：路径边界层（编码驱动，内部恒 UTF-8 → OS 原生表示） ----
// Windows：u8→wide（W API 消费，尽力 U+FFFD——非法输入报"查无此文件"而非挂死）POSIX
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
static Value os_getcwd(VM& vm, uint32_t, int, Handle<Dict>) {
  std::error_code ec;
#ifdef _WIN32
  std::string s = wide_result_u8(fs::current_path(ec).wstring());
#else
  std::string s = narrow_result_u8(fs::current_path(ec).string());
#endif
  CxxGuard<std::string> gs(vm, &s);  // 后续 pyl_os_error / pyl_str_new 可抛异常
  if (ec) pyl_os_error(vm, ec_errno(ec));
  return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}
static Value os_listdir(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  Str* dirarg = nargs >= 1 ? arg_str(vm, args_base, 0, "listdir") : nullptr;
  std::error_code ec;
#ifdef _WIN32
  fs::path fp = dirarg ? fs::path(path_wide(dirarg)) : fs::path(L".");
#else
  fs::path fp = dirarg ? fs::path(path_narrow(dirarg)) : fs::path(".");
#endif
  CxxGuard<fs::path> gfp(vm, &fp);
  if (!fs::is_directory(fp, ec)) pyl_os_error(vm, ec ? ec_errno(ec) : ENOTDIR, dirarg);
  Rooted<List*> l(vm, pyl_new_list(vm));
  std::vector<std::string> names;  // 目录句柄存活期间不产生 GC 对象 → 先收集再入表
  CxxGuard<std::vector<std::string>> gnames(vm, &names);  // 入表分配可抛异常（名单可达 MB 级）
  for (fs::directory_iterator it(fp, ec), end; !ec && it != end; it.increment(ec)) {  // nogc: 只做路径转码并建串，建出的串随即入列表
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
static Value os_mkdir(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
static Value os_rmdir(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  Str* pdir = arg_str(vm, args_base, 0, "rmdir");
  std::error_code ec;
#ifdef _WIN32
  fs::path p(path_wide(pdir));
#else
  fs::path p(path_narrow(pdir));
#endif
  // fs::remove 对“空目录或普通文件”都成功：rmdir 必须先确认目标是目录
  //（CPython：文件 → NotADirectoryError，符号链接 → ENOTDIR，不跟随）。
  const fs::file_status st = fs::symlink_status(p, ec);
  if (ec) pyl_os_error(vm, ec_errno(ec), pdir);
  if (st.type() == fs::file_type::not_found) pyl_os_error(vm, ENOENT, pdir);
  if (!fs::is_directory(st)) pyl_os_error(vm, ENOTDIR, pdir);
  if (!fs::remove(p, ec) || ec)
    pyl_os_error(vm, ec ? ec_errno(ec) : ENOENT, pdir);  // false 且 ec 空 = 不存在 → ENOENT（CPython FileNotFoundError 同）
  return VAL_NONE;
}
static Value os_rename_impl(VM& vm, uint32_t args_base, int nargs, const char* who) {
  NA2();
  Str* sa = arg_str(vm, args_base, 0, who);
  Str* sb = arg_str(vm, args_base, 1, who);
  std::error_code ec;
#ifdef _WIN32
  fs::path a(path_wide(sa)), b(path_wide(sb));
  CxxGuard<fs::path> ga(vm, &a), gb(vm, &b);
  fs::rename(a, b, ec);
  if (ec) {
    int err = ec_errno(ec);
    if (err == EACCES || err == EBUSY || err == EIO || err == EPERM) {
      // Windows：源句柄未关闭时 MoveFileW 返回 ERROR_SHARING_VIOLATION（MinGW 映为 EIO/EACCES），仅失败时触发一次 gc_full 重试
      gc_full(vm);
      ec.clear();
      fs::rename(a, b, ec);
    }
  }
#else
  fs::path a(path_narrow(sa)), b(path_narrow(sb));
  CxxGuard<fs::path> ga(vm, &a), gb(vm, &b);
  fs::rename(a, b, ec);
#endif
  if (ec) pyl_os_error(vm, ec_errno(ec), arg_str(vm, args_base, 0, who));
  return VAL_NONE;
}
static Value os_rename(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  return os_rename_impl(vm, args_base, nargs, "rename");
}
// os.replace：原子覆盖目标（与 os.rename 同底座；std::filesystem::rename 在 Windows 走
// MOVEFILE_REPLACE_EXISTING、POSIX 走 rename(2)）。审计-15 F-03：pathlib.Path.replace 用。
static Value os_replace(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  return os_rename_impl(vm, args_base, nargs, "replace");
}
// ---------------- os：Phase A 文件系统/熵源面 ----------------
static Value os_makedirs(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  NA1();
  PinGuard pkw(vm, kw.value());
  auto KW = [&]() -> Handle<Dict> { return kw; };
  Str* pdir = arg_str(vm, args_base, 0, "makedirs");
  int64_t mode = 0777;
  bool exist_ok = false;
  if (nargs >= 2 && !v_is_none(ARG(1))) {
    if (!v_as_int64(vm, ARG(1), &mode))
      pyl_error(vm, EXC_TYPE, "makedirs: mode must be int, not %s", pyl_type_name(vm, ARG(1)));
  }
  if (nargs >= 3) exist_ok = v_truthy_raw(ARG(2));
  if (KW()) {
    Value kv;
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "mode"), &kv) && !v_is_none(kv)) {
      if (nargs >= 2) pyl_error(vm, EXC_TYPE, "makedirs() got multiple values for argument 'mode'");
      if (!v_as_int64(vm, kv, &mode))
        pyl_error(vm, EXC_TYPE, "makedirs: mode must be int, not %s", pyl_type_name(vm, kv));
    }
    if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "exist_ok"), &kv)) {
      if (nargs >= 3) pyl_error(vm, EXC_TYPE, "makedirs() got multiple values for argument 'exist_ok'");
      exist_ok = v_truthy_raw(kv);
    }
    for (uint32_t i = 0; i < KW()->esize; i++) {
      Dict* kwc = KW().operator->();
      Value kk = kwc->entries[i].k;
      if (kk == VAL_UNDEF) continue;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* kn = (Str*)v_ptr(kk);
      if (!(str_eq(kn, pyl_str_c(vm, "mode")) || str_eq(kn, pyl_str_c(vm, "exist_ok"))))
        pyl_error(vm, EXC_TYPE, "makedirs() got an unexpected keyword argument '%s'", kn->data);
    }
  }
#ifdef _WIN32
  fs::path fp(path_wide(pdir));
#else
  fs::path fp(path_narrow(pdir));
#endif
  CxxGuard<fs::path> gfp(vm, &fp);
  std::error_code ec;
  bool created = fs::create_directories(fp, ec);
  if (ec) pyl_os_error(vm, ec_errno(ec), pdir);
  if (!created) {  // 已存在（目录）——exist_ok=False 时 CPython 报 FileExistsError
    if (!exist_ok) pyl_os_error(vm, EEXIST, pdir);
    return VAL_NONE;
  }
#ifndef _WIN32
  if (mode != 0777) (void)::chmod(fp.c_str(), (mode_t)mode);  // 建目录期权限（Win 由 ACL 决定，忽略 mode——CPython 同）
#else
  (void)mode;
#endif
  return VAL_NONE;
}
static Value os_realpath(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  Str* p = arg_str(vm, args_base, 0, "realpath");
#ifdef _WIN32
  fs::path fp(path_wide(p));
#else
  fs::path fp(path_narrow(p));
#endif
  CxxGuard<fs::path> gfp(vm, &fp);
  std::error_code ec;
  fs::path rp = fs::weakly_canonical(fp, ec);
  CxxGuard<fs::path> grp(vm, &rp);  // pyl_str_new OOM 异常时勿泄漏其内部串（审计-11 H15）
  if (ec) {  // 不存在路径：退到 absolute（CPython strict=False 同口径：不解析尾段符号链接）
    ec.clear();
    rp = fs::absolute(fp, ec);
  }
  if (ec) pyl_os_error(vm, ec_errno(ec), p);
#ifdef _WIN32
  std::string s = wide_result_u8(rp.wstring());
#else
  std::string s = narrow_result_u8(rp.string());
#endif
  CxxGuard<std::string> gs(vm, &s);
  return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}
static Value os_chmod(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA2();
  Str* p = arg_str(vm, args_base, 0, "chmod");
  int64_t mode;
  if (!v_as_int64(vm, ARG(1), &mode))
    pyl_error(vm, EXC_TYPE, "chmod: mode must be int, not %s", pyl_type_name(vm, ARG(1)));
#ifdef _WIN32
  if (_wchmod(path_wide(p).c_str(), (int)mode) != 0)
#else
  if (::chmod(path_narrow(p).c_str(), (mode_t)mode) != 0)
#endif
    pyl_os_error(vm, errno, p);
  return VAL_NONE;
}
static Value os_access(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA2();
  Str* p = arg_str(vm, args_base, 0, "access");
  int64_t mode;
  if (!v_as_int64(vm, ARG(1), &mode))
    pyl_error(vm, EXC_TYPE, "access: mode must be int, not %s", pyl_type_name(vm, ARG(1)));
#ifdef _WIN32
  // _waccess 只接受 {0,2,4,6}：X_OK(1) 会触发 UCRT invalid-parameter 终止进程。
  // CPython posixmodule.c 同型：Windows 用文件属性判定（存在 && (未请求写 || 非只读 || 目录)）。
  DWORD attr = GetFileAttributesW(path_wide(p).c_str());
  return (attr != INVALID_FILE_ATTRIBUTES &&
          (!(mode & 2) || !(attr & FILE_ATTRIBUTE_READONLY) ||
           (attr & FILE_ATTRIBUTE_DIRECTORY)))
             ? VAL_TRUE : VAL_FALSE;
#else
  return ::access(path_narrow(p).c_str(), (int)mode) == 0 ? VAL_TRUE : VAL_FALSE;
#endif
}
static Value os_strerror(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  int64_t e;
  if (!v_as_int64(vm, ARG(0), &e))
    pyl_error(vm, EXC_TYPE, "strerror: errno must be int, not %s", pyl_type_name(vm, ARG(0)));
  // 线程安全：POSIX strerror() 返回共享静态缓冲（L15）；generic_category::message 内部用 strerror_r
  std::string msg = std::error_code((int)e, std::generic_category()).message();
  if (msg.empty()) msg = "Unknown error";
  return v_ptrv(pyl_str_new(vm, msg.data(), (uint32_t)msg.size(), false));
}
static Value os_cpu_count(VM& vm, uint32_t, int, Handle<Dict>) {
  unsigned n = std::thread::hardware_concurrency();
  return n ? pyl_int(vm, (int64_t)n) : VAL_NONE;
}
// 熵源：Win=RtlGenRandom（advapi32 动态载入，免链接项）；POSIX=/dev/urandom。
static bool os_random_fill(uint8_t* p, uint32_t n) {
#ifdef _WIN32
  typedef BOOLEAN(WINAPI * RtlGenRandomFn)(PVOID, ULONG);
  static RtlGenRandomFn fn = []() -> RtlGenRandomFn {
    HMODULE h = LoadLibraryW(L"advapi32.dll");
    return h ? (RtlGenRandomFn)(void*)GetProcAddress(h, "SystemFunction036") : nullptr;
  }();
  if (!fn) return false;
  while (n) {
    ULONG chunk = n > (1u << 30) ? (1u << 30) : n;
    if (!fn(p, chunk)) return false;
    p += chunk;
    n -= chunk;
  }
  return true;
#else
  int fd = ::open("/dev/urandom", O_RDONLY);
  if (fd < 0) return false;
  uint32_t off = 0;
  while (off < n) {
    ssize_t r = ::read(fd, p + off, n - off);
    if (r <= 0) {
      if (r < 0 && errno == EINTR) continue;
      ::close(fd);
      return false;
    }
    off += (uint32_t)r;
  }
  ::close(fd);
  return true;
#endif
}
static Value os_urandom(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  int64_t n;
  if (!v_as_int64(vm, ARG(0), &n) || n < 0)
    pyl_error(vm, EXC_VALUE, "urandom: negative or non-integer size");
  if (n > 0x7FFFFFF0ll) pyl_error(vm, EXC_OVERFLOW, "urandom: size too large");
  Bytes* b = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)n);
  b->len = (uint32_t)n;
  b->hash = 0;
  if (n && !os_random_fill((uint8_t*)b->data, (uint32_t)n))
    pyl_error(vm, EXC_IO, "urandom: no entropy source available");
  return v_ptrv(b);
}
// ---- fd 原语（tempfile.mkstemp / os.fdopen 底座） ----
static Value os_open_fd(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "open() missing required argument 'flags'");
  if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "open() expects file path str");
  Str* path = (Str*)v_ptr(ARG(0));
  // 内嵌 NUL：CRT/POSIX 只看 C 串，语义被静默截断——拒绝（审计-11 H15）
  if (memchr(path->data, '\0', path->len))
    pyl_error(vm, EXC_VALUE, "open(): embedded null character in path");
  int64_t flags, mode = 0777;
  if (!v_as_int64(vm, ARG(1), &flags))
    pyl_error(vm, EXC_TYPE, "open() flags must be int");
  if (nargs >= 3 && !v_as_int64(vm, ARG(2), &mode))
    pyl_error(vm, EXC_TYPE, "open() mode must be int");
  if (flags < INT_MIN || flags > INT_MAX)
    pyl_error(vm, EXC_OVERFLOW, "open() flags out of range");
  if (mode < 0 || mode > INT_MAX)
    pyl_error(vm, EXC_OVERFLOW, "open() mode out of range");
  int fd;
#ifdef _WIN32
  int fl = (int)flags;
  if (!(fl & (_O_BINARY | _O_TEXT))) fl |= _O_BINARY;  // CPython Windows 缺省二进制
  {
    std::wstring wp = path_wide(path);
    IphGuard iph;  // 非法 flags/mode 由 IPH 终止改为 errno 报错（审计-11 C7）
    fd = _wopen(wp.c_str(), fl, (int)mode);
  }
#else
  fd = ::open(path_narrow(path).c_str(), (int)flags, (mode_t)mode);
#endif
  if (fd < 0) pyl_os_error(vm, errno, path);
  return pyl_int(vm, fd);
}
static Value os_close_fd(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
  int64_t fd;
  if (!v_as_int64(vm, ARG(0), &fd)) pyl_error(vm, EXC_TYPE, "close() fd must be int");
  if (fd < INT_MIN || fd > INT_MAX) pyl_error(vm, EXC_OVERFLOW, "close() fd out of range");
#ifdef _WIN32
  int r;
  { IphGuard iph; r = _close((int)fd); }
  if (r != 0) pyl_os_error(vm, errno, nullptr);
#else
  if (close((int)fd) != 0) pyl_os_error(vm, errno, nullptr);
#endif
  return VAL_NONE;
}
static Value os_read_fd(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "read() missing required argument 'n'");
  int64_t fd, n;
  if (!v_as_int64(vm, ARG(0), &fd) || !v_as_int64(vm, ARG(1), &n) || n < 0)
    pyl_error(vm, EXC_TYPE, "read() expects fd and non-negative n");
  if (fd < INT_MIN || fd > INT_MAX) pyl_error(vm, EXC_OVERFLOW, "read() fd out of range");
  if (n > 0x7FFFFFF0ll) pyl_error(vm, EXC_OVERFLOW, "read() size too large");
  std::string buf((size_t)n, '\0');
  CxxGuard<std::string> gbak(vm, &buf);
#ifdef _WIN32
  int r;
  { IphGuard iph; r = _read((int)fd, buf.data(), (unsigned)n); }
#else
  ssize_t r = read((int)fd, buf.data(), (size_t)n);
#endif
  if (r < 0) pyl_os_error(vm, errno, nullptr);
  return v_ptrv(pyl_new_bytes(vm, buf.data(), (uint32_t)r));
}
static Value os_write_fd(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  if (nargs < 2) pyl_error(vm, EXC_TYPE, "write() missing required argument 'data'");
  int64_t fd;
  if (!v_as_int64(vm, ARG(0), &fd))
    pyl_error(vm, EXC_TYPE, "write() fd must be int");
  if (fd < INT_MIN || fd > INT_MAX) pyl_error(vm, EXC_OVERFLOW, "write() fd out of range");
  if (!v_is_byteslike(ARG(1)))
    pyl_error(vm, EXC_TYPE, "write() argument must be bytes-like");
  uint32_t n = v_bl_len(ARG(1));
  const char* p = (const char*)v_bl_data(ARG(1));
#ifdef _WIN32
  int r;
  { IphGuard iph; r = _write((int)fd, p, (unsigned)n); }
#else
  ssize_t r = write((int)fd, p, (size_t)n);
#endif
  if (r < 0) pyl_os_error(vm, errno, nullptr);
  return pyl_int(vm, (int64_t)r);
}
static Value os_lseek_fd(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  int64_t fd, off, whence = 0;
  if (nargs < 2 || !v_as_int64(vm, ARG(0), &fd) || !v_as_int64(vm, ARG(1), &off))
    pyl_error(vm, EXC_TYPE, "lseek() expects fd and offset");
  if (nargs >= 3 && !v_as_int64(vm, ARG(2), &whence))
    pyl_error(vm, EXC_TYPE, "lseek() whence must be int");
  if (fd < INT_MIN || fd > INT_MAX) pyl_error(vm, EXC_OVERFLOW, "lseek() fd out of range");
  // whence 只有三个合法值：CRT 对越界 whence 走 invalid-parameter（审计-11 C7）
  if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END)
    pyl_error(vm, EXC_VALUE, "lseek() whence must be 0, 1, or 2");
#ifdef _WIN32
  __int64 r;
  { IphGuard iph; r = _lseeki64((int)fd, off, (int)whence); }
#else
  off_t r = lseek((int)fd, (off_t)off, (int)whence);
#endif
  if (r < 0) pyl_os_error(vm, errno, nullptr);
  return pyl_int(vm, (int64_t)r);
}
static Value os_fdopen_fd(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  int64_t fd;
  if (nargs < 1 || !v_as_int64(vm, ARG(0), &fd))
    pyl_error(vm, EXC_TYPE, "fdopen() expects an int fd");
  if (fd < INT_MIN || fd > INT_MAX) pyl_error(vm, EXC_OVERFLOW, "fdopen() fd out of range");
  Str* mode_s = pyl_str_c(vm, "r");
  if (nargs >= 2) {
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "fdopen() mode must be str");
    mode_s = (Str*)v_ptr(ARG(1));
  }
  // 模式语法校验（C/CRT 同型：[rwa] 后跟可选的 '+' 与 'b'/'t'）：非法模式在 UCRT
  // 直接走 invalid-parameter 终止（审计-11 C7）。
  if (mode_s->len == 0 || mode_s->len > 7 || memchr(mode_s->data, '\0', mode_s->len))
    pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
  {
    char m0 = mode_s->data[0];
    if (m0 != 'r' && m0 != 'w' && m0 != 'a')
      pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
    bool plus = false, bt = false;
    for (uint32_t i = 1; i < mode_s->len; i++) {
      char c = mode_s->data[i];
      if (c == '+') {
        if (plus) pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
        plus = true;
      } else if (c == 'b' || c == 't') {
        if (bt) pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
        bt = true;
      } else {
        pyl_error(vm, EXC_VALUE, "invalid mode '%s'", mode_s->data);
      }
    }
  }
  char mode_c[8] = "r";
  for (uint32_t i = 0; i < mode_s->len && i < 7; i++) mode_c[i] = mode_s->data[i];
  bool binary = strchr(mode_c, 'b') != nullptr;
  bool writable = strchr(mode_c, 'w') || strchr(mode_c, 'a') || strchr(mode_c, '+');
#ifdef _WIN32
  FILE* fp = nullptr;
  { IphGuard iph; fp = _fdopen((int)fd, mode_c); }
#else
  FILE* fp = fdopen((int)fd, mode_c);
#endif
  if (!fp) {
    const int saved_errno = errno;
    // fdopen 失败时不关闭调用方的 fd：fd 所有权仍归调用方（M30）
    pyl_os_error(vm, saved_errno, nullptr);
  }
  struct FileHold { FILE* fp = nullptr; ~FileHold() { if (fp) fclose(fp); } };
  FileHold fh{fp};
  CxxGuard<FileHold> gfh(vm, &fh);
  Value fv = v_ptrv(pyl_new_file(vm, fp, writable, binary, nullptr, nullptr, nullptr, mode_s));
  fh.fp = nullptr;
  return fv;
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
static Value osp_exists(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  return osp_exists_impl(vm, args_base, "exists") ? VAL_TRUE : VAL_FALSE;
}
static Value osp_isfile(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  std::error_code ec;
  fs::path p = osp_path(arg_str(vm, args_base, 0, "isfile"));
  return (fs::exists(p, ec) && fs::is_regular_file(p, ec)) ? VAL_TRUE : VAL_FALSE;
}
static Value osp_isdir(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  std::error_code ec;
  return fs::is_directory(osp_path(arg_str(vm, args_base, 0, "isdir")), ec) ? VAL_TRUE : VAL_FALSE;
}

// ---- os.path 热路径小函数（join/basename/dirname/splitext/abspath）：保留原生 ----

#ifdef _WIN32
// 路径段切分，同 ntpath.splitroot（/ 与 \ 都当分隔符）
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
static Value osp_join(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  NA1();
#ifdef _WIN32
  std::string drv, root, body;
  CxxGuard<std::string> gdrv(vm, &drv), groot(vm, &root), gbody(vm, &body);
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
  CxxGuard<std::string> gout(vm, &out);
  if (!body.empty() && root.empty() && !drv.empty() && drv.back() != ':' && drv.back() != '/' &&
      drv.back() != '\\')
    out += '\\';
  out += root;
  out += body;
#else
  std::string body;
  CxxGuard<std::string> gbody(vm, &body);
  for (int i = 0; i < nargs; i++) {
    Str* part = arg_str(vm, args_base, i, "join");
    std::string piece;
    CxxGuard<std::string> gpiece(vm, &piece);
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
  CxxGuard<std::string> gout(vm, &out);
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
// basename/dirname 按 CPython ntpath.split / posixpath.split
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
static Value osp_basename(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  std::string prefix, tail;
  CxxGuard<std::string> gpre(vm, &prefix), gtail(vm, &tail);
  osp_tail(arg_str(vm, args_base, 0, "basename"), prefix, tail);
  size_t i = tail.find_last_of(OSP_SEPS);
  std::string out = i == std::string::npos ? tail : tail.substr(i + 1);
  CxxGuard<std::string> gout(vm, &out);
  return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
static Value osp_dirname(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  std::string prefix, tail;
  CxxGuard<std::string> gpre(vm, &prefix), gtail(vm, &tail);
  osp_tail(arg_str(vm, args_base, 0, "dirname"), prefix, tail);
  size_t i = tail.find_last_of(OSP_SEPS);
  std::string head = i == std::string::npos ? std::string() : tail.substr(0, i);
  CxxGuard<std::string> ghead(vm, &head);
  while (!head.empty() && osp_issep(head.back())) head.pop_back();
  std::string out = prefix + head;
  CxxGuard<std::string> gout(vm, &out);
  return v_ptrv(pyl_str_new(vm, out.data(), (uint32_t)out.size(), false));
}
static Value osp_splitext(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  Str* p = arg_str(vm, args_base, 0, "splitext");
  // 文件名内最后一个 '.'；名首到点之间若全是点（".bashrc"、".."）不算扩展名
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

static Value osp_abspath(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  std::error_code ec;
  Str* in = arg_str(vm, args_base, 0, "abspath");
  fs::path p = fs::absolute(osp_path(in->len ? in : pyl_str_c(vm, ".")), ec).lexically_normal();
  CxxGuard<fs::path> gp(vm, &p);
#ifdef _WIN32
  std::string s = wide_result_u8(p.wstring());
  CxxGuard<std::string> gs(vm, &s);
  // CPython ntpath.abspath 输出反斜杠：lexically_normal 产出的 '/' 统一改写
  for (auto& ch : s)
    if (ch == '/') ch = '\\';
  // 去尾分隔符到根为止（CPython：abspath("x/") 得 "...\\x"；根 "D:\\"、"\\"、UNC 头 "\\\\host\\share\\" 保留）。rootlen = 根长度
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
  CxxGuard<std::string> gs(vm, &s);
  while (s.size() > 1 && s.back() == '/') s.pop_back();
#endif
  return v_ptrv(pyl_str_new(vm, s.data(), (uint32_t)s.size(), false));
}

static Value osp_getsize(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
  std::error_code ec;
  uintmax_t sz = fs::file_size(osp_path(arg_str(vm, args_base, 0, "getsize")), ec);
  if (ec) pyl_os_error(vm, ec_errno(ec), arg_str(vm, args_base, 0, "getsize"));
  return pyl_int(vm, (int64_t)sz);
}
// ---- v0.12 补全：getpid / environ 快照 / walk / abspath / 常量 ----
static Value os_getpid(VM& vm, uint32_t, int, Handle<Dict>) {
#ifdef _WIN32
  return pyl_int(vm, (int64_t)GetCurrentProcessId());
#else
  return pyl_int(vm, (int64_t)getpid());
#endif
}

// environ：进程启动时快照 dict（变更不回写进程环境——CPython 需 putenv 同步，本仓不提供写路径；os.getenv 取实时值仍可读）
static Dict* make_environ(VM& vm) {
  Dict* d = pyl_new_dict(vm);
#ifdef _WIN32
  struct EnvBlock {
    wchar_t* p = nullptr;
    ~EnvBlock() {
      if (p) FreeEnvironmentStringsW(p);
      p = nullptr;
    }
  } eb;
  CxxGuard<EnvBlock> geb(vm, &eb);  // pyl_str_new OOM 异常时释放环境块（审计-11 H15）
  eb.p = GetEnvironmentStringsW();
  LPWCH env = eb.p;
  if (env) {
    for (wchar_t* p = env; *p; p += wcslen(p) + 1) {
      wchar_t* eq = wcschr(p, L'=');
      if (eq && eq != p) {  // 跳过 Windows 兼容层以 '=' 开头的伪条目
        RawBufOwner ko, vo;
        CxxGuard<RawBufOwner> gko(vm, &ko), gvo2(vm, &vo);
        ko.p = pyl_wide_to_u8(p, (uint32_t)(eq - p));
        Str* k = pyl_str_new(vm, ko.p ? ko.p : "", ko.p ? (uint32_t)strlen(ko.p) : 0, false);
        free(ko.p);
        ko.p = nullptr;
        vo.p = pyl_wide_to_u8(eq + 1, (uint32_t)wcslen(eq + 1));
        Str* v = pyl_str_new(vm, vo.p ? vo.p : "", vo.p ? (uint32_t)strlen(vo.p) : 0, false);
        free(vo.p);
        vo.p = nullptr;
        dict_set_str(vm, ::pyl::root_arg(vm, d), k, v_ptrv(v));
      }
    }
    FreeEnvironmentStringsW(env);
    eb.p = nullptr;
  }
#else
  for (char** e = ::environ; e && *e; e++) {
    char* eq = strchr(*e, '=');
    if (eq && eq != *e) {
      Str* k = pyl_str_new(vm, *e, (uint32_t)(eq - *e), false);
      const char* rv = eq + 1;
      size_t rn = strlen(rv);
      RawBufOwner ro;
      CxxGuard<RawBufOwner> gro(vm, &ro);  // pyl_str_new OOM 异常时释放（审计-11 H15）
      ro.p = pyl_boundary_is_utf8() ? nullptr : pyl_boundary_to_u8(rv, rn);
      const char* fv = ro.p ? ro.p : rv;
      Str* v = pyl_str_new(vm, fv, (uint32_t)(ro.p ? strlen(ro.p) : rn), false);
      free(ro.p);
      ro.p = nullptr;
      dict_set_str(vm, ::pyl::root_arg(vm, d), k, v_ptrv(v));
    }
  }
#endif
  return d;
}

static Value os_islink(VM& vm, uint32_t args_base, int nargs, Handle<Dict>) {
  (void)nargs;
  NA1();
#ifdef _WIN32
  // MinGW 的 std::filesystem::is_symlink 对 NTFS 符号链接/目录联接点不可靠
  // （实测恒 false）：直接按 reparse tag 判定。符号链接与联接点算链接；
  // 云端占位符等其他 reparse 点不算，避免改变普通文件语义。
  fs::path p = osp_path(arg_str(vm, args_base, 0, "islink"));
  std::wstring w = p.wstring();
  // Windows 文件名不允许通配符：FindFirstFileW 会按通配展开导致误报（M33）
  if (w.find_first_of(L"*?") != std::wstring::npos) return VAL_FALSE;
  // 审计-15 F-05：尾随分隔符会让 FindFirstFileW 落到目标目录（junction/符号链接
  // 判假），先剥离尾随分隔符（保留盘符根与裸 UNC 根）。
  while (w.size() > 1 && (w.back() == L'\\' || w.back() == L'/')) {
    if (w.size() == 3 && w[1] == L':') break;
    if (w.size() == 2 && w[0] == L'\\' && w[1] == L'\\') break;
    w.pop_back();
  }
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(w.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return VAL_FALSE;
  FindClose(h);
  if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return VAL_FALSE;
  return (fd.dwReserved0 == IO_REPARSE_TAG_SYMLINK ||
          fd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT)
             ? VAL_TRUE
             : VAL_FALSE;
#else
  std::error_code ec;
  std::string s = osp_path(arg_str(vm, args_base, 0, "islink")).string();
  while (s.size() > 1 && s.back() == '/') s.pop_back();
  return fs::is_symlink(fs::path(s), ec) ? VAL_TRUE : VAL_FALSE;
#endif
}

// 本进程可执行文件所在目录：sys.prefix 基点 + Win sys.path默认第三槽（<exe目录>/Lib）。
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

Value n_reduce(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw);  // runtime.cpp：挂 _functools.reduce
Value n_count_elements(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw);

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
  mod_fn(vm, math, "gcd", mm_gcd);
  mod_fn(vm, math, "lcm", mm_lcm);
  mod_fn(vm, math, "isqrt", mm_isqrt);
  mod_fn(vm, math, "factorial", mm_factorial);
  mod_fn(vm, math, "hypot", mm_hypot);
  mod_fn(vm, math, "fmod", mm_fmod);
  mod_fn(vm, math, "isnan", mm_isnan);
  mod_fn(vm, math, "isinf", mm_isinf);
  mod_fn(vm, math, "isfinite", mm_isfinite);  // 顺修：random float 种子路径依赖
  mod_fn(vm, math, "acosh", mm_acosh);
  mod_fn(vm, math, "asinh", mm_asinh);
  mod_fn(vm, math, "atanh", mm_atanh);
  mod_fn(vm, math, "cbrt", mm_cbrt);
  mod_fn(vm, math, "cosh", mm_cosh);
  mod_fn(vm, math, "sinh", mm_sinh);
  mod_fn(vm, math, "tanh", mm_tanh);
  mod_fn(vm, math, "degrees", mm_degrees);
  mod_fn(vm, math, "radians", mm_radians);
  mod_fn(vm, math, "erf", mm_erf);
  mod_fn(vm, math, "erfc", mm_erfc);
  mod_fn(vm, math, "exp2", mm_exp2);
  mod_fn(vm, math, "expm1", mm_expm1);
  mod_fn(vm, math, "log1p", mm_log1p);
  mod_fn(vm, math, "trunc", mm_trunc);
  mod_fn(vm, math, "copysign", mm_copysign);
  mod_fn(vm, math, "ldexp", mm_ldexp);
  mod_fn(vm, math, "nextafter", mm_nextafter);
  mod_fn(vm, math, "remainder", mm_remainder);
  mod_fn(vm, math, "fma", mm_fma);
  mod_fn(vm, math, "gamma", mm_gamma);
  mod_fn(vm, math, "lgamma", mm_lgamma);
  mod_fn(vm, math, "frexp", mm_frexp);
  mod_fn(vm, math, "modf", mm_modf);
  mod_fn(vm, math, "ulp", mm_ulp);
  mod_fn(vm, math, "isclose", mm_isclose);
  mod_fn(vm, math, "dist", mm_dist);
  mod_fn(vm, math, "fsum", mm_fsum);
  mod_fn(vm, math, "prod", mm_prod);
  mod_fn(vm, math, "sumprod", mm_sumprod);
  mod_fn(vm, math, "comb", mm_comb);
  mod_fn(vm, math, "perm", mm_perm);
  mod_num(vm, math, "pi", 3.141592653589793);
  mod_num(vm, math, "e", 2.718281828459045);
  mod_num(vm, math, "tau", 6.283185307179586);
  mod_num(vm, math, "inf", HUGE_VAL);
  mod_num(vm, math, "nan", HUGE_VAL - HUGE_VAL);

  // _time：原生内核（Phase A time 拆分——struct_time/strptime/asctime 在 stdlib/time.pyl）
  Module* time = new_module(vm, "_time");
  mod_fn(vm, time, "time", tm_time);
  mod_fn(vm, time, "time_ns", tm_time_ns);
  mod_fn(vm, time, "clock", tm_clock);
  mod_fn(vm, time, "monotonic", tm_monotonic);
  mod_fn(vm, time, "sleep", tm_sleep);
  mod_fn(vm, time, "localtime", tm_localtime);
  mod_fn(vm, time, "gmtime", tm_gmtime);
  mod_fn(vm, time, "mktime", tm_mktime);
  mod_fn(vm, time, "strftime", tm_strftime);

  // 模块名 _random（单下划线=原生内核：xorshift64* 的 9 个热小函数）
  Module* random = new_module(vm, "_random");
  mod_fn(vm, random, "random", rd_random);
  mod_fn(vm, random, "randint", rd_randint);
  mod_fn(vm, random, "seed", rd_seed);
  mod_fn(vm, random, "choice", rd_choice);
  mod_fn(vm, random, "shuffle", rd_shuffle);
  mod_fn(vm, random, "randrange", rd_randrange);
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
    if (env) {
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
    list_push(vm, path, v_ptrv(pyl_str_new(vm, ".", 1, true)));
    list_push(vm, path, v_ptrv(pyl_str_c(vm, "Lib")));
#if defined(_WIN32)
    {
      std::string wlib = current_exe_dir() + "/Lib";
      list_push(vm, path, v_ptrv(pyl_str_new(vm, wlib.data(), (uint32_t)wlib.size(), false)));
    }
#elif (defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE) || defined(__ANDROID__)
    // 移动端：不追加系统槽（宿主 pyl_add_path 注入随包资源位；stdlib 缺位可pyl_add_path 后 pyl_load_stdlib 补装载）
#else
    {
      std::string xlib = current_exe_dir() + "/Lib";
      list_push(vm, path, v_ptrv(pyl_str_new(vm, xlib.data(), (uint32_t)xlib.size(), false)));
    }
    list_push(vm, path, v_ptrv(pyl_str_c(vm, "/usr/lib/pylua" PYLUA_VERSION)));
#endif
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "path"), v_ptrv(path));
  }
  {  // NTH 存量案：argv 裸表跨键首现分配窗
    List* av = pyl_new_list(vm);
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "argv"), v_ptrv(av));
  }
  {
     // vm.out/vm.errout——suite 捕获重定向兼容；禁 close，print(file=)/write 可用
    File* so = pyl_new_file(vm, nullptr, true, false, nullptr, nullptr,
                            pyl_str_c(vm, "stdout"), pyl_str_c(vm, "w"));
    so->std = 1;
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stdout"), v_ptrv(so));
    File* se = pyl_new_file(vm, nullptr, true, false, nullptr, nullptr,
                            pyl_str_c(vm, "stderr"), pyl_str_c(vm, "w"));
    se->std = 2;
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stderr"), v_ptrv(se));
  }
  {
    File* si = pyl_new_file(vm, nullptr, false, false, nullptr, nullptr,
                            pyl_str_c(vm, "stdin"), pyl_str_c(vm, "r"));
    si->std = 3;
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stdin"), v_ptrv(si));
  }
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "modules"), v_ptrv(vm.modules));
  {  // NTH 存量案：值串裸跨 "version" 键首现分配窗
    Str* vs = pyl_str_c(vm, "3.15.2 (PyOnLua v" PYLUA_VERSION ")");
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "version"), v_ptrv(vs));
  }
  {
    Str* fin = pyl_str_c(vm, "final");
    Value vi5[5] = { pyl_int(vm, 3), pyl_int(vm, 15), pyl_int(vm, 2),
                     v_ptrv(fin), pyl_int(vm, 0) };
    Tuple* vi = pyl_new_tuple(vm, vi5, 5);
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "version_info"), v_ptrv(vi));
  }
  {  // sys.pylua_version_info
    int vmaj = 0, vmin = 0, vpat = 0;
    std::sscanf(PYLUA_VERSION, "%d.%d.%d", &vmaj, &vmin, &vpat);
    Value pv3[3] = { pyl_int(vm, vmaj), pyl_int(vm, vmin), pyl_int(vm, vpat) };
    Tuple* pv = pyl_new_tuple(vm, pv3, 3);
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "pylua_version_info"), v_ptrv(pv));
  }
#ifdef _WIN32
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "platform"), v_ptrv(pyl_str_c(vm, "win32")));
#else
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "platform"), v_ptrv(pyl_str_c(vm, "linux")));
#endif
  // maxsize 超 int48 走堆 Int64（pyl_int 分配）——到挂根之间只有分配，不是 GC 点
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "maxsize"),
               pyl_int(vm, (int64_t)9223372036854775807LL));
  {
    uint16_t bo = 1;
    bool little = *(const uint8_t*)&bo == 1;  // 运行期检测（跨平台不硬编）
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "byteorder"),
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
      dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "executable"), v_ptrv(ex));
    } else {
      dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "executable"),
               v_ptrv(pyl_str_c(vm, "pylua")));
    }
  }
  mod_fn(vm, sys, "getsizeof", sy_getsizeof);
  mod_fn(vm, sys, "getdefaultencoding", sy_getdefaultencoding);
  mod_fn(vm, sys, "_init_venv", sys_init_venv);
  mod_fn(vm, sys, "_getframemodulename", sy_getframemodulename);  // typing 轮 3d-4（typing._caller 用）
  mod_fn(vm, sys, "_getframeinfo", sy_getframeinfo);  // Phase C：warnings/logging 调用点（项目扩展）
  mod_fn(vm, sys, "audit", sy_audit);  // 接口桩：无审计钩子
  mod_fn(vm, sys, "breakpointhook", sy_breakpointhook);  // breakpoint() 默认钩子（导入 pdb）
  // ---- Phase A：sys 元信息 ----
  mod_fn(vm, sys, "intern", sy_intern);
  mod_fn(vm, sys, "getrecursionlimit", sy_getrecursionlimit);
  mod_fn(vm, sys, "setrecursionlimit", sy_setrecursionlimit);
  mod_fn(vm, sys, "getrefcount", sy_getrefcount);
  mod_fn(vm, sys, "exc_info", sy_exc_info);
  mod_fn(vm, sys, "exception", sy_exception);
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "hexversion"), pyl_int(vm, 0x030F02F0));
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "dont_write_bytecode"), pyl_int(vm, 0));
  dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "path_importer_cache"), v_ptrv(pyl_new_dict(vm)));
  {  // sys.implementation：CPython SimpleNamespace 形状（模块对象承载属性；不注册进 sys.modules）
    Module* imp = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
    imp->name = nullptr;
    imp->globals = nullptr;
    imp->name = pyl_str_c(vm, "sys.implementation");
    imp->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)imp, v_ptrv(imp->globals));  // 清扫期 Module 出生即 OLD
    dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "name"), v_ptrv(pyl_str_c(vm, "cpython")));
    dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "cache_tag"), v_ptrv(pyl_str_c(vm, "cpython-315")));
    Value iv[5] = {pyl_int(vm, 3), pyl_int(vm, 15), pyl_int(vm, 2),
                   v_ptrv(pyl_str_c(vm, "final")), pyl_int(vm, 0)};
    dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "version"), v_ptrv(pyl_new_tuple(vm, iv, 5)));
    dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "hexversion"), pyl_int(vm, 0x030F02F0));
#ifdef _WIN32
    dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "_multiarch"), v_ptrv(pyl_str_c(vm, "win_amd64")));
#else
    dict_set_str(vm, ::pyl::root_arg(vm, imp->globals), pyl_str_c(vm, "_multiarch"), v_ptrv(pyl_str_c(vm, "")));
#endif
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "implementation"), v_ptrv(imp));
  }
  {  // sys.flags：属性只读快照（引擎按模块对象承载；动态字段与 CPython 同名）
    Module* fl = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
    fl->name = nullptr;
    fl->globals = nullptr;
    fl->name = pyl_str_c(vm, "sys.flags");
    fl->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)fl, v_ptrv(fl->globals));  // 清扫期 Module 出生即 OLD
    static const char* ZERO_FLAGS[] = {
        "debug", "inspect", "interactive", "optimize", "no_user_site", "no_site",
        "ignore_environment", "verbose", "bytes_warning", "quiet", "isolated",
        "dev_mode", "utf8_mode", "safe_path"};
    for (const char* f : ZERO_FLAGS)
      dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, f), pyl_int(vm, 0));
    dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, "dont_write_bytecode"), pyl_int(vm, 0));
    dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, "hash_randomization"), pyl_int(vm, 1));
    dict_set_str(vm, ::pyl::root_arg(vm, fl->globals), pyl_str_c(vm, "int_max_str_digits"), pyl_int(vm, 4300));
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "flags"), v_ptrv(fl));
  }
  {  // sys.stdlib_module_names：已提供 + 常见 CPython 标准库名（frozenset；接口探测用）
    static const char* NAMES[] = {
        "builtins", "sys", "math", "json", "gc", "serialize", "weakref", "zlib", "array",
        "threads", "thread_shared", "ctypes", "locale", "setuptools", "decimal", "base64", "cache", "csv", "cmath", "cProfile",
        "pstats", "re", "os", "ntpath", "posixpath", "random", "time", "genericpath",
        "annotationlib", "functools", "asyncio", "itertools", "contextlib", "dataclasses",
        "enum", "heapq", "bisect", "operator", "collections", "codecs", "datetime",
        "subprocess", "argparse", "io", "typing", "pathlib", "logging", "socket", "gzip",
        "zipfile", "_collections_abc", "_typing", "_weakrefset", "abc", "inspect", "keyword",
        "types", "warnings", "errno", "stat", "struct", "binascii", "hashlib", "aes_gcm_siv", "hmac", "secrets", "uuid",
        "glob", "fnmatch", "shutil", "tempfile", "filecmp", "traceback", "linecache",
        "importlib", "pkgutil", "unittest", "doctest", "calendar", "platform", "getopt",
        "optparse", "shlex", "colorsys", "getpass", "sched", "graphlib", "zipapp", "tomllib",
        "configparser", "pprint", "string", "textwrap", "difflib", "reprlib", "numbers",
        "fractions", "statistics", "copy", "copyreg", "pickle", "marshal", "queue",
        "_thread", "concurrent", "multiprocessing", "ipaddress", "socketserver", "sqlite3",
        "dbm", "shelve", "bz2", "lzma", "tarfile", "ssl", "urllib", "http", "email", "xml",
        "tkinter", "turtle", "curses", "venv", "pip", "ensurepip"};
    Set* rs = pyl_new_set(vm, false);  // nogc: rs 未根，但 set_add_str 不重入、循环内无 safepoint
    for (const char* nm : NAMES) set_add_str(vm, ::pyl::root_arg(vm, rs), pyl_str_c(vm, nm));
    Set* sset = rs;
    sset->frozen = 1;  // 填充后冻结（set_add_str 拒绝写入冻结表）
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "stdlib_module_names"), v_ptrv((Set*)rs));
  }
  {
    std::string exe_dir = current_exe_dir();
    Str* dir_s = pyl_str_new(vm, exe_dir.data(), (uint32_t)exe_dir.size(), false);
    // dir_s 只在下面三条 dict_set_str 里使用——其间只有分配，无需挂根
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "prefix"), v_ptrv(dir_s));
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "base_prefix"), v_ptrv(dir_s));
    dict_set_str(vm, ::pyl::root_arg(vm, sys->globals), pyl_str_c(vm, "exec_prefix"), v_ptrv(dir_s));
    const char* venv_env = getenv("PYLUAVENV");  // 显式指定 → 否则 exe 目录 pyvenv.cfg
    if (venv_env && *venv_env)
      init_venv_impl(vm, venv_env);
    else
      init_venv_impl(vm, exe_dir.c_str());  // 无 cfg 时 impl 内部静默返回
  }

  // 模块名 _os（单下划线=原生内核：系统调用 + 平台常量 + os.stat 底座）
  Module* os = new_module(vm, "_os");
  mod_fn(vm, os, "getenv", os_getenv);
  mod_fn(vm, os, "putenv", os_putenv);
  mod_fn(vm, os, "unsetenv", os_unsetenv);
  {
    Value sep = os_sep(vm, 0, 0, Handle<Dict>());
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "sep"), sep);
  }
  mod_fn(vm, os, "system", os_system);
  mod_fn(vm, os, "remove", os_remove);
  mod_fn(vm, os, "getcwd", os_getcwd);
  mod_fn(vm, os, "listdir", os_listdir);
  mod_fn(vm, os, "mkdir", os_mkdir);
  mod_fn(vm, os, "rmdir", os_rmdir);
  mod_fn(vm, os, "rename", os_rename);
  mod_fn(vm, os, "replace", os_replace);
  mod_fn(vm, os, "makedirs", os_makedirs);
  mod_fn(vm, os, "realpath", os_realpath);
  mod_fn(vm, os, "chmod", os_chmod);
  mod_fn(vm, os, "access", os_access);
  mod_fn(vm, os, "strerror", os_strerror);
  mod_fn(vm, os, "cpu_count", os_cpu_count);
  mod_fn(vm, os, "urandom", os_urandom);
  mod_fn(vm, os, "open", os_open_fd);
  mod_fn(vm, os, "close", os_close_fd);
  mod_fn(vm, os, "read", os_read_fd);
  mod_fn(vm, os, "write", os_write_fd);
  mod_fn(vm, os, "lseek", os_lseek_fd);
  mod_fn(vm, os, "fdopen", os_fdopen_fd);
  {
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "F_OK"), pyl_int(vm, 0));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "X_OK"), pyl_int(vm, 1));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "W_OK"), pyl_int(vm, 2));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "R_OK"), pyl_int(vm, 4));
  }
  mod_fn(vm, os, "getpid", os_getpid);
  mod_fn(vm, os, "islink", os_islink);
  mod_fn(vm, os, "chdir", os_chdir);
  mod_fn(vm, os, "_os_stat", os_raw_stat);
  mod_fn(vm, os, "utime", os_utime);
  {
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_SET"), pyl_int(vm, 0));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_CUR"), pyl_int(vm, 1));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "SEEK_END"), pyl_int(vm, 2));
#ifdef _WIN32
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDONLY"), pyl_int(vm, _O_RDONLY));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_WRONLY"), pyl_int(vm, _O_WRONLY));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDWR"), pyl_int(vm, _O_RDWR));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_APPEND"), pyl_int(vm, _O_APPEND));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_CREAT"), pyl_int(vm, _O_CREAT));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TRUNC"), pyl_int(vm, _O_TRUNC));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_EXCL"), pyl_int(vm, _O_EXCL));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_BINARY"), pyl_int(vm, _O_BINARY));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TEXT"), pyl_int(vm, _O_TEXT));
#else
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDONLY"), pyl_int(vm, O_RDONLY));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_WRONLY"), pyl_int(vm, O_WRONLY));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_RDWR"), pyl_int(vm, O_RDWR));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_APPEND"), pyl_int(vm, O_APPEND));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_CREAT"), pyl_int(vm, O_CREAT));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TRUNC"), pyl_int(vm, O_TRUNC));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_EXCL"), pyl_int(vm, O_EXCL));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_BINARY"), pyl_int(vm, 0));
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "O_TEXT"), pyl_int(vm, 0));
#endif
  }
  dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "environ"), v_ptrv(make_environ(vm)));
#ifdef _WIN32
  dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "name"), v_ptrv(pyl_str_new(vm, "nt", 2, true)));
  dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ";", 1, true)));
#else
  dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "name"), v_ptrv(pyl_str_new(vm, "posix", 5, true)));
  dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pathsep"), v_ptrv(pyl_str_new(vm, ":", 1, true)));
#endif
  dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "curdir"), v_ptrv(pyl_str_new(vm, ".", 1, true)));
  dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "pardir"), v_ptrv(pyl_str_new(vm, "..", 2, true)));
  {  // os.path：Module 子对象（挂 os 模块 globals）
    Module* osp = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
    // 不经 new_module（不进 modules 注册）：挂进 os->globals 之前只有分配（mod_fn 登记全是不重入的构造）——不是 GC 点，无需挂根
    osp->name = nullptr;
    osp->globals = nullptr;
    osp->name = pyl_str_c(vm, "_os.path");
    osp->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)osp, v_ptrv(osp->globals));  // 清扫期 Module 出生即 OLD
    dict_set_str(vm, ::pyl::root_arg(vm, osp->globals), pyl_str_c(vm, "__name__"), v_ptrv(osp->name));
    // 热小函数（join/basename/dirname/splitext/abspath）与访问文件系统的谓词都在此
    mod_fn(vm, osp, "exists", osp_exists);
    mod_fn(vm, osp, "isfile", osp_isfile);
    mod_fn(vm, osp, "isdir", osp_isdir);
    mod_fn(vm, osp, "join", osp_join);
    mod_fn(vm, osp, "basename", osp_basename);
    mod_fn(vm, osp, "dirname", osp_dirname);
    mod_fn(vm, osp, "splitext", osp_splitext);
    mod_fn(vm, osp, "getsize", osp_getsize);
    mod_fn(vm, osp, "abspath", osp_abspath);
    dict_set_str(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, "path"), v_ptrv(osp));
  }

  // _json：原生内核（Phase A json 拆分——dump/load/Encoder/Decoder 在 stdlib/json.pyl）
  Module* json = new_module(vm, "_json");
  mod_fn(vm, json, "dumps", js_dumps);
  mod_fn(vm, json, "loads", js_loads);

  // subprocess 底座入 builtins
  pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "__sub_spawn", sub_spawn);

  {
    Module* sm = new_module(vm, "serialize");
    mod_fn(vm, sm, "dumps", pyl_ser_dumps);
    mod_fn(vm, sm, "loads", pyl_ser_loads);
    mod_fn(vm, sm, "register", pyl_ser_register);
    mod_fn(vm, sm, "registry", pyl_ser_registry);   // 只读取表（threads 合成基底等）
  }

  {
     // 缓存
    Module* lm = new_module(vm, "_locale");
    mod_fn(vm, lm, "getpreferredencoding", loc_getpreferredencoding);
  }

  {
     // functools.pyl 前端 `from _functools import reduce`。
    Module* ft = new_module(vm, "_functools");
    mod_fn(vm, ft, "reduce", n_reduce);
  }

  {
     // （_collectionsmodule.c 的 C 快路径，collections.Counter.update 消费）
    Module* colm = new_module(vm, "_collections");
    mod_fn(vm, colm, "_count_elements", n_count_elements);
  }

  Module* gcm = new_module(vm, "gc");
  mod_fn(vm, gcm, "collect", gc_collect);
  mod_fn(vm, gcm, "stats", gc_stats);
  mod_fn(vm, gcm, "stress_on", gc_stress_on);
  mod_fn(vm, gcm, "stress_off", gc_stress_off);
  mod_fn(vm, gcm, "set_threshold", gc_set_threshold);
  mod_fn(vm, gcm, "get_threshold", gc_get_threshold);
  mod_fn(vm, gcm, "set_young", gc_set_young);
  mod_fn(vm, gcm, "get_young", gc_get_young);
  mod_fn(vm, gcm, "set_young_fill", gc_set_young_fill);
  mod_fn(vm, gcm, "get_young_fill", gc_get_young_fill);
  mod_fn(vm, gcm, "set_old_limit", gc_set_old_limit);
  mod_fn(vm, gcm, "get_old_limit", gc_get_old_limit);
  mod_fn(vm, gcm, "set_major_threshold", gc_set_major_threshold);
  mod_fn(vm, gcm, "get_major_threshold", gc_get_major_threshold);
  mod_fn(vm, gcm, "set_young_auto", gc_set_young_auto);
  mod_fn(vm, gcm, "get_young_auto", gc_get_young_auto);
  mod_fn(vm, gcm, "disable", gc_disable);              // 关键区禁 GC
  mod_fn(vm, gcm, "enable", gc_enable);
  mod_fn(vm, gcm, "isenabled", gc_isenabled);

  {
     // GC 清理/回调 drain 见 gc.cpp process_weak_slots(Heap) / gc_drain_weak_callbacks
    Module* wm = new_module(vm, "weakref");
    mod_fn(vm, wm, "ref", wk_ref);
  }

  {
    // 模块名 _cProfile（单下划线=原生内核）；import cProfile 走 stdlib/cProfile.pyl 前端
    Module* pm = new_module(vm, "_cProfile");
    mod_fn(vm, pm, "enable", pf_enable);
    mod_fn(vm, pm, "disable", pf_disable);
    mod_fn(vm, pm, "reset", pf_reset);
    mod_fn(vm, pm, "counts", pf_counts);
  }

  rt_register_zip(vm);
  rt_register_monitoring(vm);  // 调试体系：sys.monitoring / sys._getframe / settrace 桥
  rt_register_thread_shared(vm);  // _thread_shared 原生核（脚本前端 stdlib/thread_shared.pyl）
}

}  // namespace pyl

// stdlib_math.cpp — math 与 random 原生模块

#include "stdlib_internal.h"

namespace pyl {

// ---------------- math ----
double stdlib_argd(VM &vm, uint32_t args_base, int i) {
    double d;
    Value v = vm.co->vs.slots[args_base + i];
    if (!v_as_double(vm, v, &d)) {
        if (v_is_bigint(v))
            pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
        pyl_error(vm, EXC_TYPE, "must be real number, not %s", pyl_type_name(vm, v));
    }
    return d;
}
static inline double argd(VM &vm, uint32_t args_base, int i) { return stdlib_argd(vm, args_base, i); }

#define MATH1(NAME, EXPR)                                                                                              \
    static Value mm_##NAME(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {                                      \
        NA1();                                                                                                         \
        double x = argd(vm, args_base, 0);                                                                             \
        (void)x;                                                                                                       \
        return v_dblv(EXPR);                                                                                           \
    }
// 有限输入溢出到 inf → OverflowError（CPython math 同型）
#define MATH1_OVF(NAME, EXPR)                                                                                          \
    static Value mm_##NAME(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {                                      \
        NA1();                                                                                                         \
        double x = argd(vm, args_base, 0);                                                                             \
        double y = EXPR;                                                                                               \
        if (std::isinf(y) && std::isfinite(x))                                                                         \
            pyl_error(vm, EXC_OVERFLOW, "math range error");                                                           \
        return v_dblv(y);                                                                                              \
    }
#define MATH1_DOM(NAME, EXPR, CHK, MSG)                                                                                \
    static Value mm_##NAME(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {                                      \
        NA1();                                                                                                         \
        double x = argd(vm, args_base, 0);                                                                             \
        if (CHK)                                                                                                       \
            pyl_error(vm, EXC_VALUE, MSG);                                                                             \
        return v_dblv(EXPR);                                                                                           \
    }
MATH1_DOM(sqrt, sqrt(x), x < 0, "math domain error")
MATH1(sin, sin(x))
MATH1(cos, cos(x))
MATH1(tan, tan(x))
MATH1_OVF(exp, exp(x))
MATH1_DOM(log2, log2(x), x <= 0, "math domain error")
MATH1_DOM(log10, log10(x), x <= 0, "math domain error")
// floor/ceil 返回 int。inf → OverflowError、nan → ValueError（CPython 同）；超 i64 域升 bigint
#define MATH1_INT(NAME, FN)                                                                                            \
    static Value mm_##NAME(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {                                      \
        NA1();                                                                                                         \
        double x = argd(vm, args_base, 0);                                                                             \
        if (x != x)                                                                                                    \
            pyl_error(vm, EXC_VALUE, "cannot convert float NaN to integer");                                           \
        if (x == HUGE_VAL || x == -HUGE_VAL)                                                                           \
            pyl_error(vm, EXC_OVERFLOW, "cannot convert float infinity to integer");                                   \
        double y = FN(x);                                                                                              \
        if (y >= -9223372036854775808.0 && y < 9223372036854775808.0)                                                  \
            return pyl_int(vm, (int64_t)y);                                                                            \
        char buf[400];                                                                                                 \
        snprintf(buf, sizeof buf, "%.0f", y);                                                                          \
        bool ok = false;                                                                                               \
        return bi_canonical(vm, bi_from_dec(vm, buf, (uint32_t)strlen(buf), &ok));                                     \
    }
MATH1_INT(floor, floor)
MATH1_INT(ceil, ceil)
MATH1(fabs, fabs(x))
MATH1_DOM(asin, asin(x), x < -1.0 || x > 1.0, "math domain error")
MATH1_DOM(acos, acos(x), x < -1.0 || x > 1.0, "math domain error")
MATH1(atan, atan(x))
static Value mm_atan2(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    return v_dblv(atan2(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_pow(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1);
    if (x == 0.0 && y < 0.0)
        pyl_error(vm, EXC_VALUE, "math domain error");
    if (x < 0.0 && std::floor(y) != y)
        pyl_error(vm, EXC_VALUE, "math domain error");
    return v_dblv(pow(x, y)); // CPython math.pow 恒返回 float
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
static uint64_t i64_mag(int64_t v) { return v < 0 ? ~(uint64_t)v + 1 : (uint64_t)v; } // |v|：INT64_MIN → 2^63
// 无符号 64 位 → 值：放得下 i64 给 int，否则升 bigint
static Value int_u64_val(VM &vm, uint64_t u) {
    return u <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)u) : v_ptrv(bi_from_u64(vm, u));
}
// 无符号 128 位 → 值：超过 i64 的部分经 pyl_arith 逐段拼装（出口规范化）
static Value int_u128_val(VM &vm, unsigned __int128 m) {
    if (m <= (unsigned __int128)INT64_MAX)
        return pyl_int(vm, (int64_t)m);
    Value r = v_ptrv(bi_from_u64(vm, (uint64_t)(m >> 64)));
    Value k32 = v_ptrv(bi_from_u64(vm, 1ull << 32));
    r = pyl_arith(vm, OP_MUL, r, k32);
    r = pyl_arith(vm, OP_MUL, r, k32);
    r = pyl_arith(vm, OP_ADD, r, v_ptrv(bi_from_u64(vm, (uint64_t)m)));
    return r;
}
static Value mm_gcd(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    uint64_t r = 0;
    for (int i = 0; i < nargs; i++) {
        int64_t v;
        if (!v_as_int64(vm, ARG(i), &v))
            pyl_error(vm, EXC_TYPE, "gcd expects integers");
        r = u64_gcd(r, i64_mag(v));
    }
    return int_u64_val(vm, r);
}
static Value mm_lcm(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    unsigned __int128 r = 1; // 最小公倍数的绝对值：每个实数 ≤ 2^63，乘积可超 64 位
    for (int i = 0; i < nargs; i++) {
        int64_t v;
        if (!v_as_int64(vm, ARG(i), &v))
            pyl_error(vm, EXC_TYPE, "lcm expects integers");
        if (v == 0)
            return pyl_int(vm, 0);
        uint64_t m = i64_mag(v);
        uint64_t g = gcd_u128(r, m);
        if (r / g > ~(unsigned __int128)0 / m)
            pyl_error(vm, EXC_OVERFLOW, "math.lcm: result too large");
        r = r / g * m;
    }
    return int_u128_val(vm, r);
}
static Value mm_isqrt(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    int64_t v;
    if (!v_as_int64(vm, ARG(0), &v))
        pyl_error(vm, EXC_TYPE, "isqrt expects int");
    if (v < 0)
        pyl_error(vm, EXC_VALUE, "isqrt() argument must be nonnegative");
    int64_t r = (int64_t)sqrt((double)v);
    // 用除法判平方：(r+1)*(r+1) 在 v 接近 INT64_MAX 时回绕成负数，循环条件恒真 → 假死
    while (r > 0 && r > v / r)
        r--;
    while (r + 1 <= v / (r + 1))
        r++;
    return pyl_int(vm, r);
}
static Value mm_factorial(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    int64_t v;
    if (!v_as_int64(vm, ARG(0), &v))
        pyl_error(vm, EXC_TYPE, "factorial expects int");
    if (v < 0)
        pyl_error(vm, EXC_VALUE, "factorial() not defined for negative values");
    if (v > 20) {
        // 2026-12-25：顺序小整数先按 uint64 打包成若干因子，再用 BigInt 相乘——
        // 50! 从 49 次 BigInt 分配/乘法降到约 3 次；与 CPython 分治乘积同向。
        std::vector<uint64_t> factors;
        factors.reserve(64);
        uint64_t cur = 1;
        for (int64_t i = 2; i <= v; i++) {
            uint64_t ui = (uint64_t)i;
            if (cur <= UINT64_MAX / ui) {
                cur *= ui;
            } else {
                factors.push_back(cur);
                cur = ui;
            }
        }
        factors.push_back(cur);
        int nf = (int)factors.size();
        if (nf == 1)
            return int_u64_val(vm, factors[0]);
        RootScope scope(vm);
        RootScope::Slot sacc = scope.slot(int_u64_val(vm, factors[0]));
        RootScope::Slot sf = scope.slot(VAL_NONE);
        for (int k = 1; k < nf; k++) {
            Value fv = int_u64_val(vm, factors[k]);
            scope.set(sf, fv);
            Value prod = big_arith(vm, OP_MUL, bi_of_value(vm, scope.get(sacc)), bi_of_value(vm, scope.get(sf)));
            scope.set(sacc, prod);
            if ((k & 7) == 0)
                pyl_gc_poll(vm);
        }
        return scope.get(sacc);
    }
    int64_t r = 1;
    for (int64_t i = 2; i <= v; i++)
        r *= i;
    return pyl_int(vm, r);
}
static Value mm_hypot(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
        if (d > mx)
            mx = d;
    }
    if (has_nan && mx != HUGE_VAL)
        return v_dblv(nan_v); // 任一参数 NaN → NaN；inf 优先（M16）
    if (mx == 0.0)
        return v_dblv(0.0);
    if (mx == HUGE_VAL)
        return v_dblv(HUGE_VAL);
    double s = 0;
    for (int i = 0; i < nargs; i++) {
        double d = argd(vm, args_base, i) / mx;
        s += d * d;
    }
    return v_dblv(mx * sqrt(s));
}
static Value mm_fmod(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    return v_dblv(fmod(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_isnan(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    return (v_is_double(ARG(0)) && v_dbl(ARG(0)) != v_dbl(ARG(0))) ? VAL_TRUE : VAL_FALSE;
}
static Value mm_isinf(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    return (v_is_double(ARG(0)) && (v_dbl(ARG(0)) == HUGE_VAL || v_dbl(ARG(0)) == -HUGE_VAL)) ? VAL_TRUE : VAL_FALSE;
}
static Value mm_isfinite(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
static bool mm_kw_double(VM &vm, Handle<Dict> kw, const char *name, double *out) {
    if (!kw)
        return false;
    Value v;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), &v))
        return false;
    if (!v_as_double(vm, v, out)) {
        if (v_is_bigint(v))
            pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
        pyl_error(vm, EXC_TYPE, "%s must be real number, not %s", name, pyl_type_name(vm, v));
    }
    return true;
}
static bool mm_kw_value(VM &vm, Handle<Dict> kw, const char *name, Value *out) {
    if (!kw)
        return false;
    return dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), out);
}

static Value mm_log(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    double x = argd(vm, args_base, 0);
    if (x <= 0)
        pyl_error(vm, EXC_VALUE, "math domain error");
    if (nargs >= 2) {
        double b = argd(vm, args_base, 1);
        if (b <= 0)
            pyl_error(vm, EXC_VALUE, "math domain error");
        if (b == 1.0)
            pyl_error(vm, EXC_ZERODIV, "division by zero");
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

static Value mm_copysign(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    return v_dblv(std::copysign(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_ldexp(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    double x = argd(vm, args_base, 0);
    int64_t n;
    if (!v_as_int64(vm, ARG(1), &n))
        pyl_error(vm, EXC_TYPE, "ldexp() exponent must be an integer");
    if (n > INT_MAX || n < INT_MIN)
        pyl_error(vm, EXC_OVERFLOW, "math range error");
    double y = std::ldexp(x, (int)n);
    if (std::isinf(y) && std::isfinite(x))
        pyl_error(vm, EXC_OVERFLOW, "math range error");
    return v_dblv(y);
}
static Value mm_nextafter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    return v_dblv(std::nextafter(argd(vm, args_base, 0), argd(vm, args_base, 1)));
}
static Value mm_remainder(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1);
    if (y == 0.0)
        pyl_error(vm, EXC_VALUE, "math domain error");
    return v_dblv(std::remainder(x, y));
}
static Value mm_fma(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "fma() takes exactly 3 arguments");
    double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1), z = argd(vm, args_base, 2);
    double r = std::fma(x, y, z);
    if (std::isinf(r) && std::isfinite(x) && std::isfinite(y) && std::isfinite(z))
        pyl_error(vm, EXC_OVERFLOW, "math range error");
    return v_dblv(r);
}
static Value mm_gamma(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    double x = argd(vm, args_base, 0);
    if (x == 0.0 || (x < 0.0 && std::floor(x) == x))
        pyl_error(vm, EXC_VALUE, "math domain error");
    double y = std::tgamma(x);
    if (std::isinf(y) && std::isfinite(x))
        pyl_error(vm, EXC_OVERFLOW, "math range error");
    return v_dblv(y);
}
static Value mm_lgamma(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    double x = argd(vm, args_base, 0);
    if (x == 0.0 || (x < 0.0 && std::floor(x) == x))
        pyl_error(vm, EXC_VALUE, "math domain error");
    return v_dblv(std::lgamma(x));
}
static Value mm_frexp(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    int e = 0;
    double m = std::frexp(argd(vm, args_base, 0), &e);
    Value items[2] = {v_dblv(m), pyl_int(vm, e)};
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}
static Value mm_modf(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    double ip = 0.0;
    double fp = std::modf(argd(vm, args_base, 0), &ip);
    Value items[2] = {v_dblv(fp), v_dblv(ip)};
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}
static Value mm_ulp(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    double x = argd(vm, args_base, 0);
    if (std::isnan(x))
        return v_dblv(x);
    if (std::isinf(x))
        return v_dblv(std::fabs(x));
    if (x == 0.0)
        return v_dblv(4.9406564584124654e-324);
    double ax = std::fabs(x);
    return v_dblv(std::nextafter(ax, HUGE_VAL) - ax);
}
static Value mm_isclose(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NA2();
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    double x = argd(vm, args_base, 0), y = argd(vm, args_base, 1);
    double rel = 1e-09, abst = 0.0;
    if (nargs >= 3)
        rel = argd(vm, args_base, 2);
    if (nargs >= 4)
        abst = argd(vm, args_base, 3);
    if (KW()) {
        mm_kw_double(vm, KW(), "rel_tol", &rel);
        mm_kw_double(vm, KW(), "abs_tol", &abst);
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *kn = (Str *)v_ptr(kk);
            if (!(str_eq(kn, pyl_str_c(vm, "rel_tol")) || str_eq(kn, pyl_str_c(vm, "abs_tol"))))
                pyl_error(vm, EXC_TYPE, "isclose() got an unexpected keyword argument '%s'", kn->data);
        }
    }
    if (rel < 0.0 || abst < 0.0)
        pyl_error(vm, EXC_VALUE, "tolerances must be non-negative");
    if (x == y)
        return VAL_TRUE;
    if (std::isinf(x) || std::isinf(y))
        return VAL_FALSE;
    if (std::isnan(x) || std::isnan(y))
        return VAL_FALSE;
    double diff = std::fabs(x - y);
    if (diff <= std::fabs(rel) * std::fmax(std::fabs(x), std::fabs(y)))
        return VAL_TRUE;
    return diff <= abst ? VAL_TRUE : VAL_FALSE;
}
static Value mm_dist(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
        if (a)
            scope.set(s1, v1);
        bool b = pyl_iternext(vm, scope.get(si2), &v2);
        if (a != b)
            pyl_error(vm, EXC_VALUE, "both points must have the same number of dimensions");
        if (!a)
            break;
        v1 = scope.get(s1); // 第二次 iternext 可能搬迁刚刚取出的 v1
        scope.set(s2, v2);
        double d1, d2;
        if (!v_as_double(vm, v1, &d1)) {
            if (v_is_bigint(v1))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_TYPE, "dist() requires real numbers");
        }
        v2 = scope.get(s2);
        if (!v_as_double(vm, v2, &d2)) {
            if (v_is_bigint(v2))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_TYPE, "dist() requires real numbers");
        }
        acc = std::hypot(acc, d1 - d2);
    }
    return v_dblv(acc);
}
static Value mm_fsum(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    RootScope scope(vm);
    Value it = pyl_getiter(vm, ARG(0));
    Root<Value> lpit(RootLocalTag{}, vm, it);
    double sum = 0.0, c = 0.0;
    bool pos_inf = false, neg_inf = false, has_nan = false;
    Value v;
    while (true) {
        if (!pyl_iternext(vm, it, &v))
            break;
        double x;
        if (!v_as_double(vm, v, &x)) {
            if (v_is_bigint(v))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_TYPE, "fsum() requires real numbers");
        }
        if (std::isnan(x)) {
            has_nan = true;
            continue;
        }
        if (std::isinf(x)) {
            if (x > 0)
                pos_inf = true;
            else
                neg_inf = true;
            continue;
        }
        double t = sum + x;
        if (std::isinf(t) && std::isfinite(sum) && std::isfinite(x))
            pyl_error(vm, EXC_OVERFLOW, "intermediate overflow in fsum");
        if (std::fabs(sum) >= std::fabs(x))
            c += (sum - t) + x;
        else
            c += (x - t) + sum;
        sum = t;
    }
    if (has_nan)
        return v_dblv(HUGE_VAL - HUGE_VAL);
    if (pos_inf && neg_inf)
        return v_dblv(HUGE_VAL - HUGE_VAL);
    if (pos_inf)
        return v_dblv(HUGE_VAL);
    if (neg_inf)
        return v_dblv(-HUGE_VAL);
    return v_dblv(sum + c);
}
static Value mm_prod(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NA1();
    RootScope scope(vm);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    RootScope::Slot sacc = scope.slot(VAL_NONE);
    Value start = pyl_int(vm, 1);
    if (nargs >= 2)
        start = ARG(1);
    else if (KW())
        mm_kw_value(vm, KW(), "start", &start);
    scope.set(sacc, start); // 先钉：getiter 可跑 __iter__（搬迁 GC）
    RootScope::Slot sit = scope.slot(pyl_getiter(vm, ARG(0)));
    Value v;
    while (true) {
        if (!pyl_iternext(vm, scope.get(sit), &v))
            break;
        Value acc = scope.get(sacc); // iternext 可能搬迁累加器
        acc = pyl_arith(vm, OP_MUL, acc, v);
        scope.set(sacc, acc);
    }
    return scope.get(sacc);
}
static Value mm_sumprod(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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
        if (a)
            scope.set(s1, v1);
        bool b = pyl_iternext(vm, scope.get(si2), &v2);
        if (a != b)
            pyl_error(vm, EXC_VALUE, "Inputs are not the same length");
        if (!a)
            break;
        v1 = scope.get(s1); // 第二次 iternext 可能搬迁刚刚取出的 v1
        scope.set(s2, v2);
        Value p = pyl_arith(vm, OP_MUL, v1, v2);
        scope.set(sp, p);
        p = scope.get(sp); // __mul__ 回调里可能发生搬迁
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
static Value mm_comb(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    int64_t n, k;
    if (!v_as_int64(vm, ARG(0), &n))
        pyl_error(vm, EXC_TYPE, "comb() arguments must be integers");
    if (!v_as_int64(vm, ARG(1), &k))
        pyl_error(vm, EXC_TYPE, "comb() arguments must be integers");
    if (n < 0)
        pyl_error(vm, EXC_VALUE, "n must be a non-negative integer");
    if (k < 0)
        pyl_error(vm, EXC_VALUE, "k must be a non-negative integer");
    if (k > n)
        return pyl_int(vm, 0);
    if (k > n - k)
        k = n - k;
    uint64_t r64 = 1;
    __uint128_t r128 = 1;
    bool small = true;
    for (int64_t i = 1; i <= k; i++) {
        uint64_t num = (uint64_t)(n - k + i);
        if (small) {
            if (r64 <= UINT64_MAX / num) {
                // 常见 n=50 等：乘积与商均落在 u64，纯 64 位乘除（避免每步 128 位除法）
                r64 = (r64 * num) / (uint64_t)i;
                continue;
            }
            r128 = r64;
            small = false;
        }
        if (r128 > (~(__uint128_t)0) / num)
            pyl_error(vm, EXC_OVERFLOW, "math.comb: result too large");
        r128 = r128 * num / (uint64_t)i;
        if (r128 > (__uint128_t)0xFFFFFFFFFFFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "math.comb: result too large");
    }
    return small ? int_u64_val(vm, r64) : int_u64_val(vm, (uint64_t)r128);
}
static Value mm_perm(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    int64_t n, k;
    if (!v_as_int64(vm, ARG(0), &n))
        pyl_error(vm, EXC_TYPE, "perm() arguments must be integers");
    if (!v_as_int64(vm, ARG(1), &k))
        pyl_error(vm, EXC_TYPE, "perm() arguments must be integers");
    if (n < 0)
        pyl_error(vm, EXC_VALUE, "n must be a non-negative integer");
    if (k < 0)
        pyl_error(vm, EXC_VALUE, "k must be a non-negative integer");
    if (k > n)
        return pyl_int(vm, 0);
    unsigned __int128 r = 1;
    for (int64_t i = 0; i < k; i++) {
        uint64_t f = (uint64_t)(n - i);
        if (r > (unsigned __int128)INT64_MAX / f)
            pyl_error(vm, EXC_OVERFLOW, "math.perm: result too large");
        r = r * f;
    }
    return int_u64_val(vm, (uint64_t)r);
}

// ---------------- random — xorshift64* ----
// per-VM 状态：同线程多 VM / 多线程多 VM 各自独立，互不串序列（初值沿用历史常量）
static uint64_t rng_next(VM &vm) {
    vm.rng_state ^= vm.rng_state >> 12;
    vm.rng_state ^= vm.rng_state << 25;
    vm.rng_state ^= vm.rng_state >> 27;
    return vm.rng_state * 0x2545F4914F6CDD1Dull;
}
static Value rd_random(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)vm;
    (void)args_base;
    (void)nargs;
    return v_dblv((double)(rng_next(vm) >> 11) / (double)(1ull << 53));
}
static Value rd_randint(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    int64_t lo, hi;
    if (!v_as_int64(vm, ARG(0), &lo) || !v_as_int64(vm, ARG(1), &hi))
        pyl_error(vm, EXC_TYPE, "randint expects ints");
    if (lo > hi)
        pyl_error(vm, EXC_VALUE, "randint: empty range");
    uint64_t span = (uint64_t)hi - (uint64_t)lo + 1;
    if (span == 0)
        return pyl_int(vm, (int64_t)rng_next(vm));
    return pyl_int(vm, (int64_t)((uint64_t)lo + rng_next(vm) % span));
}
static Value rd_seed(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs >= 1) {
        int64_t s;
        if (v_as_int64(vm, ARG(0), &s)) {
            vm.rng_state = (uint64_t)s ? (uint64_t)s : 0x9E3779B97F4A7C15ull;
        } else {
            // u64 正域补充（str 多项式哈希可落 [2^63, 2^64)，超 i64 正域成 BigInt）
            uint64_t u;
            if (v_is_bigint(ARG(0)) && bi_as_u64((BigInt *)v_ptr(ARG(0)), &u))
                vm.rng_state = u ? u : 0x9E3779B97F4A7C15ull;
            else
                pyl_error(vm, EXC_TYPE, "seed expects int (str/float seeding is handled by the random front-end)");
        }
    } else {
        vm.rng_state = (uint64_t)(stdlib_now_sec() * 1e6) ^ (uint64_t)(uintptr_t)&vm.rng_state;
        if (!vm.rng_state)
            vm.rng_state = 0x9E3779B97F4A7C15ull;
    }
    return VAL_NONE;
}
static Value rd_choice(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    // 常见序列 O(1) 直取：list/tuple/str/bytes/bytearray 不再完整迭代物化。
    // 单次 rng_next 取模，与旧物化路径的随机数消耗和命中结果一致。
    if (v_is_ptr(ARG(0))) {
        GCObject *o = v_ptr(ARG(0));
        switch (o->tt) {
        case T_RANGE: {
            Range *r = (Range *)o;
            __int128 span = r->step > 0 ? (__int128)r->stop - r->start : (__int128)r->start - r->stop;
            if (span <= 0)
                pyl_error(vm, EXC_INDEX, "choice from empty sequence");
            unsigned __int128 d = r->step > 0 ? (unsigned __int128)r->step : (unsigned __int128)(-(__int128)r->step);
            unsigned __int128 cnt = ((unsigned __int128)span + d - 1) / d;
            unsigned __int128 k = (unsigned __int128)rng_next(vm) % cnt;
            __int128 val = (__int128)r->start + (__int128)r->step * (__int128)k; // 必落在 [start, stop) 的 i64 域
            return pyl_int(vm, (int64_t)val);
        }
        case T_LIST: {
            List *l = (List *)o;
            if (l->size == 0)
                pyl_error(vm, EXC_INDEX, "choice from empty sequence");
            return l->items[rng_next(vm) % (uint64_t)l->size];
        }
        case T_TUPLE: {
            Tuple *t = (Tuple *)o;
            if (t->len == 0)
                pyl_error(vm, EXC_INDEX, "choice from empty sequence");
            return t->items[rng_next(vm) % (uint64_t)t->len];
        }
        case T_STR: {
            Str *s = (Str *)o;
            uint32_t cplen = pyl_str_cplen_vm(vm, s);
            if (cplen == 0)
                pyl_error(vm, EXC_INDEX, "choice from empty sequence");
            uint32_t k = (uint32_t)(rng_next(vm) % (uint64_t)cplen);
            uint32_t bo = pyl_str_cp_to_byte_vm(vm, s, k);
            const char *p = s->data + bo;
            uint32_t adv = 1;
            pyl_utf8_decode_tolerant(p, s->data + s->len, &adv);
            char buf[4];
            if (adv > 4)
                adv = 4; // 容错解码最多 4 字节；此处仅作防御
            memcpy(buf, p, adv);
            return v_ptrv(pyl_str_new(vm, buf, adv, false));
        }
        case T_BYTES:
        case T_BYTEARRAY: {
            uint32_t n = v_bl_len(ARG(0));
            if (n == 0)
                pyl_error(vm, EXC_INDEX, "choice from empty sequence");
            return pyl_int(vm, (int64_t)v_bl_data(ARG(0))[rng_next(vm) % (uint64_t)n]);
        }
        default:
            break;
        }
    }
    Root<List> l(vm, pyl_new_list(vm)); // L3：物化挂根（同 rd_sample——OOM 构造窗）
    IterGuard ig(vm, ARG(0));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, l, out);
    }
    if (l->size == 0)
        pyl_error(vm, EXC_INDEX, "choice from empty sequence");
    return l->items[rng_next(vm) % l->size];
}
static Value rd_shuffle(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "shuffle expects list");
    List *l = (List *)v_ptr(ARG(0));
    if (l->size < 2)
        return VAL_NONE; // 空表：l->size - 1 是 uint32 运算，回绕成 2^32-1 再转 int64
    for (int64_t i = l->size - 1; i > 0; i--) {
        int64_t j = (int64_t)(rng_next(vm) % (uint64_t)(i + 1));
        Value t = l->items[i];
        l->items[i] = l->items[j];
        l->items[j] = t;
    }
    gc_barrier_holder(vm, (GCObject *)l); // 元素重排：全块标脏
    return VAL_NONE;
}

// ---- v0.12 补全：randrange / uniform / sample / getrandbits（xorshift64* 同源） ----
// randrange(stop) / randrange(start, stop[, step])：CPython 语义（空区间 ValueError）
static Value rd_randrange(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t start = 0, stop = 0, step = 1;
    if (nargs == 1) {
        if (!v_as_int64(vm, ARG(0), &stop))
            pyl_error(vm, EXC_TYPE, "randrange expects ints");
    } else {
        NA2();
        if (!v_as_int64(vm, ARG(0), &start) || !v_as_int64(vm, ARG(1), &stop))
            pyl_error(vm, EXC_TYPE, "randrange expects ints");
        if (nargs >= 3 && !v_as_int64(vm, ARG(2), &step))
            pyl_error(vm, EXC_TYPE, "randrange step must be int");
    }
    if (step == 0)
        pyl_error(vm, EXC_VALUE, "randrange() arg 3 must not be zero");
    // 宽度与元素个数按 128 位算
    __int128 width = (__int128)stop - start;
    unsigned __int128 n;
    if (step > 0) {
        if (width <= 0)
            pyl_error(vm, EXC_VALUE, "empty range for randrange()");
        n = (unsigned __int128)((width + step - 1) / step);
    } else {
        if (width >= 0)
            pyl_error(vm, EXC_VALUE, "empty range for randrange()");
        n = (unsigned __int128)((width + step + 1) / step);
    }
    if (n == 0)
        pyl_error(vm, EXC_VALUE, "empty range for randrange()");
    // 区间落在 i64 定义域内 → 元素数不超过 2^64 - 1，64 位随机数取模即可
    unsigned __int128 k = rng_next(vm) % (uint64_t)n;
    __int128 val = (__int128)start + (__int128)step * (__int128)k; // 落在 [start, stop) 内：必在 i64 域
    return pyl_int(vm, (int64_t)val);
}
// uniform(a, b)：[a, b) 均匀浮点（int 实参自动升 float）
static Value rd_uniform(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA2();
    double a = argd(vm, args_base, 0), b = argd(vm, args_base, 1);
    double r = (double)(rng_next(vm) >> 11) / (double)(1ull << 53);
    return v_dblv(a + (b - a) * r);
}
// sample(pop, k)：k 个不重复样本（部分 Fisher-Yates，前 k 位即样本）
static Value rd_sample(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA2();
    int64_t k;
    if (!v_as_int64(vm, ARG(1), &k) || k < 0)
        pyl_error(vm, EXC_VALUE, "sample: k must be non-negative int");
    // range 快路径：隐式下标空间上的部分 Fisher-Yates（O(k) 内存/时间），不物化整个种群。
    // 种群数超 int64 与 CPython 同：先算 len(population) 抛 OverflowError，不再回落物化挂死。
    if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_RANGE) {
        Root<Value> pr(vm, ARG(0)); // Range 可搬：下方 dict_get/dict_set 可经实例键重入搬迁
        Range *r = (Range *)v_ptr(pr.get());
        __int128 span = r->step > 0 ? (__int128)r->stop - r->start : (__int128)r->start - r->stop;
        unsigned __int128 cnt = 0;
        if (span > 0) {
            unsigned __int128 d = r->step > 0 ? (unsigned __int128)r->step : (unsigned __int128)(-(__int128)r->step);
            cnt = ((unsigned __int128)span + d - 1) / d;
        }
        if (cnt > (unsigned __int128)INT64_MAX)
            pyl_error(vm, EXC_OVERFLOW, "Python int too large to convert to C ssize_t");
        if (k > 0 && (unsigned __int128)k > cnt)
            pyl_error(vm, EXC_VALUE, "sample larger than population");
        if (cnt <= (unsigned __int128)INT64_MAX) {
            Root<List> out(vm, pyl_new_list(vm));
            if (k == 0)
                return out.value();
            int64_t n64 = (int64_t)cnt;
            Root<Dict> sel(vm, pyl_new_dict(vm)); // 下标 → 实际取用下标（隐式交换）
            for (int64_t i = 0; i < k; i++) {
                int64_t j = i + (int64_t)(rng_next(vm) % (uint64_t)(n64 - i));
                Value kj = pyl_int(vm, j), ki = pyl_int(vm, i);
                Value vj = kj, vi = ki;
                dict_get(vm, ::pyl::root_arg(vm, sel), kj, &vj); // 未命中时保持 kj（= 下标自身）
                dict_get(vm, ::pyl::root_arg(vm, sel), ki, &vi);
                dict_set(vm, ::pyl::root_arg(vm, sel), kj, vi);
                dict_set(vm, ::pyl::root_arg(vm, sel), ki, vj);
                int64_t idx = 0;
                v_as_int64(vm, vj, &idx);
                Range *rc = (Range *)v_ptr(pr.get()); // 按根槽重取当前 Range
                __int128 val = (__int128)rc->start + (__int128)rc->step * (__int128)idx;
                {
                    Value iv = pyl_int(vm, (int64_t)val);
                    NoGCGuard ng(vm);
                    list_push(vm, out.raw(ng), iv);
                }
            }
            return out.value();
        }
    }
    Root<List> l(vm, pyl_new_list(vm)); // 物化跨 iternext（可入脚本 __next__ 触发 GC）
    IterGuard ig(vm, ARG(0));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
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
    gc_barrier_holder(vm, (GCObject *)v_ptr(l.value())); // 洗牌重排+截断：全块标脏
    return v_ptrv(l);
}
// getrandbits(k)：k∈[1,63]（无符号 64 位需 BigInt，暂不提供——上限 63 避符号位）
static Value rd_getrandbits(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    int64_t k;
    if (!v_as_int64(vm, ARG(0), &k) || k < 1 || k > 63)
        pyl_error(vm, EXC_VALUE, "getrandbits: k must be in 1..63");
    return pyl_int(vm, (int64_t)(rng_next(vm) >> (64 - k)));
}
static Value rd_randbytes(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    int64_t n;
    if (!v_as_int64(vm, ARG(0), &n) || n < 0)
        pyl_error(vm, EXC_VALUE, "randbytes: n must be >= 0");
    if (n > (int64_t)0x7FFFFFFF)
        pyl_error(vm, EXC_OVERFLOW, "randbytes: too large");
    Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + (size_t)n + 1);
    b->len = (uint32_t)n;
    b->hash = 0;
    b->data[n] = '\0';
    uint32_t filled = 0;
    while (filled < (uint64_t)n) {
        uint64_t r = rng_next(vm);
        uint32_t chunk = (uint64_t)n - filled < 8 ? (uint32_t)((uint64_t)n - filled) : 8;
        for (uint32_t k = 0; k < chunk; k++)
            b->data[filled + k] = (uint8_t)(r >> (8 * k));
        filled += chunk;
    }
    return v_ptrv(b);
}

void stdlib_reg_math_random(VM &vm) {
    Module *math = stdlib_new_module(vm, "math");
    stdlib_mod_fn(vm, math, "sqrt", mm_sqrt);
    stdlib_mod_fn(vm, math, "sin", mm_sin);
    stdlib_mod_fn(vm, math, "cos", mm_cos);
    stdlib_mod_fn(vm, math, "tan", mm_tan);
    stdlib_mod_fn(vm, math, "asin", mm_asin);
    stdlib_mod_fn(vm, math, "acos", mm_acos);
    stdlib_mod_fn(vm, math, "atan", mm_atan);
    stdlib_mod_fn(vm, math, "atan2", mm_atan2);
    stdlib_mod_fn(vm, math, "exp", mm_exp);
    stdlib_mod_fn(vm, math, "log", mm_log);
    stdlib_mod_fn(vm, math, "log2", mm_log2);
    stdlib_mod_fn(vm, math, "log10", mm_log10);
    stdlib_mod_fn(vm, math, "floor", mm_floor);
    stdlib_mod_fn(vm, math, "ceil", mm_ceil);
    stdlib_mod_fn(vm, math, "fabs", mm_fabs);
    stdlib_mod_fn(vm, math, "pow", mm_pow);
    stdlib_mod_fn(vm, math, "gcd", mm_gcd);
    stdlib_mod_fn(vm, math, "lcm", mm_lcm);
    stdlib_mod_fn(vm, math, "isqrt", mm_isqrt);
    stdlib_mod_fn(vm, math, "factorial", mm_factorial);
    stdlib_mod_fn(vm, math, "hypot", mm_hypot);
    stdlib_mod_fn(vm, math, "fmod", mm_fmod);
    stdlib_mod_fn(vm, math, "isnan", mm_isnan);
    stdlib_mod_fn(vm, math, "isinf", mm_isinf);
    stdlib_mod_fn(vm, math, "isfinite", mm_isfinite); // 顺修：random float 种子路径依赖
    stdlib_mod_fn(vm, math, "acosh", mm_acosh);
    stdlib_mod_fn(vm, math, "asinh", mm_asinh);
    stdlib_mod_fn(vm, math, "atanh", mm_atanh);
    stdlib_mod_fn(vm, math, "cbrt", mm_cbrt);
    stdlib_mod_fn(vm, math, "cosh", mm_cosh);
    stdlib_mod_fn(vm, math, "sinh", mm_sinh);
    stdlib_mod_fn(vm, math, "tanh", mm_tanh);
    stdlib_mod_fn(vm, math, "degrees", mm_degrees);
    stdlib_mod_fn(vm, math, "radians", mm_radians);
    stdlib_mod_fn(vm, math, "erf", mm_erf);
    stdlib_mod_fn(vm, math, "erfc", mm_erfc);
    stdlib_mod_fn(vm, math, "exp2", mm_exp2);
    stdlib_mod_fn(vm, math, "expm1", mm_expm1);
    stdlib_mod_fn(vm, math, "log1p", mm_log1p);
    stdlib_mod_fn(vm, math, "trunc", mm_trunc);
    stdlib_mod_fn(vm, math, "copysign", mm_copysign);
    stdlib_mod_fn(vm, math, "ldexp", mm_ldexp);
    stdlib_mod_fn(vm, math, "nextafter", mm_nextafter);
    stdlib_mod_fn(vm, math, "remainder", mm_remainder);
    stdlib_mod_fn(vm, math, "fma", mm_fma);
    stdlib_mod_fn(vm, math, "gamma", mm_gamma);
    stdlib_mod_fn(vm, math, "lgamma", mm_lgamma);
    stdlib_mod_fn(vm, math, "frexp", mm_frexp);
    stdlib_mod_fn(vm, math, "modf", mm_modf);
    stdlib_mod_fn(vm, math, "ulp", mm_ulp);
    stdlib_mod_fn(vm, math, "isclose", mm_isclose);
    stdlib_mod_fn(vm, math, "dist", mm_dist);
    stdlib_mod_fn(vm, math, "fsum", mm_fsum);
    stdlib_mod_fn(vm, math, "prod", mm_prod);
    stdlib_mod_fn(vm, math, "sumprod", mm_sumprod);
    stdlib_mod_fn(vm, math, "comb", mm_comb);
    stdlib_mod_fn(vm, math, "perm", mm_perm);
    stdlib_mod_num(vm, math, "pi", 3.141592653589793);
    stdlib_mod_num(vm, math, "e", 2.718281828459045);
    stdlib_mod_num(vm, math, "tau", 6.283185307179586);
    stdlib_mod_num(vm, math, "inf", HUGE_VAL);
    stdlib_mod_num(vm, math, "nan", HUGE_VAL - HUGE_VAL);

    // 模块名 _random（单下划线=原生内核：xorshift64* 的 9 个热小函数）
    Module *random = stdlib_new_module(vm, "_random");
    stdlib_mod_fn(vm, random, "random", rd_random);
    stdlib_mod_fn(vm, random, "randint", rd_randint);
    stdlib_mod_fn(vm, random, "seed", rd_seed);
    stdlib_mod_fn(vm, random, "choice", rd_choice);
    stdlib_mod_fn(vm, random, "shuffle", rd_shuffle);
    stdlib_mod_fn(vm, random, "randrange", rd_randrange);
    stdlib_mod_fn(vm, random, "uniform", rd_uniform);
    stdlib_mod_fn(vm, random, "sample", rd_sample);
    stdlib_mod_fn(vm, random, "getrandbits", rd_getrandbits);
    stdlib_mod_fn(vm, random, "randbytes", rd_randbytes);
}

} // namespace pyl

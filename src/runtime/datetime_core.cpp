// datetime_core.cpp — _datetime 原生热路径内核（日期算术 / ISO 解析格式化）。
// 纯数值算法在 C++ 内完成，避免脚本层大量函数调用与属性访问；脚本层 datetime.pyl
// 保留完整 API/校验，仅在可判定范围内走本内核（超出 int64 等回退脚本路径）。

#include "stdlib_internal.h"
#include "../pyl.h"

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace pyl {

namespace {

#define PARG(i) (vm.co->vs.slots[ab + (i)])

static constexpr int64_t US_DAY = 86400000LL * 1000LL;

static int64_t floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    int64_t r = a % b;
    if (r != 0 && ((r < 0) != (b < 0)))
        q--;
    return q;
}

static int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= (m <= 2) ? 1 : 0;
    int64_t era = floor_div(y, 400);
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *oy, int64_t *om, int64_t *od) {
    z += 719468;
    int64_t era = floor_div(z, 146097);
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp + (mp < 10 ? 3 : -9);
    *oy = y + (m <= 2 ? 1 : 0);
    *om = m;
    *od = d;
}

static bool arg_i64(VM &vm, uint32_t ab, int idx, int64_t *out) {
    return v_as_int64(vm, PARG(idx), out);
}

static Value mk7(VM &vm, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e, int64_t f, int64_t g) {
    Value v[7] = {pyl_int(vm, a), pyl_int(vm, b), pyl_int(vm, c), pyl_int(vm, d),
                  pyl_int(vm, e), pyl_int(vm, f), pyl_int(vm, g)};
    return v_ptrv(pyl_new_tuple(vm, v, 7));
}

// add_wall(y,mo,d,h,mi,s,us, delta_us) → (y,mo,d,h,mi,s,us) 或 None（非 int64 回退）
static Value n_add_wall(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 8)
        return VAL_NONE;
    int64_t y, mo, d, h, mi, s, us, delta;
    if (!arg_i64(vm, ab, 0, &y) || !arg_i64(vm, ab, 1, &mo) || !arg_i64(vm, ab, 2, &d) ||
        !arg_i64(vm, ab, 3, &h) || !arg_i64(vm, ab, 4, &mi) || !arg_i64(vm, ab, 5, &s) ||
        !arg_i64(vm, ab, 6, &us) || !arg_i64(vm, ab, 7, &delta))
        return VAL_NONE;
    if (y < 1 || y > 9999 || mo < 1 || mo > 12 || d < 1 || d > 31)
        return VAL_NONE;
    int64_t days = days_from_civil(y, mo, d);
    // wall_us 与 delta 相加可能超 int64：用 __int128 判断并计算
    __int128 total = ((__int128)days * 86400 + h * 3600 + mi * 60 + s) * 1000000 + us + delta;
    if (total < -((__int128)1 << 62) || total > ((__int128)1 << 62))
        return VAL_NONE; // 超出安全 int64 范围：回退脚本 big-int 路径
    int64_t t = (int64_t)total;
    int64_t ndays = floor_div(t, US_DAY);
    int64_t rem = t - ndays * US_DAY;
    int64_t ny, nm, nd;
    civil_from_days(ndays, &ny, &nm, &nd);
    if (ny < 1 || ny > 9999)
        pyl_error(vm, EXC_OVERFLOW, "date value out of range");
    int64_t secs = rem / 1000000;
    int64_t mus = rem % 1000000;
    return mk7(vm, ny, nm, nd, secs / 3600, (secs / 60) % 60, secs % 60, mus);
}

// total_us(y,mo,d,h,mi,s,us) → int（墙钟总微秒；非 int64 回退 None）
static Value n_total_us(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 7)
        return VAL_NONE;
    int64_t y, mo, d, h, mi, s, us;
    if (!arg_i64(vm, ab, 0, &y) || !arg_i64(vm, ab, 1, &mo) || !arg_i64(vm, ab, 2, &d) ||
        !arg_i64(vm, ab, 3, &h) || !arg_i64(vm, ab, 4, &mi) || !arg_i64(vm, ab, 5, &s) ||
        !arg_i64(vm, ab, 6, &us))
        return VAL_NONE;
    if (y < 1 || y > 9999 || mo < 1 || mo > 12 || d < 1 || d > 31)
        return VAL_NONE;
    int64_t days = days_from_civil(y, mo, d);
    __int128 total = ((__int128)days * 86400 + h * 3600 + mi * 60 + s) * 1000000 + us;
    if (total < -((__int128)1 << 62) || total > ((__int128)1 << 62))
        return VAL_NONE;
    return pyl_int(vm, (int64_t)total);
}

// diff_us(y1..us1, y2..us2) → int（self - other，墙钟差；非 int64 回退 None）
static Value n_diff_us(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 14)
        return VAL_NONE;
    int64_t y1, mo1, d1, h1, mi1, s1, us1, y2, mo2, d2, h2, mi2, s2, us2;
    if (!arg_i64(vm, ab, 0, &y1) || !arg_i64(vm, ab, 1, &mo1) || !arg_i64(vm, ab, 2, &d1) ||
        !arg_i64(vm, ab, 3, &h1) || !arg_i64(vm, ab, 4, &mi1) || !arg_i64(vm, ab, 5, &s1) ||
        !arg_i64(vm, ab, 6, &us1) || !arg_i64(vm, ab, 7, &y2) || !arg_i64(vm, ab, 8, &mo2) ||
        !arg_i64(vm, ab, 9, &d2) || !arg_i64(vm, ab, 10, &h2) || !arg_i64(vm, ab, 11, &mi2) ||
        !arg_i64(vm, ab, 12, &s2) || !arg_i64(vm, ab, 13, &us2))
        return VAL_NONE;
    if (y1 < 1 || y1 > 9999 || mo1 < 1 || mo1 > 12 || d1 < 1 || d1 > 31 ||
        y2 < 1 || y2 > 9999 || mo2 < 1 || mo2 > 12 || d2 < 1 || d2 > 31)
        return VAL_NONE;
    int64_t d1d = days_from_civil(y1, mo1, d1);
    int64_t d2d = days_from_civil(y2, mo2, d2);
    __int128 t1 = ((__int128)d1d * 86400 + h1 * 3600 + mi1 * 60 + s1) * 1000000 + us1;
    __int128 t2 = ((__int128)d2d * 86400 + h2 * 3600 + mi2 * 60 + s2) * 1000000 + us2;
    __int128 diff = t1 - t2;
    if (diff < -((__int128)1 << 62) || diff > ((__int128)1 << 62))
        return VAL_NONE;
    return pyl_int(vm, (int64_t)diff);
}

static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static int two_digit(const char *p) { return (p[0] - '0') * 10 + (p[1] - '0'); }

// parse_iso19(s) → (y,mo,d,h,mi,s) 或 None（形状/范围不符交回脚本慢路径报错）
static Value n_parse_iso19(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        return VAL_NONE;
    Value sv = PARG(0);
    if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_STR))
        return VAL_NONE;
    Str *s = (Str *)v_ptr(sv);
    if (s->len != 19)
        return VAL_NONE;
    const char *p = s->data;
    if (p[4] != '-' || p[7] != '-' || (p[10] != 'T' && p[10] != 't' && p[10] != ' ') || p[13] != ':' ||
        p[16] != ':')
        return VAL_NONE;
    for (int i = 0; i < 19; i++) {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16)
            continue;
        if (!is_digit(p[i]))
            return VAL_NONE;
    }
    int y = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
    int mo = two_digit(p + 5);
    int d = two_digit(p + 8);
    int h = two_digit(p + 11);
    int mi = two_digit(p + 14);
    int ss = two_digit(p + 17);
    if (y < 1 || y > 9999 || mo < 1 || mo > 12 || h < 0 || h > 23 || mi < 0 || mi > 59 || ss < 0 ||
        ss > 59)
        return VAL_NONE;
    static const int MDAY[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int dim = MDAY[mo - 1];
    if (mo == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0))
        dim = 29;
    if (d < 1 || d > dim)
        return VAL_NONE;
    Value v[6] = {pyl_int(vm, y), pyl_int(vm, mo), pyl_int(vm, d),
                  pyl_int(vm, h), pyl_int(vm, mi), pyl_int(vm, ss)};
    return v_ptrv(pyl_new_tuple(vm, v, 6));
}

// fmt_iso(y,mo,d,h,mi,s,us, sep_str) → str 或 None（非 auto/非法参数回退脚本）
static Value n_fmt_iso(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 8)
        return VAL_NONE;
    int64_t y, mo, d, h, mi, s, us;
    if (!arg_i64(vm, ab, 0, &y) || !arg_i64(vm, ab, 1, &mo) || !arg_i64(vm, ab, 2, &d) ||
        !arg_i64(vm, ab, 3, &h) || !arg_i64(vm, ab, 4, &mi) || !arg_i64(vm, ab, 5, &s) ||
        !arg_i64(vm, ab, 6, &us))
        return VAL_NONE;
    if (y < 1 || y > 9999 || mo < 1 || mo > 12 || d < 1 || d > 31)
        return VAL_NONE;
    Value sepv = PARG(7);
    if (!(v_is_ptr(sepv) && v_ptr(sepv)->tt == T_STR))
        return VAL_NONE;
    Str *sep = (Str *)v_ptr(sepv);
    if (sep->len != 1)
        return VAL_NONE;
    char sepch = sep->data[0];
    char buf[64];
    int n;
    if (us)
        n = snprintf(buf, sizeof(buf), "%04lld-%02lld-%02lld%c%02lld:%02lld:%02lld.%06lld", (long long)y,
                     (long long)mo, (long long)d, sepch, (long long)h, (long long)mi, (long long)s,
                     (long long)us);
    else
        n = snprintf(buf, sizeof(buf), "%04lld-%02lld-%02lld%c%02lld:%02lld:%02lld", (long long)y,
                     (long long)mo, (long long)d, sepch, (long long)h, (long long)mi, (long long)s);
    if (n <= 0)
        return VAL_NONE;
    uint32_t out_len = (size_t)n < sizeof(buf) ? (uint32_t)n : (uint32_t)(sizeof(buf) - 1);
    return v_ptrv(pyl_str_new(vm, buf, out_len, false));
}

} // namespace

// ============================================================================
// 原生值对象：datetime.timedelta / datetime.datetime（内联标量字段）
// ============================================================================

static constexpr __int128 US_DAY_128 = (__int128)86400000000LL;
static constexpr __int128 TD_MIN_128 = -(__int128)999999999 * US_DAY_128;
static constexpr __int128 TD_MAX_128 = (__int128)1000000000 * US_DAY_128 - 1;

static __int128 floor_div128(__int128 a, __int128 b) {
    __int128 q = a / b;
    __int128 r = a % b;
    if (r != 0 && ((r < 0) != (b < 0)))
        q--;
    return q;
}

static bool str_lit(const Str *s, const char *lit) {
    size_t n = strlen(lit);
    return s && s->len == n && memcmp(s->data, lit, n) == 0;
}

static Value i128_to_value(VM &vm, __int128 v) {
    if (v >= (__int128)INT64_MIN && v <= (__int128)INT64_MAX)
        return pyl_int(vm, (int64_t)v);
    bool neg = v < 0;
    unsigned __int128 u = neg ? (unsigned __int128)(-(v + 1)) + 1 : (unsigned __int128)v;
    char buf[64];
    int pos = (int)sizeof(buf);
    do {
        buf[--pos] = (char)('0' + (int)(u % 10));
        u /= 10;
    } while (u);
    if (neg)
        buf[--pos] = '-';
    bool ok = false;
    BigInt *b = bi_from_dec(vm, buf + pos, (uint32_t)(sizeof(buf) - (size_t)pos), &ok);
    return bi_canonical(vm, b);
}

static bool value_to_i128(VM &vm, Value v, __int128 *out) {
    int64_t i;
    if (v_as_int64(vm, v, &i)) {
        *out = i;
        return true;
    }
    if (v_is_bigint(v)) {
        BigInt *b = (BigInt *)v_ptr(v);
        unsigned __int128 mag = 0;
        for (uint32_t k = b->len; k-- > 0;) {
            if (mag > (((unsigned __int128)1 << 100) >> 30))
                return false;
            mag = (mag << 30) | b->limbs[k];
        }
        if (mag > ((unsigned __int128)1 << 126))
            return false;
        *out = b->neg ? -(__int128)mag : (__int128)mag;
        return true;
    }
    return false;
}

static __int128 round_half_even_double(VM &vm, double v) {
    if (!std::isfinite(v) || v > 1e30 || v < -1e30)
        pyl_error(vm, EXC_OVERFLOW, "date value out of range");
    __int128 f = (__int128)v;
    double r = v - (double)f;
    if (r > 0.5 || (r == 0.5 && (f % 2 != 0)))
        f += 1;
    else if (r < -0.5 || (r == -0.5 && (f % 2 != 0)))
        f -= 1;
    return f;
}

static Value mk_timedelta(VM &vm, __int128 us) {
    if (us < TD_MIN_128 || us > TD_MAX_128)
        pyl_error(vm, EXC_OVERFLOW, "days=%lld; must have magnitude <= 999999999",
                  (long long)floor_div128(us, US_DAY_128));
    TimeDelta *td = (TimeDelta *)gc_alloc(vm, T_TIMEDELTA, sizeof(TimeDelta));
    td->us = us;
    return v_ptrv(td);
}

// non-reentrant: 仅分配并初始化 DateTime，无用户代码/GC 点。
static Value mk_datetime(VM &vm, int y, int mo, int d, int h, int mi, int s, int us, Value tz, int fold) {
    DateTime *dt = (DateTime *)gc_alloc(vm, T_DATETIME, sizeof(DateTime));
    dt->year = y;
    dt->month = (uint8_t)mo;
    dt->day = (uint8_t)d;
    dt->hour = (uint8_t)h;
    dt->minute = (uint8_t)mi;
    dt->second = (uint8_t)s;
    dt->fold = (uint8_t)fold;
    dt->microsecond = (uint32_t)us;
    dt->tzinfo = tz;
    if (dt->tzinfo != VAL_NONE && dt->tzinfo != VAL_UNDEF)
        gc_barrier(vm, (GCObject *)dt, dt->tzinfo);
    return v_ptrv(dt);
}

static bool leap_year(int64_t y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

static int64_t days_in_month(int64_t y, int64_t m) {
    static const int MDAY[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m == 2 && leap_year(y))
        return 29;
    return MDAY[m - 1];
}

static void check_date_v(VM &vm, int64_t y, int64_t m, int64_t d) {
    if (y < 1 || y > 9999)
        pyl_error(vm, EXC_VALUE, "year %lld is out of range", (long long)y);
    if (m < 1 || m > 12)
        pyl_error(vm, EXC_VALUE, "month must be in 1..12");
    if (d < 1 || d > days_in_month(y, m))
        pyl_error(vm, EXC_VALUE, "day is out of range for month");
}

static void check_time_v(VM &vm, int64_t h, int64_t mi, int64_t s, int64_t us) {
    if (h < 0 || h > 23)
        pyl_error(vm, EXC_VALUE, "hour must be in 0..23");
    if (mi < 0 || mi > 59)
        pyl_error(vm, EXC_VALUE, "minute must be in 0..59");
    if (s < 0 || s > 59)
        pyl_error(vm, EXC_VALUE, "second must be in 0..59");
    if (us < 0 || us > 999999)
        pyl_error(vm, EXC_VALUE, "microsecond must be in 0..999999");
}

static bool tz_is_valid(VM &vm, Value tz) {
    if (tz == VAL_NONE)
        return true;
    if (!vm.dt_tzinfo_type || !v_is_ptr(tz) || v_ptr(tz)->tt != T_INSTANCE)
        return false;
    Type *t = ((Instance *)v_ptr(tz))->type;
    for (uint32_t i = 0; t && i < t->nmro; i++)
        if (t->mro[i] == vm.dt_tzinfo_type)
            return true;
    return false;
}

static bool kw_get(VM &vm, Handle<Dict> kw, const char *name, Value *out) {
    if (!kw || !kw->elive)
        return false;
    Str *k = pyl_str_c(vm, name);
    return dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), k, out);
}

static void kw_check_unknown(VM &vm, Handle<Dict> kw, const char *const *names, int nn, const char *who) {
    if (!kw || !kw->elive)
        return;
    for (uint32_t i = 0; i < kw->esize; i++) {
        Value k = kw->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        bool ok = false;
        if (v_is_ptr(k) && v_ptr(k)->tt == T_STR) {
            for (int j = 0; j < nn && !ok; j++)
                ok = str_lit((Str *)v_ptr(k), names[j]);
        }
        if (!ok)
            pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%s'", who,
                      v_is_ptr(k) && v_ptr(k)->tt == T_STR ? ((Str *)v_ptr(k))->data : "?");
    }
}

static int64_t parse_int_arg(VM &vm, Value v, const char *what) {
    __int128 x;
    if (!value_to_i128(vm, v, &x)) {
        if (v_is_double(v))
            pyl_error(vm, EXC_TYPE, "'float' object cannot be interpreted as an integer");
        if (v_is_bigint(v))
            pyl_error(vm, EXC_OVERFLOW, "Python int too large to convert to C long");
        pyl_error(vm, EXC_TYPE, "integer argument expected, got '%s'", pyl_type_name(vm, v));
    }
    if (x < (__int128)INT64_MIN || x > (__int128)INT64_MAX)
        pyl_error(vm, EXC_OVERFLOW, "Python int too large to convert to C long");
    (void)what;
    return (int64_t)x;
}

static void parse_td_arg(VM &vm, Value v, bool *isf, __int128 *iv, double *dv) {
    if (v_is_double(v)) {
        *isf = true;
        *dv = v_dbl(v);
        *iv = 0;
        return;
    }
    __int128 x;
    if (value_to_i128(vm, v, &x)) {
        *isf = false;
        *iv = x;
        *dv = (double)x;
        return;
    }
    if (v_is_bigint(v))
        pyl_error(vm, EXC_OVERFLOW, "date value out of range");
    pyl_error(vm, EXC_TYPE, "unsupported type for timedelta component: '%s'", pyl_type_name(vm, v));
}

Value pyl_timedelta_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    static const char *const NAMES[7] = {"days", "seconds", "microseconds", "milliseconds",
                                         "minutes", "hours", "weeks"};
    if (nargs > 7)
        pyl_error(vm, EXC_TYPE, "timedelta() takes at most 7 arguments");
    bool isf[7] = {false, false, false, false, false, false, false};
    __int128 iv[7] = {0, 0, 0, 0, 0, 0, 0};
    double dv[7] = {0, 0, 0, 0, 0, 0, 0};
    bool have[7] = {false, false, false, false, false, false, false};
    for (int i = 0; i < nargs; i++) {
        Value v = vm.co->vs.slots[args_base + (uint32_t)i];
        parse_td_arg(vm, v, &isf[i], &iv[i], &dv[i]);
        have[i] = true;
    }
    if (kw && kw->elive) {
        for (int i = 0; i < 7; i++) {
            Value v;
            if (kw_get(vm, kw, NAMES[i], &v)) {
                if (have[i])
                    pyl_error(vm, EXC_TYPE, "timedelta() got multiple values for argument '%s'", NAMES[i]);
                parse_td_arg(vm, v, &isf[i], &iv[i], &dv[i]);
                have[i] = true;
            }
        }
        kw_check_unknown(vm, kw, NAMES, 7, "timedelta");
    }
    bool anyf = false;
    for (int i = 0; i < 7; i++)
        anyf = anyf || isf[i];
    __int128 us;
    if (!anyf) {
        __int128 days = iv[0], seconds = iv[1], microseconds = iv[2], milliseconds = iv[3];
        __int128 minutes = iv[4], hours = iv[5], weeks = iv[6];
        __int128 t0, t1, t2, t3, t4, base, us_base, us_ms;
        if (__builtin_mul_overflow(weeks, (__int128)604800, &t0) ||
            __builtin_mul_overflow(days, (__int128)86400, &t1) ||
            __builtin_mul_overflow(hours, (__int128)3600, &t2) ||
            __builtin_mul_overflow(minutes, (__int128)60, &t3) ||
            __builtin_add_overflow(t0, t1, &t4) ||
            __builtin_add_overflow(t4, t2, &t4) ||
            __builtin_add_overflow(t4, t3, &t4) ||
            __builtin_add_overflow(t4, seconds, &base) ||
            __builtin_mul_overflow(base, (__int128)1000000, &us_base) ||
            __builtin_mul_overflow(milliseconds, (__int128)1000, &us_ms) ||
            __builtin_add_overflow(us_base, us_ms, &us) ||
            __builtin_add_overflow(us, microseconds, &us))
            pyl_error(vm, EXC_OVERFLOW, "timedelta # of days is too large");
    } else {
        double days = dv[0], seconds = dv[1], microseconds = dv[2], milliseconds = dv[3];
        double minutes = dv[4], hours = dv[5], weeks = dv[6];
        double base = weeks * 604800.0 + days * 86400.0 + hours * 3600.0 + minutes * 60.0 + seconds;
        us = round_half_even_double(vm, base * 1000000.0 + milliseconds * 1000.0 + microseconds);
    }
    return mk_timedelta(vm, us);
}

Value pyl_timedelta_from_us(VM &vm, __int128 us) { return mk_timedelta(vm, us); }

Value pyl_datetime_from_fields(VM &vm, int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, int64_t s,
                               int64_t us, Value tz, int64_t fold) {
    check_date_v(vm, y, mo, d);
    check_time_v(vm, h, mi, s, us);
    if (fold != 0 && fold != 1)
        pyl_error(vm, EXC_VALUE, "fold must be either 0 or 1");
    if (!tz_is_valid(vm, tz))
        pyl_error(vm, EXC_TYPE, "tzinfo argument must be None or of a tzinfo subclass");
    return mk_datetime(vm, (int)y, (int)mo, (int)d, (int)h, (int)mi, (int)s, (int)us, tz, (int)fold);
}

Value pyl_datetime_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    static const char *const NAMES[9] = {"year", "month", "day", "hour", "minute",
                                         "second", "microsecond", "tzinfo", "fold"};
    if (nargs > 8)
        pyl_error(vm, EXC_TYPE, "datetime() takes at most 8 arguments");
    int64_t iv[7] = {0, 0, 0, 0, 0, 0, 0};
    bool have[7] = {false, false, false, false, false, false, false};
    // non-reentrant: kw_get/parse_int_arg/tz_is_valid 均无用户代码/GC 点。
    Value ptz = VAL_NONE;
    int64_t fold = 0;
    for (int i = 0; i < nargs; i++) {
        Value v = vm.co->vs.slots[args_base + (uint32_t)i];
        if (i == 7) {
            ptz = v;
        } else {
            iv[i] = parse_int_arg(vm, v, NAMES[i]);
            have[i] = true;
        }
    }
    if (kw && kw->elive) {
        for (int i = 0; i < 8; i++) {
            Value v;
            if (kw_get(vm, kw, NAMES[i], &v)) {
                bool dup = i == 7 ? (nargs > 7) : have[i];
                if (dup)
                    pyl_error(vm, EXC_TYPE, "datetime() got multiple values for argument '%s'", NAMES[i]);
                if (i == 7)
                    ptz = v;
                else {
                    iv[i] = parse_int_arg(vm, v, NAMES[i]);
                    have[i] = true;
                }
            }
        }
        Value fv;
        if (kw_get(vm, kw, "fold", &fv))
            fold = parse_int_arg(vm, fv, "fold");
        kw_check_unknown(vm, kw, NAMES, 9, "datetime");
    }
    if (!have[0] || !have[1] || !have[2])
        pyl_error(vm, EXC_TYPE, "function missing required argument 'year' (pos %d)",
                  !have[0] ? 1 : !have[1] ? 2 : 3);
    check_date_v(vm, iv[0], iv[1], iv[2]);
    check_time_v(vm, iv[3], iv[4], iv[5], iv[6]);
    if (fold != 0 && fold != 1)
        pyl_error(vm, EXC_VALUE, "fold must be either 0 or 1");
    if (!tz_is_valid(vm, ptz))
        pyl_error(vm, EXC_TYPE, "tzinfo argument must be None or of a tzinfo subclass");
    return mk_datetime(vm, (int)iv[0], (int)iv[1], (int)iv[2], (int)iv[3], (int)iv[4], (int)iv[5], (int)iv[6], ptz,
                       (int)fold);
}

static __int128 dt_wall_us(const DateTime *d) {
    int64_t days = days_from_civil(d->year, d->month, d->day);
    return ((__int128)days * 86400 + d->hour * 3600 + d->minute * 60 + d->second) * 1000000 + d->microsecond;
}

// maybe-reentrant: pyl_getattr/pyl_call 可执行用户代码；parg 根跨其重入，fn 由 pyl_call 入口复制成根（传不钉）。
static Value tz_call_utcoffset(VM &vm, Value tz, Value arg) {
    Root<Value> ptz(vm, tz);
    Root<Value> parg(vm, arg);
    Str *nm = pyl_str_c(vm, "utcoffset");
    Value fn = pyl_getattr(vm, ptz.get(), nm);
    Value a = parg.get();
    return pyl_call(vm, fn, &a, 1);
}

static __int128 tz_offset_value(VM &vm, Value off) {
    if (off == VAL_NONE)
        return 0;
    if (!(v_is_ptr(off) && v_ptr(off)->tt == T_TIMEDELTA))
        pyl_error(vm, EXC_TYPE, "utcoffset() must return None or timedelta, not '%s'", pyl_type_name(vm, off));
    __int128 us = ((TimeDelta *)v_ptr(off))->us;
    if (us <= -US_DAY_128 || us >= US_DAY_128)
        pyl_error(vm, EXC_VALUE, "utcoffset() must be strictly between -timedelta(hours=24) and "
                                 "timedelta(hours=24)");
    return us;
}

static __int128 dt_offset_us(VM &vm, Value tz, Value dtv) {
    if (tz == VAL_NONE)
        return 0;
    Value off = tz_call_utcoffset(vm, tz, dtv);
    return tz_offset_value(vm, off);
}

static __int128 dt_total_us(VM &vm, Value v) {
    DateTime *d = (DateTime *)v_ptr(v);
    __int128 wall = dt_wall_us(d);
    Value tz = d->tzinfo;
    if (tz != VAL_NONE)
        wall -= dt_offset_us(vm, tz, v);
    return wall;
}

static Value dt_add_td(VM &vm, Value dtv, __int128 delta) {
    DateTime *d = (DateTime *)v_ptr(dtv);
    // 常见整天 ±1（timedelta(days=1) 等）：只做日历字段进位/借位，免 days_from_civil+civil_from_days 两次除法链
    if (delta == US_DAY_128 || delta == -US_DAY_128) {
        int64_t y = d->year, mo = d->month, dd = d->day;
        if (delta == US_DAY_128) {
            dd++;
            if (dd > days_in_month(y, mo)) {
                dd = 1;
                if (++mo > 12) {
                    mo = 1;
                    y++;
                }
            }
        } else {
            if (--dd < 1) {
                if (--mo < 1) {
                    mo = 12;
                    y--;
                }
                dd = days_in_month(y, mo);
            }
        }
        if (y >= 1 && y <= 9999)
            return mk_datetime(vm, (int)y, (int)mo, (int)dd, d->hour, d->minute, d->second, d->microsecond,
                               d->tzinfo, d->fold);
    }
    __int128 wall = dt_wall_us(d) + delta;
    __int128 days128 = floor_div128(wall, US_DAY_128);
    if (days128 < (__int128)INT64_MIN || days128 > (__int128)INT64_MAX)
        pyl_error(vm, EXC_OVERFLOW, "date value out of range");
    int64_t days = (int64_t)days128;
    int64_t y = 0, mo = 0, dd = 0;
    civil_from_days(days, &y, &mo, &dd);
    if (y < 1 || y > 9999)
        pyl_error(vm, EXC_OVERFLOW, "date value out of range");
    __int128 rem = wall - days128 * US_DAY_128;
    int64_t rem64 = (int64_t)rem;
    int64_t secs = rem64 / 1000000;
    int64_t us = rem64 % 1000000;
    return mk_datetime(vm, (int)y, (int)mo, (int)dd, (int)(secs / 3600), (int)((secs / 60) % 60),
                       (int)(secs % 60), (int)us, d->tzinfo, d->fold);
}

static Value td_mul_value(VM &vm, Value td, Value n) {
    __int128 us = ((TimeDelta *)v_ptr(td))->us;
    if (v_is_double(n))
        return mk_timedelta(vm, round_half_even_double(vm, (double)us * v_dbl(n)));
    __int128 iv;
    if (!value_to_i128(vm, n, &iv))
        pyl_error(vm, EXC_OVERFLOW, "date value out of range");
    __int128 prod;
    if (__builtin_mul_overflow(us, iv, &prod))
        pyl_error(vm, EXC_OVERFLOW, "days=0; must have magnitude <= 999999999");
    return mk_timedelta(vm, prod);
}

Value pyl_timedelta_neg(VM &vm, Value v) {
    return mk_timedelta(vm, -((TimeDelta *)v_ptr(v))->us);
}

Value pyl_timedelta_abs(VM &vm, Value v) {
    __int128 us = ((TimeDelta *)v_ptr(v))->us;
    return mk_timedelta(vm, us < 0 ? -us : us);
}

Value pyl_datetime_arith(VM &vm, Op op, Value a, Value b) {
    bool adt = v_is_ptr(a) && v_ptr(a)->tt == T_DATETIME;
    bool bdt = v_is_ptr(b) && v_ptr(b)->tt == T_DATETIME;
    bool atd = v_is_ptr(a) && v_ptr(a)->tt == T_TIMEDELTA;
    bool btd = v_is_ptr(b) && v_ptr(b)->tt == T_TIMEDELTA;
    if (adt && btd) {
        __int128 delta = ((TimeDelta *)v_ptr(b))->us;
        if (op == OP_ADD)
            return dt_add_td(vm, a, delta);
        if (op == OP_SUB)
            return dt_add_td(vm, a, -delta);
        return VAL_UNDEF;
    }
    if (atd && bdt && op == OP_ADD)
        return dt_add_td(vm, b, ((TimeDelta *)v_ptr(a))->us);
    if (adt && bdt) {
        if (op != OP_SUB)
            return VAL_UNDEF;
        bool an = ((DateTime *)v_ptr(a))->tzinfo == VAL_NONE;
        bool bn = ((DateTime *)v_ptr(b))->tzinfo == VAL_NONE;
        if (an != bn)
            pyl_error(vm, EXC_TYPE, "can't subtract offset-naive and offset-aware datetimes");
        return mk_timedelta(vm, dt_total_us(vm, a) - dt_total_us(vm, b));
    }
    if (atd && btd) {
        __int128 x = ((TimeDelta *)v_ptr(a))->us, y = ((TimeDelta *)v_ptr(b))->us;
        switch (op) {
        case OP_ADD:
            return mk_timedelta(vm, x + y);
        case OP_SUB:
            return mk_timedelta(vm, x - y);
        case OP_IDIV:
            if (y == 0)
                pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
            return i128_to_value(vm, floor_div128(x, y));
        case OP_DIV:
            if (y == 0)
                pyl_error(vm, EXC_ZERODIV, "division by zero");
            return v_dblv((double)x / (double)y);
        case OP_MOD:
            if (y == 0)
                pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
            return mk_timedelta(vm, x - floor_div128(x, y) * y);
        default:
            return VAL_UNDEF;
        }
    }
    if (atd && (v_is_int_kind(vm, b) || v_is_bigint(b) || v_is_double(b))) {
        __int128 x = ((TimeDelta *)v_ptr(a))->us;
        if (op == OP_MUL)
            return td_mul_value(vm, a, b);
        if (op == OP_DIV) {
            double n = v_is_double(b) ? v_dbl(b) : (double)parse_int_arg(vm, b, "divisor");
            if (n == 0.0)
                pyl_error(vm, EXC_ZERODIV, "division by zero");
            return mk_timedelta(vm, round_half_even_double(vm, (double)x / n));
        }
        if (op == OP_IDIV && !v_is_double(b)) {
            int64_t n = parse_int_arg(vm, b, "divisor");
            if (n == 0)
                pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
            return mk_timedelta(vm, floor_div128(x, (__int128)n));
        }
        return VAL_UNDEF;
    }
    if (btd && (v_is_int_kind(vm, a) || v_is_bigint(a) || v_is_double(a)) && op == OP_MUL)
        return td_mul_value(vm, b, a);
    return VAL_UNDEF;
}

bool pyl_datetime_eq(VM &vm, Value a, Value b) {
    if (!v_is_ptr(a) || !v_is_ptr(b) || v_ptr(a)->tt != v_ptr(b)->tt)
        return false;
    if (v_ptr(a)->tt == T_TIMEDELTA)
        return ((TimeDelta *)v_ptr(a))->us == ((TimeDelta *)v_ptr(b))->us;
    if (v_ptr(a)->tt != T_DATETIME)
        return false;
    DateTime *da = (DateTime *)v_ptr(a), *db = (DateTime *)v_ptr(b);
    if ((da->tzinfo == VAL_NONE) != (db->tzinfo == VAL_NONE))
        return false;
    if (da->tzinfo == VAL_NONE)
        return dt_wall_us(da) == dt_wall_us(db);
    return dt_total_us(vm, a) == dt_total_us(vm, b);
}

int pyl_datetime_cmp(VM &vm, Value a, Value b) {
    bool atd = v_is_ptr(a) && v_ptr(a)->tt == T_TIMEDELTA;
    bool btd = v_is_ptr(b) && v_ptr(b)->tt == T_TIMEDELTA;
    if (atd && btd) {
        __int128 x = ((TimeDelta *)v_ptr(a))->us, y = ((TimeDelta *)v_ptr(b))->us;
        return x < y ? -1 : x > y ? 1 : 0;
    }
    bool adt = v_is_ptr(a) && v_ptr(a)->tt == T_DATETIME;
    bool bdt = v_is_ptr(b) && v_ptr(b)->tt == T_DATETIME;
    if (adt && bdt) {
        bool an = ((DateTime *)v_ptr(a))->tzinfo == VAL_NONE;
        bool bn = ((DateTime *)v_ptr(b))->tzinfo == VAL_NONE;
        if (an != bn)
            pyl_error(vm, EXC_TYPE, "can't compare offset-naive and offset-aware datetimes");
        __int128 x = an ? dt_wall_us((DateTime *)v_ptr(a)) : dt_total_us(vm, a);
        __int128 y = bn ? dt_wall_us((DateTime *)v_ptr(b)) : dt_total_us(vm, b);
        return x < y ? -1 : x > y ? 1 : 0;
    }
    pyl_error(vm, EXC_TYPE, "'<' not supported between instances of '%s' and '%s'", pyl_type_name(vm, a),
              pyl_type_name(vm, b));
}

uint64_t pyl_datetime_hash(VM &vm, Value v) {
    __int128 x;
    if (v_is_ptr(v) && v_ptr(v)->tt == T_TIMEDELTA)
        x = ((TimeDelta *)v_ptr(v))->us;
    else
        x = dt_total_us(vm, v);
    return pyl_hash(vm, i128_to_value(vm, x));
}

bool pyl_datetime_truthy(VM &vm, Value v) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_TIMEDELTA)
        return ((TimeDelta *)v_ptr(v))->us != 0;
    return true;
}

// non-reentrant: 仅分配整数与元组，无用户代码/GC 点。
bool pyl_dt_mk_t(VM &vm, Value obj, Value *out) {
    if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_DATETIME)
        return false;
    DateTime *d = (DateTime *)v_ptr(obj);
    Value vals[9] = {pyl_int(vm, d->year), pyl_int(vm, d->month), pyl_int(vm, d->day),
                     pyl_int(vm, d->hour), pyl_int(vm, d->minute), pyl_int(vm, d->second),
                     pyl_int(vm, (int64_t)d->microsecond), d->tzinfo, pyl_int(vm, d->fold)};
    *out = v_ptrv(pyl_new_tuple(vm, vals, 9));
    return true;
}

bool pyl_dt_getattr(VM &vm, Value obj, Str *name, Value *out) {
    if (!v_is_ptr(obj))
        return false;
    if (v_ptr(obj)->tt == T_TIMEDELTA) {
        TimeDelta *td = (TimeDelta *)v_ptr(obj);
        if (str_lit(name, "days")) {
            *out = pyl_int(vm, (int64_t)floor_div128(td->us, US_DAY_128));
            return true;
        }
        if (str_lit(name, "seconds")) {
            __int128 s = floor_div128(td->us, 1000000);
            __int128 r = s % 86400;
            if (r < 0)
                r += 86400;
            *out = pyl_int(vm, (int64_t)r);
            return true;
        }
        if (str_lit(name, "microseconds")) {
            __int128 r = td->us % 1000000;
            if (r < 0)
                r += 1000000;
            *out = pyl_int(vm, (int64_t)r);
            return true;
        }
        if (str_lit(name, "_us")) {
            *out = i128_to_value(vm, td->us);
            return true;
        }
        return false;
    }
    if (v_ptr(obj)->tt == T_DATETIME) {
        DateTime *d = (DateTime *)v_ptr(obj);
        if (str_lit(name, "year")) {
            *out = pyl_int(vm, d->year);
            return true;
        }
        if (str_lit(name, "month")) {
            *out = pyl_int(vm, d->month);
            return true;
        }
        if (str_lit(name, "day")) {
            *out = pyl_int(vm, d->day);
            return true;
        }
        if (str_lit(name, "hour")) {
            *out = pyl_int(vm, d->hour);
            return true;
        }
        if (str_lit(name, "minute")) {
            *out = pyl_int(vm, d->minute);
            return true;
        }
        if (str_lit(name, "second")) {
            *out = pyl_int(vm, d->second);
            return true;
        }
        if (str_lit(name, "microsecond")) {
            *out = pyl_int(vm, (int64_t)d->microsecond);
            return true;
        }
        if (str_lit(name, "fold")) {
            *out = pyl_int(vm, d->fold);
            return true;
        }
        if (str_lit(name, "tzinfo")) {
            *out = d->tzinfo;
            return true;
        }
        if (str_lit(name, "_t"))
            return pyl_dt_mk_t(vm, obj, out);
        return false;
    }
    return false;
}

Str *pyl_timedelta_str(VM &vm, Value v) {
    TimeDelta *td = (TimeDelta *)v_ptr(v);
    __int128 us = td->us;
    if (us == 0)
        return pyl_str_new(vm, "0:00:00", 7, false);
    __int128 days = floor_div128(us, US_DAY_128);
    __int128 rem = us - days * US_DAY_128;
    int64_t secs = (int64_t)(rem / 1000000);
    int mus = (int)(rem % 1000000);
    int h = (int)(secs / 3600);
    int mi = (int)((secs / 60) % 60);
    int s = (int)(secs % 60);
    char buf[128];
    int n = 0;
    if (days != 0) {
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%lld day%s, ", (long long)days,
                      (days != 1 && days != -1) ? "s" : "");
    }
    if (mus)
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%d:%02d:%02d.%06d", h, mi, s, mus);
    else
        n += snprintf(buf + n, sizeof(buf) - (size_t)n, "%d:%02d:%02d", h, mi, s);
    return pyl_str_new(vm, buf, (uint32_t)n, false);
}

Str *pyl_timedelta_repr(VM &vm, Value v) {
    TimeDelta *td = (TimeDelta *)v_ptr(v);
    __int128 us = td->us;
    __int128 days = floor_div128(us, US_DAY_128);
    __int128 rem = us - days * US_DAY_128;
    int64_t secs = (int64_t)((rem / 1000000) % 86400);
    int mus = (int)(rem % 1000000);
    if (days == 0 && secs == 0 && mus == 0)
        return pyl_str_new(vm, "datetime.timedelta(0)", 21, false);
    std::string s = "datetime.timedelta(";
    bool first = true;
    if (days != 0) {
        s += "days=";
        s += std::to_string((long long)days);
        first = false;
    }
    if (secs != 0) {
        if (!first)
            s += ", ";
        s += "seconds=";
        s += std::to_string(secs);
        first = false;
    }
    if (mus != 0) {
        if (!first)
            s += ", ";
        s += "microseconds=";
        s += std::to_string(mus);
    }
    s += ")";
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

static std::string iso_offset_str(__int128 off_us) {
    bool neg = off_us < 0;
    unsigned __int128 v = neg ? -(unsigned __int128)off_us : (unsigned __int128)off_us;
    long long secs = (long long)(v / 1000000);
    long long h = secs / 3600;
    long long mi = (secs / 60) % 60;
    long long ss = secs % 60;
    char buf[32];
    if (ss)
        snprintf(buf, sizeof(buf), "%c%02lld:%02lld:%02lld", neg ? '-' : '+', h, mi, ss);
    else
        snprintf(buf, sizeof(buf), "%c%02lld:%02lld", neg ? '-' : '+', h, mi);
    return std::string(buf);
}

static Str *dt_iso_format(VM &vm, Value dtv, const char *sep, size_t seplen, const char *timespec) {
    DateTime *d = (DateTime *)v_ptr(dtv);
    std::string s;
    char buf[96];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d", (int)d->year, (int)d->month, (int)d->day);
    s += buf;
    s.append(sep, seplen);
    int h = d->hour, mi = d->minute, sc = d->second;
    uint32_t us = d->microsecond;
    if (strcmp(timespec, "auto") == 0) {
        if (us)
            snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%06u", h, mi, sc, us);
        else
            snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, mi, sc);
    } else if (strcmp(timespec, "hours") == 0) {
        snprintf(buf, sizeof(buf), "%02d", h);
    } else if (strcmp(timespec, "minutes") == 0) {
        snprintf(buf, sizeof(buf), "%02d:%02d", h, mi);
    } else if (strcmp(timespec, "seconds") == 0) {
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, mi, sc);
    } else if (strcmp(timespec, "milliseconds") == 0) {
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03u", h, mi, sc, us / 1000);
    } else if (strcmp(timespec, "microseconds") == 0) {
        snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%06u", h, mi, sc, us);
    } else {
        pyl_error(vm, EXC_VALUE, "Unknown timespec value");
    }
    s += buf;
    if (d->tzinfo != VAL_NONE) {
        Value off = tz_call_utcoffset(vm, d->tzinfo, VAL_NONE);
        if (off != VAL_NONE) {
            if (!(v_is_ptr(off) && v_ptr(off)->tt == T_TIMEDELTA))
                pyl_error(vm, EXC_TYPE, "utcoffset() must return None or timedelta, not '%s'",
                          pyl_type_name(vm, off));
            s += iso_offset_str(((TimeDelta *)v_ptr(off))->us);
        }
    }
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

Str *pyl_datetime_str(VM &vm, Value v) { return dt_iso_format(vm, v, " ", 1, "auto"); }

Str *pyl_datetime_repr(VM &vm, Value v) {
    DateTime *d = (DateTime *)v_ptr(v);
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "datetime.datetime(%d, %d, %d, %d, %d", (int)d->year, (int)d->month,
                     (int)d->day, (int)d->hour, (int)d->minute);
    std::string s(buf, (size_t)n);
    if (d->second || d->microsecond) {
        s += ", ";
        s += std::to_string((int)d->second);
        if (d->microsecond) {
            s += ", ";
            s += std::to_string((int)d->microsecond);
        }
    }
    if (d->tzinfo != VAL_NONE) {
        Root<Value> ptz(vm, d->tzinfo);
        Str *r = pyl_repr(vm, ptz.get());
        s += ", tzinfo=";
        s.append(r->data, r->len);
    }
    if (d->fold)
        s += ", fold=1";
    s += ")";
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

static Value make_timezone_offset(VM &vm, int64_t off_sec) {
    if (!vm.dt_timezone_type)
        pyl_error(vm, EXC_RUNTIME, "datetime.timezone type not initialized");
    Value td = mk_timedelta(vm, (__int128)off_sec * 1000000);
    Value arg = td;
    return pyl_call(vm, v_ptrv(vm.dt_timezone_type), &arg, 1);
}

static bool parse_iso_dt(VM &vm, Str *s, int64_t *oy, int64_t *omo, int64_t *od, int64_t *oh, int64_t *omi,
                         int64_t *os, int64_t *ous, Value *otz) {
    const char *p = s->data;
    uint32_t n = s->len;
    uint32_t i = 0;
    int y = 0, mo = 0, d = 0;
    if (n >= 10 && p[4] == '-' && p[7] == '-') {
        for (int k = 0; k < 10; k++) {
            if (k == 4 || k == 7)
                continue;
            if (!is_digit(p[k]))
                return false;
        }
        y = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
        mo = two_digit(p + 5);
        d = two_digit(p + 8);
        i = 10;
    } else if (n >= 8 && is_digit(p[0]) && is_digit(p[1]) && is_digit(p[2]) && is_digit(p[3]) && is_digit(p[4]) &&
               is_digit(p[5]) && is_digit(p[6]) && is_digit(p[7])) {
        y = (p[0] - '0') * 1000 + (p[1] - '0') * 100 + (p[2] - '0') * 10 + (p[3] - '0');
        mo = two_digit(p + 4);
        d = two_digit(p + 6);
        i = 8;
    } else {
        return false;
    }
    if (y < 1 || y > 9999 || mo < 1 || mo > 12 || d < 1 || d > days_in_month(y, mo))
        return false;
    int h = 0, mi = 0, sc = 0, us = 0;
    int64_t off = 0;
    bool has_off = false;
    if (i < n) {
        i++; // 分隔符（CPython 3.11+ 任意单字符）
        if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
            return false;
        h = two_digit(p + i);
        i += 2;
        if (i < n && p[i] == ':') {
            i++;
            if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
                return false;
            mi = two_digit(p + i);
            i += 2;
            if (i < n && p[i] == ':') {
                i++;
                if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
                    return false;
                sc = two_digit(p + i);
                i += 2;
            }
        } else if (i < n && is_digit(p[i])) {
            if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
                return false;
            mi = two_digit(p + i);
            i += 2;
            if (i < n && is_digit(p[i])) {
                if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
                    return false;
                sc = two_digit(p + i);
                i += 2;
            }
        }
        if (i < n && (p[i] == '.' || p[i] == ',')) {
            i++;
            uint32_t start = i;
            int digits = 0;
            while (i < n && is_digit(p[i]) && digits < 6) {
                digits++;
                i++;
            }
            if (digits == 0 || (i < n && is_digit(p[i])))
                return false;
            int v = 0;
            for (int k = 0; k < digits; k++)
                v = v * 10 + (p[start + (uint32_t)k] - '0');
            for (int k = digits; k < 6; k++)
                v *= 10;
            us = v;
        }
        if (i < n) {
            if (p[i] == 'Z' || p[i] == 'z') {
                has_off = true;
                off = 0;
                i++;
            } else if (p[i] == '+' || p[i] == '-') {
                int sign = p[i] == '+' ? 1 : -1;
                i++;
                if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
                    return false;
                int oh2 = two_digit(p + i);
                i += 2;
                int om2 = 0, os2 = 0;
                if (i < n && p[i] == ':') {
                    i++;
                    if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
                        return false;
                    om2 = two_digit(p + i);
                    i += 2;
                    if (i < n && p[i] == ':') {
                        i++;
                        if (i + 2 > n || !is_digit(p[i]) || !is_digit(p[i + 1]))
                            return false;
                        os2 = two_digit(p + i);
                        i += 2;
                    }
                } else if (i + 2 <= n && is_digit(p[i]) && is_digit(p[i + 1])) {
                    om2 = two_digit(p + i);
                    i += 2;
                    if (i + 2 <= n && is_digit(p[i]) && is_digit(p[i + 1])) {
                        os2 = two_digit(p + i);
                        i += 2;
                    }
                }
                if (oh2 > 23 || om2 > 59 || os2 > 59)
                    return false;
                off = (int64_t)sign * (oh2 * 3600 + om2 * 60 + os2);
                has_off = true;
            } else {
                return false;
            }
        }
        if (i != n)
            return false;
    }
    if (h < 0 || h > 23 || mi < 0 || mi > 59 || sc < 0 || sc > 59)
        return false;
    *oy = y;
    *omo = mo;
    *od = d;
    *oh = h;
    *omi = mi;
    *os = sc;
    *ous = us;
    *otz = has_off ? make_timezone_offset(vm, off) : VAL_NONE;
    return true;
}

// ---------------- NativeFn 入口 ----------------

static Value n_new_timedelta_us(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "missing argument");
    Value v = PARG(0);
    __int128 us;
    if (v_is_double(v))
        us = round_half_even_double(vm, v_dbl(v));
    else if (!value_to_i128(vm, v, &us))
        pyl_error(vm, EXC_TYPE, "timedelta._mk() expects int");
    return mk_timedelta(vm, us);
}

static Value n_mk_datetime(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 9)
        pyl_error(vm, EXC_TYPE, "datetime._mk_t() expects 9 fields");
    int64_t y, mo, d, h, mi, s, us, fold;
    if (!arg_i64(vm, ab, 0, &y) || !arg_i64(vm, ab, 1, &mo) || !arg_i64(vm, ab, 2, &d) ||
        !arg_i64(vm, ab, 3, &h) || !arg_i64(vm, ab, 4, &mi) || !arg_i64(vm, ab, 5, &s) ||
        !arg_i64(vm, ab, 6, &us) || !arg_i64(vm, ab, 8, &fold))
        pyl_error(vm, EXC_TYPE, "datetime._mk_t() field must be int");
    return pyl_datetime_from_fields(vm, y, mo, d, h, mi, s, us, PARG(7), fold);
}

static Value n_dt_add(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "missing argument");
    Value a = PARG(0), b = PARG(1);
    if (!(v_is_ptr(a) && v_ptr(a)->tt == T_DATETIME))
        return vm.not_impl;
    Value r = pyl_datetime_arith(vm, OP_ADD, a, b);
    return r == VAL_UNDEF ? vm.not_impl : r;
}

static Value n_dt_sub(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "missing argument");
    Value a = PARG(0), b = PARG(1);
    if (!(v_is_ptr(a) && v_ptr(a)->tt == T_DATETIME))
        return vm.not_impl;
    Value r = pyl_datetime_arith(vm, OP_SUB, a, b);
    return r == VAL_UNDEF ? vm.not_impl : r;
}

static Value n_adopt_type(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_adopt_type() expects 2 arguments");
    Value nv = PARG(0), sv = PARG(1);
    if (!(v_is_ptr(nv) && v_ptr(nv)->tt == T_TYPE) || !(v_is_ptr(sv) && v_ptr(sv)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "_adopt_type() expects type objects");
    Root<Value> pnv(vm, nv), psv(vm, sv);
    Type *nt = (Type *)v_ptr(pnv.get());
    Type *st = (Type *)v_ptr(psv.get());
    Root<Value> pk(vm, VAL_NONE), pv(vm, VAL_NONE); // 循环复用根槽
    for (uint32_t i = 0;; i++) {
        Dict *sd = st->dict;
        if (!sd || i >= sd->esize)
            break;
        Value k = sd->entries[i].k;
        if (k == VAL_UNDEF || !(v_is_ptr(k) && v_ptr(k)->tt == T_STR))
            continue;
        pk.rebind(k);
        pv.rebind(sd->entries[i].v);
        Value dummy;
        if (nt->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, nt->dict), (Str *)v_ptr(pk.get()), &dummy))
            continue;
        dict_set(vm, ::pyl::root_arg(vm, nt->dict), pk.get(), pv.get());
    }
    vm.type_dict_epoch++;
    return VAL_NONE;
}

static Value n_bind_datetime(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "_bind_datetime() expects 3 arguments");
    Value dv = PARG(0), tv = PARG(1), tzv = PARG(2);
    if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_TYPE) || !(v_is_ptr(tv) && v_ptr(tv)->tt == T_TYPE) ||
        !(v_is_ptr(tzv) && v_ptr(tzv)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "_bind_datetime() expects type objects");
    vm.dt_date_type = (Type *)v_ptr(dv);
    vm.dt_tzinfo_type = (Type *)v_ptr(tv);
    vm.dt_timezone_type = (Type *)v_ptr(tzv);
    Type *dt = vm.prim_types[PK_DATETIME];
    dt->mro[0] = dt;
    dt->mro[1] = vm.dt_date_type;
    gc_barrier(vm, (GCObject *)dt, v_ptrv(vm.dt_date_type));
    dt->mro[2] = vm.object_type;
    gc_barrier(vm, (GCObject *)dt, v_ptrv(vm.object_type));
    dt->nmro = 3;
    dt->bases = nullptr;
    dt->nbases = 0;
    vm.type_dict_epoch++;
    return VAL_NONE;
}

static Value n_set_attr(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "_set_attr() expects 3 arguments");
    Value tv = PARG(0), nv = PARG(1);
    if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_TYPE) || !(v_is_ptr(nv) && v_ptr(nv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "_set_attr() expects type and str name");
    Value v = PARG(2);
    Type *t = (Type *)v_ptr(tv);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), (Str *)v_ptr(nv), v);
    vm.type_dict_epoch++;
    return VAL_NONE;
}

static Value m_dt_isoformat(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "isoformat() missing self");
    Value self = PARG(0);
    if (!(v_is_ptr(self) && v_ptr(self)->tt == T_DATETIME))
        pyl_error(vm, EXC_TYPE, "descriptor 'isoformat' requires a datetime object");
    std::string sep = "T";
    std::string timespec = "auto";
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "isoformat() takes at most 2 arguments");
    if (nargs >= 2) {
        Value sv = PARG(1);
        if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "isoformat() argument 1 must be str");
        Str *ss = (Str *)v_ptr(sv);
        sep.assign(ss->data, ss->len);
    }
    if (nargs >= 3) {
        Value tv = PARG(2);
        if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "isoformat() argument 2 must be str");
        Str *ts = (Str *)v_ptr(tv);
        timespec.assign(ts->data, ts->len);
    }
    if (kw && kw->elive) {
        static const char *const NAMES[2] = {"sep", "timespec"};
        Value kv;
        if (kw_get(vm, kw, "sep", &kv)) {
            if (nargs >= 2)
                pyl_error(vm, EXC_TYPE, "isoformat() got multiple values for argument 'sep'");
            if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "isoformat() argument 1 must be str");
            Str *ss = (Str *)v_ptr(kv);
            sep.assign(ss->data, ss->len);
        }
        if (kw_get(vm, kw, "timespec", &kv)) {
            if (nargs >= 3)
                pyl_error(vm, EXC_TYPE, "isoformat() got multiple values for argument 'timespec'");
            if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "isoformat() argument 2 must be str");
            Str *ts = (Str *)v_ptr(kv);
            timespec.assign(ts->data, ts->len);
        }
        kw_check_unknown(vm, kw, NAMES, 2, "isoformat");
    }
    return v_ptrv(dt_iso_format(vm, self, sep.data(), sep.size(), timespec.c_str()));
}

static Value m_td_total_seconds(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(PARG(0)) && v_ptr(PARG(0))->tt == T_TIMEDELTA))
        pyl_error(vm, EXC_TYPE, "descriptor 'total_seconds' requires a timedelta object");
    __int128 us = ((TimeDelta *)v_ptr(PARG(0)))->us;
    return v_dblv((double)us / 1000000.0);
}

static Value m_dt_fromisoformat(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "fromisoformat() missing argument 's'");
    Value sv = PARG(1);
    if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "fromisoformat: argument must be str");
    Str *s = (Str *)v_ptr(sv);
    int64_t y, mo, d, h, mi, sc, us;
    Value tz = VAL_NONE;
    if (!parse_iso_dt(vm, s, &y, &mo, &d, &h, &mi, &sc, &us, &tz))
        pyl_error(vm, EXC_VALUE, "Invalid isoformat string: '%s'", s->data);
    return mk_datetime(vm, (int)y, (int)mo, (int)d, (int)h, (int)mi, (int)sc, (int)us, tz, 0);
}

static void install_classmethod(VM &vm, Type *t, const char *name, NativeFn fn) {
    Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->owner = VAL_NONE;
    n->name = pyl_str_c(vm, name);
    if (n->name)
        gc_barrier(vm, (GCObject *)n, v_ptrv(n->name));
    n->fn = fn;
    n->user = nullptr;
    n->user_free = nullptr;
    n->flags = 0;
    n->mode = NATIVE_SYNC;
    n->block_fn = nullptr;
    Wrapper *w = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
    w->kind = W_CLASSMETHOD;
    w->a = v_ptrv(n);
    gc_barrier(vm, (GCObject *)w, w->a);
    w->b = VAL_NONE;
    w->c = VAL_NONE;
    w->d = VAL_NONE;
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, name), v_ptrv(w));
}

void rt_register_datetime_native(VM &vm) {
    reg_method(vm, PK_DATETIME, "isoformat", m_dt_isoformat);
    reg_method(vm, PK_TIMEDELTA, "total_seconds", m_td_total_seconds);
}

void rt_register_datetime_kernel(VM &vm) {
    Module *m = stdlib_new_module(vm, "_datetime");
    stdlib_mod_fn(vm, m, "add_wall", n_add_wall);
    stdlib_mod_fn(vm, m, "total_us", n_total_us);
    stdlib_mod_fn(vm, m, "diff_us", n_diff_us);
    stdlib_mod_fn(vm, m, "parse_iso19", n_parse_iso19);
    stdlib_mod_fn(vm, m, "fmt_iso", n_fmt_iso);
    stdlib_mod_fn(vm, m, "_new_timedelta_us", n_new_timedelta_us);
    stdlib_mod_fn(vm, m, "_mk_datetime", n_mk_datetime);
    stdlib_mod_fn(vm, m, "_dt_add", n_dt_add);
    stdlib_mod_fn(vm, m, "_dt_sub", n_dt_sub);
    stdlib_mod_fn(vm, m, "_adopt_type", n_adopt_type);
    stdlib_mod_fn(vm, m, "_bind_datetime", n_bind_datetime);
    stdlib_mod_fn(vm, m, "_set_attr", n_set_attr);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "timedelta"),
                 v_ptrv(vm.prim_types[PK_TIMEDELTA]));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "datetime"),
                 v_ptrv(vm.prim_types[PK_DATETIME]));
    install_classmethod(vm, vm.prim_types[PK_DATETIME], "fromisoformat", m_dt_fromisoformat);
}

} // namespace pyl

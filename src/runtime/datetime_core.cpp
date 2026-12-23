// datetime_core.cpp — _datetime 原生热路径内核（日期算术 / ISO 解析格式化）。
// 纯数值算法在 C++ 内完成，避免脚本层大量函数调用与属性访问；脚本层 datetime.pyl
// 保留完整 API/校验，仅在可判定范围内走本内核（超出 int64 等回退脚本路径）。

#include "stdlib_internal.h"
#include "../pyl.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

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
    return v_ptrv(pyl_str_new(vm, buf, (uint32_t)n, false));
}

} // namespace

void rt_register_datetime_kernel(VM &vm) {
    Module *m = stdlib_new_module(vm, "_datetime");
    stdlib_mod_fn(vm, m, "add_wall", n_add_wall);
    stdlib_mod_fn(vm, m, "total_us", n_total_us);
    stdlib_mod_fn(vm, m, "diff_us", n_diff_us);
    stdlib_mod_fn(vm, m, "parse_iso19", n_parse_iso19);
    stdlib_mod_fn(vm, m, "fmt_iso", n_fmt_iso);
}

} // namespace pyl

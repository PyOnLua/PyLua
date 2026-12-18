// stdlib_time.cpp — _time 原生模块

#include "stdlib_internal.h"

namespace pyl {

// ---------------- time ----
double stdlib_now_sec() {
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
static Value tm_time(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)vm;
    (void)args_base;
    (void)nargs;
    return v_dblv(stdlib_now_sec());
}
static Value tm_time_ns(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    using namespace std::chrono;
    auto ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    return pyl_int(vm, (int64_t)ns);
}
static Value tm_sleep(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    double sec = stdlib_argd(vm, args_base, 0);
    if (!(sec >= 0.0))
        sec = 0.0;
    if (sec > 3600.0)
        sec = 3600.0; // 上限防滥用
#ifdef _WIN32
    Sleep((DWORD)(sec * 1000.0));
#else
    struct timespec ts;
    ts.tv_sec = (time_t)sec;
    ts.tv_nsec = (long)((sec - (double)ts.tv_sec) * 1e9);
    if (ts.tv_nsec < 0)
        ts.tv_nsec = 0;
    if (ts.tv_nsec >= 1000000000L)
        ts.tv_nsec = 999999999L;
    nanosleep(&ts, nullptr);
#endif
    return VAL_NONE;
}
static Value tm_clock(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    return v_dblv((double)clock() / CLOCKS_PER_SEC);
}
static Value tm_monotonic(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)vm;
    (void)args_base;
    (void)nargs;
    using namespace std::chrono;
    return v_dblv(duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count());
}

// ---------------- time 平台扩展 ----
// 原生 _time 返回 CPython struct_time 的 9 元组底座
// (year, mon, mday, hour, min, sec, wday(Mon=0), yday(1-based), isdst)；
// struct_time 类由脚本层 stdlib/time.pyl 提供（Phase A time 拆分）。
static Value tm_seq(VM &vm, const struct tm *t) {
    Value a[9] = {
        pyl_int(vm, t->tm_year + 1900),    pyl_int(vm, t->tm_mon + 1), pyl_int(vm, t->tm_mday),
        pyl_int(vm, t->tm_hour),           pyl_int(vm, t->tm_min),     pyl_int(vm, t->tm_sec),
        pyl_int(vm, (t->tm_wday + 6) % 7), // Monday=0
        pyl_int(vm, t->tm_yday + 1),       pyl_int(vm, t->tm_isdst),
    };
    return v_ptrv(pyl_new_tuple(vm, a, 9));
}
// 线程安全的时间拆分：localtime/gmtime 返回进程级静态缓冲，threads 模块下各线程并发调用会互踩
#ifdef _WIN32
// Windows CRT localtime_s/gmtime_s 拒收负 timestamp；按 CPython _PyTime_windows_filetime
// 走 FILETIME（1601 起 100ns）→ SYSTEMTIME → 本地时区规则，支持 1970 前历史日期。
static bool tm_split_windows_neg(time_t tt, bool local, struct tm *out) {
    const ULONGLONG SECS_BETWEEN_EPOCHS = 11644473600ULL;
    if (tt < -(time_t)SECS_BETWEEN_EPOCHS)
        return false;
    ULONGLONG ticks = ((ULONGLONG)tt + SECS_BETWEEN_EPOCHS) * 10000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)ticks;
    ft.dwHighDateTime = (DWORD)(ticks >> 32);
    SYSTEMTIME sutc, sres;
    if (!FileTimeToSystemTime(&ft, &sutc))
        return false;
    if (local) {
        if (!SystemTimeToTzSpecificLocalTime(nullptr, &sutc, &sres))
            return false;
    } else {
        sres = sutc;
    }
    static const int cum[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    int y = sres.wYear;
    bool leap = (y % 4 == 0) && ((y % 100 != 0) || (y % 400 == 0));
    int yday = cum[sres.wMonth - 1] + (int)sres.wDay;
    if (leap && sres.wMonth > 2)
        yday++;
    out->tm_year = (int)sres.wYear - 1900;
    out->tm_mon = (int)sres.wMonth - 1;
    out->tm_mday = (int)sres.wDay;
    out->tm_hour = (int)sres.wHour;
    out->tm_min = (int)sres.wMinute;
    out->tm_sec = (int)sres.wSecond;
    out->tm_wday = (int)sres.wDayOfWeek;
    out->tm_yday = yday - 1; // CRT tm_yday 为 0 基（tm_seq 再 +1 成 struct_time 口径）
    out->tm_isdst = local ? -1 : 0;
    return true;
}
#endif
static bool tm_split(time_t tt, bool local, struct tm *out) {
#ifdef _WIN32
    if (tt >= 0)
        return local ? localtime_s(out, &tt) == 0 : gmtime_s(out, &tt) == 0;
    return tm_split_windows_neg(tt, local, out);
#else
    return local ? localtime_r(&tt, out) != nullptr : gmtime_r(&tt, out) != nullptr;
#endif
}
static Value tm_localtime(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    time_t tt = time(nullptr);
    if (nargs >= 1) {
        int64_t ts;
        if (!v_as_int64(vm, ARG(0), &ts))
            pyl_error(vm, EXC_TYPE, "localtime expects int");
        tt = (time_t)ts;
    }
    struct tm tmbuf;
    if (!tm_split(tt, true, &tmbuf))
        pyl_error(vm, EXC_VALUE, "timestamp out of range");
    return tm_seq(vm, &tmbuf);
}
static Value tm_gmtime(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    time_t tt = time(nullptr);
    if (nargs >= 1) {
        int64_t ts;
        if (!v_as_int64(vm, ARG(0), &ts))
            pyl_error(vm, EXC_TYPE, "gmtime expects int");
        tt = (time_t)ts;
    }
    struct tm tmbuf;
    if (!tm_split(tt, false, &tmbuf))
        pyl_error(vm, EXC_VALUE, "timestamp out of range");
    return tm_seq(vm, &tmbuf);
}
// 单实参序列 → int64 字段（struct_time / tuple / list 均可；脚本层传 tuple）
static int tm_seq_args(VM &vm, const Value &v, int64_t a[9]) {
    int n = 0;
    if (v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE) {
        Tuple *t = (Tuple *)v_ptr(v);
        for (; n < 9 && n < (int)t->len; n++)
            if (!v_as_int64(vm, t->items[n], &a[n]))
                pyl_error(vm, EXC_TYPE, "time field must be int");
    } else if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
        List *l = (List *)v_ptr(v);
        for (; n < 9 && n < (int)l->size; n++)
            if (!v_as_int64(vm, l->items[n], &a[n]))
                pyl_error(vm, EXC_TYPE, "time field must be int");
    } else {
        pyl_error(vm, EXC_TYPE, "expected a 9-sequence (struct_time), not %s", pyl_type_name(vm, v));
    }
    return n;
}
static void tm_from_seq(VM &vm, Value v, struct tm *t) {
    int64_t a[9] = {0, 1, 1, 0, 0, 0, 0, 1, -1};
    int n = tm_seq_args(vm, v, a);
    if (n < 6)
        pyl_error(vm, EXC_TYPE, "expected a 9-sequence (struct_time)");
    for (int i = 0; i < n; i++) // CPython PyArg_ParseTuple "i" 同型：C int 放不下即 OverflowError
        if (a[i] < (int64_t)INT_MIN || a[i] > (int64_t)INT_MAX)
            pyl_error(vm, EXC_OVERFLOW, "time field out of range");
    if (a[0] < (int64_t)INT_MIN + 1900)
        pyl_error(vm, EXC_OVERFLOW, "year out of range");
    if (a[1] < (int64_t)INT_MIN + 1)
        pyl_error(vm, EXC_OVERFLOW, "month out of range");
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
        if (wd < 0)
            pyl_error(vm, EXC_VALUE, "day of week out of range");
        t->tm_wday = (int)wd;
    } else {
        t->tm_wday = 0; // 缺省：C 周日（与 memset 等价，显式写出）
    }
    if (n >= 8)
        t->tm_yday = (int)(a[7] - 1);
    t->tm_isdst = n >= 9 ? (int)a[8] : -1; // 缺省 DST 未知 → libc 按本地规则判定
}
// CPython timemodule.c checktm 同型：strftime 前校验各字段。CRT 会按这些下标直接索引
// 星期/月份名表，越界值是越界读甚至 invalid-parameter 终止（审计-11 C6）。
// 0 值按 CPython 语义夹到最低合法值（-1 的月/年日视作缺省）。
static void tm_check_fields(VM &vm, struct tm *buf) {
    if (buf->tm_mon == -1)
        buf->tm_mon = 0;
    else if (buf->tm_mon < 0 || buf->tm_mon > 11)
        pyl_error(vm, EXC_VALUE, "month out of range");
    if (buf->tm_mday == 0)
        buf->tm_mday = 1;
    else if (buf->tm_mday < 0 || buf->tm_mday > 31)
        pyl_error(vm, EXC_VALUE, "day of month out of range");
    if (buf->tm_hour < 0 || buf->tm_hour > 23)
        pyl_error(vm, EXC_VALUE, "hour out of range");
    if (buf->tm_min < 0 || buf->tm_min > 59)
        pyl_error(vm, EXC_VALUE, "minute out of range");
    if (buf->tm_sec < 0 || buf->tm_sec > 61)
        pyl_error(vm, EXC_VALUE, "seconds out of range");
    if (buf->tm_wday < 0 || buf->tm_wday > 6)
        pyl_error(vm, EXC_VALUE, "day of week out of range");
    if (buf->tm_yday == -1)
        buf->tm_yday = 0;
    else if (buf->tm_yday < 0 || buf->tm_yday > 365)
        pyl_error(vm, EXC_VALUE, "day of year out of range");
}
static Value tm_mktime(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    struct tm t;
    tm_from_seq(vm, ARG(0), &t);
    return pyl_int(vm, (int64_t)mktime(&t));
}
static Value tm_strftime(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NA1();
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "strftime() argument 1 must be str, not %s", pyl_type_name(vm, ARG(0)));
    Str *fmt = (Str *)v_ptr(ARG(0));
    // 内嵌 NUL：CRT 只看 C 串，整串语义被静默截断——拒绝（审计-11 C6）
    if (memchr(fmt->data, '\0', fmt->len))
        pyl_error(vm, EXC_VALUE, "embedded null character");
    std::string fs(fmt->data, fmt->len);
    struct tm t;
    if (nargs >= 2) {
        tm_from_seq(vm, ARG(1), &t);
        tm_check_fields(vm, &t);
    } else {
        time_t now = time(nullptr);
        if (!tm_split(now, true, &t))
            pyl_error(vm, EXC_VALUE, "timestamp out of range");
    }
#ifdef _WIN32
    // CPython 仅在这些平台限制 strftime 年份范围（MSVC/Android/...；libc 不支持更早年份）
    if (t.tm_year + 1900 < 1 || t.tm_year + 1900 > 9999)
        pyl_error(vm, EXC_VALUE, "strftime() requires year in [1; 9999]");
#endif
#ifdef _WIN32
    IphGuard iph; // RAII：任何异常出口都恢复旧 handler（M29）
#endif
    // 输出缓冲动态扩容（CPython time_strftime1 同型）：固定 1024 在合法长输出下会失败。
    std::vector<char> buf;
    size_t grow_lim = 256 * (fs.size() ? fs.size() : 1);
    if (grow_lim > (size_t)(16u << 20))
        grow_lim = (size_t)(16u << 20);
    size_t cap = 1024, outlen = 0;
    bool bad_fmt = false;
    for (;;) {
        buf.resize(cap);
        errno = 0;
        size_t r = strftime(buf.data(), cap, fs.c_str(), &t);
        if (r == 0 && errno == EINVAL) { // 非法 % 指令（UCRT/msvcrt 同报 EINVAL）
            bad_fmt = true;
            break;
        }
        if (r == 0 && cap < grow_lim) {
            cap *= 2;
            continue;
        }
        outlen = r; // 0 且无 EINVAL：格式产生空结果（CPython 返回空串）
        break;
    }
    if (bad_fmt)
        pyl_error(vm, EXC_VALUE, "Invalid format string");
    return v_ptrv(pyl_str_new(vm, buf.data(), (uint32_t)outlen, false));
}

void stdlib_reg_time(VM &vm) {
    // _time：原生内核（Phase A time 拆分——struct_time/strptime/asctime 在 stdlib/time.pyl）
    Module *time = stdlib_new_module(vm, "_time");
    stdlib_mod_fn(vm, time, "time", tm_time);
    stdlib_mod_fn(vm, time, "time_ns", tm_time_ns);
    stdlib_mod_fn(vm, time, "clock", tm_clock);
    stdlib_mod_fn(vm, time, "monotonic", tm_monotonic);
    stdlib_mod_fn(vm, time, "sleep", tm_sleep);
    stdlib_mod_fn(vm, time, "localtime", tm_localtime);
    stdlib_mod_fn(vm, time, "gmtime", tm_gmtime);
    stdlib_mod_fn(vm, time, "mktime", tm_mktime);
    stdlib_mod_fn(vm, time, "strftime", tm_strftime);
}

} // namespace pyl

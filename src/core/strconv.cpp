// strconv.cpp — 数字↔字符串（int64、double 最短往返 repr）、format 精简规格。

#include "../pyl.h"
#include <charconv>
#include <clocale>
#include <string>
#include <vector>

namespace pyl {

// 输出侧：snprintf/vsnprintf 按 LC_NUMERIC 写小数点——统一改回 '.'（CPython 恒为 '.'）。
// 定义在下方（str_to_double_l10n 旁），fmt_buf 先用前向声明。
static void fix_locale_decimal(char *b, size_t n);

static Str *fmt_buf(VM &vm, char *buf, size_t bufsz, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf, bufsz, fmt, ap);
    va_end(ap);
    if (m < 0)
        m = 0;
    if (m >= (int)bufsz)
        m = (int)bufsz - 1; // 截断到实际写入长度
    fix_locale_decimal(buf, (size_t)m);
    return pyl_str_new(vm, buf, (uint32_t)m, false);
}

// 按码点精度截断：启用侧表的串直接用 offs[prec]（O(1)），否则回退逐码点扫描。
static uint32_t str_prec_cut(VM &vm, Str *s, uint32_t prec) {
    if (s->h.marked & GC_STR_SIDE) {
        if (const uint32_t *offs = pyl_str_pos_offsets(vm, s))
            return offs[prec];
    }
    return pyl_str_cp_to_byte(s, prec);
}

// 快速十进制：out 至少 24 字节；按两位一组查表写尾，再反转到 out。返回长度。
static uint32_t int64_to_dec_buf(char *out, int64_t i) {
    static const char DIG2[201] =
        "0001020304050607080910111213141516171819"
        "2021222324252627282930313233343536373839"
        "4041424344454647484950515253545556575859"
        "6061626364656667686970717273747576777879"
        "8081828384858687888990919293949596979899";
    bool neg = i < 0;
    uint64_t u = neg ? (uint64_t)(-(i + 1)) + 1 : (uint64_t)i;
    char tmp[24];
    uint32_t n = 0;
    while (u >= 100) {
        uint32_t r = (uint32_t)(u % 100);
        u /= 100;
        tmp[n++] = DIG2[r * 2 + 1];
        tmp[n++] = DIG2[r * 2];
    }
    if (u >= 10) {
        tmp[n++] = DIG2[u * 2 + 1];
        tmp[n++] = DIG2[u * 2];
    } else {
        tmp[n++] = (char)('0' + (uint32_t)u);
    }
    uint32_t w = 0;
    if (neg)
        out[w++] = '-';
    while (n > 0)
        out[w++] = tmp[--n];
    return w;
}
uint32_t pyl_i64_to_dec_buf(char *out, int64_t i) { return int64_to_dec_buf(out, i); }

Str *int_to_str(VM &vm, int64_t i) {
    // 整数缓存（str(i) 热点；-16..8191）。
    if (i >= -16 && i <= 8191) {
        uint32_t idx = (uint32_t)(i + 16);
        Str *s = vm.small_int_strs[idx];
        if (s)
            return s;
        char buf[24];
        uint32_t n = int64_to_dec_buf(buf, i);
        s = pyl_str_new(vm, buf, n, true);
        vm.small_int_strs[idx] = s;
        if (idx + 1 > vm.small_int_strs_hi)
            vm.small_int_strs_hi = idx + 1;
        return s;
    }
    char buf[24];
    uint32_t n = int64_to_dec_buf(buf, i);
    return pyl_str_new(vm, buf, n, false);
}

// 浮点格式快路径（to_chars / Ryu）：type ∈ f/F/e/E/g/G；返回写入长度，0 = 不支持（调用方回落 snprintf）。
// alt '#' 不在本函数处理（printf 的 # 语义不同，调用方保留原路径）。to_chars 恒输出 '.'，与 locale 无关。
static uint32_t fmt_double_fast(char *b, size_t bsz, double d, char type, int prec) {
    if (prec < 0 || prec > 512 || bsz < 2)
        return 0;
    bool upper = type == 'E' || type == 'F' || type == 'G';
    char lt = upper ? (char)(type + ('a' - 'A')) : type;
    std::chars_format cf;
    if (lt == 'f')
        cf = std::chars_format::fixed;
    else if (lt == 'e')
        cf = std::chars_format::scientific;
    else if (lt == 'g')
        cf = std::chars_format::general;
    else
        return 0;
    std::to_chars_result r = std::to_chars(b, b + bsz - 1, d, cf, prec);
    if (r.ec != std::errc())
        return 0;
    uint32_t n = (uint32_t)(r.ptr - b);
    if (upper) {
        for (uint32_t i = 0; i < n; i++) {
            char c = b[i];
            if (c >= 'a' && c <= 'z')
                b[i] = (char)(c - ('a' - 'A')); // E/G/F：e→E；inf/nan→INF/NAN
        }
    }
    b[n] = 0;
    return n;
}

// 最短往返渲染到调用方缓冲（buf ≥ 64 字节），返回字节数；不分配。
// std::to_chars（libstdc++ ≥ 11 即 Ryu，MSVC ≥ 16.4 同）一次取最短数字串。
uint32_t dbl_repr_to(char *buf, double d) {
    if (d != d) {
        memcpy(buf, "nan", 3);
        return 3;
    }
    if (d == (1.0 / 0.0)) {
        memcpy(buf, "inf", 3);
        return 3;
    }
    if (d == -(1.0 / 0.0)) {
        memcpy(buf, "-inf", 4);
        return 4;
    }
    // 先界检后转换：对超大 double 直接 (int64_t) 转换是 UB P3
    if (d == 0.0 && std::signbit(d)) {
        memcpy(buf, "-0.0", 4);
        return 4;
    }
    if (fabs(d) < 1e16 && d == (double)(int64_t)d) { // 整值浮点：<int>".0"（locale 无关）
        uint32_t p = 0;
        int64_t iv = (int64_t)d;
        if (iv < 0) {
            buf[p++] = '-';
            iv = -iv;
        } // |d| < 1e16 → 无 INT64_MIN 回绕
        char tmp[20];
        int tn = 0;
        uint64_t u = (uint64_t)iv;
        do {
            tmp[tn++] = (char)('0' + (int)(u % 10));
            u /= 10;
        } while (u);
        while (tn)
            buf[p++] = tmp[--tn];
        buf[p++] = '.';
        buf[p++] = '0';
        return p;
    }
    // 科学计数取最短数字串：[-]d[.ddd]e±XX（digits 最多 17 位）
    char sci[48];
    std::to_chars_result r = std::to_chars(sci, sci + sizeof sci, d, std::chars_format::scientific);
    if (r.ec != std::errc()) { // 缓冲区远大于任何 double 的最短表示——理论不可达，防御性回落
        int m = snprintf(buf, 64, "%.17g", d);
        if (m < 0)
            m = 0;
        if (m > 63)
            m = 63;
        fix_locale_decimal(buf, (size_t)m);
        return (uint32_t)m;
    }
    *r.ptr = 0;
    const char *q = sci;
    bool neg = *q == '-';
    if (neg)
        q++;
    char digits[24];
    int n = 0;
    while (*q && *q != 'e') {
        if (*q != '.')
            digits[n++] = *q;
        q++;
    }
    int exp10 = 0;
    if (*q == 'e') { // 指数：符号 + 至少两位数字
        bool eneg = *++q == '-';
        if (*q == '+' || *q == '-')
            q++;
        while (*q >= '0' && *q <= '9')
            exp10 = exp10 * 10 + (*q++ - '0');
        if (eneg)
            exp10 = -exp10;
    }
    int decpt = exp10 + 1; // 值 = 0.digits × 10^decpt（CPython dtoa 的 decpt 口径）
    const bool use_exp = decpt <= -4 || decpt > 16;
    int exp = 0;
    if (use_exp) {
        exp = decpt - 1;
        decpt = 1;
    }
    // 输出是虚拟数字串 digits 向两侧补零后的 [vstart, vend) 切片；非指数 + ADD_DOT_0 时至少多一位（整值补 ".0"）
    const long vend = (!use_exp && n <= decpt) ? (long)decpt + 1 : (n > decpt ? n : decpt);
    uint32_t p = 0;
    if (neg)
        buf[p++] = '-';
    if (decpt <= 0) { // 前导 "0." + (−decpt) 个零
        buf[p++] = '0';
        buf[p++] = '.';
        for (long i = 0; i < -(long)decpt; i++)
            buf[p++] = '0';
    }
    if (0 < decpt && decpt <= n) { // 小数点落在数字串内
        memcpy(buf + p, digits, (size_t)decpt);
        p += (uint32_t)decpt;
        buf[p++] = '.';
        memcpy(buf + p, digits + decpt, (size_t)(n - decpt));
        p += (uint32_t)(n - decpt);
    } else {
        memcpy(buf + p, digits, (size_t)n);
        p += (uint32_t)n;
    }
    if (n < decpt) { // 右侧补零到整值，再接小数部分
        for (long i = n; i < (long)decpt; i++)
            buf[p++] = '0';
        buf[p++] = '.';
        for (long i = decpt; i < vend; i++)
            buf[p++] = '0';
    } else {
        for (long i = n; i < vend; i++)
            buf[p++] = '0';
    }
    if (buf[p - 1] == '.')
        p--; // 指数形态下数字串后紧跟的小数点去掉（"1.e+16" → "1e+16"）
    if (use_exp) {
        buf[p++] = 'e';
        int k = snprintf(buf + p, 64 - p, "%+.2d", exp); // 整数格式化，与 locale 无关
        p += (uint32_t)(k > 0 ? k : 0);
    }
    return p;
}

Str *dbl_repr(VM &vm, double d) {
    char buf[64];
    uint32_t n = dbl_repr_to(buf, d);
    return pyl_str_new(vm, buf, n, false);
}

// 数字串里下划线的位置校验。
bool num_underscores_ok(const char *s, uint32_t n, int base) {
    auto isd = [&](char c) -> bool {
        if (c >= '0' && c <= '9')
            return c - '0' < base;
        if (base <= 10)
            return false;
        return (c >= 'a' && c < 'a' + (base - 10)) || (c >= 'A' && c < 'A' + (base - 10));
    };
    for (uint32_t i = 0; i < n; i++) {
        if (s[i] != '_')
            continue;
        if (i == 0 || i + 1 >= n)
            return false; // 串首 / 串尾 / 紧跟符号
        if (!isd(s[i - 1]) || !isd(s[i + 1]))
            return false;
    }
    return true;
}

bool str_to_int64(const char *s, uint32_t n, int64_t *out) {
    // CPython int() 接受前后空白；str_to_double 已同口径（原先 int(' 42 ') 直接失败）
    auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; };
    while (n && is_ws(s[0])) {
        s++;
        n--;
    }
    while (n && is_ws(s[n - 1]))
        n--;
    if (n == 0)
        return false;
    if (!num_underscores_ok(s, n, 10))
        return false;
    uint32_t i = 0;
    bool neg = false;
    if (s[0] == '+' || s[0] == '-') {
        neg = s[0] == '-';
        i = 1;
    }
    if (i >= n)
        return false;
    uint64_t u = 0;
    uint64_t lim = neg ? ((uint64_t)INT64_MAX + 1ull) : (uint64_t)INT64_MAX;
    for (; i < n; i++) {
        if (s[i] == '_')
            continue;
        if (s[i] < '0' || s[i] > '9')
            return false;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (u > (lim - d) / 10ull)
            return false; // 溢出
        u = u * 10ull + d;
    }
    *out = neg ? (int64_t)(0ull - u) : (int64_t)u;
    return true;
}

bool str_to_double_l10n(const char *s, double *out) {
    const char *dp = localeconv()->decimal_point;
    if (!dp || !*dp || (dp[0] == '.' && dp[1] == 0)) { // C locale：直通
        char *end = nullptr;
        double d = strtod(s, &end);
        if (end == s || (end && *end))
            return false;
        *out = d;
        return true;
    }
    // 宿主切到小数点非 '.' 的 locale：按当前小数点重写后再解析（保留全长语义）
    std::string t;
    for (const char *p = s; *p; p++) {
        if (*p == '.')
            t.append(dp);
        else
            t.push_back(*p);
    }
    char *end = nullptr;
    double d = strtod(t.c_str(), &end);
    if (end == t.c_str() || (end && *end))
        return false;
    *out = d;
    return true;
}

// 输出侧：snprintf("%f/%e/%g") 会按 LC_NUMERIC 写小数点——统一改回 '.'（单字节小数点；
// 多字节小数点属极端 locale，暂不处理）
static void fix_locale_decimal(char *b, size_t n) {
    const char *dp = localeconv()->decimal_point;
    if (!dp || !*dp || (dp[0] == '.' && dp[1] == 0) || dp[1] != 0)
        return;
    for (size_t i = 0; i < n; i++)
        if (b[i] == dp[0])
            b[i] = '.';
}

bool str_to_double(VM &vm, const char *s, uint32_t n, double *out) {
    auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (n > 0 && is_ws(*s)) {
        s++;
        n--;
    }
    while (n > 0 && is_ws(s[n - 1]))
        n--;
    if (n == 0)
        return false;
    if (memchr(s, 0, n))
        return false; // 内嵌 NUL：strtod 会在此截断——CPython 同样拒绝（float('1.5\x00x') → ValueError）
    // 快路径：无下划线、C/POSIX 小数点的常见十进制串走 std::from_chars（Ryu，正确舍入，约快 4×）。
    // 失败/OOM 边界/hex/特殊拼写回落下方 strtod 原路径，语义不变。
    if (n < 256 && !memchr(s, '_', n)) {
        const char *dp = localeconv()->decimal_point;
        if (dp && dp[0] == '.' && dp[1] == 0) {
            const char *p = s;
            uint32_t len = n;
            if (len && *p == '+') {
                p++;
                len--;
            }
            // 仅十进制字面量（[+-] 数字/'.'）走 from_chars；inf/nan 拼写校验由下方原路径负责
            // （libc++ from_chars 会接受 nan(payload)，CPython 拒绝）。
            const char *q = p;
            uint32_t ql = len;
            if (ql && *q == '-') {
                q++;
                ql--;
            }
            if (ql && ((*q >= '0' && *q <= '9') || *q == '.')) {
                double d = 0.0;
                std::from_chars_result r = std::from_chars(p, p + len, d, std::chars_format::general);
                if (r.ec == std::errc() && r.ptr == p + len) {
                    *out = d;
                    return true;
                }
            }
        }
    }
    if (!num_underscores_ok(s, n, 10))
        return false; // 下划线须夹在两个十进制数字之间（'.' / 'e' 不算）
    char sbuf[256];
    char *heap = nullptr; // R12：规范 §8 创建即 nullptr
    char *buf = sbuf;
    uint32_t j = 0;
    if (n < sizeof(sbuf)) {
        for (uint32_t i = 0; i < n; i++)
            if (s[i] != '_')
                buf[j++] = s[i];
        buf[j] = 0;
    } else {
        // 长输入：块分配器缓冲（不走 std::string——-fno-exceptions 构建下其分配失败是 abort 而非可恢复路径）
        heap = (char *)gc_block_alloc(vm, (size_t)n + 1);
        if (!heap)
            return false;
        buf = heap;
        for (uint32_t i = 0; i < n; i++)
            if (s[i] != '_')
                buf[j++] = s[i];
        buf[j] = 0;
    }
    auto parse = [&]() -> bool {
        uint32_t start = (buf[0] == '+' || buf[0] == '-') ? 1u : 0u;
        if (start >= j)
            return false;
        // 拒绝 C99 十六进制浮点（如 0x1p4）
        if (j - start >= 2 && buf[start] == '0' && (buf[start + 1] == 'x' || buf[start + 1] == 'X'))
            return false;
        // inf / infinity / nan 仅收精确拼写（拒绝 nan(123)）
        char c0 = buf[start];
        if (c0 == 'n' || c0 == 'N' || c0 == 'i' || c0 == 'I') {
            auto eq_ci = [](const char *a, uint32_t alen, const char *b) {
                size_t blen = strlen(b);
                if (alen != blen)
                    return false;
                for (size_t i = 0; i < blen; i++) {
                    char ch = a[i];
                    if (ch >= 'A' && ch <= 'Z')
                        ch = (char)(ch - 'A' + 'a');
                    if (ch != b[i])
                        return false;
                }
                return true;
            };
            const char *tail = buf + start;
            uint32_t tlen = j - start;
            if (!eq_ci(tail, tlen, "nan") && !eq_ci(tail, tlen, "inf") && !eq_ci(tail, tlen, "infinity"))
                return false;
        }
        if (!str_to_double_l10n(buf, out))
            return false;
        return true;
    };
    bool ok = parse();
    gc_block_free(vm, heap, (size_t)n + 1);
    heap = nullptr; // R12：释放后置空
    return ok;
}

// ---------------- format 精简规格 ----
// [[fill]align][width][.prec][type]   align: < ^ >   type: s d f g e x o b %上限
Str *format_value(VM &vm, Value v, Str *spec) {
    // v/spec 跨 __format__ / __str__ 可重入搬迁：地址锚根写回局部变量
    Root<Value> pv_local(RootLocalTag{}, vm, v);
    Value spec_v = v_ptrv(spec);
    Root<Value> pspec(RootLocalTag{}, vm, spec_v);
    auto SPEC = [&]() -> Str * { return (Str *)v_ptr(spec_v); };
    // __format__ 钩子：实例自定义 spec 语义
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Value f = type_find_attr(vm, ((Instance *)v_ptr(v))->type, pyl_rstr(vm, RID_FORMAT));
        if (f != VAL_UNDEF) {
            Value args[2] = {v, v_ptrv(SPEC())};
            // 传不钉：v/spec 只作为实参传出，调用后不再解引用——无需 pin
            Value r = pyl_call(vm, f, args, 2);
            if (!v_is_ptr(r) || v_ptr(r)->tt != T_STR)
                pyl_error(vm, EXC_TYPE, "__format__ must return a str");
            return (Str *)v_ptr(r);
        }
    }
    if (v_is_decimal(v)) {
        Value f = VAL_UNDEF;
        Type *t = vm.prim_types[PK_DECIMAL];
        if (t && t->dict)
            dict_get_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_rstr(vm, RID_FORMAT), &f);
        if (f != VAL_UNDEF) {
            Value args[2] = {v, v_ptrv(SPEC())};
            Value r = pyl_call(vm, f, args, 2); // 传不钉：同上
            if (!v_is_ptr(r) || v_ptr(r)->tt != T_STR)
                pyl_error(vm, EXC_TYPE, "__format__ must return a str");
            return (Str *)v_ptr(r);
        }
    }
    const char *fillp = " ";
    char fillbuf[4]; // 自定义填充码点（≤4 字节）：拷出 spec，避免跨 pyl_strvalue 的裸指针
    uint32_t filln = 1;
    char align = 0, sign = 0, group = 0;
    bool alt = false, zero = false, zflag = false;
    int width = 0, prec = -1;
    char type = 0;
    const char *sp = SPEC()->data;
    uint32_t n = SPEC()->len, i = 0;
    // CPython：第二码点是 align 时，首码点是 fill；否则首码点本身是 align。
    // 先判 fill+align（'>>10' = fill '>' + align '>'），再退回单字符 align。
    bool align_set = false;
    if (n >= 2) {
        uint32_t fadv;
        pyl_utf8_get((const uint8_t *)sp, n, &fadv); // 首码点字节数（容错：非法→1）
        if (fadv < n && (sp[fadv] == '<' || sp[fadv] == '>' || sp[fadv] == '^' || sp[fadv] == '=')) {
            memcpy(fillbuf, sp, fadv);
            fillp = fillbuf;
            filln = fadv;
            align = sp[fadv];
            i = fadv + 1;
            align_set = true;
        }
    }
    if (!align_set && n >= 1 && (sp[0] == '<' || sp[0] == '>' || sp[0] == '^' || sp[0] == '=')) {
        align = sp[0];
        i = 1;
    }
    if (i < n && (sp[i] == '+' || sp[i] == '-' || sp[i] == ' ')) {
        sign = sp[i];
        i++;
    }
    if (i < n && sp[i] == 'z') {
        zflag = true;
        i++;
    } // 3.12+：-0.0 归一为 0.0（仅 float 值）
    if (i < n && sp[i] == '#') {
        alt = true;
        i++;
    }
    if (i < n && sp[i] == '0') {
        zero = true;
        i++;
    } // 0 填充；单独 '0' = 宽 0 的 0 填充（no-op）
    int64_t w = 0;
    while (i < n && sp[i] >= '0' && sp[i] <= '9') {
        if (w <= 4096)
            w = w * 10 + (sp[i] - '0');
        i++;
    }
    if (w > 4096)
        pyl_error(vm, EXC_VALUE, "Format width too large");
    width = (int)w;
    while (i < n && (sp[i] == ',' || sp[i] == '_')) {
        if (group && group != sp[i])
            pyl_error(vm, EXC_VALUE, "Cannot specify both ',' and '_'.");
        group = sp[i];
        i++;
    }
    if (i < n && sp[i] == '.') {
        i++;
        int64_t pr = 0;
        while (i < n && sp[i] >= '0' && sp[i] <= '9') {
            if (pr <= 512)
                pr = pr * 10 + (sp[i] - '0');
            i++;
        }
        if (pr > 512)
            pyl_error(vm, EXC_VALUE, "Format precision too large");
        prec = (int)pr;
    }
    if (i < n)
        type = sp[i++];
    if (i != n) // P3 连带：type 后多余字符原被静默吞（'5dx' 只看 'd'）
        pyl_error(vm, EXC_VALUE, "Invalid format specifier '%.*s' for object of type '%s'", (int)SPEC()->len, SPEC()->data,
                  pyl_type_name(vm, v));

    Str *body = nullptr;
    int64_t iv = 0;
    bool is_int = v_as_int64(vm, v, &iv);
    bool is_big = !is_int && v_is_bigint(v);
    BigInt *bi = is_big ? (BigInt *)v_ptr(v) : nullptr;
    bool numeric = is_int || is_big || v_is_double(v);
    if (!numeric) {
        // 字符串族组合校验（CPython formatters_unicode 同文案；'#' 对 str 合法但无效果）
        if (sign)
            pyl_error(vm, EXC_VALUE, "Sign not allowed in string format specifier");
        if (zflag)
            pyl_error(vm, EXC_VALUE, "Negative zero coercion (z) not allowed in string format specifier");
        if (group == ',')
            pyl_error(vm, EXC_VALUE, "Cannot specify ',' with 's'.");
        if (group == '_')
            pyl_error(vm, EXC_VALUE, "Cannot specify '_' with 's'.");
        if (align == '=' && !zero)
            pyl_error(vm, EXC_VALUE, "'=' alignment not allowed in string format specifier");
        // 0 旗标对 str：填充 '0' + 左对齐（CPython '05s'→'a0000'；'=' 若因 0 旗标产生则降级 '<'）
        if (zero) {
            fillp = "0";
            filln = 1;
            if (align == '=' || !align)
                align = '<';
        }
        // 's' 只收文本值（str）——list/实例等照 CPython 报 Unknown format code
        if (type == 's' && !(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
            pyl_error(vm, EXC_VALUE, "Unknown format code 's' for object of type '%s'", pyl_type_name(vm, v));
    } else {
        if (type == 's')
            pyl_error(vm, EXC_VALUE, "Unknown format code 's' for object of type '%s'", pyl_type_name(vm, v));
        if (zflag && !v_is_double(v))
            pyl_error(vm, EXC_VALUE, "Negative zero coercion (z) not allowed in integer format specifier");
        // 0 旗标对数值：填充 '0' + '=' 对齐（显式对齐已给时仅换填充符——'<05d'→'30000'）
        if (zero) {
            fillp = "0";
            filln = 1;
            if (!align)
                align = '=';
        }
    }
    switch (type) {
    case 0:
    case 's': {
        if (prec >= 0 && !is_int && !is_big && v_is_double(v)) {
            // 无类型说明但有精度：CPython 按 'g' 使用精度（format(1.23456, '.2') → '1.2'）
            char nb[1024]; // 精度上限 512：为符号/小数点/指数留余量，避免旧 64B 截断
            uint32_t nn = fmt_double_fast(nb, sizeof nb, v_dbl(v), 'g', prec);
            if (nn == 0) {
                int ns = snprintf(nb, sizeof nb, "%.*g", (int)prec, v_dbl(v));
                if (ns < 0)
                    ns = 0;
                if (ns >= (int)sizeof nb)
                    ns = (int)sizeof nb - 1;
                fix_locale_decimal(nb, (size_t)ns); // L12：无类型码浮点同样按 '.' 输出
                nn = (uint32_t)ns;
            }
            body = pyl_str_new(vm, nb, nn, false);
        } else if (prec >= 0 && !is_int && !is_big && v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
            Str *s = pyl_strvalue(vm, v);
            uint32_t cpn = pyl_str_cplen_vm(vm, s);
            body = (uint32_t)prec < cpn ? pyl_str_new(vm, s->data, str_prec_cut(vm, s, (uint32_t)prec), false) : s;
        } else {
            body = pyl_strvalue(vm, v);
        }
        break;
    }
    case 'd': {
        if (!is_int && !is_big)
            pyl_error(vm, EXC_VALUE, "Unknown format code 'd' for object of type '%s'", pyl_type_name(vm, v));
        if (is_big) {
            body = bi_to_str(vm, bi);
        } else {
            char b[24];
            uint32_t bn = int64_to_dec_buf(b, iv);
            body = pyl_str_new(vm, b, bn, false);
        }
        break;
    }
    case 'x':
    case 'X':
    case 'o':
    case 'b': {
        if (!is_int && !is_big)
            pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
        if (is_big) {
            // bi_to_str / bi_to_base_str 的产物是 fresh 无根 Str
            Str *s0 = bi_to_base_str(vm, bi, type == 'b' ? 2 : type == 'o' ? 8 : 16);
            if (type == 'X') {
                std::string up(s0->data, s0->len);
                for (auto &ch : up)
                    if (ch >= 'a' && ch <= 'z')
                        ch = (char)(ch - 'a' + 'A');
                body = pyl_str_new(vm, up.data(), (uint32_t)up.size(), false);
            } else {
                body = s0;
            }
            break;
        }
        char b[80];
        // Python 语义：负数先取符号再格式化绝对值（如 format(-5,'b') == '-101'）
        bool neg = iv < 0;
        uint64_t u = neg ? (uint64_t)(-(iv + 1)) + 1 : (uint64_t)iv;
        uint32_t m = 0;
        if (neg)
            b[m++] = '-';
        if (type == 'b') {
            char t[65];
            uint32_t t2 = 0;
            if (u == 0)
                t[t2++] = '0';
            while (u && t2 < 64) {
                t[t2++] = (char)('0' + (u & 1));
                u >>= 1;
            }
            while (t2 > 0 && m + 1 < sizeof(b))
                b[m++] = t[--t2];
        } else {
            char t[32];
            int base = type == 'o' ? 8 : 16;
            std::to_chars_result tr = std::to_chars(t, t + sizeof t, u, base);
            uint32_t tn = (uint32_t)(tr.ptr - t);
            for (uint32_t q = 0; q < tn && m + 1 < sizeof(b); q++) {
                char c = t[q];
                if (type == 'X' && c >= 'a' && c <= 'f')
                    c = (char)(c - 'a' + 'A');
                b[m++] = c;
            }
        }
        body = pyl_str_new(vm, b, m, false);
        break;
    }
    case 'f':
    case 'F':
    case 'g':
    case 'G':
    case 'e':
    case 'E': {
        if (!v_is_double(v) && !is_int && !is_big)
            pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
        double d;
        if (!v_as_double(vm, v, &d)) // 上面已限定数值：唯一失败情形是 BigInt 超出 double 范围
            pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
        if (zflag && d == 0.0)
            d = 0.0; // z 旗标：-0.0 归一（赋 +0.0 清符号位）
        if (prec < 0)
            prec = 6;
        // P1：640 字节在"大指数×高精度"下不够——'{:.330f}'.format(1e308)需 640 字符，被 fmt_buf 钳制静默截尾。
        char b[1024];
        if (!alt) { // 快路径：to_chars（Ryu）精确舍入；'#' 备选形式保留 printf 旗标
            uint32_t bn = fmt_double_fast(b, sizeof b, d, type, prec);
            if (bn) {
                body = pyl_str_new(vm, b, bn, false);
                break;
            }
        }
        // '#' 备选形式走 printf 旗标（%#.0f→"3."、%#g→保尾零；'#e' 仅补 '.'）。
        char fb[8];
        uint32_t fq = 0;
        fb[fq++] = '%';
        if (alt)
            fb[fq++] = '#';
        fb[fq++] = '.';
        fb[fq++] = '*';
        fb[fq++] = type == 'F' ? 'f' : type;
        fb[fq] = 0;
        body = fmt_buf(vm, b, sizeof(b), fb, prec, d);
        break;
    }
    case '%': {
        double d;
        if (!v_as_double(vm, v, &d)) {
            if (v_is_bigint(v))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_VALUE, "Unknown format code '%%' for object of type '%s'", pyl_type_name(vm, v));
        }
        if (zflag && d == 0.0)
            d = 0.0; // 同 f 族
        if (prec < 0)
            prec = 6;
        char b[1024]; // 同 f 族：×100 多一位整数，825 上界仍在 1024 内
        char fb[10];
        uint32_t fq = 0;
        fb[fq++] = '%';
        if (alt)
            fb[fq++] = '#';
        fb[fq++] = '.';
        fb[fq++] = '*';
        fb[fq++] = 'f';
        fb[fq++] = '%';
        fb[fq++] = '%';
        fb[fq] = 0;
        body = fmt_buf(vm, b, sizeof(b), fb, prec, d * 100.0);
        break;
    }
    default:
        pyl_error(vm, EXC_VALUE, "Unknown format code '%c' for object of type '%s'", type, pyl_type_name(vm, v));
    }

    // ---- 数值后处理（P1 全量审查）：sign 前缀 / '#' 前缀 / 分组 / '=' 零垫 ----
    // body 形如 [-]数字[.小数][e±exp][%]（x/X/o/b 分支的 '-' 亦在首位）。
    uint32_t split = 0; // '=' 对齐插垫点 = P 的字节数（str 恒 0）
    if (numeric && (sign || group || alt || zflag || align == '=')) {
        // z 旗标 × 默认型（无 type 字母）：body 来自 str 未经 f 族分支的归一——'-0.0'
        // 形态（至少一位数字且无非零数字）去负号
        if (zflag && v_is_double(v) && body->len && body->data[0] == '-') {
            bool nz = false, has_dig = false;
            for (uint32_t q = 1; q < body->len; q++) {
                char c = body->data[q];
                if (c >= '0' && c <= '9') {
                    has_dig = true;
                    if (c != '0') {
                        nz = true;
                        break;
                    }
                }
            }
            if (has_dig && !nz)
                body = pyl_str_new(vm, body->data + 1, body->len - 1, false);
        }
        bool base4 = type == 'x' || type == 'X' || type == 'o' || type == 'b';
        if (group == ',' && base4)
            pyl_error(vm, EXC_VALUE, "Cannot specify ',' with '%c'.", type);
        uint32_t per = base4 ? 4 : 3;
        uint32_t s0 = body->len && body->data[0] == '-' ? 1 : 0;
        uint32_t dend = s0; // 数字段终点：首个非数字（'.' / 'e' / 'E' / 尾 '%'；十六进制含 a-f/A-F）
        bool is_hex = (type == 'x' || type == 'X');
        while (dend < body->len) {
            char ch = body->data[dend];
            bool ok = (ch >= '0' && ch <= '9') || (is_hex && ((ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')));
            if (!ok)
                break;
            dend++;
        }
        std::string P, D(body->data + s0, dend - s0), R(body->data + dend, body->len - dend);
        if (s0)
            P = "-";
        else if (sign == '+')
            P = "+";
        else if (sign == ' ')
            P = " ";
        if (alt && base4)
            P += type == 'x' ? "0x" : type == 'X' ? "0X" : type == 'o' ? "0o" : "0b";
        // '=' + '0' 填充的垫零在数字段前（inf/nan 时 D 为空，跳过垫零避免 dp-1 下溢）。
        if (align == '=' && filln == 1 && fillp[0] == '0' && width > 0 && !D.empty()) {
            int64_t need = (int64_t)width - (int64_t)P.size() - (int64_t)R.size();
            int64_t cur = (int64_t)D.size() + (group ? (int64_t)((D.size() - 1) / per) : 0);
            if (cur < need) {
                if (!group) {
                    D.insert(0, (size_t)(need - (int64_t)D.size()), '0');
                } else {
                    size_t dp = D.size();
                    while ((int64_t)(dp + (dp - 1) / per) < need)
                        dp++; // need ≤ 4096，增量循环可忽略
                    D.insert(0, dp - D.size(), '0');
                }
            }
        }
        if (group && D.size()) {
            std::string G;
            G.reserve(D.size() + D.size() / per);
            for (size_t q = 0; q < D.size(); q++) {
                if (q && (D.size() - q) % per == 0)
                    G.push_back(group);
                G.push_back(D[q]);
            }
            D.swap(G);
        }
        std::string all = P + D + R;
        body = pyl_str_new(vm, all.data(), (uint32_t)all.size(), false);
        split = (uint32_t)P.size();
    }

    // 宽度按码点。width==0 直接返回（无宽度说明符的常见形态不付计数成本）
    if (width <= 0)
        return body;
    uint32_t cpn = pyl_str_cplen_vm(vm, body);
    if (width <= (int64_t)cpn)
        return body;
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    uint32_t pad = (uint32_t)width - cpn;
    bool right = numeric; // 整数（含 bigint）与浮点缺省右对齐
    auto putfill = [&](uint32_t cnt) {
        for (uint32_t q = 0; q < cnt; q++)
            sb.put(vm, fillp, filln);
    };
    if (align == '=') {
        // '=' 只可能数值（str 已在上方拒绝/降级）：垫在 sign+前缀 之后、数字之前
        sb.put(vm, body->data, split);
        putfill(pad);
        sb.put(vm, body->data + split, body->len - split);
    } else if (align == '>' || (align == 0 && right)) {
        putfill(pad);
        sb.put(vm, body->data, body->len);
    } else if (align == '^') {
        // 左补位 = pad/2（奇数余量右多一）——CPython format 的 ^ 对齐即此。
        uint32_t left = pad / 2;
        putfill(left);
        sb.put(vm, body->data, body->len);
        putfill(pad - left);
    } else { // '<' 或默认左对齐
        sb.put(vm, body->data, body->len);
        putfill(pad);
    }
    Str *_sb_r = sb.finish(vm, false);
    return _sb_r;
}

// ---------------- "fmt % ..."（printf 风格） ----
// % 格式的宽度 / 精度上限：宽度与精度各自不得超过 16 Mi 个字符，超限报ValueError。
static const int64_t PCT_FIELD_MAX = 1 << 24;

// 整数转换的输出（printf 语义）：符号 + 精度补零 + 数字，再按宽度与 -/0/+/空格 旗标填充。
static void pct_put_int(VM &vm, StrBuf &sb, const char *digits, uint32_t ndig, bool neg, bool left, bool plus,
                        bool space, bool zero, int64_t width, int64_t prec, bool upper) {
    char sign = neg ? '-' : plus ? '+' : space ? ' ' : 0;
    int64_t zeros = prec > (int64_t)ndig ? prec - (int64_t)ndig : 0;
    if (zero && !left) {
        int64_t zw = width - (sign ? 1 : 0) - (int64_t)ndig;
        if (zw > zeros)
            zeros = zw;
    }
    int64_t body = (sign ? 1 : 0) + zeros + (int64_t)ndig;
    int64_t pad = width > body ? width - body : 0;
    if (!left)
        for (int64_t q = 0; q < pad; q++)
            sb.putc1(vm, ' ');
    if (sign)
        sb.putc1(vm, sign);
    for (int64_t q = 0; q < zeros; q++)
        sb.putc1(vm, '0');
    if (upper)
        for (uint32_t q = 0; q < ndig; q++)
            sb.putc1(vm, digits[q] >= 'a' && digits[q] <= 'z' ? (char)(digits[q] - 'a' + 'A') : digits[q]);
    else
        sb.put(vm, digits, ndig);
    if (left)
        for (int64_t q = 0; q < pad; q++)
            sb.putc1(vm, ' ');
}

// 浮点转换的输出（printf 语义）：to_chars 生成数字串，再按宽度与 -/0/+/空格 旗标填充。
// 返回 false = 不支持（精度/宽度过大或转换失败），调用方回落 snprintf。
static bool pct_put_double(VM &vm, StrBuf &sb, double d, char type, int64_t prec, bool left, bool plus,
                           bool space, bool zero, int64_t width) {
    if (prec > 400 || width > 1000000)
        return false;
    char buf[512];
    uint32_t n = fmt_double_fast(buf, sizeof buf, d, type, prec < 0 ? 6 : (int)prec);
    if (n == 0)
        return false;
    bool neg = buf[0] == '-';
    uint32_t off = neg ? 1u : 0u;
    char sign = neg ? '-' : plus ? '+' : space ? ' ' : 0;
    int64_t body = (sign ? 1 : 0) + (int64_t)(n - off);
    int64_t pad = width > body ? width - body : 0;
    if (!left && !zero)
        for (int64_t q = 0; q < pad; q++)
            sb.putc1(vm, ' ');
    if (sign)
        sb.putc1(vm, sign);
    if (!left && zero)
        for (int64_t q = 0; q < pad; q++)
            sb.putc1(vm, '0');
    sb.put(vm, buf + off, n - off);
    if (left)
        for (int64_t q = 0; q < pad; q++)
            sb.putc1(vm, ' ');
    return true;
}

// 支持 %s %r %d %i %u? no
Str *str_percent_format(VM &vm, Str *fmt, Value rhs) {
    // 参数展开：tuple → 多参；其余 → 单参
    rhs = pyl_payload(vm, rhs, PK_TUPLE); // tuple 子类实例：按载荷（实例在调用方操作数槽上保活）
    bool is_tuple = false;
    uint32_t argc;
    if (v_is_ptr(rhs) && v_ptr(rhs)->tt == T_TUPLE) {
        is_tuple = true;
        argc = ((Tuple *)v_ptr(rhs))->len;
    } else {
        argc = 1;
    }
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    Root<Value> pfmt(vm, v_ptrv(fmt)); // fmt 可能仅由 C/原生调用临时构造：跨回调/Major GC 挂根
    uint32_t ai = 0;
    bool map_used = false;
    Root<Value> pin(vm, rhs); // 参数源跨 pyl_strvalue/repr（可能执行脚本）挂根
    auto next_arg = [&](Value *out) -> bool {
        if (ai >= argc)
            return false;
        // 单参源也每轮从 pin 根槽重取：%s 的 pyl_strvalue 等可触发搬迁 GC，旧副本会失效（H21）。
        *out = is_tuple ? ((Tuple *)v_ptr(pin.get()))->items[ai++] : pin.get();
        if (!is_tuple)
            ai++;
        return true;
    };
    auto map_arg = [&](const std::string &key, Value *out) {
        Value kv = v_ptrv(pyl_str_new(vm, key.data(), (uint32_t)key.size(), false));
        Root<Value> pk(RootLocalTag{}, vm, kv);
        Value mv = pin.get();
        *out = pyl_getitem(vm, mv, kv);
    };
    for (uint32_t i = 0;; i++) {
        fmt = (Str *)v_ptr(pfmt.get()); // W6b：每轮从根槽重取（pyl_strvalue/repr/getitem 可触发搬迁）
        if (i >= fmt->len)
            break;
        char c = fmt->data[i];
        if (c != '%') {
            sb.putc1(vm, c);
            continue;
        }
        i++;
        if (i >= fmt->len)
            pyl_error(vm, EXC_VALUE, "incomplete format");
        if (fmt->data[i] == '%') {
            sb.putc1(vm, '%');
            continue;
        }
        // 映射键 %(name)...：括号内允许嵌套括号，按配平找闭括号
        bool map_key = false;
        std::string mkey;
        if (i < fmt->len && fmt->data[i] == '(') {
            uint32_t j = i + 1;
            int depth = 1;
            while (j < fmt->len) {
                char kc = fmt->data[j];
                if (kc == '(') {
                    depth++;
                    mkey.push_back(kc);
                } else if (kc == ')') {
                    depth--;
                    if (depth == 0)
                        break;
                    mkey.push_back(kc);
                } else {
                    mkey.push_back(kc);
                }
                j++;
            }
            if (depth != 0)
                pyl_error(vm, EXC_VALUE, "incomplete format key");
            map_key = true;
            i = j + 1;
        }
        // 一个转换说明一轮：strvalue / repr 的产物写完 sb 即放；不放在循环体顶部，免得每个字面字符都付一次
        // 解析 [[flags]width[.prec]]type
        bool left = false, plus = false, space = false, zero = false;
        for (; i < fmt->len; i++) {
            char f = fmt->data[i];
            if (f == '-')
                left = true;
            else if (f == '+')
                plus = true;
            else if (f == ' ')
                space = true;
            else if (f == '0')
                zero = true;
            else
                break;
        }
        int64_t width = 0;
        while (i < fmt->len && fmt->data[i] >= '0' && fmt->data[i] <= '9') {
            int64_t d = fmt->data[i++] - '0';
            width = width > (PCT_FIELD_MAX - d) / 10 ? PCT_FIELD_MAX + 1 : width * 10 + d;
        }
        int64_t prec = -1;
        if (i < fmt->len && fmt->data[i] == '.') {
            i++;
            prec = 0;
            while (i < fmt->len && fmt->data[i] >= '0' && fmt->data[i] <= '9') {
                int64_t d = fmt->data[i++] - '0';
                prec = prec > (PCT_FIELD_MAX - d) / 10 ? PCT_FIELD_MAX + 1 : prec * 10 + d;
            }
        }
        if (i >= fmt->len)
            pyl_error(vm, EXC_VALUE, "incomplete format");
        if (width > PCT_FIELD_MAX)
            pyl_error(vm, EXC_VALUE, "width too large (max %lld)", (long long)PCT_FIELD_MAX);
        if (prec > PCT_FIELD_MAX)
            pyl_error(vm, EXC_VALUE, "precision too large (max %lld)", (long long)PCT_FIELD_MAX);
        char type = fmt->data[i];
        Value av;
        if (type == 's' || type == 'r') {
            if (map_key) {
                map_used = true;
                map_arg(mkey, &av);
            } else if (!next_arg(&av)) {
                pyl_error(vm, EXC_TYPE, "not enough arguments for format string");
            }
            Str *s = type == 's' ? pyl_strvalue(vm, av) : pyl_repr(vm, av);
            uint32_t cpn = s->len;
            if (prec >= 0 || width > 0)
                cpn = pyl_str_cplen_vm(vm, s);
            if (prec >= 0 && (uint32_t)prec < cpn) {
                uint32_t cut = str_prec_cut(vm, s, (uint32_t)prec);
                s = pyl_str_new(vm, s->data, cut, false);
                cpn = (uint32_t)prec;
            }
            int64_t pad = width - (int64_t)cpn;
            if (pad > 0) {
                if (left) {
                    sb.put(vm, s->data, s->len);
                    for (int64_t q = 0; q < pad; q++)
                        sb.putc1(vm, ' ');
                } else {
                    for (int64_t q = 0; q < pad; q++)
                        sb.putc1(vm, ' ');
                    sb.put(vm, s->data, s->len);
                }
            } else {
                sb.put(vm, s->data, s->len);
            }
            continue;
        }
        if (type == 'c') {
            if (map_key) {
                map_used = true;
                map_arg(mkey, &av);
            } else if (!next_arg(&av)) {
                pyl_error(vm, EXC_TYPE, "not enough arguments for format string");
            }
            if (v_is_ptr(av) && v_ptr(av)->tt == T_STR && ((Str *)v_ptr(av))->len >= 1) {
                Str *cs = (Str *)v_ptr(av);
                if (pyl_str_cplen_vm(vm, cs) != 1)
                    pyl_error(vm, EXC_TYPE, "%%c requires int or single-char str");
                sb.put(vm, cs->data, cs->len);
            } else {
                int64_t cp;
                // 拒绝孤立代理项（0xD800..0xDFFF）：它们不是合法码点，按 UTF-8 编码会产生 ED A0 80
                // 一类非法串（与 UTF-8 解码口径同型；审计-11 M9）。
                if (!v_as_int64(vm, av, &cp) || cp < 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                    pyl_error(vm, EXC_TYPE, "%%c requires int or single-char str");
                char ub[4];
                uint32_t n = pyl_utf8_enc(ub, (uint32_t)cp);
                sb.put(vm, ub, n);
            }
            continue;
        }
        // 数值类
        if (map_key) {
            map_used = true;
            map_arg(mkey, &av);
        } else if (!next_arg(&av)) {
            pyl_error(vm, EXC_TYPE, "not enough arguments for format string");
        }
        if (v_is_decimal(av)) {
            if (type == 'd' || type == 'i' || type == 'u' || type == 'x' || type == 'X' || type == 'o')
                av = dec_to_int(vm, (Decimal *)v_ptr(av));
            else
                av = v_dblv(dec_to_double(vm, (Decimal *)v_ptr(av)));
        }
        if (type == 'd' || type == 'i' || type == 'u' || type == 'x' || type == 'X' || type == 'o') {
            // 整数族：符号 + 绝对值手工排版（int64 与 bigint 同一条路）。
            char dbuf[32];
            const char *digits = dbuf; // R12：规范 §8 创建即初始化
            uint32_t ndig = 0;
            bool neg = false;
            if (v_is_bigint(av)) {
                neg = ((BigInt *)v_ptr(av))->neg;
                // bi_to_str / bi_to_base_str 的产物是 fresh 无根 Str
                Str *s = (type == 'd' || type == 'i' || type == 'u')
                             ? bi_to_str(vm, (BigInt *)v_ptr(av))
                             : bi_to_base_str(vm, (BigInt *)v_ptr(av), type == 'o' ? 8 : 16);
                digits = s->data;
                ndig = s->len;
                if (ndig && digits[0] == '-') {
                    digits++;
                    ndig--;
                }
            } else {
                int64_t iv;
                if (!v_as_int64(vm, av, &iv))
                    pyl_error(vm, EXC_TYPE, "%%%c format: an integer is required", type);
                neg = iv < 0;
                uint64_t mag = neg ? ~(uint64_t)iv + 1 : (uint64_t)iv;
                const char *cf = type == 'x' ? "%llx" : type == 'X' ? "%llX" : type == 'o' ? "%llo" : "%llu";
                int w = snprintf(dbuf, sizeof(dbuf), cf, (unsigned long long)mag);
                ndig = (uint32_t)(w < 0 ? 0 : w);
            }
            pct_put_int(vm, sb, digits, ndig, neg, left, plus, space, zero, width, prec, type == 'X');
            continue;
        }
        double d;
        if (!v_as_double(vm, av, &d)) {
            if (v_is_bigint(av))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_TYPE, "must be real number, not %s", pyl_type_name(vm, av));
        }
        if (pct_put_double(vm, sb, d, type, prec, left, plus, space, zero, width))
            continue;
        char spec[48];
        char *sp = spec;
        *sp++ = '%';
        if (left)
            *sp++ = '-';
        if (plus)
            *sp++ = '+';
        if (space)
            *sp++ = ' ';
        if (zero)
            *sp++ = '0';
        const char *ctype = nullptr; // R12：规范 §8 创建即 nullptr
        switch (type) {
        case 'f':
        case 'F':
            ctype = "lf";
            break;
        case 'e':
            ctype = "le";
            break;
        case 'E':
            ctype = "lE";
            break;
        case 'g':
            ctype = "lg";
            break;
        case 'G':
            ctype = "lG";
            break;
        default:
            pyl_error(vm, EXC_VALUE, "unsupported format character '%c'", type);
        }
        if (width > 0)
            sp += snprintf(sp, sizeof(spec) - (size_t)(sp - spec), "%lld", (long long)width);
        if (prec >= 0)
            sp += snprintf(sp, sizeof(spec) - (size_t)(sp - spec), ".%lld", (long long)prec);
        for (const char *q = ctype; *q; q++)
            *sp++ = *q;
        *sp = 0;
        int need = snprintf(nullptr, 0, spec, d); // 先问长度：放不下 512 字节就走堆
        if (need < 0)
            need = 0;
        char buf[512];
        std::vector<char> big;
        char *out = buf;
        size_t outsz = sizeof(buf);
        if (need >= (int)sizeof(buf)) {
            big.resize((size_t)need + 1);
            out = big.data();
            outsz = big.size();
        }
        int n = snprintf(out, outsz, spec, d);
        if (n < 0 || n > need)
            n = need;
        fix_locale_decimal(out, (size_t)n); // 小数点按 CPython 口径恒为 '.'
        sb.put(vm, out, (uint32_t)n);
    }
    if (!map_used && ai < argc)
        pyl_error(vm, EXC_TYPE, "not all arguments converted during string formatting");
    Str *_sb_r = sb.finish(vm, false);
    return _sb_r;
}

} // namespace pyl

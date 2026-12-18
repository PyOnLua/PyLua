// base64_mod.cpp — _base64 模块。

#include "../nat_args.h"
#include "../pyl.h"

#include <cstdint>
#include <cstring>
#include <string>

namespace pyl {

namespace {

static const char *KB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char *KB85 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#$%&()*+-;"
                          "<=>?@^_`{|}~";
static constexpr const char *KHEX = PYL_HEX_UC;

static void b_need(VM &vm, Value v, const uint8_t **d, uint32_t *n, const char *who) {
    // memoryview 轮：视图同收（C 连续限定；released ValueError）
    const uint8_t *p = nullptr; // R12
    if (pyl_buffer_view(vm, v, &p, n)) {
        *d = p;
        return;
    }
    pyl_error(vm, EXC_TYPE, "base64: %s expects bytes-like data", who);
}

// 可选 bytes 参（None → nullptr；altchars/map01/ignorechars——1-2 字节小参或ignorechars 短表，读后即弃不跨分配）
static const uint8_t *b_opt_bytes(VM &vm, Value v, uint32_t *n, const char *who) {
    if (v_is_none(v)) {
        *n = 0;
        return nullptr;
    }
    // memoryview 轮：视图同收（C 连续限定；released ValueError）
    const uint8_t *p = nullptr; // R12
    if (pyl_buffer_view(vm, v, &p, n))
        return p;
    pyl_error(vm, EXC_TYPE, "base64: %s expects bytes-like data", who);
}

// 内核统一 kw 拒绝（私有底座仅位置参——async kw 静默丢弃教训，显式报错）
static void b_no_kw(VM &vm, Handle<Dict> kw) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "base64: _base64 kernels take no keyword arguments");
}

static bool b_arg_bool(VM &vm, uint32_t args_base, int nargs, int i) {
    if (i >= nargs)
        return false;
    return pyl_truthy(vm, ARG(i));
}

template <typename... Args>
[[noreturn]] static void b_dec_err(VM &vm, std::string &out, const char *fmt, Args... args) {
    std::string().swap(out);
    pyl_error(vm, EXC_VALUE, fmt, args...);
}

// ---------------- b64 ----

// 标准表 + '=' 填充；altchars（2 字节）替换表尾 62/63 位（urlsafe 等）
static void b64_enc(const uint8_t *d, uint32_t n, const uint8_t *alt, std::string &out) {
    char tab[64];
    memcpy(tab, KB64, 64);
    if (alt) {
        tab[62] = (char)alt[0];
        tab[63] = (char)alt[1];
    }
    out.reserve(((size_t)n + 2) / 3 * 4 + 4);
    uint32_t i = 0;
    for (; i + 3 <= n; i += 3) {
        uint32_t w = ((uint32_t)d[i] << 16) | ((uint32_t)d[i + 1] << 8) | d[i + 2];
        out.push_back(tab[(w >> 18) & 63]);
        out.push_back(tab[(w >> 12) & 63]);
        out.push_back(tab[(w >> 6) & 63]);
        out.push_back(tab[w & 63]);
    }
    uint32_t r = n - i;
    if (r == 1) {
        uint32_t w = (uint32_t)d[i] << 16;
        out.push_back(tab[(w >> 18) & 63]);
        out.push_back(tab[(w >> 12) & 63]);
        out += "==";
    } else if (r == 2) {
        uint32_t w = ((uint32_t)d[i] << 16) | ((uint32_t)d[i + 1] << 8);
        out.push_back(tab[(w >> 18) & 63]);
        out.push_back(tab[(w >> 12) & 63]);
        out.push_back(tab[(w >> 6) & 63]);
        out.push_back('=');
    }
}

// binascii.a2b_base64 同型（strict_mode=validate）：lenient 跳垃圾字符
static void b64_dec(VM &vm, const uint8_t *d, uint32_t n, const uint8_t *alt, bool strict, std::string &out) {
    int8_t tab[256];
    memset(tab, 0x7f, sizeof(tab));
    for (int i = 0; i < 64; i++)
        tab[(uint8_t)KB64[i]] = (int8_t)i;
    if (alt) {
        // CPython 同型：b64decode(altchars=...) 先把替换字母平移回 +/ 再走标准表——输入里原有的
        // '+'/'/' 照常解码（3.15 起由前端对其告警，不在内核拒绝）
        tab[alt[0]] = 62;
        tab[alt[1]] = 63;
    }
    out.reserve(((size_t)n + 3) / 4 * 3 + 4);
    int quad_pos = 0, pads = 0;
    uint32_t leftchar = 0;
    bool padding_started = false;
    if (strict && n > 0 && d[0] == '=')
        b_dec_err(vm, out, "base64: Leading padding not allowed");
    for (uint32_t i = 0; i < n; i++) {
        uint8_t ch = d[i];
        if (ch == '=') {
            padding_started = true;
            if (strict && quad_pos == 0)
                b_dec_err(vm, out, "base64: Excess padding not allowed");
            ++pads;
            if (quad_pos >= 2 && quad_pos + pads >= 4) {
                if (strict && i + 1 < n)
                    b_dec_err(vm, out, "base64: Excess data after padding");
                return; // done：剩余输入忽略（lenient 同型）
            }
            continue;
        }
        int v = tab[ch];
        if (v == 0x7f) {
            if (strict)
                b_dec_err(vm, out, "base64: Only base64 data is allowed");
            continue; // lenient：垃圾字符静默跳过，不占 quad 位
        }
        if (strict && padding_started)
            b_dec_err(vm, out, "base64: Discontinuous padding not allowed");
        pads = 0;
        switch (quad_pos) {
        case 0:
            quad_pos = 1;
            leftchar = (uint32_t)v;
            break;
        case 1:
            quad_pos = 2;
            out.push_back((char)((leftchar << 2) | ((uint32_t)v >> 4)));
            leftchar = (uint32_t)v & 0x0f;
            break;
        case 2:
            quad_pos = 3;
            out.push_back((char)((leftchar << 4) | ((uint32_t)v >> 2)));
            leftchar = (uint32_t)v & 0x03;
            break;
        default:
            quad_pos = 0;
            out.push_back((char)((leftchar << 6) | (uint32_t)v));
            leftchar = 0;
            break;
        }
    }
    if (quad_pos != 0) {
        if (quad_pos == 1)
            b_dec_err(vm, out,
                      "base64: Invalid base64-encoded string: number of data characters "
                      "(%llu) cannot be 1 more than a multiple of 4",
                      (unsigned long long)(out.size() / 3 * 4 + 1));
        b_dec_err(vm, out, "base64: Incorrect padding");
    }
}

// ---------------- b32 / b32hex（共用，alphabet 32 字节表参数） ----

static void b32_enc(const uint8_t *d, uint32_t n, const uint8_t *alpha, std::string &out) {
    static const int PADCHARS[5] = {0, 6, 4, 3, 1}; // leftover 字节 → '=' 数
    out.reserve(((size_t)n + 4) / 5 * 8 + 8);
    uint32_t i = 0;
    for (; i + 5 <= n; i += 5) {
        uint64_t acc = ((uint64_t)d[i] << 32) | ((uint64_t)d[i + 1] << 24) | ((uint64_t)d[i + 2] << 16) |
                       ((uint64_t)d[i + 3] << 8) | d[i + 4];
        for (int s = 35; s >= 0; s -= 5)
            out.push_back(alpha[(acc >> s) & 31]);
    }
    uint32_t rem = n - i;
    if (rem) {
        uint64_t acc = 0;
        for (uint32_t k = 0; k < rem; k++)
            acc = (acc << 8) | d[i + k];
        acc <<= (5 - rem) * 8;                                // 低位补零对齐 40 位（CPython 补零编码后截留同型）
        uint32_t chars = rem * 8 / 5 + (rem * 8 % 5 ? 1 : 0); // 1→2 2→4 3→5 4→7
        for (uint32_t c = 0; c < chars; c++)
            out.push_back(alpha[(acc >> (35 - 5 * c)) & 31]);
        for (int p = 0; p < PADCHARS[rem]; p++)
            out.push_back('=');
    }
}

// casefold 扫描中归大写
static void b32_dec(VM &vm, const uint8_t *d, uint32_t n, const uint8_t *alpha, bool casefold, const uint8_t *map01,
                    std::string &out) {
    if (n % 8)
        b_dec_err(vm, out, "base64: Incorrect padding");
    int8_t tab[256];
    memset(tab, 0x7f, sizeof(tab));
    for (int i = 0; i < 32; i++)
        tab[alpha[i]] = (int8_t)i;
    uint8_t map1 = 0;
    bool use_map01 = map01 != nullptr;
    if (use_map01) {
        map1 = map01[0];
        if (casefold && map1 >= 'a' && map1 <= 'z')
            map1 = (uint8_t)(map1 - 'a' + 'A');
    }
    uint32_t padchars = 0;
    while (padchars < n && d[n - 1 - padchars] == '=')
        padchars++;
    switch (padchars) {
    case 0:
    case 1:
    case 3:
    case 4:
    case 6:
        break;
    default:
        b_dec_err(vm, out, "base64: Incorrect padding");
    }
    uint32_t dn = n - padchars; // 数据字符数 = 8k + r（r ∈ {0,2,4,5,7}）
    out.reserve(((size_t)dn / 8) * 5 + 5);
    uint64_t acc = 0;
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < dn; i++) {
        uint8_t c = d[i];
        if (casefold && c >= 'a' && c <= 'z')
            c = (uint8_t)(c - 'a' + 'A');
        if (use_map01) {
            if (c == '0')
                c = 'O';
            else if (c == '1')
                c = map1;
        }
        int v = tab[c];
        if (v == 0x7f)
            b_dec_err(vm, out, "base64: Non-base32 digit found");
        acc = (acc << 5) | (uint32_t)v;
        if (++cnt == 8) {
            for (int s = 32; s >= 0; s -= 8)
                out.push_back((char)((acc >> s) & 0xff));
            acc = 0;
            cnt = 0;
        }
    }
    if (cnt) {
        uint32_t bits = cnt * 5;
        uint32_t nb = bits / 8; // 2→1 4→2 5→3 7→4
        acc <<= (40 - bits);    // 高位对齐
        for (uint32_t s = 0; s < nb; s++)
            out.push_back((char)((acc >> (32 - 8 * s)) & 0xff));
    }
}

// ---------------- b16 ----

static void b16_enc(const uint8_t *d, uint32_t n, std::string &out) {
    out.reserve((size_t)n * 2);
    for (uint32_t i = 0; i < n; i++) {
        out.push_back(KHEX[d[i] >> 4]);
        out.push_back(KHEX[d[i] & 15]);
    }
}

// casefold=False 仅收 0-9A-F（CPython b16decode 正则 [^0-9A-F] 校验同型——小写无 casefold 报错）
static void b16_dec(VM &vm, const uint8_t *d, uint32_t n, bool casefold, std::string &out) {
    if (n % 2)
        b_dec_err(vm, out, "base64: Odd-length string");
    int8_t tab[256];
    memset(tab, 0x7f, sizeof(tab));
    for (int i = 0; i < 10; i++)
        tab['0' + i] = (int8_t)i;
    for (int i = 0; i < 6; i++) {
        tab['A' + i] = (int8_t)(10 + i);
        if (casefold)
            tab['a' + i] = (int8_t)(10 + i);
    }
    out.reserve((size_t)n / 2);
    for (uint32_t i = 0; i < n; i += 2) {
        int hi = tab[d[i]], lo = tab[d[i + 1]];
        if (hi == 0x7f || lo == 0x7f)
            b_dec_err(vm, out, "base64: Non-base16 digit found");
        out.push_back((char)((hi << 4) | lo));
    }
}

// ---------------- b85（RFC 1924） ----

static void b85_emit(std::string &out, uint32_t w) {
    char c[5];
    for (int k = 4; k >= 0; k--) {
        c[k] = KB85[w % 85];
        w /= 85;
    }
    out.append(c, 5);
}

static void b85_enc(const uint8_t *d, uint32_t n, std::string &out) {
    out.reserve(((size_t)n + 3) / 4 * 5 + 5);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t w = ((uint32_t)d[i] << 24) | ((uint32_t)d[i + 1] << 16) | ((uint32_t)d[i + 2] << 8) | d[i + 3];
        b85_emit(out, w);
    }
    uint32_t rem = n - i;
    if (rem) { // 尾组零补齐 → 编码 → 截去 (4-rem) 字符（pad=False 语义）
        uint32_t w = 0;
        for (uint32_t k = 0; k < rem; k++)
            w = (w << 8) | d[i + k];
        w <<= (4 - rem) * 8;
        b85_emit(out, w);
        out.resize(out.size() - (4 - rem));
    }
}

// 尾部 '~'（表值 84）自动补齐至 5 倍数；补出字节解码后截去
static void b85_dec(VM &vm, const uint8_t *d, uint32_t n, std::string &out) {
    int8_t tab[256];
    memset(tab, 0x7f, sizeof(tab));
    for (int i = 0; i < 85; i++)
        tab[(uint8_t)KB85[i]] = (int8_t)i;
    // 1 个残余字符无法构成任何字节（CPython 抛 Incomplete；旧实现用 '~' 补齐后把整组截光，静默丢数据）
    if (n % 5 == 1)
        b_dec_err(vm, out, "base64: Incomplete Base85 group");
    uint32_t padding = (5 - n % 5) % 5;
    out.reserve((size_t)n / 5 * 4 + 4);
    uint64_t total = (uint64_t)n + padding;
    uint32_t cnt = 0;
    uint64_t acc = 0;
    for (uint64_t i = 0; i < total; i++) {
        uint8_t ch = i < n ? d[i] : (uint8_t)'~';
        int v = tab[ch];
        if (v == 0x7f)
            b_dec_err(vm, out, "base64: bad base85 character at position %u", (unsigned)i);
        acc = acc * 85 + (uint32_t)v;
        if (++cnt == 5) {
            if (acc > 0xFFFFFFFFull)
                b_dec_err(vm, out, "base64: base85 overflow in hunk starting at byte %u",
                          (unsigned)(i >= 4 ? i - 4 : 0));
            for (int s = 24; s >= 0; s -= 8)
                out.push_back((char)((acc >> s) & 0xff));
            acc = 0;
            cnt = 0;
        }
    }
    if (padding)
        out.resize(out.size() - padding);
}

// ---------------- a85（Ascii85） ----

static void a85_emit(std::string &out, uint32_t w) {
    char c[5];
    for (int k = 4; k >= 0; k--) {
        c[k] = (char)(33 + w % 85); // '!'..'u'
        w /= 85;
    }
    out.append(c, 5);
}

// foldnuls 恒开（CPython a85encode 同型——全零 4 元组 → 'z'）
static void a85_enc(const uint8_t *d, uint32_t n, bool foldspaces, std::string &out) {
    out.reserve(((size_t)n + 3) / 4 * 5 + 5);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t w = ((uint32_t)d[i] << 24) | ((uint32_t)d[i + 1] << 16) | ((uint32_t)d[i + 2] << 8) | d[i + 3];
        if (w == 0) {
            out.push_back('z');
            continue;
        }
        if (foldspaces && w == 0x20202020u) {
            out.push_back('y');
            continue;
        }
        a85_emit(out, w);
    }
    uint32_t rem = n - i;
    if (rem) {
        uint32_t w = 0;
        for (uint32_t k = 0; k < rem; k++)
            w = (w << 8) | d[i + k];
        w <<= (4 - rem) * 8;
        if (w == 0)
            out.append("!!!!!", 5); // z 还原（截尾后恒归零字节——CPython 同型）
        else if (foldspaces && w == 0x20202020u)
            out.append("\"\"\"\"\"", 5); // y 还原（理论不可达：y 组含真实 4 空格则已对齐）
        else
            a85_emit(out, w);
        out.resize(out.size() - (4 - rem));
    }
}

// 'u'×4 哨兵 + (4-cnt) 字节截尾（CPython 同型）；ignorechars 内联跳过
static void a85_dec(VM &vm, const uint8_t *d, uint32_t n, bool foldspaces, const uint8_t *ign, uint32_t ign_n,
                    std::string &out) {
    bool ign_tab[256];
    memset(ign_tab, 0, sizeof(ign_tab));
    for (uint32_t i = 0; i < ign_n; i++)
        ign_tab[ign[i]] = true;
    uint8_t curr[5];
    uint32_t cnt = 0;
    uint32_t ndig = 0; // 实数字符（'!'..'u'）个数：'z'/'y'/忽略字符不计
    uint64_t total = (uint64_t)n + 4;
    for (uint64_t i = 0; i < total; i++) {
        uint8_t x = i < n ? d[i] : (uint8_t)'u';
        if (x >= 33 && x <= 117) {
            if (i < n)
                ndig++;
            curr[cnt++] = x;
            if (cnt == 5) {
                uint64_t acc = 0;
                for (int k = 0; k < 5; k++)
                    acc = acc * 85 + (uint32_t)(curr[k] - 33);
                if (acc > 0xFFFFFFFFull)
                    b_dec_err(vm, out, "base64: Ascii85 overflow");
                for (int s = 24; s >= 0; s -= 8)
                    out.push_back((char)((acc >> s) & 0xff));
                cnt = 0;
            }
        } else if (x == 'z') {
            if (cnt)
                b_dec_err(vm, out, "base64: z inside Ascii85 5-tuple");
            out.append(4, '\0');
        } else if (foldspaces && x == 'y') {
            if (cnt)
                b_dec_err(vm, out, "base64: y inside Ascii85 5-tuple");
            out.append(4, ' ');
        } else if (ign_tab[x]) {
            continue;
        } else {
            b_dec_err(vm, out, "base64: Non-Ascii85 digit found: %c", (char)x);
        }
    }
    // 实数字符 %5 == 1：CPython 抛 Incomplete（哨兵补齐会把该尾组 4 字节整体截光，静默丢数据）
    if (ndig % 5 == 1)
        b_dec_err(vm, out, "base64: Incomplete Ascii85 group");
    if (cnt < 4)
        out.resize(out.size() - (4 - cnt)); // 哨兵补齐量截尾
}

// ---------------- 模块函数（NativeFn 包装，仅位置参） ----

static Value b_finish_bytes(VM &vm, const std::string &out) {
    if (out.size() > 0xFFFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "base64 output too large");
    return v_ptrv(pyl_new_bytes(vm, out.data(), (uint32_t)out.size()));
}

static Value kb64_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: b64_encode(data, altchars=None)");
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b64_encode");
    const uint8_t *alt = nullptr;
    uint32_t an = 0;
    if (nargs > 1) {
        alt = b_opt_bytes(vm, ARG(1), &an, "b64_encode altchars");
        if (alt && an != 2)
            pyl_error(vm, EXC_VALUE, "altchars must be a 2-byte string");
    }
    std::string out;
    b64_enc(d, n, alt, out);
    return b_finish_bytes(vm, out);
}

static Value kb64_decode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: b64_decode(data, altchars=None, validate=False)");
    // 先求可重入 bool 参数，再取 bytearray 裸指针
    bool strict = b_arg_bool(vm, args_base, nargs, 2);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b64_decode");
    const uint8_t *alt = nullptr;
    uint32_t an = 0;
    if (nargs > 1) {
        alt = b_opt_bytes(vm, ARG(1), &an, "b64_decode altchars");
        if (alt && an != 2)
            pyl_error(vm, EXC_VALUE, "altchars must be a 2-byte string");
    }
    std::string out;
    b64_dec(vm, d, n, alt, strict, out);
    return b_finish_bytes(vm, out);
}

static Value kb32_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "base64: b32_encode(data, alphabet)");
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b32_encode");
    const uint8_t *alpha = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t an;
    b_need(vm, ARG(1), &alpha, &an, "b32_encode alphabet");
    if (an != 32)
        pyl_error(vm, EXC_VALUE, "base64: alphabet must be 32 bytes");
    std::string out;
    b32_enc(d, n, alpha, out);
    return b_finish_bytes(vm, out);
}

static Value kb32_decode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "base64: b32_decode(data, alphabet, casefold=False, map01=None)");
    bool casefold = b_arg_bool(vm, args_base, nargs, 2);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b32_decode");
    const uint8_t *alpha = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t an;
    b_need(vm, ARG(1), &alpha, &an, "b32_decode alphabet");
    if (an != 32)
        pyl_error(vm, EXC_VALUE, "base64: alphabet must be 32 bytes");
    const uint8_t *map01 = nullptr;
    uint32_t mn = 0;
    if (nargs > 3) {
        map01 = b_opt_bytes(vm, ARG(3), &mn, "b32_decode map01");
        if (map01 && mn != 1)
            pyl_error(vm, EXC_VALUE, "map01 must be a 1-byte string");
    }
    std::string out;
    b32_dec(vm, d, n, alpha, casefold, map01, out);
    return b_finish_bytes(vm, out);
}

static Value kb16_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: b16_encode(data)");
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b16_encode");
    std::string out;
    b16_enc(d, n, out);
    return b_finish_bytes(vm, out);
}

static Value kb16_decode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: b16_decode(data, casefold=False)");
    bool casefold = b_arg_bool(vm, args_base, nargs, 1);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b16_decode");
    std::string out;
    b16_dec(vm, d, n, casefold, out);
    return b_finish_bytes(vm, out);
}

static Value kb85_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: b85_encode(data)");
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b85_encode");
    std::string out;
    b85_enc(d, n, out);
    return b_finish_bytes(vm, out);
}

static Value kb85_decode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: b85_decode(data)");
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "b85_decode");
    std::string out;
    b85_dec(vm, d, n, out);
    return b_finish_bytes(vm, out);
}

static Value ka85_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: a85_encode(data, foldspaces=False)");
    bool foldspaces = b_arg_bool(vm, args_base, nargs, 1);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "a85_encode");
    std::string out;
    a85_enc(d, n, foldspaces, out);
    return b_finish_bytes(vm, out);
}

static Value ka85_decode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    b_no_kw(vm, kw);
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "base64: a85_decode(data, foldspaces=False, ignorechars=...)");
    bool foldspaces = b_arg_bool(vm, args_base, nargs, 1);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n;
    b_need(vm, ARG(0), &d, &n, "a85_decode");
    static const uint8_t IGN_DFLT[] = {' ', '\t', '\n', '\r', '\v'};
    const uint8_t *ign = IGN_DFLT;
    uint32_t ign_n = sizeof(IGN_DFLT);
    if (nargs > 2) {
        // CPython 同型：ignorechars=None 不是"沿用默认忽略表"——对 None 迭代即 TypeError
        if (v_is_none(ARG(2)))
            pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not 'NoneType'");
        b_need(vm, ARG(2), &ign, &ign_n, "a85_decode ignorechars");
    }
    std::string out;
    a85_dec(vm, d, n, foldspaces, ign, ign_n, out);
    return b_finish_bytes(vm, out);
}

static void b_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}

} // namespace

void rt_register_base64_core(VM &vm) {
    // _decimal 同型注册（rt_register_decimal_core 形状）
    Module *m = (Module *)v_ptr(native_register_module(vm, "_base64"));

    b_mod_fn(vm, m, "b64_encode", kb64_encode);
    b_mod_fn(vm, m, "b64_decode", kb64_decode);
    b_mod_fn(vm, m, "b32_encode", kb32_encode);
    b_mod_fn(vm, m, "b32_decode", kb32_decode);
    b_mod_fn(vm, m, "b16_encode", kb16_encode);
    b_mod_fn(vm, m, "b16_decode", kb16_decode);
    b_mod_fn(vm, m, "b85_encode", kb85_encode);
    b_mod_fn(vm, m, "b85_decode", kb85_decode);
    b_mod_fn(vm, m, "a85_encode", ka85_encode);
    b_mod_fn(vm, m, "a85_decode", ka85_decode);
}

} // namespace pyl

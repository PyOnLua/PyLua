// codec.cpp — 多编码转换底座。

#include "../pyl.h"
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <iconv.h>
#include <langinfo.h>
#endif

namespace pyl {

namespace {
#include "codec_tables.inc"

enum ErrMode { ERR_STRICT, ERR_IGNORE, ERR_REPLACE, ERR_XMLCHARREF };

enum EncKind {
    ENC_UTF8,
    ENC_UTF16,
    ENC_UTF16LE,
    ENC_UTF16BE,
    ENC_UTF32,
    ENC_UTF32LE,
    ENC_UTF32BE,
    ENC_ASCII,
    ENC_LATIN1,
    ENC_GBK,
    ENC_BIG5,
    ENC_SJIS,
    ENC_GB18030,
    ENC_PLATFORM
};
struct EncSpec {
    EncKind kind;
    uint32_t cp;
}; // cp：Win 下 E_PLATFORM 时的代码页

// ---- 名字归一（小写 + '_'→'-'）与别名表 ----
struct NameEnt {
    const char *name;
    EncKind k;
};
const NameEnt ENC_ALIASES[] = {
    {"utf-8", ENC_UTF8},
    {"utf8", ENC_UTF8},
    {"utf-16", ENC_UTF16},
    {"utf16", ENC_UTF16},
    {"utf-16-le", ENC_UTF16LE},
    {"utf-16le", ENC_UTF16LE},
    {"utf-16-be", ENC_UTF16BE},
    {"utf-16be", ENC_UTF16BE},
    {"utf-32", ENC_UTF32},
    {"utf32", ENC_UTF32},
    {"utf-32-le", ENC_UTF32LE},
    {"utf-32le", ENC_UTF32LE},
    {"utf-32-be", ENC_UTF32BE},
    {"utf-32be", ENC_UTF32BE},
    {"ascii", ENC_ASCII},
    {"us-ascii", ENC_ASCII},
    {"latin-1", ENC_LATIN1},
    {"latin1", ENC_LATIN1},
    {"iso-8859-1", ENC_LATIN1},
    {"iso8859-1", ENC_LATIN1},
    // raw-unicode-escape：0x00-0xFF 与 latin-1 同；非 Latin-1 的 \uXXXX 展开未实现
    {"raw-unicode-escape", ENC_LATIN1},
    {"unicode-escape", ENC_LATIN1},
    {"idna", ENC_ASCII}, // IDNA 的 ASCII 主机名恒等；非 ASCII punycode 未实现
    {"gbk", ENC_GBK},
    {"cp936", ENC_GBK},
    {"936", ENC_GBK},
    {"windows-936", ENC_GBK},
    {"big5", ENC_BIG5},
    {"shift-jis", ENC_SJIS},
    {"sjis", ENC_SJIS},
    {"shiftjis", ENC_SJIS},
    {"gb18030", ENC_GB18030},
};
// Win：未知名 → 代码页映射（iconv-only 名在 Win 上靠此表；未列名 → LookupError）
struct CpEnt {
    const char *name;
    uint32_t cp;
};
#ifdef _WIN32
const CpEnt WIN_CPS[] = {
    {"cp1250", 1250},       {"cp1251", 1251},       {"cp1252", 1252},
    {"cp1253", 1253},       {"cp1254", 1254},       {"cp1255", 1255},
    {"cp1256", 1256},       {"cp1257", 1257},       {"cp1258", 1258},
    {"windows-1252", 1252}, {"windows-1251", 1251}, {"iso-8859-2", 28592},
    {"iso-8859-5", 28595},  {"iso-8859-7", 28597},  {"iso-8859-15", 28605},
    {"iso-8859-8", 28598},  {"iso-8859-9", 28599},  {"koi8-r", 20866},
    {"koi8-u", 21866},      {"euc-kr", 51949},      {"euc-jp", 20932},
    {"iso-2022-jp", 50220}, {"iso2022-jp", 50220},  {"iso2022jp", 50220}, // CPython 同名别名（归一名把 _ 换成 -）
    {"cp950", 950},         {"cp949", 949},         {"cp932", 932},
};
#endif

static void norm_name(Str *raw, char *buf, uint32_t cap) {
    uint32_t n = raw->len < cap - 1 ? raw->len : cap - 1;
    for (uint32_t i = 0; i < n; i++) {
        char c = raw->data[i];
        if (c >= 'A' && c <= 'Z')
            c += 32;
        if (c == '_')
            c = '-';
        buf[i] = c;
    }
    buf[n] = 0;
}

static ErrMode parse_errors(VM &vm, Str *e) {
    if (!e || (e->len == 6 && memcmp(e->data, "strict", 6) == 0))
        return ERR_STRICT;
    if (e->len == 6 && memcmp(e->data, "ignore", 6) == 0)
        return ERR_IGNORE;
    if (e->len == 7 && memcmp(e->data, "replace", 7) == 0)
        return ERR_REPLACE;
    // surrogateescape 近似：本仓 str 为合法 UTF-8，无法携带孤立代理；按 replace 处理
    if (e->len == 15 && memcmp(e->data, "surrogateescape", 15) == 0)
        return ERR_REPLACE;
    // surrogatepass / backslashreplace：引擎无代理逃生与反斜杠转义通道，按 ignore 处理
    // （不抛 bad errors value；编码侧丢弃不可编码码点、解码侧丢弃非法序列）
    if (e->len == 13 && memcmp(e->data, "surrogatepass", 13) == 0)
        return ERR_IGNORE;
    if (e->len == 16 && memcmp(e->data, "backslashreplace", 16) == 0)
        return ERR_IGNORE;
    if (e->len == 17 && memcmp(e->data, "xmlcharrefreplace", 17) == 0)
        return ERR_XMLCHARREF;
    pyl_error(vm, EXC_VALUE, "bad errors value '%.*s'", (int)e->len, e->data);
}

// xmlcharrefreplace：不可编码的码点转成十进制字符引用 "&#NNN;"（CPython 同）
static void put_charref(StrBuf &sb, VM &vm, uint32_t cp) {
    char buf[16];
    int n = snprintf(buf, sizeof buf, "&#%u;", (unsigned)cp);
    if (n > 0)
        sb.put(vm, buf, (uint32_t)n);
}

// 归一名 → 查别名表
static bool enc_lookup(Str *raw, EncSpec *out) {
    // 内嵌 NUL 的编码名不得被 C 字符串比较静默截断匹配（L8）
    for (uint32_t i = 0; i < raw->len; i++)
        if (raw->data[i] == '\0')
            return false;
    char buf[32];
    norm_name(raw, buf, sizeof buf);
    for (auto &a : ENC_ALIASES)
        if (strcmp(buf, a.name) == 0) {
            out->kind = a.k;
            out->cp = 0;
            return true;
        }
#ifdef _WIN32
    for (auto &c : WIN_CPS)
        if (strcmp(buf, c.name) == 0) {
            out->kind = ENC_PLATFORM;
            out->cp = c.cp;
            return true;
        }
    { // 通用 cp<N> / <N>：任意 Windows 代码页（如控制台 CP 437/850/866 等）走 WideCharToMultiByte
        const char *p = buf;
        if (strncmp(p, "cp", 2) == 0)
            p += 2;
        uint32_t cp = 0;
        uint32_t digits = 0;
        while (*p >= '0' && *p <= '9') {
            if (++digits > 5)
                return false;
            cp = cp * 10u + (uint32_t)(*p - '0');
            p++;
        }
        if (digits > 0 && *p == 0 && cp > 0 && cp <= 65535u) {
            out->kind = ENC_PLATFORM;
            out->cp = cp;
            return true;
        }
    }
    return false;
#else
    out->kind = ENC_PLATFORM;
    out->cp = 0;
    return true;
#endif
}

// ---- UTF-8 辅助（encode 侧快解码；v0.13 台账③容错加固：avail 边界 + 非法→1 字节 U+FFFD，str 不变量破口（如历史 ACP
// 字节直灌）下消灭串尾 ≤3B 过读，恒前进不挂死） 与 object.cpp 的 str 码点口径统一走 pyl.h 的 pyl_utf8_decode_tolerant
// 单一实现。
static inline uint32_t utf8_get(const uint8_t *p, uint32_t avail, uint32_t *adv) {
    return pyl_utf8_decode_tolerant((const char *)p, (const char *)p + avail, adv);
}
// 公共包装（pyl.h 声明；ascii 内建等消费——不动内部 static 面）。
} // namespace
uint32_t pyl_utf8_get(const uint8_t *p, uint32_t avail, uint32_t *adv) { return utf8_get(p, avail, adv); }
namespace {
static void utf8_put(StrBuf &sb, VM &vm, uint32_t cp) {
    char b[4];
    sb.put(vm, b, pyl_utf8_enc(b, cp));
}

// 严格 UTF-8 校验解码（decode 侧——输入 bytes 不可信）返回：1=得码点 *adv=字节数
static int utf8_next(const uint8_t *p, uint32_t avail, uint32_t *cp, uint32_t *adv) {
    uint8_t b = p[0];
    uint32_t need;
    if (b < 0x80) {
        *cp = b;
        *adv = 1;
        return 1;
    } else if (b >= 0xC2 && b <= 0xDF) {
        need = 2;
        *cp = b & 0x1F;
    } else if (b >= 0xE0 && b <= 0xEF) {
        need = 3;
        *cp = b & 0x0F;
    } else if (b >= 0xF0 && b <= 0xF4) {
        need = 4;
        *cp = b & 0x07;
    } else {
        *adv = 1;
        return 0;
    } // 0x80-0xBF 孤连续字节 / 0xF5+ / 0xC0-0xC1 过长
    if (avail < need) {
        *adv = 1;
        return 0;
    } // 截断（strict 报错；跳 1 续）
    for (uint32_t i = 1; i < need; i++) {
        if ((p[i] & 0xC0) != 0x80) {
            *adv = 1;
            return 0;
        }
        *cp = (*cp << 6) | (p[i] & 0x3F);
    }
    if ((*cp >= 0xD800 && *cp <= 0xDFFF) || *cp > 0x10FFFF || (need == 2 && *cp < 0x80) || (need == 3 && *cp < 0x800) ||
        (need == 4 && *cp < 0x10000)) {
        *adv = 1;
        return 0; // 代理区 / 越界 / 过长编码
    }
    *adv = need;
    return 1;
}

// ---- 内置表查询（codec_tables.inc） ----
struct MbTable {
    const uint16_t *fwd1;
    const ct_lead *leads;
    const uint16_t *fwd;
    const uint16_t *rev_uni;
    const uint16_t *rev_code;
    uint32_t rev_n;
};
#define MBT(tag)                                                                                                       \
    {CT_##tag##_FWD1,    CT_##tag##_LEADS,    CT_##tag##_FWD,                                                          \
     CT_##tag##_REV_UNI, CT_##tag##_REV_CODE, (uint32_t)(sizeof(CT_##tag##_REV_UNI) / sizeof(uint16_t))}
const MbTable MB_GBK = MBT(GBK), MB_BIG5 = MBT(BIG5), MB_SJIS = MBT(SJIS), MB_GB2 = MBT(GB2);

static const MbTable *tbl_of(EncKind k) {
    if (k == ENC_GBK)
        return &MB_GBK;
    if (k == ENC_BIG5)
        return &MB_BIG5;
    if (k == ENC_SJIS)
        return &MB_SJIS;
    if (k == ENC_GB18030)
        return &MB_GB2;
    return nullptr;
}

// 表正向：p[0..n) → 码点（GB18030 双字节；四字节另走 gbq_dec）返回 1=命中（*used=消耗字节数）；0=无效序列（*used=1）
static int tbl_dec2(const MbTable &t, const uint8_t *p, uint32_t n, uint32_t *uni, uint32_t *used) {
    uint8_t b1 = p[0];
    if (b1 < 0x80) {
        *uni = b1;
        *used = 1;
        return 1;
    } // ASCII 直通
    if (b1 >= 0x80 && t.fwd1[b1 - 0x80]) {
        *uni = t.fwd1[b1 - 0x80];
        *used = 1;
        return 1;
    }
    const ct_lead &ld = t.leads[b1];
    if (ld.lo > ld.hi || n < 2) {
        *used = 1;
        return 0;
    }
    if (p[1] < ld.lo || p[1] > ld.hi) {
        *used = 1;
        return 0;
    }
    uint16_t u = t.fwd[ld.off + p[1] - ld.lo];
    if (!u) {
        *used = 1;
        return 0;
    }
    *uni = u;
    *used = 2;
    return 1;
}

// 表反向：码点 → 编码字节（二分 rev 表；*len=1 单字节（ASCII/单字节区如 SJIS 半角假名，code<0x100）/ 2 双字节；找不到
// false）
static bool tbl_enc2(const MbTable &t, uint32_t uni, uint8_t out[2], int *len) {
    if (uni < 0x80) {
        out[0] = (uint8_t)uni;
        *len = 1;
        return true;
    } // ASCII 直通
    if (uni > 0xFFFF)
        return false;
    uint32_t lo = 0, hi = t.rev_n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (t.rev_uni[mid] < uni)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < t.rev_n && t.rev_uni[lo] == uni) {
        uint16_t code = t.rev_code[lo];
        if (code < 0x100) {
            out[0] = (uint8_t)code;
            *len = 1;
        } else {
            out[0] = (uint8_t)(code >> 8);
            out[1] = (uint8_t)code;
            *len = 2;
        }
        return true;
    }
    return false;
}

// GB18030 四字节混合进制
static uint32_t b4_seq(uint32_t b4) {
    uint32_t a = (b4 >> 24) & 0xFF, b = (b4 >> 16) & 0xFF, c = (b4 >> 8) & 0xFF, d = b4 & 0xFF;
    return (d - 0x30) + 10 * (c - 0x81) + 1260 * (b - 0x30) + 12600 * (a - 0x81);
}
static uint32_t seq_b4(uint32_t seq) {
    uint32_t d4 = seq % 10;
    seq /= 10;
    uint32_t d3 = seq % 126;
    seq /= 126;
    uint32_t d2 = seq % 10, d1 = seq / 10;
    return ((d1 + 0x81) << 24) | ((d2 + 0x30) << 16) | ((d3 + 0x81) << 8) | (d4 + 0x30);
}

// GB18030 四字节：b4 整数（大端拼接）→ 码点（先线性段[ct_lin.b4_lo 存 seq]，后不规则）
static bool gbq_dec(uint32_t b4, uint32_t *uni) {
    uint32_t sq = b4_seq(b4);
    for (size_t i = 0; i < sizeof(CT_GBQ_LIN) / sizeof(ct_lin); i++) {
        const ct_lin &r = CT_GBQ_LIN[i];
        if (sq >= r.b4_lo && sq - r.b4_lo <= r.uni_hi - r.uni_lo) {
            *uni = r.uni_lo + (sq - r.b4_lo);
            return true;
        }
    }
    const uint32_t nb = (uint32_t)(sizeof(CT_GBQ_B4) / sizeof(uint32_t));
    uint32_t lo = 0, hi = nb; // 半开区间（同 tbl_enc2）
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (CT_GBQ_B4[mid] < b4)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < nb && CT_GBQ_B4[lo] == b4) {
        *uni = CT_GBQ_UNI[lo];
        return true;
    }
    return false;
}
// GB18030 四字节：码点 → b4 整数
static bool gbq_enc(uint32_t uni, uint32_t *b4) {
    for (size_t i = 0; i < sizeof(CT_GBQ_LIN) / sizeof(ct_lin); i++) {
        const ct_lin &r = CT_GBQ_LIN[i];
        if (uni >= r.uni_lo && uni <= r.uni_hi) {
            *b4 = seq_b4(r.b4_lo + (uni - r.uni_lo));
            return true;
        }
    }
    const uint32_t n = (uint32_t)(sizeof(CT_GBQ_SUNI) / sizeof(uint32_t));
    uint32_t lo = 0, hi = n; // 半开区间（同 tbl_enc2）
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (CT_GBQ_SUNI[mid] < uni)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo < n && CT_GBQ_SUNI[lo] == uni) {
        *b4 = CT_GBQ_SB4[lo];
        return true;
    }
    return false;
}

// GB18030 完整表解码（含四字节判定）
static int gb_dec_full(const uint8_t *p, uint32_t n, uint32_t *uni, uint32_t *used) {
    if (p[0] < 0x80) {
        *uni = p[0];
        *used = 1;
        return 1;
    }
    if (n >= 4 && p[0] >= 0x81 && p[0] <= 0xFE && p[1] >= 0x30 && p[1] <= 0x39 && p[2] >= 0x81 && p[2] <= 0xFE &&
        p[3] >= 0x30 && p[3] <= 0x39) {
        uint32_t b4 = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        if (gbq_dec(b4, uni)) {
            *used = 4;
            return 1;
        }
        *used = 1;
        return 0;
    }
    return tbl_dec2(MB_GB2, p, n, uni, used);
}

[[noreturn]] static void codec_err(VM &vm, ExcKind k, Str *enc, const char *what, uint32_t pos) {
    pyl_error(vm, k, "'%.*s' codec can't %s (position %u)", (int)enc->len, enc->data, what, pos);
}

// ---- 表族兜底编解码（errors 三态） ----
static Bytes *tbl_encode(VM &vm, Str *s, EncKind k, Str *encName, ErrMode em) {
    const MbTable *t = tbl_of(k);
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    const uint8_t *p = (const uint8_t *)s->data;
    uint32_t i = 0;
    while (i < s->len) {
        uint32_t adv, cp = utf8_get(p + i, s->len - i, &adv);
        uint8_t out[4];
        int outlen = 0;
        bool ok = false;
        if (k == ENC_GB18030) {
            uint32_t b4;
            if (tbl_enc2(MB_GB2, cp, out, &outlen))
                ok = true;
            else if (cp >= 0x80 && gbq_enc(cp, &b4)) {
                out[0] = (uint8_t)(b4 >> 24);
                out[1] = (uint8_t)(b4 >> 16);
                out[2] = (uint8_t)(b4 >> 8);
                out[3] = (uint8_t)b4;
                ok = true;
                outlen = 4;
            }
        } else {
            if (tbl_enc2(*t, cp, out, &outlen))
                ok = true;
        }
        if (!ok) {
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_ENC, encName, "encode character", i);
            }
            if (em == ERR_REPLACE) {
                out[0] = '?';
                outlen = 1;
                ok = true;
            } else if (em == ERR_XMLCHARREF)
                put_charref(sb, vm, cp); // 不再静默丢字
                                         // ignore：跳过该字符
        }
        if (ok)
            sb.put(vm, (const char *)out, outlen);
        i += adv;
    }
    Bytes *r = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

static Str *tbl_decode(VM &vm, const uint8_t *p, uint32_t n, EncKind k, Str *encName, ErrMode em) {
    const MbTable *t = tbl_of(k);
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    uint32_t i = 0;
    while (i < n) {
        uint32_t uni, used;
        int ok = (k == ENC_GB18030) ? gb_dec_full(p + i, n - i, &uni, &used) : tbl_dec2(*t, p + i, n - i, &uni, &used);
        if (!ok) {
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
            }
            if (em == ERR_REPLACE)
                utf8_put(sb, vm, 0xFFFD);
            i += used;
            continue;
        }
        utf8_put(sb, vm, uni);
        i += used;
    }
    Str *r = pyl_str_raw(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

#ifdef _WIN32
// ---- Win 路径：经 UTF-16 中转（逐码点循环——非热路径，简单正确优先） ----

static bool cp_no_default_char(uint32_t cp) {
    return (cp >= 50220 && cp <= 50229) || cp == 51932 || cp == 51936 || cp == 54936 || cp == 50273 ||
           (cp >= 57002 && cp <= 57011);
}

// [src, src + n) 整段编码 → 块分配器缓冲。返回 0 成功 / -1 转换失败 / -2 内存不足
static int win_encode_run(VM &vm, uint32_t cp, const wchar_t *src, int n, char **out, int *out_len) {
    *out = nullptr;
    *out_len = 0;
    if (n <= 0) {
        *out = (char *)gc_block_alloc(vm, 1);
        if (!*out)
            return -2;
        (*out)[0] = 0;
        return 0;
    }
    int need = WideCharToMultiByte((UINT)cp, 0, src, n, nullptr, 0, nullptr, nullptr);
    if (need <= 0)
        return -1;
    char *buf = (char *)gc_block_alloc(vm, (size_t)need + 1);
    if (!buf)
        return -2;
    int got = WideCharToMultiByte((UINT)cp, 0, src, n, buf, need, nullptr, nullptr);
    if (got != need) {
        gc_block_free(vm, buf, 0);
        return -1;
    }
    buf[got] = 0;
    *out = buf;
    *out_len = got;
    return 0;
}

// 回译比对：[b, b + n) 解回 UTF-16 后与 [src, src + wn) 逐单元相同 ⇔ 无替换地可映射。解码不带
// MB_ERR_INVALID_CHARS——ISO-2022 族不支持该标志（连合法序列都解不回）
static bool win_roundtrip_eq(VM &vm, uint32_t cp, const char *b, int n, const wchar_t *src, int wn) {
    int bn = MultiByteToWideChar((UINT)cp, 0, b, n, nullptr, 0);
    if (bn != wn)
        return false;
    wchar_t stackbuf[64];
    wchar_t *back = bn <= (int)(sizeof(stackbuf) / sizeof(stackbuf[0]))
                        ? stackbuf
                        : (wchar_t *)gc_block_alloc(vm, sizeof(wchar_t) * (size_t)bn);
    if (!back)
        return false; // 内存不足按"不可映射"处理（调用方转逐码点定位，最坏多报一次错）
    int got = MultiByteToWideChar((UINT)cp, 0, b, n, back, bn);
    bool same = got == wn && memcmp(back, src, sizeof(wchar_t) * (size_t)wn) == 0;
    if (back != stackbuf)
        gc_block_free(vm, back, 0);
    return same;
}

// [b, b + n) 整段解码 → 块分配器的 UTF-16 缓冲。返回 0 成功 / -1 解码失败 / -2 内存不足
static int win_decode_run(VM &vm, uint32_t cp, const char *b, int n, wchar_t **out, int *out_n) {
    *out = nullptr;
    *out_n = 0;
    if (n <= 0) {
        *out = (wchar_t *)gc_block_alloc(vm, sizeof(wchar_t));
        if (!*out)
            return -2;
        return 0;
    }
    int need = MultiByteToWideChar((UINT)cp, 0, b, n, nullptr, 0);
    if (need < 0)
        return -1; // need == 0 = 只含状态切换、不产出字符（合法的空输出）
    wchar_t *buf = (wchar_t *)gc_block_alloc(vm, sizeof(wchar_t) * (size_t)(need ? need : 1));
    if (!buf)
        return -2;
    int got = need ? MultiByteToWideChar((UINT)cp, 0, b, n, buf, need) : 0;
    if (got != need) {
        gc_block_free(vm, buf, 0);
        return -1;
    }
    *out = buf;
    *out_n = got;
    return 0;
}

// ---- 带状态代码页（ISO-2022 族）的解码 ----
// 转义序列跨字节，逐字节切分不成立
static const char kIsoClose[3] = {0x1b, '(', 'B'}; // G0 ← ASCII

// 片段 [c, c + cn) 解码后回译。有效 ⇔ ① 回译 == 片段；②（日文族）回译 == 片段 + 闭合转义（段未闭合——Windows
// 解得对，只是回译会补上闭合）；③（韩 / 中族，片段带前缀时）回译 == 去掉前缀的正文（前缀只是字符集指示、正文是
// ASCII）。且文本不含控制字符。返回 1 / 0 / -2（内存不足）
static int win_stateful_try(VM &vm, uint32_t cp, bool jp, const char *c, uint32_t cn, uint32_t prefix_n, wchar_t **out,
                            int *out_n) {
    *out = nullptr;
    *out_n = 0;
    if (cn == 0)
        return 0;
    if (cn > (uint32_t)INT_MAX - 3u)
        return -2; // (int)cn + 3 不得有符号溢出
    char *buf = (char *)gc_block_alloc(vm, (size_t)cn + 4);
    if (!buf)
        return -2;
    memcpy(buf, c, cn);
    memcpy(buf + cn, kIsoClose, 3);
    wchar_t *w = nullptr;
    int wn = 0;
    int rc = win_decode_run(vm, cp, buf, (int)cn + 3, &w, &wn);
    if (rc != 0) {
        gc_block_free(vm, buf, 0);
        gc_block_free(vm, w, 0);
        return rc == -2 ? -2 : 0;
    }
    bool clean = true; // 空输出合法：纯状态切换的片段（流首的字符集指示）本就不产出字符
    for (int k = 0; k < wn && clean; k++) {
        wchar_t u = w[k];
        if (u < 0x20 && u != '\t' && u != '\n' && u != '\r' && u != '\f' && u != '\b')
            clean = false;
    }
    char *back = nullptr;
    int back_n = 0;
    int erc = clean ? win_encode_run(vm, cp, w, wn, &back, &back_n) : -1;
    int res = erc == -2 ? -2 : 0;
    if (erc == 0) {
        if (back_n == (int)cn && memcmp(back, c, cn) == 0)
            res = 1;
        else if (jp && back_n == (int)cn + 3 && memcmp(back, buf, (size_t)cn + 3) == 0)
            res = 1;
        else if (!jp && prefix_n > 0 && back_n == (int)(cn - prefix_n) &&
                 memcmp(back, c + prefix_n, cn - prefix_n) == 0)
            res = 1;
        else if (wn == 0 && back_n == 0)
            res = 1; // 只含状态切换（坏字节会被换成默认字符，走不到这里）
    }
    gc_block_free(vm, buf, 0);
    gc_block_free(vm, back, 0);
    if (res != 1) {
        gc_block_free(vm, w, 0);
        w = nullptr; // R12：规范 §8 释放后置空
        return res;
    }
    *out = w;
    *out_n = wn;
    return 1;
}

struct RawPtrOwner {
    VM *vm;
    void *p;
    ~RawPtrOwner() {
        if (p)
            gc_block_free(*vm, p, 0);
    }
};

static Bytes *win_encode(VM &vm, Str *s, uint32_t cp, Str *encName, ErrMode em) {
    // 单元计数与 API 的 int 长度域：> INT_MAX 会溢出（s->len 上限 4G-1；审计-11 M9）
    if (s->len > (uint32_t)INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "string too large for code page conversion");
    size_t cap = s->len ? s->len : 1;
    wchar_t *w = (wchar_t *)gc_block_alloc(vm, sizeof(wchar_t) * cap);
    uint32_t *u8s = (uint32_t *)gc_block_alloc(vm, sizeof(uint32_t) * cap); // 各单元所属码点的起始字节（异常 position 用）
    if (!w || !u8s) {
        gc_block_free(vm, w, 0);
        gc_block_free(vm, u8s, 0);
        pyl_error(vm, EXC_MEMORY, "out of memory (win path transcode)");
    }
    RawPtrOwner ow{&vm, w};
    RawPtrOwner ou8{&vm, u8s};
    int wn = 0;
    for (uint32_t p = 0; p < s->len;) {
        uint32_t adv = 0;
        uint32_t uni = utf8_get((const uint8_t *)s->data + p, s->len - p, &adv);
        if (adv == 0 || adv > s->len - p)
            break; // utf8_get 恒保证 1 <= adv <= avail——防御
        if (uni >= 0x10000) {
            u8s[wn] = p;
            w[wn++] = (wchar_t)(0xD800 + ((uni - 0x10000) >> 10));
            u8s[wn] = p;
            w[wn++] = (wchar_t)(0xDC00 + ((uni - 0x10000) & 0x3FF));
        } else {
            u8s[wn] = p;
            w[wn++] = (wchar_t)uni; // 容错解出的 U+FFFD / 孤立代理项原样交给 W2MB 按结果判定
        }
        p += adv;
    }
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb);         // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    auto unit_len = [&](int i) { // i 处码点占几个 UTF-16 单元（代理对算一个）
        return (w[i] >= 0xD800 && w[i] <= 0xDBFF && i + 1 < wn && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) ? 2 : 1;
    };
    auto mappable_at = [&](int i) { // 码点 i 在该代码页下能否无替换地编码（编码后回译一致）。
        char *one = nullptr;        // 探测缓冲很小，内存不足时按"不可映射"处理，段转换处再报内存不足
        int one_n = 0;
        bool ok = win_encode_run(vm, cp, w + i, unit_len(i), &one, &one_n) == 0 &&
                  win_roundtrip_eq(vm, cp, one, one_n, w + i, unit_len(i));
        gc_block_free(vm, one, 0);
        return ok;
    };
    auto put_cp_ref = [&](int i) { // 不可映射码点 → "&#NNN;"（代理对先合并）
        uint32_t cpv = (uint32_t)w[i];
        if (unit_len(i) == 2)
            cpv = 0x10000u + (((uint32_t)w[i] - 0xD800u) << 10) + ((uint32_t)w[i + 1] - 0xDC00u);
        put_charref(sb, vm, cpv);
    };
    // 带状态代码页分支的临时缓冲（函数作用域统一登记：两个清理出口一并释放）
    char *whole = nullptr; // 整段转换的结果
    wchar_t *w2 = nullptr; // ignore：紧凑后的可映射码点
    char *run = nullptr;   // 段转换的结果
    RawPtrOwner owhole{&vm, nullptr};
    RawPtrOwner ow2{&vm, nullptr};
    RawPtrOwner orun{&vm, nullptr};
    auto fail_enc = [&](int i) { // 严格模式的异常（位置 = 该码点的起始字节；先取出再释放）
        uint32_t at = u8s[i];
        owhole.p = nullptr;
        ow2.p = nullptr;
        orun.p = nullptr;
        ow.p = nullptr;
        ou8.p = nullptr;
        gc_block_free(vm, whole, 0);
        gc_block_free(vm, w2, 0);
        gc_block_free(vm, run, 0);
        gc_block_free(vm, w, 0);
        gc_block_free(vm, u8s, 0);
        sb.free_buf(vm);
        codec_err(vm, EXC_UNICODE_ENC, encName, "encode character", at);
    };
    auto fail_oom = [&]() {
        owhole.p = nullptr;
        ow2.p = nullptr;
        orun.p = nullptr;
        ow.p = nullptr;
        ou8.p = nullptr;
        gc_block_free(vm, whole, 0);
        gc_block_free(vm, w2, 0);
        gc_block_free(vm, run, 0);
        gc_block_free(vm, w, 0);
        gc_block_free(vm, u8s, 0);
        sb.free_buf(vm);
        pyl_error(vm, EXC_MEMORY, "out of memory (win path transcode)");
    };
    if (cp_no_default_char(cp)) {
        int whole_n = 0;
        int rc = win_encode_run(vm, cp, w, wn, &whole, &whole_n);
        owhole.p = whole;
        if (rc == -2)
            fail_oom();
        if (rc == 0 && win_roundtrip_eq(vm, cp, whole, whole_n, w, wn)) {
            sb.put(vm, whole, (uint32_t)whole_n); // 最常见：整串都可映射——输出即一次整段转换的结果
        } else {
            // 整段回译不一致：含不可映射的字符，逐码点判定
            int first_bad = -1;
            for (int i = 0; i < wn && first_bad < 0; i += unit_len(i))
                if (!mappable_at(i))
                    first_bad = i;
            if (first_bad < 0) {
                // 每个码点单独都能映射、只是整段回译不一致（系统转换的上下文差异）：以整段结果为准
                if (whole)
                    sb.put(vm, whole, (uint32_t)whole_n);
            } else if (em == ERR_STRICT) {
                fail_enc(first_bad);
            } else if (em == ERR_IGNORE) {
                // ignore：可映射的码点紧凑成一个整段再转换——被忽略字符两侧的字符同属一段转义序列（CPython 同此）
                int n2 = 0;
                for (int i = 0; i < wn; i += unit_len(i))
                    if (mappable_at(i))
                        n2 += unit_len(i);
                w2 = (wchar_t *)gc_block_alloc(vm, sizeof(wchar_t) * (size_t)(n2 ? n2 : 1));
                ow2.p = w2;
                if (!w2)
                    fail_oom();
                int k = 0;
                for (int i = 0; i < wn; i += unit_len(i)) {
                    if (mappable_at(i)) {
                        memcpy(w2 + k, w + i, sizeof(wchar_t) * (size_t)unit_len(i));
                        k += unit_len(i);
                    }
                }
                int run_n = 0;
                int rrc = win_encode_run(vm, cp, w2, k, &run, &run_n);
                orun.p = run;
                if (rrc == -2)
                    fail_oom();
                if (run)
                    sb.put(vm, run, (uint32_t)run_n);
                orun.p = nullptr;
                gc_block_free(vm, run, 0);
                run = nullptr; // R12：规范 §8 释放后置空
                ow2.p = nullptr;
                gc_block_free(vm, w2, 0);
                w2 = nullptr; // R12：规范 §8 释放后置空
            } else {
                // replace：'?' 两侧各自成段；可映射的连续段整段转换（保住转义序列的紧凑形态）
                int i = 0;
                while (i < wn) {
                    if (!mappable_at(i)) {
                        if (em == ERR_XMLCHARREF)
                            put_cp_ref(i);
                        else
                            sb.putc1(vm, '?');
                        i += unit_len(i);
                        continue;
                    }
                    int j = i + unit_len(i);
                    while (j < wn && mappable_at(j))
                        j += unit_len(j);
                    int run_n = 0;
                    int rrc = win_encode_run(vm, cp, w + i, j - i, &run, &run_n);
                    orun.p = run;
                    if (rrc == -2)
                        fail_oom();
                    if (run)
                        sb.put(vm, run, (uint32_t)run_n);
                    orun.p = nullptr;
                    gc_block_free(vm, run, 0);
                    run = nullptr; // R12：规范 §8 释放后置空
                    i = j;
                }
            }
        }
        owhole.p = nullptr;
        gc_block_free(vm, whole, 0);
        whole = nullptr; // R12：规范 §8 释放后置空
    } else {
        // 其余代码页：lpUsedDefaultChar 可用，逐码点转换即可判定可映射
        for (int i = 0; i < wn;) {
            int ulen = unit_len(i);
            char mb[8];
            BOOL usedDef = FALSE;
            int m = WideCharToMultiByte((UINT)cp, 0, w + i, ulen, mb, sizeof mb, nullptr, &usedDef);
            if (m <= 0 || usedDef) { // 不可映射（W2MB 失败或落入默认替换字符）
                if (em == ERR_STRICT)
                    fail_enc(i);
                if (em == ERR_REPLACE) {
                    mb[0] = '?';
                    m = 1;
                } else if (em == ERR_XMLCHARREF) {
                    uint32_t cpv = (uint32_t)w[i];
                    if (ulen == 2)
                        cpv = 0x10000u + (((uint32_t)w[i] - 0xD800u) << 10) + ((uint32_t)w[i + 1] - 0xDC00u);
                    put_charref(sb, vm, cpv);
                    i += ulen;
                    continue;
                } else {
                    i += ulen;
                    continue;
                } // ignore
            }
            sb.put(vm, mb, (uint32_t)m);
            i += ulen;
        }
    }
    ow.p = nullptr;
    gc_block_free(vm, w, 0);
    w = nullptr; // R12：规范 §8 释放后置空
    ou8.p = nullptr;
    gc_block_free(vm, u8s, 0);
    u8s = nullptr; // R12：规范 §8 释放后置空
    Bytes *r = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

// 带状态代码页的解码（设计见上）。严格模式的 position = 出错字节的偏移
static Str *win_stateful_decode(VM &vm, const uint8_t *p, uint32_t n, uint32_t cp, Str *encName, ErrMode em) {
    if (n > (uint32_t)INT_MAX) // 解码后的 UTF-16 单元计数与闭包 int 下标同域（审计-11 M9）
        pyl_error(vm, EXC_OVERFLOW, "input too large for code page conversion");
    const bool jp = cp >= 50220 && cp <= 50222; // 日文族：G0 切换；韩 / 中族：G1 + SO / SI
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    auto oom = [&]() {
        sb.free_buf(vm);
        pyl_error(vm, EXC_MEMORY, "out of memory (win path transcode)");
    };
    auto bad = [&](uint32_t at) { // 非法字节：严格模式抛错；replace 补 U+FFFD；ignore 跳过
        if (em == ERR_STRICT) {
            sb.free_buf(vm);
            codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", at);
        }
        if (em == ERR_REPLACE)
            utf8_put(sb, vm, 0xFFFD);
    };
    // 续解前缀：日文族 = 非 ASCII 字符集的指示；韩 / 中族 = G1 指示（移位态再加 SO）
    char carry[8];
    uint32_t carry_n = 0;
    char g1[4]; // 韩 / 中族：最近一次 ESC $ ) F
    uint32_t g1_n = 0;
    bool shifted = false;
    char mode[4]; // 日文族：最近一次非 ASCII 字符集的指示（ASCII / Roman 指示把它清空）
    uint32_t mode_n = 0;
    // 试解 [from, from + len)（前面拼上续解前缀）。有效且 emit 时把文本追加到 sb。返回 1 / 0 / -2
    auto attempt = [&](uint32_t from, uint32_t len, bool emit) {
        size_t cn = (size_t)carry_n + len;
        if (cn > 0xFFFFFFFFu)
            oom(); // uint32 加法回绕会 malloc 偏小后 memcpy 溢出（审计-11 M9）
        char *piece = (char *)gc_block_alloc(vm, cn + 4);
        if (!piece)
            oom();
        memcpy(piece, carry, carry_n);
        memcpy(piece + carry_n, p + from, len);
        wchar_t *w = nullptr;
        int wn = 0;
        int rc = win_stateful_try(vm, cp, jp, piece, (uint32_t)cn, carry_n, &w, &wn);
        gc_block_free(vm, piece, 0);
        piece = nullptr; // R12：规范 §8 释放后置空
        if (rc == -2) {
            gc_block_free(vm, w, 0);
            w = nullptr; // R12：规范 §8 释放后置空
            oom();
        }
        if (rc == 1 && emit) {
            RawPtrOwner ow{&vm, w};
            for (int k = 0; k < wn; k++) {
                uint32_t cpv = (uint32_t)w[k];
                if (w[k] >= 0xD800 && w[k] <= 0xDBFF && k + 1 < wn && w[k + 1] >= 0xDC00 && w[k + 1] <= 0xDFFF) {
                    cpv = 0x10000 + (((w[k] - 0xD800) << 10) | (w[k + 1] - 0xDC00));
                    k++;
                }
                utf8_put(sb, vm, cpv);
            }
            ow.p = nullptr;
        }
        gc_block_free(vm, w, 0);
        return rc;
    };
    // 扫一段已确认有效的字节，更新续解状态。转义序列 3 或 4 字节（ESC 后接 "$" 与 " * +" 之一为 4）
    auto scan_state = [&](uint32_t from, uint32_t to) {
        for (uint32_t i = from; i < to;) {
            uint8_t b = p[i];
            if (b == 0x1b) {
                uint32_t el = (i + 2 < to && p[i + 1] == '$' &&
                               (p[i + 2] == '(' || p[i + 2] == ')' || p[i + 2] == '*' || p[i + 2] == '+'))
                                  ? 4
                                  : 3;
                if (i + el > to)
                    break; // 残缺的转义：后面的错误处理会用到
                if (el == 4 && p[i + 2] == ')') {
                    memcpy(g1, p + i, 4);
                    g1_n = 4;
                }
                if (p[i + 1] == '(' && (p[i + 2] == 'B' || p[i + 2] == 'J'))
                    mode_n = 0; // ← ASCII / Roman
                else {
                    memcpy(mode, p + i, el);
                    mode_n = el;
                }
                i += el;
            } else if (b == 0x0e) {
                shifted = true;
                i++;
            } else if (b == 0x0f) {
                shifted = false;
                i++;
            } else {
                i++;
            }
        }
    };
    auto set_carry_mid = [&]() { // 段内续解（坏字节之后，仍在同一模式里）
        if (jp) {
            memcpy(carry, mode, mode_n);
            carry_n = mode_n;
        } else {
            memcpy(carry, g1, g1_n);
            carry_n = g1_n;
            if (shifted)
                carry[carry_n++] = 0x0e;
        }
    };
    uint32_t pos = 0;
    bool fast = true; // 只在起点试整个余量（全有效的输入一步到位）
    while (pos < n) {
        if (fast && attempt(pos, n - pos, true) == 1)
            break;
        fast = false;
        uint32_t seg_end = pos + 1; // 本段到下一个控制字节之前（起点自身若是控制字节，算在本段开头）
        while (seg_end < n && p[seg_end] != 0x1b && p[seg_end] != 0x0e && p[seg_end] != 0x0f)
            seg_end++;
        uint32_t lim = seg_end - pos;
        // 指数探测上界：坏字节密集时把"整段尝试"从 O(剩余长度) 降为 O(常数)，
        // 避免每个坏字节都复制/转码整个剩余段（O(n²)）。命中长度在字符边界内二分即可。
        if (lim > 256) {
            uint32_t k = 0;
            while (k < lim) {
                uint32_t nxt = k == 0 ? 256 : (k * 2 < lim ? k * 2 : lim);
                if (attempt(pos, nxt, false) == 1) {
                    k = nxt;
                    if (k == lim)
                        break;
                } else {
                    lim = nxt; // 上界：最大有效前缀 ≤ nxt
                    break;
                }
            }
        }
        if (attempt(pos, lim, true) == 1) {
            scan_state(pos, pos + lim);
            pos += lim;
            // 段边界续解：下一字节是控制字节。日文族自带模式切换、不需前缀；韩 / 中族后续的 SO 要靠 G1 指示
            if (!jp || pos < seg_end)
                set_carry_mid();
            continue;
        }
        // 段内有错：找最大有效前缀。
        auto probe_near = [&](uint32_t m, uint32_t lo_excl, uint32_t hi_excl) -> uint32_t {
            if (m > lo_excl && m < hi_excl && attempt(pos, m, false) == 1)
                return m;
            for (uint32_t d = 1; d <= 3; d++) {
                if (m + d < hi_excl && attempt(pos, m + d, false) == 1)
                    return m + d;
            }
            for (uint32_t d = 1; d <= 3; d++) {
                if (m > d + lo_excl && attempt(pos, m - d, false) == 1)
                    return m - d;
            }
            return 0;
        };
        uint32_t j = 0;
        for (uint32_t step = lim / 2; step >= 1; step >>= 1) {
            uint32_t hit = probe_near(step, 0, lim);
            if (hit) {
                j = hit;
                break;
            }
        }
        if (j == 0) {
            for (uint32_t i = 1; i <= (lim < 16 ? lim : 16); i++)
                if (attempt(pos, i, false) == 1) {
                    j = i;
                    break;
                }
        } else {
            uint32_t hi = j * 2 < lim ? j * 2 : lim; // 已知无效或段尾
            while (hi - j > 1) {
                uint32_t mid = j + (hi - j) / 2;
                uint32_t hit = probe_near(mid, j, hi);
                if (hit)
                    j = hit;
                else
                    hi = mid;
            }
            uint32_t tail_max = j + 16 < lim ? j + 16 : lim;
            for (uint32_t k = j + 1; k <= tail_max; k++)
                if (attempt(pos, k, false) == 1)
                    j = k;
        }
        if (j == 0) { // 段首字节非法（或孤立残缺）：跳过它，续解前缀不变
            bad(pos);
            pos += 1;
            continue;
        }
        attempt(pos, j, true); // 有效前缀
        scan_state(pos, pos + j);
        set_carry_mid();
        bad(pos + j); // 紧随其后的就是坏字节
        pos += j + 1;
    }
    Str *r = pyl_str_raw(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

static Str *win_decode(VM &vm, const uint8_t *p, uint32_t n, uint32_t cp, Str *encName, ErrMode em) {
    if (cp_no_default_char(cp)) // 带状态代码页：整段解码 + 回译比对（逐字节切分对转义序列不成立）
        return win_stateful_decode(vm, p, n, cp, encName, em);
    // 逐序列：MB2WC + MB_ERR_INVALID_CHARS（单/双字节序列探测——IsDBCSLeadByteEx 判 lead）
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    uint32_t i = 0;
    while (i < n) {
        uint8_t b = p[i];
        int seqlen;
        if (cp == 54936 && b >= 0x81 && b <= 0xFE && i + 1 < n && p[i + 1] >= 0x30 && p[i + 1] <= 0x39) {
            // GB18030 四字节序列（b2/b4 为 0x30-0x39 十进制位）
            seqlen =
                (i + 3 < n && p[i + 2] >= 0x81 && p[i + 2] <= 0xFE && p[i + 3] >= 0x30 && p[i + 3] <= 0x39) ? 4 : 1;
        } else {
            seqlen = IsDBCSLeadByteEx((UINT)cp, b) ? 2 : 1;
            if (i + seqlen > n)
                seqlen = 1; // 尾部残缺按 1 字节处理
        }
        wchar_t w[2];
        int wn2 = MultiByteToWideChar((UINT)cp, MB_ERR_INVALID_CHARS, (const char *)p + i, seqlen, w, 2);
        if (wn2 <= 0) {
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
            }
            if (em == ERR_REPLACE)
                utf8_put(sb, vm, 0xFFFD);
            // 解码失败按 1 字节推进（不得跳整段 seqlen 吞掉后续合法尾字节；M21）
            i += 1;
            continue;
        }
        for (int j = 0; j < wn2; j++) {
            uint32_t cpv = (uint32_t)w[j];
            if (w[j] >= 0xD800 && w[j] <= 0xDBFF && j + 1 < wn2 && w[j + 1] >= 0xDC00 && w[j + 1] <= 0xDFFF) {
                cpv = 0x10000 + (((w[j] - 0xD800) << 10) | (w[j + 1] - 0xDC00));
                j++;
            }
            if (cpv >= 0xD800 && cpv <= 0xDFFF) { // 孤立代理项不得写进 str（审计-11 M9）
                if (em == ERR_STRICT) {
                    sb.free_buf(vm);
                    codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
                }
                if (em == ERR_REPLACE)
                    utf8_put(sb, vm, 0xFFFD); // ignore/surrogatepass 丢弃
                continue;
            }
            utf8_put(sb, vm, cpv);
        }
        i += seqlen;
    }
    Str *r = pyl_str_raw(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}
#else
// POSIX：iconv 不认的 CPython 别名补试一次
static const char *posix_iconv_alias(Str *enc, char *buf, uint32_t cap) {
    norm_name(enc, buf, cap);
    if (strncmp(buf, "iso2022", 7) == 0) {
        size_t n = strlen(buf);
        if (n + 1 < cap) {
            memmove(buf + 4, buf + 3, n - 3 + 1);
            buf[3] = '-';
        }
    }
    return buf;
}
// ---- POSIX 路径：iconv（返回 nullptr = 转换器不可用 → 上层走表/报 LookupError） ----
// H14：异常时销毁（iconv_close / StrBuf free_buf）；正常出口同样走析构（幂等）
struct IconvAuto {
    iconv_t cd;
    ~IconvAuto() {
        if (cd != (iconv_t)-1)
            iconv_close(cd);
    }
};
static Bytes *iconv_encode(VM &vm, Str *s, const char *enc, Str *encName, ErrMode em) {
    iconv_t cd = iconv_open(enc, "UTF-8");
    if (cd == (iconv_t)-1) {
        char alt[32];
        cd = iconv_open(posix_iconv_alias(encName, alt, sizeof alt), "UTF-8");
    }
    if (cd == (iconv_t)-1)
        return nullptr;
    IconvAuto ia{cd};
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    char *in = (char *)s->data;
    size_t inleft = s->len;
    char out[64];
    uint32_t consumed = 0; // 输入字节偏移（异常 position）
    while (inleft > 0) {
        char *outp = out;
        size_t outleft = sizeof out;
        size_t r = iconv(cd, &in, &inleft, &outp, &outleft);
        int saved_errno = errno;
        consumed = (uint32_t)(s->len - inleft); // 成功转换的字节也要计入报错位置
        sb.put(vm, out, sizeof out - outleft);
        if (r != (size_t)-1)
            continue;
        if (saved_errno == EILSEQ) {
            if (em == ERR_STRICT) {
                codec_err(vm, EXC_UNICODE_ENC, encName, "encode character", consumed);
            }
            size_t skip = 1;
            unsigned char lead = (unsigned char)*in;
            if (lead >= 0xC0 && lead < 0xE0)
                skip = 2;
            else if (lead >= 0xE0 && lead < 0xF0)
                skip = 3;
            else if (lead >= 0xF0 && lead < 0xF8)
                skip = 4;
            if (skip > inleft)
                skip = inleft;
            if (em == ERR_REPLACE || em == ERR_XMLCHARREF) {
                // 先冲刷状态转换器的 shift 序列（'?' / 字符引用均为 ASCII，但仍保持转换器状态干净）
                char *ro = out;
                size_t rl = sizeof out;
                if (iconv(cd, nullptr, nullptr, &ro, &rl) != (size_t)-1)
                    sb.put(vm, out, sizeof out - rl);
                if (em == ERR_REPLACE) {
                    sb.putc1(vm, '?');
                } else {
                    uint32_t cadv = 0;
                    uint32_t cbad = utf8_get((const uint8_t *)in, (uint32_t)inleft, &cadv);
                    if (cadv > 0 && cadv <= inleft)
                        skip = cadv;
                    put_charref(sb, vm, cbad ? cbad : 0xFFFDu);
                }
            }
            in += skip;
            inleft -= skip;
            consumed += (uint32_t)skip;
            continue;
        }
        if (saved_errno == E2BIG && outleft != sizeof out)
            continue;
        break; // EINVAL = 截断，交由结尾
    }
    if (inleft > 0) {
        if (em == ERR_STRICT) {
            codec_err(vm, EXC_UNICODE_ENC, encName, "incomplete sequence", consumed);
        }
        if (em == ERR_REPLACE)
            sb.putc1(vm, '?');
    }
    { // 冲刷状态转换器（shift 序列）
        char *outp = out;
        size_t outleft = sizeof out;
        if (iconv(cd, nullptr, nullptr, &outp, &outleft) != (size_t)-1)
            sb.put(vm, out, sizeof out - outleft);
    }
    Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return b;
}

static Str *iconv_decode(VM &vm, const uint8_t *p, uint32_t n, const char *enc, Str *encName, ErrMode em) {
    iconv_t cd = iconv_open("UTF-8", enc);
    if (cd == (iconv_t)-1) {
        char alt[32];
        cd = iconv_open("UTF-8", posix_iconv_alias(encName, alt, sizeof alt));
    }
    if (cd == (iconv_t)-1)
        return nullptr;
    IconvAuto ia{cd};
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    char *in = (char *)p;
    size_t inleft = n;
    char out[64];
    uint32_t consumed = 0;
    while (inleft > 0) {
        char *outp = out;
        size_t outleft = sizeof out;
        size_t r = iconv(cd, &in, &inleft, &outp, &outleft);
        int saved_errno = errno;
        consumed = (uint32_t)(n - inleft); // 同上：成功段计入位置
        sb.put(vm, out, sizeof out - outleft);
        if (r != (size_t)-1)
            continue;
        if (saved_errno == EILSEQ) {
            if (em == ERR_STRICT) {
                codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", consumed);
            }
            if (em == ERR_REPLACE)
                utf8_put(sb, vm, 0xFFFD);
            in++;
            inleft--;
            consumed++;
            continue;
        }
        // BIG = 缓冲写满，换一块接着转
        if (saved_errno == E2BIG && outleft != sizeof out)
            continue;
        break; // EINVAL 截断：strict 在此按对齐 CPython 抛错
    }
    if (inleft > 0 && em == ERR_STRICT) { // 剩余截断序列
        codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", consumed);
    }
    if (inleft > 0 && em == ERR_REPLACE)
        utf8_put(sb, vm, 0xFFFD);
    Str *s2 = pyl_str_raw(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return s2;
}
#endif

// ---- 手写族：变形 UTF 与单字节集 ----
static void put16(StrBuf &sb, VM &vm, uint32_t v, bool be) {
    if (be) {
        sb.putc1(vm, (char)(v >> 8));
        sb.putc1(vm, (char)v);
    } else {
        sb.putc1(vm, (char)v);
        sb.putc1(vm, (char)(v >> 8));
    }
}
static void put32(StrBuf &sb, VM &vm, uint32_t v, bool be) {
    if (be) {
        sb.putc1(vm, (char)(v >> 24));
        sb.putc1(vm, (char)(v >> 16));
        sb.putc1(vm, (char)(v >> 8));
        sb.putc1(vm, (char)v);
    } else {
        sb.putc1(vm, (char)v);
        sb.putc1(vm, (char)(v >> 8));
        sb.putc1(vm, (char)(v >> 16));
        sb.putc1(vm, (char)(v >> 24));
    }
}

static Bytes *enc_utf16(VM &vm, Str *s, bool be, bool bom) {
    if ((s->h.marked & GC_ASCII) && s->len >= 16) {
        const size_t off = bom ? 2 : 0;
        const size_t total = off + (size_t)s->len * 2;
        if (total > 0x7FFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "bytes too large");
        Bytes *r = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + total);
        r->len = (uint32_t)total;
        r->hash = 0;
        if (bom) {
            r->data[0] = be ? (char)0xFE : (char)0xFF;
            r->data[1] = be ? (char)0xFF : (char)0xFE;
        }
        ::pyl::simd::utf8_to_utf16_ascii(s->data, s->len, (uint16_t *)(r->data + off), be);
        return r;
    }
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    if (bom)
        put16(sb, vm, 0xFEFF, be);
    uint32_t i = 0;
    while (i < s->len) {
        uint32_t adv, cp = utf8_get((const uint8_t *)s->data + i, s->len - i, &adv);
        if (cp < 0x10000)
            put16(sb, vm, cp, be);
        else { // 代理对
            cp -= 0x10000;
            put16(sb, vm, 0xD800 | (cp >> 10), be);
            put16(sb, vm, 0xDC00 | (cp & 0x3FF), be);
        }
        i += adv;
    }
    Bytes *r = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

static Bytes *enc_utf32(VM &vm, Str *s, bool be, bool bom) {
    if ((s->h.marked & GC_ASCII) && s->len >= 16) {
        const size_t off = bom ? 4 : 0;
        const size_t total = off + (size_t)s->len * 4;
        if (total > 0x7FFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "bytes too large");
        Bytes *r = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + total);
        r->len = (uint32_t)total;
        r->hash = 0;
        if (bom) {
            if (be) {
                r->data[0] = 0; r->data[1] = 0; r->data[2] = (char)0xFE; r->data[3] = (char)0xFF;
            } else {
                r->data[0] = (char)0xFF; r->data[1] = (char)0xFE; r->data[2] = 0; r->data[3] = 0;
            }
        }
        ::pyl::simd::utf8_to_utf32_ascii(s->data, s->len, (uint32_t *)(r->data + off), be);
        return r;
    }
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    if (bom)
        put32(sb, vm, 0xFEFF, be);
    uint32_t i = 0;
    while (i < s->len) {
        uint32_t adv, cp = utf8_get((const uint8_t *)s->data + i, s->len - i, &adv);
        put32(sb, vm, cp, be);
        i += adv;
    }
    Bytes *r = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

// utf-16 解码：BOM 仅无后缀名时剥离（'-le'/'-be' 后缀遇 BOM 作 ZWNBSP，同 CPython）
static Str *dec_utf16(VM &vm, const uint8_t *p, uint32_t n, bool be, bool allowBom, Str *encName, ErrMode em) {
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    uint32_t i = 0;
    if (allowBom && n >= 2 && p[0] == 0xFF && p[1] == 0xFE) {
        be = false;
        i = 2;
    } else if (allowBom && n >= 2 && p[0] == 0xFE && p[1] == 0xFF) {
        be = true;
        i = 2;
    }
    auto u16 = [&](uint32_t at) {
        return be ? (uint32_t)((p[at] << 8) | p[at + 1]) : (uint32_t)((p[at + 1] << 8) | p[at]);
    };
    while (i + 1 < n) {
        if (!be && n - i >= 32 && (((uintptr_t)(p + i)) & 1u) == 0) {
            char tmp[256];
            uint32_t avail_units = (n - i) / 2;
            if (avail_units > 256)
                avail_units = 256;
            size_t got = ::pyl::simd::utf16_to_utf8_ascii((const uint16_t *)(p + i), avail_units, tmp, false);
            if (got > 0) {
                sb.put(vm, tmp, (uint32_t)got);
                i += (uint32_t)got * 2;
                continue;
            }
        }
        uint32_t u = u16(i);
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 3 < n) {
                uint32_t lo = u16(i + 2);
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    utf8_put(sb, vm, 0x10000 + (((u - 0xD800) << 10) | (lo - 0xDC00)));
                    i += 4;
                    continue;
                }
            }
            // 孤立高代理 / 截断
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
            }
            if (em == ERR_REPLACE)
                utf8_put(sb, vm, 0xFFFD);
            i += 2;
            continue;
        }
        if (u >= 0xDC00 && u <= 0xDFFF) { // 孤立低代理
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
            }
            if (em == ERR_REPLACE)
                utf8_put(sb, vm, 0xFFFD);
            i += 2;
            continue;
        }
        utf8_put(sb, vm, u);
        i += 2;
    }
    if ((n - i) & 1) { // 奇字节残尾
        if (em == ERR_STRICT) {
            sb.free_buf(vm);
            codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
        }
        if (em == ERR_REPLACE)
            utf8_put(sb, vm, 0xFFFD);
    }
    Str *r = pyl_str_raw(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

static Str *dec_utf32(VM &vm, const uint8_t *p, uint32_t n, bool be, bool allowBom, Str *encName, ErrMode em) {
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    uint32_t i = 0;
    if (allowBom && n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0xFE && p[3] == 0xFF) {
        be = true;
        i = 4;
    } else if (allowBom && n >= 4 && p[0] == 0xFF && p[1] == 0xFE && p[2] == 0 && p[3] == 0) {
        be = false;
        i = 4;
    }
    auto u32 = [&](uint32_t at) {
        return be ? ((uint32_t)p[at] << 24) | ((uint32_t)p[at + 1] << 16) | ((uint32_t)p[at + 2] << 8) | p[at + 3]
                  : ((uint32_t)p[at + 3] << 24) | ((uint32_t)p[at + 2] << 16) | ((uint32_t)p[at + 1] << 8) | p[at];
    };
    while (i + 3 < n) {
        uint32_t u = u32(i);
        if (u > 0x10FFFF || (u >= 0xD800 && u <= 0xDFFF)) {
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
            }
            if (em == ERR_REPLACE)
                u = 0xFFFD;
            else {
                i += 4;
                continue;
            }
        }
        utf8_put(sb, vm, u);
        i += 4;
    }
    if ((n - i) >= 1) { // 非 4 倍数残尾
        if (em == ERR_STRICT) {
            sb.free_buf(vm);
            codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
        }
        if (em == ERR_REPLACE)
            utf8_put(sb, vm, 0xFFFD);
    }
    Str *r = pyl_str_raw(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

static Bytes *enc_ascii_latin(VM &vm, Str *s, bool latin, Str *encName, ErrMode em) {
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    uint32_t i = 0;
    while (i < s->len) {
        uint32_t adv, cp = utf8_get((const uint8_t *)s->data + i, s->len - i, &adv);
        if (cp < 0x80 || (latin && cp <= 0xFF))
            sb.putc1(vm, (char)cp);
        else {
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_ENC, encName, "encode character", i);
            }
            if (em == ERR_REPLACE)
                sb.putc1(vm, '?');
            else if (em == ERR_XMLCHARREF) {
                char ref[16];
                int rn = snprintf(ref, sizeof ref, "&#%u;", cp);
                sb.put(vm, ref, (uint32_t)rn);
            }
        }
        i += adv;
    }
    Bytes *r = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

// 首个 ≥0x80 字节的下标（无则 n）
static uint32_t find_first_nonascii(const uint8_t *p, uint32_t n) {
    return (uint32_t)::pyl::simd::find_first_nonascii((const char *)p, n);
}

static Str *dec_utf8_strict(VM &vm, const uint8_t *p, uint32_t n, Str *encName, ErrMode em) {
    uint32_t a = find_first_nonascii(p, n);
    if (a == n)
        return pyl_str_new_ascii(vm, (const char *)p, n); // 纯 ASCII 快路径：免二次 ASCII 扫描
    if (::pyl::simd::validate_utf8((const char *)p + a, n - a))
        return pyl_str_raw(vm, (const char *)p, n); // 合法 UTF-8 零拷贝校验快路径
    StrBuf sb;
    sb.init();
    SbGuard gsb(vm, sb); // put/收尾分配可 OOM 长跳：登记兜底（长跳时 free_buf）
    if (a)
        sb.put(vm, (const char *)p, a);
    uint32_t i = a;
    while (i < n) {
        if (!(p[i] & 0x80)) { // ASCII 连续段批量拷贝
            uint32_t j = find_first_nonascii(p + i, n - i);
            sb.put(vm, (const char *)(p + i), j);
            i += j;
            continue;
        }
        uint32_t cp, adv;
        if (utf8_next(p + i, n - i, &cp, &adv)) {
            utf8_put(sb, vm, cp);
            i += adv;
        } else {
            if (em == ERR_STRICT) {
                sb.free_buf(vm);
                codec_err(vm, EXC_UNICODE_DEC, encName, "decode byte", i);
            }
            if (em == ERR_REPLACE)
                utf8_put(sb, vm, 0xFFFD);
            i += adv;
        }
    }
    Str *r = pyl_str_raw(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return r;
}

} // namespace

// ---- 公开入口 ----
bool pyl_enc_is_utf8(Str *enc) {
    EncSpec es;
    return enc && enc_lookup(enc, &es) && es.kind == ENC_UTF8;
}
bool pyl_enc_is_ascii(Str *enc) {
    EncSpec es;
    return enc && enc_lookup(enc, &es) && es.kind == ENC_ASCII;
}
Bytes *pyl_codec_encode(VM &vm, Str *s, Str *enc, Str *errors) {
    ErrMode em = parse_errors(vm, errors);
    EncSpec es;
    if (!enc_lookup(enc, &es))
        pyl_error(vm, EXC_LOOKUP, "unknown encoding: %.*s", (int)enc->len, enc->data);
    switch (es.kind) {
    case ENC_UTF8:
        return pyl_new_bytes(vm, s->data, s->len); // str 内部即 UTF-8，零拷贝
    case ENC_UTF16:
        return enc_utf16(vm, s, false, true); // LE + BOM（CPython native 同型）
    case ENC_UTF16LE:
        return enc_utf16(vm, s, false, false);
    case ENC_UTF16BE:
        return enc_utf16(vm, s, true, false);
    case ENC_UTF32:
        return enc_utf32(vm, s, false, true);
    case ENC_UTF32LE:
        return enc_utf32(vm, s, false, false);
    case ENC_UTF32BE:
        return enc_utf32(vm, s, true, false);
    case ENC_ASCII:
        return enc_ascii_latin(vm, s, false, enc, em);
    case ENC_LATIN1:
        return enc_ascii_latin(vm, s, true, enc, em);
    case ENC_GBK:
    case ENC_BIG5:
    case ENC_SJIS: {
#ifdef _WIN32
        static const uint32_t CPS[] = {936, 950, 932};
        return win_encode(vm, s, CPS[es.kind - ENC_GBK], enc, em);
#else
        static const char *ICONV[] = {"GBK", "BIG5", "SHIFT-JIS"};
        if (Bytes *b = iconv_encode(vm, s, ICONV[es.kind - ENC_GBK], enc, em))
            return b;
        return tbl_encode(vm, s, es.kind, enc, em); // biconv/glibc 静态 → 内置表兜底
#endif
    }
    case ENC_GB18030:
        // 恒走内置表（全平台统一）：Win CP 54936 的 WC2MB 对增补平面四字节支持不全，且内置表与 CPython gb18030 完全同源
        return tbl_encode(vm, s, ENC_GB18030, enc, em);
    case ENC_PLATFORM:
#ifdef _WIN32
        return win_encode(vm, s, es.cp, enc, em);
#else
        if (Bytes *b = iconv_encode(vm, s, enc->data, enc, em))
            return b;
        pyl_error(vm, EXC_LOOKUP, "unknown encoding: %.*s", (int)enc->len, enc->data);
#endif
    }
    pyl_error(vm, EXC_VALUE, "unreachable encoding kind");
}

Str *pyl_codec_decode(VM &vm, const uint8_t *p, uint32_t n, Str *enc, Str *errors) {
    ErrMode em = parse_errors(vm, errors);
    EncSpec es;
    if (!enc_lookup(enc, &es))
        pyl_error(vm, EXC_LOOKUP, "unknown encoding: %.*s", (int)enc->len, enc->data);
    switch (es.kind) {
    case ENC_UTF8:
        return dec_utf8_strict(vm, p, n, enc, em);
    case ENC_UTF16:
        return dec_utf16(vm, p, n, false, true, enc, em);
    case ENC_UTF16LE:
        return dec_utf16(vm, p, n, false, false, enc, em);
    case ENC_UTF16BE:
        return dec_utf16(vm, p, n, true, false, enc, em);
    case ENC_UTF32:
        return dec_utf32(vm, p, n, false, true, enc, em);
    case ENC_UTF32LE:
        return dec_utf32(vm, p, n, false, false, enc, em);
    case ENC_UTF32BE:
        return dec_utf32(vm, p, n, true, false, enc, em);
    case ENC_ASCII:
    case ENC_LATIN1: {
        bool latin = es.kind == ENC_LATIN1;
        if (!latin) {
            uint32_t a = find_first_nonascii(p, n);
            if (a == n)
                return pyl_str_new_ascii(vm, (const char *)p, n); // 纯 ASCII 快路径
        }
        if (latin && n >= 16) {
            if ((uint64_t)n * 2 > 0x7FFFFFFFull)
                pyl_error(vm, EXC_OVERFLOW, "string too large");
            StrBuf sb;
            sb.init();
            SbGuard gsb(vm, sb);
            sb.need(vm, n * 2);
            size_t out_n = ::pyl::simd::latin1_to_utf8(p, n, sb.p);
            Str *r = pyl_str_raw(vm, sb.p, (uint32_t)out_n);
            sb.free_buf(vm);
            return r;
        }
        StrBuf sb;
        sb.init();
        SbGuard gsb(vm, sb);
        for (uint32_t i = 0; i < n; i++) {
            if (p[i] < 0x80 || latin)
                utf8_put(sb, vm, p[i]);
            else {
                if (em == ERR_STRICT) {
                    sb.free_buf(vm);
                    codec_err(vm, EXC_UNICODE_DEC, enc, "decode byte", i);
                }
                if (em == ERR_REPLACE)
                    utf8_put(sb, vm, 0xFFFD);
            }
        }
        Str *r = pyl_str_raw(vm, sb.p, sb.len);
        sb.free_buf(vm);
        return r;
    }
    case ENC_GBK:
    case ENC_BIG5:
    case ENC_SJIS: {
#ifdef _WIN32
        static const uint32_t CPS[] = {936, 950, 932};
        return win_decode(vm, p, n, CPS[es.kind - ENC_GBK], enc, em);
#else
        static const char *ICONV[] = {"GBK", "BIG5", "SHIFT-JIS"};
        if (Str *s2 = iconv_decode(vm, p, n, ICONV[es.kind - ENC_GBK], enc, em))
            return s2;
        return tbl_decode(vm, p, n, es.kind, enc, em);
#endif
    }
    case ENC_GB18030:
        return tbl_decode(vm, p, n, ENC_GB18030, enc, em); // 恒内置表（同 encode 侧理由）
    case ENC_PLATFORM:
#ifdef _WIN32
        return win_decode(vm, p, n, es.cp, enc, em);
#else
        if (Str *s2 = iconv_decode(vm, p, n, enc->data, enc, em))
            return s2;
        pyl_error(vm, EXC_LOOKUP, "unknown encoding: %.*s", (int)enc->len, enc->data);
#endif
    }
    pyl_error(vm, EXC_VALUE, "unreachable encoding kind");
}

// ---- 内置表探针（恒走表，绕过平台 API——单测/诊断锁兜底路径；声明见 tests/test_all.cpp） ----
bool pyl_codec_tbl_dec(Str *enc, const uint8_t *p, uint32_t *uni) {
    char buf[32];
    norm_name(enc, buf, sizeof buf);
    EncKind k;
    if (strcmp(buf, "gbk") == 0)
        k = ENC_GBK;
    else if (strcmp(buf, "big5") == 0)
        k = ENC_BIG5;
    else if (strcmp(buf, "shift-jis") == 0)
        k = ENC_SJIS;
    else if (strcmp(buf, "gb18030") == 0)
        k = ENC_GB18030;
    else
        return false;
    uint32_t used;
    return (k == ENC_GB18030) ? gb_dec_full(p, 4, uni, &used) == 1 && used >= 1
                              : tbl_dec2(*tbl_of(k), p, 2, uni, &used) == 1;
}

bool pyl_codec_tbl_enc(Str *enc, uint32_t uni, uint8_t out[4], int *out_len) {
    char buf[32];
    norm_name(enc, buf, sizeof buf);
    if (strcmp(buf, "gb18030") == 0) {
        if (tbl_enc2(MB_GB2, uni, out, out_len))
            return true;
        uint32_t b4;
        if (gbq_enc(uni, &b4)) {
            out[0] = (uint8_t)(b4 >> 24);
            out[1] = (uint8_t)(b4 >> 16);
            out[2] = (uint8_t)(b4 >> 8);
            out[3] = (uint8_t)b4;
            *out_len = 4;
            return true;
        }
        return false;
    }
    EncKind k;
    if (strcmp(buf, "gbk") == 0)
        k = ENC_GBK;
    else if (strcmp(buf, "big5") == 0)
        k = ENC_BIG5;
    else if (strcmp(buf, "shift-jis") == 0)
        k = ENC_SJIS;
    else
        return false;
    uint8_t t2[2];
    if (!tbl_enc2(*tbl_of(k), uni, t2, out_len))
        return false;
    out[0] = t2[0];
    if (*out_len == 2)
        out[1] = t2[1];
    return true;
}

// ---- 进程边界转码：编码驱动，内部恒 UTF-8 ----
// 系统边界（文件名/环境变量等）↔ pyl str(UTF-8) 的唯一通道

const char *pyl_preferred_encoding() {
    // 进程级缓存：magic static 线程安全幂等，系统值进程内不变
#ifdef _WIN32
    static const std::string name = [] {
        char buf[32];
        snprintf(buf, sizeof buf, "cp%lu", (unsigned long)GetACP());
        return std::string(buf);
    }();
#else
    static const std::string name = [] {
        const char *cs = nl_langinfo(CODESET);
        return (cs && *cs) ? std::string(cs) : std::string("UTF-8");
    }();
#endif
    return name.c_str();
}

// 标准流控制台编码（仅 Windows）：fp 恰为标准 C 流且对应句柄是控制台、代码页非 UTF-8 时返回 "cp<CP>"
// （thread_local 静态缓冲，无分配）；否则 nullptr（UTF-8 语义）。POSIX 恒 nullptr。
const char *pyl_console_stream_encoding(FILE *fp) {
#ifdef _WIN32
    if (!fp)
        return nullptr;
    DWORD which;
    UINT cp;
    if (fp == stdout) {
        which = STD_OUTPUT_HANDLE;
        cp = GetConsoleOutputCP();
    } else if (fp == stderr) {
        which = STD_ERROR_HANDLE;
        cp = GetConsoleOutputCP();
    } else if (fp == stdin) {
        which = STD_INPUT_HANDLE;
        cp = GetConsoleCP();
    } else {
        return nullptr;
    }
    HANDLE h = GetStdHandle(which);
    if (!h || h == INVALID_HANDLE_VALUE)
        return nullptr;
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode))
        return nullptr; // 重定向到文件/管道：保持 UTF-8
    if (cp == 0 || cp == CP_UTF8)
        return nullptr;
    static thread_local char buf[16];
    snprintf(buf, sizeof buf, "cp%u", (unsigned)cp);
    return buf;
#else
    (void)fp;
    return nullptr;
#endif
}

#ifdef _WIN32
// 原始文本写到标准流（错误回溯/提示等不经 File 对象的路径）：控制台代码页非 UTF-8 时 UTF-8→CP 转码，
// 不可映射字符退化为 '?'；不分配 GC、不抛异常。POSIX / 非控制台直接 fwrite。
void pyl_console_fwrite(FILE *fp, const char *s, size_t n) {
    if (n == 0)
        return;
    const char *cn = pyl_console_stream_encoding(fp);
    if (cn) {
        UINT cp = (UINT)strtoul(cn + 2, nullptr, 10);
        size_t done = 0;
        while (done < n) {
            uint32_t chunk = (n - done > 0x7FFFFFFFull) ? 0x7FFFFFFFu : (uint32_t)(n - done);
            int wn = MultiByteToWideChar(CP_UTF8, 0, s + done, (int)chunk, nullptr, 0);
            if (wn <= 0) {
                fwrite(s + done, 1, chunk, fp);
                done += chunk;
                continue;
            }
            std::wstring w((size_t)wn, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s + done, (int)chunk, &w[0], wn);
            int bn = WideCharToMultiByte(cp, 0, &w[0], wn, nullptr, 0, nullptr, nullptr);
            if (bn <= 0) {
                fwrite(s + done, 1, chunk, fp);
                done += chunk;
                continue;
            }
            std::string b((size_t)bn, '\0');
            WideCharToMultiByte(cp, 0, &w[0], wn, &b[0], bn, "?", nullptr);
            fwrite(b.data(), 1, b.size(), fp);
            done += chunk;
        }
        return;
    }
    fwrite(s, 1, n, fp);
}
#else
void pyl_console_fwrite(FILE *fp, const char *s, size_t n) { fwrite(s, 1, n, fp); }
#endif

#ifdef _WIN32
wchar_t *pyl_u8_to_wide(const char *s, uint32_t n) {
    // n > INT_MAX 时 (int)n 为负：-1 会被当成"NUL 结尾串"而越界读（审计-11 M9）
    if (n > (uint32_t)INT_MAX)
        return nullptr;
    int wn = MultiByteToWideChar(CP_UTF8, 0, s, (int)n, nullptr, 0);
    if (wn < 0 || (wn == 0 && n > 0))
        return nullptr;
    wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * ((size_t)wn + 1));
    if (!w)
        return nullptr;
    if (wn > 0)
        MultiByteToWideChar(CP_UTF8, 0, s, (int)n, w, wn);
    w[wn] = 0;
    return w;
}
char *pyl_wide_to_u8(const wchar_t *w, uint32_t wn) {
    if (wn > (uint32_t)INT_MAX)
        return nullptr; // 同上：负值会被当成 NUL 结尾串
    int un = WideCharToMultiByte(CP_UTF8, 0, w, (int)wn, nullptr, 0, nullptr, nullptr);
    if (un < 0 || (un == 0 && wn > 0))
        return nullptr;
    char *u = (char *)malloc((size_t)un + 1);
    if (!u)
        return nullptr;
    if (un > 0)
        WideCharToMultiByte(CP_UTF8, 0, w, (int)wn, u, un, nullptr, nullptr);
    u[un] = 0;
    return u;
}
wchar_t *pyl_acp_to_wide(const char *s) {
    // ACP（如 cp936）→ UTF-16（NUL 结尾）：argv / fopen 直通层的窄路径转 std::filesystem::path 用（见
    // core/fs_path.h）；失败 nullptr 由调用方回退
    int wn = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (wn <= 0)
        return nullptr;
    wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)wn);
    if (!w)
        return nullptr;
    MultiByteToWideChar(CP_ACP, 0, s, -1, w, wn);
    return w;
}
char *pyl_acp_to_u8(const char *s) {
    // ACP → UTF-8（NUL 结尾）：CLI -c 实参与 __file__ 转换同型收编；失败 nullptr 调用方回退原文
    wchar_t *w = pyl_acp_to_wide(s);
    if (!w)
        return nullptr;
    char *u = pyl_wide_to_u8(w, (uint32_t)wcslen(w));
    free(w);
    return u;
}
#else
static bool pref_utf8_like() {
    const char *n = pyl_preferred_encoding();
    return strcmp(n, "UTF-8") == 0 || strcmp(n, "utf8") == 0 || strcmp(n, "utf-8") == 0 ||
           strcmp(n, "ANSI_X3.4-1968") == 0 || strcmp(n, "US-ASCII") == 0;
}
// iconv 尽力转换：EILSEQ 替换 rep、EINVAL 截断保留已转部分（边界层永不抛错挂死）
static char *bconv(const char *s, size_t n, const char *from, const char *to, const char *rep) {
    iconv_t cd = iconv_open(to, from);
    if (cd == (iconv_t)-1)
        return nullptr;
    std::string out;
    char *in = (char *)s;
    size_t inleft = n;
    char buf[256];
    while (inleft > 0) {
        char *outp = buf;
        size_t outleft = sizeof buf;
        size_t r = iconv(cd, &in, &inleft, &outp, &outleft);
        out.append(buf, sizeof buf - outleft);
        if (r != (size_t)-1)
            continue;
        if (errno == EILSEQ) {
            out.append(rep);
            in++;
            inleft--;
            continue;
        }
        if (errno == E2BIG && outleft != sizeof buf)
            continue;
        break; // EINVAL 截断 / 缓冲连一个字符都放不下
    }
    iconv_close(cd);
    char *res = (char *)malloc(out.size() + 1);
    if (!res)
        return nullptr;
    memcpy(res, out.data(), out.size());
    res[out.size()] = 0;
    return res;
}
bool pyl_boundary_is_utf8() { return pref_utf8_like(); }
char *pyl_boundary_to_u8(const char *s, size_t n) {
    return bconv(s, n, pyl_preferred_encoding(), "UTF-8", "\xEF\xBF\xBD");
}
char *pyl_boundary_from_u8(const char *s, size_t n) { return bconv(s, n, "UTF-8", pyl_preferred_encoding(), "?"); }
#endif

} // namespace pyl

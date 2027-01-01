// zlib_mod.cpp — zlib 模块。

#include "../nat_args.h"
#include "../pyl.h"
#include "miniz.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#define PYL_CRC32_PCLMUL 1
#include <immintrin.h>
#endif

namespace pyl {

namespace {

constexpr uint64_t Z_OUT_MAX = 256ull * 1024 * 1024; // 单次解压输出上限（防线）
static uint32_t crc32_slice8(uint32_t crc, const uint8_t *p, size_t n);
static uint32_t crc32_hw(uint32_t crc, const uint8_t *p, size_t n);

// 抛 zlib.error 实例（公共实身 pyl_throw_module_exc；printf 包装留本地）
[[noreturn]] static void zthrow(VM &vm, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pyl_throw_module_exc(vm, "zlib", "error", "zlib: %s", msg);
}

static void z_arg_bytes(VM &vm, Value v, const uint8_t **d, uint32_t *n, const char *who) {
    // memoryview 轮：视图同收（C 连续限定，CPython PyBUF_SIMPLE 同判；released ValueError）
    const uint8_t *p = nullptr; // R12
    if (pyl_buffer_view(vm, v, &p, n)) {
        *d = p;
        return;
    }
    pyl_error(vm, EXC_TYPE, "%s expects bytes-like data", who);
}

// kw 覆盖（位置参缺省时查同名 kw；js_dumps 惯用法）
static void z_opt_int(VM &vm, Handle<Dict> kw, int64_t *out, int nargs, int pos_slot, uint32_t args_base,
                      const char *name, int64_t dflt) {
    *out = dflt;
    if (nargs > pos_slot) {
        if (!v_as_int64(vm, ARG(pos_slot), out))
            pyl_error(vm, EXC_TYPE, "zlib: '%s' must be int", name);
        return;
    }
    if (kw) {
        // z_opt_int 会被同一调用连续使用多次；Handle 槽随 GC 自动更新。
        Value v;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), &v)) {
            if (!v_as_int64(vm, v, out))
                pyl_error(vm, EXC_TYPE, "zlib: '%s' must be int", name);
        }
    }
}

// 流式 inflate：单流（15/-15）或 gzip 成员体（raw），输出进 out
static void z_inflate_stream(VM &vm, const uint8_t *src, size_t n, int wbits, std::string &out, size_t *consumed,
                             std::string *outer_out = nullptr) {
    auto cleanup = [&]() {
        std::string().swap(out);
        if (outer_out)
            std::string().swap(*outer_out);
    };
    mz_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (mz_inflateInit2(&zs, wbits) != MZ_OK) {
        cleanup();
        zthrow(vm, "inflate init failed");
    }
    zs.next_in = const_cast<mz_uint8 *>(src);
    zs.avail_in = (mz_uint32)n;
    char buf[65536];
    // 多成员 gzip：每成员共享外层剩余预算（M40）——避免 peak 叠加到 2×Z_OUT_MAX
    size_t limit = Z_OUT_MAX;
    if (outer_out) {
        if (outer_out->size() > Z_OUT_MAX)
            limit = 0;
        else
            limit = Z_OUT_MAX - outer_out->size();
    }
    bool done = false;
    try {
        while (!done) { // nogc: 解压循环不产 GC 对象，zthrow 只在出错路径
            zs.next_out = (mz_uint8 *)buf;
            zs.avail_out = sizeof(buf);
            int rc = mz_inflate(&zs, MZ_NO_FLUSH);
            size_t produced = sizeof(buf) - zs.avail_out;
            if (out.size() > limit || produced > limit - out.size()) {
                mz_inflateEnd(&zs);
                cleanup();
                zthrow(vm, "decompressed data too large (limit %llu bytes)", (unsigned long long)Z_OUT_MAX);
            }
            out.append(buf, produced);
            if (rc == MZ_STREAM_END) {
                done = true;
            } else if (rc == MZ_OK) {
                if (zs.avail_out == 0)
                    continue;           // 缓冲满：继续扩
                if (zs.avail_in == 0) { // 输入耗尽仍非 STREAM_END：截断
                    mz_inflateEnd(&zs);
                    cleanup();
                    zthrow(vm, "invalid or truncated data");
                }
                continue;
            } else {
                mz_inflateEnd(&zs);
                cleanup();
                zthrow(vm, "invalid or corrupted data (inflate rc=%d)", rc);
            }
        }
    } catch (...) {
        // out.append 抛 std::bad_alloc 时也须释放 mz_stream 与已分配输出（M19）
        mz_inflateEnd(&zs);
        cleanup();
        throw;
    }
    size_t used = n - zs.avail_in; // inflateEnd 前取值（尾部定位用）
    mz_inflateEnd(&zs);
    if (consumed)
        *consumed = used;
}

// gzip 多成员解压（wbits=31 通道）：逐成员头解析 + raw inflate + CRC32/ISIZE 尾校验
static void z_gzip_decompress(VM &vm, const uint8_t *src, size_t n, std::string &out) {
    if (n == 0) // zlib.decompress(b'', 31) / gzip 成员容器：空输入视为截断流（M40；gzip.decompress 外层放行）
        zthrow(vm, "incomplete or truncated stream");
    auto fail_hdr = [&](const char *msg) {
        std::string().swap(out);
        zthrow(vm, "%s", msg);
    };
    size_t pos = 0;
    while (pos < n) { // nogc: 解压循环不产 GC 对象，zthrow 只在出错路径
        // 成员之间的零字节填充：CPython 容忍（gzip.decompress 对每段 unused_data
        // 做 lstrip(b'\0')）。成员后全是 0 即正常结束，不报 trailing garbage。
        if (pos > 0) {
            size_t q = pos;
            while (q < n && src[q] == 0)
                q++;
            if (q == n)
                break;
            pos = q;
        }
        if (n - pos < 18 || src[pos] != 0x1f || src[pos + 1] != 0x8b || src[pos + 2] != 8)
            fail_hdr(pos == 0 ? "not in gzip format" : "trailing garbage after gzip member");
        uint8_t flg = src[pos + 3];
        size_t p = pos + 10; // 魔数2+CM1+FLG1+MTIME4+XFL1+OS1
        if (flg & 4) {       // FEXTRA
            if (n - p < 2)
                fail_hdr("truncated gzip header (FEXTRA)");
            uint32_t xl = src[p] | (src[p + 1] << 8);
            if (n - p < 2 + xl)
                fail_hdr("truncated gzip header (FEXTRA)");
            p += 2 + xl;
        }
        if (flg & 8) { // FNAME（z 终止）
            while (p < n && src[p])
                p++;
            if (p >= n)
                fail_hdr("truncated gzip header (FNAME)");
            p++;
        }
        if (flg & 16) { // FCOMMENT（z 终止）
            while (p < n && src[p])
                p++;
            if (p >= n)
                fail_hdr("truncated gzip header (FCOMMENT)");
            p++;
        }
        if (flg & 2) { // FHCRC
            if (n - p < 2)
                fail_hdr("truncated gzip header (FHCRC)");
            p += 2;
        }
        std::string body;
        size_t consumed = 0;
        z_inflate_stream(vm, src + p, n - p, -15, body, &consumed, &out);
        size_t t = p + consumed;
        // 成员解出之后的任何报错都先放掉 body / out（body 可达 256MB，提前释放避免峰值叠加）
        auto fail = [&](const char *msg) {
            std::string().swap(body);
            std::string().swap(out);
            zthrow(vm, "%s", msg);
        };
        if (n - t < 8)
            fail("truncated gzip trailer");
        uint32_t crc = (uint32_t)src[t] | ((uint32_t)src[t + 1] << 8) | ((uint32_t)src[t + 2] << 16) |
                       ((uint32_t)src[t + 3] << 24);
        uint32_t isize = (uint32_t)src[t + 4] | ((uint32_t)src[t + 5] << 8) | ((uint32_t)src[t + 6] << 16) |
                         ((uint32_t)src[t + 7] << 24);
        if (crc != crc32_hw(0, (const uint8_t *)body.data(), body.size()))
            fail("CRC check failed");
        if (isize != (uint32_t)body.size())
            fail("length check failed");
        if (out.size() > Z_OUT_MAX || body.size() > Z_OUT_MAX - out.size()) {
            std::string().swap(body);
            std::string().swap(out);
            zthrow(vm, "decompressed data too large (limit %llu bytes)", (unsigned long long)Z_OUT_MAX);
        }
        out.append(body);
        pos = t + 8;
    }
}

// ---------------- 模块函数 ----

// raw deflate（flags 由调用方定——窗口尺寸；保守上界起步，失败倍增重试）
static void z_raw_deflate_f(VM &vm, const uint8_t *d, uint32_t dn, mz_uint flags, std::string &out) {
    size_t cap = (size_t)dn + dn / 16 + 4096;
    for (int attempt = 0; attempt < 8; attempt++) {
        uint8_t *buf = (uint8_t *)gc_block_alloc(vm, cap);
        if (!buf)
            pyl_error(vm, EXC_VALUE, "zlib: out of memory");
        size_t got = tdefl_compress_mem_to_mem(buf, cap, d, dn, (int)flags);
        if (got > 0) {
            try {
                out.assign((const char *)buf, got);
            } catch (...) {
                gc_block_free(vm, buf, cap); // std::bad_alloc 路径不得泄漏压缩缓冲（M19）
                buf = nullptr;
                throw;
            }
            gc_block_free(vm, buf, cap);
            return;
        }
        gc_block_free(vm, buf, cap);
        buf = nullptr;
        cap *= 2;
    }
    zthrow(vm, "raw deflate failed");
}

// compress(data, level=-1, wbits=15)
static Value zn_compress(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "zlib.compress(data, level=-1, wbits=15)");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    int64_t level = -1, wbits = 15;
    z_opt_int(vm, KW(), &level, nargs, 1, args_base, "level", -1);
    z_opt_int(vm, KW(), &wbits, nargs, 2, args_base, "wbits", 15);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t dn;
    z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.compress");
    if (level < -1 || level > 9)
        pyl_error(vm, EXC_VALUE, "zlib: level must be -1..9");
    // wbits 语义对齐 CPython：9..15 zlib（窗口尺寸）、-15..-9 raw、25..31 gzip
    if (!((wbits >= 9 && wbits <= 15) || (wbits >= -15 && wbits <= -9) || (wbits >= 25 && wbits <= 31)))
        pyl_error(vm, EXC_VALUE, "zlib: invalid wbits value %lld", (long long)wbits);
    bool gz = wbits >= 25; // gzip 容器
    int lvl = level < 0 ? MZ_DEFAULT_LEVEL : (int)level;
    std::string out;
    if (wbits == 15) {
        mz_ulong cap = mz_compressBound(dn);
        const size_t bcap = cap ? (size_t)cap : 1;
        uint8_t *buf = (uint8_t *)gc_block_alloc(vm, bcap);
        if (!buf)
            pyl_error(vm, EXC_VALUE, "zlib: out of memory");
        struct BlkOwner { // pyl_new_bytes 可 OOM 长跳：缓冲须有属主（块分配器）
            VM *vm = nullptr;
            uint8_t *p = nullptr;
            size_t cap = 0;
            ~BlkOwner() {
                if (p)
                    gc_block_free(*vm, p, cap);
            }
        } rb{&vm, buf, bcap};
        mz_ulong ol = cap;
        int rc = mz_compress2(buf, &ol, d, dn, lvl);
        if (rc != MZ_OK)
            zthrow(vm, "compress failed (rc=%d)", rc); // rb 负责归还
        if ((uint32_t)ol != ol)
            zthrow(vm, "compressed output too large"); // mz_ulong 宽度随平台
        Value v = v_ptrv(pyl_new_bytes(vm, buf, (uint32_t)ol));
        gc_block_free(vm, buf, bcap);
        buf = nullptr;
        rb.p = nullptr;
        return v;
    }
    int win = gz ? -15 : (int)wbits; // raw 窗口（9..15 用 mz_compress2 固定 15——窗口差异只影响压缩字节，不断言）
    mz_uint flags = tdefl_create_comp_flags_from_zip_params(lvl, win, 0);
    z_raw_deflate_f(vm, d, dn, flags, out);
    if (gz) { // gzip 容器（RFC 1952；FLG=0、mtime=0、OS=255）
        uint32_t crc = crc32_hw(0, d, dn);
        std::string gz;
        gz.push_back((char)0x1f);
        gz.push_back((char)0x8b);
        gz.push_back((char)8);
        gz.push_back((char)0);    // FLG
        gz.append(5, (char)0);    // MTIME(4)=0 + XFL(1)
        gz.push_back((char)0xff); // OS=unknown
        gz += out;
        for (int i = 0; i < 4; i++)
            gz.push_back((char)((crc >> (8 * i)) & 0xff));
        uint32_t dn32 = (uint32_t)dn;
        for (int i = 0; i < 4; i++)
            gz.push_back((char)((dn32 >> (8 * i)) & 0xff));
        out.swap(gz);
    }
    if (out.size() > 0xFFFFFFFFull)
        zthrow(vm, "compressed output too large");
    return v_ptrv(pyl_new_bytes(vm, out.data(), (uint32_t)out.size()));
}

// decompress(data, wbits=15)：15/-15 单流；31=gzip 多成员；47=首字节嗅探
static Value zn_decompress(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "zlib.decompress(data, wbits=15)");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    int64_t wbits = 15;
    z_opt_int(vm, KW(), &wbits, nargs, 1, args_base, "wbits", 15);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t dn;
    z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.decompress");
    if (wbits >= 41 && wbits <= 47) { // auto：仅辨 gzip/zlib（CPython 语义——raw 不在自动集）
        if (dn == 0)
            zthrow(vm, "empty input");
        wbits = d[0] == 0x1f ? 31 : 15;
    }
    if (wbits == 0)
        wbits = 15; // zlib 语义：0=按头（对齐结果）
    std::string out;
    if (wbits >= 25 && wbits <= 31) {
        z_gzip_decompress(vm, d, dn, out);
    } else if ((wbits >= 9 && wbits <= 15) || (wbits >= -15 && wbits <= -9)) {
        // miniz 仅接受满窗口 15/-15；CPython 允许 9..14 窗口（更小窗口流用 15 窗口可解）
        int iwb = (int)wbits;
        if (iwb > 0 && iwb < 15)
            iwb = 15;
        if (iwb < 0 && iwb > -15)
            iwb = -15;
        z_inflate_stream(vm, d, dn, iwb, out, nullptr);
    } else {
        zthrow(vm, "invalid wbits value %lld", (long long)wbits); // CPython 亦 zlib.error
    }
    if (out.size() > 0xFFFFFFFFull)
        zthrow(vm, "compressed output too large");
    return v_ptrv(pyl_new_bytes(vm, out.data(), (uint32_t)out.size()));
}

// slice-by-8 CRC32（标准 IEEE 多项式 0xEDB88320；数值与 CPython zlib.crc32 恒等）
struct Crc32Tab {
    uint32_t t[8][256];
    Crc32Tab() {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[0][i] = c;
        }
        for (int k = 1; k < 8; k++)
            for (uint32_t i = 0; i < 256; i++) {
                uint32_t c = t[k - 1][i];
                t[k][i] = (c >> 8) ^ t[0][c & 0xff];
            }
    }
};
static inline const Crc32Tab &crc32_tab() {
    static const Crc32Tab tab;
    return tab;
}
static uint32_t crc32_slice8(uint32_t crc, const uint8_t *p, size_t n) {
    const uint32_t(*T)[256] = crc32_tab().t;
    uint32_t c = crc ^ 0xffffffffu;
    while (n >= 8) {
        uint32_t lo = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        uint32_t hi = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
        c ^= lo;
        c = T[7][c & 0xff] ^ T[6][(c >> 8) & 0xff] ^ T[5][(c >> 16) & 0xff] ^ T[4][(c >> 24) & 0xff] ^
            T[3][hi & 0xff] ^ T[2][(hi >> 8) & 0xff] ^ T[1][(hi >> 16) & 0xff] ^ T[0][(hi >> 24) & 0xff];
        p += 8;
        n -= 8;
    }
    while (n--) {
        c = T[0][(c ^ *p++) & 0xff] ^ (c >> 8);
    }
    return c ^ 0xffffffffu;
}

#ifdef PYL_CRC32_PCLMUL
// PCLMULQDQ 4 路折叠 CRC32（IEEE 反射多项式；zlib-ng/Intel 同源算法常数）。
// 输入按 16 字节非对齐加载（调用方保证 ≥64 字节），尾部 0..15 字节用字节移位并入。
static inline __m128i crc_zxor3(__m128i a, __m128i b, __m128i c) {
    return _mm_xor_si128(_mm_xor_si128(a, b), c);
}
__attribute__((target("sse4.1,pclmul"))) static uint32_t crc32_pclmul(uint32_t crc, const uint8_t *src,
                                                                       size_t len) {
    const __m128i fold4 = _mm_set_epi32(0x00000001, 0x54442bd4, 0x00000001, (int32_t)0xc6e41596);
    __m128i t0, t1, t2, t3;
    __m128i c0 = _mm_cvtsi32_si128((int32_t)0x9db42487);
    __m128i c1 = _mm_setzero_si128(), c2 = _mm_setzero_si128(), c3 = _mm_setzero_si128();
    if (crc != 0) {
        len -= 16;
        t0 = _mm_loadu_si128((const __m128i *)src);
        src += 16;
        __m128i lo = _mm_clmulepi64_si128(c0, fold4, 0x01);
        __m128i hi = _mm_clmulepi64_si128(c0, fold4, 0x10);
        c0 = c1;
        c1 = c2;
        c2 = c3;
        c3 = crc_zxor3(_mm_xor_si128(lo, hi), t0, _mm_cvtsi32_si128((int32_t)crc));
    }
    while (len >= 64) {
        len -= 64;
        t0 = _mm_loadu_si128((const __m128i *)src);
        t1 = _mm_loadu_si128((const __m128i *)src + 1);
        t2 = _mm_loadu_si128((const __m128i *)src + 2);
        t3 = _mm_loadu_si128((const __m128i *)src + 3);
        src += 64;
        __m128i lo0 = _mm_clmulepi64_si128(c0, fold4, 0x01);
        __m128i hi0 = _mm_clmulepi64_si128(c0, fold4, 0x10);
        __m128i lo1 = _mm_clmulepi64_si128(c1, fold4, 0x01);
        __m128i hi1 = _mm_clmulepi64_si128(c1, fold4, 0x10);
        __m128i lo2 = _mm_clmulepi64_si128(c2, fold4, 0x01);
        __m128i hi2 = _mm_clmulepi64_si128(c2, fold4, 0x10);
        __m128i lo3 = _mm_clmulepi64_si128(c3, fold4, 0x01);
        __m128i hi3 = _mm_clmulepi64_si128(c3, fold4, 0x10);
        c0 = _mm_xor_si128(_mm_xor_si128(lo0, hi0), t0);
        c1 = _mm_xor_si128(_mm_xor_si128(lo1, hi1), t1);
        c2 = _mm_xor_si128(_mm_xor_si128(lo2, hi2), t2);
        c3 = _mm_xor_si128(_mm_xor_si128(lo3, hi3), t3);
    }
    if (len >= 48) {
        len -= 48;
        t0 = _mm_loadu_si128((const __m128i *)src);
        t1 = _mm_loadu_si128((const __m128i *)src + 1);
        t2 = _mm_loadu_si128((const __m128i *)src + 2);
        src += 48;
        __m128i lo0 = _mm_clmulepi64_si128(c0, fold4, 0x01);
        __m128i hi0 = _mm_clmulepi64_si128(c0, fold4, 0x10);
        __m128i lo1 = _mm_clmulepi64_si128(c1, fold4, 0x01);
        __m128i hi1 = _mm_clmulepi64_si128(c1, fold4, 0x10);
        __m128i lo2 = _mm_clmulepi64_si128(c2, fold4, 0x01);
        __m128i hi2 = _mm_clmulepi64_si128(c2, fold4, 0x10);
        c0 = c3;
        c1 = _mm_xor_si128(_mm_xor_si128(lo0, hi0), t0);
        c2 = _mm_xor_si128(_mm_xor_si128(lo1, hi1), t1);
        c3 = _mm_xor_si128(_mm_xor_si128(lo2, hi2), t2);
    } else if (len >= 32) {
        len -= 32;
        t0 = _mm_loadu_si128((const __m128i *)src);
        t1 = _mm_loadu_si128((const __m128i *)src + 1);
        src += 32;
        __m128i lo0 = _mm_clmulepi64_si128(c0, fold4, 0x01);
        __m128i hi0 = _mm_clmulepi64_si128(c0, fold4, 0x10);
        __m128i lo1 = _mm_clmulepi64_si128(c1, fold4, 0x01);
        __m128i hi1 = _mm_clmulepi64_si128(c1, fold4, 0x10);
        c0 = c2;
        c1 = c3;
        c2 = _mm_xor_si128(_mm_xor_si128(lo0, hi0), t0);
        c3 = _mm_xor_si128(_mm_xor_si128(lo1, hi1), t1);
    } else if (len >= 16) {
        len -= 16;
        t0 = _mm_loadu_si128((const __m128i *)src);
        src += 16;
        __m128i lo0 = _mm_clmulepi64_si128(c0, fold4, 0x01);
        __m128i hi0 = _mm_clmulepi64_si128(c0, fold4, 0x10);
        c0 = c1;
        c1 = c2;
        c2 = c3;
        c3 = _mm_xor_si128(_mm_xor_si128(lo0, hi0), t0);
    }
    const __m128i k12 = _mm_set_epi32(0x00000001, 0x751997d0, 0x00000000, (int32_t)0xccaa009e);
    const __m128i barrett_k =
        _mm_set_epi32(0x00000001, (int32_t)0xdb710640, (int32_t)0xb4e5b025, (int32_t)0xf7011641);
    __m128i lo0 = _mm_clmulepi64_si128(c0, k12, 0x01);
    __m128i hi0 = _mm_clmulepi64_si128(c0, k12, 0x10);
    c1 = crc_zxor3(c1, lo0, hi0);
    __m128i lo1 = _mm_clmulepi64_si128(c1, k12, 0x01);
    __m128i hi1 = _mm_clmulepi64_si128(c1, k12, 0x10);
    c2 = crc_zxor3(c2, lo1, hi1);
    __m128i lo2 = _mm_clmulepi64_si128(c2, k12, 0x01);
    __m128i hi2 = _mm_clmulepi64_si128(c2, k12, 0x10);
    c3 = crc_zxor3(c3, lo2, hi2);
    if (len) {
        const __m128i mask3 = _mm_set1_epi32((int32_t)0x80808080);
        const __m128i seq = _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
        __m128i shl = _mm_add_epi8(seq, _mm_set1_epi8((char)len - 16));
        __m128i shr = _mm_xor_si128(shl, mask3);
        __m128i overflow = _mm_shuffle_epi8(c3, shl);
        c3 = _mm_shuffle_epi8(c3, shr);
        __m128i part = _mm_setzero_si128();
        memcpy(&part, src, len);
        __m128i aligned = _mm_shuffle_epi8(part, shl);
        c3 = _mm_xor_si128(c3, aligned);
        __m128i ovf_low = _mm_clmulepi64_si128(overflow, k12, 0x01);
        __m128i ovf_high = _mm_clmulepi64_si128(overflow, k12, 0x10);
        c3 = crc_zxor3(c3, ovf_low, ovf_high);
    }
    // Barrett 两段归约到 32 位
    __m128i x_tmp0 = _mm_clmulepi64_si128(c3, barrett_k, 0x00);
    __m128i x_tmp1 = _mm_clmulepi64_si128(x_tmp0, barrett_k, 0x10);
    x_tmp1 = _mm_blend_epi16(x_tmp1, _mm_setzero_si128(), 0xcf);
    x_tmp0 = _mm_xor_si128(x_tmp1, c3);
    __m128i x_res_a = _mm_clmulepi64_si128(x_tmp0, barrett_k, 0x01);
    __m128i x_res_b = _mm_clmulepi64_si128(x_res_a, barrett_k, 0x10);
    uint32_t out = (uint32_t)_mm_extract_epi32(x_res_b, 2);
    return ~out;
}
#endif

static uint32_t crc32_hw(uint32_t crc, const uint8_t *p, size_t n) {
#ifdef PYL_CRC32_PCLMUL
    static const bool use_pclmul = __builtin_cpu_supports("sse4.1") && __builtin_cpu_supports("pclmul");
    if (n >= 64 && use_pclmul)
        return crc32_pclmul(crc, p, n);
#endif
    return crc32_slice8(crc, p, n);
}

// crc32(data, value=0) / adler32(data, value=1)——数值与 CPython 恒等
static Value zn_crc32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "zlib.crc32(data, value=0)");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    int64_t v = 0;
    z_opt_int(vm, KW(), &v, nargs, 1, args_base, "value", 0);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t dn;
    z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.crc32");
    return pyl_int(vm, (int64_t)crc32_hw((uint32_t)v, d, dn));
}

static Value zn_adler32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "zlib.adler32(data, value=1)");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    int64_t v = 1;
    z_opt_int(vm, KW(), &v, nargs, 1, args_base, "value", 1);
    const uint8_t *d = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t dn;
    z_arg_bytes(vm, ARG(0), &d, &dn, "zlib.adler32");
    return pyl_int(vm, (int64_t)(uint32_t)mz_adler32((mz_ulong)(uint32_t)v, d, dn));
}

static void z_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}

} // namespace

void rt_register_zlib(VM &vm) {
    // 建并注册（native_register_module 注册进 vm.modules 即生根——跨下面__create_class__
    // 脚本调用存活；其余构造在各自用完之前只有分配，不是 GC 点）
    Module *m = (Module *)v_ptr(native_register_module(vm, "zlib"));

    // zlib.error（继承 Exception；压缩/解压失败抛其实例——仿 re.error）
    {
        Value cc;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc) &&
            vm.exc_types[EXC_EXCEPTION]) {
            // 惰性注册期 GC 已开启：实参须挂根（bootstrap 冻结窗内无此风险）
            Root<Value> pname(vm, v_ptrv(pyl_str_c(vm, "error")));
            Value bases[1] = {v_ptrv(vm.exc_types[EXC_EXCEPTION])};
            Root<Value> pbases(vm, v_ptrv(pyl_new_tuple(vm, bases, 1)));
            Root<Value> pdict(vm, v_ptrv(pyl_new_dict(vm)));
            Value args[3] = {pname.get(), pbases.get(), pdict.get()};
            Value cls = pyl_call(vm, cc, args, 3); // 实参在 pyl_call 入口复制入栈即成根
            Root<Value> pcls(vm, cls);
            dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "error"), pcls.get());
        }
    }

    z_mod_fn(vm, m, "compress", zn_compress);
    z_mod_fn(vm, m, "decompress", zn_decompress);
    z_mod_fn(vm, m, "crc32", zn_crc32);
    z_mod_fn(vm, m, "adler32", zn_adler32);
    // 底座是 miniz（非官方 zlib）——版本串如实上报，quirk 记档
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "ZLIB_VERSION"), v_ptrv(pyl_str_c(vm, "3.1.2")));
}

} // namespace pyl

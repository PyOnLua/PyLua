// base64_core.cpp — _base64.pil 原生核（外置 .pil，C ABI）
// ============================================================================
// 2026-12-22 内核瘦身轮：从内置 src/runtime/base64_mod.cpp 迁出。语言层 stdlib/base64.pyl
// 承担公共 API/参数粘合；本插件只提供 10 个编解码内核，函数名与实参形状不变，前端脚本零改动。
// 与内置版的差别（定长缓冲直写）：
//   · 输出长度先算准（编码由输入长度闭式给出，解码先数有效字符），缓冲一次定准后直接
//     按下标写，不再逐字符 push 进 std::string 再整块拷进 bytes；
//   · 64 KiB 以内的输出落栈上内联区，超出走一次堆临时缓冲；结果经 new_bytes 一次拷入；
//   · 入参经 api->bytes_data 零拷贝直取（兼容 bytearray / memoryview）；小可选项读后即拷
//     进栈数组，不跨后续 api 调用持有借用指针。
// 编译：g++ $PIL_CXXFLAGS -shared src/ext/base64/base64_core.cpp -o build/Lib/_base64.pil
// ============================================================================
#include "host/pylua_ext.h"

#include <atomic>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if !defined(_MSC_VER)
#include <cpuid.h>
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

// 插件内部失败统一走 C++ 异常：raise* 只登记 pending，函数入口单一 catch 返回 PYL_UNDEF
struct ExtFail {};

// raise_exception 的 msg 是纯文本（非格式串）：带参文案先格式化到栈缓冲
#define EXT_RAISE(api, vm, cls, ...)                                                                                      \
    do {                                                                                                                 \
        char _msg[512];                                                                                                  \
        snprintf(_msg, sizeof _msg, __VA_ARGS__);                                                                        \
        (api)->raise_exception((vm), NULL, cls, _msg);                                                                   \
        throw ExtFail{};                                                                                                 \
    } while (0)
#define VALUE_FAIL(api, vm, ...) EXT_RAISE(api, vm, "ValueError", __VA_ARGS__)
#define TYPE_FAIL(api, vm, ...) EXT_RAISE(api, vm, "TypeError", __VA_ARGS__)

static const char KB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char KB85[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#$%&()*+-;"
                           "<=>?@^_`{|}~";
static const char KHEX[] = "0123456789ABCDEF";

// 输出缓冲：构造时按算准的容量一次到位，之后只按下标写。
static constexpr size_t kInlineBytes = 4u * 1024u;
struct OutBuf {
    uint8_t inline_[kInlineBytes];
    uint8_t *heap = nullptr;
    uint8_t *base;
    explicit OutBuf(size_t need) : base(inline_) {
        if (need > kInlineBytes) {
            heap = (uint8_t *)malloc(need);
            if (!heap)
                throw std::bad_alloc();
            base = heap;
        }
    }
    ~OutBuf() {
        free(heap);
        heap = nullptr;
    }
    OutBuf(const OutBuf &) = delete;
    OutBuf &operator=(const OutBuf &) = delete;
};

// 结果 bytes：缓冲前 n 字节一次拷入（new_bytes 语义即拷贝）
static pyl_value finish(const pyl_ApiV1 *api, pyl_vm *vm, const OutBuf &out, size_t n) {
    return api->new_bytes(vm, out.base, n);
}

// 零拷贝直接分配输出 bytes（ABI v13 new_bytes_uninit）
static pyl_value alloc_bytes_uninit(const pyl_ApiV1 *api, pyl_vm *vm, size_t len, uint8_t **out_p) {
    void *p = nullptr;
    pyl_value res = api->new_bytes_uninit(vm, len, &p);
    if (res == PYL_UNDEF || api->pending(vm))
        throw ExtFail{};
    *out_p = static_cast<uint8_t *>(p);
    return res;
}

// ---------------- 取参 ----------------

// 必填 bytes-like：取不到 → TypeError（与内置版同文）。返回零拷贝只读视图。
static const uint8_t *need_bytes(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, size_t *n, const char *who) {
    const void *p = nullptr;
    if (v != PYL_UNDEF && v != PYL_NONE)
        p = api->bytes_data(vm, v, n);
    if (!p)
        TYPE_FAIL(api, vm, "base64: %s expects bytes-like data", who);
    return (const uint8_t *)p;
}

// 可选小字节串（altchars / map01）：未给或 None → 返回 false；长度不符 → ValueError。
// 读后即拷进 dst，不跨后续 api 调用持有借用指针。
static bool opt_small(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, uint8_t *dst, size_t want, const char *what) {
    if (v == PYL_UNDEF || v == PYL_NONE)
        return false;
    size_t n = 0;
    const uint8_t *p = need_bytes(api, vm, v, &n, what);
    if (n != want)
        VALUE_FAIL(api, vm, "%s must be a %u-byte string", what, (unsigned)want);
    memcpy(dst, p, want);
    return true;
}

// 位置布尔实参（可跑 __bool__）：未给 → false；__bool__ 抛错 → pending 已登记，抛 ExtFail 早退
static bool arg_bool(const pyl_ApiV1 *api, pyl_vm *vm, int i) {
    pyl_value v = api->arg(vm, i);
    if (v == PYL_UNDEF || v == PYL_NONE)
        return false;
    int err = 0;
    int t = api->truth(vm, v, &err);
    if (err || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_base64: invalid boolean argument");
        throw ExtFail{};
    }
    return t != 0;
}

// 内核仅位置参：关键字实参显式拒绝
static void no_kw(const pyl_ApiV1 *api, pyl_vm *vm) {
    pyl_value kw = api->kwargs(vm);
    if (kw == PYL_NONE || kw == PYL_UNDEF)
        return;
    int err = 0;
    int64_t n = api->len(vm, kw, &err);
    if (err || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_base64: invalid boolean argument");
        throw ExtFail{};
    }
    if (n > 0)
        TYPE_FAIL(api, vm, "base64: _base64 kernels take no keyword arguments");
}

static void need_args(const pyl_ApiV1 *api, pyl_vm *vm, int least, const char *sig) {
    if (api->nargs(vm) < least)
        TYPE_FAIL(api, vm, "base64: %s", sig);
}

// 入口统一收尾：助手函数抛 ExtFail 早退；C++ 异常转 pending
#define EXT_ENTRY_CATCH(api, vm, what)                                                                                     \
    catch (const ExtFail &) {                                                                                             \
        return PYL_UNDEF;                                                                                                 \
    } catch (const std::bad_alloc &) {                                                                                     \
        return (api)->raise((vm), "base64: out of memory");                                                                \
    } catch (...) {                                                                                                       \
        return (api)->raise((vm), "base64: C++ exception escaped plugin entry");                                           \
    }

// ---------------- b64 ----------------

static size_t b64_enc_len(size_t n) {
    if (n > (SIZE_MAX / 4u) * 3u - 4u)
        throw std::bad_alloc();
    return (n + 2) / 3 * 4;
}

#if defined(__x86_64__) && !defined(_MSC_VER)
static bool b64_has_avx2() noexcept {
    static std::atomic<int> cached{-1};
    int c = cached.load(std::memory_order_relaxed);
    if (c >= 0)
        return c != 0;
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        cached.store(0, std::memory_order_relaxed);
        return false;
    }
    if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) {
        cached.store(0, std::memory_order_relaxed);
        return false;
    }
    uint32_t xlo = 0, xhi = 0;
    __asm__ __volatile__("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    if ((xlo & 6u) != 6u) {
        cached.store(0, std::memory_order_relaxed);
        return false;
    }
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
        cached.store(0, std::memory_order_relaxed);
        return false;
    }
    int res = (ebx & (1u << 5)) ? 1 : 0;
    cached.store(res, std::memory_order_relaxed);
    return res != 0;
}

__attribute__((target("avx2")))
static size_t b64_enc_avx2(const uint8_t *d, size_t n, const uint8_t *alt, uint8_t *o) noexcept {
    if (n < 32)
        return 0;
    const int8_t c62 = alt ? (int8_t)(alt[0] - 62) : (int8_t)('+' - 62);
    const int8_t c63 = alt ? (int8_t)(alt[1] - 63) : (int8_t)('/' - 63);
    const __m256i shuf = _mm256_setr_epi8(
        5, 4, 6, 5, 8, 7, 9, 8, 11, 10, 12, 11, 14, 13, 15, 14,
        5, 4, 6, 5, 8, 7, 9, 8, 11, 10, 12, 11, 14, 13, 15, 14);
    const __m256i lut = _mm256_setr_epi8(
        71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, c62, c63, 65, 0, 0,
        71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, c62, c63, 65, 0, 0);
    const __m256i mask0 = _mm256_set1_epi32(0x0FC0FC00);
    const __m256i mul0 = _mm256_set1_epi32(0x04000040);
    const __m256i mask1 = _mm256_set1_epi32(0x003F03F0);
    const __m256i mul1 = _mm256_set1_epi32(0x01000010);
    const __m256i k51 = _mm256_set1_epi8(51);
    const __m256i k26 = _mm256_set1_epi8(26);
    const __m256i k13 = _mm256_set1_epi8(13);

    // 首 6 字节标量，确保每次从 d + i - 4 读取 32 字节（含 24 有效字节）不越界
    size_t i = 0;
    size_t w = 0;
    for (int k = 0; k < 2; ++k) {
        uint32_t v = ((uint32_t)d[i] << 16) | ((uint32_t)d[i + 1] << 8) | d[i + 2];
        o[w++] = (uint8_t)KB64[(v >> 18) & 63];
        o[w++] = (uint8_t)KB64[(v >> 12) & 63];
        o[w++] = (uint8_t)KB64[(v >> 6) & 63];
        o[w++] = (uint8_t)KB64[v & 63];
        if (alt) {
            if (((v >> 18) & 63) >= 62) o[w - 4] = alt[((v >> 18) & 63) - 62];
            if (((v >> 12) & 63) >= 62) o[w - 3] = alt[((v >> 12) & 63) - 62];
            if (((v >> 6) & 63) >= 62) o[w - 2] = alt[((v >> 6) & 63) - 62];
            if ((v & 63) >= 62) o[w - 1] = alt[(v & 63) - 62];
        }
        i += 3;
    }
    for (; i + 28 <= n; i += 24, w += 32) {
        __m128i lo12 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(d + i - 4));
        __m128i hi12 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(d + i + 8));
        __m256i in = _mm256_set_m128i(hi12, lo12);
        __m256i v = _mm256_shuffle_epi8(in, shuf);
        __m256i t0 = _mm256_mulhi_epu16(_mm256_and_si256(v, mask0), mul0);
        __m256i t1 = _mm256_mullo_epi16(_mm256_and_si256(v, mask1), mul1);
        __m256i idx = _mm256_or_si256(t0, t1);
        __m256i res = _mm256_subs_epu8(idx, k51);
        __m256i less = _mm256_and_si256(_mm256_cmpgt_epi8(k26, idx), k13);
        res = _mm256_add_epi8(res, less);
        __m256i ascii = _mm256_add_epi8(idx, _mm256_shuffle_epi8(lut, res));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(o + w), ascii);
    }
    return i;
}

__attribute__((target("avx2")))
static size_t b64_dec_avx2(const uint8_t *d, size_t n, uint8_t *o, size_t outn) noexcept {
    if (n < 32 || outn < 32)
        return 0;
    const __m256i lo_lut = _mm256_setr_epi8(
        0x14, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C,
        0x1C, 0x1C, 0x18, 0x0A, 0x08, 0x08, 0x08, 0x09,
        0x14, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C, 0x1C,
        0x1C, 0x1C, 0x18, 0x0A, 0x08, 0x08, 0x08, 0x09);
    const __m256i hi_lut = _mm256_setr_epi8(
        0x00, 0x00, 0x03, 0x04, 0x08, 0x10, 0x08, 0x10,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x03, 0x04, 0x08, 0x10, 0x08, 0x10,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
    const __m256i roll_lut = _mm256_setr_epi8(
        0, 0, 19, 4, -65, -65, -71, -71, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 19, 4, -65, -65, -71, -71, 0, 0, 0, 0, 0, 0, 0, 0);
    const __m256i mask_0f = _mm256_set1_epi8(0x0F);
    const __m256i k_slash = _mm256_set1_epi8('/');
    const __m256i k_3 = _mm256_set1_epi8(3);
    const __m256i mul_merge = _mm256_set1_epi32(0x01400140);
    const __m256i mul_pack = _mm256_set1_epi32(0x00011000);
    const __m256i pack_shuf = _mm256_setr_epi8(
        2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1,
        2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    const __m256i perm = _mm256_setr_epi32(0, 1, 2, 4, 5, 6, 3, 7);

    size_t i = 0;
    size_t w = 0;
    for (; i + 32 <= n && w + 32 <= outn; i += 32, w += 24) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(d + i));
        __m256i lo = _mm256_and_si256(v, mask_0f);
        __m256i hi = _mm256_and_si256(_mm256_srli_epi16(v, 4), mask_0f);
        __m256i chk = _mm256_and_si256(_mm256_shuffle_epi8(lo_lut, lo), _mm256_shuffle_epi8(hi_lut, hi));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(chk, _mm256_setzero_si256())) != 0)
            break;
        __m256i roll = _mm256_sub_epi8(_mm256_shuffle_epi8(roll_lut, hi),
                                       _mm256_and_si256(_mm256_cmpeq_epi8(v, k_slash), k_3));
        __m256i idx = _mm256_add_epi8(v, roll);
        __m256i m0 = _mm256_maddubs_epi16(idx, mul_merge);
        __m256i m1 = _mm256_madd_epi16(m0, mul_pack);
        __m256i packed = _mm256_permutevar8x32_epi32(_mm256_shuffle_epi8(m1, pack_shuf), perm);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(o + w), packed);
    }
    return i;
}
#endif

// 标准表 + '=' 填充；altchars（2 字节）替换表尾 62/63 位（urlsafe 等）
static void b64_enc(const uint8_t *d, size_t n, const uint8_t *alt, uint8_t *o) {
    char alt_tab[64];
    const char *tab = KB64;
    if (alt) {
        memcpy(alt_tab, KB64, 64);
        alt_tab[62] = (char)alt[0];
        alt_tab[63] = (char)alt[1];
        tab = alt_tab;
    }
    size_t i = 0;
#if defined(__x86_64__) && !defined(_MSC_VER)
    if (n >= 32 && b64_has_avx2()) {
        i = b64_enc_avx2(d, n, alt, o);
        o += (i / 3) * 4;
    }
#endif
    for (; i + 3 <= n; i += 3) {
        uint32_t w = ((uint32_t)d[i] << 16) | ((uint32_t)d[i + 1] << 8) | d[i + 2];
        *o++ = (uint8_t)tab[(w >> 18) & 63];
        *o++ = (uint8_t)tab[(w >> 12) & 63];
        *o++ = (uint8_t)tab[(w >> 6) & 63];
        *o++ = (uint8_t)tab[w & 63];
    }
    size_t r = n - i;
    if (r == 1) {
        uint32_t w = (uint32_t)d[i] << 16;
        *o++ = (uint8_t)tab[(w >> 18) & 63];
        *o++ = (uint8_t)tab[(w >> 12) & 63];
        *o++ = '=';
        *o++ = '=';
    } else if (r == 2) {
        uint32_t w = ((uint32_t)d[i] << 16) | ((uint32_t)d[i + 1] << 8);
        *o++ = (uint8_t)tab[(w >> 18) & 63];
        *o++ = (uint8_t)tab[(w >> 12) & 63];
        *o++ = (uint8_t)tab[(w >> 6) & 63];
        *o++ = '=';
    }
}

struct B64DecStdTable {
    uint8_t t[256];
    B64DecStdTable() {
        memset(t, 255, 256);
        for (int i = 0; i < 64; i++)
            t[(uint8_t)KB64[i]] = (uint8_t)i;
    }
};
static const B64DecStdTable kB64DecStd;

// 解码表：无效字符 = 255。altchars：先把替换字母平移回 +/ 再走标准表（CPython 同型；
// 输入里原有的 '+'/'/' 照常解码，3.15 起由前端对其告警，不在内核拒绝）
static void b64_dec_tab(uint8_t *tab, const uint8_t *alt) {
    memcpy(tab, kB64DecStd.t, 256);
    if (alt) {
        tab[alt[0]] = 62;
        tab[alt[1]] = 63;
    }
}

// binascii.a2b_base64 同型（strict=validate）。返回输出字节数。
// 第一遍只数有效数据字符并做全部校验（文案与内置版逐条一致），据此定输出长度；第二遍直写。
static size_t b64_count(const pyl_ApiV1 *api, pyl_vm *vm, const uint8_t *d, size_t n, const uint8_t *tab, bool strict) {
    size_t valid = 0; // 有效数据字符数（不含填充）
    int quad_pos = 0; // 当前 4 字符组内已收的数据字符数
    int pads = 0;     // 连续填充数
    bool padding_started = false;
    if (strict && n > 0 && d[0] == '=')
        VALUE_FAIL(api, vm, "base64: Leading padding not allowed");
    for (size_t i = 0; i < n; i++) {
        uint8_t ch = d[i];
        if (ch == '=') {
            padding_started = true;
            if (strict && quad_pos == 0)
                VALUE_FAIL(api, vm, "base64: Excess padding not allowed");
            ++pads;
            if (quad_pos >= 2 && quad_pos + pads >= 4) {
                if (strict && i + 1 < n)
                    VALUE_FAIL(api, vm, "base64: Excess data after padding");
                return valid / 4 * 3 + (valid % 4 == 2 ? 1 : valid % 4 == 3 ? 2 : 0);
            }
            continue;
        }
        if (tab[ch] == 255) {
            if (strict)
                VALUE_FAIL(api, vm, "base64: Only base64 data is allowed");
            continue; // lenient：垃圾字符静默跳过，不占 quad 位
        }
        if (strict && padding_started)
            VALUE_FAIL(api, vm, "base64: Discontinuous padding not allowed");
        pads = 0;
        valid++;
        quad_pos = (quad_pos + 1) & 3;
    }
    if (quad_pos != 0) {
        if (quad_pos == 1)
            VALUE_FAIL(api, vm,
                       "base64: Invalid base64-encoded string: number of data characters "
                       "(%llu) cannot be 1 more than a multiple of 4",
                       (unsigned long long)(valid / 3 * 4 + 1));
        VALUE_FAIL(api, vm, "base64: Incorrect padding");
    }
    return valid / 4 * 3 + (valid % 4 == 2 ? 1 : valid % 4 == 3 ? 2 : 0);
}

// 第二遍：按 6 位累积直写。填充符与垃圾字符跳过（第一遍已校验过）
static void b64_write(const uint8_t *d, size_t n, const uint8_t *tab, const uint8_t *alt, uint8_t *o, size_t outn) {
    uint32_t acc = 0;
    int bits = 0;
    size_t w = 0;
    size_t i = 0;
#if defined(__x86_64__) && !defined(_MSC_VER)
    // 标准字母表且输入按 4 对齐：padding 只缩短 outn（少 1/2 字节），不再要求 outn==(n/4)*3；
    // AVX2 循环按 32 字符块写 24 字节，边界内自动停在前导/尾部填充处，余量交标量收尾。
    if (!alt && n >= 32 && (n & 3) == 0 && b64_has_avx2()) {
        i = b64_dec_avx2(d, n, o, outn);
        w = (i / 4) * 3;
    }
#endif
    for (; i < n && w < outn; i++) {
        uint8_t ch = d[i];
        if (ch == '=')
            continue;
        uint8_t v = tab[ch];
        if (v == 255)
            continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            o[w++] = (uint8_t)(acc >> bits);
        }
    }
}

// ---------------- b32 / b32hex（共用，alphabet 32 字节表参数） ----------------

static const int B32_PADCHARS[5] = {0, 6, 4, 3, 1}; // leftover 字节 → '=' 数

static size_t b32_enc_len(size_t n) {
    if (n > (SIZE_MAX / 8u) * 5u - 8u)
        throw std::bad_alloc();
    size_t rem = n % 5;
    return n / 5 * 8 + (rem ? rem * 8 / 5 + (rem * 8 % 5 ? 1 : 0) + (size_t)B32_PADCHARS[rem] : 0);
}

static void b32_enc(const uint8_t *d, size_t n, const uint8_t *alpha, uint8_t *o) {
    size_t i = 0;
    for (; i + 5 <= n; i += 5) {
        uint64_t acc = ((uint64_t)d[i] << 32) | ((uint64_t)d[i + 1] << 24) | ((uint64_t)d[i + 2] << 16) |
                       ((uint64_t)d[i + 3] << 8) | d[i + 4];
        for (int s = 35; s >= 0; s -= 5)
            *o++ = alpha[(acc >> s) & 31];
    }
    size_t rem = n - i;
    if (rem) {
        uint64_t acc = 0;
        for (size_t k = 0; k < rem; k++)
            acc = (acc << 8) | d[i + k];
        acc <<= (5 - rem) * 8; // 低位补零对齐 40 位（CPython 补零编码后截留同型）
        size_t chars = rem * 8 / 5 + (rem * 8 % 5 ? 1 : 0); // 1→2 2→4 3→5 4→7
        for (size_t c = 0; c < chars; c++)
            *o++ = alpha[(acc >> (35 - 5 * c)) & 31];
        for (int p = 0; p < B32_PADCHARS[rem]; p++)
            *o++ = '=';
    }
}

// 数据字符数 dn（= 8k + r，r ∈ {0,2,4,5,7}）→ 解码字节数：2→1 4→2 5→3 7→4
static size_t b32_dec_len(size_t dn) {
    size_t r = dn % 8;
    return dn / 8 * 5 + (r == 2 ? 1 : r == 4 ? 2 : r == 5 ? 3 : r == 7 ? 4 : 0);
}

// 单字符归一：casefold 归大写；map01 把 '0'→'O'、'1'→map1（CPython 同型）
static inline uint8_t b32_norm(uint8_t c, bool casefold, bool use_map01, uint8_t map1) {
    if (casefold && c >= 'a' && c <= 'z')
        c = (uint8_t)(c - 'a' + 'A');
    if (use_map01) {
        if (c == '0')
            c = 'O';
        else if (c == '1')
            c = map1;
    }
    return c;
}

// 第一遍：校验 + 数出尾部填充数。返回去填充后的数据字符数 dn
static size_t b32_count(const pyl_ApiV1 *api, pyl_vm *vm, const uint8_t *d, size_t n, const uint8_t *tab, bool casefold,
                        bool use_map01, uint8_t map1) {
    if (n % 8)
        VALUE_FAIL(api, vm, "base64: Incorrect padding");
    size_t padchars = 0;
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
        VALUE_FAIL(api, vm, "base64: Incorrect padding");
    }
    size_t dn = n - padchars;
    for (size_t i = 0; i < dn; i++)
        if (tab[b32_norm(d[i], casefold, use_map01, map1)] == 255)
            VALUE_FAIL(api, vm, "base64: Non-base32 digit found");
    return dn;
}

// 第二遍：直写
static size_t b32_write(const uint8_t *d, size_t dn, const uint8_t *tab, bool casefold, bool use_map01, uint8_t map1,
                        uint8_t *o) {
    uint64_t acc = 0;
    uint32_t cnt = 0;
    size_t w = 0;
    for (size_t i = 0; i < dn; i++) {
        acc = (acc << 5) | tab[b32_norm(d[i], casefold, use_map01, map1)];
        if (++cnt == 8) {
            for (int s = 32; s >= 0; s -= 8)
                o[w++] = (uint8_t)((acc >> s) & 0xff);
            acc = 0;
            cnt = 0;
        }
    }
    if (cnt) {
        uint32_t bits = cnt * 5;
        uint32_t nb = bits / 8;
        acc <<= (40 - bits); // 高位对齐
        for (uint32_t s = 0; s < nb; s++)
            o[w++] = (uint8_t)((acc >> (32 - 8 * s)) & 0xff);
    }
    return w;
}

// ---------------- b16 ----------------

static void b16_enc(const uint8_t *d, size_t n, uint8_t *o) {
    for (size_t i = 0; i < n; i++) {
        *o++ = (uint8_t)KHEX[d[i] >> 4];
        *o++ = (uint8_t)KHEX[d[i] & 15];
    }
}

// casefold=False 仅收 0-9A-F（CPython b16decode 正则 [^0-9A-F] 校验同型——小写无 casefold 报错）
static void b16_dec_tab(uint8_t *tab, bool casefold) {
    memset(tab, 255, 256);
    for (int i = 0; i < 10; i++)
        tab['0' + i] = (uint8_t)i;
    for (int i = 0; i < 6; i++) {
        tab['A' + i] = (uint8_t)(10 + i);
        if (casefold)
            tab['a' + i] = (uint8_t)(10 + i);
    }
}

// b16 解码：输出长度 n/2。奇数长度 → ValueError；非法数字 → ValueError
static size_t b16_dec(const pyl_ApiV1 *api, pyl_vm *vm, const uint8_t *d, size_t n, const uint8_t *tab, uint8_t *o) {
    if (n % 2)
        VALUE_FAIL(api, vm, "base64: Odd-length string");
    size_t w = 0;
    for (size_t i = 0; i < n; i += 2) {
        uint8_t hi = tab[d[i]], lo = tab[d[i + 1]];
        if (hi == 255 || lo == 255)
            VALUE_FAIL(api, vm, "base64: Non-base16 digit found");
        o[w++] = (uint8_t)((hi << 4) | lo);
    }
    return w;
}

// ---------------- b85（RFC 1924） ----------------

static size_t b85_enc_len(size_t n) {
    if (n > (SIZE_MAX / 5u) * 4u - 5u)
        throw std::bad_alloc();
    size_t full = n / 4;
    size_t rem = n % 4;
    return full * 5 + (rem ? rem + 1 : 0);
}

static void b85_emit(uint8_t *&o, uint32_t w) {
    for (int k = 4; k >= 0; k--) {
        o[k] = (uint8_t)KB85[w % 85];
        w /= 85;
    }
    o += 5;
}

// 尾组零补齐 → 编码 → 截去 (4-rem) 字符（pad=False 语义）。返回实际写出长度。
static size_t b85_enc(const uint8_t *d, size_t n, uint8_t *o) {
    uint8_t *p = o;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t w = ((uint32_t)d[i] << 24) | ((uint32_t)d[i + 1] << 16) | ((uint32_t)d[i + 2] << 8) | d[i + 3];
        b85_emit(p, w);
    }
    size_t rem = n - i;
    if (rem) {
        uint32_t w = 0;
        for (size_t k = 0; k < rem; k++)
            w = (w << 8) | d[i + k];
        w <<= (4 - rem) * 8;
        uint8_t tmp[5];
        uint8_t *tp = tmp;
        b85_emit(tp, w);
        memcpy(p, tmp, rem + 1);
        p += rem + 1;
    }
    return (size_t)(p - o);
}

// 输出长度：满组 4 字节；尾组 rem 个字符（rem ∈ {2,3,4}）出 rem-1 字节
static size_t b85_dec_len(size_t n) {
    size_t r = n % 5;
    return n / 5 * 4 + (r ? r - 1 : 0);
}

// 尾部 '~'（表值 84）自动补齐至 5 倍数；补出字节解码后截去。返回实际写出长度。
static size_t b85_dec(const pyl_ApiV1 *api, pyl_vm *vm, const uint8_t *d, size_t n, const uint8_t *tab, uint8_t *o) {
    // 1 个残余字符无法构成任何字节（CPython 抛 Incomplete；旧实现静默丢数据）
    if (n % 5 == 1)
        VALUE_FAIL(api, vm, "base64: Incomplete Base85 group");
    uint32_t padding = (uint32_t)((5 - n % 5) % 5);
    uint64_t total = (uint64_t)n + padding;
    uint32_t cnt = 0;
    uint64_t acc = 0;
    size_t w = 0;
    for (uint64_t i = 0; i < total; i++) {
        uint8_t ch = i < n ? d[i] : (uint8_t)'~';
        uint8_t v = tab[ch];
        if (v == 255)
            VALUE_FAIL(api, vm, "base64: bad base85 character at position %llu", (unsigned long long)i);
        acc = acc * 85 + v;
        if (++cnt == 5) {
            if (acc > 0xFFFFFFFFull)
                VALUE_FAIL(api, vm, "base64: base85 overflow in hunk starting at byte %llu",
                           (unsigned long long)(i >= 4 ? i - 4 : 0));
            for (int s = 24; s >= 0; s -= 8)
                o[w++] = (uint8_t)((acc >> s) & 0xff);
            acc = 0;
            cnt = 0;
        }
    }
    return w - padding;
}

// ---------------- a85（Ascii85） ----------------

// 输出长度上界：满组 5 字符（'z'/'y' 折叠只会更短）
static size_t a85_enc_upper(size_t n) {
    if (n > (SIZE_MAX / 5u) * 4u - 5u)
        throw std::bad_alloc();
    return (n + 3) / 4 * 5;
}

static void a85_emit(uint8_t *&o, uint32_t w) {
    for (int k = 4; k >= 0; k--) {
        o[k] = (uint8_t)(33 + w % 85); // '!'..'u'
        w /= 85;
    }
    o += 5;
}

// 不推指针版本（尾组用：三分支都不动 p，长度由调用方统一 += rem）
static void a85_store(uint8_t *o, uint32_t w) {
    for (int k = 4; k >= 0; k--) {
        o[k] = (uint8_t)(33 + w % 85);
        w /= 85;
    }
}

// foldnuls 恒开（CPython a85encode 同型——全零 4 元组 → 'z'）。返回实际写出长度。
static size_t a85_enc(const uint8_t *d, size_t n, bool foldspaces, uint8_t *o) {
    uint8_t *p = o;
    size_t i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t w = ((uint32_t)d[i] << 24) | ((uint32_t)d[i + 1] << 16) | ((uint32_t)d[i + 2] << 8) | d[i + 3];
        if (w == 0) {
            *p++ = 'z';
            continue;
        }
        if (foldspaces && w == 0x20202020u) {
            *p++ = 'y';
            continue;
        }
        a85_emit(p, w);
    }
    size_t rem = n - i;
    if (rem) {
        // 尾组：零补齐后编码出 5 个字符，只保留前 rem 个（pad=False；CPython 同型）
        uint32_t w = 0;
        for (size_t k = 0; k < rem; k++)
            w = (w << 8) | d[i + k];
        w <<= (4 - rem) * 8;
        if (w == 0)
            memcpy(p, "!!!!!", 5); // z 还原（截尾后恒归零字节——CPython 同型）
        else if (foldspaces && w == 0x20202020u)
            memcpy(p, "\"\"\"\"\"", 5); // y 还原（理论不可达：y 组含真实 4 空格则已对齐）
        else
            a85_store(p, w);
        p += rem + 1; // 尾组 rem 字节出 rem+1 个字符（1→2 2→3 3→4；b85 同规则）
    }
    return (size_t)(p - o);
}

// 'u'×4 哨兵 + (4-cnt) 字节截尾（CPython 同型）；ignorechars 内联跳过。
// 第一遍：校验 + 数输出长度。ndig = 实数字符（'!'..'u'）个数；z/y 各出 4 字节
static size_t a85_count(const pyl_ApiV1 *api, pyl_vm *vm, const uint8_t *d, size_t n, bool foldspaces,
                        const bool *ign_tab, size_t *ndig_out) {
    size_t ndig = 0, nquad = 0;
    uint8_t curr[5];
    uint32_t cnt = 0;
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
                    VALUE_FAIL(api, vm, "base64: Ascii85 overflow");
                nquad++;
                cnt = 0;
            }
        } else if (x == 'z') {
            if (cnt)
                VALUE_FAIL(api, vm, "base64: z inside Ascii85 5-tuple");
            nquad++;
        } else if (foldspaces && x == 'y') {
            if (cnt)
                VALUE_FAIL(api, vm, "base64: y inside Ascii85 5-tuple");
            nquad++;
        } else if (ign_tab[x]) {
            continue;
        } else {
            VALUE_FAIL(api, vm, "base64: Non-Ascii85 digit found: %c", (char)x);
        }
    }
    // 实数字符 %5 == 1：CPython 抛 Incomplete（哨兵补齐会把该尾组 4 字节整体截光，静默丢数据）
    if (ndig % 5 == 1)
        VALUE_FAIL(api, vm, "base64: Incomplete Ascii85 group");
    // 末尾未满的 5 元组由哨兵补齐后出 4 字节，再截去 (4-cnt)
    size_t tail_cut = cnt ? (4 - cnt) : 0;
    *ndig_out = ndig;
    return nquad * 4 - tail_cut;
}

// 第二遍：直写（校验已在第一遍完成）。返回实际写出长度。ignorechars 既非数字也非 z/y，自然落空
static size_t a85_write(const uint8_t *d, size_t n, bool foldspaces, uint8_t *o) {
    uint8_t curr[5];
    uint32_t cnt = 0;
    size_t w = 0;
    uint64_t total = (uint64_t)n + 4;
    for (uint64_t i = 0; i < total; i++) {
        uint8_t x = i < n ? d[i] : (uint8_t)'u';
        if (x >= 33 && x <= 117) {
            curr[cnt++] = x;
            if (cnt == 5) {
                uint64_t acc = 0;
                for (int k = 0; k < 5; k++)
                    acc = acc * 85 + (uint32_t)(curr[k] - 33);
                for (int s = 24; s >= 0; s -= 8)
                    o[w++] = (uint8_t)((acc >> s) & 0xff);
                cnt = 0;
            }
        } else if (x == 'z') {
            memset(o + w, 0, 4);
            w += 4;
        } else if (foldspaces && x == 'y') {
            memset(o + w, ' ', 4);
            w += 4;
        }
        // ignorechars：跳过
    }
    return w; // 含哨兵补齐的尾部；最终长度以 a85_count 的返回值为准
}

// ---------------- 模块函数（仅位置参） ----------------

static pyl_value f_b64_encode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "b64_encode(data, altchars=None)");
    size_t n = 0;
    (void)need_bytes(api, vm, api->arg(vm, 0), &n, "b64_encode");
    uint8_t alt[2];
    const uint8_t *altp = opt_small(api, vm, api->arg(vm, 1), alt, 2, "altchars") ? alt : nullptr;
    uint8_t *out_p = nullptr;
    pyl_value res = alloc_bytes_uninit(api, vm, b64_enc_len(n), &out_p);
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b64_encode");
    b64_enc(d, n, altp, out_p);
    return res;
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_b64_decode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "b64_decode(data, altchars=None, validate=False)");
    // 先求可重入 bool 参数，再取 bytes 视图（truth 可跑 __bool__，期间对象可搬迁）
    bool strict = arg_bool(api, vm, 2);
    size_t n = 0;
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b64_decode");
    uint8_t alt[2];
    const uint8_t *altp = opt_small(api, vm, api->arg(vm, 1), alt, 2, "altchars") ? alt : nullptr;
    uint8_t alt_tab[256];
    const uint8_t *tab = kB64DecStd.t;
    if (altp) {
        b64_dec_tab(alt_tab, altp);
        tab = alt_tab;
    }
#if defined(__x86_64__) && !defined(_MSC_VER)
    // 单遍快路径：标准字母表 + 4 对齐 + AVX2。先由 AVX2 解码前缀并校验，
    // 仅对尾部 <32 字符做标量结构校验（合法标准填充/无非法字符）后一次产出；
    // 任何不合规输入（非法字符/非尾填充/结构异常）回退原 b64_count 全量校验以保持错误原文。
    if (!altp && b64_has_avx2()) {
        // 性能轮：b2a_base64 默认尾部带 \n，导致 (n&3)!=0 使 AVX2 快路整条跳过；
        // lenient 模式下尾部 \r/\n 是允许垃圾，裁掉后进入单遍 AVX2（失败仍回落全量校验）。
        size_t nf = n;
        if (!strict) {
            while (nf > 0 && (d[nf - 1] == '\n' || d[nf - 1] == '\r'))
                nf--;
        }
        if (nf >= 32 && (nf & 3) == 0) {
            size_t maxout = (nf / 4) * 3;
            OutBuf fast(maxout);
            size_t i = b64_dec_avx2(d, nf, fast.base, maxout);
            size_t tail_n = nf - i;
            bool tail_ok = true;
            size_t data_chars = 0, pads = 0;
            if (i == 0 && tail_n > 0 && d[0] == '=')
                tail_ok = false; // 前导填充（strict 非法；lenient 交回全量路径保持原语义）
            for (size_t k = 0; tail_ok && k < tail_n; k++) {
                uint8_t ch = d[i + k];
                if (ch == '=') {
                    if (k + 2 < tail_n) {
                        tail_ok = false;
                        break;
                    }
                    pads++;
                } else if (pads > 0 || tab[ch] == 255) {
                    tail_ok = false;
                    break;
                } else {
                    data_chars++;
                }
            }
            if (tail_ok && pads <= 2) {
                if (pads > 0) {
                    size_t m = data_chars & 3;
                    if (tail_n < 4 || (pads == 1 && m != 3) || (pads == 2 && m != 2))
                        tail_ok = false;
                } else if ((data_chars & 3) != 0) {
                    tail_ok = false;
                }
            }
            if (tail_ok) {
                size_t tail_out = data_chars / 4 * 3 + (data_chars % 4 == 2 ? 1 : data_chars % 4 == 3 ? 2 : 0);
                size_t prefix_out = (i / 4) * 3;
                if (tail_n)
                    b64_write(d + i, tail_n, tab, altp, fast.base + prefix_out, tail_out);
                return finish(api, vm, fast, prefix_out + tail_out);
            }
        }
    }
#endif
    size_t outn = b64_count(api, vm, d, n, tab, strict);
    uint8_t *out_p = nullptr;
    pyl_value res = alloc_bytes_uninit(api, vm, outn, &out_p);
    d = need_bytes(api, vm, api->arg(vm, 0), &n, "b64_decode");
    b64_write(d, n, tab, altp, out_p, outn);
    return res;
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_b32_encode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 2, "b32_encode(data, alphabet)");
    size_t n = 0;
    (void)need_bytes(api, vm, api->arg(vm, 0), &n, "b32_encode");
    uint8_t alpha[32];
    if (!opt_small(api, vm, api->arg(vm, 1), alpha, 32, "alphabet"))
        TYPE_FAIL(api, vm, "base64: alphabet must be a 32-byte bytes-like object");
    uint8_t *out_p = nullptr;
    pyl_value res = alloc_bytes_uninit(api, vm, b32_enc_len(n), &out_p);
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b32_encode");
    b32_enc(d, n, alpha, out_p);
    return res;
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_b32_decode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 2, "b32_decode(data, alphabet, casefold=False, map01=None)");
    bool casefold = arg_bool(api, vm, 2);
    size_t n = 0;
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b32_decode");
    uint8_t alpha[32];
    if (!opt_small(api, vm, api->arg(vm, 1), alpha, 32, "alphabet"))
        TYPE_FAIL(api, vm, "base64: alphabet must be a 32-byte bytes-like object");
    uint8_t map01[1];
    bool use_map01 = opt_small(api, vm, api->arg(vm, 3), map01, 1, "map01");
    uint8_t map1 = use_map01 ? map01[0] : 0;
    if (use_map01 && casefold && map1 >= 'a' && map1 <= 'z')
        map1 = (uint8_t)(map1 - 'a' + 'A');
    uint8_t tab[256];
    memset(tab, 255, 256);
    for (int i = 0; i < 32; i++)
        tab[alpha[i]] = (uint8_t)i;
    size_t dn = b32_count(api, vm, d, n, tab, casefold, use_map01, map1);
    OutBuf out(b32_dec_len(dn));
    size_t outn = b32_write(d, dn, tab, casefold, use_map01, map1, out.base);
    return finish(api, vm, out, outn);
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_b16_encode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "b16_encode(data)");
    size_t n = 0;
    (void)need_bytes(api, vm, api->arg(vm, 0), &n, "b16_encode");
    uint8_t *out_p = nullptr;
    pyl_value res = alloc_bytes_uninit(api, vm, n * 2, &out_p);
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b16_encode");
    b16_enc(d, n, out_p);
    return res;
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_b16_decode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "b16_decode(data, casefold=False)");
    bool casefold = arg_bool(api, vm, 1);
    size_t n = 0;
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b16_decode");
    uint8_t tab[256];
    b16_dec_tab(tab, casefold);
    OutBuf out(n / 2);
    size_t outn = b16_dec(api, vm, d, n, tab, out.base);
    return finish(api, vm, out, outn);
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_b85_encode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "b85_encode(data)");
    size_t n = 0;
    (void)need_bytes(api, vm, api->arg(vm, 0), &n, "b85_encode");
    uint8_t *out_p = nullptr;
    pyl_value res = alloc_bytes_uninit(api, vm, b85_enc_len(n), &out_p);
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b85_encode");
    (void)b85_enc(d, n, out_p);
    return res;
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_b85_decode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "b85_decode(data)");
    size_t n = 0;
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "b85_decode");
    uint8_t tab[256];
    memset(tab, 255, 256);
    for (int i = 0; i < 85; i++)
        tab[(uint8_t)KB85[i]] = (uint8_t)i;
    OutBuf out(b85_dec_len(n) + 4);
    size_t outn = b85_dec(api, vm, d, n, tab, out.base);
    return finish(api, vm, out, outn);
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_a85_encode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "a85_encode(data, foldspaces=False)");
    bool foldspaces = arg_bool(api, vm, 1);
    size_t n = 0;
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "a85_encode");
    OutBuf out(a85_enc_upper(n));
    size_t outn = a85_enc(d, n, foldspaces, out.base);
    return finish(api, vm, out, outn);
}
EXT_ENTRY_CATCH(api, vm, base64)

static pyl_value f_a85_decode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    no_kw(api, vm);
    need_args(api, vm, 1, "a85_decode(data, foldspaces=False, ignorechars=...)");
    bool foldspaces = arg_bool(api, vm, 1);
    size_t n = 0;
    const uint8_t *d = need_bytes(api, vm, api->arg(vm, 0), &n, "a85_decode");
    // ignorechars：默认空白集；显式 None → TypeError（CPython 同型：对 None 迭代即错）
    static const uint8_t IGN_DFLT[] = {' ', '\t', '\n', '\r', '\v'};
    bool ign_tab[256];
    memset(ign_tab, 0, sizeof(ign_tab));
    pyl_value ignv = api->arg(vm, 2);
    if (ignv != PYL_UNDEF) {
        if (ignv == PYL_NONE)
            TYPE_FAIL(api, vm, "a bytes-like object is required, not 'NoneType'");
        size_t ign_n = 0;
        const uint8_t *ign = need_bytes(api, vm, ignv, &ign_n, "a85_decode ignorechars");
        for (size_t i = 0; i < ign_n; i++)
            ign_tab[ign[i]] = true;
    } else {
        for (uint8_t c : IGN_DFLT)
            ign_tab[c] = true;
    }
    size_t ndig = 0;
    size_t outn = a85_count(api, vm, d, n, foldspaces, ign_tab, &ndig);
    OutBuf out(outn + 4);
    a85_write(d, n, foldspaces, out.base);
    return finish(api, vm, out, outn);
}
EXT_ENTRY_CATCH(api, vm, base64)

// ---------------- 模块入口 ----------------

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__base64(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value m = api->new_module(vm, "_base64");
    api->module_set(vm, m, "b64_encode", api->new_function(vm, f_b64_encode, NULL));
    api->module_set(vm, m, "b64_decode", api->new_function(vm, f_b64_decode, NULL));
    api->module_set(vm, m, "b32_encode", api->new_function(vm, f_b32_encode, NULL));
    api->module_set(vm, m, "b32_decode", api->new_function(vm, f_b32_decode, NULL));
    api->module_set(vm, m, "b16_encode", api->new_function(vm, f_b16_encode, NULL));
    api->module_set(vm, m, "b16_decode", api->new_function(vm, f_b16_decode, NULL));
    api->module_set(vm, m, "b85_encode", api->new_function(vm, f_b85_encode, NULL));
    api->module_set(vm, m, "b85_decode", api->new_function(vm, f_b85_decode, NULL));
    api->module_set(vm, m, "a85_encode", api->new_function(vm, f_a85_encode, NULL));
    api->module_set(vm, m, "a85_decode", api->new_function(vm, f_a85_decode, NULL));
    return m;
}
EXT_ENTRY_CATCH(api, vm, _base64)

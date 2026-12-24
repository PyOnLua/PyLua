// simd_x86.cpp — x86-64 SIMD 后端（SSE2 基线 / AVX2 可选 / AVX-512 进一步优化）。
//
// 本文件独立于 VM / Fiber / GC，仅依赖标准库与 <immintrin.h>。
// UTF-8 校验采用 simdutf 9.6.0 风格的 3 表 nibble 查表算法（严格 RFC 3629）。

#if defined(__x86_64__) || defined(_M_X64)

#include "simd_internal.h"

#include <cstring>
#include <immintrin.h>

namespace pyl::simd::detail {
namespace {

// ===========================================================================
// 共用辅助：SIMD 循环结束后的尾部未完结多字节序列回退（最多 3 字节）
// ===========================================================================
inline size_t rewind_incomplete_tail(const uint8_t *u, size_t i, size_t *cp_adjust = nullptr) noexcept {
    if (i >= 1 && u[i - 1] >= 0xC0u) {
        if (cp_adjust)
            --(*cp_adjust);
        return i - 1;
    }
    if (i >= 2 && u[i - 2] >= 0xE0u) {
        if (cp_adjust)
            --(*cp_adjust);
        return i - 2;
    }
    if (i >= 3 && u[i - 3] >= 0xF0u) {
        if (cp_adjust)
            --(*cp_adjust);
        return i - 3;
    }
    return i;
}

// 标量尾部校验 + 可选码点计数（严格 RFC 3629）
inline bool tail_validate_utf8(const uint8_t *u, size_t n, size_t i, size_t *io_cp) noexcept {
    size_t cp_count = io_cp ? *io_cp : 0;
    while (i < n) {
        uint8_t b = u[i];
        if (b < 0x80u) {
            ++i;
            ++cp_count;
            continue;
        }
        uint32_t cp = 0;
        size_t need = 0;
        if (b >= 0xC2u && b <= 0xDFu) {
            need = 2;
            cp = b & 0x1Fu;
        } else if (b >= 0xE0u && b <= 0xEFu) {
            need = 3;
            cp = b & 0x0Fu;
        } else if (b >= 0xF0u && b <= 0xF4u) {
            need = 4;
            cp = b & 0x07u;
        } else {
            return false;
        }
        if (n - i < need)
            return false;
        for (size_t k = 1; k < need; ++k) {
            uint8_t c = u[i + k];
            if ((c & 0xC0u) != 0x80u)
                return false;
            cp = (cp << 6) | (c & 0x3Fu);
        }
        if ((cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu ||
            (need == 2 && cp < 0x80u) || (need == 3 && cp < 0x800u) || (need == 4 && cp < 0x10000u)) {
            return false;
        }
        i += need;
        ++cp_count;
    }
    if (io_cp)
        *io_cp = cp_count;
    return true;
}

// simdutf 9.6.0 3-table UTF-8 DFA 查表常量（16 字节，可广播到 256/512 位）
// 位定义：
//   0x01 TOO_SHORT | 0x02 TOO_LONG | 0x04 OVERLONG_3 | 0x08 TOO_LARGE
//   0x10 SURROGATE | 0x20 OVERLONG_2 | 0x40 OVERLONG_4 | 0x80 TWO_CONTS
constexpr uint8_t kB1High[16] = {
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, // 0..7: ASCII -> TOO_LONG
    0x80, 0x80, 0x80, 0x80,                         // 8..B: cont -> TWO_CONTS
    0x21,                                           // C: TOO_SHORT | OVERLONG_2
    0x01,                                           // D: TOO_SHORT
    0x15,                                           // E: TOO_SHORT | OVERLONG_3 | SURROGATE
    0x49,                                           // F: TOO_SHORT | TOO_LARGE | OVERLONG_4
};
constexpr uint8_t kB1Low[16] = {
    0xE7, // 0: CARRY(0x83) | OVERLONG_3(0x04) | OVERLONG_2(0x20) | OVERLONG_4(0x40)
    0xA3, // 1: CARRY(0x83) | OVERLONG_2(0x20)
    0x83, // 2: CARRY
    0x83, // 3: CARRY
    0x8B, // 4: CARRY(0x83) | TOO_LARGE(0x08)
    0xCB, // 5: CARRY(0x83) | TOO_LARGE(0x08) | OVERLONG_4(0x40)
    0xCB, // 6
    0xCB, // 7
    0xCB, // 8
    0xCB, // 9
    0xCB, // A
    0xCB, // B
    0xCB, // C
    0xDB, // D: CARRY(0x83) | TOO_LARGE(0x08) | OVERLONG_4(0x40) | SURROGATE(0x10)
    0xCB, // E
    0xCB, // F
};
constexpr uint8_t kB2High[16] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, // 0..7: TOO_SHORT
    0xE6,                                           // 8: TOO_LONG(0x02)|OVERLONG_3(0x04)|OVERLONG_2(0x20)|OVERLONG_4(0x40)|TWO_CONTS(0x80)
    0xAE,                                           // 9: TOO_LONG(0x02)|OVERLONG_3(0x04)|TOO_LARGE(0x08)|OVERLONG_2(0x20)|TWO_CONTS(0x80)
    0xBA,                                           // A: TOO_LONG(0x02)|TOO_LARGE(0x08)|SURROGATE(0x10)|OVERLONG_2(0x20)|TWO_CONTS(0x80)
    0xBA,                                           // B: 同 A
    0x01, 0x01, 0x01, 0x01,                         // C..F: TOO_SHORT
};

// ===========================================================================
// 1. SSE2 后端（x86-64 基线：不使用 SSSE3+ 指令）
// ===========================================================================

bool sse2_is_ascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        if (_mm_movemask_epi8(v) != 0)
            return false;
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return false;
    }
    return true;
}

size_t sse2_find_first_nonascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        int mask = _mm_movemask_epi8(v);
        if (mask != 0)
            return i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return i;
    }
    return n;
}

bool sse2_validate_utf8_impl(const char *p, size_t n, size_t *out_cp) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    size_t cp_count = 0;
    while (i < n) {
        if (u[i] < 0x80u) {
            while (i + 16 <= n) {
                __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(u + i));
                if (_mm_movemask_epi8(v) != 0)
                    break;
                i += 16;
                cp_count += 16;
            }
            while (i < n && u[i] < 0x80u) {
                ++i;
                ++cp_count;
            }
            continue;
        }
        uint8_t b = u[i];
        uint32_t cp = 0;
        size_t need = 0;
        if (b >= 0xC2u && b <= 0xDFu) {
            need = 2;
            cp = b & 0x1Fu;
        } else if (b >= 0xE0u && b <= 0xEFu) {
            need = 3;
            cp = b & 0x0Fu;
        } else if (b >= 0xF0u && b <= 0xF4u) {
            need = 4;
            cp = b & 0x07u;
        } else {
            return false;
        }
        if (n - i < need)
            return false;
        for (size_t k = 1; k < need; ++k) {
            uint8_t c = u[i + k];
            if ((c & 0xC0u) != 0x80u)
                return false;
            cp = (cp << 6) | (c & 0x3Fu);
        }
        if ((cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu ||
            (need == 2 && cp < 0x80u) || (need == 3 && cp < 0x800u) || (need == 4 && cp < 0x10000u)) {
            return false;
        }
        i += need;
        ++cp_count;
    }
    if (out_cp)
        *out_cp = cp_count;
    return true;
}

bool sse2_validate_utf8(const char *p, size_t n) noexcept {
    return sse2_validate_utf8_impl(p, n, nullptr);
}

size_t sse2_count_utf8_codepoints(const char *p, size_t n) noexcept {
    const __m128i thresh = _mm_set1_epi8(-65);
    size_t i = 0;
    size_t count = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        __m128i is_lead = _mm_cmpgt_epi8(v, thresh);
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(is_lead));
        count += static_cast<size_t>(__builtin_popcount(mask));
    }
    const auto *s = reinterpret_cast<const int8_t *>(p);
    for (; i < n; ++i) {
        if (s[i] > -65)
            ++count;
    }
    return count;
}

bool sse2_validate_and_count_utf8(const char *p, size_t n, size_t *out_cp) noexcept {
    return sse2_validate_utf8_impl(p, n, out_cp);
}

ptrdiff_t sse2_find_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m128i needle = _mm_set1_epi8(static_cast<char>(ch));
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(v, needle));
        if (mask != 0)
            return static_cast<ptrdiff_t>(i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask))));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) == ch)
            return static_cast<ptrdiff_t>(i);
    }
    return -1;
}

ptrdiff_t sse2_rfind_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m128i needle = _mm_set1_epi8(static_cast<char>(ch));
    size_t i = n;
    while (i >= 16) {
        i -= 16;
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(v, needle));
        if (mask != 0) {
            unsigned bit = 31u - static_cast<unsigned>(__builtin_clz(static_cast<unsigned>(mask)));
            return static_cast<ptrdiff_t>(i + bit);
        }
    }
    for (; i > 0; --i) {
        if (static_cast<uint8_t>(p[i - 1]) == ch)
            return static_cast<ptrdiff_t>(i - 1);
    }
    return -1;
}

size_t sse2_count_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m128i needle = _mm_set1_epi8(static_cast<char>(ch));
    size_t i = 0;
    size_t cnt = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, needle)));
        cnt += static_cast<size_t>(__builtin_popcount(mask));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) == ch)
            ++cnt;
    }
    return cnt;
}

size_t sse2_scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                             uint32_t *out_indices, size_t out_cap) noexcept {
    const __m128i vmask = _mm_set1_epi64x(static_cast<long long>(tag_mask));
    const __m128i vval = _mm_set1_epi64x(static_cast<long long>(tag_val));
    size_t hits = 0;
    size_t i = 0;
    for (; i + 2 <= count && hits + 2 <= out_cap; i += 2) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(values + i));
        __m128i masked = _mm_and_si128(v, vmask);
        __m128i eq32 = _mm_cmpeq_epi32(masked, vval);
        int m = _mm_movemask_epi8(eq32);
        if ((m & 0x00FF) == 0x00FF)
            out_indices[hits++] = static_cast<uint32_t>(i);
        if ((m & 0xFF00) == 0xFF00)
            out_indices[hits++] = static_cast<uint32_t>(i + 1);
    }
    for (; i < count && hits < out_cap; ++i) {
        if ((values[i] & tag_mask) == tag_val)
            out_indices[hits++] = static_cast<uint32_t>(i);
    }
    return hits;
}

// ===========================================================================
// 2. AVX2 后端（32 字节向量 + simdutf 3-table UTF-8 校验）
// ===========================================================================

__attribute__((target("avx2,popcnt")))
bool avx2_is_ascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        if (_mm256_movemask_epi8(v) != 0)
            return false;
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return false;
    }
    return true;
}

__attribute__((target("avx2,popcnt")))
size_t avx2_find_first_nonascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        int mask = _mm256_movemask_epi8(v);
        if (mask != 0)
            return i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return i;
    }
    return n;
}

__attribute__((target("avx2,popcnt")))
inline __m256i avx2_load_table(const uint8_t t[16]) noexcept {
    __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(t));
    return _mm256_broadcastsi128_si256(lo);
}

__attribute__((target("avx2,popcnt")))
bool avx2_validate_utf8_impl(const char *p, size_t n, size_t *out_cp) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const __m256i b1h_tbl = avx2_load_table(kB1High);
    const __m256i b1l_tbl = avx2_load_table(kB1Low);
    const __m256i b2h_tbl = avx2_load_table(kB2High);
    const __m256i mask_0f = _mm256_set1_epi8(0x0F);
    const __m256i k_df = _mm256_set1_epi8(static_cast<char>(0xDFu));
    const __m256i k_ef = _mm256_set1_epi8(static_cast<char>(0xEFu));
    const __m256i k_80 = _mm256_set1_epi8(static_cast<char>(0x80u));
    const __m256i k_thresh = _mm256_set1_epi8(-65);

    __m256i prev = _mm256_setzero_si256();
    __m256i error = _mm256_setzero_si256();
    bool prev_ascii = true;
    size_t cp_count = 0;
    size_t i = 0;

    for (; i + 32 <= n; i += 32) {
        __m256i curr = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(u + i));
        bool curr_ascii = (_mm256_movemask_epi8(curr) == 0);
        if (curr_ascii && prev_ascii) {
            if (out_cp)
                cp_count += 32;
            prev = curr;
            continue;
        }
        if (out_cp) {
            unsigned lmask = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpgt_epi8(curr, k_thresh)));
            cp_count += static_cast<size_t>(__builtin_popcount(lmask));
        }

        // 跨 128-bit lane 拼接 prev[16..31] 与 curr[0..15]
        __m256i prev_lane = _mm256_permute2x128_si256(prev, curr, 0x21);
        __m256i prev1 = _mm256_alignr_epi8(curr, prev_lane, 15);
        __m256i prev2 = _mm256_alignr_epi8(curr, prev_lane, 14);
        __m256i prev3 = _mm256_alignr_epi8(curr, prev_lane, 13);

        __m256i prev1_hi = _mm256_and_si256(_mm256_srli_epi16(prev1, 4), mask_0f);
        __m256i prev1_lo = _mm256_and_si256(prev1, mask_0f);
        __m256i curr_hi = _mm256_and_si256(_mm256_srli_epi16(curr, 4), mask_0f);

        __m256i b1h = _mm256_shuffle_epi8(b1h_tbl, prev1_hi);
        __m256i b1l = _mm256_shuffle_epi8(b1l_tbl, prev1_lo);
        __m256i b2h = _mm256_shuffle_epi8(b2h_tbl, curr_hi);

        __m256i p2_34 = _mm256_subs_epu8(prev2, k_df);
        __m256i p3_4 = _mm256_subs_epu8(prev3, k_ef);
        __m256i any_23 = _mm256_or_si256(p2_34, p3_4);
        __m256i must23 = _mm256_and_si256(_mm256_cmpgt_epi8(any_23, _mm256_setzero_si256()), k_80);

        __m256i err = _mm256_xor_si256(_mm256_and_si256(_mm256_and_si256(b1h, b1l), b2h), must23);
        error = _mm256_or_si256(error, err);

        prev = curr;
        prev_ascii = curr_ascii;
    }

    if (!_mm256_testz_si256(error, error))
        return false;

    i = rewind_incomplete_tail(u, i, out_cp ? &cp_count : nullptr);
    if (!tail_validate_utf8(u, n, i, out_cp ? &cp_count : nullptr))
        return false;
    if (out_cp)
        *out_cp = cp_count;
    return true;
}

__attribute__((target("avx2,popcnt")))
bool avx2_validate_utf8(const char *p, size_t n) noexcept {
    return avx2_validate_utf8_impl(p, n, nullptr);
}

__attribute__((target("avx2,popcnt")))
size_t avx2_count_utf8_codepoints(const char *p, size_t n) noexcept {
    const __m256i thresh = _mm256_set1_epi8(-65);
    size_t i = 0;
    size_t count = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpgt_epi8(v, thresh)));
        count += static_cast<size_t>(__builtin_popcount(mask));
    }
    const auto *s = reinterpret_cast<const int8_t *>(p);
    for (; i < n; ++i) {
        if (s[i] > -65)
            ++count;
    }
    return count;
}

__attribute__((target("avx2,popcnt")))
bool avx2_validate_and_count_utf8(const char *p, size_t n, size_t *out_cp) noexcept {
    return avx2_validate_utf8_impl(p, n, out_cp);
}

__attribute__((target("avx2,popcnt")))
ptrdiff_t avx2_find_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m256i needle = _mm256_set1_epi8(static_cast<char>(ch));
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        int mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, needle));
        if (mask != 0)
            return static_cast<ptrdiff_t>(i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask))));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) == ch)
            return static_cast<ptrdiff_t>(i);
    }
    return -1;
}

__attribute__((target("avx2,popcnt")))
ptrdiff_t avx2_rfind_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m256i needle = _mm256_set1_epi8(static_cast<char>(ch));
    size_t i = n;
    while (i >= 32) {
        i -= 32;
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        int mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(v, needle));
        if (mask != 0) {
            unsigned bit = 31u - static_cast<unsigned>(__builtin_clz(static_cast<unsigned>(mask)));
            return static_cast<ptrdiff_t>(i + bit);
        }
    }
    for (; i > 0; --i) {
        if (static_cast<uint8_t>(p[i - 1]) == ch)
            return static_cast<ptrdiff_t>(i - 1);
    }
    return -1;
}

__attribute__((target("avx2,popcnt")))
size_t avx2_count_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m256i needle = _mm256_set1_epi8(static_cast<char>(ch));
    size_t i = 0;
    size_t cnt = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, needle)));
        cnt += static_cast<size_t>(__builtin_popcount(mask));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) == ch)
            ++cnt;
    }
    return cnt;
}

__attribute__((target("avx2,popcnt")))
size_t avx2_scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                             uint32_t *out_indices, size_t out_cap) noexcept {
    const __m256i vmask = _mm256_set1_epi64x(static_cast<long long>(tag_mask));
    const __m256i vval = _mm256_set1_epi64x(static_cast<long long>(tag_val));
    size_t hits = 0;
    size_t i = 0;
    for (; i + 4 <= count && hits + 4 <= out_cap; i += 4) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(values + i));
        __m256i eq = _mm256_cmpeq_epi64(_mm256_and_si256(v, vmask), vval);
        unsigned m = static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(eq)));
        while (m) {
            unsigned bit = static_cast<unsigned>(__builtin_ctz(m));
            out_indices[hits++] = static_cast<uint32_t>(i + bit);
            m &= m - 1u;
        }
    }
    for (; i < count && hits < out_cap; ++i) {
        if ((values[i] & tag_mask) == tag_val)
            out_indices[hits++] = static_cast<uint32_t>(i);
    }
    return hits;
}

// ===========================================================================
// 3. AVX-512 后端（F + BW + VL，64 字节向量 + simdutf 3-table UTF-8 校验）
// ===========================================================================

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_is_ascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        if (_mm512_movepi8_mask(v) != 0)
            return false;
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return false;
    }
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_find_first_nonascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        uint64_t mask = static_cast<uint64_t>(_mm512_movepi8_mask(v));
        if (mask != 0)
            return i + static_cast<size_t>(__builtin_ctzll(mask));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return i;
    }
    return n;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
inline __m512i avx512_load_table(const uint8_t t[16]) noexcept {
    __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i *>(t));
    return _mm512_broadcast_i32x4(lo);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_validate_utf8_impl(const char *p, size_t n, size_t *out_cp) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const __m512i b1h_tbl = avx512_load_table(kB1High);
    const __m512i b1l_tbl = avx512_load_table(kB1Low);
    const __m512i b2h_tbl = avx512_load_table(kB2High);
    const __m512i mask_0f = _mm512_set1_epi8(0x0F);
    const __m512i k_df = _mm512_set1_epi8(static_cast<char>(0xDFu));
    const __m512i k_ef = _mm512_set1_epi8(static_cast<char>(0xEFu));
    const __m512i k_80 = _mm512_set1_epi8(static_cast<char>(0x80u));
    const __m512i k_thresh = _mm512_set1_epi8(-65);

    __m512i prev = _mm512_setzero_si512();
    __m512i error = _mm512_setzero_si512();
    bool prev_ascii = true;
    size_t cp_count = 0;
    size_t i = 0;

    for (; i + 64 <= n; i += 64) {
        __m512i curr = _mm512_loadu_si512(reinterpret_cast<const void *>(u + i));
        bool curr_ascii = (_mm512_movepi8_mask(curr) == 0);
        if (curr_ascii && prev_ascii) {
            if (out_cp)
                cp_count += 64;
            prev = curr;
            continue;
        }
        if (out_cp) {
            uint64_t lmask = static_cast<uint64_t>(_mm512_cmpgt_epi8_mask(curr, k_thresh));
            cp_count += static_cast<size_t>(__builtin_popcountll(lmask));
        }

        // 先按 16 字节粒度跨 4 个 128-bit lane 对齐，得到每个 lane 的前一 16 字节块，再做 1/2/3 字节移位
        __m512i prev_16 = _mm512_alignr_epi32(curr, prev, 12);
        __m512i prev1 = _mm512_alignr_epi8(curr, prev_16, 15);
        __m512i prev2 = _mm512_alignr_epi8(curr, prev_16, 14);
        __m512i prev3 = _mm512_alignr_epi8(curr, prev_16, 13);

        __m512i prev1_hi = _mm512_and_si512(_mm512_srli_epi16(prev1, 4), mask_0f);
        __m512i prev1_lo = _mm512_and_si512(prev1, mask_0f);
        __m512i curr_hi = _mm512_and_si512(_mm512_srli_epi16(curr, 4), mask_0f);

        __m512i b1h = _mm512_shuffle_epi8(b1h_tbl, prev1_hi);
        __m512i b1l = _mm512_shuffle_epi8(b1l_tbl, prev1_lo);
        __m512i b2h = _mm512_shuffle_epi8(b2h_tbl, curr_hi);

        __m512i p2_34 = _mm512_subs_epu8(prev2, k_df);
        __m512i p3_4 = _mm512_subs_epu8(prev3, k_ef);
        __m512i any_23 = _mm512_or_si512(p2_34, p3_4);
        __m512i must23 = _mm512_maskz_mov_epi8(_mm512_test_epi8_mask(any_23, any_23), k_80);

        __m512i err = _mm512_xor_si512(_mm512_and_si512(_mm512_and_si512(b1h, b1l), b2h), must23);
        error = _mm512_or_si512(error, err);

        prev = curr;
        prev_ascii = curr_ascii;
    }

    if (_mm512_test_epi8_mask(error, error) != 0)
        return false;

    i = rewind_incomplete_tail(u, i, out_cp ? &cp_count : nullptr);
    if (!tail_validate_utf8(u, n, i, out_cp ? &cp_count : nullptr))
        return false;
    if (out_cp)
        *out_cp = cp_count;
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_validate_utf8(const char *p, size_t n) noexcept {
    return avx512_validate_utf8_impl(p, n, nullptr);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_count_utf8_codepoints(const char *p, size_t n) noexcept {
    const __m512i thresh = _mm512_set1_epi8(-65);
    size_t i = 0;
    size_t count = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        uint64_t mask = static_cast<uint64_t>(_mm512_cmpgt_epi8_mask(v, thresh));
        count += static_cast<size_t>(__builtin_popcountll(mask));
    }
    const auto *s = reinterpret_cast<const int8_t *>(p);
    for (; i < n; ++i) {
        if (s[i] > -65)
            ++count;
    }
    return count;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_validate_and_count_utf8(const char *p, size_t n, size_t *out_cp) noexcept {
    return avx512_validate_utf8_impl(p, n, out_cp);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
ptrdiff_t avx512_find_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m512i needle = _mm512_set1_epi8(static_cast<char>(ch));
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        uint64_t mask = static_cast<uint64_t>(_mm512_cmpeq_epi8_mask(v, needle));
        if (mask != 0)
            return static_cast<ptrdiff_t>(i + static_cast<size_t>(__builtin_ctzll(mask)));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) == ch)
            return static_cast<ptrdiff_t>(i);
    }
    return -1;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
ptrdiff_t avx512_rfind_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m512i needle = _mm512_set1_epi8(static_cast<char>(ch));
    size_t i = n;
    while (i >= 64) {
        i -= 64;
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        uint64_t mask = static_cast<uint64_t>(_mm512_cmpeq_epi8_mask(v, needle));
        if (mask != 0) {
            unsigned bit = 63u - static_cast<unsigned>(__builtin_clzll(mask));
            return static_cast<ptrdiff_t>(i + bit);
        }
    }
    for (; i > 0; --i) {
        if (static_cast<uint8_t>(p[i - 1]) == ch)
            return static_cast<ptrdiff_t>(i - 1);
    }
    return -1;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_count_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const __m512i needle = _mm512_set1_epi8(static_cast<char>(ch));
    size_t i = 0;
    size_t cnt = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        uint64_t mask = static_cast<uint64_t>(_mm512_cmpeq_epi8_mask(v, needle));
        cnt += static_cast<size_t>(__builtin_popcountll(mask));
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) == ch)
            ++cnt;
    }
    return cnt;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                               uint32_t *out_indices, size_t out_cap) noexcept {
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(tag_mask));
    const __m512i vval = _mm512_set1_epi64(static_cast<long long>(tag_val));
    size_t hits = 0;
    size_t i = 0;
    for (; i + 8 <= count && hits + 8 <= out_cap; i += 8) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(values + i));
        unsigned m = static_cast<unsigned>(_mm512_cmpeq_epi64_mask(_mm512_and_si512(v, vmask), vval));
        while (m) {
            unsigned bit = static_cast<unsigned>(__builtin_ctz(m));
            out_indices[hits++] = static_cast<uint32_t>(i + bit);
            m &= m - 1u;
        }
    }
    for (; i < count && hits < out_cap; ++i) {
        if ((values[i] & tag_mask) == tag_val)
            out_indices[hits++] = static_cast<uint32_t>(i);
    }
    return hits;
}

const Ops kSse2Ops = {
    Backend::SSE2,
    sse2_is_ascii,
    sse2_find_first_nonascii,
    sse2_validate_utf8,
    sse2_count_utf8_codepoints,
    sse2_validate_and_count_utf8,
    sse2_find_byte,
    sse2_rfind_byte,
    sse2_count_byte,
    sse2_scan_tagged_ptrs,
};

const Ops kAvx2Ops = {
    Backend::AVX2,
    avx2_is_ascii,
    avx2_find_first_nonascii,
    avx2_validate_utf8,
    avx2_count_utf8_codepoints,
    avx2_validate_and_count_utf8,
    avx2_find_byte,
    avx2_rfind_byte,
    avx2_count_byte,
    avx2_scan_tagged_ptrs,
};

const Ops kAvx512Ops = {
    Backend::AVX512,
    avx512_is_ascii,
    avx512_find_first_nonascii,
    avx512_validate_utf8,
    avx512_count_utf8_codepoints,
    avx512_validate_and_count_utf8,
    avx512_find_byte,
    avx512_rfind_byte,
    avx512_count_byte,
    avx512_scan_tagged_ptrs,
};

} // namespace

const Ops *get_sse2_ops() noexcept { return &kSse2Ops; }
const Ops *get_avx2_ops() noexcept { return &kAvx2Ops; }
const Ops *get_avx512_ops() noexcept { return &kAvx512Ops; }

} // namespace pyl::simd::detail

#endif // __x86_64__ || _M_X64

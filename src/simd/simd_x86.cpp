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

// ===========================================================================
// 4. 扩展原语：SSE2 / AVX2 / AVX-512
// ===========================================================================

inline uint32_t x86_hash_bytes(const char *p, size_t n) noexcept { return get_scalar_ops()->hash_bytes(p, n); }

// ---- SSE2 扩展 ----
void sse2_ascii_to_lower(const char *src, char *dst, size_t n) noexcept {
    const __m128i lo = _mm_set1_epi8('A' - 1);
    const __m128i hi = _mm_set1_epi8('Z' + 1);
    const __m128i bit = _mm_set1_epi8(0x20);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        __m128i ge_a = _mm_cmpgt_epi8(v, lo);
        __m128i le_z = _mm_cmpgt_epi8(hi, v);
        __m128i mask = _mm_and_si128(ge_a, le_z);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_or_si128(v, _mm_and_si128(mask, bit)));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c | 0x20u) : c);
    }
}

void sse2_ascii_to_upper(const char *src, char *dst, size_t n) noexcept {
    const __m128i lo = _mm_set1_epi8('a' - 1);
    const __m128i hi = _mm_set1_epi8('z' + 1);
    const __m128i bit = _mm_set1_epi8(0x20);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        __m128i ge_a = _mm_cmpgt_epi8(v, lo);
        __m128i le_z = _mm_cmpgt_epi8(hi, v);
        __m128i mask = _mm_and_si128(ge_a, le_z);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_andnot_si128(_mm_and_si128(mask, bit), v));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'a' && c <= 'z') ? (c & ~0x20u) : c);
    }
}

bool sse2_ascii_all_digits(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m128i lo = _mm_set1_epi8('0' - 1);
    const __m128i hi = _mm_set1_epi8('9' + 1);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        __m128i ok = _mm_and_si128(_mm_cmpgt_epi8(v, lo), _mm_cmpgt_epi8(hi, v));
        if (_mm_movemask_epi8(ok) != 0xFFFF)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c < '0' || c > '9')
            return false;
    }
    return true;
}

bool sse2_ascii_all_alpha(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m128i bit = _mm_set1_epi8(0x20);
    const __m128i lo = _mm_set1_epi8('a' - 1);
    const __m128i hi = _mm_set1_epi8('z' + 1);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_or_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i)), bit);
        __m128i ok = _mm_and_si128(_mm_cmpgt_epi8(v, lo), _mm_cmpgt_epi8(hi, v));
        if (_mm_movemask_epi8(ok) != 0xFFFF)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]) | 0x20u;
        if (c < 'a' || c > 'z')
            return false;
    }
    return true;
}

bool sse2_ascii_all_alnum(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m128i bit = _mm_set1_epi8(0x20);
    const __m128i dlo = _mm_set1_epi8('0' - 1);
    const __m128i dhi = _mm_set1_epi8('9' + 1);
    const __m128i alo = _mm_set1_epi8('a' - 1);
    const __m128i ahi = _mm_set1_epi8('z' + 1);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        __m128i lc = _mm_or_si128(raw, bit);
        __m128i is_d = _mm_and_si128(_mm_cmpgt_epi8(raw, dlo), _mm_cmpgt_epi8(dhi, raw));
        __m128i is_a = _mm_and_si128(_mm_cmpgt_epi8(lc, alo), _mm_cmpgt_epi8(ahi, lc));
        if (_mm_movemask_epi8(_mm_or_si128(is_d, is_a)) != 0xFFFF)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t raw = static_cast<uint8_t>(p[i]);
        uint8_t lc = raw | 0x20u;
        if (!((raw >= '0' && raw <= '9') || (lc >= 'a' && lc <= 'z')))
            return false;
    }
    return true;
}

bool sse2_ascii_all_space(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m128i sp = _mm_set1_epi8(' ');
    const __m128i lo = _mm_set1_epi8(0x08);
    const __m128i hi = _mm_set1_epi8(0x0E);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        __m128i ok = _mm_or_si128(_mm_cmpeq_epi8(v, sp), _mm_and_si128(_mm_cmpgt_epi8(v, lo), _mm_cmpgt_epi8(hi, v)));
        if (_mm_movemask_epi8(ok) != 0xFFFF)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c != ' ' && !(c >= 0x09u && c <= 0x0Du))
            return false;
    }
    return true;
}

ptrdiff_t sse2_find_substr(const char *haystack, size_t n, const char *needle, size_t m) noexcept {
    if (m == 0)
        return 0;
    if (m > n)
        return -1;
    if (m == 1)
        return sse2_find_byte(haystack, n, static_cast<uint8_t>(needle[0]));
    const __m128i vfirst = _mm_set1_epi8(needle[0]);
    const __m128i vlast = _mm_set1_epi8(needle[m - 1]);
    const size_t limit = n - m;
    size_t i = 0;
    for (; i + 16 <= limit + 1; i += 16) {
        __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i *>(haystack + i));
        __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i *>(haystack + i + m - 1));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_and_si128(_mm_cmpeq_epi8(a, vfirst), _mm_cmpeq_epi8(b, vlast))));
        while (mask) {
            unsigned bit = static_cast<unsigned>(__builtin_ctz(mask));
            size_t pos = i + bit;
            if (m == 2 || std::memcmp(haystack + pos + 1, needle + 1, m - 2) == 0)
                return static_cast<ptrdiff_t>(pos);
            mask &= mask - 1u;
        }
    }
    for (; i <= limit; ++i) {
        if (haystack[i] == needle[0] && haystack[i + m - 1] == needle[m - 1]) {
            if (m == 2 || std::memcmp(haystack + i + 1, needle + 1, m - 2) == 0)
                return static_cast<ptrdiff_t>(i);
        }
    }
    return -1;
}

size_t sse2_utf8_to_utf16_ascii(const char *src, size_t n, uint16_t *dst, bool big_endian) noexcept {
    const __m128i zero = _mm_setzero_si128();
    size_t i = 0;
    if (!big_endian) {
        for (; i + 16 <= n; i += 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
            if (_mm_movemask_epi8(v) != 0)
                break;
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_unpacklo_epi8(v, zero));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 8), _mm_unpackhi_epi8(v, zero));
        }
    } else {
        for (; i + 16 <= n; i += 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
            if (_mm_movemask_epi8(v) != 0)
                break;
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_unpacklo_epi8(zero, v));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 8), _mm_unpackhi_epi8(zero, v));
        }
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        if (c & 0x80u)
            break;
        dst[i] = big_endian ? static_cast<uint16_t>(c << 8) : static_cast<uint16_t>(c);
    }
    return i;
}

size_t sse2_utf16_to_utf8_ascii(const uint16_t *src, size_t n_units, char *dst, bool big_endian) noexcept {
    if (!big_endian) {
        const __m128i mask_hi = _mm_set1_epi16(static_cast<short>(0xFF80u));
        size_t i = 0;
        for (; i + 16 <= n_units; i += 16) {
            __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
            __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i + 8));
            if (_mm_movemask_epi8(_mm_cmpeq_epi16(_mm_and_si128(_mm_or_si128(v0, v1), mask_hi), _mm_setzero_si128())) != 0xFFFF)
                break;
            __m128i packed = _mm_packus_epi16(v0, v1);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), packed);
        }
        for (; i < n_units; ++i) {
            uint16_t u = src[i];
            if (u >= 0x80u)
                break;
            dst[i] = static_cast<char>(u);
        }
        return i;
    }
    return get_scalar_ops()->utf16_to_utf8_ascii(src, n_units, dst, big_endian);
}

size_t sse2_utf8_to_utf32_ascii(const char *src, size_t n, uint32_t *dst, bool big_endian) noexcept {
    if (!big_endian) {
        const __m128i zero = _mm_setzero_si128();
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
            if (_mm_movemask_epi8(v) != 0)
                break;
            __m128i lo16 = _mm_unpacklo_epi8(v, zero);
            __m128i hi16 = _mm_unpackhi_epi8(v, zero);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), _mm_unpacklo_epi16(lo16, zero));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 4), _mm_unpackhi_epi16(lo16, zero));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 8), _mm_unpacklo_epi16(hi16, zero));
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 12), _mm_unpackhi_epi16(hi16, zero));
        }
        for (; i < n; ++i) {
            uint8_t c = static_cast<uint8_t>(src[i]);
            if (c & 0x80u)
                break;
            dst[i] = static_cast<uint32_t>(c);
        }
        return i;
    }
    return get_scalar_ops()->utf8_to_utf32_ascii(src, n, dst, big_endian);
}

size_t sse2_latin1_to_utf8(const uint8_t *src, size_t n, char *dst) noexcept {
    size_t i = 0;
    size_t w = 0;
    while (i + 16 <= n) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
        if (_mm_movemask_epi8(v) == 0) {
            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + w), v);
            i += 16;
            w += 16;
            continue;
        }
        for (size_t j = 0; j < 16; ++j) {
            uint8_t c = src[i + j];
            if (c < 0x80u) {
                dst[w++] = static_cast<char>(c);
            } else {
                dst[w++] = static_cast<char>(0xC0u | (c >> 6));
                dst[w++] = static_cast<char>(0x80u | (c & 0x3Fu));
            }
        }
        i += 16;
    }
    return w + get_scalar_ops()->latin1_to_utf8(src + i, n - i, dst + w);
}

bool sse2_is_all_zero_u64(const uint64_t *p, size_t count) noexcept {
    size_t i = 0;
    __m128i acc = _mm_setzero_si128();
    for (; i + 2 <= count; i += 2)
        acc = _mm_or_si128(acc, _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i)));
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(acc, _mm_setzero_si128())) != 0xFFFF)
        return false;
    for (; i < count; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

bool sse2_sum_int48_values(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum) noexcept {
    return get_scalar_ops()->sum_int48_values(values, count, init, out_sum);
}

ptrdiff_t sse2_find_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                               uint64_t target, size_t *out_stopped_at) noexcept {
    const __m128i vmask = _mm_set1_epi64x(static_cast<long long>(tag_mask));
    const __m128i vval = _mm_set1_epi64x(static_cast<long long>(tag_val));
    const __m128i vtgt = _mm_set1_epi64x(static_cast<long long>(target));
    size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(values + i));
        __m128i tag_ok = _mm_cmpeq_epi32(_mm_and_si128(v, vmask), vval);
        if (_mm_movemask_epi8(tag_ok) != 0xFFFF)
            break;
        __m128i hit = _mm_cmpeq_epi32(v, vtgt);
        int hm = _mm_movemask_epi8(hit);
        if ((hm & 0x00FF) == 0x00FF)
            return static_cast<ptrdiff_t>(i);
        if ((hm & 0xFF00) == 0xFF00)
            return static_cast<ptrdiff_t>(i + 1);
    }
    size_t tail_stop = 0;
    ptrdiff_t r = get_scalar_ops()->find_u64_tagged(values + i, count - i, tag_mask, tag_val, target, &tail_stop);
    if (r >= 0)
        return static_cast<ptrdiff_t>(i) + r;
    if (out_stopped_at)
        *out_stopped_at = i + tail_stop;
    return -1;
}

bool sse2_count_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                           uint64_t target, size_t *out_count) noexcept {
    const __m128i vmask = _mm_set1_epi64x(static_cast<long long>(tag_mask));
    const __m128i vval = _mm_set1_epi64x(static_cast<long long>(tag_val));
    const __m128i vtgt = _mm_set1_epi64x(static_cast<long long>(target));
    size_t cnt = 0;
    size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(values + i));
        __m128i tag_ok = _mm_cmpeq_epi32(_mm_and_si128(v, vmask), vval);
        if (_mm_movemask_epi8(tag_ok) != 0xFFFF)
            return false;
        int hm = _mm_movemask_epi8(_mm_cmpeq_epi32(v, vtgt));
        cnt += ((hm & 0x00FF) == 0x00FF) + ((hm & 0xFF00) == 0xFF00);
    }
    size_t tail_cnt = 0;
    if (!get_scalar_ops()->count_u64_tagged(values + i, count - i, tag_mask, tag_val, target, &tail_cnt))
        return false;
    *out_count = cnt + tail_cnt;
    return true;
}

uint16_t sse2_swiss_match_tag(const uint8_t *ctrl16, uint8_t tag) noexcept {
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(ctrl16));
    return static_cast<uint16_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8(static_cast<char>(tag)))));
}

uint16_t sse2_swiss_match_empty(const uint8_t *ctrl16) noexcept {
    return sse2_swiss_match_tag(ctrl16, 0x80u);
}

size_t sse2_find_any_of_4(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept {
    const __m128i v0 = _mm_set1_epi8(static_cast<char>(c0));
    const __m128i v1 = _mm_set1_epi8(static_cast<char>(c1));
    const __m128i v2 = _mm_set1_epi8(static_cast<char>(c2));
    const __m128i v3 = _mm_set1_epi8(static_cast<char>(c3));
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        __m128i hit = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, v0), _mm_cmpeq_epi8(v, v1)),
                                   _mm_or_si128(_mm_cmpeq_epi8(v, v2), _mm_cmpeq_epi8(v, v3)));
        int mask = _mm_movemask_epi8(hit);
        if (mask != 0)
            return i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(mask)));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c == c0 || c == c1 || c == c2 || c == c3)
            return i;
    }
    return n;
}

// ---- AVX2 扩展 ----
__attribute__((target("avx2,popcnt")))
void avx2_ascii_to_lower(const char *src, char *dst, size_t n) noexcept {
    const __m256i lo = _mm256_set1_epi8('A' - 1);
    const __m256i hi = _mm256_set1_epi8('Z' + 1);
    const __m256i bit = _mm256_set1_epi8(0x20);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        __m256i mask = _mm256_and_si256(_mm256_cmpgt_epi8(v, lo), _mm256_cmpgt_epi8(hi, v));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), _mm256_or_si256(v, _mm256_and_si256(mask, bit)));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c | 0x20u) : c);
    }
}

__attribute__((target("avx2,popcnt")))
void avx2_ascii_to_upper(const char *src, char *dst, size_t n) noexcept {
    const __m256i lo = _mm256_set1_epi8('a' - 1);
    const __m256i hi = _mm256_set1_epi8('z' + 1);
    const __m256i bit = _mm256_set1_epi8(0x20);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        __m256i mask = _mm256_and_si256(_mm256_cmpgt_epi8(v, lo), _mm256_cmpgt_epi8(hi, v));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), _mm256_andnot_si256(_mm256_and_si256(mask, bit), v));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'a' && c <= 'z') ? (c & ~0x20u) : c);
    }
}

__attribute__((target("avx2,popcnt")))
bool avx2_ascii_all_digits(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m256i lo = _mm256_set1_epi8('0' - 1);
    const __m256i hi = _mm256_set1_epi8('9' + 1);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        __m256i ok = _mm256_and_si256(_mm256_cmpgt_epi8(v, lo), _mm256_cmpgt_epi8(hi, v));
        if (static_cast<uint32_t>(_mm256_movemask_epi8(ok)) != 0xFFFFFFFFu)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c < '0' || c > '9')
            return false;
    }
    return true;
}

__attribute__((target("avx2,popcnt")))
bool avx2_ascii_all_alpha(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m256i bit = _mm256_set1_epi8(0x20);
    const __m256i lo = _mm256_set1_epi8('a' - 1);
    const __m256i hi = _mm256_set1_epi8('z' + 1);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i)), bit);
        __m256i ok = _mm256_and_si256(_mm256_cmpgt_epi8(v, lo), _mm256_cmpgt_epi8(hi, v));
        if (static_cast<uint32_t>(_mm256_movemask_epi8(ok)) != 0xFFFFFFFFu)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]) | 0x20u;
        if (c < 'a' || c > 'z')
            return false;
    }
    return true;
}

__attribute__((target("avx2,popcnt")))
bool avx2_ascii_all_alnum(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m256i bit = _mm256_set1_epi8(0x20);
    const __m256i dlo = _mm256_set1_epi8('0' - 1);
    const __m256i dhi = _mm256_set1_epi8('9' + 1);
    const __m256i alo = _mm256_set1_epi8('a' - 1);
    const __m256i ahi = _mm256_set1_epi8('z' + 1);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i raw = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        __m256i lc = _mm256_or_si256(raw, bit);
        __m256i is_d = _mm256_and_si256(_mm256_cmpgt_epi8(raw, dlo), _mm256_cmpgt_epi8(dhi, raw));
        __m256i is_a = _mm256_and_si256(_mm256_cmpgt_epi8(lc, alo), _mm256_cmpgt_epi8(ahi, lc));
        if (static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_or_si256(is_d, is_a))) != 0xFFFFFFFFu)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t raw = static_cast<uint8_t>(p[i]);
        uint8_t lc = raw | 0x20u;
        if (!((raw >= '0' && raw <= '9') || (lc >= 'a' && lc <= 'z')))
            return false;
    }
    return true;
}

__attribute__((target("avx2,popcnt")))
bool avx2_ascii_all_space(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m256i sp = _mm256_set1_epi8(' ');
    const __m256i lo = _mm256_set1_epi8(0x08);
    const __m256i hi = _mm256_set1_epi8(0x0E);
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        __m256i ok = _mm256_or_si256(_mm256_cmpeq_epi8(v, sp),
                                     _mm256_and_si256(_mm256_cmpgt_epi8(v, lo), _mm256_cmpgt_epi8(hi, v)));
        if (static_cast<uint32_t>(_mm256_movemask_epi8(ok)) != 0xFFFFFFFFu)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c != ' ' && !(c >= 0x09u && c <= 0x0Du))
            return false;
    }
    return true;
}

__attribute__((target("avx2,popcnt")))
ptrdiff_t avx2_find_substr(const char *haystack, size_t n, const char *needle, size_t m) noexcept {
    if (m == 0)
        return 0;
    if (m > n)
        return -1;
    if (m == 1)
        return avx2_find_byte(haystack, n, static_cast<uint8_t>(needle[0]));
    const __m256i vfirst = _mm256_set1_epi8(needle[0]);
    const __m256i vlast = _mm256_set1_epi8(needle[m - 1]);
    const size_t limit = n - m;
    size_t i = 0;
    for (; i + 32 <= limit + 1; i += 32) {
        __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(haystack + i));
        __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(haystack + i + m - 1));
        uint32_t mask = static_cast<uint32_t>(
            _mm256_movemask_epi8(_mm256_and_si256(_mm256_cmpeq_epi8(a, vfirst), _mm256_cmpeq_epi8(b, vlast))));
        while (mask) {
            unsigned bit = static_cast<unsigned>(__builtin_ctz(mask));
            size_t pos = i + bit;
            if (m == 2 || std::memcmp(haystack + pos + 1, needle + 1, m - 2) == 0)
                return static_cast<ptrdiff_t>(pos);
            mask &= mask - 1u;
        }
    }
    for (; i <= limit; ++i) {
        if (haystack[i] == needle[0] && haystack[i + m - 1] == needle[m - 1]) {
            if (m == 2 || std::memcmp(haystack + i + 1, needle + 1, m - 2) == 0)
                return static_cast<ptrdiff_t>(i);
        }
    }
    return -1;
}

__attribute__((target("avx2,popcnt")))
size_t avx2_utf8_to_utf16_ascii(const char *src, size_t n, uint16_t *dst, bool big_endian) noexcept {
    if (!big_endian) {
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
            if (_mm_movemask_epi8(v) != 0)
                break;
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), _mm256_cvtepu8_epi16(v));
        }
        for (; i < n; ++i) {
            uint8_t c = static_cast<uint8_t>(src[i]);
            if (c & 0x80u)
                break;
            dst[i] = static_cast<uint16_t>(c);
        }
        return i;
    }
    return sse2_utf8_to_utf16_ascii(src, n, dst, big_endian);
}

__attribute__((target("avx2,popcnt")))
size_t avx2_utf16_to_utf8_ascii(const uint16_t *src, size_t n_units, char *dst, bool big_endian) noexcept {
    if (!big_endian) {
        const __m256i mask_hi = _mm256_set1_epi16(static_cast<short>(0xFF80u));
        const __m256i perm = _mm256_setr_epi32(0, 2, 4, 6, 1, 3, 5, 7);
        size_t i = 0;
        for (; i + 32 <= n_units; i += 32) {
            __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
            __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i + 16));
            if (!_mm256_testz_si256(_mm256_or_si256(v0, v1), mask_hi))
                break;
            __m256i packed = _mm256_packus_epi16(v0, v1);
            packed = _mm256_permute4x64_epi64(packed, 0xD8);
            (void)perm;
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), packed);
        }
        for (; i < n_units; ++i) {
            uint16_t u = src[i];
            if (u >= 0x80u)
                break;
            dst[i] = static_cast<char>(u);
        }
        return i;
    }
    return sse2_utf16_to_utf8_ascii(src, n_units, dst, big_endian);
}

__attribute__((target("avx2,popcnt")))
size_t avx2_utf8_to_utf32_ascii(const char *src, size_t n, uint32_t *dst, bool big_endian) noexcept {
    if (!big_endian) {
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            __m128i v = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(src + i));
            if ((_mm_movemask_epi8(v) & 0xFF) != 0)
                break;
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), _mm256_cvtepu8_epi32(v));
        }
        for (; i < n; ++i) {
            uint8_t c = static_cast<uint8_t>(src[i]);
            if (c & 0x80u)
                break;
            dst[i] = static_cast<uint32_t>(c);
        }
        return i;
    }
    return sse2_utf8_to_utf32_ascii(src, n, dst, big_endian);
}

__attribute__((target("avx2,popcnt")))
size_t avx2_latin1_to_utf8(const uint8_t *src, size_t n, char *dst) noexcept {
    size_t i = 0;
    size_t w = 0;
    while (i + 32 <= n) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
        if (_mm256_movemask_epi8(v) == 0) {
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + w), v);
            i += 32;
            w += 32;
            continue;
        }
        for (size_t j = 0; j < 32; ++j) {
            uint8_t c = src[i + j];
            if (c < 0x80u) {
                dst[w++] = static_cast<char>(c);
            } else {
                dst[w++] = static_cast<char>(0xC0u | (c >> 6));
                dst[w++] = static_cast<char>(0x80u | (c & 0x3Fu));
            }
        }
        i += 32;
    }
    return w + get_scalar_ops()->latin1_to_utf8(src + i, n - i, dst + w);
}

__attribute__((target("avx2,popcnt")))
bool avx2_is_all_zero_u64(const uint64_t *p, size_t count) noexcept {
    size_t i = 0;
    __m256i acc = _mm256_setzero_si256();
    for (; i + 4 <= count; i += 4)
        acc = _mm256_or_si256(acc, _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i)));
    if (!_mm256_testz_si256(acc, acc))
        return false;
    for (; i < count; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

__attribute__((target("avx2,popcnt")))
bool avx2_sum_int48_values(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum) noexcept {
    const __m256i vmask = _mm256_set1_epi64x(static_cast<long long>(0xFFFF000000000000ull));
    const __m256i vtag = _mm256_set1_epi64x(static_cast<long long>(0x7FFDuLL << 48));
    const __m256i vpay = _mm256_set1_epi64x(static_cast<long long>(0x0000FFFFFFFFFFFFull));
    const __m256i vsign = _mm256_set1_epi64x(static_cast<long long>(0x0000800000000000ull));
    constexpr int64_t kMin48 = -(1ll << 47);
    constexpr int64_t kMax48 = (1ll << 47);
    __int128 total = init;
    size_t i = 0;
    while (i + 4 <= count) {
        __m256i acc = _mm256_setzero_si256();
        size_t chunk_end = i + 16384;
        if (chunk_end > count)
            chunk_end = count;
        for (; i + 4 <= chunk_end; i += 4) {
            __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(values + i));
            __m256i eq = _mm256_cmpeq_epi64(_mm256_and_si256(v, vmask), vtag);
            if (_mm256_movemask_pd(_mm256_castsi256_pd(eq)) != 0xF)
                return false;
            __m256i low48 = _mm256_and_si256(v, vpay);
            __m256i sign48 = _mm256_slli_epi64(_mm256_and_si256(v, vsign), 1);
            __m256i x = _mm256_sub_epi64(low48, sign48);
            acc = _mm256_add_epi64(acc, x);
        }
        alignas(32) int64_t lanes[4];
        _mm256_store_si256(reinterpret_cast<__m256i *>(lanes), acc);
        total += static_cast<__int128>(lanes[0]) + lanes[1] + lanes[2] + lanes[3];
    }
    for (; i < count; ++i) {
        uint64_t v = values[i];
        if ((v & 0xFFFF000000000000ull) != (0x7FFDuLL << 48))
            return false;
        total += static_cast<int64_t>(v << 16) >> 16;
    }
    if (total < kMin48 || total >= kMax48)
        return false;
    *out_sum = static_cast<int64_t>(total);
    return true;
}

__attribute__((target("avx2,popcnt")))
ptrdiff_t avx2_find_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                               uint64_t target, size_t *out_stopped_at) noexcept {
    const __m256i vmask = _mm256_set1_epi64x(static_cast<long long>(tag_mask));
    const __m256i vval = _mm256_set1_epi64x(static_cast<long long>(tag_val));
    const __m256i vtgt = _mm256_set1_epi64x(static_cast<long long>(target));
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(values + i));
        __m256i tag_ok = _mm256_cmpeq_epi64(_mm256_and_si256(v, vmask), vval);
        if (_mm256_movemask_pd(_mm256_castsi256_pd(tag_ok)) != 0xF)
            break;
        __m256i hit = _mm256_cmpeq_epi64(v, vtgt);
        int hm = _mm256_movemask_pd(_mm256_castsi256_pd(hit));
        if (hm != 0)
            return static_cast<ptrdiff_t>(i + static_cast<size_t>(__builtin_ctz(static_cast<unsigned>(hm))));
    }
    size_t tail_stop = 0;
    ptrdiff_t r = get_scalar_ops()->find_u64_tagged(values + i, count - i, tag_mask, tag_val, target, &tail_stop);
    if (r >= 0)
        return static_cast<ptrdiff_t>(i) + r;
    if (out_stopped_at)
        *out_stopped_at = i + tail_stop;
    return -1;
}

__attribute__((target("avx2,popcnt")))
bool avx2_count_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                           uint64_t target, size_t *out_count) noexcept {
    const __m256i vmask = _mm256_set1_epi64x(static_cast<long long>(tag_mask));
    const __m256i vval = _mm256_set1_epi64x(static_cast<long long>(tag_val));
    const __m256i vtgt = _mm256_set1_epi64x(static_cast<long long>(target));
    size_t cnt = 0;
    size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(values + i));
        __m256i tag_ok = _mm256_cmpeq_epi64(_mm256_and_si256(v, vmask), vval);
        if (_mm256_movemask_pd(_mm256_castsi256_pd(tag_ok)) != 0xF)
            return false;
        unsigned hm = static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(v, vtgt))));
        cnt += static_cast<size_t>(__builtin_popcount(hm));
    }
    size_t tail_cnt = 0;
    if (!get_scalar_ops()->count_u64_tagged(values + i, count - i, tag_mask, tag_val, target, &tail_cnt))
        return false;
    *out_count = cnt + tail_cnt;
    return true;
}

__attribute__((target("avx2,popcnt")))
size_t avx2_find_any_of_4(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept {
    const __m256i v0 = _mm256_set1_epi8(static_cast<char>(c0));
    const __m256i v1 = _mm256_set1_epi8(static_cast<char>(c1));
    const __m256i v2 = _mm256_set1_epi8(static_cast<char>(c2));
    const __m256i v3 = _mm256_set1_epi8(static_cast<char>(c3));
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(p + i));
        __m256i hit = _mm256_or_si256(_mm256_or_si256(_mm256_cmpeq_epi8(v, v0), _mm256_cmpeq_epi8(v, v1)),
                                      _mm256_or_si256(_mm256_cmpeq_epi8(v, v2), _mm256_cmpeq_epi8(v, v3)));
        uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(hit));
        if (mask != 0)
            return i + static_cast<size_t>(__builtin_ctz(mask));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c == c0 || c == c1 || c == c2 || c == c3)
            return i;
    }
    return n;
}

// ---- AVX-512 扩展 ----
__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
void avx512_ascii_to_lower(const char *src, char *dst, size_t n) noexcept {
    const __m512i lo = _mm512_set1_epi8('A' - 1);
    const __m512i hi = _mm512_set1_epi8('Z' + 1);
    const __m512i bit = _mm512_set1_epi8(0x20);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(src + i));
        __mmask64 m = _mm512_cmpgt_epi8_mask(v, lo) & _mm512_cmpgt_epi8_mask(hi, v);
        _mm512_storeu_si512(reinterpret_cast<void *>(dst + i), _mm512_or_si512(v, _mm512_maskz_mov_epi8(m, bit)));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c | 0x20u) : c);
    }
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
void avx512_ascii_to_upper(const char *src, char *dst, size_t n) noexcept {
    const __m512i lo = _mm512_set1_epi8('a' - 1);
    const __m512i hi = _mm512_set1_epi8('z' + 1);
    const __m512i bit = _mm512_set1_epi8(0x20);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(src + i));
        __mmask64 m = _mm512_cmpgt_epi8_mask(v, lo) & _mm512_cmpgt_epi8_mask(hi, v);
        _mm512_storeu_si512(reinterpret_cast<void *>(dst + i), _mm512_andnot_si512(_mm512_maskz_mov_epi8(m, bit), v));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'a' && c <= 'z') ? (c & ~0x20u) : c);
    }
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_ascii_all_digits(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m512i lo = _mm512_set1_epi8('0' - 1);
    const __m512i hi = _mm512_set1_epi8('9' + 1);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        __mmask64 ok = _mm512_cmpgt_epi8_mask(v, lo) & _mm512_cmpgt_epi8_mask(hi, v);
        if (ok != 0xFFFFFFFFFFFFFFFFull)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c < '0' || c > '9')
            return false;
    }
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_ascii_all_alpha(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m512i bit = _mm512_set1_epi8(0x20);
    const __m512i lo = _mm512_set1_epi8('a' - 1);
    const __m512i hi = _mm512_set1_epi8('z' + 1);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_or_si512(_mm512_loadu_si512(reinterpret_cast<const void *>(p + i)), bit);
        __mmask64 ok = _mm512_cmpgt_epi8_mask(v, lo) & _mm512_cmpgt_epi8_mask(hi, v);
        if (ok != 0xFFFFFFFFFFFFFFFFull)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]) | 0x20u;
        if (c < 'a' || c > 'z')
            return false;
    }
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_ascii_all_alnum(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m512i bit = _mm512_set1_epi8(0x20);
    const __m512i dlo = _mm512_set1_epi8('0' - 1);
    const __m512i dhi = _mm512_set1_epi8('9' + 1);
    const __m512i alo = _mm512_set1_epi8('a' - 1);
    const __m512i ahi = _mm512_set1_epi8('z' + 1);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i raw = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        __m512i lc = _mm512_or_si512(raw, bit);
        __mmask64 is_d = _mm512_cmpgt_epi8_mask(raw, dlo) & _mm512_cmpgt_epi8_mask(dhi, raw);
        __mmask64 is_a = _mm512_cmpgt_epi8_mask(lc, alo) & _mm512_cmpgt_epi8_mask(ahi, lc);
        if ((is_d | is_a) != 0xFFFFFFFFFFFFFFFFull)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t raw = static_cast<uint8_t>(p[i]);
        uint8_t lc = raw | 0x20u;
        if (!((raw >= '0' && raw <= '9') || (lc >= 'a' && lc <= 'z')))
            return false;
    }
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_ascii_all_space(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const __m512i sp = _mm512_set1_epi8(' ');
    const __m512i lo = _mm512_set1_epi8(0x08);
    const __m512i hi = _mm512_set1_epi8(0x0E);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        __mmask64 ok = _mm512_cmpeq_epi8_mask(v, sp) | (_mm512_cmpgt_epi8_mask(v, lo) & _mm512_cmpgt_epi8_mask(hi, v));
        if (ok != 0xFFFFFFFFFFFFFFFFull)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c != ' ' && !(c >= 0x09u && c <= 0x0Du))
            return false;
    }
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
ptrdiff_t avx512_find_substr(const char *haystack, size_t n, const char *needle, size_t m) noexcept {
    if (m == 0)
        return 0;
    if (m > n)
        return -1;
    if (m == 1)
        return avx512_find_byte(haystack, n, static_cast<uint8_t>(needle[0]));
    const __m512i vfirst = _mm512_set1_epi8(needle[0]);
    const __m512i vlast = _mm512_set1_epi8(needle[m - 1]);
    const size_t limit = n - m;
    size_t i = 0;
    for (; i + 64 <= limit + 1; i += 64) {
        __m512i a = _mm512_loadu_si512(reinterpret_cast<const void *>(haystack + i));
        __m512i b = _mm512_loadu_si512(reinterpret_cast<const void *>(haystack + i + m - 1));
        uint64_t mask = static_cast<uint64_t>(_mm512_cmpeq_epi8_mask(a, vfirst) & _mm512_cmpeq_epi8_mask(b, vlast));
        while (mask) {
            unsigned bit = static_cast<unsigned>(__builtin_ctzll(mask));
            size_t pos = i + bit;
            if (m == 2 || std::memcmp(haystack + pos + 1, needle + 1, m - 2) == 0)
                return static_cast<ptrdiff_t>(pos);
            mask &= mask - 1ull;
        }
    }
    for (; i <= limit; ++i) {
        if (haystack[i] == needle[0] && haystack[i + m - 1] == needle[m - 1]) {
            if (m == 2 || std::memcmp(haystack + i + 1, needle + 1, m - 2) == 0)
                return static_cast<ptrdiff_t>(i);
        }
    }
    return -1;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_utf8_to_utf16_ascii(const char *src, size_t n, uint16_t *dst, bool big_endian) noexcept {
    if (!big_endian) {
        size_t i = 0;
        for (; i + 32 <= n; i += 32) {
            __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src + i));
            if (_mm256_movemask_epi8(v) != 0)
                break;
            _mm512_storeu_si512(reinterpret_cast<void *>(dst + i), _mm512_cvtepu8_epi16(v));
        }
        for (; i < n; ++i) {
            uint8_t c = static_cast<uint8_t>(src[i]);
            if (c & 0x80u)
                break;
            dst[i] = static_cast<uint16_t>(c);
        }
        return i;
    }
    return sse2_utf8_to_utf16_ascii(src, n, dst, big_endian);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_utf16_to_utf8_ascii(const uint16_t *src, size_t n_units, char *dst, bool big_endian) noexcept {
    if (!big_endian) {
        const __m512i mask_hi = _mm512_set1_epi16(static_cast<short>(0xFF80u));
        size_t i = 0;
        for (; i + 32 <= n_units; i += 32) {
            __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(src + i));
            if (_mm512_test_epi16_mask(v, mask_hi) != 0)
                break;
            _mm256_storeu_si256(reinterpret_cast<__m256i *>(dst + i), _mm512_cvtepi16_epi8(v));
        }
        for (; i < n_units; ++i) {
            uint16_t u = src[i];
            if (u >= 0x80u)
                break;
            dst[i] = static_cast<char>(u);
        }
        return i;
    }
    return sse2_utf16_to_utf8_ascii(src, n_units, dst, big_endian);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_utf8_to_utf32_ascii(const char *src, size_t n, uint32_t *dst, bool big_endian) noexcept {
    if (!big_endian) {
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src + i));
            if (_mm_movemask_epi8(v) != 0)
                break;
            _mm512_storeu_si512(reinterpret_cast<void *>(dst + i), _mm512_cvtepu8_epi32(v));
        }
        for (; i < n; ++i) {
            uint8_t c = static_cast<uint8_t>(src[i]);
            if (c & 0x80u)
                break;
            dst[i] = static_cast<uint32_t>(c);
        }
        return i;
    }
    return sse2_utf8_to_utf32_ascii(src, n, dst, big_endian);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_latin1_to_utf8(const uint8_t *src, size_t n, char *dst) noexcept {
    size_t i = 0;
    size_t w = 0;
    while (i + 64 <= n) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(src + i));
        if (_mm512_movepi8_mask(v) == 0) {
            _mm512_storeu_si512(reinterpret_cast<void *>(dst + w), v);
            i += 64;
            w += 64;
            continue;
        }
        for (size_t j = 0; j < 64; ++j) {
            uint8_t c = src[i + j];
            if (c < 0x80u) {
                dst[w++] = static_cast<char>(c);
            } else {
                dst[w++] = static_cast<char>(0xC0u | (c >> 6));
                dst[w++] = static_cast<char>(0x80u | (c & 0x3Fu));
            }
        }
        i += 64;
    }
    return w + get_scalar_ops()->latin1_to_utf8(src + i, n - i, dst + w);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_is_all_zero_u64(const uint64_t *p, size_t count) noexcept {
    size_t i = 0;
    __m512i acc = _mm512_setzero_si512();
    for (; i + 8 <= count; i += 8)
        acc = _mm512_or_si512(acc, _mm512_loadu_si512(reinterpret_cast<const void *>(p + i)));
    if (_mm512_test_epi64_mask(acc, acc) != 0)
        return false;
    for (; i < count; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_sum_int48_values(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum) noexcept {
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(0xFFFF000000000000ull));
    const __m512i vtag = _mm512_set1_epi64(static_cast<long long>(0x7FFDuLL << 48));
    constexpr int64_t kMin48 = -(1ll << 47);
    constexpr int64_t kMax48 = (1ll << 47);
    __int128 total = init;
    size_t i = 0;
    while (i + 8 <= count) {
        __m512i acc = _mm512_setzero_si512();
        size_t chunk_end = i + 16384;
        if (chunk_end > count)
            chunk_end = count;
        for (; i + 8 <= chunk_end; i += 8) {
            __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(values + i));
            if (_mm512_cmpeq_epi64_mask(_mm512_and_si512(v, vmask), vtag) != 0xFF)
                return false;
            __m512i x = _mm512_srai_epi64(_mm512_slli_epi64(v, 16), 16);
            acc = _mm512_add_epi64(acc, x);
        }
        total += static_cast<__int128>(_mm512_reduce_add_epi64(acc));
    }
    for (; i < count; ++i) {
        uint64_t v = values[i];
        if ((v & 0xFFFF000000000000ull) != (0x7FFDuLL << 48))
            return false;
        total += static_cast<int64_t>(v << 16) >> 16;
    }
    if (total < kMin48 || total >= kMax48)
        return false;
    *out_sum = static_cast<int64_t>(total);
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
ptrdiff_t avx512_find_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                                 uint64_t target, size_t *out_stopped_at) noexcept {
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(tag_mask));
    const __m512i vval = _mm512_set1_epi64(static_cast<long long>(tag_val));
    const __m512i vtgt = _mm512_set1_epi64(static_cast<long long>(target));
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(values + i));
        if (_mm512_cmpeq_epi64_mask(_mm512_and_si512(v, vmask), vval) != 0xFF)
            break;
        unsigned hm = static_cast<unsigned>(_mm512_cmpeq_epi64_mask(v, vtgt));
        if (hm != 0)
            return static_cast<ptrdiff_t>(i + static_cast<size_t>(__builtin_ctz(hm)));
    }
    size_t tail_stop = 0;
    ptrdiff_t r = get_scalar_ops()->find_u64_tagged(values + i, count - i, tag_mask, tag_val, target, &tail_stop);
    if (r >= 0)
        return static_cast<ptrdiff_t>(i) + r;
    if (out_stopped_at)
        *out_stopped_at = i + tail_stop;
    return -1;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_count_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                             uint64_t target, size_t *out_count) noexcept {
    const __m512i vmask = _mm512_set1_epi64(static_cast<long long>(tag_mask));
    const __m512i vval = _mm512_set1_epi64(static_cast<long long>(tag_val));
    const __m512i vtgt = _mm512_set1_epi64(static_cast<long long>(target));
    size_t cnt = 0;
    size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(values + i));
        if (_mm512_cmpeq_epi64_mask(_mm512_and_si512(v, vmask), vval) != 0xFF)
            return false;
        unsigned hm = static_cast<unsigned>(_mm512_cmpeq_epi64_mask(v, vtgt));
        cnt += static_cast<size_t>(__builtin_popcount(hm));
    }
    size_t tail_cnt = 0;
    if (!get_scalar_ops()->count_u64_tagged(values + i, count - i, tag_mask, tag_val, target, &tail_cnt))
        return false;
    *out_count = cnt + tail_cnt;
    return true;
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
size_t avx512_find_any_of_4(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept {
    const __m512i v0 = _mm512_set1_epi8(static_cast<char>(c0));
    const __m512i v1 = _mm512_set1_epi8(static_cast<char>(c1));
    const __m512i v2 = _mm512_set1_epi8(static_cast<char>(c2));
    const __m512i v3 = _mm512_set1_epi8(static_cast<char>(c3));
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m512i v = _mm512_loadu_si512(reinterpret_cast<const void *>(p + i));
        uint64_t mask = static_cast<uint64_t>(_mm512_cmpeq_epi8_mask(v, v0) | _mm512_cmpeq_epi8_mask(v, v1) |
                                              _mm512_cmpeq_epi8_mask(v, v2) | _mm512_cmpeq_epi8_mask(v, v3));
        if (mask != 0)
            return i + static_cast<size_t>(__builtin_ctzll(mask));
    }
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c == c0 || c == c1 || c == c2 || c == c3)
            return i;
    }
    return n;
}

bool sse2_bytes_equal(const char *a, const char *b, size_t n) noexcept {
    if (a == b)
        return true;
    const __m128i zero = _mm_setzero_si128();
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        __m128i d0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i)),
                                   _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + i)));
        __m128i d1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i + 16)),
                                   _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + i + 16)));
        __m128i d = _mm_or_si128(d0, d1);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(d, zero)) != 0xFFFF)
            return false;
    }
    for (; i + 16 <= n; i += 16) {
        __m128i d = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i *>(a + i)),
                                  _mm_loadu_si128(reinterpret_cast<const __m128i *>(b + i)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(d, zero)) != 0xFFFF)
            return false;
    }
    return bytes_equal_tail(a + i, b + i, n - i);
}

__attribute__((target("avx2,popcnt")))
bool avx2_bytes_equal(const char *a, const char *b, size_t n) noexcept {
    if (a == b)
        return true;
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        __m256i d0 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i *>(b + i)));
        __m256i d1 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i + 32)),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i *>(b + i + 32)));
        __m256i d = _mm256_or_si256(d0, d1);
        if (!_mm256_testz_si256(d, d))
            return false;
    }
    for (; i + 32 <= n; i += 32) {
        __m256i d = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + i)),
                                     _mm256_loadu_si256(reinterpret_cast<const __m256i *>(b + i)));
        if (!_mm256_testz_si256(d, d))
            return false;
    }
    return bytes_equal_tail(a + i, b + i, n - i);
}

__attribute__((target("avx512f,avx512bw,avx512vl,popcnt")))
bool avx512_bytes_equal(const char *a, const char *b, size_t n) noexcept {
    if (a == b)
        return true;
    size_t i = 0;
    for (; i + 128 <= n; i += 128) {
        __m512i d0 = _mm512_xor_si512(_mm512_loadu_si512(reinterpret_cast<const void *>(a + i)),
                                      _mm512_loadu_si512(reinterpret_cast<const void *>(b + i)));
        __m512i d1 = _mm512_xor_si512(_mm512_loadu_si512(reinterpret_cast<const void *>(a + i + 64)),
                                      _mm512_loadu_si512(reinterpret_cast<const void *>(b + i + 64)));
        __m512i d = _mm512_or_si512(d0, d1);
        if (_mm512_test_epi8_mask(d, d) != 0)
            return false;
    }
    for (; i + 64 <= n; i += 64) {
        __m512i d = _mm512_xor_si512(_mm512_loadu_si512(reinterpret_cast<const void *>(a + i)),
                                     _mm512_loadu_si512(reinterpret_cast<const void *>(b + i)));
        if (_mm512_test_epi8_mask(d, d) != 0)
            return false;
    }
    return bytes_equal_tail(a + i, b + i, n - i);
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
    sse2_ascii_to_lower,
    sse2_ascii_to_upper,
    sse2_ascii_all_digits,
    sse2_ascii_all_alpha,
    sse2_ascii_all_alnum,
    sse2_ascii_all_space,
    sse2_find_substr,
    sse2_utf8_to_utf16_ascii,
    sse2_utf16_to_utf8_ascii,
    sse2_utf8_to_utf32_ascii,
    sse2_latin1_to_utf8,
    x86_hash_bytes,
    sse2_is_all_zero_u64,
    sse2_sum_int48_values,
    sse2_find_u64_tagged,
    sse2_count_u64_tagged,
    sse2_swiss_match_tag,
    sse2_swiss_match_empty,
    sse2_find_any_of_4,
    sse2_bytes_equal,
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
    avx2_ascii_to_lower,
    avx2_ascii_to_upper,
    avx2_ascii_all_digits,
    avx2_ascii_all_alpha,
    avx2_ascii_all_alnum,
    avx2_ascii_all_space,
    avx2_find_substr,
    avx2_utf8_to_utf16_ascii,
    avx2_utf16_to_utf8_ascii,
    avx2_utf8_to_utf32_ascii,
    avx2_latin1_to_utf8,
    x86_hash_bytes,
    avx2_is_all_zero_u64,
    avx2_sum_int48_values,
    avx2_find_u64_tagged,
    avx2_count_u64_tagged,
    sse2_swiss_match_tag,
    sse2_swiss_match_empty,
    avx2_find_any_of_4,
    avx2_bytes_equal,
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
    avx512_ascii_to_lower,
    avx512_ascii_to_upper,
    avx512_ascii_all_digits,
    avx512_ascii_all_alpha,
    avx512_ascii_all_alnum,
    avx512_ascii_all_space,
    avx512_find_substr,
    avx512_utf8_to_utf16_ascii,
    avx512_utf16_to_utf8_ascii,
    avx512_utf8_to_utf32_ascii,
    avx512_latin1_to_utf8,
    x86_hash_bytes,
    avx512_is_all_zero_u64,
    avx512_sum_int48_values,
    avx512_find_u64_tagged,
    avx512_count_u64_tagged,
    sse2_swiss_match_tag,
    sse2_swiss_match_empty,
    avx512_find_any_of_4,
    avx512_bytes_equal,
};

} // namespace

const Ops *get_sse2_ops() noexcept { return &kSse2Ops; }
const Ops *get_avx2_ops() noexcept { return &kAvx2Ops; }
const Ops *get_avx512_ops() noexcept { return &kAvx512Ops; }

} // namespace pyl::simd::detail

#endif // __x86_64__ || _M_X64

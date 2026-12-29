// simd_arm64.cpp — AArch64 / ARM64 SIMD 后端（NEON 基线 / SVE 可选 / SVE2 进一步优化）。
//
// 本文件独立于 VM / Fiber / GC，仅依赖标准库与 <arm_neon.h>（及可选 <arm_sve.h>）。

#if defined(__aarch64__) || defined(_M_ARM64)

#include "simd_internal.h"

#include <arm_neon.h>
#include <cstring>

#if defined(__ARM_FEATURE_SVE) || (defined(__clang__) && __clang_major__ >= 15 && !defined(_MSC_VER))
#define PYL_HAS_SVE_TARGET 1
#include <arm_sve.h>
#else
#define PYL_HAS_SVE_TARGET 0
#endif

namespace pyl::simd::detail {
namespace {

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

constexpr uint8_t kB1High[16] = {
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
    0x80, 0x80, 0x80, 0x80, 0x21, 0x01, 0x15, 0x49,
};
constexpr uint8_t kB1Low[16] = {
    0xE7, 0xA3, 0x83, 0x83, 0x8B, 0xCB, 0xCB, 0xCB,
    0xCB, 0xCB, 0xCB, 0xCB, 0xCB, 0xDB, 0xCB, 0xCB,
};
constexpr uint8_t kB2High[16] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0xE6, 0xAE, 0xBA, 0xBA, 0x01, 0x01, 0x01, 0x01,
};

// ===========================================================================
// 1. NEON 后端（AArch64 基线，16 字节向量 + simdutf 3-table UTF-8 校验）
// ===========================================================================

bool neon_is_ascii(const char *p, size_t n) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        if (vmaxvq_u8(v) >= 0x80u)
            return false;
    }
    for (; i < n; ++i) {
        if (u[i] & 0x80u)
            return false;
    }
    return true;
}

size_t neon_find_first_nonascii(const char *p, size_t n) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        if (vmaxvq_u8(v) >= 0x80u) {
            for (size_t k = 0; k < 16; ++k) {
                if (u[i + k] & 0x80u)
                    return i + k;
            }
        }
    }
    for (; i < n; ++i) {
        if (u[i] & 0x80u)
            return i;
    }
    return n;
}

bool neon_validate_utf8_impl(const char *p, size_t n, size_t *out_cp) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t b1h_tbl = vld1q_u8(kB1High);
    const uint8x16_t b1l_tbl = vld1q_u8(kB1Low);
    const uint8x16_t b2h_tbl = vld1q_u8(kB2High);
    const uint8x16_t mask_0f = vdupq_n_u8(0x0F);
    const uint8x16_t k_df = vdupq_n_u8(0xDF);
    const uint8x16_t k_ef = vdupq_n_u8(0xEF);
    const uint8x16_t k_80 = vdupq_n_u8(0x80);
    const int8x16_t k_thresh = vdupq_n_s8(-65);

    uint8x16_t prev = vdupq_n_u8(0);
    uint8x16_t error = vdupq_n_u8(0);
    bool prev_ascii = true;
    size_t cp_count = 0;
    size_t i = 0;

    for (; i + 16 <= n; i += 16) {
        uint8x16_t curr = vld1q_u8(u + i);
        bool curr_ascii = (vmaxvq_u8(curr) < 0x80u);
        if (curr_ascii && prev_ascii) {
            if (out_cp)
                cp_count += 16;
            prev = curr;
            continue;
        }
        if (out_cp) {
            uint8x16_t lead = vcgtq_s8(vreinterpretq_s8_u8(curr), k_thresh);
            cp_count += static_cast<size_t>(vaddvq_u8(vshrq_n_u8(lead, 7)));
        }

        uint8x16_t prev1 = vextq_u8(prev, curr, 15);
        uint8x16_t prev2 = vextq_u8(prev, curr, 14);
        uint8x16_t prev3 = vextq_u8(prev, curr, 13);

        uint8x16_t prev1_hi = vshrq_n_u8(prev1, 4);
        uint8x16_t prev1_lo = vandq_u8(prev1, mask_0f);
        uint8x16_t curr_hi = vshrq_n_u8(curr, 4);

        uint8x16_t b1h = vqtbl1q_u8(b1h_tbl, prev1_hi);
        uint8x16_t b1l = vqtbl1q_u8(b1l_tbl, prev1_lo);
        uint8x16_t b2h = vqtbl1q_u8(b2h_tbl, curr_hi);

        uint8x16_t p2_34 = vqsubq_u8(prev2, k_df);
        uint8x16_t p3_4 = vqsubq_u8(prev3, k_ef);
        uint8x16_t any_23 = vorrq_u8(p2_34, p3_4);
        uint8x16_t must23 = vandq_u8(vtstq_u8(any_23, vdupq_n_u8(0xFF)), k_80);

        uint8x16_t err = veorq_u8(vandq_u8(vandq_u8(b1h, b1l), b2h), must23);
        error = vorrq_u8(error, err);

        prev = curr;
        prev_ascii = curr_ascii;
    }

    if (vmaxvq_u8(error) != 0)
        return false;

    i = rewind_incomplete_tail(u, i, out_cp ? &cp_count : nullptr);
    if (!tail_validate_utf8(u, n, i, out_cp ? &cp_count : nullptr))
        return false;
    if (out_cp)
        *out_cp = cp_count;
    return true;
}

bool neon_validate_utf8(const char *p, size_t n) noexcept {
    return neon_validate_utf8_impl(p, n, nullptr);
}

size_t neon_count_utf8_codepoints(const char *p, size_t n) noexcept {
    const int8x16_t thresh = vdupq_n_s8(-65);
    const auto *s = reinterpret_cast<const int8_t *>(p);
    size_t i = 0;
    size_t count = 0;
    for (; i + 16 <= n; i += 16) {
        int8x16_t v = vld1q_s8(s + i);
        uint8x16_t lead = vcgtq_s8(v, thresh);
        count += static_cast<size_t>(vaddvq_u8(vshrq_n_u8(lead, 7)));
    }
    for (; i < n; ++i) {
        if (s[i] > -65)
            ++count;
    }
    return count;
}

bool neon_validate_and_count_utf8(const char *p, size_t n, size_t *out_cp) noexcept {
    return neon_validate_utf8_impl(p, n, out_cp);
}

ptrdiff_t neon_find_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t needle = vdupq_n_u8(ch);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t eq = vceqq_u8(v, needle);
        if (vmaxvq_u8(eq) != 0) {
            for (size_t k = 0; k < 16; ++k) {
                if (u[i + k] == ch)
                    return static_cast<ptrdiff_t>(i + k);
            }
        }
    }
    for (; i < n; ++i) {
        if (u[i] == ch)
            return static_cast<ptrdiff_t>(i);
    }
    return -1;
}

ptrdiff_t neon_rfind_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t needle = vdupq_n_u8(ch);
    size_t i = n;
    while (i >= 16) {
        i -= 16;
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t eq = vceqq_u8(v, needle);
        if (vmaxvq_u8(eq) != 0) {
            for (size_t k = 16; k > 0; --k) {
                if (u[i + k - 1] == ch)
                    return static_cast<ptrdiff_t>(i + k - 1);
            }
        }
    }
    for (; i > 0; --i) {
        if (u[i - 1] == ch)
            return static_cast<ptrdiff_t>(i - 1);
    }
    return -1;
}

size_t neon_count_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t needle = vdupq_n_u8(ch);
    size_t i = 0;
    size_t cnt = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t eq = vceqq_u8(v, needle);
        cnt += static_cast<size_t>(vaddvq_u8(vshrq_n_u8(eq, 7)));
    }
    for (; i < n; ++i) {
        if (u[i] == ch)
            ++cnt;
    }
    return cnt;
}

size_t neon_scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                             uint32_t *out_indices, size_t out_cap) noexcept {
    const uint64x2_t vmask = vdupq_n_u64(tag_mask);
    const uint64x2_t vval = vdupq_n_u64(tag_val);
    size_t hits = 0;
    size_t i = 0;
    for (; i + 2 <= count && hits + 2 <= out_cap; i += 2) {
        uint64x2_t v = vld1q_u64(values + i);
        uint64x2_t eq = vceqq_u64(vandq_u64(v, vmask), vval);
        if (vgetq_lane_u64(eq, 0))
            out_indices[hits++] = static_cast<uint32_t>(i);
        if (vgetq_lane_u64(eq, 1))
            out_indices[hits++] = static_cast<uint32_t>(i + 1);
    }
    for (; i < count && hits < out_cap; ++i) {
        if ((values[i] & tag_mask) == tag_val)
            out_indices[hits++] = static_cast<uint32_t>(i);
    }
    return hits;
}

inline uint32_t arm64_hash_bytes(const char *p, size_t n) noexcept { return get_scalar_ops()->hash_bytes(p, n); }

void neon_ascii_to_lower(const char *src, char *dst, size_t n) noexcept {
    const uint8x16_t lo = vdupq_n_u8('A');
    const uint8x16_t hi = vdupq_n_u8('Z');
    const uint8x16_t bit = vdupq_n_u8(0x20);
    const auto *u = reinterpret_cast<const uint8_t *>(src);
    auto *d = reinterpret_cast<uint8_t *>(dst);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t m = vandq_u8(vcgeq_u8(v, lo), vcleq_u8(v, hi));
        vst1q_u8(d + i, vorrq_u8(v, vandq_u8(m, bit)));
    }
    for (; i < n; ++i)
        d[i] = (u[i] >= 'A' && u[i] <= 'Z') ? static_cast<uint8_t>(u[i] | 0x20u) : u[i];
}

void neon_ascii_to_upper(const char *src, char *dst, size_t n) noexcept {
    const uint8x16_t lo = vdupq_n_u8('a');
    const uint8x16_t hi = vdupq_n_u8('z');
    const uint8x16_t bit = vdupq_n_u8(0x20);
    const auto *u = reinterpret_cast<const uint8_t *>(src);
    auto *d = reinterpret_cast<uint8_t *>(dst);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t m = vandq_u8(vcgeq_u8(v, lo), vcleq_u8(v, hi));
        vst1q_u8(d + i, vbicq_u8(v, vandq_u8(m, bit)));
    }
    for (; i < n; ++i)
        d[i] = (u[i] >= 'a' && u[i] <= 'z') ? static_cast<uint8_t>(u[i] & ~0x20u) : u[i];
}

bool neon_ascii_all_digits(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t lo = vdupq_n_u8('0');
    const uint8x16_t hi = vdupq_n_u8('9');
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t ok = vandq_u8(vcgeq_u8(v, lo), vcleq_u8(v, hi));
        if (vminvq_u8(ok) == 0)
            return false;
    }
    for (; i < n; ++i) {
        if (u[i] < '0' || u[i] > '9')
            return false;
    }
    return true;
}

bool neon_ascii_all_alpha(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t bit = vdupq_n_u8(0x20);
    const uint8x16_t lo = vdupq_n_u8('a');
    const uint8x16_t hi = vdupq_n_u8('z');
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vorrq_u8(vld1q_u8(u + i), bit);
        uint8x16_t ok = vandq_u8(vcgeq_u8(v, lo), vcleq_u8(v, hi));
        if (vminvq_u8(ok) == 0)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t c = u[i] | 0x20u;
        if (c < 'a' || c > 'z')
            return false;
    }
    return true;
}

bool neon_ascii_all_alnum(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t bit = vdupq_n_u8(0x20);
    const uint8x16_t dlo = vdupq_n_u8('0');
    const uint8x16_t dhi = vdupq_n_u8('9');
    const uint8x16_t alo = vdupq_n_u8('a');
    const uint8x16_t ahi = vdupq_n_u8('z');
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t raw = vld1q_u8(u + i);
        uint8x16_t lc = vorrq_u8(raw, bit);
        uint8x16_t is_d = vandq_u8(vcgeq_u8(raw, dlo), vcleq_u8(raw, dhi));
        uint8x16_t is_a = vandq_u8(vcgeq_u8(lc, alo), vcleq_u8(lc, ahi));
        if (vminvq_u8(vorrq_u8(is_d, is_a)) == 0)
            return false;
    }
    for (; i < n; ++i) {
        uint8_t lc = u[i] | 0x20u;
        if (!((u[i] >= '0' && u[i] <= '9') || (lc >= 'a' && lc <= 'z')))
            return false;
    }
    return true;
}

bool neon_ascii_all_space(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t sp = vdupq_n_u8(' ');
    const uint8x16_t lo = vdupq_n_u8(0x09);
    const uint8x16_t hi = vdupq_n_u8(0x0D);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t ok = vorrq_u8(vceqq_u8(v, sp), vandq_u8(vcgeq_u8(v, lo), vcleq_u8(v, hi)));
        if (vminvq_u8(ok) == 0)
            return false;
    }
    for (; i < n; ++i) {
        if (u[i] != ' ' && !(u[i] >= 0x09u && u[i] <= 0x0Du))
            return false;
    }
    return true;
}

ptrdiff_t neon_find_substr(const char *haystack, size_t n, const char *needle, size_t m) noexcept {
    if (m == 0)
        return 0;
    if (m > n)
        return -1;
    if (m == 1)
        return neon_find_byte(haystack, n, static_cast<uint8_t>(needle[0]));
    const auto *u = reinterpret_cast<const uint8_t *>(haystack);
    const uint8x16_t vf = vdupq_n_u8(static_cast<uint8_t>(needle[0]));
    const uint8x16_t vl = vdupq_n_u8(static_cast<uint8_t>(needle[m - 1]));
    const size_t limit = n - m;
    size_t i = 0;
    for (; i + 16 <= limit + 1; i += 16) {
        uint8x16_t a = vld1q_u8(u + i);
        uint8x16_t b = vld1q_u8(u + i + m - 1);
        uint8x16_t eq = vandq_u8(vceqq_u8(a, vf), vceqq_u8(b, vl));
        if (vmaxvq_u8(eq) != 0) {
            for (size_t k = 0; k < 16; ++k) {
                if (u[i + k] == static_cast<uint8_t>(needle[0]) &&
                    u[i + k + m - 1] == static_cast<uint8_t>(needle[m - 1]) &&
                    (m == 2 || std::memcmp(haystack + i + k + 1, needle + 1, m - 2) == 0))
                    return static_cast<ptrdiff_t>(i + k);
            }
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

size_t neon_utf8_to_utf16_ascii(const char *src, size_t n, uint16_t *dst, bool big_endian) noexcept {
    if (!big_endian) {
        const auto *u = reinterpret_cast<const uint8_t *>(src);
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            uint8x16_t v = vld1q_u8(u + i);
            if (vmaxvq_u8(v) >= 0x80u)
                break;
            vst1q_u16(dst + i, vmovl_u8(vget_low_u8(v)));
            vst1q_u16(dst + i + 8, vmovl_high_u8(v));
        }
        for (; i < n; ++i) {
            if (u[i] & 0x80u)
                break;
            dst[i] = static_cast<uint16_t>(u[i]);
        }
        return i;
    }
    return get_scalar_ops()->utf8_to_utf16_ascii(src, n, dst, big_endian);
}

size_t neon_utf16_to_utf8_ascii(const uint16_t *src, size_t n_units, char *dst, bool big_endian) noexcept {
    if (!big_endian) {
        const uint16x8_t mask_hi = vdupq_n_u16(0xFF80u);
        size_t i = 0;
        for (; i + 16 <= n_units; i += 16) {
            uint16x8_t v0 = vld1q_u16(src + i);
            uint16x8_t v1 = vld1q_u16(src + i + 8);
            if (vmaxvq_u16(vandq_u16(vorrq_u16(v0, v1), mask_hi)) != 0)
                break;
            uint8x8_t p0 = vmovn_u16(v0);
            uint8x8_t p1 = vmovn_u16(v1);
            vst1q_u8(reinterpret_cast<uint8_t *>(dst + i), vcombine_u8(p0, p1));
        }
        for (; i < n_units; ++i) {
            if (src[i] >= 0x80u)
                break;
            dst[i] = static_cast<char>(src[i]);
        }
        return i;
    }
    return get_scalar_ops()->utf16_to_utf8_ascii(src, n_units, dst, big_endian);
}

size_t neon_utf8_to_utf32_ascii(const char *src, size_t n, uint32_t *dst, bool big_endian) noexcept {
    if (!big_endian) {
        const auto *u = reinterpret_cast<const uint8_t *>(src);
        size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            uint8x8_t v = vld1_u8(u + i);
            if (vmaxv_u8(v) >= 0x80u)
                break;
            uint16x8_t w = vmovl_u8(v);
            vst1q_u32(dst + i, vmovl_u16(vget_low_u16(w)));
            vst1q_u32(dst + i + 4, vmovl_high_u16(w));
        }
        for (; i < n; ++i) {
            if (u[i] & 0x80u)
                break;
            dst[i] = static_cast<uint32_t>(u[i]);
        }
        return i;
    }
    return get_scalar_ops()->utf8_to_utf32_ascii(src, n, dst, big_endian);
}

size_t neon_latin1_to_utf8(const uint8_t *src, size_t n, char *dst) noexcept {
    size_t i = 0;
    size_t w = 0;
    while (i + 16 <= n) {
        uint8x16_t v = vld1q_u8(src + i);
        if (vmaxvq_u8(v) < 0x80u) {
            vst1q_u8(reinterpret_cast<uint8_t *>(dst + w), v);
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

bool neon_is_all_zero_u64(const uint64_t *p, size_t count) noexcept {
    size_t i = 0;
    uint64x2_t acc = vdupq_n_u64(0);
    for (; i + 2 <= count; i += 2)
        acc = vorrq_u64(acc, vld1q_u64(p + i));
    if (vmaxvq_u32(vreinterpretq_u32_u64(acc)) != 0)
        return false;
    for (; i < count; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

bool neon_sum_int48_values(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum) noexcept {
    const uint64x2_t vmask = vdupq_n_u64(0xFFFF000000000000ull);
    const uint64x2_t vtag = vdupq_n_u64(0x7FFDuLL << 48);
    constexpr int64_t kMin48 = -(1ll << 47);
    constexpr int64_t kMax48 = (1ll << 47);
    __int128 total = init;
    size_t i = 0;
    while (i + 2 <= count) {
        int64x2_t acc = vdupq_n_s64(0);
        size_t chunk_end = i + 16384;
        if (chunk_end > count)
            chunk_end = count;
        for (; i + 2 <= chunk_end; i += 2) {
            uint64x2_t v = vld1q_u64(values + i);
            uint64x2_t eq = vceqq_u64(vandq_u64(v, vmask), vtag);
            if (vminvq_u32(vreinterpretq_u32_u64(eq)) == 0)
                return false;
            int64x2_t x = vshrq_n_s64(vshlq_n_s64(vreinterpretq_s64_u64(v), 16), 16);
            acc = vaddq_s64(acc, x);
        }
        total += static_cast<__int128>(vaddvq_s64(acc));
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

ptrdiff_t neon_find_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                               uint64_t target, size_t *out_stopped_at) noexcept {
    const uint64x2_t vmask = vdupq_n_u64(tag_mask);
    const uint64x2_t vval = vdupq_n_u64(tag_val);
    const uint64x2_t vtgt = vdupq_n_u64(target);
    size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        uint64x2_t v = vld1q_u64(values + i);
        uint64x2_t ok = vceqq_u64(vandq_u64(v, vmask), vval);
        if (vminvq_u32(vreinterpretq_u32_u64(ok)) == 0)
            break;
        uint64x2_t eq = vceqq_u64(v, vtgt);
        if (vgetq_lane_u64(eq, 0))
            return static_cast<ptrdiff_t>(i);
        if (vgetq_lane_u64(eq, 1))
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

bool neon_count_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                           uint64_t target, size_t *out_count) noexcept {
    const uint64x2_t vmask = vdupq_n_u64(tag_mask);
    const uint64x2_t vval = vdupq_n_u64(tag_val);
    const uint64x2_t vtgt = vdupq_n_u64(target);
    size_t cnt = 0;
    size_t i = 0;
    for (; i + 2 <= count; i += 2) {
        uint64x2_t v = vld1q_u64(values + i);
        uint64x2_t ok = vceqq_u64(vandq_u64(v, vmask), vval);
        if (vminvq_u32(vreinterpretq_u32_u64(ok)) == 0)
            return false;
        uint64x2_t eq = vceqq_u64(v, vtgt);
        cnt += (vgetq_lane_u64(eq, 0) != 0) + (vgetq_lane_u64(eq, 1) != 0);
    }
    size_t tail_cnt = 0;
    if (!get_scalar_ops()->count_u64_tagged(values + i, count - i, tag_mask, tag_val, target, &tail_cnt))
        return false;
    *out_count = cnt + tail_cnt;
    return true;
}

uint16_t neon_swiss_match_tag(const uint8_t *ctrl16, uint8_t tag) noexcept {
    static constexpr uint8_t kBitMask[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t v = vld1q_u8(ctrl16);
    uint8x16_t eq = vceqq_u8(v, vdupq_n_u8(tag));
    uint8x16_t bits = vandq_u8(eq, vld1q_u8(kBitMask));
    uint8_t lo = vaddv_u8(vget_low_u8(bits));
    uint8_t hi = vaddv_u8(vget_high_u8(bits));
    return static_cast<uint16_t>(lo) | (static_cast<uint16_t>(hi) << 8);
}

uint16_t neon_swiss_match_empty(const uint8_t *ctrl16) noexcept {
    return neon_swiss_match_tag(ctrl16, 0x80u);
}

size_t neon_find_any_of_4(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    const uint8x16_t v0 = vdupq_n_u8(c0);
    const uint8x16_t v1 = vdupq_n_u8(c1);
    const uint8x16_t v2 = vdupq_n_u8(c2);
    const uint8x16_t v3 = vdupq_n_u8(c3);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t v = vld1q_u8(u + i);
        uint8x16_t hit = vorrq_u8(vorrq_u8(vceqq_u8(v, v0), vceqq_u8(v, v1)),
                                  vorrq_u8(vceqq_u8(v, v2), vceqq_u8(v, v3)));
        if (vmaxvq_u8(hit) != 0) {
            for (size_t k = 0; k < 16; ++k) {
                uint8_t c = u[i + k];
                if (c == c0 || c == c1 || c == c2 || c == c3)
                    return i + k;
            }
        }
    }
    for (; i < n; ++i) {
        uint8_t c = u[i];
        if (c == c0 || c == c1 || c == c2 || c == c3)
            return i;
    }
    return n;
}

bool neon_bytes_equal(const char *a, const char *b, size_t n) noexcept {
    if (a == b)
        return true;
    const auto *ua = reinterpret_cast<const uint8_t *>(a);
    const auto *ub = reinterpret_cast<const uint8_t *>(b);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        uint8x16_t d0 = veorq_u8(vld1q_u8(ua + i), vld1q_u8(ub + i));
        uint8x16_t d1 = veorq_u8(vld1q_u8(ua + i + 16), vld1q_u8(ub + i + 16));
        uint8x16_t d2 = veorq_u8(vld1q_u8(ua + i + 32), vld1q_u8(ub + i + 32));
        uint8x16_t d3 = veorq_u8(vld1q_u8(ua + i + 48), vld1q_u8(ub + i + 48));
        uint8x16_t d = vorrq_u8(vorrq_u8(d0, d1), vorrq_u8(d2, d3));
        if (vmaxvq_u8(d) != 0)
            return false;
    }
    for (; i + 16 <= n; i += 16) {
        uint8x16_t d = veorq_u8(vld1q_u8(ua + i), vld1q_u8(ub + i));
        if (vmaxvq_u8(d) != 0)
            return false;
    }
    return bytes_equal_tail(a + i, b + i, n - i);
}

const Ops kNeonOps = {
    Backend::NEON,
    neon_is_ascii,
    neon_find_first_nonascii,
    neon_validate_utf8,
    neon_count_utf8_codepoints,
    neon_validate_and_count_utf8,
    neon_find_byte,
    neon_rfind_byte,
    neon_count_byte,
    neon_scan_tagged_ptrs,
    neon_ascii_to_lower,
    neon_ascii_to_upper,
    neon_ascii_all_digits,
    neon_ascii_all_alpha,
    neon_ascii_all_alnum,
    neon_ascii_all_space,
    neon_find_substr,
    neon_utf8_to_utf16_ascii,
    neon_utf16_to_utf8_ascii,
    neon_utf8_to_utf32_ascii,
    neon_latin1_to_utf8,
    arm64_hash_bytes,
    neon_is_all_zero_u64,
    neon_sum_int48_values,
    neon_find_u64_tagged,
    neon_count_u64_tagged,
    neon_swiss_match_tag,
    neon_swiss_match_empty,
    neon_find_any_of_4,
    neon_bytes_equal,
};

// ===========================================================================
// 2. SVE / SVE2 后端（可选加速与进一步优化）
// ===========================================================================
#if PYL_HAS_SVE_TARGET

__attribute__((target("+sve")))
bool sve_is_ascii(const char *p, size_t n) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    svbool_t pg = svwhilelt_b8(i, n);
    while (svptest_any(svptrue_b8(), pg)) {
        svuint8_t v = svld1_u8(pg, u + i);
        svbool_t non = svcmpge_n_u8(pg, v, 0x80u);
        if (svptest_any(pg, non))
            return false;
        i += svcntb();
        pg = svwhilelt_b8(i, n);
    }
    return true;
}

__attribute__((target("+sve")))
size_t sve_find_first_nonascii(const char *p, size_t n) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    svbool_t pg = svwhilelt_b8(i, n);
    while (svptest_any(svptrue_b8(), pg)) {
        svuint8_t v = svld1_u8(pg, u + i);
        svbool_t non = svcmpge_n_u8(pg, v, 0x80u);
        if (svptest_any(pg, non)) {
            svbool_t before = svbrkb_z(pg, non);
            return i + svcntp_b8(pg, before);
        }
        i += svcntb();
        pg = svwhilelt_b8(i, n);
    }
    return n;
}

__attribute__((target("+sve")))
ptrdiff_t sve_find_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    svbool_t pg = svwhilelt_b8(i, n);
    while (svptest_any(svptrue_b8(), pg)) {
        svuint8_t v = svld1_u8(pg, u + i);
        svbool_t eq = svcmpeq_n_u8(pg, v, ch);
        if (svptest_any(pg, eq)) {
            svbool_t before = svbrkb_z(pg, eq);
            return static_cast<ptrdiff_t>(i + svcntp_b8(pg, before));
        }
        i += svcntb();
        pg = svwhilelt_b8(i, n);
    }
    return -1;
}

__attribute__((target("+sve")))
size_t sve_count_byte(const char *p, size_t n, uint8_t ch) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    size_t cnt = 0;
    svbool_t pg = svwhilelt_b8(i, n);
    while (svptest_any(svptrue_b8(), pg)) {
        svuint8_t v = svld1_u8(pg, u + i);
        svbool_t eq = svcmpeq_n_u8(pg, v, ch);
        cnt += svcntp_b8(pg, eq);
        i += svcntb();
        pg = svwhilelt_b8(i, n);
    }
    return cnt;
}

__attribute__((target("+sve")))
size_t sve_count_utf8_codepoints(const char *p, size_t n) noexcept {
    const auto *s = reinterpret_cast<const int8_t *>(p);
    size_t i = 0;
    size_t cnt = 0;
    svbool_t pg = svwhilelt_b8(i, n);
    while (svptest_any(svptrue_b8(), pg)) {
        svint8_t v = svld1_s8(pg, s + i);
        svbool_t lead = svcmpgt_n_s8(pg, v, -65);
        cnt += svcntp_b8(pg, lead);
        i += svcntb();
        pg = svwhilelt_b8(i, n);
    }
    return cnt;
}

__attribute__((target("+sve")))
bool sve_validate_utf8(const char *p, size_t n) noexcept {
    size_t a = sve_find_first_nonascii(p, n);
    if (a == n)
        return true;
    return neon_validate_utf8(p + a, n - a);
}

__attribute__((target("+sve")))
bool sve_validate_and_count_utf8(const char *p, size_t n, size_t *out_cp) noexcept {
    size_t a = sve_find_first_nonascii(p, n);
    if (a == n) {
        if (out_cp)
            *out_cp = n;
        return true;
    }
    size_t tail_cp = 0;
    if (!neon_validate_and_count_utf8(p + a, n - a, &tail_cp))
        return false;
    if (out_cp)
        *out_cp = a + tail_cp;
    return true;
}

__attribute__((target("+sve")))
size_t sve_scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                            uint32_t *out_indices, size_t out_cap) noexcept {
    size_t hits = 0;
    size_t i = 0;
    const size_t step = svcntd();
    svbool_t pg = svwhilelt_b64(i, count);
    while (svptest_any(svptrue_b64(), pg) && hits < out_cap) {
        svuint64_t v = svld1_u64(pg, values + i);
        svbool_t eq = svcmpeq_n_u64(pg, svand_n_u64_x(pg, v, tag_mask), tag_val);
        if (svptest_any(pg, eq)) {
            for (size_t k = 0; k < step && i + k < count && hits < out_cap; ++k) {
                if ((values[i + k] & tag_mask) == tag_val)
                    out_indices[hits++] = static_cast<uint32_t>(i + k);
            }
        }
        i += step;
        pg = svwhilelt_b64(i, count);
    }
    return hits;
}

const Ops kSveOps = {
    Backend::SVE,
    sve_is_ascii,
    sve_find_first_nonascii,
    sve_validate_utf8,
    sve_count_utf8_codepoints,
    sve_validate_and_count_utf8,
    sve_find_byte,
    neon_rfind_byte,
    sve_count_byte,
    sve_scan_tagged_ptrs,
    neon_ascii_to_lower,
    neon_ascii_to_upper,
    neon_ascii_all_digits,
    neon_ascii_all_alpha,
    neon_ascii_all_alnum,
    neon_ascii_all_space,
    neon_find_substr,
    neon_utf8_to_utf16_ascii,
    neon_utf16_to_utf8_ascii,
    neon_utf8_to_utf32_ascii,
    neon_latin1_to_utf8,
    arm64_hash_bytes,
    neon_is_all_zero_u64,
    neon_sum_int48_values,
    neon_find_u64_tagged,
    neon_count_u64_tagged,
    neon_swiss_match_tag,
    neon_swiss_match_empty,
    neon_find_any_of_4,
    neon_bytes_equal,
};

const Ops kSve2Ops = {
    Backend::SVE2,
    sve_is_ascii,
    sve_find_first_nonascii,
    sve_validate_utf8,
    sve_count_utf8_codepoints,
    sve_validate_and_count_utf8,
    sve_find_byte,
    neon_rfind_byte,
    sve_count_byte,
    sve_scan_tagged_ptrs,
    neon_ascii_to_lower,
    neon_ascii_to_upper,
    neon_ascii_all_digits,
    neon_ascii_all_alpha,
    neon_ascii_all_alnum,
    neon_ascii_all_space,
    neon_find_substr,
    neon_utf8_to_utf16_ascii,
    neon_utf16_to_utf8_ascii,
    neon_utf8_to_utf32_ascii,
    neon_latin1_to_utf8,
    arm64_hash_bytes,
    neon_is_all_zero_u64,
    neon_sum_int48_values,
    neon_find_u64_tagged,
    neon_count_u64_tagged,
    neon_swiss_match_tag,
    neon_swiss_match_empty,
    neon_find_any_of_4,
    neon_bytes_equal,
};

#endif // PYL_HAS_SVE_TARGET

} // namespace

const Ops *get_neon_ops() noexcept { return &kNeonOps; }
const Ops *get_sve_ops() noexcept {
#if PYL_HAS_SVE_TARGET
    return &kSveOps;
#else
    return &kNeonOps;
#endif
}
const Ops *get_sve2_ops() noexcept {
#if PYL_HAS_SVE_TARGET
    return &kSve2Ops;
#else
    return &kNeonOps;
#endif
}

} // namespace pyl::simd::detail

#endif // __aarch64__ || _M_ARM64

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

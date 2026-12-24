// simd_dispatch.cpp — CPU 特性检测、后端优先级选择与统一对外分派入口。

#include "simd_internal.h"

#include <atomic>
#include <mutex>

#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#elif (defined(__aarch64__) || defined(_M_ARM64)) && defined(__linux__)
#include <sys/auxv.h>
#ifndef HWCAP_SVE
#define HWCAP_SVE (1UL << 22)
#endif
#ifndef HWCAP2_SVE2
#define HWCAP2_SVE2 (1UL << 1)
#endif
#endif

namespace pyl::simd {
namespace {

using detail::Ops;

std::once_flag g_init_once;
uint32_t g_features = FEAT_NONE;
const Ops *g_default_ops = nullptr;
std::atomic<const Ops *> g_active_ops{nullptr};

#if defined(__x86_64__) || defined(_M_X64)
inline void cpuid_ex(uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) noexcept {
#if defined(_MSC_VER)
    int info[4]{};
    __cpuidex(info, static_cast<int>(leaf), static_cast<int>(subleaf));
    regs[0] = static_cast<uint32_t>(info[0]);
    regs[1] = static_cast<uint32_t>(info[1]);
    regs[2] = static_cast<uint32_t>(info[2]);
    regs[3] = static_cast<uint32_t>(info[3]);
#else
    __cpuid_count(leaf, subleaf, regs[0], regs[1], regs[2], regs[3]);
#endif
}

inline uint64_t read_xcr0() noexcept {
#if defined(_MSC_VER)
    return _xgetbv(0);
#else
    uint32_t eax = 0;
    uint32_t edx = 0;
    __asm__ __volatile__("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
    return (static_cast<uint64_t>(edx) << 32) | eax;
#endif
}

uint32_t detect_x86_features() noexcept {
    uint32_t r0[4]{};
    cpuid_ex(0, 0, r0);
    const uint32_t max_leaf = r0[0];
    if (max_leaf < 1)
        return FEAT_NONE;

    uint32_t r1[4]{};
    cpuid_ex(1, 0, r1);
    uint32_t feat = FEAT_NONE;
    if (r1[3] & (1u << 26))
        feat |= FEAT_SSE2;
    if (r1[2] & (1u << 9))
        feat |= FEAT_SSSE3;
    if (r1[2] & (1u << 20))
        feat |= FEAT_SSE4_2;
    if (r1[2] & (1u << 23))
        feat |= FEAT_POPCNT;

    const bool osxsave = (r1[2] & (1u << 27)) != 0;
    const bool avx_hw = (r1[2] & (1u << 28)) != 0;
    uint64_t xcr0 = 0;
    if (osxsave)
        xcr0 = read_xcr0();
    const bool os_avx = osxsave && avx_hw && ((xcr0 & 0x6u) == 0x6u);
    const bool os_avx512 = os_avx && ((xcr0 & 0xE6u) == 0xE6u);

    if (max_leaf >= 7) {
        uint32_t r7[4]{};
        cpuid_ex(7, 0, r7);
        if (os_avx && (r7[1] & (1u << 5)))
            feat |= FEAT_AVX2;
        if (os_avx512) {
            if (r7[1] & (1u << 16))
                feat |= FEAT_AVX512F;
            if (r7[1] & (1u << 30))
                feat |= FEAT_AVX512BW;
            if (r7[1] & (1u << 31))
                feat |= FEAT_AVX512VL;
        }
    }
    return feat;
}
#elif defined(__aarch64__) || defined(_M_ARM64)
uint32_t detect_arm64_features() noexcept {
    uint32_t feat = FEAT_NEON;
#if defined(__linux__)
    const unsigned long hwcap = getauxval(AT_HWCAP);
    if (hwcap & HWCAP_SVE)
        feat |= FEAT_SVE;
    const unsigned long hwcap2 = getauxval(AT_HWCAP2);
    if (hwcap2 & HWCAP2_SVE2)
        feat |= FEAT_SVE2;
#endif
    return feat;
}
#endif

const Ops *ops_for_backend(Backend b) noexcept {
    switch (b) {
    case Backend::Scalar:
        return detail::get_scalar_ops();
#if defined(__x86_64__) || defined(_M_X64)
    case Backend::SSE2:
        return detail::get_sse2_ops();
    case Backend::AVX2:
        return detail::get_avx2_ops();
    case Backend::AVX512:
        return detail::get_avx512_ops();
#elif defined(__aarch64__) || defined(_M_ARM64)
    case Backend::NEON:
        return detail::get_neon_ops();
    case Backend::SVE:
        return detail::get_sve_ops();
    case Backend::SVE2:
        return detail::get_sve2_ops();
#endif
    default:
        return nullptr;
    }
}

void init_simd() noexcept {
    std::call_once(g_init_once, [] {
#if defined(__x86_64__) || defined(_M_X64)
        g_features = detect_x86_features();
        if ((g_features & (FEAT_AVX512F | FEAT_AVX512BW | FEAT_AVX512VL | FEAT_POPCNT)) ==
            (FEAT_AVX512F | FEAT_AVX512BW | FEAT_AVX512VL | FEAT_POPCNT)) {
            g_default_ops = detail::get_avx512_ops();
        } else if ((g_features & (FEAT_AVX2 | FEAT_POPCNT)) == (FEAT_AVX2 | FEAT_POPCNT)) {
            g_default_ops = detail::get_avx2_ops();
        } else if (g_features & FEAT_SSE2) {
            g_default_ops = detail::get_sse2_ops();
        } else {
            g_default_ops = detail::get_scalar_ops();
        }
#elif defined(__aarch64__) || defined(_M_ARM64)
        g_features = detect_arm64_features();
        if (g_features & FEAT_SVE2) {
            g_default_ops = detail::get_sve2_ops();
        } else if (g_features & FEAT_SVE) {
            g_default_ops = detail::get_sve_ops();
        } else {
            g_default_ops = detail::get_neon_ops();
        }
#else
        g_features = FEAT_NONE;
        g_default_ops = detail::get_scalar_ops();
#endif
        g_active_ops.store(g_default_ops, std::memory_order_release);
    });
}

inline const Ops *active_ops() noexcept {
    const Ops *ops = g_active_ops.load(std::memory_order_acquire);
    if (!ops) [[unlikely]] {
        init_simd();
        ops = g_active_ops.load(std::memory_order_acquire);
    }
    return ops;
}

} // namespace

uint32_t cpu_features() noexcept {
    init_simd();
    return g_features;
}

bool has_feature(uint32_t feat) noexcept {
    init_simd();
    return (g_features & feat) == feat;
}

Backend active_backend() noexcept { return active_ops()->backend; }

const char *backend_name(Backend b) noexcept {
    switch (b) {
    case Backend::Scalar:
        return "Scalar";
    case Backend::SSE2:
        return "SSE2";
    case Backend::AVX2:
        return "AVX2";
    case Backend::AVX512:
        return "AVX-512";
    case Backend::NEON:
        return "NEON";
    case Backend::SVE:
        return "SVE";
    case Backend::SVE2:
        return "SVE2";
    }
    return "Unknown";
}

bool backend_supported(Backend b) noexcept {
    init_simd();
    switch (b) {
    case Backend::Scalar:
        return true;
#if defined(__x86_64__) || defined(_M_X64)
    case Backend::SSE2:
        return (g_features & FEAT_SSE2) != 0;
    case Backend::AVX2:
        return (g_features & (FEAT_AVX2 | FEAT_POPCNT)) == (FEAT_AVX2 | FEAT_POPCNT);
    case Backend::AVX512:
        return (g_features & (FEAT_AVX512F | FEAT_AVX512BW | FEAT_AVX512VL | FEAT_POPCNT)) ==
               (FEAT_AVX512F | FEAT_AVX512BW | FEAT_AVX512VL | FEAT_POPCNT);
#elif defined(__aarch64__) || defined(_M_ARM64)
    case Backend::NEON:
        return (g_features & FEAT_NEON) != 0;
    case Backend::SVE:
        return (g_features & FEAT_SVE) != 0;
    case Backend::SVE2:
        return (g_features & FEAT_SVE2) != 0;
#endif
    default:
        return false;
    }
}

bool set_forced_backend(Backend b) noexcept {
    if (!backend_supported(b))
        return false;
    const Ops *ops = ops_for_backend(b);
    if (!ops)
        return false;
    g_active_ops.store(ops, std::memory_order_release);
    return true;
}

void clear_forced_backend() noexcept {
    init_simd();
    g_active_ops.store(g_default_ops, std::memory_order_release);
}

bool is_ascii(const char *p, size_t n) noexcept { return active_ops()->is_ascii(p, n); }

size_t find_first_nonascii(const char *p, size_t n) noexcept { return active_ops()->find_first_nonascii(p, n); }

bool validate_utf8(const char *p, size_t n) noexcept { return active_ops()->validate_utf8(p, n); }

size_t count_utf8_codepoints(const char *p, size_t n) noexcept {
    return active_ops()->count_utf8_codepoints(p, n);
}

bool validate_and_count_utf8(const char *p, size_t n, size_t *out_codepoints) noexcept {
    return active_ops()->validate_and_count_utf8(p, n, out_codepoints);
}

ptrdiff_t find_byte(const char *p, size_t n, uint8_t ch) noexcept { return active_ops()->find_byte(p, n, ch); }

ptrdiff_t rfind_byte(const char *p, size_t n, uint8_t ch) noexcept { return active_ops()->rfind_byte(p, n, ch); }

size_t count_byte(const char *p, size_t n, uint8_t ch) noexcept { return active_ops()->count_byte(p, n, ch); }

size_t scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                        uint32_t *out_indices, size_t out_cap) noexcept {
    return active_ops()->scan_tagged_ptrs(values, count, tag_mask, tag_val, out_indices, out_cap);
}

} // namespace pyl::simd

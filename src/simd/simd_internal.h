#pragma once
// simd_internal.h — 内部后端分派表与各架构后端入口声明。

#include "simd.h"

namespace pyl::simd::detail {

struct Ops {
    Backend backend = Backend::Scalar;
    bool (*is_ascii)(const char *p, size_t n) noexcept = nullptr;
    size_t (*find_first_nonascii)(const char *p, size_t n) noexcept = nullptr;
    bool (*validate_utf8)(const char *p, size_t n) noexcept = nullptr;
    size_t (*count_utf8_codepoints)(const char *p, size_t n) noexcept = nullptr;
    bool (*validate_and_count_utf8)(const char *p, size_t n, size_t *out_cp) noexcept = nullptr;
    ptrdiff_t (*find_byte)(const char *p, size_t n, uint8_t ch) noexcept = nullptr;
    ptrdiff_t (*rfind_byte)(const char *p, size_t n, uint8_t ch) noexcept = nullptr;
    size_t (*count_byte)(const char *p, size_t n, uint8_t ch) noexcept = nullptr;
    size_t (*scan_tagged_ptrs)(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                               uint32_t *out_indices, size_t out_cap) noexcept = nullptr;
};

const Ops *get_scalar_ops() noexcept;

#if defined(__x86_64__) || defined(_M_X64)
const Ops *get_sse2_ops() noexcept;
const Ops *get_avx2_ops() noexcept;
const Ops *get_avx512_ops() noexcept;
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
const Ops *get_neon_ops() noexcept;
const Ops *get_sve_ops() noexcept;
const Ops *get_sve2_ops() noexcept;
#endif

} // namespace pyl::simd::detail

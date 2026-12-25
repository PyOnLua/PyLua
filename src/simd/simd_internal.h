#pragma once
// simd_internal.h — 内部后端分派表与各架构后端入口声明。

#include "simd.h"

#include <cstring>

namespace pyl::simd::detail {

// 各后端共用的尾块比较（< 向量宽度；8 字节字 + 逐字节）。
inline bool bytes_equal_tail(const char *a, const char *b, size_t n) noexcept {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t wa = 0, wb = 0;
        std::memcpy(&wa, a + i, 8);
        std::memcpy(&wb, b + i, 8);
        if (wa != wb)
            return false;
    }
    for (; i < n; ++i) {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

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
    void (*ascii_to_lower)(const char *src, char *dst, size_t n) noexcept = nullptr;
    void (*ascii_to_upper)(const char *src, char *dst, size_t n) noexcept = nullptr;
    bool (*ascii_all_digits)(const char *p, size_t n) noexcept = nullptr;
    bool (*ascii_all_alpha)(const char *p, size_t n) noexcept = nullptr;
    bool (*ascii_all_alnum)(const char *p, size_t n) noexcept = nullptr;
    bool (*ascii_all_space)(const char *p, size_t n) noexcept = nullptr;
    ptrdiff_t (*find_substr)(const char *haystack, size_t n, const char *needle, size_t m) noexcept = nullptr;
    size_t (*utf8_to_utf16_ascii)(const char *src, size_t n, uint16_t *dst, bool big_endian) noexcept = nullptr;
    size_t (*utf16_to_utf8_ascii)(const uint16_t *src, size_t n_units, char *dst, bool big_endian) noexcept = nullptr;
    size_t (*utf8_to_utf32_ascii)(const char *src, size_t n, uint32_t *dst, bool big_endian) noexcept = nullptr;
    size_t (*latin1_to_utf8)(const uint8_t *src, size_t n, char *dst) noexcept = nullptr;
    uint32_t (*hash_bytes)(const char *p, size_t n) noexcept = nullptr;
    bool (*is_all_zero_u64)(const uint64_t *p, size_t count) noexcept = nullptr;
    bool (*sum_int48_values)(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum) noexcept = nullptr;
    ptrdiff_t (*find_u64_tagged)(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                                 uint64_t target, size_t *out_stopped_at) noexcept = nullptr;
    bool (*count_u64_tagged)(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                             uint64_t target, size_t *out_count) noexcept = nullptr;
    uint16_t (*swiss_match_tag)(const uint8_t *ctrl16, uint8_t tag) noexcept = nullptr;
    uint16_t (*swiss_match_empty)(const uint8_t *ctrl16) noexcept = nullptr;
    size_t (*find_any_of_4)(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept = nullptr;
    bool (*bytes_equal)(const char *a, const char *b, size_t n) noexcept = nullptr;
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

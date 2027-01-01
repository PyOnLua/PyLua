#pragma once
// simd_internal.h — 内部后端分派表与各架构后端入口声明。

#include "simd.h"

#include <cstddef>
#include <cstdint>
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
inline constexpr uint8_t kB1High[16] = {
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, // 0..7: ASCII -> TOO_LONG
    0x80, 0x80, 0x80, 0x80,                         // 8..B: cont -> TWO_CONTS
    0x21,                                           // C: TOO_SHORT | OVERLONG_2
    0x01,                                           // D: TOO_SHORT
    0x15,                                           // E: TOO_SHORT | OVERLONG_3 | SURROGATE
    0x49,                                           // F: TOO_SHORT | TOO_LARGE | OVERLONG_4
};
inline constexpr uint8_t kB1Low[16] = {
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
inline constexpr uint8_t kB2High[16] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, // 0..7: TOO_SHORT
    0xE6,                                           // 8: TOO_LONG(0x02)|OVERLONG_3(0x04)|OVERLONG_2(0x20)|OVERLONG_4(0x40)|TWO_CONTS(0x80)
    0xAE,                                           // 9: TOO_LONG(0x02)|OVERLONG_3(0x04)|TOO_LARGE(0x08)|OVERLONG_2(0x20)|TWO_CONTS(0x80)
    0xBA,                                           // A: TOO_LONG(0x02)|TOO_LARGE(0x08)|SURROGATE(0x10)|OVERLONG_2(0x20)|TWO_CONTS(0x80)
    0xBA,                                           // B: 同 A
    0x01, 0x01, 0x01, 0x01,                         // C..F: TOO_SHORT
};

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

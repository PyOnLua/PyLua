// simd_scalar.cpp — 标量基线实现（全平台兼容与正确性基准）。

#include "simd_internal.h"

#include <cstring>

namespace pyl::simd::detail {
namespace {

bool scalar_is_ascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        if (w & 0x8080808080808080ull)
            return false;
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return false;
    }
    return true;
}

size_t scalar_find_first_nonascii(const char *p, size_t n) noexcept {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w = 0;
        std::memcpy(&w, p + i, 8);
        if (w & 0x8080808080808080ull)
            break;
    }
    for (; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) & 0x80u)
            return i;
    }
    return n;
}

// 精确 RFC 3629 UTF-8 校验与可选码点计数。
bool scalar_validate_utf8_impl(const char *p, size_t n, size_t *out_cp) noexcept {
    const auto *u = reinterpret_cast<const uint8_t *>(p);
    size_t i = 0;
    size_t cp_count = 0;
    while (i < n) {
        uint8_t b = u[i];
        if (b < 0x80u) {
            // 8 字节 ASCII 快跳
            while (i + 8 <= n) {
                uint64_t w = 0;
                std::memcpy(&w, u + i, 8);
                if (w & 0x8080808080808080ull)
                    break;
                i += 8;
                cp_count += 8;
            }
            while (i < n && u[i] < 0x80u) {
                ++i;
                ++cp_count;
            }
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
    if (out_cp)
        *out_cp = cp_count;
    return true;
}

bool scalar_validate_utf8(const char *p, size_t n) noexcept {
    return scalar_validate_utf8_impl(p, n, nullptr);
}

size_t scalar_count_utf8_codepoints(const char *p, size_t n) noexcept {
    const auto *s = reinterpret_cast<const int8_t *>(p);
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] > -65)
            ++count;
    }
    return count;
}

bool scalar_validate_and_count_utf8(const char *p, size_t n, size_t *out_cp) noexcept {
    return scalar_validate_utf8_impl(p, n, out_cp);
}

ptrdiff_t scalar_find_byte(const char *p, size_t n, uint8_t ch) noexcept {
    if (n == 0)
        return -1;
    const void *hit = std::memchr(p, ch, n);
    return hit ? (static_cast<const char *>(hit) - p) : -1;
}

ptrdiff_t scalar_rfind_byte(const char *p, size_t n, uint8_t ch) noexcept {
    for (size_t i = n; i > 0; --i) {
        if (static_cast<uint8_t>(p[i - 1]) == ch)
            return static_cast<ptrdiff_t>(i - 1);
    }
    return -1;
}

size_t scalar_count_byte(const char *p, size_t n, uint8_t ch) noexcept {
    size_t cnt = 0;
    for (size_t i = 0; i < n; ++i) {
        if (static_cast<uint8_t>(p[i]) == ch)
            ++cnt;
    }
    return cnt;
}

size_t scalar_scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                               uint32_t *out_indices, size_t out_cap) noexcept {
    size_t hits = 0;
    for (size_t i = 0; i < count && hits < out_cap; ++i) {
        if ((values[i] & tag_mask) == tag_val)
            out_indices[hits++] = static_cast<uint32_t>(i);
    }
    return hits;
}

const Ops kScalarOps = {
    Backend::Scalar,
    scalar_is_ascii,
    scalar_find_first_nonascii,
    scalar_validate_utf8,
    scalar_count_utf8_codepoints,
    scalar_validate_and_count_utf8,
    scalar_find_byte,
    scalar_rfind_byte,
    scalar_count_byte,
    scalar_scan_tagged_ptrs,
};

} // namespace

const Ops *get_scalar_ops() noexcept { return &kScalarOps; }

} // namespace pyl::simd::detail

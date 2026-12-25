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

void scalar_ascii_to_lower(const char *src, char *dst, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'A' && c <= 'Z') ? (c | 0x20u) : c);
    }
}

void scalar_ascii_to_upper(const char *src, char *dst, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        dst[i] = static_cast<char>((c >= 'a' && c <= 'z') ? (c & ~0x20u) : c);
    }
}

bool scalar_ascii_all_digits(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c < '0' || c > '9')
            return false;
    }
    return true;
}

bool scalar_ascii_all_alpha(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]) | 0x20u;
        if (c < 'a' || c > 'z')
            return false;
    }
    return true;
}

bool scalar_ascii_all_alnum(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t raw = static_cast<uint8_t>(p[i]);
        uint8_t lc = raw | 0x20u;
        if (!((raw >= '0' && raw <= '9') || (lc >= 'a' && lc <= 'z')))
            return false;
    }
    return true;
}

bool scalar_ascii_all_space(const char *p, size_t n) noexcept {
    if (n == 0)
        return false;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c != ' ' && !(c >= 0x09u && c <= 0x0Du))
            return false;
    }
    return true;
}

ptrdiff_t scalar_find_substr(const char *haystack, size_t n, const char *needle, size_t m) noexcept {
    if (m == 0)
        return 0;
    if (m > n)
        return -1;
    if (m == 1)
        return scalar_find_byte(haystack, n, static_cast<uint8_t>(needle[0]));
    const char first = needle[0];
    const char last = needle[m - 1];
    const size_t limit = n - m;
    for (size_t i = 0; i <= limit; ++i) {
        if (haystack[i] == first && haystack[i + m - 1] == last) {
            if (m == 2 || std::memcmp(haystack + i + 1, needle + 1, m - 2) == 0)
                return static_cast<ptrdiff_t>(i);
        }
    }
    return -1;
}

size_t scalar_utf8_to_utf16_ascii(const char *src, size_t n, uint16_t *dst, bool big_endian) noexcept {
    size_t i = 0;
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        if (c & 0x80u)
            break;
        dst[i] = big_endian ? static_cast<uint16_t>(c << 8) : static_cast<uint16_t>(c);
    }
    return i;
}

size_t scalar_utf16_to_utf8_ascii(const uint16_t *src, size_t n_units, char *dst, bool big_endian) noexcept {
    size_t i = 0;
    for (; i < n_units; ++i) {
        uint16_t u = src[i];
        if (big_endian)
            u = static_cast<uint16_t>((u >> 8) | (u << 8));
        if (u >= 0x80u)
            break;
        dst[i] = static_cast<char>(u);
    }
    return i;
}

size_t scalar_utf8_to_utf32_ascii(const char *src, size_t n, uint32_t *dst, bool big_endian) noexcept {
    size_t i = 0;
    for (; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        if (c & 0x80u)
            break;
        dst[i] = big_endian ? (static_cast<uint32_t>(c) << 24) : static_cast<uint32_t>(c);
    }
    return i;
}

size_t scalar_latin1_to_utf8(const uint8_t *src, size_t n, char *dst) noexcept {
    size_t w = 0;
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = src[i];
        if (c < 0x80u) {
            dst[w++] = static_cast<char>(c);
        } else {
            dst[w++] = static_cast<char>(0xC0u | (c >> 6));
            dst[w++] = static_cast<char>(0x80u | (c & 0x3Fu));
        }
    }
    return w;
}

uint32_t scalar_hash_bytes(const char *p, size_t n) noexcept {
    if (n < 32) {
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i < n; ++i) {
            h ^= static_cast<uint8_t>(p[i]);
            h *= 1099511628211ull;
        }
        return static_cast<uint32_t>(h ^ (h >> 32));
    }
    constexpr uint64_t kMul0 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t kMul1 = 0xC2B2AE3D27D4EB4Full;
    uint64_t acc[4] = {
        1469598103934665603ull ^ static_cast<uint64_t>(n),
        0x243F6A8885A308D3ull ^ static_cast<uint64_t>(n),
        0x13198A2E03707344ull ^ static_cast<uint64_t>(n),
        0xA4093822299F31D0ull ^ static_cast<uint64_t>(n),
    };
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4];
        std::memcpy(w, p + i, 32);
        for (int k = 0; k < 4; ++k)
            acc[k] = (acc[k] ^ w[k]) * kMul0 + kMul1;
    }
    uint64_t h = acc[0] ^ (acc[1] * 0x165667B19E3779F9ull) ^ (acc[2] * 0x85EBCA77C2B2AE63ull) ^
                 (acc[3] * 0x27D4EB2F165667C5ull);
    for (; i < n; ++i) {
        h ^= static_cast<uint8_t>(p[i]);
        h *= 1099511628211ull;
    }
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 33;
    return static_cast<uint32_t>(h ^ (h >> 32));
}

bool scalar_is_all_zero_u64(const uint64_t *p, size_t count) noexcept {
    for (size_t i = 0; i < count; ++i) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

bool scalar_sum_int48_values(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum) noexcept {
    constexpr uint64_t kTagMask = 0xFFFF000000000000ull;
    constexpr uint64_t kTagInt = 0x7FFDuLL << 48;
    constexpr int64_t kMin48 = -(1ll << 47);
    constexpr int64_t kMax48 = (1ll << 47);
    int64_t acc = init;
    for (size_t i = 0; i < count; ++i) {
        uint64_t v = values[i];
        if ((v & kTagMask) != kTagInt)
            return false;
        int64_t x = static_cast<int64_t>(v << 16) >> 16;
        acc += x;
        if (acc < kMin48 || acc >= kMax48)
            return false;
    }
    if (acc < kMin48 || acc >= kMax48)
        return false;
    *out_sum = acc;
    return true;
}

ptrdiff_t scalar_find_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                                 uint64_t target, size_t *out_stopped_at) noexcept {
    for (size_t i = 0; i < count; ++i) {
        uint64_t v = values[i];
        if ((v & tag_mask) != tag_val) {
            if (out_stopped_at)
                *out_stopped_at = i;
            return -1;
        }
        if (v == target)
            return static_cast<ptrdiff_t>(i);
    }
    if (out_stopped_at)
        *out_stopped_at = count;
    return -1;
}

bool scalar_count_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                             uint64_t target, size_t *out_count) noexcept {
    size_t cnt = 0;
    for (size_t i = 0; i < count; ++i) {
        uint64_t v = values[i];
        if ((v & tag_mask) != tag_val)
            return false;
        if (v == target)
            ++cnt;
    }
    *out_count = cnt;
    return true;
}

uint16_t scalar_swiss_match_tag(const uint8_t *ctrl16, uint8_t tag) noexcept {
    uint16_t m = 0;
    for (int i = 0; i < 16; ++i) {
        if (ctrl16[i] == tag)
            m |= static_cast<uint16_t>(1u << i);
    }
    return m;
}

uint16_t scalar_swiss_match_empty(const uint8_t *ctrl16) noexcept {
    uint16_t m = 0;
    for (int i = 0; i < 16; ++i) {
        if (ctrl16[i] == 0x80u)
            m |= static_cast<uint16_t>(1u << i);
    }
    return m;
}

size_t scalar_find_any_of_4(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept {
    for (size_t i = 0; i < n; ++i) {
        uint8_t c = static_cast<uint8_t>(p[i]);
        if (c == c0 || c == c1 || c == c2 || c == c3)
            return i;
    }
    return n;
}

bool scalar_bytes_equal(const char *a, const char *b, size_t n) noexcept {
    if (a == b)
        return true;
    return bytes_equal_tail(a, b, n);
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
    scalar_ascii_to_lower,
    scalar_ascii_to_upper,
    scalar_ascii_all_digits,
    scalar_ascii_all_alpha,
    scalar_ascii_all_alnum,
    scalar_ascii_all_space,
    scalar_find_substr,
    scalar_utf8_to_utf16_ascii,
    scalar_utf16_to_utf8_ascii,
    scalar_utf8_to_utf32_ascii,
    scalar_latin1_to_utf8,
    scalar_hash_bytes,
    scalar_is_all_zero_u64,
    scalar_sum_int48_values,
    scalar_find_u64_tagged,
    scalar_count_u64_tagged,
    scalar_swiss_match_tag,
    scalar_swiss_match_empty,
    scalar_find_any_of_4,
    scalar_bytes_equal,
};

} // namespace

const Ops *get_scalar_ops() noexcept { return &kScalarOps; }

} // namespace pyl::simd::detail

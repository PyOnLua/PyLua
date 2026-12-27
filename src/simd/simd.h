#pragma once
// simd.h — 跨架构 SIMD 向量基础层（独立于 VM / Fiber / GC）。
//
// 架构支持：
//   - x86-64：SSE2（基线）、AVX2（可选加速）、AVX-512（F+BW+VL 进一步优化）
//   - AArch64/ARM64：NEON（基线）、SVE（可选加速）、SVE2（进一步优化）
//   - Scalar：全平台通用基线与正确性基准
//
// 对外提供统一接口，内部按运行期 CPU 特性检测自动分派；所有操作均保持
// 与 Python / UTF-8 / NaN-boxing 完全一致的精确语义。

#include <cstddef>
#include <cstdint>
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

namespace pyl::simd {

enum CpuFeature : uint32_t {
    FEAT_NONE = 0,
    // x86-64
    FEAT_SSE2 = 1u << 0,
    FEAT_SSSE3 = 1u << 1,
    FEAT_SSE4_2 = 1u << 2,
    FEAT_POPCNT = 1u << 3,
    FEAT_AVX2 = 1u << 4,
    FEAT_AVX512F = 1u << 5,
    FEAT_AVX512BW = 1u << 6,
    FEAT_AVX512VL = 1u << 7,
    // AArch64 / ARM64
    FEAT_NEON = 1u << 8,
    FEAT_SVE = 1u << 9,
    FEAT_SVE2 = 1u << 10,
};

enum class Backend : uint8_t {
    Scalar = 0,
    SSE2,
    AVX2,
    AVX512,
    NEON,
    SVE,
    SVE2,
};

// ---- CPU 特性检测与后端管理 ----
uint32_t cpu_features() noexcept;
bool has_feature(uint32_t feat) noexcept;
Backend active_backend() noexcept;
const char *backend_name(Backend b) noexcept;
bool backend_supported(Backend b) noexcept;
bool set_forced_backend(Backend b) noexcept;
void clear_forced_backend() noexcept;

// ---- 统一 SIMD 接口（UTF-8 / 字符串 / bytes / GC 批量扫描）----

// 判断 [p, p+n) 是否全为 ASCII（所有字节 < 0x80）。
bool is_ascii(const char *p, size_t n) noexcept;

// 返回首个非 ASCII 字节下标；全 ASCII 则返回 n。
size_t find_first_nonascii(const char *p, size_t n) noexcept;

// 严格 RFC 3629 UTF-8 校验（拒绝孤立代理区、过长编码、越界码点、截断序列）。
bool validate_utf8(const char *p, size_t n) noexcept;

// 统计合法 UTF-8 串中的 Unicode 码点个数（非 continuation 字节数）。
size_t count_utf8_codepoints(const char *p, size_t n) noexcept;

// 融合校验 + 码点计数：合法返回 true 并写入 *out_codepoints，非法返回 false。
bool validate_and_count_utf8(const char *p, size_t n, size_t *out_codepoints) noexcept;

// 字节搜索 / 反向搜索 / 计数（支持 NUL 字节）。
ptrdiff_t find_byte(const char *p, size_t n, uint8_t ch) noexcept;
ptrdiff_t rfind_byte(const char *p, size_t n, uint8_t ch) noexcept;
size_t count_byte(const char *p, size_t n, uint8_t ch) noexcept;

// GC 批量扫描：从 values[0..count) 中筛选出满足 (v & tag_mask) == tag_val 的槽位下标，
// 写入 out_indices（最多 out_cap 个），返回命中数。
size_t scan_tagged_ptrs(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                        uint32_t *out_indices, size_t out_cap) noexcept;

// ---- ASCII 大小写转换与字符类判定 ----
void ascii_to_lower(const char *src, char *dst, size_t n) noexcept;
void ascii_to_upper(const char *src, char *dst, size_t n) noexcept;
bool ascii_all_digits(const char *p, size_t n) noexcept;
bool ascii_all_alpha(const char *p, size_t n) noexcept;
bool ascii_all_alnum(const char *p, size_t n) noexcept;
bool ascii_all_space(const char *p, size_t n) noexcept;

// ---- 多字节子串搜索（m >= 2）----
ptrdiff_t find_substr(const char *haystack, size_t n, const char *needle, size_t m) noexcept;

// ---- 等长字节串相等比较 ----
bool bytes_equal(const char *a, const char *b, size_t n) noexcept;

// ---- UTF-8 <-> UTF-16 / UTF-32 / Latin-1 编码转换快路径 ----
size_t utf8_to_utf16_ascii(const char *src, size_t n, uint16_t *dst, bool big_endian) noexcept;
size_t utf16_to_utf8_ascii(const uint16_t *src, size_t n_units, char *dst, bool big_endian) noexcept;
size_t utf8_to_utf32_ascii(const char *src, size_t n, uint32_t *dst, bool big_endian) noexcept;
size_t latin1_to_utf8(const uint8_t *src, size_t n, char *dst) noexcept;

// ---- 确定性块哈希（n < 32 与 FNV-1a 一致；n >= 32 跨后端比特一致）----
uint32_t hash_bytes(const char *p, size_t n) noexcept;

// ---- Immix GC 位图全零检测 ----
bool is_all_zero_u64(const uint64_t *p, size_t count) noexcept;

// ---- 同质 int48 / NaN-Boxed 数组批量原语 ----
bool sum_int48_values(const uint64_t *values, size_t count, int64_t init, int64_t *out_sum) noexcept;
ptrdiff_t find_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                          uint64_t target, size_t *out_stopped_at) noexcept;
bool count_u64_tagged(const uint64_t *values, size_t count, uint64_t tag_mask, uint64_t tag_val,
                      uint64_t target, size_t *out_count) noexcept;

// ---- SwissTable 16 字节控制组匹配 ----
uint16_t swiss_match_tag(const uint8_t *ctrl16, uint8_t tag) noexcept;
uint16_t swiss_match_empty(const uint8_t *ctrl16) noexcept;

inline uint16_t swiss_match_tag_inline(const uint8_t *ctrl16, uint8_t tag) noexcept {
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
    __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(ctrl16));
    __m128i t = _mm_set1_epi8(static_cast<char>(tag));
    return static_cast<uint16_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, t)));
#elif defined(__aarch64__) || defined(_M_ARM64)
    uint8x16_t v = vld1q_u8(ctrl16);
    uint8x16_t eq = vceqq_u8(v, vdupq_n_u8(tag));
    static const uint8_t kBitMask[16] = {1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128};
    uint8x16_t masked = vandq_u8(eq, vld1q_u8(kBitMask));
    uint8x8_t lo = vget_low_u8(masked);
    uint8x8_t hi = vget_high_u8(masked);
    return static_cast<uint16_t>(vaddv_u8(lo) | (static_cast<uint16_t>(vaddv_u8(hi)) << 8));
#else
    uint16_t mask = 0;
    for (int i = 0; i < 16; ++i)
        if (ctrl16[i] == tag)
            mask |= static_cast<uint16_t>(1u << i);
    return mask;
#endif
}

inline uint16_t swiss_match_empty_inline(const uint8_t *ctrl16) noexcept {
    return swiss_match_tag_inline(ctrl16, 0x80u);
}

// ---- 词法分析器 4 字符多分隔符扫描 ----
size_t find_any_of_4(const char *p, size_t n, uint8_t c0, uint8_t c1, uint8_t c2, uint8_t c3) noexcept;

} // namespace pyl::simd

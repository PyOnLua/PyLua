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

} // namespace pyl::simd

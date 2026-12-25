// pyl::mm —— 全局常量与编译期配置
// ============================================================================
// 布局总览（Immix 年轻代）：
//
//   1 个 Block = 32 KiB，32 KiB 对齐，切 256 条 Line（每条 128 B）
//   [ line 0 .. line 7  ]  ImmixBlock 元数据（头部 1024 B）
//   [ line 8 .. line 255]  对象区（31744 B）
//
//   ImmixBlock 内含：
//     uint64_t alloc_bits[32]   对象起始位图：16 B 粒度，1 bit；
//                               保守扫描/内部指针回溯用它 O(1) 验证真对象头。
//     uint8_t  line_mark[256]   Line 状态：FREE=0 / LIVE=1（GC 后有效）。
//
// 对象对齐 16 B；小对象不跨 Block；超过 kLargeObjectThreshold 直接进
// 非移动老年代（OldSpace）。
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include "value.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define PYL_MM_LIKELY(x) __builtin_expect(!!(x), 1)
#define PYL_MM_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define PYL_MM_NOINLINE __attribute__((noinline))
#define PYL_MM_NO_SANITIZE_ADDRESS __attribute__((no_sanitize_address))
#else
#define PYL_MM_LIKELY(x) (x)
#define PYL_MM_UNLIKELY(x) (x)
#define PYL_MM_NOINLINE __declspec(noinline)
#if defined(_MSC_VER)
#define PYL_MM_NO_SANITIZE_ADDRESS __declspec(no_sanitize_address)
#else
#define PYL_MM_NO_SANITIZE_ADDRESS
#endif
#endif

namespace pyl::mm {

static inline uint32_t mm_ctz64(uint64_t x) noexcept {
#ifdef _MSC_VER
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return static_cast<uint32_t>(idx);
#else
    return static_cast<uint32_t>(__builtin_ctzll(x));
#endif
}

// ---- Immix 几何 ----
inline constexpr size_t kBlockBytes = 32u * 1024u;
inline constexpr size_t kLineBytes = 128u;
inline constexpr size_t kLinesPerBlock = kBlockBytes / kLineBytes; // 256
inline constexpr size_t kObjectAlign = 16u;

// Block 头部占用前 8 条 Line；对象从偏移 1024 开始。
inline constexpr size_t kBlockHeaderBytes = 1024u;
inline constexpr size_t kFirstObjectOffset = kBlockHeaderBytes;
inline constexpr size_t kFirstUsableLine = kBlockHeaderBytes / kLineBytes; // 8

// 单个小对象上限（不得跨 Block；给 Hole 搜索留余量）。
inline constexpr size_t kMaxSmallObjectBytes = kBlockBytes - kBlockHeaderBytes;
// 2026-12-25：8 KiB -> kMaxSmallObjectBytes（31 KiB）。10–30 KiB 的临时 str/bytes 常见，
// 进 Immix 后可由 minor 回收并复用 Block，避免 OldSpace 单对象大页的 malloc/页表/缺页成本；
// 更大的对象（65 KiB/1 MiB）仍走 OldSpace 大页（含复用池）。
inline constexpr size_t kLargeObjectThreshold = kMaxSmallObjectBytes;

// 年龄：第 1 次 minor 后 = survival；第 2 次 minor 前尝试晋升。
inline constexpr uint32_t kPromoteAfterMinors = 2;

// BlockArena 向分配器申请的区段大小（必须由整数个 32 KiB Block 组成）。
// 运行期可配置（VM: PYLUA_IMMIX_CHUNK，单位 KiB）；下列为默认值与夹紧区间。
inline constexpr size_t kBlockArenaChunkBytesDefault = 4u * 1024u * 1024u;
inline constexpr size_t kBlockArenaChunkBytesMin = 64u * 1024u;
inline constexpr size_t kBlockArenaChunkBytesMax = 16u * 1024u * 1024u;
inline constexpr size_t kBlockArenaChunkBlocks = kBlockArenaChunkBytesDefault / kBlockBytes;

// 归一化区段大小：0 = 用默认值；否则向下取整到 kBlockBytes 的整数倍并夹紧到 [Min, Max]。
[[nodiscard]] inline constexpr size_t normalize_chunk_bytes(size_t bytes) noexcept {
    if (bytes == 0)
        return kBlockArenaChunkBytesDefault;
    if (bytes < kBlockArenaChunkBytesMin)
        bytes = kBlockArenaChunkBytesMin;
    if (bytes > kBlockArenaChunkBytesMax)
        bytes = kBlockArenaChunkBytesMax;
    return bytes - (bytes % kBlockBytes);
}

// 类型描述表容量（新 VM 的 TypeTag 映射到 0..kTypeCount-1）。
inline constexpr uint32_t kTypeCount = 64;

// Line 状态。
inline constexpr uint8_t kLineFree = 0;
inline constexpr uint8_t kLineLive = 1;

// Value 指针只编码低 48 位。
inline constexpr uint64_t kMaxValueAddress = (1ull << 48);

// RootStack 分配失败时返回的哨兵下标（kNoSlot 定义在 value.h，与引擎 Root<Value> 共用）。
inline constexpr uint32_t kNoRootIndex = kNoSlot;

static_assert((kBlockBytes % kLineBytes) == 0, "Block 必须由整数条 Line 组成");
static_assert((kBlockArenaChunkBytesDefault % kBlockBytes) == 0, "区段默认值必须由整数个 Block 组成");
static_assert((kBlockArenaChunkBytesMin % kBlockBytes) == 0, "区段下限必须由整数个 Block 组成");
static_assert((kBlockArenaChunkBytesMax % kBlockBytes) == 0, "区段上限必须由整数个 Block 组成");
static_assert(kBlockHeaderBytes <= kBlockBytes / 4, "Block 头部过大");
static_assert((kObjectAlign % sizeof(void *)) == 0, "对象对齐不得小于指针宽度");
static_assert(kLargeObjectThreshold <= kMaxSmallObjectBytes, "大对象阈值必须落在 Block 内");

} // namespace pyl::mm

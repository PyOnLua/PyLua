// pyl::mm —— Value 表示、GCObject 头、类型描述与可写槽访问器
// ============================================================================
// 1. Value 仍是 64 位 NaN-boxing：对象值直接编码 48 位地址。
//    Immix 搬迁时由 GC 遍历所有“可写槽”并原地回写新地址。
// 2. GCObject 头固定 16 B。flags 同时承载：
//      · GC 标记/钉住/转发状态
//      · 分代年龄
//      · 记忆集/终结器/弱引用登记位
// 3. 新架构不允许“按值枚举”对象字段：所有 GC 可见引用都必须是 Value* 槽
//    （或 GCObject** 槽）。TypeDescriptor::traverse 只通过 SlotVisitor 暴露槽地址。
// ============================================================================
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>

#include "mm_config.h"

namespace pyl::mm {

// ===========================================================================
// Value：NaN-boxing
// ===========================================================================
using Value = uint64_t;

namespace box {
inline constexpr Value PAYLOAD = 0x0000FFFFFFFFFFFFull;
inline constexpr uint64_t TAG_NAN = 0x7FF8;     // 规范 NaN（仍按 double 解释）
inline constexpr uint64_t TAG_PTR = 0x7FFC;     // 堆对象裸地址（低 48 位）
inline constexpr uint64_t TAG_INT = 0x7FFD;     // int48
inline constexpr uint64_t TAG_SINGLE = 0x7FFE;  // None/True/False/内部哨兵
inline constexpr uint64_t TAG_HANDLE = 0x7FF9;  // 仅 ABI 句柄层（本子系统不使用）
}  // namespace box

inline constexpr Value VAL_NONE = (box::TAG_SINGLE << 48) | 0;
inline constexpr Value VAL_TRUE = (box::TAG_SINGLE << 48) | 1;
inline constexpr Value VAL_FALSE = (box::TAG_SINGLE << 48) | 2;
inline constexpr Value VAL_STOPITER = (box::TAG_SINGLE << 48) | 3;
inline constexpr Value VAL_UNDEF = (box::TAG_SINGLE << 48) | 4;

[[nodiscard]] inline uint64_t vtag(Value v) noexcept { return v >> 48; }

[[nodiscard]] inline bool v_is_tagged(Value v) noexcept {
  const uint64_t t = vtag(v);
  return t >= box::TAG_HANDLE && t <= 0x7FFF;
}
[[nodiscard]] inline bool v_is_double(Value v) noexcept { return !v_is_tagged(v); }
[[nodiscard]] inline bool v_is_ptr(Value v) noexcept { return vtag(v) == box::TAG_PTR; }
[[nodiscard]] inline bool v_is_int(Value v) noexcept { return vtag(v) == box::TAG_INT; }

[[nodiscard]] inline int64_t v_int(Value v) noexcept {
  return static_cast<int64_t>(v << 16) >> 16;
}
[[nodiscard]] inline Value v_int48(int64_t i) noexcept {
  return (box::TAG_INT << 48) | (static_cast<uint64_t>(i) & box::PAYLOAD);
}
[[nodiscard]] inline double v_dbl(Value v) noexcept { return std::bit_cast<double>(v); }
[[nodiscard]] inline Value v_dblv(double d) noexcept {
  const Value b = std::bit_cast<Value>(d);
  // NaN 载荷的高 16 位可能落在 TAG_HANDLE..0x7FFF（含 TAG_PTR）区间；不规范化会被
  // v_is_ptr/v_is_tagged 误判为指针。统一折叠到规范 NaN（TAG_NAN），与主引擎 pyl.h 同口径。
  if (((b >> 52) & 0x7FFu) == 0x7FFu && (b & 0xFFFFFFFFFFFFFull) != 0)
    return box::TAG_NAN << 48;
  return b;
}

[[nodiscard]] inline bool v_is_none(Value v) noexcept { return v == VAL_NONE; }
[[nodiscard]] inline bool v_is_bool(Value v) noexcept { return v == VAL_TRUE || v == VAL_FALSE; }
[[nodiscard]] inline bool v_truthy_raw(Value v) noexcept {
  return !(v == VAL_NONE || v == VAL_FALSE);
}

// ===========================================================================
// GCObject：16 B 固定头
// ===========================================================================
struct GCObject;

[[nodiscard]] inline GCObject* v_ptr(Value v) noexcept {
  return reinterpret_cast<GCObject*>(static_cast<uintptr_t>(v & box::PAYLOAD));
}
[[nodiscard]] inline Value v_ptrv(const void* p) noexcept {
  return (box::TAG_PTR << 48) | static_cast<Value>(reinterpret_cast<uintptr_t>(p));
}

// flags 位布局（uint16_t）
enum : uint16_t {
  GC_PINNED = 1u << 0,      // 本轮 GC 被保守扫描/回退路径钉住，不得搬迁
  GC_MARKED = 1u << 1,      // 本轮可达
  GC_OLD = 1u << 2,         // 位于老年代（非移动）
  GC_FORWARDED = 1u << 3,   // from-space 对象已转发；next 指向新地址
  GC_LARGE = 1u << 4,       // 大对象/原生资源，直接老年代
  GC_REMEMBERED = 1u << 5,  // 老对象已登记进记忆集（有 old→young 边）
  GC_FINALIZABLE = 1u << 6, // 类型带终结器
  GC_WEAK = 1u << 7,        // 弱引用对象
  GC_INTERNED = 1u << 8,    // 驻留串（未来字符串层使用）
  GC_FINALIZED = 1u << 11,  // 终结器已入队/已执行，避免重复复活

  GC_AGE_SHIFT = 9,
  GC_AGE_MASK = 3u << GC_AGE_SHIFT
};

inline constexpr uint16_t kAgeNew = 0u << GC_AGE_SHIFT;
inline constexpr uint16_t kAgeSurvival = 1u << GC_AGE_SHIFT;
inline constexpr uint16_t kAgeOld = 2u << GC_AGE_SHIFT;

struct GCObject {
  GCObject* next;    // 老年代链 / GC 转发地址
  uint32_t size;     // 对象总字节数（含 16 B 头）
  uint8_t tt;        // 类型 id（TypeTag）
  uint16_t flags;    // 上述标志位 + 年龄
};

static_assert(sizeof(GCObject) == 16, "GCObject 头必须保持 16 B");

[[nodiscard]] inline uint16_t gc_age(const GCObject* o) noexcept {
  return static_cast<uint16_t>(o->flags & GC_AGE_MASK);
}
inline void gc_set_age(GCObject* o, uint16_t age) noexcept {
  o->flags = static_cast<uint16_t>((o->flags & ~GC_AGE_MASK) | age);
}
[[nodiscard]] inline bool gc_is_old(const GCObject* o) noexcept {
  return (o->flags & GC_OLD) != 0;
}
[[nodiscard]] inline bool gc_is_forwarded(const GCObject* o) noexcept {
  return (o->flags & GC_FORWARDED) != 0;
}
[[nodiscard]] inline bool gc_is_pinned(const GCObject* o) noexcept {
  return (o->flags & GC_PINNED) != 0;
}
[[nodiscard]] inline bool gc_is_marked(const GCObject* o) noexcept {
  return (o->flags & GC_MARKED) != 0;
}

[[nodiscard]] inline size_t align_up(size_t n, size_t align) noexcept {
  return (n + align - 1u) & ~(align - 1u);
}
[[nodiscard]] inline bool addr_is_aligned(const void* p, size_t align) noexcept {
  return (reinterpret_cast<uintptr_t>(p) & (align - 1u)) == 0;
}

// ===========================================================================
// 类型描述
// ===========================================================================
class Heap;
struct SlotVisitor;

using TypeTag = uint8_t;
using TraverseFn = void (*)(Heap&, GCObject*, SlotVisitor&);
using FreePayloadFn = void (*)(Heap&, GCObject*);
using RelocateFixupFn = void (*)(GCObject* dst, GCObject* src);

enum : uint32_t {
  kTypeMovable = 1u << 0,             // 可进入 Immix 并搬迁
  kTypeNonMoving = 1u << 1,           // 永远老年代原址（FILE*/regex/mpd_t/协程栈等）
  kTypeHasPayload = 1u << 2,          // free_payload 需要释放外置载荷
  kTypeWeak = 1u << 3,                // 弱引用：referent 不参与强标记
  kTypeFinalizable = 1u << 4,         // 不可达时复活并进终结队列
  kTypeLargeOnly = 1u << 5,           // 即使尺寸不大也直接进老年代
  kTypeHasInteriorPointers = 1u << 6  // 载荷含可被 C 裸指针借用的内部地址（str/bytes）
};

struct TypeDescriptor {
  const char* name = nullptr;
  TraverseFn traverse = nullptr;
  FreePayloadFn free_payload = nullptr;
  RelocateFixupFn relocate_fixup = nullptr;  // 搬迁后修正自相对指针
  uint32_t flags = kTypeNonMoving;
};

// 可写槽访问器。GC 只通过它暴露字段地址，禁止按值枚举。
struct SlotVisitor {
  void* ctx = nullptr;
  void (*visit_value)(void* ctx, Value* slot) = nullptr;
  void (*visit_object)(void* ctx, GCObject** slot) = nullptr;

  inline void visit(Value* slot) const {
    if (visit_value) visit_value(ctx, slot);
  }
  inline void visit(GCObject** slot) const {
    if (visit_object) visit_object(ctx, slot);
  }
};

}  // namespace pyl::mm

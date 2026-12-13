// pyl::mm —— GC 对象层：mm::Heap 私有标记位义、类型描述与可写槽访问器
// ============================================================================
// 值表示 / 单例 / 取值器 / GCObject 头 / 分配器签名都在 value.h（引擎与 src/mm 共用）。
//
// 本文件的 HB_* 位是 **mm::Heap 私有**的 16 位 marked 用法：
//   · 引擎的权威位布局在 src/pyl.h「GC」段（三色 bit0-1、年龄 bit2-4、驻留/终结/
//     转发/epoch），产品对象全部按它解释；
//   · mm::Heap 尚未被引擎使用（只由 tests/mm_smoke 驱动），两套布局互斥、禁止混用；
//   · mm::Heap 接管主引擎时须整体移植到引擎布局（见 docs/内存管理.md）。
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include "mm_config.h"
#include "value.h"

namespace pyl::mm {

class Heap;
struct SlotVisitor;

// marked 位布局（uint16_t；HB_ = Heap-only，与 pyl.h 的 GC_* 位义互斥）
enum : uint16_t {
  HB_PINNED = 1u << 0,      // 本轮 GC 被保守扫描/回退路径钉住，不得搬迁
  HB_MARKED = 1u << 1,      // 本轮可达
  HB_OLD = 1u << 2,         // 位于老年代（非移动）
  HB_FORWARDED = 1u << 3,   // from-space 对象已转发；next 指向新地址
  HB_LARGE = 1u << 4,       // 大对象/原生资源，直接老年代
  HB_REMEMBERED = 1u << 5,  // 老对象已登记进记忆集（有 old→young 边）
  HB_FINALIZABLE = 1u << 6, // 类型带终结器
  HB_WEAK = 1u << 7,        // 弱引用对象
  HB_INTERNED = 1u << 8,    // 驻留串（未来字符串层使用）
  HB_FINALIZED = 1u << 11,  // 终结器已入队/已执行，避免重复复活

  HB_AGE_SHIFT = 9,
  HB_AGE_MASK = 3u << HB_AGE_SHIFT
};

inline constexpr uint16_t kAgeNew = 0u << HB_AGE_SHIFT;
inline constexpr uint16_t kAgeSurvival = 1u << HB_AGE_SHIFT;
inline constexpr uint16_t kAgeOld = 2u << HB_AGE_SHIFT;

[[nodiscard]] inline uint16_t hb_age(const GCObject* o) noexcept {
  return static_cast<uint16_t>(o->marked & HB_AGE_MASK);
}
inline void hb_set_age(GCObject* o, uint16_t age) noexcept {
  o->marked = static_cast<uint16_t>((o->marked & ~HB_AGE_MASK) | age);
}
[[nodiscard]] inline bool hb_is_old(const GCObject* o) noexcept {
  return (o->marked & HB_OLD) != 0;
}
[[nodiscard]] inline bool hb_is_forwarded(const GCObject* o) noexcept {
  return (o->marked & HB_FORWARDED) != 0;
}
[[nodiscard]] inline bool hb_is_pinned(const GCObject* o) noexcept {
  return (o->marked & HB_PINNED) != 0;
}
[[nodiscard]] inline bool hb_is_marked(const GCObject* o) noexcept {
  return (o->marked & HB_MARKED) != 0;
}

// ===========================================================================
// 类型描述
// ===========================================================================
using TypeTag = uint8_t;
static_assert(sizeof(TypeTag) == 1, "TypeTag 必须是单字节（与 GCObject::tt 一致）");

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

// pyl::mm —— GC 对象层：类型描述与可写槽访问器
// ============================================================================
// 值表示 / 单例 / 取值器 / GCObject 头 / marked 位布局都在 value.h（引擎与 src/mm 共用）。
// 本文件只保留 Heap 使用的 HB_* 兼容别名、类型描述表与 SlotVisitor。
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include "mm_config.h"
#include "value.h"

namespace pyl::mm {

class Heap;
struct SlotVisitor;

// marked 位布局：单一权威来源在 value.h 的 OBJ_*（三色 + 年龄 + 驻留/终结/转发/
// epoch/pinned）。HB_* 只是 Heap 内部沿用的旧名别名，不再另设一套位义。
enum : uint16_t {
    HB_PINNED = OBJ_PINNED,
    HB_FORWARDED = OBJ_FORWARDED,
    HB_REMEMBERED = OBJ_REMEMBERED,
    HB_FINALIZABLE = OBJ_FINALIZABLE,
    HB_INTERNED = OBJ_INTERNED,
    HB_FINALIZED = OBJ_FINALIZED,

    HB_AGE_SHIFT = OBJ_AGE_SHIFT,
    HB_AGE_MASK = OBJ_AGE_MASK
};

inline constexpr uint16_t kAgeNew = OBJ_AGE_NEW;
inline constexpr uint16_t kAgeSurvival = OBJ_AGE_SURVIVAL;
inline constexpr uint16_t kAgeOld = OBJ_AGE_OLD;

[[nodiscard]] inline uint16_t hb_age(const GCObject *o) noexcept {
    return static_cast<uint16_t>(o->marked & OBJ_AGE_MASK);
}
inline void hb_set_age(GCObject *o, uint16_t age) noexcept {
    o->marked = static_cast<uint16_t>((o->marked & ~OBJ_AGE_MASK) | age);
}
[[nodiscard]] inline bool hb_is_old(const GCObject *o) noexcept { return (o->marked & OBJ_OLD) != 0; }
[[nodiscard]] inline bool hb_is_forwarded(const GCObject *o) noexcept { return (o->marked & OBJ_FORWARDED) != 0; }
[[nodiscard]] inline bool hb_is_pinned(const GCObject *o) noexcept { return (o->marked & OBJ_PINNED) != 0; }
[[nodiscard]] inline uint16_t hb_color(const GCObject *o) noexcept {
    return static_cast<uint16_t>(o->marked & OBJ_COLOR_MASK);
}

// ===========================================================================
// 类型描述
// ===========================================================================
using TypeTag = uint8_t;
static_assert(sizeof(TypeTag) == 1, "TypeTag 必须是单字节（与 GCObject::tt 一致）");

using TraverseFn = void (*)(Heap &, GCObject *, SlotVisitor &);
using FreePayloadFn = void (*)(Heap &, GCObject *);
using RelocateFixupFn = void (*)(GCObject *dst, GCObject *src);

enum : uint32_t {
    kTypeMovable = 1u << 0,             // 可进入 Immix 并搬迁
    kTypeNonMoving = 1u << 1,           // 永远老年代原址（FILE*/regex/mpd_t/协程栈等）
    kTypeHasPayload = 1u << 2,          // free_payload 需要释放外置载荷
    kTypeWeak = 1u << 3,                // 弱引用：referent 不参与强标记
    kTypeFinalizable = 1u << 4,         // 不可达时复活并进终结队列
    kTypeLargeOnly = 1u << 5,           // 即使尺寸不大也直接进老年代
    kTypeHasInteriorPointers = 1u << 6, // 载荷含可被 C 裸指针借用的内部地址（str/bytes）
    // 持有“非屏障可变槽”：解释器/状态机直接改写其引用槽（协程栈、gen_* 等），不经过
    // Heap::write_barrier。增量 major 的原子收尾必须对该类型的活对象强制重扫一次，
    // 否则标记窗口内写入的新子对象会在翻白时被漏标。
    kTypeRetraceAtomic = 1u << 7
};

struct TypeDescriptor {
    const char *name = nullptr;
    TraverseFn traverse = nullptr;
    FreePayloadFn free_payload = nullptr;
    RelocateFixupFn relocate_fixup = nullptr; // 搬迁后修正自相对指针
    // 大容器脏块扫描（List/Dict/Instance 等 >512 槽）：返回块数（非大容器=0）与按块遍历槽位。
    uint32_t (*dirty_chunk_count)(const GCObject *obj) = nullptr;
    void (*dirty_visit_chunk)(Heap &, GCObject *, SlotVisitor &, uint32_t chunk) = nullptr;
    uint32_t flags = kTypeNonMoving;
};

// 可写槽访问器。GC 只通过它暴露字段地址，禁止按值枚举。
struct SlotVisitor {
    void *ctx = nullptr;
    void (*visit_value)(void *ctx, Value *slot) = nullptr;
    void (*visit_object)(void *ctx, GCObject **slot) = nullptr;
    void (*visit_values_fn)(void *ctx, Value *slots, uint32_t count) = nullptr;

    inline void visit(Value *slot) const {
        if (visit_value)
            visit_value(ctx, slot);
    }
    inline void visit(GCObject **slot) const {
        if (visit_object)
            visit_object(ctx, slot);
    }
    inline void visit_values(Value *slots, uint32_t count) const {
        if (visit_values_fn) {
            visit_values_fn(ctx, slots, count);
        } else if (visit_value) {
            for (uint32_t i = 0; i < count; ++i)
                visit_value(ctx, &slots[i]);
        }
    }
};

} // namespace pyl::mm

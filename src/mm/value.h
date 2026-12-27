// pyl::mm —— 共享值层（单一来源）
// ============================================================================
// 引擎（src/pyl.h）与 src/mm/*.h 都只从这里取 NaN-boxing 值表示、单例常量、
// 取值器与 GCObject 固定 16 B 头；不得再各留一份副本。
//
// 本文件只依赖 <bit>/<cstddef>/<cstdint>，不依赖 VM / Heap / GC 任何一层。
//
// GCObject 的 16 位 `marked` 字段：
//   · 权威位布局就在本文件下方（OBJ_*）；src/pyl.h 的 GC_* 与 src/mm/object.h 的 HB_*
//     都是它的别名，全仓只有一套布局，禁止另立副本。
//   · src/mm::Heap 是引擎唯一的收集器；本文件的位布局直接决定产品对象的三色/年龄语义。
// ============================================================================
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>

namespace pyl::mm {

// ===========================================================================
// Value：NaN-boxing
// ===========================================================================
using Value = uint64_t;

namespace box {
inline constexpr Value PAYLOAD = 0x0000FFFFFFFFFFFFull;
inline constexpr uint64_t TAG_NAN = 0x7FF8;    // 规范 NaN（仍按 double 解释）
inline constexpr uint64_t TAG_HANDLE = 0x7FF9; // ABI 句柄（插件/宿主层）
inline constexpr uint64_t TAG_PTR = 0x7FFC;    // 堆对象裸地址（低 48 位）
inline constexpr uint64_t TAG_INT = 0x7FFD;    // int48
inline constexpr uint64_t TAG_SINGLE = 0x7FFE; // None/True/False/内部哨兵
inline constexpr uint64_t TAG_MISC = 0x7FFF;   // 预留
} // namespace box

// 单例
inline constexpr Value VAL_NONE = (box::TAG_SINGLE << 48) | 0;
inline constexpr Value VAL_TRUE = (box::TAG_SINGLE << 48) | 1;
inline constexpr Value VAL_FALSE = (box::TAG_SINGLE << 48) | 2;
inline constexpr Value VAL_UNDEF = (box::TAG_SINGLE << 48) | 4;  // 未初始化寄存器/已删槽
inline constexpr Value VAL_NOSELF = (box::TAG_SINGLE << 48) | 5; // 绑定方法无 self 哨兵

[[nodiscard]] inline uint64_t vtag(Value v) noexcept { return v >> 48; }
// 0x7FF8 高位 = 规范化 double NaN（v_dblv 产物）——必须留在 double 域
[[nodiscard]] inline bool v_is_tagged(Value v) noexcept {
    const uint64_t t = vtag(v);
    return t >= box::TAG_HANDLE && t <= 0x7FFF;
}
[[nodiscard]] inline bool v_is_double(Value v) noexcept { return !v_is_tagged(v); }
[[nodiscard]] inline bool v_is_int(Value v) noexcept { return vtag(v) == box::TAG_INT; }
[[nodiscard]] inline int64_t v_int(Value v) noexcept { return static_cast<int64_t>(v << 16) >> 16; }
[[nodiscard]] inline bool i_fits48(int64_t i) noexcept { return i >= -(1ll << 47) && i < (1ll << 47); }
[[nodiscard]] inline Value v_int48(int64_t i) noexcept {
    return (box::TAG_INT << 48) | (static_cast<uint64_t>(i) & box::PAYLOAD);
}
[[nodiscard]] inline bool v_is_ptr(Value v) noexcept { return vtag(v) == box::TAG_PTR; }
[[nodiscard]] inline double v_dbl(Value v) noexcept { return std::bit_cast<double>(v); }
[[nodiscard]] inline Value v_dblv(double d) noexcept {
    const Value b = std::bit_cast<Value>(d);
    // NaN 载荷的高 16 位可能落在 TAG_HANDLE..0x7FFF（含 TAG_PTR）区间；不规范化会被
    // v_is_ptr/v_is_tagged 误判为指针。统一折叠到规范 NaN（TAG_NAN）。
    if (((b >> 52) & 0x7FFu) == 0x7FFu && (b & 0xFFFFFFFFFFFFFull) != 0)
        return box::TAG_NAN << 48;
    return b;
}
[[nodiscard]] inline bool v_is_none(Value v) noexcept { return v == VAL_NONE; }
[[nodiscard]] inline bool v_is_bool(Value v) noexcept { return v == VAL_TRUE || v == VAL_FALSE; }
// 原始真值（不含容器 __len__/__bool__；实例由 VM 层补全）。int/double 按数值判真，
// NaN 为真（与 Python 一致）。
[[nodiscard]] inline bool v_truthy_raw(Value v) noexcept {
    if (v == VAL_TRUE)
        return true;
    if (v == VAL_NONE || v == VAL_FALSE)
        return false;
    if (v_is_int(v))
        return v_int(v) != 0;
    if (v_is_double(v))
        return v_dbl(v) != 0.0;
    return true;
}

// ===========================================================================
// GCObject：8 B 固定头（布局由引擎 pyl.h 的 marked 位定义权威解释）
// ---------------------------------------------------------------------------
// 对象整体按 kObjectAlign(16) 对齐，负载从偏移 8 起（保持 8 字节对齐）。
// 没有对象链指针：Heap 用 Immix 分配位图 / 老年代页槽枚举对象。
// 指针类型 tag（v11）：tt == kTagForward 的 8 字节不是对象头而是“转发条目”——tt 之后的 56 位
// （偏移 1..7，小端逐字节）是 Next 指针。年轻代搬迁后的旧副本就是这样一条条目；读任何头字段
// 之前必须先判 tt（mm/object.h 的 hb_is_forwarded / hb_get_forward）。
// ===========================================================================
struct GCObject {
    uint8_t tt;     // 类型 id（TypeTag）；kTagForward = 指针类型（其余 56 位是 Next 指针）
    // 独立对象标志位（8 位，按位分配）。与 marked 的分色/分代位分开，供引擎/内核
    // 按需登记；未登记位必须保持 0。分配器 memset 清零，搬迁/复制随对象头整体复制。
    uint8_t flags;
    uint16_t marked; // 三色/年龄/驻留/转发/epoch 位（单一权威布局，见下）
    uint32_t size;   // 对象总字节数（含 8 B 头）
};
inline constexpr uint8_t kTagForward = 0xFFu; // 指针类型 tag：落在 [0, kTypeCount) 之外，误入类型表即暴露
inline constexpr uint8_t OBJ_FLAG_HAS_UID = 0x01u;
// 老年代终结候选表 old_finalizable_ 登记位（仅存活老对象；死亡摘表时清除）。
inline constexpr uint8_t OBJ_FLAG_OLD_FINALIZABLE = 0x02u;
// 地址永久固定位（侧表键/C 裸指针借用的可搬对象）：minor 不搬迁，视为永久 Pinned。
inline constexpr uint8_t OBJ_FLAG_FIXED = 0x04u;
// 大容器已在 Heap::dirty_chunks_ 中建表（避免小对象老→幼写每次查表 erase）。
inline constexpr uint8_t OBJ_FLAG_DIRTY_TRACKED = 0x08u;
// T_BOUND 作为 functools.cmp_to_key 的比较键载体：self=原对象，func=比较函数。
inline constexpr uint8_t OBJ_FLAG_CMPKEY = 0x40u;
// List 同质策略（占 flags 位 4..5：0=GENERIC, 1=INT48, 2=DOUBLE, 3=EMPTY）。
inline constexpr uint8_t OBJ_FLAG_LIST_STRAT_SHIFT = 4u;
inline constexpr uint8_t OBJ_FLAG_LIST_STRAT_MASK = 0x30u;
static_assert(sizeof(GCObject) == 8, "GCObject 头必须保持 8 B");
static_assert(offsetof(GCObject, tt) == 0, "GCObject::tt 偏移不得改变");
static_assert(offsetof(GCObject, flags) == 1, "GCObject::flags 偏移不得改变");
static_assert(offsetof(GCObject, marked) == 2, "GCObject::marked 偏移不得改变");
static_assert(offsetof(GCObject, size) == 4, "GCObject::size 偏移不得改变");

// ===========================================================================
// marked 16 位布局（引擎与 src/mm 单一权威来源）
// ---------------------------------------------------------------------------
// 三色协议（白位翻转 + epoch）：
//   0-1   color：0/1=白（current_white 决定哪一个是本轮死色）、2=灰、3=黑
//   2-3   age：0=NEW 1=SURVIVAL 2=OLD 3=TOUCHED（2 位，mask 0x3）
//   4     OLD       物理老年代位（与年龄计数分离）
//   5     INTERNED     驻留串（sweep 时摘 strtab）
//   6     FINALIZABLE  对象可终结（实例 __del__ / 协程 finally）
//   7     FINALIZED    已入终结队列（防重复）
//   8     REMEMBERED   在分代记忆集里（老→幼边）
//   9     HASH_OK      哈希已计算
//   10    ASCII        str 全 ASCII
//   11    （保留，v11 起不复用）转发改由指针类型 tag 表示：tt == kTagForward、其后 56 位是 Next 指针
//   12    STR_SIDE     该 Str 已启用码点位置侧表（持久位，GC 复位时保留）
//   13    PINNED       本轮被保守扫描/回退路径钉住，不得搬迁
//   14-15 EPOCH       增量 major 标记代际（1..3；0=未标记/新对象）
//
// 判定口径：
//   · 分代 minor：存活 = color==BLACK（OLD 对象不参与 minor 清扫）；
//   · 增量 major：存活 = color==BLACK 且 EPOCH==当前 mark_epoch。
//   · 对象是否老年代：看 OBJ_OLD 位（hb_is_old）。
// ===========================================================================
enum : uint16_t {
    OBJ_COLOR_MASK = 0x3,
    OBJ_WHITE0 = 0,
    OBJ_WHITE1 = 1,
    OBJ_GRAY = 2,
    OBJ_BLACK = 3,

    OBJ_AGE_SHIFT = 2,
    OBJ_AGE_MASK = 0x3u << OBJ_AGE_SHIFT,
    OBJ_AGE_NEW = 0u << OBJ_AGE_SHIFT,
    OBJ_AGE_SURVIVAL = 1u << OBJ_AGE_SHIFT,
    OBJ_AGE_OLD = 2u << OBJ_AGE_SHIFT,
    OBJ_AGE_TOUCHED = 3u << OBJ_AGE_SHIFT,
    // 物理老年代位（与年龄计数分离：年龄可到 3 级仍未晋升）。
    OBJ_OLD = 1u << 4,

    OBJ_INTERNED = 1u << 5,
    OBJ_FINALIZABLE = 1u << 6,
    OBJ_FINALIZED = 1u << 7,
    OBJ_REMEMBERED = 1u << 8,
    OBJ_HASH_OK = 1u << 9,
    OBJ_ASCII = 1u << 10,
    OBJ_FORWARDED = 1u << 11, // v11 起保留不复用：转发由 tt == kTagForward（指针类型）表示，此位恒 0
    OBJ_STR_SIDE = 1u << 12,
    OBJ_PINNED = 1u << 13,

    OBJ_EPOCH_SHIFT = 14,
    OBJ_EPOCH_MASK = 0x3u << OBJ_EPOCH_SHIFT,
};

static_assert((OBJ_COLOR_MASK & OBJ_AGE_MASK) == 0, "color/age 位重叠");
static_assert((OBJ_AGE_MASK & OBJ_INTERNED) == 0, "age/interned 位重叠");
static_assert((OBJ_EPOCH_MASK & OBJ_PINNED) == 0, "epoch/pinned 位重叠");

[[nodiscard]] inline GCObject *v_ptr(Value v) noexcept {
    return reinterpret_cast<GCObject *>(static_cast<uintptr_t>(v & box::PAYLOAD));
}
[[nodiscard]] inline Value v_ptrv(const void *p) noexcept {
    return (box::TAG_PTR << 48) | static_cast<Value>(reinterpret_cast<uintptr_t>(p));
}

// ===========================================================================
// 通用工具（引擎与 src/mm 共用）
// ===========================================================================
[[nodiscard]] inline size_t align_up(size_t n, size_t align) noexcept { return (n + align - 1u) & ~(align - 1u); }
[[nodiscard]] inline bool addr_is_aligned(const void *p, size_t align) noexcept {
    return (reinterpret_cast<uintptr_t>(p) & (align - 1u)) == 0;
}

// 分配器回调签名（VM::alloc_fn 与 mm::Allocator::Fn 共用）
using AllocFn = void *(*)(void *ud, void *ptr, size_t osize, size_t nsize);

// 无效槽/根下标哨兵（Root<Value>、RootStack 共用）
inline constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

// 共享控制流载体：异常对象只存实体（VM::err / Heap::ErrorState），PylThrown 无载荷。
struct PylThrown {};

} // namespace pyl::mm

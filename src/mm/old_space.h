// pyl::mm —— 非移动老年代（页式分箱 mark-sweep）
// ============================================================================
// 老年代承担三类对象：
//   1. 晋升的年轻代幸存者；
//   2. 大对象（> kLargeObjectThreshold）；
//   3. 注册为 kTypeNonMoving / kTypeLargeOnly 的原生句柄类。
//
// 页式布局：
//   · 小/中对象（<= kOldMaxClassBytes）按尺寸分箱（kOldNumClasses 个 class），
//     每个 16 KiB 对齐页只含一个 class 的等长槽位，页头元数据记录 live 位图与
//     空闲链；页从 256 KiB 对齐 Arena 连续切出（一次 alloc_fn 申请 + <16 KiB 对齐浪费）。
//   · 大对象（> kOldMaxClassBytes）独立 raw 分配（恰好 bytes + 16 对齐），单对象页。
//   · 页表（bucket hash）按地址 16 KiB 桶 O(1) 定位所属页/对象：保守扫描与小对象
//     object_start_for 不再需要 O(n log n) 区间表。
//   · 增量清扫：begin_sweep 快照当前页集合，清扫窗口内新分配使用新页天然豁免；
//     sweep_step 按槽位位图与预算推进，finish_sweep 复位快照并回收死大对象页。
//
// 老年代对象地址恒稳：
//   · 外部 C 结构（FILE*、regex 编译产物、mpd_t、协程栈）不被 GC 改写；
//   · 老对象指向年轻对象的边必须通过 Heap::write_barrier 登记进记忆集。
//
// ABI/宿主若长期保存老对象裸指针，仍必须持有 Root<T>/句柄——老年代不搬，
// 但对象仍可能被回收。
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>
#ifdef _MSC_VER
#include <intrin.h>
#endif

#include "allocator.h"
#include "mm_config.h"
#include "object.h"

namespace pyl::mm {

static inline uint32_t old_ctz64(uint64_t x) noexcept {
#ifdef _MSC_VER
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return static_cast<uint32_t>(idx);
#else
    return static_cast<uint32_t>(__builtin_ctzll(x));
#endif
}

class Heap;

// 小/中对象尺寸分箱表（16 B 对齐；末位 4 KiB）。超过此值走大对象独立页。
inline constexpr uint32_t kOldMaxClassBytes = 4096;
inline constexpr uint32_t kOldNumClasses = 28;
inline constexpr uint32_t kOldPageShift = 14; // 16 KiB
inline constexpr size_t kOldPageBytes = size_t(1) << kOldPageShift;
inline constexpr uint32_t kOldArenaPages = 16; // 256 KiB arena
inline constexpr size_t kOldArenaBytes = kOldPageBytes * kOldArenaPages;
inline constexpr uint32_t kOldMaxSlots = kOldPageBytes / kObjectAlign; // 1024
inline constexpr uint32_t kOldBitWords = (kOldMaxSlots + 63) / 64;     // 16
inline constexpr uint16_t kOldLargeClass = 0xFFFFu;

class OldSpace {
  public:
    OldSpace() = default;
    ~OldSpace() = default;

    OldSpace(const OldSpace &) = delete;
    OldSpace &operator=(const OldSpace &) = delete;

    void init(Allocator *alloc, bool direct_alloc = false, bool track_page_map = true) noexcept {
        alloc_ = alloc;
        direct_alloc_ = direct_alloc;
        track_page_map_ = track_page_map;
    }
    void destroy(Heap &heap);

    // 失败返回 nullptr（调用方负责置 MemoryError）。
    [[nodiscard]] GCObject *allocate(TypeTag tt, size_t size, bool zero = true);

    // 标记-清扫（STW 一步到位；内部由 begin/sweep_step/finish 组合）。
    void sweep(Heap &heap);

    // 增量清扫：begin 快照当前页集合（清扫窗口内新分配用新页天然豁免）；
    // sweep_step 按预算推进；finish 复位快照并释放死大对象页。
    void begin_sweep();
    // 返回 true 表示还有待扫槽位。
    bool sweep_step(Heap &heap, size_t budget_bytes);
    void finish_sweep();
    [[nodiscard]] bool take_sweep_relinked() noexcept {
        bool v = sweep_relinked_;
        sweep_relinked_ = false;
        return v;
    }

    [[nodiscard]] size_t bytes() const noexcept { return bytes_; }
    [[nodiscard]] uint64_t object_count() const noexcept { return object_count_; }
    [[nodiscard]] uint64_t freed_bytes_total() const noexcept { return freed_bytes_; }
    [[nodiscard]] bool empty() const noexcept { return bytes_ == 0 && !sweeping_; }

    using ObjectFn = void (*)(void *ctx, GCObject *obj);
    // 遍历全部老对象（存活已分配槽位；不保证顺序）。
    void for_each_object(ObjectFn fn, void *ctx) const;
    template <typename Fn> void for_each(Fn &&fn) const {
        for (OldPage *pg : pages_) {
            if (!pg || pg->class_id == kOldLargeClass) {
                if (pg && (pg->live_bits[0] & 1u))
                    fn(reinterpret_cast<GCObject *>(pg->base));
                continue;
            }
            for (uint32_t wi = 0; wi < kOldBitWords; ++wi) {
                uint64_t w = pg->live_bits[wi];
                while (w) {
                    uint32_t b = old_ctz64(w);
                    uint32_t idx = wi * 64u + b;
                    if (idx < pg->obj_count)
                        fn(reinterpret_cast<GCObject *>(pg->base + (size_t)idx * pg->obj_size));
                    w &= w - 1u;
                }
            }
        }
    }
    template <typename Fn> void for_each_with_sweep_flag(Fn &&fn) const {
        const OldPage *cur_pg =
            (sweeping_ && sweep_page_idx_ < sweep_pages_.size()) ? sweep_pages_[sweep_page_idx_] : nullptr;
        for (OldPage *pg : pages_) {
            if (!pg)
                continue;
            const bool in_sweep = (pg->in_sweep != 0);
            if (pg->class_id == kOldLargeClass) {
                if (!pg->pending_free && (pg->live_bits[0] & 1u))
                    fn(reinterpret_cast<GCObject *>(pg->base), in_sweep);
                continue;
            }
            for (uint32_t wi = 0; wi < kOldBitWords; ++wi) {
                uint64_t w = pg->live_bits[wi];
                while (w) {
                    uint32_t b = old_ctz64(w);
                    uint32_t idx = wi * 64u + b;
                    if (idx < pg->obj_count) {
                        const bool unswept = in_sweep && !(pg == cur_pg && idx < sweep_slot_);
                        fn(reinterpret_cast<GCObject *>(pg->base + (size_t)idx * pg->obj_size), unswept);
                    }
                    w &= w - 1u;
                }
            }
        }
    }

    // 按需构建页表索引（关闭保守栈扫描时默认惰性关闭，首次保守扫描时补建）。
    [[nodiscard]] bool prepare_conservative_index() noexcept;
    // 地址归属判定（支持对象内部指针）。未命中返回 false。
    [[nodiscard]] bool contains(const void *p) const noexcept;
    // 找到 p 所在对象（内部指针回溯到对象头）；未命中返回 nullptr。
    [[nodiscard]] GCObject *object_start_for(const void *p) const noexcept;

  private:
    struct OldPage {
        uint8_t *base;         // 对象区基址（16 B 对齐；小页 16 KiB 对齐）
        uint8_t *raw;          // 大对象页：alloc_fn 原始指针；小页 nullptr（由 Arena 管理）
        uint32_t raw_bytes;    // 大对象页向 alloc_fn 申请的字节数（释放用）
        uint32_t capacity;     // 对象区字节数（小页 kOldPageBytes；大页对象容量）
        uint32_t obj_size;     // 槽位尺寸（class 尺寸或大对象对齐尺寸）
        uint32_t obj_count;    // 槽数（小页 capacity/obj_size；大页 1）
        uint32_t alloc_cursor; // 小页尚未发放的槽位上界
        uint32_t free_head;    // 空闲槽链头（UINT32_MAX=空；链指针存槽内偏移 sizeof(GCObject) 的 4B，不碰对象头）
        uint32_t live_count;
        uint16_t class_id; // 0..kOldNumClasses-1 或 kOldLargeClass
        uint8_t in_sweep;
        uint8_t in_free_list;
        uint8_t pending_free; // 大对象页清扫判死，待 finish_sweep 释放
        uint32_t arena_idx;   // 小页所属 Arena 下标
        uint32_t arena_page;  // 小页在 Arena 内的页号
        uint64_t live_bits[kOldBitWords];
        OldPage *next_free;     // 同 class 有空闲槽的页链（侵入式，页即链头）
        uintptr_t first_bucket; // 页表键范围（bucket+1，含端点）
        uintptr_t last_bucket;
    };

    struct OldArena {
        uint8_t *raw;
        uint8_t *base;       // kOldPageBytes 对齐
        uint32_t pages_used; // 已切出的页数
    };

    struct PageMapEntry {
        uintptr_t key; // bucket+1；0=空；kMapTomb=墓碑
        OldPage *page;
    };

    static constexpr uintptr_t kMapTomb = ~uintptr_t(0);
    static constexpr size_t kFreeNone = 0xFFFFFFFFu;

    static uint32_t class_for_size(size_t size) noexcept;
    static uint32_t class_bytes(uint32_t cid) noexcept;

    // 页表（多条目可共享同桶：大对象页未按 16 KiB 对齐）
    [[nodiscard]] OldPage *map_find_for_addr(const void *p) const noexcept;
    bool map_ensure_room();
    bool map_grow(size_t ncap);
    bool map_insert(uintptr_t key, OldPage *page);
    void map_erase_page(uintptr_t key, OldPage *page) noexcept;
    void map_clear() noexcept;

    [[nodiscard]] OldPage *alloc_small_page(uint32_t cid);
    [[nodiscard]] OldPage *alloc_large_page(size_t size);
    void link_free_list(OldPage *pg);
    void unlink_free_list(OldPage *pg);
    void erase_page_map(OldPage *pg) noexcept;

    Allocator *alloc_ = nullptr;
    std::vector<OldArena> arenas_;
    std::vector<OldPage *> pages_;       // 所有活动页（含大对象页与空小页）
    std::vector<OldPage *> sweep_pages_; // begin_sweep 时快照
    std::vector<PageMapEntry> page_map_;
    size_t page_map_used_ = 0;
    size_t page_map_tomb_ = 0;
    OldPage *class_free_head_[kOldNumClasses]{}; // 每 class 有空闲槽的页链头
    OldPage *free_page_head_ = nullptr;          // 完全空闲的小页链（可跨 size-class 复用）
    uint32_t cur_arena_ = 0;
    size_t bytes_ = 0;
    uint64_t object_count_ = 0;
    uint64_t freed_bytes_ = 0;
    size_t sweep_page_idx_ = 0;
    uint32_t sweep_slot_ = 0;
    bool sweeping_ = false;
    bool sweep_relinked_ = false;
    // 自定义分配器/故障注入/池关闭：每个老对象直接走 alloc_fn（不走页/arena 批量预留），
    // 保证契约"每次对象分配都经 alloc_fn"与 OOM 注入语义。
    bool direct_alloc_ = false;
    bool track_page_map_ = true;
};

} // namespace pyl::mm

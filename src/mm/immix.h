// pyl::mm —— Immix 年轻代（Block / Line）
// ============================================================================
// 一个 Block = 32 KiB，32 KiB 对齐；头 1024 B（line 0..7）放元数据：
//
//   uint64_t alloc_bits[32]  对象起始位图：16 B 粒度，1 bit。
//                            保守扫描发现任意地址后，用它 O(1) 验证“真对象头”；
//                            内部指针用 clz 向前回溯最近起始位。
//   uint8_t  line_mark[256]  GC 后的 Line 状态：FREE / LIVE。
//                            mutator 分配不写 line_mark；Hole 由上一轮 GC 结果决定。
//
// 分配：
//   · 当前 Hole 内 bump；用完从 search_line 起找连续 FREE Line 组成新 Hole；
//   · 没有 Hole 时从 free / recyclable Block 取；必要时向 BlockArena 扩区段。
//
// 收集：
//   · begin_collection() 清 line_mark、把所有 Block 标记为 collect 集合；
//   · 标记/搬迁阶段对存活对象 mark_lines()；
//   · sweep() 按 alloc_bits 遍历对象：死对象 free_payload，转发对象清位，
//     pinned 对象保留；全空 Block 回收，部分存活 Block 进 recyclable。
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "allocator.h"
#include "mm_config.h"
#include "object.h"

namespace pyl::mm {

class Heap;

enum : uint32_t {
    kBlockFree = 1u << 0,       // 完全空闲，可直接 bump
    kBlockRecyclable = 1u << 1, // 部分存活，有空 Hole
    kBlockFull = 1u << 2,       // 当前正在使用/Hole 已用完
    kBlockEvac = 1u << 3,       // 本轮 GC 的搬迁目标块
    kBlockCollect = 1u << 4,    // 在本轮收集集合内
};

inline constexpr uint32_t kBlockMagic = 0x494D5842u; // "IMXB"

struct ImmixBlock {
    ImmixBlock *all_next;  // 全部 Block 链
    ImmixBlock *list_next; // free / recyclable 链
    uint32_t index;
    uint32_t flags;
    uint32_t cursor;      // 当前 Hole 的 bump 偏移
    uint32_t limit;       // 当前 Hole 的上界
    uint32_t search_line; // 下一次找 Hole 的起始 Line
    uint32_t reserved;
    uint64_t alloc_bits[32];
    uint8_t line_mark[256];
};

static_assert(sizeof(ImmixBlock) <= kBlockHeaderBytes, "ImmixBlock 元数据必须放得进 Block 头");

class BlockArena {
  public:
    explicit BlockArena(Allocator *alloc, size_t chunk_bytes = kBlockArenaChunkBytesDefault) noexcept
        : alloc_(alloc), chunk_bytes_(normalize_chunk_bytes(chunk_bytes)) {}
    ~BlockArena();

    BlockArena(const BlockArena &) = delete;
    BlockArena &operator=(const BlockArena &) = delete;

    // 释放全部区段并切换分配器（nullptr 只释放）；chunk_bytes 归一化后生效。
    void reset(Allocator *alloc, size_t chunk_bytes = kBlockArenaChunkBytesDefault) noexcept;

    // 申请一个区段（默认大小为构造/reset 指定的 chunk_bytes；want_bytes 非 0 时按
    // 32 KiB 向下取整且不超过 chunk_bytes），返回 32 KiB 对齐基址；失败返回 nullptr。
    [[nodiscard]] uint8_t *new_chunk(size_t want_bytes = 0);
    [[nodiscard]] bool owns(const void *p) const noexcept;
    [[nodiscard]] ImmixBlock *block_of(const void *p) const noexcept;

    // 单个区段切出的 Block 数（运行期确定）。
    [[nodiscard]] uint32_t chunk_blocks() const noexcept { return static_cast<uint32_t>(chunk_bytes_ / kBlockBytes); }
    [[nodiscard]] size_t chunk_bytes() const noexcept { return chunk_bytes_; }
    // 回收整块全部为空闲 Block 的 Chunk（至少保留 1 个 Chunk）。
    void reclaim_empty_chunks(ImmixBlock *&all_head, ImmixBlock *&free_head, uint32_t &total_blocks,
                              uint32_t &blocks_free) noexcept;

  private:
    struct Chunk {
        Chunk *next;
        void *raw;
        uint8_t *base;
        size_t bytes;
    };

    Allocator *alloc_ = nullptr;
    size_t chunk_bytes_ = kBlockArenaChunkBytesDefault;
    Chunk *chunks_ = nullptr;
    // owns()/block_of() 是标记热路径：先用全局 [lo_,hi_) 快拒，再命中缓存。
    // 单线程 VM；chunk 只在 reset() 整体释放，缓存随之失效。
    mutable Chunk *last_hit_ = nullptr;
    uintptr_t lo_ = 0;
    uintptr_t hi_ = 0;
};

class ImmixSpace {
  public:
    struct Stats {
        size_t used_bytes = 0;
        size_t live_bytes = 0;
        size_t capacity_bytes = 0;
        uint32_t blocks_total = 0;
        uint32_t blocks_free = 0;
        uint32_t blocks_recyclable = 0;
        uint32_t blocks_full = 0;
        uint32_t pinned_objects = 0;
        uint64_t objects = 0;
    };

    ImmixSpace() = default;
    ~ImmixSpace();

    ImmixSpace(const ImmixSpace &) = delete;
    ImmixSpace &operator=(const ImmixSpace &) = delete;

    // chunk_bytes 必须是 32 KiB 整数倍（内部归一化并夹紧）；创建后不可改。
    void init(Allocator *alloc, uint32_t initial_blocks, uint32_t max_blocks,
              size_t chunk_bytes = kBlockArenaChunkBytesDefault);
    void destroy();

    // 小型可搬对象分配。size 含 16 B 对象头；不触发 GC。
    [[nodiscard]] GCObject *allocate(TypeTag tt, size_t size, bool zero = true);

    // 分配热路径内联快路径：当前 Hole 直接 bump（语义同 allocate() 的 allocate_in 快路径，含分配清零）。
    // size 须已按 kObjectAlign 对齐且 >= sizeof(GCObject)；当前块无空间时返回 nullptr，由调用方走慢路径。
    [[nodiscard]] inline GCObject *allocate_fast(TypeTag tt, size_t size) noexcept {
        ImmixBlock *b = current_;
        if (!PYL_MM_LIKELY(b != nullptr))
            return nullptr;
        const uint32_t off = b->cursor;
        const size_t end = static_cast<size_t>(off) + size;
        if (PYL_MM_UNLIKELY(end > b->limit))
            return nullptr;
        auto *obj = reinterpret_cast<GCObject *>(reinterpret_cast<uint8_t *>(b) + off);
        b->cursor = static_cast<uint32_t>(end);
        const uint32_t idx = off / static_cast<uint32_t>(kObjectAlign);
        b->alloc_bits[idx >> 6] |= (1ull << (idx & 63u));
        std::memset(obj, 0, size);
        obj->size = static_cast<uint32_t>(size);
        obj->tt = tt;
        ++object_count_;
        const uint32_t first_line = off / static_cast<uint32_t>(kLineBytes);
        const uint32_t last_line = (off + static_cast<uint32_t>(size) - 1u) / static_cast<uint32_t>(kLineBytes);
        if (PYL_MM_LIKELY(first_line == last_line)) {
            b->line_mark[first_line] = kLineLive;
        } else {
            const uint32_t nlines = last_line - first_line + 1;
            if (nlines > 4)
                std::memset(&b->line_mark[first_line], kLineLive, nlines);
            else
                for (uint32_t l = first_line; l <= last_line; ++l)
                    b->line_mark[l] = kLineLive;
        }
        used_bytes_ += size;
        return obj;
    }

    // 免清零热路径（Str/Bytes/Tuple 等构造器立即完整覆写载荷；只清 16 B 对象头）。
    [[nodiscard]] inline GCObject *allocate_fast_nozero(TypeTag tt, size_t size) noexcept {
        ImmixBlock *b = current_;
        if (!PYL_MM_LIKELY(b != nullptr))
            return nullptr;
        const uint32_t off = b->cursor;
        const size_t end = static_cast<size_t>(off) + size;
        if (PYL_MM_UNLIKELY(end > b->limit))
            return nullptr;
        auto *obj = reinterpret_cast<GCObject *>(reinterpret_cast<uint8_t *>(b) + off);
        b->cursor = static_cast<uint32_t>(end);
        const uint32_t idx = off / static_cast<uint32_t>(kObjectAlign);
        b->alloc_bits[idx >> 6] |= (1ull << (idx & 63u));
        // GCObject 头恰 8 B：{tt@0, flags@1, marked@2, size@4}；免清零路径只写这一字（flags/marked 清 0）。
        const uint64_t hdr = (static_cast<uint64_t>(size) << 32) | static_cast<uint32_t>(tt);
        std::memcpy(obj, &hdr, sizeof(hdr));
        ++object_count_;
        const uint32_t first_line = off / static_cast<uint32_t>(kLineBytes);
        const uint32_t last_line = (off + static_cast<uint32_t>(size) - 1u) / static_cast<uint32_t>(kLineBytes);
        if (PYL_MM_LIKELY(first_line == last_line)) {
            b->line_mark[first_line] = kLineLive;
        } else {
            const uint32_t nlines = last_line - first_line + 1;
            if (nlines > 4)
                std::memset(&b->line_mark[first_line], kLineLive, nlines);
            else
                for (uint32_t l = first_line; l <= last_line; ++l)
                    b->line_mark[l] = kLineLive;
        }
        used_bytes_ += size;
        return obj;
    }

    // GC 搬迁目标分配（只从 free Block bump，不复用 collect 集合）。
    [[nodiscard]] GCObject *allocate_evac(TypeTag tt, size_t size, bool zero = true);

    // GC 生命周期。
    // 预算调整（软）：只影响后续 Block 增长；已分配 Block 保留（0=停止增长）。
    void set_max_blocks(uint32_t n) noexcept { max_blocks_ = n; }
    void begin_collection();
    void sweep(Heap &heap);
    void finish_collection();

    // 只清运行时标记位（不释放对象）。full GC 收尾对残留 pinned 对象使用。
    // white = 当前白位；存活对象复位为该白以进入下一轮。
    void clear_marks(uint8_t white) noexcept;

    // 标记对象占用的全部 Line 为 LIVE（可跨 Line）。
    void mark_lines(GCObject *obj) noexcept;

    // 统计：本轮被保守扫描钉住的对象数。
    void note_pinned() noexcept { ++pinned_objects_; }

    // 搬迁时把旧副本从账上扣除：旧副本的头随即改写成转发条目（不再保留 size），sweep 无从扣账。
    // 每个被转发的对象恰好调用一次（evacuate / resurrect_finalizer）。
    void note_forwarded(size_t size) noexcept {
        used_bytes_ = used_bytes_ >= size ? used_bytes_ - size : 0;
        if (object_count_)
            --object_count_;
    }

    // 保守扫描用：验证 p 是否是合法对象（支持内部指针）。
    [[nodiscard]] GCObject *object_start_for(const void *p) const noexcept;

    // 本轮搬迁目标块判定：p 已在本轮 evac 块内 ⟺ 它是本轮已复制的存活副本，
    // 不得再次搬迁（同一 holder 被多趟遍历时会二次遇到）。
    [[nodiscard]] bool is_evac_address(const void *p) const noexcept;

    [[nodiscard]] bool owns(const void *p) const noexcept { return arena_.owns(p); }
    [[nodiscard]] ImmixBlock *block_of(const void *p) const noexcept { return arena_.block_of(p); }

    using ObjectFn = void (*)(void *ctx, GCObject *obj);
    // 遍历本轮 collect 集合（不含 evac 块）内的所有已分配对象。
    void for_each_collect_object(ObjectFn fn, void *ctx) const;
    // 遍历全空间所有已分配对象（析构清载荷用）。
    void for_each_object(ObjectFn fn, void *ctx) const;

    [[nodiscard]] size_t used_bytes() const noexcept { return used_bytes_; }
    [[nodiscard]] size_t live_bytes() const noexcept { return live_bytes_; }
    [[nodiscard]] size_t capacity_bytes() const noexcept { return static_cast<size_t>(block_count_) * kBlockBytes; }
    [[nodiscard]] uint64_t object_count() const noexcept { return object_count_; }
    [[nodiscard]] uint64_t freed_bytes_total() const noexcept { return freed_bytes_; }
    // 实际生效的区段大小 / 单区段 Block 数（init 归一化后）。
    [[nodiscard]] size_t chunk_bytes() const noexcept { return arena_.chunk_bytes(); }
    [[nodiscard]] uint32_t chunk_blocks() const noexcept { return arena_.chunk_blocks(); }
    [[nodiscard]] Stats stats() const;

  private:
    static void block_init(ImmixBlock *b, uint32_t index) noexcept;
    static void block_reset_free(ImmixBlock *b) noexcept;
    static void block_set_alloc_bit(ImmixBlock *b, uint32_t offset) noexcept;
    static void block_clear_alloc_bit(ImmixBlock *b, uint32_t offset) noexcept;
    static bool block_has_alloc_bit(const ImmixBlock *b, uint32_t offset) noexcept;
    static bool block_is_empty(const ImmixBlock *b) noexcept;
    static bool block_has_free_line(const ImmixBlock *b) noexcept;

    [[nodiscard]] bool grow();
    [[nodiscard]] ImmixBlock *acquire_block();
    [[nodiscard]] ImmixBlock *acquire_evac_block();
    [[nodiscard]] bool find_hole(const ImmixBlock *b, uint32_t need_lines, uint32_t *start_line,
                                 uint32_t *run_lines) const noexcept;

    [[nodiscard]] GCObject *allocate_in(ImmixBlock *b, TypeTag tt, size_t size, bool zero = true);
    void push_free(ImmixBlock *b) noexcept;
    void push_recyclable(ImmixBlock *b) noexcept;
    [[nodiscard]] ImmixBlock *pop_free() noexcept;
    [[nodiscard]] ImmixBlock *pop_recyclable() noexcept;
    void update_block_class(ImmixBlock *b, uint32_t old_flags) noexcept;

    BlockArena arena_{nullptr};
    ImmixBlock *all_head_ = nullptr;
    ImmixBlock *free_head_ = nullptr;
    ImmixBlock *recyclable_head_ = nullptr;
    ImmixBlock *evac_free_head_ = nullptr; // GC 期间可用于搬迁的空块
    ImmixBlock *current_ = nullptr;
    ImmixBlock *overflow_ = nullptr;
    ImmixBlock *evac_current_ = nullptr;
    uint32_t block_count_ = 0;
    uint32_t max_blocks_ = 0;
    size_t used_bytes_ = 0;
    size_t live_bytes_ = 0;
    uint32_t pinned_objects_ = 0;
    // 增量计数：供 ImmixSpace::stats()/Heap::stats() O(1) 读取，不再每次遍历 Block 链。
    uint32_t blocks_free_ = 0;
    uint32_t blocks_recyclable_ = 0;
    uint32_t blocks_full_ = 0;
    uint64_t object_count_ = 0;
    uint64_t freed_bytes_ = 0; // 累计真正回收的对象字节（不含转发搬迁副本）
    bool collecting_ = false;
};

} // namespace pyl::mm

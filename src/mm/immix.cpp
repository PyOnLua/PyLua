#include "immix.h"

#include <cstring>
#ifdef PYLUA_APICHECK
#include <cstdio>
#include <cstdlib>
#endif

#include "../simd/simd.h"
#include "gc.h"
#include "old_space.h"

#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace pyl::mm {
namespace {

[[nodiscard]] inline uint32_t ctz64(uint64_t x) noexcept {
#if defined(_MSC_VER)
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return static_cast<uint32_t>(idx);
#else
    return static_cast<uint32_t>(__builtin_ctzll(x));
#endif
}

[[nodiscard]] inline uint32_t clz64(uint64_t x) noexcept {
#if defined(_MSC_VER)
    unsigned long idx = 0;
    _BitScanReverse64(&idx, x);
    // _BitScanReverse64 返回最高有效位下标（63-clz），调用方统一按 clz 语义使用。
    return 63u - static_cast<uint32_t>(idx);
#else
    return static_cast<uint32_t>(__builtin_clzll(x));
#endif
}

[[nodiscard]] inline uintptr_t align_ptr(uintptr_t p, size_t align) noexcept {
    return (p + align - 1u) & ~static_cast<uintptr_t>(align - 1u);
}

} // namespace

// ===========================================================================
// BlockArena
// ===========================================================================
BlockArena::~BlockArena() { reset(nullptr); }

void BlockArena::reset(Allocator *alloc, size_t chunk_bytes) noexcept {
    Chunk *c = chunks_;
    while (c) {
        Chunk *next = c->next;
        if (alloc_) {
            alloc_->free(c->raw, c->bytes + kBlockBytes);
            alloc_->free(c, sizeof(Chunk));
        }
        c = next;
    }
    chunks_ = nullptr;
    last_hit_ = nullptr;
    lo_ = 0;
    hi_ = 0;
    alloc_ = alloc;
    chunk_bytes_ = normalize_chunk_bytes(chunk_bytes);
}

uint8_t *BlockArena::new_chunk(size_t want_bytes) {
    if (!alloc_ || !alloc_->valid())
        return nullptr;

    // max_blocks 截断时只申请实际需要的整数个 Block：Chunk::owns 以 bytes 为上界，
    // 区段尾部未初始化的 Block 不得被保守扫描当作合法年轻代地址。
    size_t bytes = want_bytes ? want_bytes : chunk_bytes_;
    if (bytes > chunk_bytes_)
        bytes = chunk_bytes_;
    bytes -= bytes % kBlockBytes;
    if (bytes < kBlockBytes)
        bytes = kBlockBytes;
    const size_t alloc_bytes = bytes + kBlockBytes; // 对齐余量
    void *raw = alloc_->alloc(alloc_bytes);
    if (!raw)
        return nullptr;

    Chunk *c = static_cast<Chunk *>(alloc_->alloc(sizeof(Chunk)));
    if (!c) {
        alloc_->free(raw, alloc_bytes);
        return nullptr;
    }

    uint8_t *base = reinterpret_cast<uint8_t *>(align_ptr(reinterpret_cast<uintptr_t>(raw), kBlockBytes));
    c->next = chunks_;
    c->raw = raw;
    c->base = base;
    c->bytes = bytes;
    chunks_ = c;
    const uintptr_t lo = reinterpret_cast<uintptr_t>(base);
    const uintptr_t hi = lo + bytes;
    if (lo_ == 0 && hi_ == 0) {
        lo_ = lo;
        hi_ = hi;
    } else {
        if (lo < lo_)
            lo_ = lo;
        if (hi > hi_)
            hi_ = hi;
    }
    return base;
}

void BlockArena::reclaim_empty_chunks(ImmixBlock *&all_head, ImmixBlock *&free_head, uint32_t &total_blocks,
                                      uint32_t &blocks_free) noexcept {
    if (!alloc_ || !chunks_ || !chunks_->next)
        return;
    auto chunk_all_free = [](const Chunk *c) noexcept -> bool {
        for (size_t off = 0; off < c->bytes; off += kBlockBytes) {
            const auto *b = reinterpret_cast<const ImmixBlock *>(c->base + off);
            if (b->flags != kBlockFree)
                return false;
        }
        return true;
    };
    auto in_chunk = [](const Chunk *c, const void *p) noexcept -> bool {
        const auto addr = reinterpret_cast<uintptr_t>(p);
        const auto lo = reinterpret_cast<uintptr_t>(c->base);
        return addr >= lo && addr < lo + c->bytes;
    };

    // 先统计 Chunk 总数，确保至少保留 1 个 Chunk。
    size_t nchunks = 0;
    for (Chunk *c = chunks_; c; c = c->next)
        nchunks++;
    if (nchunks <= 1)
        return;

    Chunk **cp = &chunks_;
    Chunk *reclaim_list = nullptr;
    while (*cp && nchunks > 1) {
        Chunk *c = *cp;
        if (!chunk_all_free(c)) {
            cp = &c->next;
            continue;
        }
        nchunks--;
        *cp = c->next;
        c->next = reclaim_list;
        reclaim_list = c;
    }
    const bool any_reclaimed = (reclaim_list != nullptr);
    if (any_reclaimed) {
        auto in_reclaimed = [reclaim_list, &in_chunk](const ImmixBlock *b) noexcept {
            for (Chunk *rc = reclaim_list; rc; rc = rc->next) {
                if (in_chunk(rc, b))
                    return true;
            }
            return false;
        };
        // 单趟从 free_head 与 all_head 摘除属于所有待回收 Chunk 的 Block（O(blocks)）。
        ImmixBlock **fp = &free_head;
        while (*fp) {
            if (in_reclaimed(*fp)) {
                *fp = (*fp)->list_next;
            } else {
                fp = &(*fp)->list_next;
            }
        }
        ImmixBlock **ap = &all_head;
        while (*ap) {
            if (in_reclaimed(*ap)) {
                *ap = (*ap)->all_next;
            } else {
                ap = &(*ap)->all_next;
            }
        }
        while (reclaim_list) {
            Chunk *c = reclaim_list;
            reclaim_list = c->next;
            const uint32_t nb = static_cast<uint32_t>(c->bytes / kBlockBytes);
            total_blocks = (total_blocks >= nb) ? (total_blocks - nb) : 0;
            blocks_free = (blocks_free >= nb) ? (blocks_free - nb) : 0;
#ifdef PYLUA_APICHECK
            for (size_t off = 0; off < c->bytes; off += kBlockBytes) {
                std::memset(c->base + off, 0xDD, sizeof(ImmixBlock));
            }
#endif
            alloc_->free(c->raw, c->bytes + kBlockBytes);
            alloc_->free(c, sizeof(Chunk));
        }
    }
    if (any_reclaimed) {
        last_hit_ = nullptr;
        uintptr_t nlo = 0, nhi = 0;
        for (Chunk *c = chunks_; c; c = c->next) {
            const uintptr_t clo = reinterpret_cast<uintptr_t>(c->base);
            const uintptr_t chi = clo + c->bytes;
            if (nlo == 0 && nhi == 0) {
                nlo = clo;
                nhi = chi;
            } else {
                if (clo < nlo)
                    nlo = clo;
                if (chi > nhi)
                    nhi = chi;
            }
        }
        lo_ = nlo;
        hi_ = nhi;
    }
}

bool BlockArena::owns(const void *p) const noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(p);
    if (addr < lo_ || addr >= hi_)
        return false;
    if (Chunk *h = last_hit_) {
        const auto hlo = reinterpret_cast<uintptr_t>(h->base);
        if (addr >= hlo && addr < hlo + h->bytes)
            return true;
    }
    for (Chunk *c = chunks_; c; c = c->next) {
        const auto lo = reinterpret_cast<uintptr_t>(c->base);
        if (addr >= lo && addr < lo + c->bytes) {
            last_hit_ = c;
            return true;
        }
    }
    return false;
}

ImmixBlock *BlockArena::block_of(const void *p) const noexcept {
    const auto addr = reinterpret_cast<uintptr_t>(p);
    if (addr < lo_ || addr >= hi_)
        return nullptr;
    if (Chunk *h = last_hit_) {
        const auto hlo = reinterpret_cast<uintptr_t>(h->base);
        if (addr >= hlo && addr < hlo + h->bytes) {
            const uintptr_t block_addr = hlo + ((addr - hlo) & ~static_cast<uintptr_t>(kBlockBytes - 1u));
            return reinterpret_cast<ImmixBlock *>(block_addr);
        }
    }
    for (Chunk *c = chunks_; c; c = c->next) {
        const auto lo = reinterpret_cast<uintptr_t>(c->base);
        if (addr >= lo && addr < lo + c->bytes) {
            last_hit_ = c;
            const uintptr_t block_addr = lo + ((addr - lo) & ~static_cast<uintptr_t>(kBlockBytes - 1u));
            return reinterpret_cast<ImmixBlock *>(block_addr);
        }
    }
    return nullptr;
}

// ===========================================================================
// ImmixSpace
// ===========================================================================
ImmixSpace::~ImmixSpace() { destroy(); }

void ImmixSpace::init(Allocator *alloc, uint32_t initial_blocks, uint32_t max_blocks, size_t chunk_bytes) {
    destroy();
    arena_.reset(alloc, chunk_bytes);
    max_blocks_ = max_blocks ? max_blocks : 1;
    if (initial_blocks > max_blocks_)
        initial_blocks = max_blocks_;
    while (block_count_ < initial_blocks) {
        if (!grow())
            break;
    }
}

void ImmixSpace::destroy() {
    arena_.reset(nullptr, arena_.chunk_bytes());
    all_head_ = nullptr;
    free_head_ = nullptr;
    recyclable_head_ = nullptr;
    evac_free_head_ = nullptr;
    current_ = nullptr;
    overflow_ = nullptr;
    evac_current_ = nullptr;
    block_count_ = 0;
    max_blocks_ = 0;
    used_bytes_ = 0;
    live_bytes_ = 0;
    pinned_objects_ = 0;
    blocks_free_ = 0;
    blocks_recyclable_ = 0;
    blocks_full_ = 0;
    object_count_ = 0;
    freed_bytes_ = 0;
    collecting_ = false;
}

void ImmixSpace::block_init(ImmixBlock *b, uint32_t index) noexcept {
    std::memset(b, 0, sizeof(ImmixBlock));
    b->index = index;
    b->flags = kBlockFree;
    b->cursor = static_cast<uint32_t>(kFirstObjectOffset);
    b->limit = static_cast<uint32_t>(kBlockBytes);
    b->search_line = static_cast<uint32_t>(kFirstUsableLine);
    b->reserved = kBlockMagic;
    for (size_t i = 0; i < kFirstUsableLine; ++i)
        b->line_mark[i] = kLineLive;
}

void ImmixSpace::block_reset_free(ImmixBlock *b) noexcept {
    std::memset(b->alloc_bits, 0, sizeof(b->alloc_bits));
    std::memset(b->line_mark, kLineFree, sizeof(b->line_mark));
    for (size_t i = 0; i < kFirstUsableLine; ++i)
        b->line_mark[i] = kLineLive;
    b->cursor = static_cast<uint32_t>(kFirstObjectOffset);
    b->limit = static_cast<uint32_t>(kBlockBytes);
    b->search_line = static_cast<uint32_t>(kFirstUsableLine);
    b->reserved = kBlockMagic;
}

void ImmixSpace::block_set_alloc_bit(ImmixBlock *b, uint32_t offset) noexcept {
    const uint32_t idx = offset / static_cast<uint32_t>(kObjectAlign);
    b->alloc_bits[idx >> 6] |= (1ull << (idx & 63u));
}

void ImmixSpace::block_clear_alloc_bit(ImmixBlock *b, uint32_t offset) noexcept {
    const uint32_t idx = offset / static_cast<uint32_t>(kObjectAlign);
    b->alloc_bits[idx >> 6] &= ~(1ull << (idx & 63u));
}

bool ImmixSpace::block_has_alloc_bit(const ImmixBlock *b, uint32_t offset) noexcept {
    const uint32_t idx = offset / static_cast<uint32_t>(kObjectAlign);
    return (b->alloc_bits[idx >> 6] & (1ull << (idx & 63u))) != 0;
}

bool ImmixSpace::block_is_empty(const ImmixBlock *b) noexcept {
    return ::pyl::simd::is_all_zero_u64(b->alloc_bits, 32);
}

bool ImmixSpace::block_has_free_line(const ImmixBlock *b) noexcept {
    return ::pyl::simd::find_byte(reinterpret_cast<const char *>(b->line_mark + kFirstUsableLine),
                                  kLinesPerBlock - kFirstUsableLine, kLineFree) >= 0;
}

void ImmixSpace::update_block_class(ImmixBlock *b, uint32_t old_flags) noexcept {
    auto cls = [](uint32_t f) noexcept -> int {
        if (f & kBlockFree)
            return 0;
        if (f & kBlockRecyclable)
            return 1;
        return 2;
    };
    const int o = cls(old_flags);
    const int n = cls(b->flags);
    if (o == n)
        return;
    if (o == 0)
        --blocks_free_;
    else if (o == 1)
        --blocks_recyclable_;
    else
        --blocks_full_;
    if (n == 0)
        ++blocks_free_;
    else if (n == 1)
        ++blocks_recyclable_;
    else
        ++blocks_full_;
}

bool ImmixSpace::grow() {
    if (block_count_ >= max_blocks_)
        return false;
    uint32_t n = arena_.chunk_blocks();
    if (block_count_ + n > max_blocks_)
        n = max_blocks_ - block_count_;
    if (n == 0)
        return false;
    uint8_t *base = arena_.new_chunk(static_cast<size_t>(n) * kBlockBytes);
    if (!base)
        return false;

    for (uint32_t i = 0; i < n; ++i) {
        auto *b = reinterpret_cast<ImmixBlock *>(base + static_cast<size_t>(i) * kBlockBytes);
        block_init(b, block_count_++);
        // block_init 置 kBlockFree：新块一律以 free 类入账，后续状态转换由 update_block_class 维护。
        ++blocks_free_;
        b->all_next = all_head_;
        all_head_ = b;
        if (collecting_) {
            b->flags = kBlockFree;
            b->list_next = evac_free_head_;
            evac_free_head_ = b;
        } else {
            push_free(b);
        }
    }
    return true;
}

void ImmixSpace::push_free(ImmixBlock *b) noexcept {
    const uint32_t old = b->flags;
    b->flags = kBlockFree;
    update_block_class(b, old);
    b->list_next = free_head_;
    free_head_ = b;
}

void ImmixSpace::push_recyclable(ImmixBlock *b) noexcept {
    const uint32_t old = b->flags;
    b->flags = kBlockRecyclable;
    update_block_class(b, old);
    b->list_next = recyclable_head_;
    recyclable_head_ = b;
}

ImmixBlock *ImmixSpace::pop_free() noexcept {
    ImmixBlock *b = free_head_;
    if (!b)
        return nullptr;
    free_head_ = b->list_next;
    b->list_next = nullptr;
    const uint32_t old = b->flags;
    b->flags = kBlockFull;
    update_block_class(b, old);
    return b;
}

ImmixBlock *ImmixSpace::pop_recyclable() noexcept {
    ImmixBlock *b = recyclable_head_;
    if (!b)
        return nullptr;
    recyclable_head_ = b->list_next;
    b->list_next = nullptr;
    const uint32_t old = b->flags;
    b->flags = kBlockFull;
    update_block_class(b, old);
    return b;
}

ImmixBlock *ImmixSpace::acquire_block() {
    if (ImmixBlock *b = pop_free()) {
        block_reset_free(b);
        return b;
    }
    if (ImmixBlock *b = pop_recyclable()) {
        b->cursor = 0;
        b->limit = 0;
        b->search_line = static_cast<uint32_t>(kFirstUsableLine);
        return b;
    }
    if (!grow())
        return nullptr;
    if (ImmixBlock *b = pop_free()) {
        block_reset_free(b);
        return b;
    }
    return nullptr;
}

ImmixBlock *ImmixSpace::acquire_evac_block() {
    ImmixBlock *b = evac_free_head_;
    if (b) {
        evac_free_head_ = b->list_next;
        b->list_next = nullptr;
    } else if ((b = free_head_) != nullptr) {
        free_head_ = b->list_next;
        b->list_next = nullptr;
    }
    if (!b) {
        if (!grow())
            return nullptr;
        b = evac_free_head_;
        if (!b)
            return nullptr;
        evac_free_head_ = b->list_next;
        b->list_next = nullptr;
    }
    block_reset_free(b);
    const uint32_t old = b->flags;
    b->flags = kBlockEvac;
    update_block_class(b, old);
    return b;
}

bool ImmixSpace::find_hole(const ImmixBlock *b, uint32_t need_lines, uint32_t *start_line,
                           uint32_t *run_lines) const noexcept {
    uint32_t line = b->search_line;
    if (line < kFirstUsableLine)
        line = static_cast<uint32_t>(kFirstUsableLine);
    while (line + need_lines <= kLinesPerBlock) {
        if (b->line_mark[line] != kLineFree) {
            ++line;
            continue;
        }
        uint32_t run = 0;
        while (line + run < kLinesPerBlock && b->line_mark[line + run] == kLineFree)
            ++run;
        if (run >= need_lines) {
            *start_line = line;
            *run_lines = run;
            return true;
        }
        line += run;
    }
    return false;
}

GCObject *ImmixSpace::allocate_in(ImmixBlock *b, TypeTag tt, size_t size, bool zero) {
    const uint32_t off = b->cursor;
    auto *base = reinterpret_cast<uint8_t *>(b);
    auto *obj = reinterpret_cast<GCObject *>(base + off);

    b->cursor = off + static_cast<uint32_t>(size);
    block_set_alloc_bit(b, off);

    // 新架构契约：默认分配清零；搬迁/nozero 路径（zero=false）由调用方紧接覆写。
    if (zero)
        std::memset(obj, 0, size);
    else
        obj->flags = 0;
    obj->size = static_cast<uint32_t>(size);
    obj->tt = tt;
    obj->marked = kAgeNew;
    ++object_count_;

    // 已知所属块与偏移，直接标 LIVE 行，免去 mark_lines() 的两次 BlockArena 查表。
    const uint32_t first_line = off / static_cast<uint32_t>(kLineBytes);
    const uint32_t last_line = (off + static_cast<uint32_t>(size) - 1u) / static_cast<uint32_t>(kLineBytes);
    for (uint32_t l = first_line; l <= last_line; ++l)
        b->line_mark[l] = kLineLive;

    used_bytes_ += size;
    return obj;
}

GCObject *ImmixSpace::allocate(TypeTag tt, size_t size, bool zero) {
    if (size < sizeof(GCObject))
        size = sizeof(GCObject);
    if (size > kMaxSmallObjectBytes || size > SIZE_MAX - (kObjectAlign - 1u))
        return nullptr;
    size = align_up(size, kObjectAlign);
    if (size > kMaxSmallObjectBytes)
        return nullptr; // 对齐后仍不得越过上限（防回绕；M2）

    const uint32_t need_lines = static_cast<uint32_t>((size + kLineBytes - 1u) / kLineBytes);

    for (;;) {
        if (!current_) {
            current_ = acquire_block();
            if (!current_)
                return nullptr;
        }

        if (current_->cursor + size <= current_->limit) {
            return allocate_in(current_, tt, size, zero);
        }

        // 当前 bump 洞耗尽：洞起点之前的 Line 都已被对象覆盖（allocate_in 标 LIVE），
        // 从 cursor 所在行继续找 Hole，避免每轮从头扫。
        const uint32_t cur_line = current_->cursor / static_cast<uint32_t>(kLineBytes);
        if (cur_line > current_->search_line)
            current_->search_line = cur_line;

        uint32_t start = 0;
        uint32_t run = 0;
        if (find_hole(current_, need_lines, &start, &run)) {
            current_->cursor = start * static_cast<uint32_t>(kLineBytes);
            current_->limit = (start + run) * static_cast<uint32_t>(kLineBytes);
            current_->search_line = start + run;
            continue;
        }
        // 二次机会：search_line 单调前进会漏掉它之前的洞（当时的对象更大，装不下）。
        // 当前对象更小时，从块首重扫一遍再决定是否报废；找不到才标 Full。
        if (current_->search_line > kFirstUsableLine) {
            current_->search_line = static_cast<uint32_t>(kFirstUsableLine);
            if (find_hole(current_, need_lines, &start, &run)) {
                current_->cursor = start * static_cast<uint32_t>(kLineBytes);
                current_->limit = (start + run) * static_cast<uint32_t>(kLineBytes);
                current_->search_line = start + run;
                continue;
            }
        }

        // 中等/大对象（>= 1 KiB）在当前块放不下时改走 overflow_ 块，避免过早报废 current_ 里的剩余小洞。
        if (need_lines >= 8 && block_has_free_line(current_)) {
            for (;;) {
                if (!overflow_) {
                    ImmixBlock *ob = pop_free();
                    if (!ob && grow())
                        ob = pop_free();
                    if (ob) {
                        block_reset_free(ob);
                    } else {
                        // 非破坏性扫描 recyclable_head_：仅当找到足够大的洞时才摘链，避免抽干小洞块。
                        ImmixBlock **pp = &recyclable_head_;
                        while (*pp) {
                            ImmixBlock *cand = *pp;
                            cand->search_line = static_cast<uint32_t>(kFirstUsableLine);
                            uint32_t ostart = 0, orun = 0;
                            if (find_hole(cand, need_lines, &ostart, &orun)) {
                                *pp = cand->list_next;
                                cand->list_next = nullptr;
                                {
                                    const uint32_t old = cand->flags;
                                    cand->flags = kBlockFull;
                                    update_block_class(cand, old);
                                }
                                cand->cursor = ostart * static_cast<uint32_t>(kLineBytes);
                                cand->limit = (ostart + orun) * static_cast<uint32_t>(kLineBytes);
                                cand->search_line = ostart + orun;
                                ob = cand;
                                break;
                            }
                            pp = &cand->list_next;
                        }
                        if (!ob)
                            return nullptr; // 不报废尚有小洞的 current_
                    }
                    overflow_ = ob;
                }
                if (overflow_->cursor + size <= overflow_->limit) {
                    return allocate_in(overflow_, tt, size, zero);
                }
                const uint32_t oline = overflow_->cursor / static_cast<uint32_t>(kLineBytes);
                if (oline > overflow_->search_line)
                    overflow_->search_line = oline;
                uint32_t ostart = 0, orun = 0;
                if (find_hole(overflow_, need_lines, &ostart, &orun)) {
                    overflow_->cursor = ostart * static_cast<uint32_t>(kLineBytes);
                    overflow_->limit = (ostart + orun) * static_cast<uint32_t>(kLineBytes);
                    overflow_->search_line = ostart + orun;
                    continue;
                }
                if (overflow_->search_line > kFirstUsableLine) {
                    overflow_->search_line = static_cast<uint32_t>(kFirstUsableLine);
                    if (find_hole(overflow_, need_lines, &ostart, &orun)) {
                        overflow_->cursor = ostart * static_cast<uint32_t>(kLineBytes);
                        overflow_->limit = (ostart + orun) * static_cast<uint32_t>(kLineBytes);
                        overflow_->search_line = ostart + orun;
                        continue;
                    }
                }
                overflow_->list_next = nullptr;
                if (block_has_free_line(overflow_)) {
                    push_recyclable(overflow_);
                } else {
                    const uint32_t old = overflow_->flags;
                    overflow_->flags = kBlockFull;
                    update_block_class(overflow_, old);
                }
                overflow_ = nullptr;
            }
        }

        // 当前 Block 的 Hole 用完：它可能已无任何 FREE Line，不能回 recyclable，
        // 否则 acquire_block 会反复取回同一个满块形成死循环。
        {
            const uint32_t old = current_->flags;
            current_->flags = kBlockFull;
            update_block_class(current_, old);
        }
        current_->list_next = nullptr;
        current_ = nullptr;
    }
}

GCObject *ImmixSpace::allocate_evac(TypeTag tt, size_t size, bool zero) {
    if (size < sizeof(GCObject))
        size = sizeof(GCObject);
    if (size > kMaxSmallObjectBytes || size > SIZE_MAX - (kObjectAlign - 1u))
        return nullptr;
    size = align_up(size, kObjectAlign);
    if (size > kMaxSmallObjectBytes)
        return nullptr; // 对齐后复查（M2）

    for (;;) {
        if (!evac_current_) {
            evac_current_ = acquire_evac_block();
            if (!evac_current_)
                return nullptr;
        }
        if (evac_current_->cursor + size <= evac_current_->limit) {
            GCObject *obj = allocate_in(evac_current_, tt, size, zero);
            return obj;
        }
        evac_current_ = nullptr; // 满块留在 all 链，finish_collection 分类
    }
}

void ImmixSpace::mark_lines(GCObject *obj) noexcept {
    if (!obj || !owns(obj))
        return;
    ImmixBlock *b = block_of(obj);
    if (!b)
        return;
    const auto base = reinterpret_cast<uintptr_t>(b);
    const auto addr = reinterpret_cast<uintptr_t>(obj);
    const uint32_t off = static_cast<uint32_t>(addr - base);
    if (off >= kBlockBytes)
        return;
    uint32_t first = off / static_cast<uint32_t>(kLineBytes);
    const size_t end = static_cast<size_t>(off) + obj->size;
    if (end == 0)
        return;
    uint32_t last = static_cast<uint32_t>((end - 1u) / kLineBytes);
    if (last >= kLinesPerBlock)
        last = static_cast<uint32_t>(kLinesPerBlock - 1);
    for (uint32_t i = first; i <= last; ++i)
        b->line_mark[i] = kLineLive;
}

bool ImmixSpace::is_evac_address(const void *p) const noexcept {
    if (!p)
        return false;
    ImmixBlock *b = arena_.block_of(p);
    return b && (b->flags & kBlockEvac) != 0;
}

GCObject *ImmixSpace::object_start_for(const void *p) const noexcept {
    if (!arena_.owns(p))
        return nullptr;
    ImmixBlock *b = arena_.block_of(p);
    if (!b)
        return nullptr;

    const auto base = reinterpret_cast<uintptr_t>(b);
    const auto addr = reinterpret_cast<uintptr_t>(p);
    const uint32_t off = static_cast<uint32_t>(addr - base);
    if (off < kFirstObjectOffset || off >= kBlockBytes)
        return nullptr;

    const uint32_t idx = off / static_cast<uint32_t>(kObjectAlign);
    uint32_t found = 0;
    bool have = false;

    const uint32_t word = idx >> 6;
    const uint32_t bit = idx & 63u;
    // 内部指针回溯：对象头是 <= 指针偏移的最近一个分配位（同 word 内取最高位，
    // 而不是 >= bit 的最低分配位——后者只会找到指针之后的下一个对象）。
    const uint64_t mask = (bit == 63u) ? ~0ull : ((1ull << (bit + 1u)) - 1ull);
    uint64_t w = b->alloc_bits[word] & mask;
    if (w) {
        found = (word << 6) + (63u - clz64(w));
        have = true;
    } else {
        for (uint32_t wi = word; wi-- > 0;) {
            if (b->alloc_bits[wi]) {
                found = (wi << 6) + (63u - clz64(b->alloc_bits[wi]));
                have = true;
                break;
            }
        }
    }
    if (!have)
        return nullptr;

    const uint32_t start_off = found * static_cast<uint32_t>(kObjectAlign);
    if (start_off < kFirstObjectOffset || start_off >= kBlockBytes)
        return nullptr;

    auto *obj = reinterpret_cast<GCObject *>(base + start_off);
    const uint32_t obj_sz = hb_is_forwarded(obj) ? hb_get_forward(obj)->size : obj->size;
    if (obj_sz < sizeof(GCObject))
        return nullptr;
    if (static_cast<size_t>(start_off) + obj_sz > kBlockBytes)
        return nullptr;
    if (off < start_off || off >= start_off + obj_sz)
        return nullptr;
    return obj;
}

void ImmixSpace::begin_collection() {
    live_bytes_ = 0;
    pinned_objects_ = 0;
    current_ = nullptr;
    overflow_ = nullptr;
    evac_current_ = nullptr;
    collecting_ = true;

    // 旧 free/recyclable 链失效；本轮结束时由 sweep 重新构建。
    free_head_ = nullptr;
    recyclable_head_ = nullptr;
    evac_free_head_ = nullptr;

#ifdef PYLUA_APICHECK
    ImmixBlock *prev_b = nullptr;
#endif
    for (ImmixBlock *b = all_head_, *next_b = nullptr; b; b = next_b) {
#ifdef PYLUA_APICHECK
        if (!addr_is_aligned(b, kBlockBytes) || !arena_.owns(b)) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: invalid ImmixBlock pointer in begin_collection: b=%p prev=%p\n",
                         (const void *)b, (const void *)prev_b);
            std::abort();
        }
        next_b = b->all_next;
        if (b->reserved != kBlockMagic) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: corrupt ImmixBlock in begin_collection: b=%p prev=%p reserved=0x%x flags=0x%x next=%p\n",
                         (const void *)b, (const void *)prev_b, b->reserved, b->flags, (const void *)next_b);
            std::abort();
        }
        if (next_b && (!addr_is_aligned(next_b, kBlockBytes) || !arena_.owns(next_b))) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: corrupt all_next in begin_collection: b=%p prev=%p reserved=0x%x flags=0x%x next=%p\n",
                         (const void *)b, (const void *)prev_b, b->reserved, b->flags, (const void *)next_b);
            std::abort();
        }
        prev_b = b;
#else
        next_b = b->all_next;
#endif
        if (b->flags & kBlockFree) {
            const uint32_t old = b->flags;
            b->flags = kBlockFree | kBlockCollect;
            update_block_class(b, old);
            b->list_next = evac_free_head_;
            evac_free_head_ = b;
            continue;
        }
        const uint32_t old0 = b->flags;
        b->flags = kBlockCollect;
        update_block_class(b, old0);
        b->cursor = 0;
        b->limit = 0;
        b->search_line = static_cast<uint32_t>(kFirstUsableLine);
        std::memset(b->line_mark, kLineFree, sizeof(b->line_mark));
        for (size_t i = 0; i < kFirstUsableLine; ++i)
            b->line_mark[i] = kLineLive;

        // 完全空白的 Block 本轮可以直接作为搬迁目标，避免每轮都扩新 4 MiB 区段。
        if (block_is_empty(b)) {
            const uint32_t old = b->flags;
            b->flags = kBlockFree | kBlockCollect;
            update_block_class(b, old);
            b->list_next = evac_free_head_;
            evac_free_head_ = b;
        } else {
            b->list_next = nullptr;
        }
    }
}

void ImmixSpace::sweep(Heap &heap) {
    const TypeDescriptor *types = heap.type_table();
    evac_free_head_ = nullptr;

#ifdef PYLUA_APICHECK
    ImmixBlock *prev_b = nullptr;
#endif
    for (ImmixBlock *b = all_head_, *next_b = nullptr; b; b = next_b) {
#ifdef PYLUA_APICHECK
        if (!addr_is_aligned(b, kBlockBytes) || !arena_.owns(b)) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: invalid ImmixBlock pointer in sweep: b=%p prev=%p\n",
                         (const void *)b, (const void *)prev_b);
            std::abort();
        }
        next_b = b->all_next;
        if (b->reserved != kBlockMagic) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: corrupt ImmixBlock in sweep: b=%p prev=%p reserved=0x%x flags=0x%x next=%p\n",
                         (const void *)b, (const void *)prev_b, b->reserved, b->flags, (const void *)next_b);
            std::abort();
        }
        if (next_b && (!addr_is_aligned(next_b, kBlockBytes) || !arena_.owns(next_b))) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: corrupt all_next in sweep: b=%p prev=%p reserved=0x%x flags=0x%x next=%p\n",
                         (const void *)b, (const void *)prev_b, b->reserved, b->flags, (const void *)next_b);
            std::abort();
        }
        prev_b = b;
#else
        next_b = b->all_next;
#endif
        if (b->flags & kBlockFree) {
            push_free(b);
            continue;
        }
        if (b->flags & kBlockEvac) {
            // 搬迁目标：全部存活。清运行时位，保留 alloc_bits/line_mark。
            for (uint32_t word = 0; word < 32; ++word) {
                uint64_t bits = b->alloc_bits[word];
                while (bits) {
                    const uint32_t bit = ctz64(bits);
                    bits &= bits - 1;
                    const uint32_t off = ((word << 6) + bit) * static_cast<uint32_t>(kObjectAlign);
                    auto *obj = reinterpret_cast<GCObject *>(reinterpret_cast<uint8_t *>(b) + off);
                    obj->marked &= static_cast<uint16_t>(
                        ~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_REMEMBERED | OBJ_EPOCH_MASK));
                    obj->marked |= heap.current_white();
                    live_bytes_ += obj->size;
                }
            }
            {
                const uint32_t old = b->flags;
                b->flags &= ~(kBlockEvac | kBlockCollect);
                update_block_class(b, old);
            }
            b->cursor = 0;
            b->limit = 0;
            b->search_line = static_cast<uint32_t>(kFirstUsableLine);
            if (block_has_free_line(b)) {
                push_recyclable(b);
            } else {
                // 恰好填满：不能再回 recyclable，否则分配器会反复取到无 Hole 的块。
                const uint32_t old = b->flags;
                b->flags = kBlockFull;
                update_block_class(b, old);
                b->list_next = nullptr;
            }
            continue;
        }

        bool has_live = false;
        for (uint32_t word = 0; word < 32; ++word) {
            uint64_t bits = b->alloc_bits[word];
            while (bits) {
                const uint32_t bit = ctz64(bits);
                bits &= bits - 1;
                const uint32_t off = ((word << 6) + bit) * static_cast<uint32_t>(kObjectAlign);
                auto *obj = reinterpret_cast<GCObject *>(reinterpret_cast<uint8_t *>(b) + off);

                if (obj->tt == T_FORWARD) {
                    // 已复制到别处（头是指针类型转发条目）：本块内是死内存，payload 所有权已转移。
                    // 它的 size 已在 evacuate/resurrect 时经 note_forwarded 扣账，这里只清分配位。
                    block_clear_alloc_bit(b, off);
                    continue;
                }

                if (hb_color(obj) != OBJ_BLACK) {
                    // 真死对象：仅在有外置载荷、内部指针侧表（如 Str）或 uid 侧表登记时调用 free_payload。
                    const TypeDescriptor &td = types[obj->tt < kTypeCount ? obj->tt : 0];
                    if (td.free_payload && ((td.flags & (kTypeHasPayload | kTypeHasInteriorPointers)) ||
                                            (obj->flags & OBJ_FLAG_HAS_UID))) {
                        td.free_payload(heap, obj);
                    }
                    block_clear_alloc_bit(b, off);
                    if (used_bytes_ >= obj->size)
                        used_bytes_ -= obj->size;
                    if (object_count_)
                        --object_count_;
                    freed_bytes_ += obj->size;
                    continue;
                }

                // pinned 原地存活（或 OOM 回退保留）。pin 只对本轮有效。
                has_live = true;
                live_bytes_ += obj->size;
                // 重新标存活对象的 Line 为 LIVE：no_move minor 不再在 pin_all_cb 预标全部对象，
                // 死对象的 Line 必须保持 FREE 以供 block_has_free_line 识别可复用洞（审计-16 H3）。
                const uint32_t first_line = off / static_cast<uint32_t>(kLineBytes);
                const size_t end = static_cast<size_t>(off) + obj->size;
                if (end > 0) {
                    uint32_t last_line = static_cast<uint32_t>((end - 1u) / kLineBytes);
                    if (last_line >= kLinesPerBlock)
                        last_line = static_cast<uint32_t>(kLinesPerBlock - 1);
                    for (uint32_t l = first_line; l <= last_line; ++l)
                        b->line_mark[l] = kLineLive;
                }
                obj->marked &= static_cast<uint16_t>(
                    ~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_REMEMBERED | OBJ_EPOCH_MASK));
                obj->marked |= heap.current_white();
                // 每存活一轮年龄 +1 级（封顶 3）：Heap::evacuate 按 promote_after_minors 读取。
                {
                    const uint16_t age = hb_age(obj);
                    if (age < (3u << OBJ_AGE_SHIFT))
                        hb_set_age(obj, static_cast<uint16_t>(age + (1u << OBJ_AGE_SHIFT)));
                }
                // 仍留在 Immix 的对象不能标成 AGE_OLD；下一轮若解除 pin 再晋升。
            }
        }

        {
            const uint32_t old = b->flags;
            b->flags &= ~kBlockCollect;
            update_block_class(b, old);
        }
        if (!has_live) {
            block_reset_free(b);
            push_free(b);
        } else {
            b->cursor = 0;
            b->limit = 0;
            b->search_line = static_cast<uint32_t>(kFirstUsableLine);
            if (block_has_free_line(b)) {
                push_recyclable(b);
            } else {
                const uint32_t old = b->flags;
                b->flags = kBlockFull;
                update_block_class(b, old);
                b->list_next = nullptr;
            }
        }
    }
    arena_.reclaim_empty_chunks(all_head_, free_head_, block_count_, blocks_free_);
}

void ImmixSpace::finish_collection() {
    current_ = nullptr;
    overflow_ = nullptr;
    evac_current_ = nullptr;
    evac_free_head_ = nullptr;
    collecting_ = false;
#ifdef PYLUA_APICHECK
    ImmixBlock *prev_b = nullptr;
#endif
    for (ImmixBlock *b = all_head_, *next_b = nullptr; b; b = next_b) {
#ifdef PYLUA_APICHECK
        if (!addr_is_aligned(b, kBlockBytes) || !arena_.owns(b)) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: invalid ImmixBlock pointer in finish_collection: b=%p prev=%p\n",
                         (const void *)b, (const void *)prev_b);
            std::abort();
        }
        next_b = b->all_next;
        if (b->reserved != kBlockMagic) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: corrupt ImmixBlock in finish_collection: b=%p prev=%p reserved=0x%x flags=0x%x next=%p\n",
                         (const void *)b, (const void *)prev_b, b->reserved, b->flags, (const void *)next_b);
            std::abort();
        }
        if (next_b && (!addr_is_aligned(next_b, kBlockBytes) || !arena_.owns(next_b))) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: corrupt all_next in finish_collection: b=%p prev=%p reserved=0x%x flags=0x%x next=%p\n",
                         (const void *)b, (const void *)prev_b, b->reserved, b->flags, (const void *)next_b);
            std::abort();
        }
        prev_b = b;
#else
        next_b = b->all_next;
#endif
        const uint32_t old = b->flags;
        b->flags &= ~kBlockCollect;
        update_block_class(b, old);
    }
}

void ImmixSpace::clear_marks(uint8_t white) noexcept {
    for (ImmixBlock *b = all_head_; b; b = b->all_next) {
        if (b->flags & kBlockFree)
            continue;
        for (uint32_t word = 0; word < 32; ++word) {
            uint64_t bits = b->alloc_bits[word];
            while (bits) {
                const uint32_t bit = ctz64(bits);
                bits &= bits - 1;
                const uint32_t off = ((word << 6) + bit) * static_cast<uint32_t>(kObjectAlign);
                auto *obj = reinterpret_cast<GCObject *>(reinterpret_cast<uint8_t *>(b) + off);
                obj->marked &= static_cast<uint16_t>(
                    ~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_REMEMBERED | OBJ_EPOCH_MASK));
                obj->marked |= white;
            }
        }
    }
}

void ImmixSpace::for_each_collect_object(ObjectFn fn, void *ctx) const {
    if (!fn)
        return;
    for (ImmixBlock *b = all_head_; b; b = b->all_next) {
        if ((b->flags & kBlockCollect) == 0)
            continue;
        if (b->flags & (kBlockEvac | kBlockFree))
            continue;
        for (uint32_t word = 0; word < 32; ++word) {
            uint64_t bits = b->alloc_bits[word];
            while (bits) {
                const uint32_t bit = ctz64(bits);
                bits &= bits - 1;
                const uint32_t off = ((word << 6) + bit) * static_cast<uint32_t>(kObjectAlign);
                fn(ctx, reinterpret_cast<GCObject *>(reinterpret_cast<uint8_t *>(b) + off));
            }
        }
    }
}

void ImmixSpace::for_each_object(ObjectFn fn, void *ctx) const {
    if (!fn)
        return;
    for (ImmixBlock *b = all_head_; b; b = b->all_next) {
        if (b->flags & kBlockFree)
            continue;
        for (uint32_t word = 0; word < 32; ++word) {
            uint64_t bits = b->alloc_bits[word];
            while (bits) {
                const uint32_t bit = ctz64(bits);
                bits &= bits - 1;
                const uint32_t off = ((word << 6) + bit) * static_cast<uint32_t>(kObjectAlign);
                fn(ctx, reinterpret_cast<GCObject *>(reinterpret_cast<uint8_t *>(b) + off));
            }
        }
    }
}

ImmixSpace::Stats ImmixSpace::stats() const {
    Stats s;
    s.used_bytes = used_bytes_;
    s.live_bytes = live_bytes_;
    s.capacity_bytes = static_cast<size_t>(block_count_) * kBlockBytes;
    s.blocks_total = block_count_;
    s.blocks_free = blocks_free_;
    s.blocks_recyclable = blocks_recyclable_;
    s.blocks_full = blocks_full_;
    s.pinned_objects = pinned_objects_;
    s.objects = object_count_;
    return s;
}

} // namespace pyl::mm

#include "old_space.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "gc.h"

namespace pyl::mm {

namespace {
constexpr uint32_t kClassSizes[kOldNumClasses] = {
    16,  32,  48,  64,  80,  96,  112, 128, 144, 160,  176,  192,  208,  224,
    240, 256, 320, 384, 448, 512, 640, 768, 896, 1024, 1536, 2048, 3072, 4096,
};
static_assert(kClassSizes[kOldNumClasses - 1] == kOldMaxClassBytes,
              "class table endpoint must match kOldMaxClassBytes");
static_assert(kOldPageBytes % kOldMaxClassBytes == 0, "page must hold max class");
static_assert(kClassSizes[0] >= sizeof(GCObject) + sizeof(uint32_t), "最小槽位须容得下空闲链指针");

// 小页空闲链的链指针存放处：槽内偏移 sizeof(GCObject) 的 4B（负载首字；最小槽位 16B 恒容得下）。
// 不能放槽首 4B：自 v11（8 字节头）起那里是 tt/flags/marked——槽位一旦回收，残留引用读到的头
// 就是链下标的字节（OLD 位被清、tt 变垃圾），minor 会把已释放槽当年轻对象压灰并按垃圾 tt 遍历
// （2026-12-22 缩头后 400_numovf_th 偶发崩在 gc_trav_coroutine 即此）。头保持完整时残留读取与
// 缩头前（链指针占 next 低半截、头字段不动）同形：minor 判 OLD 直接返回。同理，对已释放槽的
// marked 位写（filter_remembered 清 REMEMBERED 等）也不会再破坏链指针。
inline uint32_t *old_free_link(unsigned char *slot) noexcept {
    return reinterpret_cast<uint32_t *>(slot + sizeof(GCObject));
}
} // namespace

uint32_t OldSpace::class_bytes(uint32_t cid) noexcept { return cid < kOldNumClasses ? kClassSizes[cid] : 0; }

uint32_t OldSpace::class_for_size(size_t size) noexcept {
    if (size <= 256)
        return (uint32_t)(size / 16u) - 1u;
    for (uint32_t i = 16; i < kOldNumClasses; ++i)
        if (size <= kClassSizes[i])
            return i;
    return kOldNumClasses;
}

// ===========================================================================
// 页表（16 KiB 桶 hash，开放寻址 + 墓碑）
// ===========================================================================
namespace {
inline size_t old_map_hash(uintptr_t key, size_t mask) noexcept {
    return (size_t)((key * 11400714819323198485ull) & mask);
}
} // namespace

OldSpace::OldPage *OldSpace::map_find_for_addr(const void *p) const noexcept {
    if (page_map_.empty() || !p)
        return nullptr;
    const uintptr_t bucket = reinterpret_cast<uintptr_t>(p) >> kOldPageShift;
    const uintptr_t key = bucket + 1;
    const size_t mask = page_map_.size() - 1;
    const uint8_t *cp = static_cast<const uint8_t *>(p);
    size_t i = old_map_hash(key, mask);
    for (size_t probe = 0; probe < page_map_.size(); ++probe) {
        const PageMapEntry &e = page_map_[i];
        if (e.key == 0)
            return nullptr;
        if (e.key == key && e.page) {
            if (cp >= e.page->base && cp < e.page->base + e.page->capacity)
                return e.page;
        }
        i = (i + 1) & mask;
    }
    return nullptr;
}

bool OldSpace::map_grow(size_t ncap) {
    if (ncap < 64)
        ncap = 64;
    // 保持 2 的幂
    size_t cap = 64;
    while (cap < ncap)
        cap <<= 1;
    std::vector<PageMapEntry> ne;
    try {
        ne.assign(cap, PageMapEntry{0, nullptr});
    } catch (...) {
        return false;
    }
    const size_t mask = cap - 1;
    size_t used = 0;
    for (const PageMapEntry &e : page_map_) {
        if (e.key == 0 || e.key == kMapTomb)
            continue;
        size_t i = old_map_hash(e.key, mask);
        while (ne[i].key != 0)
            i = (i + 1) & mask;
        ne[i] = e;
        ++used;
    }
    page_map_.swap(ne);
    page_map_used_ = used;
    page_map_tomb_ = 0;
    return true;
}

bool OldSpace::map_ensure_room() {
    if (page_map_.empty())
        return map_grow(256);
    const size_t cap = page_map_.size();
    if ((page_map_used_ + page_map_tomb_ + 1) * 10 < cap * 7)
        return true;
    // 墓碑主导：同容量重哈希整理；否则倍增
    return map_grow(page_map_used_ * 10 < cap * 4 ? cap : cap * 2);
}

bool OldSpace::map_insert(uintptr_t key, OldPage *page) {
    if (!map_ensure_room())
        return false;
    const size_t mask = page_map_.size() - 1;
    size_t i = old_map_hash(key, mask);
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        PageMapEntry &e = page_map_[i];
        if (e.key == 0) {
            size_t slot = first_tomb != SIZE_MAX ? first_tomb : i;
            if (first_tomb != SIZE_MAX)
                page_map_tomb_--;
            page_map_[slot].key = key;
            page_map_[slot].page = page;
            page_map_used_++;
            return true;
        }
        if (e.key == key && e.page == page)
            return true;
        if (e.key == kMapTomb && first_tomb == SIZE_MAX)
            first_tomb = i;
        i = (i + 1) & mask;
    }
}

void OldSpace::map_erase_page(uintptr_t key, OldPage *page) noexcept {
    if (page_map_.empty())
        return;
    const size_t mask = page_map_.size() - 1;
    size_t i = old_map_hash(key, mask);
    for (size_t probe = 0; probe < page_map_.size(); ++probe) {
        PageMapEntry &e = page_map_[i];
        if (e.key == 0)
            return;
        if (e.key == key && e.page == page) {
            e.key = kMapTomb;
            e.page = nullptr;
            page_map_used_--;
            page_map_tomb_++;
        }
        i = (i + 1) & mask;
    }
}

void OldSpace::map_clear() noexcept {
    page_map_.clear();
    page_map_used_ = 0;
    page_map_tomb_ = 0;
}

void OldSpace::erase_page_map(OldPage *pg) noexcept {
    // 按页上的 mapped 标志擦除：原始块页不受 track_page_map_ 约束（建页必入表，页空即擦）。
    if (!pg || !pg->mapped || page_map_.empty())
        return;
    for (uintptr_t k = pg->first_bucket; k <= pg->last_bucket; ++k) {
        map_erase_page(k, pg);
        if (k == ~uintptr_t(0))
            break;
    }
    pg->mapped = 0;
}

bool OldSpace::prepare_conservative_index() noexcept {
    if (track_page_map_)
        return true;
    size_t need_entries = page_map_used_;
    for (OldPage *pg : pages_) {
        if (!pg || pg->pending_free || pg->mapped || pg->is_raw ||
            (pg->class_id != kOldLargeClass && pg->live_count == 0 && !pg->in_free_list))
            continue;
        need_entries += (size_t)(pg->last_bucket - pg->first_bucket) + 1u;
    }
    size_t cap = page_map_.empty() ? 256u : page_map_.size();
    while ((need_entries + 1u) * 10u >= cap * 7u) {
        if (cap > SIZE_MAX / 2u)
            return false;
        cap *= 2u;
    }
    if ((page_map_.empty() || cap > page_map_.size() || page_map_tomb_ > 0) && !map_grow(cap))
        return false;
    for (OldPage *pg : pages_) {
        if (!pg || pg->pending_free || pg->mapped || pg->is_raw ||
            (pg->class_id != kOldLargeClass && pg->live_count == 0 && !pg->in_free_list))
            continue;
        for (uintptr_t k = pg->first_bucket; k <= pg->last_bucket; ++k) {
            if (!map_insert(k, pg)) {
                for (uintptr_t rk = pg->first_bucket; rk < k; ++rk)
                    map_erase_page(rk, pg);
                return false;
            }
            if (k == ~uintptr_t(0))
                break;
        }
        pg->mapped = 1;
    }
    track_page_map_ = true;
    return true;
}

// ===========================================================================
// 空闲链（对象页与原始块页各有一套每 class 页链；页内 in_free_list 标志对两者含义相同）
// ===========================================================================
void OldSpace::push_page(OldPage **head, OldPage *pg) noexcept {
    pg->next_free = *head;
    *head = pg;
    pg->in_free_list = 1;
}

void OldSpace::remove_page(OldPage **head, OldPage *pg) noexcept {
    OldPage **pp = head;
    while (*pp) {
        if (*pp == pg) {
            *pp = pg->next_free;
            break;
        }
        pp = &(*pp)->next_free;
    }
    pg->next_free = nullptr;
    pg->in_free_list = 0;
}

void OldSpace::link_free_list(OldPage *pg) {
    if (!pg || pg->class_id >= kOldNumClasses || pg->in_free_list)
        return;
    push_page(&class_free_head_[pg->class_id], pg);
}

void OldSpace::unlink_free_list(OldPage *pg) {
    if (!pg || !pg->in_free_list || pg->class_id >= kOldNumClasses)
        return;
    remove_page(&class_free_head_[pg->class_id], pg);
}

void OldSpace::link_raw_list(OldPage *pg) {
    if (!pg || pg->class_id >= kOldNumClasses || pg->in_free_list)
        return;
    push_page(&raw_free_head_[pg->class_id], pg);
}

void OldSpace::unlink_raw_list(OldPage *pg) {
    if (!pg || !pg->in_free_list || pg->class_id >= kOldNumClasses)
        return;
    remove_page(&raw_free_head_[pg->class_id], pg);
}

// ===========================================================================
// 页分配
// ===========================================================================
OldSpace::OldPage *OldSpace::alloc_small_page(uint32_t cid, bool is_raw) {
    if (!alloc_ || !alloc_->valid())
        return nullptr;
    // 原始块页建页必入页表（free_block 靠它定位）；对象页随 track_page_map_。
    const bool need_map = track_page_map_ || is_raw;
    if (free_page_head_) {
        OldPage *pg = free_page_head_;
        free_page_head_ = pg->next_free;
        if (need_map && !map_insert(pg->first_bucket, pg)) {
            // 页表扩容失败：页原样放回空页链
            pg->next_free = free_page_head_;
            free_page_head_ = pg;
            return nullptr;
        }
        if (need_map)
            pg->mapped = 1;
        pg->next_free = nullptr;
        pg->obj_size = kClassSizes[cid];
        pg->obj_count = pg->capacity / pg->obj_size;
        pg->alloc_cursor = 0;
        pg->free_head = static_cast<uint32_t>(kFreeNone);
        pg->live_count = 0;
        pg->class_id = static_cast<uint16_t>(cid);
        pg->in_sweep = 0;
        pg->in_free_list = 0;
        pg->pending_free = 0;
        pg->is_raw = is_raw ? 1 : 0;
        return pg;
    }
    // 找到仍有未切出页或已回收的空 Arena 槽
    uint32_t empty_slot = UINT32_MAX;
    while (true) {
        if (cur_arena_ < arenas_.size()) {
            if (arenas_[cur_arena_].raw == nullptr) {
                empty_slot = cur_arena_;
                break;
            }
            if (arenas_[cur_arena_].pages_used < kOldArenaPages)
                break;
        }
        if (cur_arena_ + 1 < arenas_.size()) {
            cur_arena_++;
            continue;
        }
        for (uint32_t i = 0; i < arenas_.size(); ++i) {
            if (arenas_[i].raw == nullptr || arenas_[i].pages_used < kOldArenaPages) {
                cur_arena_ = i;
                break;
            }
        }
        if (cur_arena_ < arenas_.size() && arenas_[cur_arena_].raw == nullptr) {
            empty_slot = cur_arena_;
            break;
        }
        if (cur_arena_ < arenas_.size() && arenas_[cur_arena_].pages_used < kOldArenaPages)
            break;
        // 新 Arena：raw = arena_bytes + page_bytes（手动对齐到 kOldPageBytes）
        void *raw = alloc_->alloc(kOldArenaBytes + kOldPageBytes);
        if (!raw)
            return nullptr;
        const uintptr_t rb = reinterpret_cast<uintptr_t>(raw);
        const uintptr_t ab = (rb + kOldPageBytes - 1u) & ~(uintptr_t(kOldPageBytes) - 1u);
        OldArena a{static_cast<uint8_t *>(raw), reinterpret_cast<uint8_t *>(ab), 0};
        try {
            arenas_.push_back(a);
        } catch (...) {
            alloc_->free(raw, kOldArenaBytes + kOldPageBytes);
            return nullptr;
        }
        cur_arena_ = static_cast<uint32_t>(arenas_.size() - 1);
        break;
    }
    if (empty_slot != UINT32_MAX) {
        void *raw = alloc_->alloc(kOldArenaBytes + kOldPageBytes);
        if (!raw)
            return nullptr;
        const uintptr_t rb = reinterpret_cast<uintptr_t>(raw);
        const uintptr_t ab = (rb + kOldPageBytes - 1u) & ~(uintptr_t(kOldPageBytes) - 1u);
        arenas_[empty_slot] = {static_cast<uint8_t *>(raw), reinterpret_cast<uint8_t *>(ab), 0};
    }
    OldArena &ar = arenas_[cur_arena_];
    const uint32_t pi = ar.pages_used++;
    uint8_t *base = ar.base + static_cast<size_t>(pi) * kOldPageBytes;

    OldPage *pg = static_cast<OldPage *>(alloc_->alloc(sizeof(OldPage)));
    if (!pg) {
        ar.pages_used--;
        return nullptr;
    }
    std::memset(pg, 0, sizeof(OldPage));
    pg->base = base;
    pg->raw = nullptr;
    pg->raw_bytes = 0;
    pg->capacity = static_cast<uint32_t>(kOldPageBytes);
    pg->obj_size = kClassSizes[cid];
    pg->obj_count = pg->capacity / pg->obj_size;
    pg->alloc_cursor = 0;
    pg->free_head = static_cast<uint32_t>(kFreeNone);
    pg->live_count = 0;
    pg->class_id = static_cast<uint16_t>(cid);
    pg->in_sweep = 0;
    pg->in_free_list = 0;
    pg->pending_free = 0;
    pg->arena_idx = cur_arena_;
    pg->arena_page = pi;
    pg->next_free = nullptr;
    const uintptr_t b = reinterpret_cast<uintptr_t>(base) >> kOldPageShift;
    pg->first_bucket = b + 1;
    pg->last_bucket = b + 1; // 页 16 KiB 对齐，恰占一个桶

    pg->is_raw = is_raw ? 1 : 0;
    if (need_map && !map_insert(pg->first_bucket, pg)) {
        alloc_->free(pg, sizeof(OldPage));
        pg = nullptr;
        ar.pages_used--;
        return nullptr;
    }
    pg->mapped = need_map ? 1 : 0;
    try {
        pages_.push_back(pg);
    } catch (...) {
        if (need_map)
            map_erase_page(pg->first_bucket, pg);
        alloc_->free(pg, sizeof(OldPage));
        pg = nullptr;
        ar.pages_used--;
        return nullptr;
    }
    return pg;
}

void OldSpace::free_large_page(OldPage *pg) noexcept {
    if (!pg)
        return;
    if (pg->mapped)
        erase_page_map(pg);
    if (pg->raw)
        alloc_->free(pg->raw, pg->raw_bytes);
    alloc_->free(pg, sizeof(OldPage));
}

void OldSpace::note_gc_cycle() noexcept {
    if (++gc_epoch_ == 0) { // 回绕：重置所有空闲页 epoch，避免误判为很旧
        gc_epoch_ = 1;
        for (OldPage *pg : large_free_pages_)
            pg->free_epoch = 0;
    }
    if (large_free_pages_.empty())
        return;
    size_t w = 0;
    for (size_t i = 0; i < large_free_pages_.size(); ++i) {
        OldPage *pg = large_free_pages_[i];
        if (!pg)
            continue;
        if ((uint32_t)(gc_epoch_ - pg->free_epoch) > 2u) { // 超过两轮 GC 未复用：真正释放
            large_free_bytes_ -= pg->raw_bytes;
            free_large_page(pg);
        } else {
            large_free_pages_[w++] = pg;
        }
    }
    large_free_pages_.resize(w);
}

void OldSpace::evict_large_free_one() noexcept {
    if (large_free_pages_.empty())
        return;
    OldPage *pg = large_free_pages_.front();
    large_free_pages_.erase(large_free_pages_.begin());
    large_free_bytes_ -= pg->raw_bytes;
    free_large_page(pg);
}

OldSpace::OldPage *OldSpace::alloc_large_page(size_t size) {
    if (!alloc_ || !alloc_->valid())
        return nullptr;
    if (size > 0xFFFFFFFFu - kObjectAlign)
        return nullptr;
    const size_t raw_need = size + kObjectAlign;
    // 复用死大对象页：页元数据/raw/页表项保留，免 malloc+memset+map_insert+缺页。
    // direct_alloc_（自定义分配器/故障注入/OOM 门禁）必须每次分配都经 alloc_fn，禁用复用池。
    for (size_t i = direct_alloc_ ? 0 : large_free_pages_.size(); i-- > 0;) {
        OldPage *pg = large_free_pages_[i];
        if (pg->raw_bytes < raw_need)
            continue;
        if (pg->raw_bytes > raw_need * 2u + 4096u)
            continue; // 过大页不用于小对象，避免池碎片化
        if (track_page_map_ && !pg->mapped) {
            uintptr_t inserted_last = pg->first_bucket - 1;
            bool ok = true;
            for (uintptr_t k = pg->first_bucket; k <= pg->last_bucket; ++k) {
                if (!map_insert(k, pg)) {
                    ok = false;
                    break;
                }
                inserted_last = k;
                if (k == ~uintptr_t(0))
                    break;
            }
            if (!ok) {
                if (inserted_last >= pg->first_bucket) {
                    for (uintptr_t k = pg->first_bucket;; ++k) {
                        map_erase_page(k, pg);
                        if (k == inserted_last || k == ~uintptr_t(0))
                            break;
                    }
                }
                continue;
            }
            pg->mapped = 1;
        }
        large_free_pages_.erase(large_free_pages_.begin() + (ptrdiff_t)i);
        large_free_bytes_ -= pg->raw_bytes;
        pg->capacity = (uint32_t)size;
        pg->obj_size = (uint32_t)size;
        pg->obj_count = 1;
        pg->alloc_cursor = 1;
        pg->free_head = static_cast<uint32_t>(kFreeNone);
        pg->live_count = 1;
        pg->class_id = kOldLargeClass;
        pg->in_sweep = 0;
        pg->in_free_list = 0;
        pg->pending_free = 0;
        pg->is_raw = 0;
        pg->young_large = 0;
        std::memset(pg->live_bits, 0, sizeof(pg->live_bits));
        pg->live_bits[0] = 1;
        try {
            pages_.push_back(pg);
        } catch (...) {
            free_large_page(pg);
            return nullptr;
        }
        return pg;
    }
    const size_t raw_bytes = size + kObjectAlign;
    void *raw = alloc_->alloc(raw_bytes);
    if (!raw)
        return nullptr;
    uint8_t *base = reinterpret_cast<uint8_t *>((reinterpret_cast<uintptr_t>(raw) + kObjectAlign - 1u) &
                                                ~(uintptr_t(kObjectAlign) - 1u));

    OldPage *pg = static_cast<OldPage *>(alloc_->alloc(sizeof(OldPage)));
    if (!pg) {
        alloc_->free(raw, raw_bytes);
        return nullptr;
    }
    std::memset(pg, 0, sizeof(OldPage));
    pg->base = base;
    pg->raw = static_cast<uint8_t *>(raw);
    pg->raw_bytes = static_cast<uint32_t>(raw_bytes);
    pg->capacity = static_cast<uint32_t>(size);
    pg->obj_size = static_cast<uint32_t>(size);
    pg->obj_count = 1;
    pg->alloc_cursor = 1;
    pg->free_head = static_cast<uint32_t>(kFreeNone);
    pg->live_count = 0;
    pg->class_id = kOldLargeClass;
    pg->in_sweep = 0;
    pg->in_free_list = 0;
    pg->pending_free = 0;
    const uintptr_t b0 = reinterpret_cast<uintptr_t>(base) >> kOldPageShift;
    const uintptr_t b1 = reinterpret_cast<uintptr_t>(base + size - 1) >> kOldPageShift;
    pg->first_bucket = b0 + 1;
    pg->last_bucket = b1 + 1;

    if (track_page_map_) {
        uintptr_t inserted_last = pg->first_bucket - 1;
        bool ok = true;
        for (uintptr_t k = pg->first_bucket; k <= pg->last_bucket; ++k) {
            if (!map_insert(k, pg)) {
                ok = false;
                break;
            }
            inserted_last = k;
        }
        if (!ok) {
            for (uintptr_t k = pg->first_bucket; k <= inserted_last; ++k)
                map_erase_page(k, pg);
            alloc_->free(raw, raw_bytes);
            alloc_->free(pg, sizeof(OldPage));
            pg = nullptr;
            return nullptr;
        }
        pg->mapped = 1;
    }
    try {
        pages_.push_back(pg);
    } catch (...) {
        if (track_page_map_) {
            for (uintptr_t k = pg->first_bucket; k <= pg->last_bucket; ++k)
                map_erase_page(k, pg);
        }
        alloc_->free(raw, raw_bytes);
        alloc_->free(pg, sizeof(OldPage));
        pg = nullptr;
        return nullptr;
    }
    return pg;
}

bool OldSpace::mark_large_young(GCObject *obj, bool young) noexcept {
    if (!obj)
        return false;
    OldPage *pg = nullptr;
    if (track_page_map_)
        pg = map_find_for_addr(obj);
    if (!pg) {
        for (OldPage *p : pages_) {
            if (p && p->class_id == kOldLargeClass && p->base == reinterpret_cast<uint8_t *>(obj)) {
                pg = p;
                break;
            }
        }
    }
    if (!pg || pg->class_id != kOldLargeClass || pg->base != reinterpret_cast<uint8_t *>(obj))
        return false;
    pg->young_large = young ? 1 : 0;
    return true;
}

bool OldSpace::can_release_large_object(const GCObject *obj) const noexcept {
    if (!obj)
        return false;
    OldPage *pg = nullptr;
    if (track_page_map_)
        pg = map_find_for_addr(obj);
    if (!pg) {
        for (OldPage *p : pages_) {
            if (p && p->class_id == kOldLargeClass && p->base == reinterpret_cast<const uint8_t *>(obj)) {
                pg = p;
                break;
            }
        }
    }
    return pg && pg->class_id == kOldLargeClass && pg->base == reinterpret_cast<const uint8_t *>(obj) &&
           !pg->in_sweep && !pg->pending_free;
}

bool OldSpace::release_large_object(GCObject *obj) noexcept {
    if (!obj)
        return false;
    OldPage *pg = nullptr;
    if (track_page_map_)
        pg = map_find_for_addr(obj);
    if (!pg) {
        for (OldPage *p : pages_) {
            if (p && p->class_id == kOldLargeClass && p->base == reinterpret_cast<uint8_t *>(obj)) {
                pg = p;
                break;
            }
        }
    }
    if (!pg || pg->class_id != kOldLargeClass || pg->base != reinterpret_cast<uint8_t *>(obj) || pg->in_sweep ||
        pg->pending_free)
        return false;
    const uint32_t sz = pg->obj_size;
    erase_page_map(pg);
    for (size_t i = 0; i < pages_.size(); ++i) {
        if (pages_[i] == pg) {
            pages_[i] = pages_.back();
            pages_.pop_back();
            break;
        }
    }
    if (bytes_ >= sz)
        bytes_ -= sz;
    else
        bytes_ = 0;
    if (object_count_)
        --object_count_;
    freed_bytes_ += sz;
    pg->live_bits[0] = 0;
    pg->live_count = 0;
    pg->in_sweep = 0;
    pg->in_free_list = 0;
    pg->pending_free = 0;
    pg->is_raw = 0;
    pg->young_large = 0;
    if (!direct_alloc_ && pg->raw_bytes <= kLargeFreeMaxBytes) {
        while (!large_free_pages_.empty() &&
               (large_free_pages_.size() >= kLargeFreeMaxPages ||
                large_free_bytes_ + pg->raw_bytes > kLargeFreeMaxBytes))
            evict_large_free_one();
        try {
            pg->free_epoch = gc_epoch_;
            large_free_pages_.push_back(pg);
            large_free_bytes_ += pg->raw_bytes;
            return true;
        } catch (...) {
        }
    }
    free_large_page(pg);
    return true;
}

// ===========================================================================
// 分配 / 查询
// ===========================================================================
GCObject *OldSpace::allocate(TypeTag tt, size_t size, bool zero, bool young_large) {
    if (!alloc_ || !alloc_->valid())
        return nullptr;
    if (size < sizeof(GCObject))
        size = sizeof(GCObject);
    if (size > 0xFFFFFFFFu)
        return nullptr;
    size = align_up(size, kObjectAlign);
    // align_up 可能把 0xFFFFFFF1..0xFFFFFFFF 推到 2^32；截断为 0 会破坏 size/free 账目。
    if (size > 0xFFFFFFFFu)
        return nullptr;

    if (!direct_alloc_ && size <= kOldMaxClassBytes) {
        const uint32_t cid = class_for_size(size);
        if (cid >= kOldNumClasses)
            return nullptr;
        OldPage *pg = class_free_head_[cid];
        if (!pg) {
            pg = alloc_small_page(cid, false);
            if (!pg)
                return nullptr;
            link_free_list(pg);
        }
        uint32_t idx;
        if (pg->free_head != kFreeNone) {
            idx = pg->free_head;
            pg->free_head = *old_free_link(pg->base + static_cast<size_t>(idx) * pg->obj_size);
        } else {
            idx = pg->alloc_cursor++;
        }
        pg->live_bits[idx >> 6] |= (uint64_t(1) << (idx & 63));
        pg->live_count++;
        if (pg->free_head == kFreeNone && pg->alloc_cursor >= pg->obj_count && pg->in_free_list)
            unlink_free_list(pg);
        GCObject *obj = reinterpret_cast<GCObject *>(pg->base + static_cast<size_t>(idx) * pg->obj_size);
        if (zero)
            std::memset(obj, 0, size);
        else
            obj->flags = 0;
        obj->size = static_cast<uint32_t>(size);
        obj->tt = static_cast<uint8_t>(tt);
        obj->marked = static_cast<uint16_t>(OBJ_OLD | kAgeOld);
        bytes_ += size;
        ++object_count_;
        return obj;
    }

    OldPage *pg = alloc_large_page(size);
    if (!pg)
        return nullptr;
    pg->young_large = young_large ? 1 : 0;
    pg->live_bits[0] = 1;
    pg->live_count = 1;
    GCObject *obj = reinterpret_cast<GCObject *>(pg->base);
    if (zero)
        std::memset(obj, 0, size);
    else
        obj->flags = 0;
    obj->size = static_cast<uint32_t>(size);
    obj->tt = static_cast<uint8_t>(tt);
    obj->marked = static_cast<uint16_t>(OBJ_OLD | kAgeOld);
    bytes_ += size;
    ++object_count_;
    return obj;
}

// ===========================================================================
// 原始块（引擎 payload；非 GC 对象）
// ---------------------------------------------------------------------------
// 页内槽位与对象页同构（live 位图 + 游标 + 空闲链），区别只在：
//   · 空闲链指针放块首 4 B——裸块没有对象头可让（对象页的链指针在偏移 8，为的是保住头字段）；
//   · 不参与清扫/遍历/保守扫描：块归还是显式的（free_block），页空即转入通用空页链；
//   · 不计入 bytes_/object_count_（那是 GC 对象的账，决定回收触发），单列 raw_bytes_/raw_count_。
// ===========================================================================
uint32_t OldSpace::usable_bytes(size_t size) noexcept {
    if (size == 0 || size > kRawMaxBytes)
        return 0;
    if (size < kObjectAlign)
        size = kObjectAlign;
    // class_for_size 要求入参已按 kObjectAlign 对齐（与 allocate 一致）
    return kClassSizes[class_for_size(align_up(size, kObjectAlign))];
}

inline uint32_t *old_raw_link(unsigned char *blk) noexcept {
    return reinterpret_cast<uint32_t *>(blk);
}

void *OldSpace::alloc_block(size_t size) noexcept {
    if (!alloc_ || !alloc_->valid() || direct_alloc_)
        return nullptr;
    if (size < kObjectAlign)
        size = kObjectAlign;
    if (size > kRawMaxBytes)
        return nullptr;
    size = align_up(size, kObjectAlign); // class_for_size 只接受对齐后的尺寸
    const uint32_t cid = class_for_size(size);
    OldPage *pg = raw_free_head_[cid];
    if (!pg) {
        pg = alloc_small_page(cid, true);
        if (!pg)
            return nullptr;
        link_raw_list(pg);
    }
    unsigned char *base = pg->base;
    uint32_t idx;
    if (pg->free_head != kFreeNone) {
        idx = pg->free_head;
        pg->free_head = *old_raw_link(base + static_cast<size_t>(idx) * pg->obj_size);
    } else {
        idx = pg->alloc_cursor++;
    }
    pg->live_bits[idx >> 6] |= (uint64_t(1) << (idx & 63));
    pg->live_count++;
    if (pg->free_head == kFreeNone && pg->alloc_cursor >= pg->obj_count && pg->in_free_list)
        unlink_raw_list(pg);
    raw_bytes_ += pg->obj_size;
    ++raw_count_;
    return base + static_cast<size_t>(idx) * pg->obj_size;
}

bool OldSpace::free_block_in_page(OldPage *pg, void *p, size_t size) noexcept {
    unsigned char *base = pg->base;
    const size_t off = static_cast<size_t>(static_cast<uint8_t *>(p) - base);
    const uint32_t idx = static_cast<uint32_t>(off / pg->obj_size);
    const uint64_t bitmask = uint64_t(1) << (idx & 63);
#ifdef PYLUA_APICHECK
    const size_t csize = align_up(size < kObjectAlign ? kObjectAlign : size, kObjectAlign);
    if (size > kRawMaxBytes || pg->class_id != class_for_size(csize) || off != static_cast<size_t>(idx) * pg->obj_size ||
        !(pg->live_bits[idx >> 6] & bitmask)) {
        fprintf(stderr, "[pyl::mm] raw block free: 尺寸不符/重复释放/非块首地址 p=%p size=%zu\n", p, size);
        std::abort();
    }
#else
    (void)size;
#endif
    pg->live_bits[idx >> 6] &= ~bitmask;
    pg->live_count--;
    if (raw_count_)
        --raw_count_;
    raw_bytes_ = raw_bytes_ >= pg->obj_size ? raw_bytes_ - pg->obj_size : 0;
    *old_raw_link(static_cast<unsigned char *>(p)) = pg->free_head;
    pg->free_head = idx;
    if (pg->live_count == 0) {
        // 页空：离开原始块页链，游标/链头复位后进通用空页链（可被任意 class、对象页或原始块页复用）
        unlink_raw_list(pg);
        pg->is_raw = 0;
        pg->alloc_cursor = 0;
        pg->free_head = static_cast<uint32_t>(kFreeNone);
        pg->next_free = free_page_head_;
        free_page_head_ = pg;
        erase_page_map(pg);
    } else if (!pg->in_free_list) {
        link_raw_list(pg);
    }
    return true;
}

bool OldSpace::owns_block(const void *p) const noexcept {
    if (!p)
        return false;
    const OldPage *pg = map_find_for_addr(p);
    return pg && pg->is_raw;
}

bool OldSpace::free_block(void *p, size_t size) noexcept {
    if (!p)
        return false;
    OldPage *pg = map_find_for_addr(p);
    if (!pg || !pg->is_raw)
        return false; // 不是原始块（alloc_fn 块）：交给调用方按 alloc_fn 语义释放
    return free_block_in_page(pg, p, size);
}

bool OldSpace::free_block_any(void *p) noexcept {
    if (!p)
        return false;
    OldPage *pg = map_find_for_addr(p);
    if (!pg || !pg->is_raw)
        return false;
    return free_block_in_page(pg, p, pg->obj_size); // obj_size 即类的槽位字节数，class_for_size(obj_size) 回到同类
}

uint32_t OldSpace::raw_page_count() const noexcept {
    uint32_t n = 0;
    for (const OldPage *pg : pages_)
        if (pg && pg->is_raw && (pg->live_count != 0 || pg->in_free_list))
            n++;
    return n;
}

#ifdef PYLUA_APICHECK
// 每个仍挂块的原始块页：live_count == 位图计数；汇总 == raw_count_；
// 每类原始块页链上的页：is_raw、class 一致、尚有空槽。
void OldSpace::check_raw() const noexcept {
    uint64_t count = 0;
    for (const OldPage *pg : pages_) {
        if (!pg || !pg->is_raw || pg->live_count == 0)
            continue;
        uint32_t live = 0;
        for (uint32_t wi = 0; wi < kOldBitWords; ++wi) {
            uint64_t w = pg->live_bits[wi];
            while (w) {
                live++;
                w &= w - 1u;
            }
        }
        if (pg->class_id >= kOldNumClasses || !pg->mapped || live != pg->live_count) {
            fprintf(stderr, "[pyl::mm] raw page %p class=%u mapped=%u nlive=%u bits=%u\n", (const void *)pg,
                    (unsigned)pg->class_id, (unsigned)pg->mapped, (unsigned)pg->live_count, (unsigned)live);
            std::abort();
        }
        count += live;
    }
    if (count != raw_count_) {
        fprintf(stderr, "[pyl::mm] raw block 计数漂移: pages=%llu raw_count=%llu\n", (unsigned long long)count,
                (unsigned long long)raw_count_);
        std::abort();
    }
    for (uint32_t cid = 0; cid < kOldNumClasses; ++cid) {
        for (const OldPage *pg = raw_free_head_[cid]; pg; pg = pg->next_free) {
            if (!pg->is_raw || pg->class_id != cid || !pg->in_free_list || pg->live_count >= pg->obj_count) {
                fprintf(stderr, "[pyl::mm] raw page list %u 失序：page=%p class=%u nlive=%u/%u\n", (unsigned)cid,
                        (const void *)pg, (unsigned)pg->class_id, (unsigned)pg->live_count, (unsigned)pg->obj_count);
                std::abort();
            }
        }
    }
}
#endif

GCObject *OldSpace::object_start_for(const void *p) const noexcept {
#if defined(PYLUA_APICHECK)
    if (!track_page_map_ && !pages_.empty())
        std::abort();
#endif
    if (!p || page_map_.empty())
        return nullptr;
    OldPage *pg = map_find_for_addr(p);
    if (!pg || pg->is_raw)
        return nullptr;
    const uint8_t *cp = static_cast<const uint8_t *>(p);
    if (cp < pg->base || cp >= pg->base + pg->capacity)
        return nullptr;
    if (pg->class_id == kOldLargeClass) {
        return (pg->live_bits[0] & 1u) ? reinterpret_cast<GCObject *>(pg->base) : nullptr;
    }
    const size_t off = static_cast<size_t>(cp - pg->base);
    const uint32_t idx = static_cast<uint32_t>(off / pg->obj_size);
    if (idx >= pg->obj_count)
        return nullptr;
    if (!(pg->live_bits[idx >> 6] & (uint64_t(1) << (idx & 63))))
        return nullptr;
    return reinterpret_cast<GCObject *>(pg->base + static_cast<size_t>(idx) * pg->obj_size);
}

GCObject *OldSpace::young_large_object_for(const void *p) const noexcept {
    if (!p || page_map_.empty())
        return nullptr;
    OldPage *pg = map_find_for_addr(p);
    if (!pg || pg->is_raw || pg->class_id != kOldLargeClass || !pg->young_large)
        return nullptr;
    const uint8_t *cp = static_cast<const uint8_t *>(p);
    if (cp < pg->base || cp >= pg->base + pg->capacity)
        return nullptr;
    return (pg->live_bits[0] & 1u) ? reinterpret_cast<GCObject *>(pg->base) : nullptr;
}

bool OldSpace::contains(const void *p) const noexcept { return object_start_for(p) != nullptr; }

// ===========================================================================
// 销毁 / 遍历
// ===========================================================================
void OldSpace::for_each_object(ObjectFn fn, void *ctx) const {
    if (!fn)
        return;
    for_each([&](GCObject *obj) { fn(ctx, obj); });
}

void OldSpace::destroy(Heap &heap) {
    const TypeDescriptor *types = heap.type_table();
    for (OldPage *pg : pages_) {
        if (!pg || pg->is_raw) // 原始块页里没有 GC 对象；块由属主的 free_payload 归还
            continue;
        if (pg->class_id == kOldLargeClass) {
            if (pg->live_bits[0] & 1u) {
                GCObject *obj = reinterpret_cast<GCObject *>(pg->base);
                const TypeDescriptor &td = types[obj->tt < kTypeCount ? obj->tt : 0];
                if (td.free_payload &&
                    ((td.flags & (kTypeHasPayload | kTypeHasInteriorPointers)) || (obj->flags & OBJ_FLAG_HAS_UID))) {
                    td.free_payload(heap, obj);
                }
            }
            continue;
        }
        for (uint32_t wi = 0; wi < kOldBitWords; ++wi) {
            uint64_t w = pg->live_bits[wi];
            while (w) {
                const uint32_t b = old_ctz64(w);
                const uint32_t idx = wi * 64u + b;
                if (idx < pg->obj_count) {
                    GCObject *obj = reinterpret_cast<GCObject *>(pg->base + static_cast<size_t>(idx) * pg->obj_size);
                    const TypeDescriptor &td = types[obj->tt < kTypeCount ? obj->tt : 0];
                    if (td.free_payload && ((td.flags & (kTypeHasPayload | kTypeHasInteriorPointers)) ||
                                            (obj->flags & OBJ_FLAG_HAS_UID))) {
                        td.free_payload(heap, obj);
                    }
                }
                w &= w - 1u;
            }
        }
    }
    for (OldPage *pg : pages_) {
        if (!pg)
            continue;
        if (pg->class_id == kOldLargeClass && pg->raw)
            alloc_->free(pg->raw, pg->raw_bytes);
        alloc_->free(pg, sizeof(OldPage));
    }
    for (OldPage *pg : large_free_pages_) {
        if (!pg)
            continue;
        if (pg->raw)
            alloc_->free(pg->raw, pg->raw_bytes);
        alloc_->free(pg, sizeof(OldPage));
    }
    large_free_pages_.clear();
    large_free_bytes_ = 0;
    for (const OldArena &a : arenas_) {
        if (a.raw)
            alloc_->free(a.raw, kOldArenaBytes + kOldPageBytes);
    }
    for (uint32_t i = 0; i < kOldNumClasses; ++i) {
        class_free_head_[i] = nullptr;
        raw_free_head_[i] = nullptr;
    }
    free_page_head_ = nullptr;
    arenas_.clear();
    pages_.clear();
    sweep_pages_.clear();
    map_clear();
    bytes_ = 0;
    object_count_ = 0;
    freed_bytes_ = 0;
    raw_count_ = 0;
    raw_bytes_ = 0;
    cur_arena_ = 0;
    sweep_page_idx_ = 0;
    sweep_slot_ = 0;
    sweeping_ = false;
}

// ===========================================================================
// 标记-清扫 / 增量清扫
// ===========================================================================
void OldSpace::begin_sweep() {
    sweep_pages_.clear();
    sweep_pages_.reserve(pages_.size());
    for (uint32_t i = 0; i < kOldNumClasses; ++i)
        class_free_head_[i] = nullptr;
    // 保留原本已完全空闲的页在 free_page_head_，清扫窗口内可立即复用（避免被迫开新页/新 Arena）。
    // 原始块页必须最先跳过：下面的 in_free_list/next_free 改写会拆掉原始块页链，sweep 也会把裸块当对象读头。
    for (OldPage *pg : pages_) {
        if (!pg || pg->is_raw || pg->young_large)
            continue;
        if (pg->class_id != kOldLargeClass && pg->live_count == 0 && !pg->in_free_list) {
            pg->in_sweep = 0;
            continue;
        }
        pg->in_sweep = 1;
        pg->in_free_list = 0;
        pg->next_free = nullptr;
        sweep_pages_.push_back(pg);
    }
    sweeping_ = true;
    sweep_relinked_ = false;
    sweep_page_idx_ = 0;
    sweep_slot_ = 0;
}

bool OldSpace::sweep_step(Heap &heap, size_t budget_bytes) {
    if (!sweeping_)
        return false;
    const TypeDescriptor *types = heap.type_table();
    size_t scanned = 0;
    while (sweep_page_idx_ < sweep_pages_.size()) {
        OldPage *pg = sweep_pages_[sweep_page_idx_];
        if (!pg || pg->pending_free) {
            sweep_page_idx_++;
            sweep_slot_ = 0;
            continue;
        }
        if (pg->class_id == kOldLargeClass) {
            // young-large 页归 minor 管理（Heap::sweep_large_young）：major 清扫不得判死或改写其标记。
            if (pg->young_large) {
                pg->in_sweep = 0;
                sweep_page_idx_++;
                sweep_slot_ = 0;
                continue;
            }
            if (sweep_slot_ == 0 && (pg->live_bits[0] & 1u)) {
                GCObject *obj = reinterpret_cast<GCObject *>(pg->base);
                const size_t osz = obj->size;
                if (budget_bytes != 0 && scanned >= budget_bytes && scanned != 0)
                    return true;
                scanned += osz;
                if (!heap.is_marked_major(obj)) {
                    pg->live_bits[0] &= ~uint64_t(1);
                    pg->live_count = 0;
                    bytes_ = (bytes_ >= osz) ? bytes_ - osz : 0;
                    if (object_count_)
                        --object_count_;
                    freed_bytes_ += osz;
                    heap.note_old_object_freed(obj);
                    const TypeDescriptor &td = types[obj->tt < kTypeCount ? obj->tt : 0];
                    if (td.free_payload && ((td.flags & (kTypeHasPayload | kTypeHasInteriorPointers)) ||
                                            (obj->flags & OBJ_FLAG_HAS_UID))) {
                        td.free_payload(heap, obj);
                    }
                    pg->pending_free = 1; // raw 释放延迟到 finish_sweep
                } else {
                    obj->marked = static_cast<uint16_t>(
                        (obj->marked & static_cast<uint16_t>(
                                           ~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_EPOCH_MASK | OBJ_OLD))) |
                        heap.current_white() | OBJ_OLD | OBJ_AGE_OLD);
                }
            }
            pg->in_sweep = 0;
            sweep_page_idx_++;
            sweep_slot_ = 0;
            continue;
        }
        bool page_done = false;
        while (sweep_slot_ < pg->obj_count) {
            uint32_t word = sweep_slot_ >> 6;
            uint64_t mask = pg->live_bits[word] & (~uint64_t(0) << (sweep_slot_ & 63));
            while (!mask) {
                word++;
                if (word >= kOldBitWords)
                    break;
                mask = pg->live_bits[word];
            }
            if (!mask) {
                page_done = true;
                break;
            }
            const uint32_t bit = old_ctz64(mask);
            const uint32_t idx = word * 64u + bit;
            if (idx >= pg->obj_count) {
                page_done = true;
                break;
            }
            GCObject *obj = reinterpret_cast<GCObject *>(pg->base + static_cast<size_t>(idx) * pg->obj_size);
            const size_t osz = obj->size;
            if (budget_bytes != 0 && scanned >= budget_bytes && scanned != 0) {
                sweep_slot_ = idx;
                return true;
            }
            scanned += osz;
            const uint64_t bitmask = uint64_t(1) << (idx & 63);
            if (!heap.is_marked_major(obj)) {
                pg->live_bits[idx >> 6] &= ~bitmask;
                pg->live_count--;
                bytes_ = (bytes_ >= osz) ? bytes_ - osz : 0;
                if (object_count_)
                    --object_count_;
                freed_bytes_ += osz;
                heap.note_old_object_freed(obj);
                const TypeDescriptor &td = types[obj->tt < kTypeCount ? obj->tt : 0];
                if (td.free_payload &&
                    ((td.flags & (kTypeHasPayload | kTypeHasInteriorPointers)) || (obj->flags & OBJ_FLAG_HAS_UID))) {
                    td.free_payload(heap, obj);
                }
                // 槽位归还本页空闲链（链指针存槽内偏移 sizeof(GCObject) 的 4B；必须在 free_payload 之后写）
                *old_free_link(pg->base + static_cast<size_t>(idx) * pg->obj_size) = pg->free_head;
                pg->free_head = idx;
            } else {
                obj->marked = static_cast<uint16_t>(
                    (obj->marked &
                     static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_EPOCH_MASK | OBJ_OLD))) |
                    heap.current_white() | OBJ_OLD | OBJ_AGE_OLD);
            }
            sweep_slot_ = idx + 1;
        }
        if (page_done || sweep_slot_ >= pg->obj_count) {
            // 该小页清扫完毕，立即归还空闲链供增量清扫期间后续分配复用，避免清扫期老年代内存膨胀。
            pg->in_sweep = 0;
            if (pg->live_count == 0) {
                pg->is_raw = 0;
                pg->alloc_cursor = 0;
                pg->free_head = static_cast<uint32_t>(kFreeNone);
                pg->in_free_list = 0;
                pg->next_free = free_page_head_;
                free_page_head_ = pg;
                erase_page_map(pg);
                sweep_relinked_ = true;
            } else if (pg->free_head != kFreeNone || pg->alloc_cursor < pg->obj_count) {
                link_free_list(pg);
                sweep_relinked_ = true;
            }
            sweep_page_idx_++;
            sweep_slot_ = 0;
        }
    }
    return false;
}

void OldSpace::finish_sweep() {
    if (!sweeping_) {
        sweep_pages_.clear();
        sweep_page_idx_ = 0;
        sweep_slot_ = 0;
        return;
    }
    bool any_deleted = false;
    for (OldPage *pg : sweep_pages_) {
        if (!pg)
            continue;
        if (pg->class_id == kOldLargeClass) {
            pg->in_sweep = 0;
            if (pg->young_large)
                continue; // young-large 页未参与本轮 major 清扫，保留原样
            if (pg->pending_free == 1) {
                // 先回收最旧缓存页给新死页腾位；池上限按页数与字节双控。
                while (!large_free_pages_.empty() &&
                       (large_free_pages_.size() >= kLargeFreeMaxPages ||
                        large_free_bytes_ + pg->raw_bytes > kLargeFreeMaxBytes))
                    evict_large_free_one();
                bool pooled = false;
                if (!direct_alloc_ && pg->raw_bytes <= kLargeFreeMaxBytes) {
                    try {
                        pg->pending_free = 3; // 复用池页（从 pages_ 摘除，不再释放）
                        pg->live_bits[0] = 0;
                        pg->live_count = 0;
                        pg->free_epoch = gc_epoch_;
                        large_free_pages_.push_back(pg);
                        large_free_bytes_ += pg->raw_bytes;
                        pooled = true;
                    } catch (...) {
                        pg->pending_free = 1;
                    }
                }
                if (!pooled) {
                    pg->pending_free = 2; // 标记待删（raw 在重建 pages_ 后释放）
                    erase_page_map(pg);
                }
                any_deleted = true;
            }
        } else if (pg->in_sweep) {
            pg->in_sweep = 0;
            if (pg->live_count == 0) {
                pg->is_raw = 0;
                pg->alloc_cursor = 0;
                pg->free_head = static_cast<uint32_t>(kFreeNone);
                pg->in_free_list = 0;
                pg->next_free = free_page_head_;
                free_page_head_ = pg;
                erase_page_map(pg);
            } else if (pg->free_head != kFreeNone || pg->alloc_cursor < pg->obj_count) {
                link_free_list(pg);
            }
        }
    }
    if (any_deleted) {
        pages_.erase(std::remove_if(pages_.begin(), pages_.end(), [](OldPage *p) { return !p || p->pending_free; }),
                     pages_.end());
        for (OldPage *&pg : sweep_pages_) {
            if (!pg)
                continue;
            if (pg->pending_free == 2) {
                if (pg->raw)
                    alloc_->free(pg->raw, pg->raw_bytes);
                alloc_->free(pg, sizeof(OldPage));
                pg = nullptr;
            }
        }
    }
    // O(P + A) 回收完全空闲的小页 Arena（含部分切出但已全空的 Arena，至少保留 1 个活动 Arena）
    if (arenas_.size() > 1) {
        try {
            size_t live_arenas = 0;
            for (const OldArena &ar : arenas_) {
                if (ar.raw)
                    live_arenas++;
            }
            if (live_arenas > 1) {
                std::vector<uint32_t> empty_cnt(arenas_.size(), 0);
                for (OldPage *pg : pages_) {
                    if (!pg || pg->pending_free || pg->class_id == kOldLargeClass)
                        continue;
                    if (pg->live_count == 0 && !pg->in_free_list && !pg->in_sweep && pg->arena_idx < arenas_.size() &&
                        arenas_[pg->arena_idx].raw) {
                        empty_cnt[pg->arena_idx]++;
                    }
                }
                std::vector<uint8_t> reclaim_arena(arenas_.size(), 0);
                bool reclaimed = false;
                for (size_t ai = 0; ai < arenas_.size() && live_arenas > 1; ++ai) {
                    if (!arenas_[ai].raw || arenas_[ai].pages_used == 0 || empty_cnt[ai] != arenas_[ai].pages_used)
                        continue;
                    reclaim_arena[ai] = 1;
                    reclaimed = true;
                    live_arenas--;
                }
                if (reclaimed) {
                    for (OldPage *pg : pages_) {
                        if (!pg || pg->pending_free || pg->class_id == kOldLargeClass)
                            continue;
                        if (pg->arena_idx < arenas_.size() && reclaim_arena[pg->arena_idx]) {
                            pg->pending_free = 3;
                            erase_page_map(pg);
                        }
                    }
                    OldPage **fp_tail = &free_page_head_;
                    while (*fp_tail) {
                        if ((*fp_tail)->pending_free == 3) {
                            *fp_tail = (*fp_tail)->next_free;
                        } else {
                            fp_tail = &(*fp_tail)->next_free;
                        }
                    }
                    size_t keep = 0;
                    for (size_t i = 0; i < pages_.size(); ++i) {
                        OldPage *pg = pages_[i];
                        if (!pg || pg->pending_free == 3) {
                            if (pg) {
                                alloc_->free(pg, sizeof(OldPage));
                                pg = nullptr;
                            }
                        } else {
                            pages_[keep++] = pg;
                        }
                    }
                    pages_.resize(keep);
                    for (size_t ai = 0; ai < arenas_.size(); ++ai) {
                        if (reclaim_arena[ai]) {
                            alloc_->free(arenas_[ai].raw, kOldArenaBytes + kOldPageBytes);
                            arenas_[ai] = {nullptr, nullptr, 0};
                            if (cur_arena_ == ai)
                                cur_arena_ = 0;
                        }
                    }
                }
            }
        } catch (...) {
            // 可选 arena 回收元数据分配失败时跳过回收，不影响本次清扫收尾。
        }
    }
    sweep_pages_.clear();
    sweep_page_idx_ = 0;
    sweep_slot_ = 0;
    sweeping_ = false;
}

void OldSpace::sweep(Heap &heap) {
    begin_sweep();
    while (sweep_step(heap, SIZE_MAX)) {
    }
    finish_sweep();
}

} // namespace pyl::mm

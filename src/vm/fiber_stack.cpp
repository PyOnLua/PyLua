// fiber_stack.cpp — C 栈分配器（reserve/commit/guard/栈池/统计）

#include "fiber_stack.h"

#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace pyl {

static inline bool align_up_size_checked(size_t v, size_t a, size_t *out) {
    if (a == 0 || v > SIZE_MAX - (a - 1))
        return false;
    *out = (v + a - 1) / a * a;
    return true;
}

static size_t page_size() {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwPageSize ? si.dwPageSize : 4096u;
#else
    long ps = sysconf(_SC_PAGESIZE);
    return ps > 0 ? (size_t)ps : 4096u;
#endif
}

size_t FiberStackAllocator::classify(size_t reserve) {
    size_t ps = page_size();
    size_t base = 64 * 1024;
    if (base < ps * 16)
        base = ps * 16;
    size_t cls = 0;
    while (reserve > base && cls + 1 < MAX_CLASSES) {
        base <<= 1;
        ++cls;
    }
    return cls;
}

void FiberStackAllocator::account_alloc(const FiberStack &s) {
    stats_.live_stacks++;
    stats_.live_reserved_bytes += s.reserve;
    stats_.live_committed_bytes += s.committed;
    if (stats_.live_stacks > stats_.peak_live_stacks)
        stats_.peak_live_stacks = stats_.live_stacks;
    if (stats_.live_reserved_bytes > stats_.peak_reserved_bytes)
        stats_.peak_reserved_bytes = stats_.live_reserved_bytes;
    if (stats_.live_committed_bytes > stats_.peak_committed_bytes)
        stats_.peak_committed_bytes = stats_.live_committed_bytes;
}

void FiberStackAllocator::account_free(const FiberStack &s) {
    if (stats_.live_stacks)
        stats_.live_stacks--;
    stats_.live_reserved_bytes = s.reserve <= stats_.live_reserved_bytes
                                     ? stats_.live_reserved_bytes - s.reserve
                                     : 0;
    stats_.live_committed_bytes = s.committed <= stats_.live_committed_bytes
                                      ? stats_.live_committed_bytes - s.committed
                                      : 0;
}

FiberStack FiberStackAllocator::allocate(size_t stack_reserve, size_t stack_commit) {
    stats_.alloc_calls++;
    size_t ps = page_size();
    if (stack_reserve == 0)
        stack_reserve = DEFAULT_RESERVE;
    if (stack_commit == 0)
        stack_commit = DEFAULT_COMMIT;
    if (!align_up_size_checked(stack_reserve, ps, &stack_reserve) ||
        !align_up_size_checked(stack_commit, ps, &stack_commit))
        return FiberStack{};
    if (stack_commit > stack_reserve)
        stack_commit = stack_reserve;
    size_t cls = classify(stack_reserve);

    // 先查池：按 reserve/commit 精确复用（阶段2；后续可按需放宽 commit）。
    CacheSlot &slot = cache_[cls];
    for (uint32_t i = 0; i < slot.count; ++i) {
        FiberStack &cand = slot.stacks[i];
        if (cand.reserve == stack_reserve && cand.committed >= stack_commit) {
            FiberStack s = cand;
            slot.stacks[i] = slot.stacks[slot.count - 1];
            slot.count--;
            stats_.cached_stacks--;
            stats_.cached_reserved_bytes = s.reserve <= stats_.cached_reserved_bytes
                                               ? stats_.cached_reserved_bytes - s.reserve
                                               : 0;
            stats_.reuse_hits++;
            if (s.committed > stack_commit) {
                size_t reduce = s.committed - stack_commit;
                // 缓存栈若 commit 更大则保留已提交映射，调用方看到实际可提交量；
                // 不改映射，避免无谓 decommit。
                (void)reduce;
            }
            account_alloc(s);
            return s;
        }
    }

    FiberStack s;
    s.reserve = stack_reserve;
    s.committed = stack_commit;
    s.size_class = (uint8_t)cls;
    const size_t guard = ps;
    if (stack_reserve > SIZE_MAX - guard)
        return FiberStack{};
    const size_t map_size = stack_reserve + guard;
#ifdef _WIN32
    void *mem = VirtualAlloc(nullptr, map_size, MEM_RESERVE, PAGE_NOACCESS);
    if (mem) {
        void *commit_base = (char *)mem + map_size - stack_commit;
        if (!VirtualAlloc(commit_base, stack_commit, MEM_COMMIT, PAGE_READWRITE)) {
            VirtualFree(mem, 0, MEM_RELEASE);
            return FiberStack{};
        }
        s.base = mem;
        s.map_size = map_size;
        s.low = (uintptr_t)mem + guard;
        s.high = (uintptr_t)mem + map_size;
        s.os_reserved = 1;
        s.has_guard = 1;
        account_alloc(s);
        return s;
    }
#else
    void *mem = mmap(nullptr, map_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem != MAP_FAILED) {
        void *commit_base = (char *)mem + map_size - stack_commit;
        if (mprotect(commit_base, stack_commit, PROT_READ | PROT_WRITE) != 0) {
            munmap(mem, map_size);
            return FiberStack{};
        }
        s.base = mem;
        s.map_size = map_size;
        s.low = (uintptr_t)mem + guard;
        s.high = (uintptr_t)mem + map_size;
        s.os_reserved = 1;
        s.has_guard = 1;
        account_alloc(s);
        return s;
    }
#endif
    // 堆回退：整块可读写，无 guard（仍保留 reserve/commit 记账）。
    void *heap = std::malloc(stack_reserve);
    if (!heap)
        return FiberStack{};
    std::memset(heap, 0, stack_reserve);
    s.base = heap;
    s.map_size = stack_reserve;
    s.low = (uintptr_t)heap;
    s.high = (uintptr_t)heap + stack_reserve;
    s.committed = stack_reserve;
    s.os_reserved = 0;
    s.has_guard = 0;
    account_alloc(s);
    return s;
}

bool FiberStackAllocator::grow_commit(FiberStack &stack, size_t need_bytes) {
    if (!stack.base)
        return false;
    if (need_bytes <= stack.committed)
        return true;
    size_t ps = page_size();
    if (!align_up_size_checked(need_bytes, ps, &need_bytes))
        need_bytes = stack.reserve;
    if (need_bytes > stack.reserve)
        need_bytes = stack.reserve;
    if (need_bytes <= stack.committed)
        return true;
    if (!stack.os_reserved) {
        stack.committed = need_bytes;
        return true;
    }
    size_t old = stack.committed;
    size_t delta = need_bytes - old;
    char *start = (char *)stack.base + stack.map_size - need_bytes;
#ifdef _WIN32
    if (!VirtualAlloc(start, delta, MEM_COMMIT, PAGE_READWRITE)) {
        stats_.overflow_hits++;
        return false;
    }
#else
    if (mprotect(start, delta, PROT_READ | PROT_WRITE) != 0) {
        stats_.overflow_hits++;
        return false;
    }
#endif
    stack.committed = need_bytes;
    stats_.live_committed_bytes += delta;
    if (stats_.live_committed_bytes > stats_.peak_committed_bytes)
        stats_.peak_committed_bytes = stats_.live_committed_bytes;
    return true;
}

void FiberStackAllocator::release(FiberStack &stack) {
    if (!stack.base)
        return;
    stats_.release_calls++;
    account_free(stack);
    uint8_t cls = stack.size_class < MAX_CLASSES ? stack.size_class : 0;
    CacheSlot &slot = cache_[cls];
    if (slot.count < MAX_CACHE_PER_CLASS) {
        slot.stacks[slot.count++] = stack;
        stats_.pooled_releases++;
        stats_.cached_stacks++;
        stats_.cached_reserved_bytes += stack.reserve;
        stack = FiberStack{};
        return;
    }
    FiberStack tmp = stack;
    stack = FiberStack{};
#ifdef _WIN32
    if (tmp.os_reserved) {
        if (tmp.base)
            VirtualFree(tmp.base, 0, MEM_RELEASE);
    } else {
        std::free(tmp.base);
    }
#else
    if (tmp.os_reserved) {
        if (tmp.base)
            munmap(tmp.base, tmp.map_size);
    } else {
        std::free(tmp.base);
    }
#endif
}

void FiberStackAllocator::trim() {
    stats_.trim_calls++;
    for (size_t c = 0; c < MAX_CLASSES; ++c) {
        CacheSlot &slot = cache_[c];
        for (uint32_t i = 0; i < slot.count; ++i) {
            FiberStack &s = slot.stacks[i];
            stats_.trimmed_stacks++;
            stats_.cached_stacks--;
            stats_.cached_reserved_bytes = s.reserve <= stats_.cached_reserved_bytes
                                               ? stats_.cached_reserved_bytes - s.reserve
                                               : 0;
#ifdef _WIN32
            if (s.os_reserved) {
                if (s.base)
                    VirtualFree(s.base, 0, MEM_RELEASE);
            } else {
                std::free(s.base);
            }
#else
            if (s.os_reserved) {
                if (s.base)
                    munmap(s.base, s.map_size);
            } else {
                std::free(s.base);
            }
#endif
        }
        slot.count = 0;
    }
}

void FiberStackAllocator::get_stats(StackAllocatorStats &out) const { out = stats_; }

} // namespace pyl

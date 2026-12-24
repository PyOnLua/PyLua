#pragma once
// fiber_stack.h — C 栈分配器 / Guard Page / 栈池（阶段2）
// 与 FiberContext 解耦：Windows 平台上下文由 Win32 Fiber 管理栈；本分配器供 POSIX/自研后端
// 及需要显式栈池管理的场景使用，提供 reserve/commit 分离、按大小分类复用与统计。

#include <cstddef>
#include <cstdint>

namespace pyl {

struct FiberStack {
    void *base = nullptr;        // 映射/预留区起始（含 guard）
    size_t map_size = 0;         // 总映射大小（guard + reserve）
    size_t reserve = 0;          // 可用栈大小（不含 guard）
    size_t committed = 0;        // 已提交字节数（从高地址向下）
    uintptr_t low = 0;           // 可用栈低地址
    uintptr_t high = 0;          // 可用栈高地址
    uint8_t os_reserved = 0;     // 1=VirtualAlloc/mmap；0=堆回退
    uint8_t has_guard = 0;
    uint8_t size_class = 0;      // 池分类
};

struct StackAllocatorStats {
    uint64_t alloc_calls = 0;
    uint64_t reuse_hits = 0;
    uint64_t release_calls = 0;
    uint64_t pooled_releases = 0;
    uint64_t trim_calls = 0;
    uint64_t trimmed_stacks = 0;
    uint64_t overflow_hits = 0;
    size_t live_stacks = 0;
    size_t live_reserved_bytes = 0;
    size_t live_committed_bytes = 0;
    size_t peak_live_stacks = 0;
    size_t peak_reserved_bytes = 0;
    size_t peak_committed_bytes = 0;
    size_t cached_stacks = 0;
    size_t cached_reserved_bytes = 0;
};

class FiberStackAllocator {
public:
    FiberStackAllocator() = default;
    ~FiberStackAllocator() { trim(); }
    FiberStackAllocator(const FiberStackAllocator &) = delete;
    FiberStackAllocator &operator=(const FiberStackAllocator &) = delete;

    // reserve/commit 以字节计；0 使用默认值。commit 被钳到 reserve。
    // 失败返回 !valid() 的 FiberStack。
    FiberStack allocate(size_t stack_reserve, size_t stack_commit);
    // 归还栈；可根据池策略缓存。重复 release 无效。
    void release(FiberStack &stack);
    // 尽量向低地址继续提交栈页；成功返回 true（used 可能仍小于 need 时交给调用方抛错）。
    bool grow_commit(FiberStack &stack, size_t need_bytes);
    // 释放所有缓存栈（保留存活统计）。
    void trim();
    void get_stats(StackAllocatorStats &out) const;
    StackAllocatorStats stats() const {
        StackAllocatorStats s;
        get_stats(s);
        return s;
    }

    static constexpr size_t DEFAULT_RESERVE = 1024 * 1024;
    static constexpr size_t DEFAULT_COMMIT = 64 * 1024;
    static constexpr size_t MAX_CLASSES = 10;
    static constexpr size_t MAX_CACHE_PER_CLASS = 8;

private:
    struct CacheSlot {
        FiberStack stacks[MAX_CACHE_PER_CLASS];
        uint32_t count = 0;
    };
    CacheSlot cache_[MAX_CLASSES];
    StackAllocatorStats stats_;

    static size_t classify(size_t reserve);
    void account_alloc(const FiberStack &s);
    void account_free(const FiberStack &s);
};

} // namespace pyl

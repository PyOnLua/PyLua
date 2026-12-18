// pyl::mm —— 可替换分配器（宿主可注入）
// ============================================================================
// 下一代内存子系统只通过本接口申请所有堆内存：
//   · GC 对象（Immix Block / 老年代对象）
//   · 根槽数组、灰栈、记忆集等 VM 侧结构
// 分配器语义与旧引擎的 VM::alloc_fn 相同（realloc 风格）：
//   realloc(ud, ptr, osize, nsize)：
//     ptr == nullptr, nsize > 0  -> 分配
//     ptr != nullptr, nsize > 0  -> 扩容/缩容
//     nsize == 0                 -> 释放并返回 nullptr
// 失败返回 nullptr，不得抛异常（C 边界安全）。
// ============================================================================
#pragma once

#include <cstddef>

#include "value.h"

namespace pyl::mm {

struct Allocator {
    using Fn = AllocFn; // 共享签名（value.h）

    Fn fn = nullptr;
    void *ud = nullptr;

    [[nodiscard]] void *alloc(size_t n) const { return fn ? fn(ud, nullptr, 0, n) : nullptr; }
    [[nodiscard]] void *realloc(void *ptr, size_t osize, size_t nsize) const {
        return fn ? fn(ud, ptr, osize, nsize) : nullptr;
    }
    void free(void *ptr, size_t osize) const {
        if (fn && ptr)
            (void)fn(ud, ptr, osize, 0);
    }
    [[nodiscard]] bool valid() const { return fn != nullptr; }
};

// 缺省分配器：系统 realloc/free。宿主可在创建 Heap 时替换。
[[nodiscard]] Allocator default_allocator() noexcept;

} // namespace pyl::mm

// pyl::mm —— 精确根槽数组（一维 Value 槽 + 水位）
// ============================================================================
// 本文件只提供“槽数组”这一种根存储：
//
//   · 槽按 **索引** 寻址；扩容 realloc 不会让 Handle<T> 失效（它只存索引）。
//   · 不保存任何 C 局部变量地址；不构建栈上侵入式链表。
//     （文档“一、数据结构层”的分块句柄 arena 本轮明确不实现；
//       这里的线性槽数组不是该方案；引擎层的地址锚根/AddrRootNode 独立存在、互不替换。）
//   · GC 遍历时直接写回 slots_[i]；不允许把槽地址逃逸出当前 GC 窗口。
//
// 生命周期：
//   Root<T> 压入一槽；析构时若是栈顶则截断，否则置 VAL_NONE（留洞）。
//   RootScope 记录水位，析构 O(1) 批量截断。
// ============================================================================
#pragma once

#include <cstdint>

#include "allocator.h"
#include "mm_config.h"
#include "object.h"

namespace pyl::mm {

class RootStack {
  public:
    RootStack() = default;
    ~RootStack();

    RootStack(const RootStack &) = delete;
    RootStack &operator=(const RootStack &) = delete;

    void init(Allocator *alloc, uint32_t initial_cap = 64);
    void destroy();

    // 压入一槽；失败返回 kNoRootIndex（不抛异常）。
    [[nodiscard]] uint32_t push(Value v);

    // 确保容量至少为 need；失败返回 false。
    [[nodiscard]] bool ensure(uint32_t need);

    void set(uint32_t idx, Value v) noexcept {
        if (idx < n_)
            slots_[idx] = v;
    }
    [[nodiscard]] Value get(uint32_t idx) const noexcept { return idx < n_ ? slots_[idx] : VAL_NONE; }

    // 截断到水位（LIFO 批量释放）。
    void truncate(uint32_t watermark) noexcept {
        if (watermark < n_)
            n_ = watermark;
    }

    [[nodiscard]] uint32_t watermark() const noexcept { return n_; }
    [[nodiscard]] uint32_t size() const noexcept { return n_; }
    [[nodiscard]] uint32_t capacity() const noexcept { return cap_; }
    [[nodiscard]] Value *slots() noexcept { return slots_; }
    [[nodiscard]] const Value *slots() const noexcept { return slots_; }

    // GC 遍历：visitor.visit_value 会就地写回搬迁后的地址。
    void trace(const SlotVisitor &visitor) noexcept;

  private:
    Value *slots_ = nullptr;
    uint32_t n_ = 0;
    uint32_t cap_ = 0;
    Allocator *alloc_ = nullptr;
};

} // namespace pyl::mm

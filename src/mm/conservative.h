// pyl::mm —— 保守 C 栈扫描与 Pinning
// ============================================================================
// 目标：C++ 局部变量里的裸 GCObject* 即使漏挂 Root，也不会被搬迁 UAF。
//
//   1. 取当前线程 C 栈范围：
//        Windows  GetCurrentThreadStackLimits
//        Linux    pthread_getattr_np
//        macOS    pthread_get_stackaddr_np
//   2. 捕获寄存器（内联汇编 / RtlCaptureContext），不使用非局部跳转。
//   3. 按指针宽度线性扫描 [sp, stack_hi)，每个字交给 Heap::try_pin_conservative：
//        · 地址落在 Immix 区段内；
//        · 通过对象起始位图找到最近对象头（支持内部指针）；
//        · 校验 p < obj + obj->size；
//        · 命中则 HB_PINNED + Line 标 LIVE + 入灰。
//
// 约束：
//   · 只 Pin，绝不搬迁、绝不改写 C 栈内容；
//   · Pin 只对当前 GC 轮有效，下一轮重新判断；
//   · 扫描函数必须 no_sanitize_address（ASan 红区）；
//   · 堆上的裸指针缓存不在此保护范围内，必须走 Root/Handle/字段槽。
// ============================================================================
#pragma once

#include <cstdint>

#include "mm_config.h"

namespace pyl::mm {

class Heap;

struct StackRange {
  void* lo = nullptr;
  void* hi = nullptr;
};

// 当前线程栈的低/高地址（高地址为栈底方向）。
[[nodiscard]] StackRange current_thread_stack_range() noexcept;

// 当前栈指针（不读取/不恢复控制流）。
[[nodiscard]] void* capture_stack_pointer() noexcept;

// 将 16 个通用寄存器写入 out；不使用非局部跳转。noinline 保证调用帧内捕获的是真实寄存器。
PYL_MM_NOINLINE void capture_registers(uintptr_t out[16]) noexcept;

// 扫描 [lo, hi) 并 Pin 命中的年轻代对象。
void conservative_pin_range(Heap& heap, void* lo, void* hi) noexcept;

// 扫描当前线程 C 栈 + 寄存器。
void conservative_pin_current_stack(Heap& heap) noexcept;

}  // namespace pyl::mm

// pyl::mm —— 非移动老年代（mark-sweep 单链）
// ============================================================================
// 老年代承担三类对象：
//   1. 晋升的年轻代幸存者；
//   2. 大对象（> kLargeObjectThreshold）；
//   3. 注册为 kTypeNonMoving / kTypeLargeOnly 的原生句柄类。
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

#include "allocator.h"
#include "mm_config.h"
#include "object.h"

namespace pyl::mm {

class Heap;

class OldSpace {
 public:
  OldSpace() = default;
  ~OldSpace() = default;

  OldSpace(const OldSpace&) = delete;
  OldSpace& operator=(const OldSpace&) = delete;

  void init(Allocator* alloc) noexcept { alloc_ = alloc; }
  void destroy(Heap& heap);

  // 失败返回 nullptr（调用方负责置 MemoryError）。
  [[nodiscard]] GCObject* allocate(TypeTag tt, size_t size);

  // 标记-清扫：保留 GC_MARKED，释放其余对象并归还内存。
  void sweep(Heap& heap);

  [[nodiscard]] GCObject* head() const noexcept { return head_; }
  [[nodiscard]] size_t bytes() const noexcept { return bytes_; }
  [[nodiscard]] bool empty() const noexcept { return head_ == nullptr; }

 private:
  Allocator* alloc_ = nullptr;
  GCObject* head_ = nullptr;
  size_t bytes_ = 0;
};

}  // namespace pyl::mm

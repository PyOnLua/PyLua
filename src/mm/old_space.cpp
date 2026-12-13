#include "old_space.h"

#include <algorithm>
#include <cstring>

#include "gc.h"

namespace pyl::mm {

void OldSpace::prepare_conservative_index() noexcept {
  index_.clear();
  index_ready_ = false;
  try {
    for (GCObject* o = head_; o; o = o->next) {
      index_.push_back(Range{reinterpret_cast<uintptr_t>(o), o->size, o});
    }
    std::sort(index_.begin(), index_.end(),
              [](const Range& a, const Range& b) { return a.lo < b.lo; });
    index_ready_ = !index_.empty();
  } catch (...) {
    // 元数据 OOM：保守老年代根不可用，但精确根/标记清扫不受影响。
    invalidate_index();
  }
}

GCObject* OldSpace::object_start_for(const void* p) const noexcept {
  if (!index_ready_ || !p) return nullptr;
  const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
  auto it = std::upper_bound(
      index_.begin(), index_.end(), addr,
      [](uintptr_t v, const Range& r) { return v < r.lo; });
  if (it == index_.begin()) return nullptr;
  --it;
  if (addr >= it->lo && addr < it->lo + it->size) return it->obj;
  return nullptr;
}

bool OldSpace::contains(const void* p) const noexcept {
  return object_start_for(p) != nullptr;
}

GCObject* OldSpace::allocate(TypeTag tt, size_t size) {
  if (!alloc_ || !alloc_->valid()) return nullptr;
  if (size < sizeof(GCObject)) size = sizeof(GCObject);
  if (size > 0xFFFFFFFFu) return nullptr;
  size = align_up(size, kObjectAlign);
  // align_up 可能把 0xFFFFFFF1..0xFFFFFFFF 推到 2^32；截断为 0 会破坏 size/free 账目。
  if (size > 0xFFFFFFFFu) return nullptr;

  void* mem = alloc_->alloc(size);
  if (!mem) return nullptr;

  auto* obj = static_cast<GCObject*>(mem);
  std::memset(obj, 0, size);
  obj->next = head_;
  obj->size = static_cast<uint32_t>(size);
  obj->tt = tt;
  obj->marked = static_cast<uint16_t>(HB_OLD | kAgeOld);

  head_ = obj;
  bytes_ += size;
  return obj;
}

void OldSpace::sweep(Heap& heap) {
  invalidate_index();  // 清扫会释放对象并可能复用地址：旧区间索引立即作废
  const TypeDescriptor* types = heap.type_table();
  GCObject* kept = nullptr;
  GCObject* obj = head_;

  while (obj) {
    GCObject* next = obj->next;
    obj->next = nullptr;

    if (obj->marked & HB_MARKED) {
      obj->marked &= static_cast<uint16_t>(~(HB_MARKED | HB_PINNED | HB_FORWARDED));
      obj->next = kept;
      kept = obj;
    } else {
      const TypeDescriptor& td = types[obj->tt < kTypeCount ? obj->tt : 0];
      if (td.free_payload) td.free_payload(heap, obj);
      const size_t size = obj->size;
      if (bytes_ >= size) bytes_ -= size;
      alloc_->free(obj, size);
    }
    obj = next;
  }
  head_ = kept;
}

void OldSpace::destroy(Heap& heap) {
  invalidate_index();
  const TypeDescriptor* types = heap.type_table();
  GCObject* obj = head_;
  while (obj) {
    GCObject* next = obj->next;
    const TypeDescriptor& td = types[obj->tt < kTypeCount ? obj->tt : 0];
    if (td.free_payload) td.free_payload(heap, obj);
    const size_t size = obj->size;
    if (alloc_) alloc_->free(obj, size);
    obj = next;
  }
  head_ = nullptr;
  bytes_ = 0;
}

}  // namespace pyl::mm

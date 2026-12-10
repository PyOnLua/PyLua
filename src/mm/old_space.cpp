#include "old_space.h"

#include <cstring>

#include "gc.h"

namespace pyl::mm {

GCObject* OldSpace::allocate(TypeTag tt, size_t size) {
  if (!alloc_ || !alloc_->valid()) return nullptr;
  if (size < sizeof(GCObject)) size = sizeof(GCObject);
  if (size > 0xFFFFFFFFu) return nullptr;
  size = align_up(size, kObjectAlign);

  void* mem = alloc_->alloc(size);
  if (!mem) return nullptr;

  auto* obj = static_cast<GCObject*>(mem);
  std::memset(obj, 0, size);
  obj->next = head_;
  obj->size = static_cast<uint32_t>(size);
  obj->tt = tt;
  obj->flags = static_cast<uint16_t>(GC_OLD | kAgeOld);

  head_ = obj;
  bytes_ += size;
  return obj;
}

void OldSpace::sweep(Heap& heap) {
  const TypeDescriptor* types = heap.type_table();
  GCObject* kept = nullptr;
  GCObject* obj = head_;

  while (obj) {
    GCObject* next = obj->next;
    obj->next = nullptr;

    if (obj->flags & GC_MARKED) {
      obj->flags &= static_cast<uint16_t>(~(GC_MARKED | GC_PINNED | GC_FORWARDED));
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

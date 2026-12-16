#include "old_space.h"

#include <algorithm>
#include <cstring>

#include "gc.h"

namespace pyl::mm {

void OldSpace::prepare_conservative_index() noexcept {
  index_.clear();
  index_ready_ = false;
  try {
    auto add = [&](GCObject* head) {
      for (GCObject* o = head; o; o = o->next)
        index_.push_back(Range{reinterpret_cast<uintptr_t>(o), o->size, o});
    };
    add(head_);
    add(sweep_head_);  // 增量清扫期：待扫链也可能被精确定位到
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
  obj->marked = static_cast<uint16_t>(OBJ_OLD | kAgeOld);

  head_ = obj;
  bytes_ += size;
  return obj;
}

void OldSpace::begin_sweep() {
  invalidate_index();
  sweep_head_ = head_;
  sweep_cursor_ = sweep_head_;
  head_ = nullptr;
  pending_bytes_ = bytes_;  // 待扫链总量：bytes() 在清扫期间仍反映真实占用
  bytes_ = 0;  // 重新累计：新分配 + 幸存者
}

bool OldSpace::sweep_step(Heap& heap, size_t budget_bytes) {
  const TypeDescriptor* types = heap.type_table();
  size_t scanned = 0;
  while (sweep_cursor_) {
    if (scanned >= budget_bytes && scanned != 0) break;
    GCObject* obj = sweep_cursor_;
    sweep_cursor_ = obj->next;
    // sweep_head_ 必须始终指向待扫链首：已处理节点会被重链到 head_ 或释放，
    // 若仍留在 sweep_head_ 上，vm_destroy 的 destroy() 会把它二次释放。
    if (obj == sweep_head_) sweep_head_ = sweep_cursor_;
    obj->next = nullptr;
    scanned += obj->size;
    if (pending_bytes_ >= obj->size) pending_bytes_ -= obj->size;
    else pending_bytes_ = 0;

    if (heap.is_marked_major(obj)) {
      // 幸存：保留驻留/哈希/终结/**记忆集**等标志，复位颜色/运行时位，统一升 OLD。
      // OBJ_REMEMBERED 必须保留：精确记忆集依赖“老对象入集”跨 major 延续；
      // 清位会把清扫窗口内新登记的老→幼边丢掉。
      obj->marked &= static_cast<uint16_t>(
          ~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_FORWARDED |
            OBJ_EPOCH_MASK | OBJ_OLD));
      obj->marked |= static_cast<uint16_t>(heap.current_white() | OBJ_OLD | OBJ_AGE_OLD);
      obj->next = head_;
      head_ = obj;
      bytes_ += obj->size;
    } else {
      heap.note_old_object_freed(obj);
      const TypeDescriptor& td = types[obj->tt < kTypeCount ? obj->tt : 0];
      if (td.free_payload) td.free_payload(heap, obj);
      const size_t obj_size = obj->size;
      alloc_->free(obj, obj_size);
    }
  }
  return sweep_cursor_ != nullptr;
}

void OldSpace::finish_sweep() {
  sweep_head_ = nullptr;
  sweep_cursor_ = nullptr;
  pending_bytes_ = 0;
}

void OldSpace::for_each_object(ObjectFn fn, void* ctx) const {
  if (!fn) return;
  for (GCObject* o = head_; o; o = o->next) fn(ctx, o);
  for (GCObject* o = sweep_head_; o; o = o->next) fn(ctx, o);
}

void OldSpace::sweep(Heap& heap) {
  begin_sweep();
  while (sweep_step(heap, SIZE_MAX)) {}
  finish_sweep();
}

void OldSpace::destroy(Heap& heap) {
  invalidate_index();
  const TypeDescriptor* types = heap.type_table();
  auto free_list = [&](GCObject* head) {
    GCObject* obj = head;
    while (obj) {
      GCObject* next = obj->next;
      const TypeDescriptor& td = types[obj->tt < kTypeCount ? obj->tt : 0];
      if (td.free_payload) td.free_payload(heap, obj);
      const size_t size = obj->size;
      if (alloc_) alloc_->free(obj, size);
      obj = next;
    }
  };
  free_list(head_);
  free_list(sweep_head_);
  head_ = nullptr;
  sweep_head_ = nullptr;
  sweep_cursor_ = nullptr;
  bytes_ = 0;
  pending_bytes_ = 0;
}

}  // namespace pyl::mm

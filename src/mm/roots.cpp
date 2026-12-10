#include "roots.h"

#include <cstring>

namespace pyl::mm {

RootStack::~RootStack() { destroy(); }

void RootStack::init(Allocator* alloc, uint32_t initial_cap) {
  destroy();
  alloc_ = alloc;
  if (initial_cap == 0) initial_cap = 64;
  if (alloc_ && alloc_->valid()) {
    slots_ = static_cast<Value*>(alloc_->alloc(sizeof(Value) * initial_cap));
    if (slots_) {
      cap_ = initial_cap;
      std::memset(slots_, 0, sizeof(Value) * cap_);
    }
  }
}

void RootStack::destroy() {
  if (slots_ && alloc_) alloc_->free(slots_, sizeof(Value) * cap_);
  slots_ = nullptr;
  n_ = 0;
  cap_ = 0;
  alloc_ = nullptr;
}

bool RootStack::ensure(uint32_t need) {
  if (need <= cap_) return true;
  if (!alloc_ || !alloc_->valid()) return false;
  uint32_t next = cap_ ? cap_ : 64;
  while (next < need) {
    if (next > 0x7FFFFFFFu) return false;
    next *= 2;
  }
  Value* grown = static_cast<Value*>(
      alloc_->realloc(slots_, sizeof(Value) * cap_, sizeof(Value) * next));
  if (!grown) return false;
  // 初始化新增区域，保证从未使用的槽是 VAL_NONE 而不是垃圾。
  std::memset(grown + cap_, 0, sizeof(Value) * (next - cap_));
  slots_ = grown;
  cap_ = next;
  return true;
}

uint32_t RootStack::push(Value v) {
  if (n_ == cap_ && !ensure(n_ + 1)) return kNoRootIndex;
  const uint32_t idx = n_++;
  slots_[idx] = v;
  return idx;
}

void RootStack::trace(const SlotVisitor& visitor) noexcept {
  if (!visitor.visit_value) return;
  for (uint32_t i = 0; i < n_; ++i) {
    // 槽本身是根；GC 搬迁时 visitor 会就地写回。
    visitor.visit_value(visitor.ctx, &slots_[i]);
  }
}

}  // namespace pyl::mm

#include "gc.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "conservative.h"

namespace pyl::mm {
namespace {

template <class T>
void push_or_abort(std::vector<T>& v, T value) {
  try {
    v.push_back(value);
  } catch (...) {
    // GC 内部元数据扩容失败视为不可恢复：宁可直接终止，也不在半收集状态继续。
    std::fprintf(stderr, "[pyl::mm] FATAL: out of memory growing GC metadata\n");
    std::abort();
  }
}

struct YoungCheckCtx {
  Heap* heap;
  bool found;
};

void young_check_value(void* ctx, Value* slot) {
  auto* c = static_cast<YoungCheckCtx*>(ctx);
  if (!slot || !v_is_ptr(*slot)) return;
  if (c->heap->is_young(v_ptr(*slot))) c->found = true;
}

void young_check_object(void* ctx, GCObject** slot) {
  auto* c = static_cast<YoungCheckCtx*>(ctx);
  if (!slot || !*slot) return;
  if (c->heap->is_young(*slot)) c->found = true;
}

inline uint16_t epoch_bits(uint8_t epoch) noexcept {
  return static_cast<uint16_t>((epoch & 3u) << OBJ_EPOCH_SHIFT);
}

inline bool is_gray(const GCObject* o) noexcept {
  return o && hb_color(o) == OBJ_GRAY;
}
inline bool is_black(const GCObject* o) noexcept {
  return o && hb_color(o) == OBJ_BLACK;
}

}  // namespace

// ===========================================================================
// 构造 / 销毁
// ===========================================================================
Heap::Heap(const Allocator& alloc, const HeapConfig& cfg)
    : alloc_(alloc.valid() ? alloc : default_allocator()), cfg_(cfg) {
  for (auto& d : types_) {
    d = TypeDescriptor{};
    d.flags = kTypeNonMoving;
  }
  minor_threshold_ =
      cfg_.minor_threshold_bytes ? cfg_.minor_threshold_bytes : (256u * 1024u);

  roots_.init(&alloc_, 64);
  young_.init(&alloc_, cfg_.initial_blocks ? cfg_.initial_blocks : 8u,
              cfg_.max_blocks ? cfg_.max_blocks : 4096u, cfg_.chunk_bytes);
  old_.init(&alloc_);

  gray_.reserve(1024);
  remembered_.reserve(256);
  promoted_this_minor_.reserve(256);
  weak_slots_.reserve(64);
  final_queue_.reserve(64);
}

Heap::~Heap() { destroy_all(); }

void Heap::destroy_all() {
  if (destroyed_) return;
  destroyed_ = true;
  // 先释放所有对象的自有载荷（需要 type_table_），再释放 Immix 区段与根槽。
  young_.for_each_object(&Heap::destroy_young_cb, this);
  old_.destroy(*this);
  young_.destroy();
  roots_.destroy();
}

void Heap::for_each_object(ObjectFn fn, void* ctx) const {
  if (!fn) return;
  young_.for_each_object(fn, ctx);
  old_.for_each_object(fn, ctx);
}

// ===========================================================================
// 类型表
// ===========================================================================
void Heap::register_type(TypeTag tt, const TypeDescriptor& desc) noexcept {
  if (tt >= kTypeCount) return;
  types_[tt] = desc;
  if ((desc.flags & (kTypeMovable | kTypeNonMoving)) == 0) {
    types_[tt].flags |= kTypeNonMoving;
  }
}

const TypeDescriptor& Heap::type_of(TypeTag tt) const noexcept {
  return types_[tt < kTypeCount ? tt : 0];
}

// ===========================================================================
// 分配
// ===========================================================================
GCObject* Heap::allocate_impl(TypeTag tt, size_t size) noexcept {
  if (size < sizeof(GCObject)) size = sizeof(GCObject);
  if (size > 0xFFFFFFFFu) return nullptr;
  size = align_up(size, kObjectAlign);
  if (size > 0xFFFFFFFFu) return nullptr;

  const TypeDescriptor& td = type_of(tt);
  // 增量 major 期间也允许年轻代分配：major 只清扫老年代，新生对象（含 major 窗口内
  // 新建的）不在本轮待扫链上；老→幼边由写屏障登记，且下一轮 minor 会全量重扫老对象兜底。
  // 强制老年代的只有：非移动/大对象/关闭年轻代（自定义分配器契约）。
  const bool force_old =
      cfg_.disable_young ||
      (td.flags & (kTypeNonMoving | kTypeLargeOnly)) != 0 ||
      size > cfg_.large_object_threshold;

  GCObject* obj = nullptr;
  if (!force_old) obj = young_.allocate(tt, size);
  if (!obj) obj = old_.allocate(tt, size);
  if (!obj) return nullptr;

  const bool old = hb_is_old(obj);
  uint16_t flags = static_cast<uint16_t>(
      current_white_ | (old ? (OBJ_OLD | OBJ_AGE_OLD) : OBJ_AGE_NEW));
  if (td.flags & kTypeFinalizable) flags |= OBJ_FINALIZABLE;
  obj->marked = flags;
  step_debt_ += size;  // 增量 major 的分配债
  return obj;
}

GCObject* Heap::allocate(TypeTag tt, size_t size) {
  GCObject* obj = allocate_impl(tt, size);
  if (!obj) raise_memory_error(size);
  return obj;
}

GCObject* Heap::allocate_old(TypeTag tt, size_t size) {
  if (size < sizeof(GCObject)) size = sizeof(GCObject);
  if (size > 0xFFFFFFFFu) raise_memory_error(size);
  size = align_up(size, kObjectAlign);
  if (size > 0xFFFFFFFFu) raise_memory_error(size);

  GCObject* obj = old_.allocate(tt, size);
  if (!obj) raise_memory_error(size);

  const TypeDescriptor& td = type_of(tt);
  uint16_t flags = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
  if (td.flags & kTypeFinalizable) flags |= OBJ_FINALIZABLE;
  obj->marked = flags;
  step_debt_ += size;
  return obj;
}

GCObject* Heap::try_allocate(TypeTag tt, size_t size) noexcept {
  return allocate_impl(tt, size);
}

GCObject* Heap::try_allocate_old(TypeTag tt, size_t size) noexcept {
  if (size < sizeof(GCObject)) size = sizeof(GCObject);
  if (size > 0xFFFFFFFFu) return nullptr;
  size = align_up(size, kObjectAlign);
  if (size > 0xFFFFFFFFu) return nullptr;
  GCObject* obj = old_.allocate(tt, size);
  if (!obj) return nullptr;
  const TypeDescriptor& td = type_of(tt);
  uint16_t flags = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
  if (td.flags & kTypeFinalizable) flags |= OBJ_FINALIZABLE;
  obj->marked = flags;
  step_debt_ += size;
  return obj;
}

// ===========================================================================
// 根
// ===========================================================================
uint32_t Heap::push_root(Value v) {
  const uint32_t idx = roots_.push(v);
  if (idx == kNoRootIndex) raise_memory_error(sizeof(Value));
  return idx;
}

void Heap::add_global_root(Value* slot) {
  if (!slot) return;
  push_or_abort(global_roots_, slot);
}

void Heap::add_conservative_range(void* lo, void* hi) {
  if (!lo || !hi || lo >= hi) return;
  push_or_abort(conservative_ranges_, ConservativeRange{lo, hi});
}

// ===========================================================================
// 错误
// ===========================================================================
Value Heap::make_exception(ExceptionKind kind, const char* message) {
  if (hooks_.make_exception) {
    return hooks_.make_exception(hooks_.user, kind, message);
  }
  return VAL_NONE;
}

void Heap::raise_memory_error(size_t size) {
  (void)size;
  errors_.set_pending(make_exception(ExceptionKind::MemoryError, "out of memory"));
  throw_pending(errors_);
}

void Heap::raise_keyboard_interrupt() {
  errors_.set_pending(make_exception(ExceptionKind::KeyboardInterrupt, ""));
  throw_pending(errors_);
}

void Heap::assert_gc_allowed(const char* site) const {
#if defined(PYLUA_APICHECK)
  if (no_gc_depth_ != 0) {
    std::fprintf(stderr,
                 "[pyl::mm] FATAL: GC/reentry at %s inside NoGCGuard (depth=%u)\n",
                 site ? site : "?", no_gc_depth_);
    std::abort();
  }
#else
  (void)site;
#endif
}

// ===========================================================================
// 标记 / 搬迁（三色 + epoch）
// ===========================================================================
bool Heap::is_marked_major(const GCObject* o) const noexcept {
  return o && hb_color(o) == OBJ_BLACK &&
         (o->marked & OBJ_EPOCH_MASK) == epoch_bits(mark_epoch_);
}

void Heap::revive_in_sweep(GCObject* obj) noexcept {
  if (!obj || phase_ != Phase::MajorSweep) return;
  obj->marked = static_cast<uint16_t>(
      (obj->marked & static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_EPOCH_MASK))) |
      OBJ_BLACK | epoch_bits(mark_epoch_));
}

void Heap::mark_object(GCObject* obj) {
  if (!obj) return;
  const bool major = phase_ == Phase::MajorPropagate || phase_ == Phase::MajorAtomic;
  if (!major && in_minor_ && hb_is_old(obj)) return;  // 分代 minor：OLD 子图不追
  if (is_gray(obj)) return;
  if (is_black(obj)) {
    if (!major || (obj->marked & OBJ_EPOCH_MASK) == epoch_bits(mark_epoch_)) return;
  }
  const uint16_t epoch =
      major ? epoch_bits(mark_epoch_)
            : static_cast<uint16_t>(obj->marked & OBJ_EPOCH_MASK);
  obj->marked = static_cast<uint16_t>(
      (obj->marked & ~(OBJ_COLOR_MASK | OBJ_EPOCH_MASK)) | OBJ_GRAY | epoch);
  push_or_abort(gray_, obj);
}

void Heap::mark_value(Value* slot) {
  if (!slot) return;
  const Value v = *slot;
  if (!v_is_ptr(v)) return;

  GCObject* obj = v_ptr(v);
  if (!obj) return;

  if (young_.owns(obj)) {
    if (obj->marked & OBJ_FORWARDED) {
      *slot = v_ptrv(obj->next);
      return;
    }
    if (phase_ == Phase::MinorMark && !no_move_ && !(obj->marked & OBJ_PINNED)) {
      GCObject* moved = evacuate(obj);
      *slot = v_ptrv(moved);
      obj = moved;
    }
    mark_object(obj);
    return;
  }

  // 老年代：minor 不标记；major 正常标记。
  if (phase_ == Phase::MinorMark && hb_is_old(obj)) return;
  mark_object(obj);
}

void Heap::mark_object_slot(GCObject** slot) {
  if (!slot || !*slot) return;
  GCObject* obj = *slot;

  if (young_.owns(obj)) {
    if (obj->marked & OBJ_FORWARDED) {
      *slot = static_cast<GCObject*>(obj->next);
      return;
    }
    if (phase_ == Phase::MinorMark && !no_move_ && !(obj->marked & OBJ_PINNED)) {
      GCObject* moved = evacuate(obj);
      *slot = moved;
      obj = moved;
    }
    mark_object(obj);
    return;
  }

  if (phase_ == Phase::MinorMark && hb_is_old(obj)) return;
  mark_object(obj);
}

void Heap::note_weak_slot(Value* slot) {
  if (!slot) return;
  push_or_abort(weak_slots_, slot);
}

bool Heap::try_pin_conservative(uintptr_t word) noexcept {
  if (word == 0) return false;
  // 栈上既可能是裸地址，也可能是 NaN-boxed Value（TAG_PTR）。引擎侧契约要求
  // Value 局部显式挂根，cfg_.conservative_unpack_values=false 时只认裸地址。
  const void* p;
  if (cfg_.conservative_unpack_values && v_is_ptr(static_cast<Value>(word))) {
    p = static_cast<const void*>(v_ptr(static_cast<Value>(word)));
  } else {
    p = reinterpret_cast<const void*>(word);
  }

  if (young_.owns(p)) {
    GCObject* obj = young_.object_start_for(p);
    if (!obj) return false;

    if (!(obj->marked & OBJ_PINNED)) {
      obj->marked |= OBJ_PINNED;
      young_.note_pinned();
    }
    young_.mark_lines(obj);
    mark_object(obj);  // push_or_abort：不会抛
    return true;
  }

  // 老年代非移动：MajorAtomic 阶段把栈上命中的对象标活即可（不搬、无需 pin）。
  if (phase_ == Phase::MajorAtomic) {
    if (GCObject* obj = old_.object_start_for(p)) {
      mark_object(obj);
      return true;
    }
  }
  return false;
}

GCObject* Heap::evacuate(GCObject* obj) {
  if (!obj) return nullptr;
  if (obj->marked & OBJ_PINNED) {
    young_.mark_lines(obj);
    return obj;
  }
  if (obj->marked & OBJ_FORWARDED) return static_cast<GCObject*>(obj->next);

  // 防御：已经在搬迁目标块里的对象（本轮已完成复制）绝不能再复制一次。
  ImmixBlock* blk = young_.block_of(obj);
  if (blk && (blk->flags & kBlockEvac)) {
    young_.mark_lines(obj);
    return obj;
  }

  const TypeDescriptor& td = type_of(obj->tt);
  // promote_after_minors=N：第 N 次 minor 时晋升（年龄级 = N-1，1..3 封顶）。
  uint32_t need_age = cfg_.promote_after_minors > 1 ? cfg_.promote_after_minors - 1u : 0u;
  if (need_age > 3u) need_age = 3u;
  const uint32_t age_level =
      (static_cast<uint32_t>(obj->marked & OBJ_AGE_MASK)) >> OBJ_AGE_SHIFT;
  const bool promote = promote_all_ || age_level >= need_age;

  GCObject* dst = nullptr;
  if (promote) dst = old_.allocate(obj->tt, obj->size);
  if (!dst) dst = young_.allocate_evac(obj->tt, obj->size);
  if (!dst && !promote) dst = old_.allocate(obj->tt, obj->size);

  if (!dst) {
    // to-space/老年代都满：退化为原地钉住。正确性优先，下一轮再搬。
    obj->marked |= OBJ_PINNED;
    young_.mark_lines(obj);
    young_.note_pinned();
    return obj;
  }

  const bool promoted = hb_is_old(dst);
  // OldSpace::allocate 通过 obj->next 头插进老年代单链；memcpy 会覆盖该链指针，
  // 不保存/恢复会把 dst 之前的全部老年代对象从链上截断（永久泄漏且 sweep 不可见）。
  GCObject* const old_link = promoted ? dst->next : nullptr;
  std::memcpy(dst, obj, obj->size);
  dst->next = old_link;

  const uint16_t keep = static_cast<uint16_t>(
      obj->marked & ~(OBJ_COLOR_MASK | OBJ_AGE_MASK | OBJ_OLD | OBJ_FORWARDED |
                      OBJ_REMEMBERED | OBJ_COPY_PROMOTE | OBJ_PINNED |
                      OBJ_EPOCH_MASK));
  uint32_t next_level = age_level + 1u;
  if (next_level > 3u) next_level = 3u;
  const uint16_t next_age = static_cast<uint16_t>(next_level << OBJ_AGE_SHIFT);
  dst->marked = static_cast<uint16_t>(
      keep | OBJ_GRAY | epoch_bits(mark_epoch_) |
      (promoted ? static_cast<uint16_t>(OBJ_OLD | OBJ_AGE_OLD) : next_age));

  if (promoted) {
    promoted_bytes_ += obj->size;
    push_or_abort(promoted_this_minor_, dst);
    if (td.traverse) {
      // 晋升对象可能指向年轻子对象；登记记忆集，下一轮扫描它的槽。
      dst->marked |= OBJ_REMEMBERED;
      push_or_abort(remembered_, dst);
    }
  } else {
    moved_bytes_ += obj->size;
  }

  if (td.relocate_fixup) td.relocate_fixup(dst, obj);
  if (hooks_.on_object_moved) hooks_.on_object_moved(hooks_.user, obj, dst);

  obj->marked |= OBJ_FORWARDED;
  obj->next = dst;

  push_or_abort(gray_, dst);
  return dst;
}

GCObject* Heap::resurrect_finalizer(GCObject* obj) {
  if (!obj || (obj->marked & (OBJ_FORWARDED | OBJ_FINALIZED))) return obj;

  const TypeDescriptor& td = type_of(obj->tt);
  GCObject* dst = old_.allocate(obj->tt, obj->size);

  if (!dst) {
    // 老年代分配失败：原地钉住保活，队列仍登记（调用方必须尽快挂根）。
    obj->marked |= OBJ_PINNED | OBJ_FINALIZABLE | OBJ_FINALIZED;
    young_.mark_lines(obj);
    young_.note_pinned();
    mark_object(obj);
    push_or_abort(final_queue_, v_ptrv(obj));
    return obj;
  }

  GCObject* const old_link = dst->next;
  std::memcpy(dst, obj, obj->size);
  dst->next = old_link;
  const uint16_t keep = static_cast<uint16_t>(
      obj->marked & ~(OBJ_COLOR_MASK | OBJ_AGE_MASK | OBJ_OLD | OBJ_FORWARDED |
                      OBJ_REMEMBERED | OBJ_PINNED | OBJ_EPOCH_MASK));
  dst->marked = static_cast<uint16_t>(
      keep | OBJ_GRAY | epoch_bits(mark_epoch_) | OBJ_OLD | OBJ_AGE_OLD |
      OBJ_FINALIZABLE | OBJ_FINALIZED);
  if (td.relocate_fixup) td.relocate_fixup(dst, obj);
  if (hooks_.on_object_moved) hooks_.on_object_moved(hooks_.user, obj, dst);

  obj->marked |= OBJ_FORWARDED;
  obj->next = dst;

  if (td.traverse) {
    dst->marked |= OBJ_REMEMBERED;
    push_or_abort(remembered_, dst);
  }
  push_or_abort(promoted_this_minor_, dst);
  push_or_abort(gray_, dst);
  push_or_abort(final_queue_, v_ptrv(dst));
  return dst;
}

// ===========================================================================
// 遍历
// ===========================================================================
void Heap::visit_value_cb(void* ctx, Value* slot) {
  static_cast<Heap*>(ctx)->mark_value(slot);
}

void Heap::visit_object_cb(void* ctx, GCObject** slot) {
  static_cast<Heap*>(ctx)->mark_object_slot(slot);
}

void Heap::trace_roots() {
  SlotVisitor visitor{this, &Heap::visit_value_cb, &Heap::visit_object_cb};

  roots_.trace(visitor);

  for (Value* slot : global_roots_) {
    if (slot) mark_value(slot);
  }

  // 挂起异常是 GC 根（异常实例可能是年轻代对象）。
  if (errors_.has_pending()) mark_value(errors_.pending_slot());

  // 待 drain 的终结器值：回调抛错后会跨回收保留，必须作为根。
  for (Value& v : final_queue_) mark_value(&v);

  if (hooks_.trace_extra_roots) {
    hooks_.trace_extra_roots(hooks_.user, visitor);
  }
}

void Heap::trace_object(GCObject* obj) {
  if (!obj) return;
  const TypeDescriptor& td = type_of(obj->tt);
  if (!td.traverse) return;
  SlotVisitor visitor{this, &Heap::visit_value_cb, &Heap::visit_object_cb};
  td.traverse(*this, obj, visitor);
}

void Heap::propagate(size_t budget_bytes) {
  size_t scanned = 0;
  while (!gray_.empty()) {
    if (scanned >= budget_bytes && scanned != 0) break;
    GCObject* obj = gray_.back();
    gray_.pop_back();
    if (obj->marked & OBJ_FORWARDED) continue;
    obj->marked = static_cast<uint16_t>((obj->marked & ~OBJ_COLOR_MASK) | OBJ_BLACK);
    scanned += obj->size;
    trace_object(obj);
  }
}

bool Heap::holder_has_young_child(GCObject* holder) {
  if (!holder) return false;
  const TypeDescriptor& td = type_of(holder->tt);
  if (!td.traverse) return false;

  YoungCheckCtx ctx{this, false};
  SlotVisitor visitor{&ctx, &young_check_value, &young_check_object};
  td.traverse(*this, holder, visitor);
  return ctx.found;
}

void Heap::trace_remembered() {
  // trace_object() 可能因晋升把新 holder 追加进 remembered_；
  // 先把旧集合换出，避免遍历 vector 时 realloc 造成迭代器失效。
  std::vector<GCObject*> pending;
  pending.swap(remembered_);

  std::vector<GCObject*> keep;
  keep.reserve(pending.size() + remembered_.size());

  for (GCObject* holder : pending) {
    if (!holder || !(holder->marked & OBJ_REMEMBERED)) continue;
    // 记忆集目前是“可能含老→幼边的老对象”集合：minor 前的兜底登记会把所有老对象
    // 纳入一次，结构边（类 dict/mro、模块 globals、半建对象）不经过写屏障也能被追到。
    // 因此这里不做“无幼年子即出列”的过滤——位只在 major 收尾统一清除，下一轮 minor
    // 再整批重登。代价是最坏 O(老年代对象数)/minor；逐点补齐结构边屏障后可改为过滤式。
    trace_object(holder);
    keep.push_back(holder);
  }

  // 本轮晋升过程中新登记的 holder：子对象已经由灰栈处理，下一轮再扫。
  for (GCObject* holder : remembered_) keep.push_back(holder);

  remembered_.swap(keep);
}

void Heap::filter_remembered() {
  std::vector<GCObject*> keep;
  keep.reserve(remembered_.size());

  for (GCObject* holder : remembered_) {
    if (!holder) continue;
    if (is_marked_major(holder) && !(holder->marked & OBJ_FORWARDED)) {
      keep.push_back(holder);
    } else {
      holder->marked &= static_cast<uint16_t>(~OBJ_REMEMBERED);
    }
  }
  remembered_.swap(keep);
}

void Heap::finalizer_scan_cb(void* ctx, GCObject* obj) {
  auto* heap = static_cast<Heap*>(ctx);
  if (!obj) return;
  if (obj->marked & (OBJ_FORWARDED | OBJ_FINALIZED)) return;
  if (is_black(obj)) return;  // minor 存活

  const TypeDescriptor& td = heap->type_of(obj->tt);
  bool fin = (obj->marked & OBJ_FINALIZABLE) || (td.flags & kTypeFinalizable);
  if (!fin && heap->hooks().is_finalizable)
    fin = heap->hooks().is_finalizable(heap->hooks().user, obj);
  if (!fin) return;
  (void)heap->resurrect_finalizer(obj);
}

void Heap::pin_all_cb(void* ctx, GCObject* obj) {
  auto* heap = static_cast<Heap*>(ctx);
  if (!obj) return;
  if (!(obj->marked & OBJ_PINNED)) {
    obj->marked |= OBJ_PINNED;
    heap->young_.note_pinned();
  }
  heap->young_.mark_lines(obj);
}

void Heap::destroy_young_cb(void* ctx, GCObject* obj) {
  auto* heap = static_cast<Heap*>(ctx);
  if (!obj) return;
  const TypeDescriptor& td = heap->type_of(obj->tt);
  if (td.free_payload) td.free_payload(*heap, obj);
}

void Heap::resurrect_old_finalizers() {
  for (GCObject* obj = old_.head(); obj; obj = obj->next) {
    if (obj->marked & OBJ_FINALIZED) continue;
    if (is_marked_major(obj)) continue;
    const TypeDescriptor& td = type_of(obj->tt);
    bool fin = (obj->marked & OBJ_FINALIZABLE) || (td.flags & kTypeFinalizable);
    if (!fin && hooks_.is_finalizable)
      fin = hooks_.is_finalizable(hooks_.user, obj);
    if (!fin) continue;
    obj->marked |= static_cast<uint16_t>(
        OBJ_BLACK | epoch_bits(mark_epoch_) | OBJ_FINALIZABLE | OBJ_FINALIZED);
    push_or_abort(gray_, obj);
    push_or_abort(final_queue_, v_ptrv(obj));
  }
}

void Heap::process_weak_slots() {
  for (Value* slot : weak_slots_) {
    if (!slot) continue;
    const Value v = *slot;
    if (!v_is_ptr(v)) continue;

    GCObject* obj = v_ptr(v);
    if (!obj) continue;

    if (obj->marked & OBJ_FORWARDED) {
      *slot = v_ptrv(obj->next);
      continue;
    }

    bool alive = is_black(obj);
    if (!alive && phase_ == Phase::MinorMark && hb_is_old(obj)) alive = true;

    if (!alive) {
      const Value dead = *slot;
      *slot = VAL_NONE;
      const bool keep =
          hooks_.on_weak_clear ? hooks_.on_weak_clear(hooks_.user, slot, dead) : false;
      if (keep) mark_object(obj);  // 回调需要 referent 存活到 drain
    }
  }
  weak_slots_.clear();
}

void Heap::drain_finalizers() {
  if (final_queue_.empty()) return;

  // 换出局部队列：回调可重入 GC，GC 入口会清空/重填 final_queue_；直接遍历成员
  // 会因 vector 变更而失效。每个值在回调期间挂精确根（回调用户代码可触发 GC）。
  std::vector<Value> queue;
  queue.swap(final_queue_);
  for (size_t i = 0; i < queue.size(); ++i) {
    RootScope scope(*this);
    (void)scope.pin(queue[i]);
    try {
      if (hooks_.on_finalize) hooks_.on_finalize(hooks_.user, queue[i]);
    } catch (...) {
      // 回调失败：剩余终结器放回队列，下一次安全点继续；原异常照常上抛。
      try {
        for (size_t j = i + 1; j < queue.size(); ++j) final_queue_.push_back(queue[j]);
      } catch (...) {
      }
      throw;
    }
  }
}

// ===========================================================================
// 写屏障
// ===========================================================================
void Heap::write_barrier(GCObject* holder, Value* slot, Value value) {
  if (slot) *slot = value;
  write_barrier_value(holder, value);
}

void Heap::write_barrier_value(GCObject* holder, Value value) {
  if (!v_is_ptr(value)) return;
  GCObject* child = v_ptr(value);
  if (!child) return;

  // 增量 major：黑对象写入本轮白对象 → 置灰（Steele 更新屏障）。
  if (phase_ == Phase::MajorPropagate || phase_ == Phase::MajorAtomic) {
    if (holder && is_black(holder) &&
        (holder->marked & OBJ_EPOCH_MASK) == epoch_bits(mark_epoch_) &&
        hb_color(child) == current_white_) {
      mark_object(child);
    }
  }

  // 分代：老 holder 写入年轻 child → 记忆集。
  if (!holder || !hb_is_old(holder)) return;
  if (!young_.owns(child)) return;
  if (holder->marked & OBJ_REMEMBERED) return;
  holder->marked |= OBJ_REMEMBERED;
  push_or_abort(remembered_, holder);
}

void Heap::write_barrier_holder(GCObject* holder) {
  if (!holder || !hb_is_old(holder)) return;
  if (holder->marked & OBJ_REMEMBERED) return;
  holder->marked |= OBJ_REMEMBERED;
  push_or_abort(remembered_, holder);
}

// ===========================================================================
// 收集
// ===========================================================================
void Heap::safepoint() {
  assert_gc_allowed("safepoint");

  // Ctrl+C：信号处理器只置位；这里走常规错误路径（PylThrown）。
  if (InterruptSource::take()) raise_keyboard_interrupt();

  if (phase_ != Phase::Idle) {
    (void)major_step(256u * 1024u);
    return;
  }

  const size_t used = young_.used_bytes();
  const size_t cap = young_.capacity_bytes();
  const bool threshold_hit = used >= minor_threshold_;
  const bool fill_hit = cap != 0 && used * 10u >= cap * 9u;
  if (threshold_hit || fill_hit) collect_minor(false);
}

void Heap::collect_minor(bool promote_all, bool no_move) {
  if (in_gc_ || phase_ != Phase::Idle) return;
  assert_gc_allowed("collect_minor");
  if (InterruptSource::take()) raise_keyboard_interrupt();

  in_gc_ = true;
  in_minor_ = true;
  promote_all_ = promote_all;
  no_move_ = no_move;
  phase_ = Phase::MinorMark;
  mark_epoch_ = static_cast<uint8_t>(mark_epoch_ % 3u + 1u);
  moved_bytes_ = 0;
  promoted_bytes_ = 0;

  gray_.clear();
  promoted_this_minor_.clear();
  weak_slots_.clear();

  young_.begin_collection();

  // 禁搬轮：本轮所有 young 对象原址保留，照常标记/清扫，仅不复制。
  if (no_move_) {
    young_.for_each_collect_object(&Heap::pin_all_cb, this);
  }

  // 1) 保守根：C 栈 + 寄存器 + 注册区间。只 Pin，不改写 C 栈。
  if (cfg_.conservative_stack) conservative_pin_current_stack(*this);
  for (const ConservativeRange& r : conservative_ranges_) {
    conservative_pin_range(*this, r.lo, r.hi);
  }

  // 2) 精确根 + 记忆集。
  trace_roots();
  // 老→幼边兜底登记：结构边（类 dict/mro、模块 globals 等）不保证经过写屏障，
  // 半建对象也可能在屏障建立前就持有幼年子对象。按 OBJ_REMEMBERED 去重，
  // 老年代清扫会把幸存者位清掉，因此每个 major 后只需重登一次。
  for (GCObject* o = old_.head(); o; o = o->next) {
    if (!(o->marked & OBJ_REMEMBERED)) {
      o->marked |= OBJ_REMEMBERED;
      push_or_abort(remembered_, o);
    }
  }
  trace_remembered();
  propagate();

  // 3) 终结器复活（未可达且 FINALIZABLE）。
  young_.for_each_collect_object(&Heap::finalizer_scan_cb, this);
  propagate();

  // 3b) 老年代弱引用对象：minor 不标记 OLD 子图，但其弱槽必须每轮重新登记。
  for (GCObject* o = old_.head(); o; o = o->next) {
    const TypeDescriptor& td = type_of(o->tt);
    if ((td.flags & kTypeWeak) && td.traverse) trace_object(o);
  }

  // 4) 弱引用 / 清扫（带回调的 referent 已被置灰：先传播再扫）。
  while (!weak_slots_.empty()) {
    process_weak_slots();
    propagate();
  }
  if (hooks_.before_sweep) hooks_.before_sweep(hooks_.user, false);
  young_.sweep(*this);

  // 5) 晋升到老年代的对象：清掉本轮颜色/运行时位，回白并置 OLD。
  for (GCObject* obj : promoted_this_minor_) {
    obj->marked &= static_cast<uint16_t>(
        ~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_FORWARDED | OBJ_REMEMBERED |
          OBJ_COPY_PROMOTE | OBJ_EPOCH_MASK));
    obj->marked |= static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
  }
  promoted_this_minor_.clear();

  young_.finish_collection();

  phase_ = Phase::Idle;
  in_gc_ = false;
  in_minor_ = false;
  promote_all_ = false;
  no_move_ = false;
  ++minor_count_;
  minor_threshold_ =
      cfg_.minor_threshold_bytes ? cfg_.minor_threshold_bytes : (256u * 1024u);

  // 6) 终结回调必须在 GC 状态复位之后：回调是用户代码，可分配/触发 GC；
  // 若在 in_gc_/phase 未复位时抛出，GC 会永久卡死（后续回收全部跳过）。
  drain_finalizers();
}

void Heap::start_major(bool no_move) {
  if (in_gc_ || phase_ != Phase::Idle) return;
  assert_gc_allowed("start_major");
  if (InterruptSource::take()) raise_keyboard_interrupt();

  // major 期间不分配 young：入口先把现存 young 收口（空 young 也算一次 minor，
  // 与旧引擎“full 前必做 full minor”的计数/语义一致）。
  collect_minor(true, no_move);
  if (phase_ != Phase::Idle) return;

  in_gc_ = true;
  // 新 major 周期：epoch 递增，旧周期的黑/灰一律视为未标记；不需要 O(heap) 颜色复位。
  mark_epoch_ = static_cast<uint8_t>(mark_epoch_ % 3u + 1u);
  gray_.clear();
  phase_ = Phase::MajorPropagate;
  trace_roots();
}

void Heap::atomic_finish() {
  // 原子收尾：重扫精确根 + 保守 C 栈 + 记忆集，排空灰。
  if (cfg_.conservative_stack) {
    old_.prepare_conservative_index();
    conservative_pin_current_stack(*this);
  }
  for (const ConservativeRange& r : conservative_ranges_) {
    conservative_pin_range(*this, r.lo, r.hi);
  }

  trace_roots();
  propagate();
  // 增量窗口兜底（定向）：解释器/协程状态机对 Coroutine 的栈槽、gen_* 等字段是直接写入，
  // 不经过 write_barrier；而原子根重扫只重扫根槽，已标黑 holder 的子图不会重扫。故仅对
  // 声明了 kTypeRetraceAtomic 的类型（协程）强制重扫。其余容器/实例/类等写路径统一走
  // gc_barrier（Steele），经审计（全量 tests/suite/压力负载）不再需要全堆活对象重扫。
  for (GCObject* o = old_.head(); o; o = o->next)
    if (is_marked_major(o) && (type_of(o->tt).flags & kTypeRetraceAtomic)) trace_object(o);
  propagate();
  // 可达子图已全部标黑后翻白：此后 current_white 才是本轮死色。
  current_white_ ^= 1;

  // ① 先判死清弱引用：此刻尚未复活任何终结器，语义已死的协程/实例的弱引用按 CPython
  //    口径立即清空（否则挂起生成器因"待执行 finally"被复活，weakref 会晚一轮）。
  while (!weak_slots_.empty()) {
    process_weak_slots();
    propagate();
  }
  // ② 终结器复活：复活子图里的 weakref 要先被遍历登记（334：复活实例子图内的弱槽必须
  //    在其 referent 被清扫前清空），再跑一轮弱处理收敛。
  resurrect_old_finalizers();
  propagate();
  while (!weak_slots_.empty()) {
    process_weak_slots();
    propagate();
  }
  filter_remembered();

  // 老年代清扫前同样给引擎一次处理死亡对象副作用的窗口（MemView exports 等）。
  if (hooks_.before_sweep) hooks_.before_sweep(hooks_.user, true);
  // 原子收尾完成后进入可续扫：head_ 摘到待扫链，新分配只进 head_。
  old_.begin_sweep();
  phase_ = Phase::MajorSweep;
}

bool Heap::major_step(size_t budget_bytes) {
  if (phase_ == Phase::Idle) return false;

  if (phase_ == Phase::MajorPropagate) {
    propagate(budget_bytes);
    if (!gray_.empty()) return true;
    phase_ = Phase::MajorAtomic;
    return true;
  }

  if (phase_ == Phase::MajorAtomic) {
    atomic_finish();
    return true;
  }

  if (phase_ == Phase::MajorSweep) {
    if (old_.sweep_step(*this, budget_bytes)) return true;
    old_.finish_sweep();
    // major 期间 young 只被染色、不被清扫（禁搬基线：存活 young 原址保留）。必须复位
    // young 颜色：否则下一轮 no-move minor 的 mark_object 遇到陈旧 BLACK 会早退，
    // 漏标 major 之后新增的子对象，sweep 后留下悬垂引用。
    young_.clear_marks(current_white_);
    // 清扫已把幸存老对象的 OBJ_REMEMBERED 位清掉，但清扫窗口内的写屏障可能又把位置上；
    // 若只清向量不清位，下一轮 minor 的兜底登记会因"位已在"跳过入列 → 漏扫该 holder
    // 的幼年子对象。这里统一复位位并丢弃向量，下一轮 minor 重新登记。
    for (GCObject* o = old_.head(); o; o = o->next) o->marked &= static_cast<uint16_t>(~OBJ_REMEMBERED);
    remembered_.clear();
    phase_ = Phase::Idle;
    in_gc_ = false;
    ++major_count_;
    drain_finalizers();
    return false;
  }

  return false;
}

void Heap::collect_full() {
  if (in_gc_) return;
  assert_gc_allowed("collect_full");
  if (InterruptSource::take()) raise_keyboard_interrupt();

  if (phase_ == Phase::Idle) start_major();
  while (major_step(SIZE_MAX)) {
  }
}

// ===========================================================================
// 统计
// ===========================================================================
HeapStats Heap::stats() const {
  const ImmixSpace::Stats ys = young_.stats();
  HeapStats s;
  s.young_used = ys.used_bytes;
  s.young_live = ys.live_bytes;
  s.young_capacity = ys.capacity_bytes;
  s.young_chunk_bytes = young_.chunk_bytes();
  s.old_bytes = old_.bytes();
  s.roots = roots_.size();
  s.moved_bytes = moved_bytes_;
  s.promoted_bytes = promoted_bytes_;
  s.blocks_total = ys.blocks_total;
  s.blocks_free = ys.blocks_free;
  s.blocks_recyclable = ys.blocks_recyclable;
  s.blocks_full = ys.blocks_full;
  s.pinned_objects = ys.pinned_objects;
  s.minor_count = minor_count_;
  s.major_count = major_count_;
  return s;
}

}  // namespace pyl::mm

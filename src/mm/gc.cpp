#include "gc.h"

#include <algorithm>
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

Heap::~Heap() {
  // 先释放所有对象的自有载荷（需要 type_table_），再释放 Immix 区段与根槽。
  young_.for_each_object(&Heap::destroy_young_cb, this);
  old_.destroy(*this);
  young_.destroy();
  roots_.destroy();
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
GCObject* Heap::allocate_young(TypeTag tt, size_t size) {
  return young_.allocate(tt, size);
}

GCObject* Heap::allocate(TypeTag tt, size_t size) {
  if (size < sizeof(GCObject)) size = sizeof(GCObject);
  if (size > 0xFFFFFFFFu) raise_memory_error(size);
  size = align_up(size, kObjectAlign);

  const TypeDescriptor& td = type_of(tt);
  const bool force_old =
      (td.flags & (kTypeNonMoving | kTypeLargeOnly)) != 0 ||
      size > cfg_.large_object_threshold || phase_ != Phase::Idle;

  GCObject* obj = nullptr;
  if (!force_old) obj = young_.allocate(tt, size);
  if (!obj) obj = old_.allocate(tt, size);
  if (!obj) raise_memory_error(size);

  uint16_t flags = (obj->marked & HB_OLD) ? static_cast<uint16_t>(HB_OLD | kAgeOld)
                                         : static_cast<uint16_t>(kAgeNew);
  if (td.flags & kTypeFinalizable) flags |= HB_FINALIZABLE;
  if (td.flags & kTypeWeak) flags |= HB_WEAK;
  obj->marked = flags;
  return obj;
}

GCObject* Heap::allocate_old(TypeTag tt, size_t size) {
  GCObject* obj = old_.allocate(tt, size);
  if (!obj) raise_memory_error(size);

  const TypeDescriptor& td = type_of(tt);
  uint16_t flags = static_cast<uint16_t>(HB_OLD | kAgeOld);
  if (td.flags & kTypeFinalizable) flags |= HB_FINALIZABLE;
  if (td.flags & kTypeWeak) flags |= HB_WEAK;
  obj->marked = flags;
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
// 标记 / 搬迁
// ===========================================================================
void Heap::mark_object(GCObject* obj) {
  if (!obj) return;
  if (obj->marked & HB_MARKED) return;
  obj->marked |= HB_MARKED;
  if (young_.owns(obj)) young_.mark_lines(obj);
  push_or_abort(gray_, obj);
}

void Heap::mark_value(Value* slot) {
  if (!slot) return;
  const Value v = *slot;
  if (!v_is_ptr(v)) return;

  GCObject* obj = v_ptr(v);
  if (!obj) return;

  if (young_.owns(obj)) {
    if (obj->marked & HB_FORWARDED) {
      *slot = v_ptrv(obj->next);
      return;
    }
    // 已标记（含已复制到 evac 块）的对象不得再次搬迁。
    if (phase_ == Phase::MinorMark &&
        !(obj->marked & (HB_PINNED | HB_MARKED))) {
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
    if (obj->marked & HB_FORWARDED) {
      *slot = static_cast<GCObject*>(obj->next);
      return;
    }
    if (phase_ == Phase::MinorMark &&
        !(obj->marked & (HB_PINNED | HB_MARKED))) {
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
  // 栈上既可能是裸地址，也可能是 NaN-boxed Value（TAG_PTR）。不解包会让所有
  // Value 局部变量（含对象引用）逃过保守扫描。
  const void* p = v_is_ptr(word)
                      ? static_cast<const void*>(v_ptr(static_cast<Value>(word)))
                      : reinterpret_cast<const void*>(word);

  if (young_.owns(p)) {
    GCObject* obj = young_.object_start_for(p);
    if (!obj) return false;

    if (!(obj->marked & HB_PINNED)) {
      obj->marked |= HB_PINNED;
      young_.note_pinned();
    }
    young_.mark_lines(obj);
    mark_object(obj);  // push_or_abort：不会抛
    return true;
  }

  // 老年代非移动：MajorMark 阶段把栈上命中的对象标活即可（不搬、无需 pin）。
  // 只认已建索引的对象（见 collect_full 的 prepare_conservative_index）。
  if (phase_ == Phase::MajorMark) {
    if (GCObject* obj = old_.object_start_for(p)) {
      mark_object(obj);
      return true;
    }
  }
  return false;
}

GCObject* Heap::evacuate(GCObject* obj) {
  if (!obj) return nullptr;
  if (obj->marked & HB_PINNED) {
    young_.mark_lines(obj);
    return obj;
  }
  if (obj->marked & HB_FORWARDED) return static_cast<GCObject*>(obj->next);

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
      (static_cast<uint32_t>(obj->marked & HB_AGE_MASK)) >> HB_AGE_SHIFT;
  const bool promote = promote_all_ || age_level >= need_age;

  GCObject* dst = nullptr;
  if (promote) dst = old_.allocate(obj->tt, obj->size);
  if (!dst) dst = young_.allocate_evac(obj->tt, obj->size);
  if (!dst && !promote) dst = old_.allocate(obj->tt, obj->size);

  if (!dst) {
    // to-space/老年代都满：退化为原地钉住。正确性优先，下一轮再搬。
    obj->marked |= HB_PINNED;
    young_.mark_lines(obj);
    young_.note_pinned();
    return obj;
  }

  const bool promoted = (dst->marked & HB_OLD) != 0;
  // OldSpace::allocate 通过 obj->next 头插进老年代单链；memcpy 会覆盖该链指针，
  // 不保存/恢复会把 dst 之前的全部老年代对象从链上截断（永久泄漏且 sweep 不可见）。
  GCObject* const old_link = promoted ? dst->next : nullptr;
  std::memcpy(dst, obj, obj->size);
  dst->next = old_link;

  const uint16_t keep = static_cast<uint16_t>(
      obj->marked & ~(HB_MARKED | HB_PINNED | HB_FORWARDED | HB_REMEMBERED |
                     HB_AGE_MASK | HB_OLD));
  // 复制存活 = 又活过一轮：年龄 +1 级（封顶 3）。不能固定写 kAgeSurvival——
  // promote_after_minors>2 时年龄永远停在 1 级，第三次 minor 也无法晋升。
  uint32_t next_level = age_level + 1u;
  if (next_level > 3u) next_level = 3u;
  const uint16_t next_age = static_cast<uint16_t>(next_level << HB_AGE_SHIFT);
  dst->marked = static_cast<uint16_t>(
      keep | HB_MARKED | (promoted ? (HB_OLD | kAgeOld) : next_age));

  if (promoted) {
    promoted_bytes_ += obj->size;
    push_or_abort(promoted_this_minor_, dst);
    if (td.traverse) {
      // 晋升对象可能指向年轻子对象；登记记忆集，下一轮扫描它的槽。
      dst->marked |= HB_REMEMBERED;
      push_or_abort(remembered_, dst);
    }
  } else {
    moved_bytes_ += obj->size;
  }

  if (td.relocate_fixup) td.relocate_fixup(dst, obj);

  obj->marked |= HB_FORWARDED;
  obj->next = dst;

  push_or_abort(gray_, dst);
  return dst;
}

GCObject* Heap::resurrect_finalizer(GCObject* obj) {
  if (!obj || (obj->marked & (HB_FORWARDED | HB_FINALIZED))) return obj;

  const TypeDescriptor& td = type_of(obj->tt);
  GCObject* dst = old_.allocate(obj->tt, obj->size);

  if (!dst) {
    // 老年代分配失败：原地钉住保活，队列仍登记（调用方必须尽快挂根）。
    obj->marked |= HB_PINNED | HB_FINALIZABLE | HB_FINALIZED;
    young_.mark_lines(obj);
    young_.note_pinned();
    mark_object(obj);
    push_or_abort(final_queue_, v_ptrv(obj));
    return obj;
  }

  // 同 evacuate：保留 OldSpace 头插链指针，否则链上更早的对象全部脱链。
  GCObject* const old_link = dst->next;
  std::memcpy(dst, obj, obj->size);
  dst->next = old_link;
  const uint16_t keep = static_cast<uint16_t>(
      obj->marked & ~(HB_MARKED | HB_PINNED | HB_FORWARDED | HB_REMEMBERED |
                     HB_AGE_MASK | HB_OLD));
  dst->marked = static_cast<uint16_t>(keep | HB_OLD | kAgeOld | HB_MARKED |
                                     HB_FINALIZABLE | HB_FINALIZED);
  if (td.relocate_fixup) td.relocate_fixup(dst, obj);

  obj->marked |= HB_FORWARDED;
  obj->next = dst;

  if (td.traverse) {
    dst->marked |= HB_REMEMBERED;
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

void Heap::propagate() {
  while (!gray_.empty()) {
    GCObject* obj = gray_.back();
    gray_.pop_back();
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
    if (!holder || !(holder->marked & HB_REMEMBERED)) continue;
    if (holder_has_young_child(holder)) {
      trace_object(holder);
      keep.push_back(holder);
    } else {
      holder->marked &= static_cast<uint16_t>(~HB_REMEMBERED);
    }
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
    if ((holder->marked & HB_MARKED) && !(holder->marked & HB_FORWARDED)) {
      keep.push_back(holder);
    } else {
      holder->marked &= static_cast<uint16_t>(~HB_REMEMBERED);
    }
  }
  remembered_.swap(keep);
}

void Heap::finalizer_scan_cb(void* ctx, GCObject* obj) {
  auto* heap = static_cast<Heap*>(ctx);
  if (!obj) return;
  if (obj->marked & (HB_MARKED | HB_FORWARDED | HB_FINALIZED)) return;

  const TypeDescriptor& td = heap->type_of(obj->tt);
  if (!(td.flags & kTypeFinalizable)) return;
  (void)heap->resurrect_finalizer(obj);
}

void Heap::major_mark_young_cb(void* ctx, GCObject* obj) {
  auto* heap = static_cast<Heap*>(ctx);
  if (!obj) return;
  if (obj->marked & HB_PINNED) heap->mark_object(obj);
}

void Heap::destroy_young_cb(void* ctx, GCObject* obj) {
  auto* heap = static_cast<Heap*>(ctx);
  if (!obj) return;
  const TypeDescriptor& td = heap->type_of(obj->tt);
  if (td.free_payload) td.free_payload(*heap, obj);
}

void Heap::resurrect_old_finalizers() {
  for (GCObject* obj = old_.head(); obj; obj = obj->next) {
    if (obj->marked & (HB_MARKED | HB_FINALIZED)) continue;
    const TypeDescriptor& td = type_of(obj->tt);
    if (!(td.flags & kTypeFinalizable)) continue;
    obj->marked |= HB_MARKED | HB_FINALIZABLE | HB_FINALIZED;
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

    if (obj->marked & HB_FORWARDED) {
      *slot = v_ptrv(obj->next);
      continue;
    }

    bool alive = (obj->marked & HB_MARKED) != 0;
    if (!alive && phase_ == Phase::MinorMark && hb_is_old(obj)) alive = true;

    if (!alive) {
      *slot = VAL_NONE;
      if (hooks_.on_weak_clear) hooks_.on_weak_clear(hooks_.user, slot);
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
// 收集
// ===========================================================================
void Heap::safepoint() {
  assert_gc_allowed("safepoint");

  // Ctrl+C：信号处理器只置位；这里走常规错误路径（PylThrown）。
  if (InterruptSource::take()) raise_keyboard_interrupt();

  if (phase_ != Phase::Idle) return;

  const size_t used = young_.used_bytes();
  const size_t cap = young_.capacity_bytes();
  const bool threshold_hit = used >= minor_threshold_;
  const bool fill_hit = cap != 0 && used * 10u >= cap * 9u;
  if (threshold_hit || fill_hit) collect_minor(false);
}

void Heap::collect_minor(bool promote_all) {
  if (in_gc_) return;
  assert_gc_allowed("collect_minor");
  if (InterruptSource::take()) raise_keyboard_interrupt();

  in_gc_ = true;
  in_minor_ = true;
  promote_all_ = promote_all;
  phase_ = Phase::MinorMark;
  moved_bytes_ = 0;
  promoted_bytes_ = 0;

  gray_.clear();
  promoted_this_minor_.clear();
  weak_slots_.clear();
  final_queue_.clear();

  young_.begin_collection();

  // 1) 保守根：C 栈 + 寄存器 + 注册区间。只 Pin，不改写 C 栈。
  if (cfg_.conservative_stack) conservative_pin_current_stack(*this);
  for (const ConservativeRange& r : conservative_ranges_) {
    conservative_pin_range(*this, r.lo, r.hi);
  }

  // 2) 精确根 + 记忆集。
  trace_roots();
  trace_remembered();
  propagate();

  // 3) 终结器复活（未标记且 kTypeFinalizable）。
  young_.for_each_collect_object(&Heap::finalizer_scan_cb, this);
  propagate();

  // 4) 弱引用 / 清扫。
  process_weak_slots();
  young_.sweep(*this);

  // 5) 清掉 minor 期间在晋升对象上留下的标记位。
  for (GCObject* obj : promoted_this_minor_) {
    obj->marked &= static_cast<uint16_t>(~(HB_MARKED | HB_FORWARDED));
  }
  promoted_this_minor_.clear();

  young_.finish_collection();

  phase_ = Phase::Idle;
  in_gc_ = false;
  in_minor_ = false;
  promote_all_ = false;
  ++minor_count_;
  minor_threshold_ =
      cfg_.minor_threshold_bytes ? cfg_.minor_threshold_bytes : (256u * 1024u);

  // 6) 终结回调必须在 GC 状态复位之后：回调是用户代码，可分配/触发 GC；
  // 若在 in_gc_/phase 未复位时抛出，GC 会永久卡死（后续回收全部跳过）。
  drain_finalizers();
}

void Heap::collect_full() {
  if (in_gc_) return;
  assert_gc_allowed("collect_full");
  if (InterruptSource::take()) raise_keyboard_interrupt();

  // 阶段 1：年轻代全部晋升/钉住并清扫。之后 young 只剩 pinned 对象。
  collect_minor(true);

  // 阶段 2：老年代标记-清扫（不再搬 young；pinned 对象按根处理）。
  in_gc_ = true;
  phase_ = Phase::MajorMark;
  promote_all_ = true;
  gray_.clear();
  weak_slots_.clear();
  final_queue_.clear();

  if (cfg_.conservative_stack) {
    // 老年代对象逐个 malloc、非连续：先建地址区间索引，保守扫描才能把栈上的
    // 老对象指针纳入标记（否则 major 会回收仍被 C 栈引用的老对象）。
    old_.prepare_conservative_index();
    conservative_pin_current_stack(*this);
  }
  for (const ConservativeRange& r : conservative_ranges_) {
    conservative_pin_range(*this, r.lo, r.hi);
  }

  trace_roots();
  propagate();

  young_.for_each_object(&Heap::major_mark_young_cb, this);
  propagate();

  resurrect_old_finalizers();
  propagate();

  process_weak_slots();
  filter_remembered();

  old_.sweep(*this);
  young_.clear_marks();  // pinned 对象下一轮重新判断

  phase_ = Phase::Idle;
  in_gc_ = false;
  promote_all_ = false;
  ++major_count_;

  // 同 collect_minor：终结回调在状态复位后执行，回调抛出不得冻结 GC。
  drain_finalizers();
}

// ===========================================================================
// 写屏障
// ===========================================================================
void Heap::write_barrier(GCObject* holder, Value* slot, Value value) {
  if (!slot) return;
  *slot = value;

  if (!holder || !v_is_ptr(value)) return;
  if (!hb_is_old(holder)) return;

  GCObject* child = v_ptr(value);
  if (!child || !young_.owns(child)) return;
  if (holder->marked & HB_REMEMBERED) return;

  holder->marked |= HB_REMEMBERED;
  push_or_abort(remembered_, holder);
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

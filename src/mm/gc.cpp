#include "gc.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "../simd/simd.h"
#include "conservative.h"

namespace pyl::mm {
namespace {

// GC 内部元数据失败/异常的统一出口：半收集状态不可恢复，宁可直接终止。
[[noreturn]] void gc_metadata_abort(const char *what) {
    std::fprintf(stderr, "[pyl::mm] FATAL: %s\n", what ? what : "GC metadata failure");
    std::abort();
}

static uint64_t gc_pause_now_ns() noexcept {
    using namespace std::chrono;
    return (uint64_t)duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

struct ScopedPauseTimer {
    uint64_t start_ns;
    uint64_t *total;
    uint64_t *last;
    uint64_t *max;
    bool stopped;
    ScopedPauseTimer(uint64_t &t, uint64_t &l, uint64_t &m) noexcept
        : start_ns(gc_pause_now_ns()), total(&t), last(&l), max(&m), stopped(false) {}
    void stop() noexcept {
        if (stopped)
            return;
        stopped = true;
        const uint64_t now = gc_pause_now_ns();
        const uint64_t d = now >= start_ns ? now - start_ns : 0;
        *total += d;
        *last = d;
        if (d > *max)
            *max = d;
    }
    ~ScopedPauseTimer() noexcept { stop(); }
    ScopedPauseTimer(const ScopedPauseTimer &) = delete;
    ScopedPauseTimer &operator=(const ScopedPauseTimer &) = delete;
};

struct BarrierVerifyCtx {
    const Heap *heap;
    bool has_young;
};
static void barrier_verify_value(void *ud, Value *slot) noexcept {
    BarrierVerifyCtx *c = static_cast<BarrierVerifyCtx *>(ud);
    if (!slot || c->has_young || !v_is_ptr(*slot))
        return;
    GCObject *child = v_ptr(*slot);
    if (child && !hb_is_old(child))
        c->has_young = true;
}
static void barrier_verify_object(void *ud, GCObject **slot) noexcept {
    BarrierVerifyCtx *c = static_cast<BarrierVerifyCtx *>(ud);
    if (!slot || c->has_young || !*slot)
        return;
    if (!hb_is_old(*slot))
        c->has_young = true;
}

template <class T> void push_or_abort(std::vector<T> &v, T value) {
    try {
        v.push_back(value);
    } catch (...) {
        // GC 内部元数据扩容失败视为不可恢复：宁可直接终止，也不在半收集状态继续。
        gc_metadata_abort("out of memory growing GC metadata");
    }
}

template <class T> void reserve_or_abort(std::vector<T> &v, size_t n) {
    try {
        v.reserve(n);
    } catch (...) {
        gc_metadata_abort("out of memory reserving GC metadata");
    }
}

inline uint16_t epoch_bits(uint8_t epoch) noexcept { return static_cast<uint16_t>((epoch & 3u) << OBJ_EPOCH_SHIFT); }

inline bool is_gray(const GCObject *o) noexcept { return o && hb_color(o) == OBJ_GRAY; }
inline bool is_black(const GCObject *o) noexcept { return o && hb_color(o) == OBJ_BLACK; }
// 可进入 young-large 的类型：>阈值时落 OldSpace 大页，但未晋升前按 young 语义由 minor 清扫。
// 排除非移动/终结器/弱引用/协程原子重扫/外置载荷类型（mm 层不依赖引擎 TypeTag 枚举）。
inline bool young_large_flags_ok(uint32_t flags) noexcept {
    return (flags & (kTypeFinalizable | kTypeWeak | kTypeRetraceAtomic | kTypeHasPayload)) == 0;
}

} // namespace

// ===========================================================================
// 构造 / 销毁
// ===========================================================================
Heap::Heap(const Allocator &alloc, const HeapConfig &cfg)
    : alloc_(alloc.valid() ? alloc : default_allocator()), cfg_(cfg) {
    start_ns_ = gc_pause_now_ns();
    for (auto &d : types_) {
        d = TypeDescriptor{};
        d.flags = kTypeNonMoving;
    }
    minor_threshold_ = cfg_.minor_threshold_bytes ? cfg_.minor_threshold_bytes : (256u * 1024u);

    roots_.init(&alloc_, 64);
    young_.init(&alloc_, cfg_.initial_blocks ? cfg_.initial_blocks : (cfg_.disable_young ? 1u : 8u),
                cfg_.max_blocks ? cfg_.max_blocks : 16384u, cfg_.chunk_bytes);
    old_.init(&alloc_, cfg_.disable_young, cfg_.conservative_stack);

    gray_.reserve(1024);
    remembered_.reserve(256);
    promoted_this_minor_.reserve(256);
    weak_slots_.reserve(64);
    old_weak_.reserve(64);
    old_finalizable_.reserve(64);
    final_queue_.reserve(64);
    seen_interrupt_epoch_ = InterruptSource::epoch();
}

Heap::~Heap() { destroy_all(); }

void Heap::destroy_all() {
    if (destroyed_)
        return;
    destroyed_ = true;
    // 先释放所有对象的自有载荷（需要 type_table_），再释放 Immix 区段与根槽。
    young_.for_each_object(&Heap::destroy_young_cb, this);
    old_.destroy(*this);
    large_young_.clear();
    large_young_bytes_ = 0;
    old_weak_.clear();
    old_finalizable_.clear();
    dirty_chunks_.clear();
    last_dirty_holder_ = nullptr;
    last_dirty_bits_ = nullptr;
    young_.destroy();
    roots_.destroy();
}

void Heap::for_each_object(ObjectFn fn, void *ctx) const {
    if (!fn)
        return;
    young_.for_each_object(fn, ctx);
    for (GCObject *obj : large_young_)
        if (obj)
            fn(ctx, obj);
    old_.for_each_object(fn, ctx);
}

void Heap::for_each_young_object(ObjectFn fn, void *ctx) const {
    if (!fn)
        return;
    young_.for_each_object(fn, ctx);
    for (GCObject *obj : large_young_)
        if (obj)
            fn(ctx, obj);
}

// ===========================================================================
// 类型表
// ===========================================================================
void Heap::register_type(TypeTag tt, const TypeDescriptor &desc) noexcept {
    if (tt >= kTypeCount)
        return;
    types_[tt] = desc;
    if (desc.flags & kTypeWeak) {
        types_[tt].flags = (types_[tt].flags & ~kTypeMovable) | kTypeNonMoving;
    } else if ((desc.flags & (kTypeMovable | kTypeNonMoving)) == 0) {
        types_[tt].flags |= kTypeNonMoving;
    }
}

const TypeDescriptor &Heap::type_of(TypeTag tt) const noexcept { return types_[tt < kTypeCount ? tt : 0]; }

// ===========================================================================
// 分配
// ===========================================================================
// 老年代对象在“出生”时登记进记忆集（有子图才登记）。minor 的精确记忆集不再依赖
// “每轮把所有老对象重扫一遍”：创建/晋升/复活都从这里入集，minor 时按“是否仍有
// 幼年子对象”过滤出集。任何老→幼写路径必须经过 write_barrier 重新入集。
void Heap::register_remembered(GCObject *obj) noexcept {
    if (!obj || (obj->marked & OBJ_REMEMBERED))
        return;
    const TypeDescriptor &td = type_of(obj->tt);
    if (!td.traverse)
        return; // str/bytes 等无 GC 子图，不入集
    if (td.flags & kTypeRetraceAtomic)
        return; // 协程由 gc_rescan_coroutines_minor 统一扫描
    obj->marked |= OBJ_REMEMBERED;
    try {
        remembered_.push_back(obj);
    } catch (...) {
        remembered_overflow_ = true;
        return;
    }
    // 大容器：首次入集全块标脏（全表扫描一轮后转为按 dirty chunk 精确扫描）。
    if (dirty_eligible(obj))
        dirty_mark_all(obj);
}

bool Heap::dirty_eligible(const GCObject *obj) const noexcept {
    if (!obj)
        return false;
    const TypeDescriptor &td = type_of(obj->tt);
    return td.dirty_chunk_count && td.dirty_visit_chunk && td.dirty_chunk_count(obj) > 0;
}

void Heap::dirty_mark_all(GCObject *obj) {
    if (!obj)
        return;
    const TypeDescriptor &td = type_of(obj->tt);
    if (!td.dirty_chunk_count || !td.dirty_visit_chunk)
        return;
    const uint32_t chunks = td.dirty_chunk_count(obj);
    if (!chunks) {
        if (last_dirty_holder_ == obj) {
            last_dirty_holder_ = nullptr;
            last_dirty_bits_ = nullptr;
        }
        dirty_chunks_.erase(obj);
        obj->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
        return;
    }
    try {
        std::vector<uint64_t> &bits = dirty_chunks_[obj];
        const size_t words = (chunks + 63u) / 64u;
        bits.assign(words, ~uint64_t{0});
        const uint32_t rem = chunks & 63u;
        if (rem)
            bits[words - 1] = (uint64_t{1} << rem) - 1u;
        obj->flags |= OBJ_FLAG_DIRTY_TRACKED;
        last_dirty_holder_ = obj;
        last_dirty_bits_ = &bits;
    } catch (...) {
        // 脏块元数据 OOM：擦除条目，trace_remembered 自动回退全表扫描（不 abort 宿主）。
        if (last_dirty_holder_ == obj) {
            last_dirty_holder_ = nullptr;
            last_dirty_bits_ = nullptr;
        }
        dirty_chunks_.erase(obj);
        obj->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
    }
}

void Heap::dirty_mark_chunk(GCObject *obj, uint32_t chunk) {
    if (!obj)
        return;
    const TypeDescriptor &td = type_of(obj->tt);
    if (!td.dirty_chunk_count || !td.dirty_visit_chunk)
        return;
    const uint32_t chunks = td.dirty_chunk_count(obj);
    if (!chunks) {
        if (last_dirty_holder_ == obj) {
            last_dirty_holder_ = nullptr;
            last_dirty_bits_ = nullptr;
        }
        dirty_chunks_.erase(obj);
        obj->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
        return;
    }
    std::vector<uint64_t> *bits_ptr = nullptr;
    if (obj == last_dirty_holder_ && last_dirty_bits_) {
        bits_ptr = last_dirty_bits_;
    } else {
        auto it = dirty_chunks_.find(obj);
        if (it == dirty_chunks_.end()) {
            dirty_mark_all(obj); // 首次登记：未知历史槽位，保守全脏
            return;
        }
        bits_ptr = &it->second;
        last_dirty_holder_ = obj;
        last_dirty_bits_ = bits_ptr;
    }
    try {
        std::vector<uint64_t> &bits = *bits_ptr;
        const size_t need = (chunks + 63u) / 64u;
        if (bits.size() < need)
            bits.resize(need, ~uint64_t{0});
        if (chunk < chunks)
            bits[chunk >> 6] |= (uint64_t{1} << (chunk & 63u));
    } catch (...) {
        if (last_dirty_holder_ == obj) {
            last_dirty_holder_ = nullptr;
            last_dirty_bits_ = nullptr;
        }
        dirty_chunks_.erase(obj);
        obj->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
    }
}

void Heap::register_old_weak(GCObject *obj) noexcept {
    if (!obj)
        return;
    const TypeDescriptor &td = type_of(obj->tt);
    if (!(td.flags & kTypeWeak) || !td.traverse)
        return;
    push_or_abort(old_weak_, obj);
}

bool Heap::is_finalizer_candidate(const GCObject *obj) const noexcept {
    if (!obj)
        return false;
    if (obj->marked & OBJ_FINALIZABLE)
        return true;
    return (type_of(obj->tt).flags & kTypeFinalizable) != 0;
}

void Heap::register_old_finalizable(GCObject *obj) noexcept {
    if (!obj || !hb_is_old(obj))
        return;
    if (obj->marked & OBJ_FINALIZED)
        return; // 已入终结队列/已执行：不再参与复活扫描
    if (obj->flags & OBJ_FLAG_OLD_FINALIZABLE)
        return;
    // 终结资格存在动态面（实例 __del__、协程 CO_SUSPENDED、hooks_.is_finalizable）；
    // 候选表只负责收窄扫描面，真正复活仍由 resurrect_old_finalizers() 按完整谓词判定。
    obj->flags |= OBJ_FLAG_OLD_FINALIZABLE;
    push_or_abort(old_finalizable_, obj);
}

void Heap::note_old_finalizable(GCObject *obj) noexcept {
    if (!obj || !hb_is_old(obj))
        return;
    register_old_finalizable(obj);
}

void Heap::scan_old_finalizable_candidates() {
    old_.for_each_with_sweep_flag([this](GCObject *obj, bool in_sweep) {
        if (!obj || (obj->marked & OBJ_FINALIZED))
            return;
        if (phase_ == Phase::MajorSweep && in_sweep && !is_marked_major(obj))
            return;
        if (is_finalizer_candidate(obj) || (hooks_.is_finalizable && hooks_.is_finalizable(hooks_.user, obj))) {
            register_old_finalizable(obj);
        }
    });
}

void Heap::note_old_object_freed(GCObject *obj) noexcept {
    // 死老年代对象已在 atomic_finish() 进入 begin_sweep() 前按候选表压缩摘除；
    // 同步清理大容器脏块表条目（避免槽位复用后命中旧 holder 键）。
    if (obj && (obj->flags & OBJ_FLAG_DIRTY_TRACKED)) {
        if (last_dirty_holder_ == obj) {
            last_dirty_holder_ = nullptr;
            last_dirty_bits_ = nullptr;
        }
        dirty_chunks_.erase(obj);
    }
}

GCObject *Heap::allocate_impl(TypeTag tt, size_t size) noexcept {
    if (size < sizeof(GCObject))
        size = sizeof(GCObject);
    if (size > 0xFFFFFFFFu)
        return nullptr;
    size = align_up(size, kObjectAlign);
    if (size > 0xFFFFFFFFu)
        return nullptr;

    const TypeDescriptor &td = type_of(tt);
    // 增量 major 期间也允许年轻代分配：major 只清扫老年代，年轻代新对象（含 major
    // 窗口内新建的）不在本轮待扫链上；老到幼边由写屏障登记（精确记忆集）。
    // 注意老年代新对象不同：MajorPropagate 窗口内分配的 old 对象会进入
    // pages_，begin_sweep 会把当前 pages_ 快照到 sweep_pages_——它们参与本轮清扫，必须由写屏障
    // 或 atomic 根重扫保活（只有 MajorSweep 窗口内的新 old 才天然豁免）。
    // 强制老年代的只有：非移动/大对象/关闭年轻代（自定义分配器契约）。
    const bool nonmov = cfg_.disable_young || (td.flags & (kTypeNonMoving | kTypeLargeOnly)) != 0;
    const bool big = size > cfg_.large_object_threshold;
    const bool force_old = nonmov || big;
    const bool young_large =
        big && !nonmov && phase_ == Phase::Idle && young_large_flags_ok(td.flags) && size > kOldMaxClassBytes;

    GCObject *obj = nullptr;
    if (!force_old)
        obj = young_.allocate(tt, size);
    if (!obj)
        obj = old_.allocate(tt, size, true, young_large);
    if (!obj)
        return nullptr;

    bool old = hb_is_old(obj);
    if (young_large && old) {
        large_young_bytes_ += obj->size;
        bool tracked = false;
        try {
            large_young_.push_back(obj);
            tracked = true;
        } catch (...) {
            large_young_bytes_ -= obj->size;
            old_.mark_large_young(obj, false);
        }
        if (tracked) {
            obj->marked = static_cast<uint16_t>(current_white_ | OBJ_AGE_NEW);
            old = false;
            if (eval_breaker_hint_)
                *eval_breaker_hint_ = 1; // 大对象年轻代分配：让引擎检查 major 触发线
        }
    }
    uint16_t flags = static_cast<uint16_t>(current_white_ | (old ? (OBJ_OLD | OBJ_AGE_OLD) : OBJ_AGE_NEW));
    if (td.flags & kTypeFinalizable)
        flags |= OBJ_FINALIZABLE;
    obj->marked = flags;
    step_debt_ += size; // 增量 major 的分配债
    if (old && phase_ == Phase::MajorSweep)
        sweep_window_alloc_ += obj->size; // 清扫窗内出生的老对象豁免本轮：计入浮动垃圾
    alloc_bytes_total_ += obj->size;
    if (old) {
        register_remembered(obj); // 出生即老：先入集，首个 minor 再按子图过滤
        register_old_weak(obj);
        if (is_finalizer_candidate(obj))
            register_old_finalizable(obj);
        if (eval_breaker_hint_)
            *eval_breaker_hint_ = 1;
    }
    return obj;
}

GCObject *Heap::allocate(TypeTag tt, size_t size) {
    GCObject *obj = allocate_impl(tt, size);
    if (!obj)
        raise_memory_error(size);
    return obj;
}

GCObject *Heap::allocate_old(TypeTag tt, size_t size) {
    if (size < sizeof(GCObject))
        size = sizeof(GCObject);
    if (size > 0xFFFFFFFFu)
        raise_memory_error(size);
    size = align_up(size, kObjectAlign);
    if (size > 0xFFFFFFFFu)
        raise_memory_error(size);

    GCObject *obj = old_.allocate(tt, size);
    if (!obj)
        raise_memory_error(size);

    const TypeDescriptor &td = type_of(tt);
    uint16_t flags = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
    if (td.flags & kTypeFinalizable)
        flags |= OBJ_FINALIZABLE;
    obj->marked = flags;
    step_debt_ += size;
    if (phase_ == Phase::MajorSweep)
        sweep_window_alloc_ += obj->size;
    alloc_bytes_total_ += obj->size;
    register_remembered(obj);
    register_old_weak(obj);
    if (is_finalizer_candidate(obj))
        register_old_finalizable(obj);
    if (eval_breaker_hint_)
        *eval_breaker_hint_ = 1;
    return obj;
}

GCObject *Heap::allocate_nozero_impl(TypeTag tt, size_t size) noexcept {
    if (size < sizeof(GCObject))
        size = sizeof(GCObject);
    if (size > 0xFFFFFFFFu)
        return nullptr;
    size = align_up(size, kObjectAlign);
    if (size > 0xFFFFFFFFu)
        return nullptr;
    const TypeDescriptor &td = type_of(tt);
    const bool nonmov = cfg_.disable_young || (td.flags & (kTypeNonMoving | kTypeLargeOnly)) != 0;
    const bool big = size > cfg_.large_object_threshold;
    const bool force_old = nonmov || big;
    if (!force_old) {
        GCObject *obj = young_.allocate(tt, size, false);
        bool old = false;
        if (!obj) {
            obj = old_.allocate(tt, size, false);
            if (!obj)
                return nullptr;
            old = true;
        }
        uint16_t flags = static_cast<uint16_t>(current_white_ | (old ? (OBJ_OLD | OBJ_AGE_OLD) : OBJ_AGE_NEW));
        if (td.flags & kTypeFinalizable)
            flags |= OBJ_FINALIZABLE;
        obj->flags = 0;
        obj->marked = flags;
        step_debt_ += size;
        if (old && phase_ == Phase::MajorSweep)
            sweep_window_alloc_ += obj->size;
        alloc_bytes_total_ += obj->size;
        if (old) {
            register_remembered(obj);
            register_old_weak(obj);
            if (is_finalizer_candidate(obj))
                register_old_finalizable(obj);
            if (eval_breaker_hint_)
                *eval_breaker_hint_ = 1;
        }
        return obj;
    }
    const bool young_large =
        big && !nonmov && phase_ == Phase::Idle && young_large_flags_ok(td.flags) && size > kOldMaxClassBytes;
    GCObject *obj = old_.allocate(tt, size, false, young_large); // 免清零：调用方立即完整覆写
    if (!obj)
        return nullptr;
    if (young_large) {
        obj->flags = 0;
        obj->marked = static_cast<uint16_t>(current_white_ | OBJ_AGE_NEW);
        large_young_bytes_ += obj->size;
        bool tracked = false;
        try {
            large_young_.push_back(obj);
            tracked = true;
        } catch (...) {
            large_young_bytes_ -= obj->size;
            old_.mark_large_young(obj, false);
        }
        if (tracked) {
            step_debt_ += size;
            alloc_bytes_total_ += obj->size;
            if (eval_breaker_hint_)
                *eval_breaker_hint_ = 1;
            return obj;
        }
        obj->marked = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
    }
    uint16_t flags = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
    if (td.flags & kTypeFinalizable)
        flags |= OBJ_FINALIZABLE;
    obj->flags = 0; // 免清零路径：未登记标志位必须为 0（正常路径由 allocator memset 保证）
    obj->marked = flags;
    step_debt_ += size;
    if (phase_ == Phase::MajorSweep)
        sweep_window_alloc_ += obj->size;
    alloc_bytes_total_ += obj->size;
    register_remembered(obj);
    register_old_weak(obj);
    if (is_finalizer_candidate(obj))
        register_old_finalizable(obj);
    if (eval_breaker_hint_)
        *eval_breaker_hint_ = 1;
    return obj;
}

GCObject *Heap::try_allocate_old(TypeTag tt, size_t size) noexcept {
    if (size < sizeof(GCObject))
        size = sizeof(GCObject);
    if (size > 0xFFFFFFFFu)
        return nullptr;
    size = align_up(size, kObjectAlign);
    if (size > 0xFFFFFFFFu)
        return nullptr;
    GCObject *obj = old_.allocate(tt, size);
    if (!obj)
        return nullptr;
    const TypeDescriptor &td = type_of(tt);
    uint16_t flags = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
    if (td.flags & kTypeFinalizable)
        flags |= OBJ_FINALIZABLE;
    obj->marked = flags;
    step_debt_ += size;
    if (phase_ == Phase::MajorSweep)
        sweep_window_alloc_ += obj->size;
    alloc_bytes_total_ += obj->size;
    register_remembered(obj);
    register_old_weak(obj);
    if (is_finalizer_candidate(obj))
        register_old_finalizable(obj);
    if (eval_breaker_hint_)
        *eval_breaker_hint_ = 1;
    return obj;
}

// ===========================================================================
// 根
// ===========================================================================
uint32_t Heap::push_root(Value v) {
    const uint32_t idx = roots_.push(v);
    if (idx == kNoRootIndex)
        raise_memory_error(sizeof(Value));
    return idx;
}

void Heap::add_global_root(Value *slot) {
    if (!slot)
        return;
    push_or_abort(global_roots_, slot);
}

void Heap::add_conservative_range(void *lo, void *hi) {
    if (!lo || !hi || lo >= hi)
        return;
    if (!old_.prepare_conservative_index()) {
        raise_memory_error(0);
    }
    push_or_abort(conservative_ranges_, ConservativeRange{lo, hi});
}

void Heap::remove_conservative_range(const void *lo, const void *hi) noexcept {
    for (size_t i = conservative_ranges_.size(); i > 0; --i) {
        const ConservativeRange &r = conservative_ranges_[i - 1];
        if (r.lo == lo && r.hi == hi) {
            conservative_ranges_[i - 1] = conservative_ranges_.back();
            conservative_ranges_.pop_back();
            return;
        }
    }
}

// ===========================================================================
// 错误
// ===========================================================================
Value Heap::make_exception(ExceptionKind kind, const char *message) {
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

void Heap::assert_gc_allowed(const char *site) const {
#if defined(PYLUA_APICHECK)
    if (no_gc_depth_ != 0) {
        std::fprintf(stderr, "[pyl::mm] FATAL: GC/reentry at %s inside NoGCGuard (depth=%u)\n", site ? site : "?",
                     no_gc_depth_);
        std::abort();
    }
#else
    (void)site;
#endif
}

// ===========================================================================
// 标记 / 搬迁（三色 + epoch）
// ===========================================================================
bool Heap::is_marked_major(const GCObject *o) const noexcept {
    return o && hb_color(o) == OBJ_BLACK && (o->marked & OBJ_EPOCH_MASK) == epoch_bits(mark_epoch_);
}

void Heap::revive_in_sweep(GCObject *obj) noexcept {
    if (!obj || phase_ != Phase::MajorSweep)
        return;
    // 已在 head_ 上的幸存/清扫期新建对象本轮按 current_white_ 白保存，天然豁免清扫；
    // 已是本轮黑的对象也无需改写。只有待扫链上的旧白死候选需要盖本轮黑标记。
    // 无条件标黑会把白对象写成"旧纪元黑"，下一轮 major 被写屏障/弱处理误当活对象（审计-16 C2）。
    if (hb_color(obj) == current_white_ || is_marked_major(obj))
        return;
    obj->marked = static_cast<uint16_t>((obj->marked & static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_EPOCH_MASK))) |
                                        OBJ_BLACK | epoch_bits(mark_epoch_));
}

void Heap::mark_object(GCObject *obj) {
    if (!obj)
        return;
    // 防御：转发条目不是对象——沿 Next 指针改标存活副本（它在搬迁时已入灰，这里通常直接命中返回）。
    if (hb_is_forwarded(obj))
        obj = hb_get_forward(obj);
    // 只有标记期（minor mark / 增量 major propagate+atomic）才能置灰入队列。
    // Idle 无收集上下文；MajorSweep 已过标记期，此时置灰的对象不会被传播，跨轮留下
    // 旧灰节点（审计-16 C1）。
    if (phase_ == Phase::Idle || phase_ == Phase::MajorSweep)
        return;
    const bool major = phase_ == Phase::MajorPropagate || phase_ == Phase::MajorAtomic;
    if (!major && in_minor_ && hb_is_old(obj))
        return; // 分代 minor：OLD 子图不追
    if (is_gray(obj) && (!major || (obj->marked & OBJ_EPOCH_MASK) == epoch_bits(mark_epoch_)))
        return;
    if (is_black(obj)) {
        if (!major || (obj->marked & OBJ_EPOCH_MASK) == epoch_bits(mark_epoch_))
            return;
    }
    const uint16_t epoch = major ? epoch_bits(mark_epoch_) : static_cast<uint16_t>(obj->marked & OBJ_EPOCH_MASK);
    obj->marked = static_cast<uint16_t>((obj->marked & ~(OBJ_COLOR_MASK | OBJ_EPOCH_MASK)) | OBJ_GRAY | epoch);
    push_gray(obj);
}

void Heap::mark_value(Value *slot) {
    if (!slot)
        return;
    const Value v = *slot;
    if (!v_is_ptr(v))
        return;

    GCObject *obj = v_ptr(v);
    if (!obj)
        return;

    // 先判转发：转发条目（tt == T_FORWARD）的 flags/marked/size 已被 Next 指针覆盖，不能再读。
    if (hb_is_forwarded(obj)) {
        *slot = v_ptrv(hb_get_forward(obj));
        return;
    }

    // 老年代：minor 不标记；major 正常标记（先判 OBJ_OLD 避免高频 young_.owns 查表）。
    if (hb_is_old(obj)) {
        if (phase_ == Phase::MinorMark)
            return;
        mark_object(obj);
        return;
    }

    if (ImmixBlock *blk = young_.block_of(obj)) {
        if (phase_ == Phase::MinorMark && !no_move_ && !(obj->marked & OBJ_PINNED) && !(obj->flags & OBJ_FLAG_FIXED)) {
            GCObject *moved = evacuate(obj, blk);
            *slot = v_ptrv(moved);
            obj = moved;
        }
        mark_object(obj);
        return;
    }

    mark_object(obj);
}

void Heap::mark_object_slot(GCObject **slot) {
    if (!slot || !*slot)
        return;
    GCObject *obj = *slot;

    // 先判转发（同 mark_value）：转发条目的其余头字段不可读。
    if (hb_is_forwarded(obj)) {
        *slot = hb_get_forward(obj);
        return;
    }

    // 老年代：minor 不标记；major 正常标记（先判 OBJ_OLD 避免高频 young_.owns 查表）。
    if (hb_is_old(obj)) {
        if (phase_ == Phase::MinorMark)
            return;
        mark_object(obj);
        return;
    }

    if (ImmixBlock *blk = young_.block_of(obj)) {
        if (phase_ == Phase::MinorMark && !no_move_ && !(obj->marked & OBJ_PINNED) && !(obj->flags & OBJ_FLAG_FIXED)) {
            GCObject *moved = evacuate(obj, blk);
            *slot = moved;
            obj = moved;
        }
        mark_object(obj);
        return;
    }

    mark_object(obj);
}

void Heap::note_weak_slot(Value *slot) {
    if (!slot)
        return;
    push_or_abort(weak_slots_, slot);
}

bool Heap::try_pin_conservative(uintptr_t word) noexcept {
    if (word == 0)
        return false;
    // 栈上既可能是裸地址，也可能是 NaN-boxed Value（TAG_PTR）。引擎侧契约要求
    // Value 局部显式挂根，cfg_.conservative_unpack_values=false 时只认裸地址。
    const void *p;
    if (cfg_.conservative_unpack_values && v_is_ptr(static_cast<Value>(word))) {
        p = static_cast<const void *>(v_ptr(static_cast<Value>(word)));
    } else {
        p = reinterpret_cast<const void *>(word);
    }

    if (young_.owns(p)) {
        GCObject *obj = young_.object_start_for(p);
        if (!obj)
            return false;
        if (hb_is_forwarded(obj)) {
            // 加固（不依赖"保守扫描先于搬迁"的顺序）：命中的是已转发的旧副本时，钉住并标记
            // 存活副本，不把旧副本所在的行标成 LIVE。已晋升到老年代的副本不搬、无需 pin。
            obj = hb_get_forward(obj);
            if (hb_is_old(obj)) {
                mark_object(obj);
                return true;
            }
        }

        if ((phase_ == Phase::MinorMark || phase_ == Phase::Idle) && !(obj->marked & OBJ_PINNED)) {
            obj->marked |= OBJ_PINNED;
            young_.note_pinned();
        }
        young_.mark_lines(obj);
        mark_object(obj); // push_or_abort：不会抛
        return true;
    }

    // young-large：物理上位于 OldSpace 大页但按 young 语义参与 minor 清扫；仅 C 栈裸指针引用时也须标活。
    if (phase_ == Phase::MinorMark && !large_young_.empty()) {
        if (GCObject *obj = old_.young_large_object_for(p)) {
            mark_object(obj); // push_or_abort：不会抛
            return true;
        }
    }

    // 老年代非移动：MajorAtomic 阶段把栈上命中的对象标活即可（不搬、无需 pin）。
    if (phase_ == Phase::MajorAtomic) {
        if (GCObject *obj = old_.object_start_for(p)) {
            mark_object(obj);
            return true;
        }
    }
    return false;
}

GCObject *Heap::evacuate(GCObject *obj, ImmixBlock *blk) {
    if (!obj)
        return nullptr;
    // 必须最先判：转发条目的 marked/flags 已是地址字节，下面的 PINNED/FIXED 判定对它无意义。
    if (hb_is_forwarded(obj))
        return hb_get_forward(obj);
    if ((obj->marked & OBJ_PINNED) || (obj->flags & OBJ_FLAG_FIXED)) {
        young_.mark_lines(obj);
        return obj;
    }

    // 防御：已经在搬迁目标块里的对象（本轮已完成复制）绝不能再复制一次。
    if (!blk)
        blk = young_.block_of(obj);
    if (blk && (blk->flags & kBlockEvac)) {
        young_.mark_lines(obj);
        return obj;
    }

    const TypeDescriptor &td = type_of(obj->tt);
    // promote_after_minors=N：第 N 次 minor 时晋升（年龄级 = N-1，1..3 封顶）。
    uint32_t need_age = cfg_.promote_after_minors > 1 ? cfg_.promote_after_minors - 1u : 0u;
    if (need_age > 3u)
        need_age = 3u;
    const uint32_t age_level = (static_cast<uint32_t>(obj->marked & OBJ_AGE_MASK)) >> OBJ_AGE_SHIFT;
    const bool promote = promote_all_ || age_level >= need_age;

    GCObject *dst = nullptr;
    if (promote)
        dst = old_.allocate(obj->tt, obj->size, false);
    if (!dst)
        dst = young_.allocate_evac(obj->tt, obj->size, false);
    if (!dst && !promote)
        dst = old_.allocate(obj->tt, obj->size, false);

    if (!dst) {
        // to-space/老年代都满：退化为原地钉住。正确性优先，下一轮再搬。
        obj->marked |= OBJ_PINNED;
        young_.mark_lines(obj);
        young_.note_pinned();
        return obj;
    }

    const bool promoted = hb_is_old(dst);
    std::memcpy(dst, obj, obj->size);

    const uint16_t keep =
        static_cast<uint16_t>(obj->marked & ~(OBJ_COLOR_MASK | OBJ_AGE_MASK | OBJ_OLD | OBJ_REMEMBERED |
                                              OBJ_PINNED | OBJ_EPOCH_MASK));
    uint32_t next_level = age_level + 1u;
    if (next_level > 3u)
        next_level = 3u;
    const uint16_t next_age = static_cast<uint16_t>(next_level << OBJ_AGE_SHIFT);
    dst->marked = static_cast<uint16_t>(keep | OBJ_GRAY | epoch_bits(mark_epoch_) |
                                        (promoted ? static_cast<uint16_t>(OBJ_OLD | OBJ_AGE_OLD) : next_age));

    copy_bytes_total_ += obj->size;
    if (promoted) {
        promoted_bytes_ += obj->size;
        promote_bytes_total_ += obj->size;
        push_or_abort(promoted_this_minor_, dst);
        // 晋升对象可能指向年轻子对象；先入记忆集，下一轮按“是否仍有幼年子对象”过滤。
        register_remembered(dst);
        register_old_weak(dst);
        if (is_finalizer_candidate(dst) || (hooks_.is_finalizable && hooks_.is_finalizable(hooks_.user, dst))) {
            register_old_finalizable(dst);
        }
    } else {
        moved_bytes_ += obj->size;
    }

    if (td.relocate_fixup)
        td.relocate_fixup(dst, obj);
    if (hooks_.on_object_moved)
        hooks_.on_object_moved(hooks_.user, obj, dst);

    // 顺序约束：转发条目会覆盖旧副本的整个头（含 size），必须在上面两个还要读旧副本的钩子之后写；
    // 写之前先把旧副本从年轻代账上扣除（条目不再保留 size，sweep 无从扣账）。
    young_.note_forwarded(obj->size);
    hb_set_forward(obj, dst);

    push_gray(dst);
    return dst;
}

GCObject *Heap::resurrect_finalizer(GCObject *obj) {
    // 先判转发：已复制的旧副本不能再当对象读（其头已是转发条目）。
    if (!obj || hb_is_forwarded(obj) || (obj->marked & OBJ_FINALIZED))
        return obj;

    const TypeDescriptor &td = type_of(obj->tt);
    const bool stay_in_place = no_move_ || ((obj->flags & OBJ_FLAG_FIXED) != 0);
    GCObject *dst = stay_in_place ? nullptr : old_.allocate(obj->tt, obj->size, false);

    if (!dst) {
        // 老年代分配失败：原地钉住保活，队列仍登记（调用方必须尽快挂根）。
        obj->marked |= OBJ_PINNED | OBJ_FINALIZABLE | OBJ_FINALIZED;
        young_.mark_lines(obj);
        young_.note_pinned();
        mark_object(obj);
        push_or_abort(final_queue_, v_ptrv(obj));
        return obj;
    }

    std::memcpy(dst, obj, obj->size);
    dst->flags &= static_cast<uint8_t>(~OBJ_FLAG_OLD_FINALIZABLE); // 已复活副本不再入候选表
    const uint16_t keep =
        static_cast<uint16_t>(obj->marked & ~(OBJ_COLOR_MASK | OBJ_AGE_MASK | OBJ_OLD | OBJ_REMEMBERED |
                                              OBJ_PINNED | OBJ_EPOCH_MASK));
    dst->marked = static_cast<uint16_t>(keep | OBJ_GRAY | epoch_bits(mark_epoch_) | OBJ_OLD | OBJ_AGE_OLD |
                                        OBJ_FINALIZABLE | OBJ_FINALIZED);
    if (td.relocate_fixup)
        td.relocate_fixup(dst, obj);
    if (hooks_.on_object_moved)
        hooks_.on_object_moved(hooks_.user, obj, dst);

    // 顺序约束同 evacuate：转发条目覆盖旧副本整个头，必须在上面两个钩子之后写；先扣账。
    young_.note_forwarded(obj->size);
    hb_set_forward(obj, dst);

    if (td.traverse) {
        register_remembered(dst); // 复活副本先入集，首个 minor 再按子图过滤
    }
    register_old_weak(dst);
    push_or_abort(promoted_this_minor_, dst);
    push_gray(dst);
    push_or_abort(final_queue_, v_ptrv(dst));
    return dst;
}

// ===========================================================================
// 遍历
// ===========================================================================
void Heap::visit_value_cb(void *ctx, Value *slot) {
    Heap *h = static_cast<Heap *>(ctx);
    h->traced_slot_bytes_ += sizeof(Value);
    h->mark_value(slot);
}

void Heap::visit_object_cb(void *ctx, GCObject **slot) {
    Heap *h = static_cast<Heap *>(ctx);
    h->traced_slot_bytes_ += sizeof(GCObject *);
    h->mark_object_slot(slot);
}

void Heap::visit_values_cb(void *ctx, Value *slots, uint32_t count) {
    Heap *h = static_cast<Heap *>(ctx);
    h->traced_slot_bytes_ += static_cast<size_t>(count) * sizeof(Value);
    if (count < 16) {
        for (uint32_t i = 0; i < count; ++i) {
            if (v_is_ptr(slots[i]))
                h->mark_value(&slots[i]);
        }
        return;
    }
    constexpr uint32_t kChunk = 128;
    uint32_t idx[kChunk];
    for (uint32_t base = 0; base < count; base += kChunk) {
        const uint32_t n = (count - base < kChunk) ? (count - base) : kChunk;
        const size_t hits = ::pyl::simd::scan_tagged_ptrs(
            slots + base, n, ~box::PAYLOAD, box::TAG_PTR << 48, idx, kChunk);
        for (size_t k = 0; k < hits; ++k)
            h->mark_value(&slots[base + idx[k]]);
    }
}

void Heap::trace_roots() {
    SlotVisitor visitor{this, &Heap::visit_value_cb, &Heap::visit_object_cb, &Heap::visit_values_cb};

    roots_.trace(visitor);

    for (Value *slot : global_roots_) {
        if (slot)
            mark_value(slot);
    }

    // 挂起异常是 GC 根（异常实例可能是年轻代对象）。
    if (errors_.has_pending())
        mark_value(errors_.pending_slot());

    // 待 drain 的终结器值：回调抛错后会跨回收保留，必须作为根。
    for (Value &v : final_queue_)
        mark_value(&v);

    if (hooks_.trace_extra_roots) {
        hooks_.trace_extra_roots(hooks_.user, visitor);
    }
}

void Heap::trace_object(GCObject *obj) {
    if (!obj)
        return;
    if (hb_is_forwarded(obj)) // 防御：转发条目不是对象（新副本入灰时已单独压栈）
        return;
    const TypeDescriptor &td = type_of(obj->tt);
    if (!td.traverse)
        return;
    SlotVisitor visitor{this, &Heap::visit_value_cb, &Heap::visit_object_cb, &Heap::visit_values_cb};
    td.traverse(*this, obj, visitor);
}

void Heap::push_gray(GCObject *obj) noexcept {
    try {
        gray_.push_back(obj);
    } catch (...) {
        gray_overflow_ = true;
        if (obj)
            obj->marked = static_cast<uint16_t>((obj->marked & ~OBJ_COLOR_MASK) | OBJ_GRAY);
    }
}

namespace {
struct DrainGrayCtx {
    Heap *heap;
    bool major;
    uint16_t epoch_mask;
    bool progressed;
};
} // namespace

void Heap::drain_gray_cb(void *ud, GCObject *obj) {
    DrainGrayCtx *c = static_cast<DrainGrayCtx *>(ud);
    if (!obj || hb_is_forwarded(obj) || !is_gray(obj))
        return;
    if (c->major && (obj->marked & OBJ_EPOCH_MASK) != c->epoch_mask)
        return;
    obj->marked = static_cast<uint16_t>((obj->marked & ~OBJ_COLOR_MASK) | OBJ_BLACK);
    c->heap->trace_object(obj);
    c->progressed = true;
}

void Heap::drain_gray_overflow() {
    const bool major = phase_ == Phase::MajorPropagate || phase_ == Phase::MajorAtomic;
    const uint16_t ep = epoch_bits(mark_epoch_);
    while (gray_overflow_ || !gray_.empty()) {
        while (!gray_.empty()) {
            GCObject *obj = gray_.back();
            gray_.pop_back();
            if (hb_is_forwarded(obj))
                continue;
            obj->marked = static_cast<uint16_t>((obj->marked & ~OBJ_COLOR_MASK) | OBJ_BLACK);
            trace_object(obj);
        }
        if (!gray_overflow_)
            break;
        gray_overflow_ = false;
        DrainGrayCtx ctx{this, major, ep, false};
        young_.for_each_object(&Heap::drain_gray_cb, &ctx);
        for (GCObject *obj : large_young_)
            if (obj)
                Heap::drain_gray_cb(&ctx, obj);
        if (major) {
            old_.for_each([&](GCObject *obj) { Heap::drain_gray_cb(&ctx, obj); });
        }
        if (!ctx.progressed && gray_.empty() && !gray_overflow_)
            break;
    }
}

void Heap::propagate(size_t budget_bytes) {
    size_t scanned = 0;
    while (!gray_.empty()) {
        if (scanned >= budget_bytes && scanned != 0)
            break;
        GCObject *obj = gray_.back();
        gray_.pop_back();
        if (hb_is_forwarded(obj))
            continue;
        obj->marked = static_cast<uint16_t>((obj->marked & ~OBJ_COLOR_MASK) | OBJ_BLACK);
        traced_slot_bytes_ = 0;
        trace_object(obj);
        scanned += obj->size + traced_slot_bytes_;
    }
    if (gray_.empty() && gray_overflow_ && (scanned < budget_bytes || budget_bytes == SIZE_MAX))
        drain_gray_overflow();
}

void Heap::trace_remembered(bool in_major_sweep) {
    // trace_object() 可能因晋升把新 holder 追加进 remembered_；
    // 先把旧集合换出，避免遍历 vector 时 realloc 造成迭代器失效。
    std::vector<GCObject *> pending;
    pending.swap(remembered_);

    std::vector<GCObject *> keep;
    reserve_or_abort(keep, pending.size() + remembered_.size());

    struct TraceRemCtx {
        Heap *heap;
        bool has_young;
    };
    auto visit_rem_val = [](void *p, Value *slot) noexcept {
        if (!slot)
            return;
        TraceRemCtx *ctx = static_cast<TraceRemCtx *>(p);
        ctx->heap->mark_value(slot);
        if (!ctx->has_young && v_is_ptr(*slot)) {
            GCObject *child = v_ptr(*slot);
            if (child && !hb_is_old(child))
                ctx->has_young = true;
        }
    };
    auto visit_rem_obj = [](void *p, GCObject **slot) noexcept {
        if (!slot)
            return;
        TraceRemCtx *ctx = static_cast<TraceRemCtx *>(p);
        ctx->heap->mark_object_slot(slot);
        if (!ctx->has_young && *slot && !hb_is_old(*slot))
            ctx->has_young = true;
    };
    auto visit_rem_vals = [](void *p, Value *slots, uint32_t count) noexcept {
        if (!slots || count == 0)
            return;
        TraceRemCtx *ctx = static_cast<TraceRemCtx *>(p);
        Heap *h = ctx->heap;
        constexpr uint32_t kChunk = 256;
        uint32_t idx[kChunk];
        for (uint32_t base = 0; base < count; base += kChunk) {
            const uint32_t n = (count - base < kChunk) ? (count - base) : kChunk;
            const size_t hits = ::pyl::simd::scan_tagged_ptrs(
                slots + base, n, ~box::PAYLOAD, box::TAG_PTR << 48, idx, kChunk);
            for (size_t k = 0; k < hits; ++k) {
                Value *slot = &slots[base + idx[k]];
                h->mark_value(slot);
                if (!ctx->has_young && v_is_ptr(*slot)) {
                    GCObject *child = v_ptr(*slot);
                    if (child && !hb_is_old(child))
                        ctx->has_young = true;
                }
            }
        }
    };

    if (remembered_overflow_) {
        remembered_overflow_ = false;
        dirty_chunks_.clear();
        last_dirty_holder_ = nullptr;
        last_dirty_bits_ = nullptr;
        old_.for_each_with_sweep_flag([&](GCObject *holder, bool in_sweep) {
            if (!holder)
                return;
            holder->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
            if (in_major_sweep && in_sweep && !is_marked_major(holder))
                return;
            const TypeDescriptor &td = type_of(holder->tt);
            if (!td.traverse || (td.flags & kTypeRetraceAtomic))
                return;
            TraceRemCtx ctx{this, false};
            SlotVisitor visitor{&ctx, visit_rem_val, visit_rem_obj, visit_rem_vals};
            td.traverse(*this, holder, visitor);
            if (ctx.has_young) {
                holder->marked |= OBJ_REMEMBERED;
                push_or_abort(keep, holder);
            } else {
                holder->marked &= static_cast<uint16_t>(~OBJ_REMEMBERED);
            }
        });
        for (GCObject *holder : remembered_)
            push_or_abort(keep, holder);
        remembered_.swap(keep);
        return;
    }

    for (GCObject *holder : pending) {
        if (!holder || !(holder->marked & OBJ_REMEMBERED))
            continue;
        // 单趟精确记忆集：遍历槽位同时标/搬并检测是否仍持有幼年子对象，避免双倍遍历。
        const TypeDescriptor &td = type_of(holder->tt);
        if (!td.traverse) {
            holder->marked &= static_cast<uint16_t>(~OBJ_REMEMBERED);
            continue;
        }
        TraceRemCtx ctx{this, false};
        SlotVisitor visitor{&ctx, visit_rem_val, visit_rem_obj, visit_rem_vals};
        auto dit = ((holder->flags & OBJ_FLAG_DIRTY_TRACKED) && td.dirty_chunk_count && td.dirty_visit_chunk)
                       ? dirty_chunks_.find(holder)
                       : dirty_chunks_.end();
        if (dit != dirty_chunks_.end()) {
            const uint32_t chunks = td.dirty_chunk_count(holder);
            if (!chunks) {
                // 容器已缩到阈值以下（或清空）：撤掉脏块表，退回全量 traverse（不能直接清 remembered，
                // 小容器里仍可能持有幼年子对象）。
                if (last_dirty_holder_ == holder) {
                    last_dirty_holder_ = nullptr;
                    last_dirty_bits_ = nullptr;
                }
                dirty_chunks_.erase(dit);
                holder->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
            } else {
                std::vector<uint64_t> &bits = dit->second;
                const size_t need = (chunks + 63u) / 64u;
                bool resize_ok = true;
                if (bits.size() < need) {
                    try {
                        bits.resize(need, ~uint64_t{0});
                    } catch (...) {
                        resize_ok = false;
                        if (last_dirty_holder_ == holder) {
                            last_dirty_holder_ = nullptr;
                            last_dirty_bits_ = nullptr;
                        }
                        dirty_chunks_.erase(dit);
                        holder->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
                    }
                }
                if (resize_ok) {
                    bool any_young = false;
                    for (size_t wi = 0; wi < bits.size(); ++wi) {
                        uint64_t w = bits[wi];
                        while (w) {
                            const uint32_t b = mm_ctz64(w);
                            w &= w - 1u;
                            const uint64_t bit = uint64_t{1} << b;
                            bits[wi] &= ~bit;
                            const uint32_t chunk = (uint32_t)(wi * 64 + b);
                            if (chunk >= chunks)
                                continue;
                            TraceRemCtx cctx{this, false};
                            SlotVisitor cvisitor{&cctx, visit_rem_val, visit_rem_obj, visit_rem_vals};
                            td.dirty_visit_chunk(*this, holder, cvisitor, chunk);
                            dirty_chunk_scans_++;
                            if (cctx.has_young) {
                                bits[wi] |= bit;
                                any_young = true;
                            }
                        }
                    }
                    if (any_young) {
                        push_or_abort(keep, holder);
                    } else {
                        holder->marked &= static_cast<uint16_t>(~OBJ_REMEMBERED);
                        // 保留已清零的脏块位图（不 erase）：下次仅新写槽块置脏，避免又退化为全表扫描。
                    }
                    continue;
                }
            }
        }
        td.traverse(*this, holder, visitor);
        if (ctx.has_young) {
            if (!(holder->flags & OBJ_FLAG_DIRTY_TRACKED) && dirty_eligible(holder))
                dirty_mark_all(holder);
            push_or_abort(keep, holder);
        } else {
            holder->marked &= static_cast<uint16_t>(~OBJ_REMEMBERED);
        }
    }

    // 本轮晋升过程中新登记的 holder：子对象已经由灰栈处理，下一轮再扫/过滤。
    for (GCObject *holder : remembered_)
        push_or_abort(keep, holder);

    remembered_.swap(keep);
}

void Heap::filter_remembered() {
    std::vector<GCObject *> keep;
    reserve_or_abort(keep, remembered_.size());

    for (GCObject *holder : remembered_) {
        if (!holder)
            continue;
        if (hb_is_forwarded(holder))
            continue; // 防御：转发条目不可读写（remembered_ 只含老对象，正常走不到）
        if (is_marked_major(holder)) {
            push_or_abort(keep, holder);
        } else {
            holder->marked &= static_cast<uint16_t>(~OBJ_REMEMBERED);
        }
    }
    remembered_.swap(keep);
}

// 调试校验（PYLUA_GC_VERIFY_BARRIERS=1）：minor 收尾后，所有仍含年轻子对象的
// 老年代 holder 必须已置 OBJ_REMEMBERED 且在 remembered_ 中；违例直接报错并 abort。
void Heap::verify_barriers() {
    std::unordered_set<GCObject *> rem;
    try {
        rem.reserve(remembered_.size() * 2 + 16);
        for (GCObject *o : remembered_)
            if (o)
                rem.insert(o);
    } catch (...) {
        gc_metadata_abort("OOM building barrier verification set");
    }
    bool bad = false;
    old_.for_each_with_sweep_flag([&](GCObject *holder, bool in_sweep) {
        if (!holder)
            return;
        if (hb_is_forwarded(holder))
            return;
        if (phase_ == Phase::MajorSweep && in_sweep && !is_marked_major(holder))
            return; // 本轮待扫死者
        const TypeDescriptor &td = type_of(holder->tt);
        if (!td.traverse || (td.flags & (kTypeRetraceAtomic | kTypeWeak)))
            return;
        BarrierVerifyCtx ctx{this, false};
        SlotVisitor visitor{&ctx, &barrier_verify_value, &barrier_verify_object};
        td.traverse(*this, holder, visitor);
        ++barrier_checks_;
        if (!ctx.has_young)
            return;
        const bool bit = (holder->marked & OBJ_REMEMBERED) != 0;
        const bool listed = rem.find(holder) != rem.end();
        if (!bit || !listed) {
            std::fprintf(stderr,
                         "[pyl::mm] FATAL: GC barrier violation: old %s holder=%p young_child=1 "
                         "REMEMBERED=%d listed=%d\n",
                         td.name ? td.name : "?", (void *)holder, bit ? 1 : 0, listed ? 1 : 0);
            bad = true;
        }
    });
    if (bad)
        std::abort();
}

void Heap::finalizer_scan_cb(void *ctx, GCObject *obj) {
    auto *heap = static_cast<Heap *>(ctx);
    if (!obj)
        return;
    if (hb_is_forwarded(obj) || (obj->marked & OBJ_FINALIZED))
        return;
    if (is_black(obj))
        return; // minor 存活

    const TypeDescriptor &td = heap->type_of(obj->tt);
    bool fin = (obj->marked & OBJ_FINALIZABLE) || (td.flags & kTypeFinalizable);
    if (!fin && heap->hooks().is_finalizable)
        fin = heap->hooks().is_finalizable(heap->hooks().user, obj);
    if (!fin)
        return;
    (void)heap->resurrect_finalizer(obj);
}

// 只标老年代子对象：major 原子收尾保活“死亡年轻对象”引用的老对象。
// 年轻代不随 major 清扫；若老对象（Type/Plugin 元数据等）仅被已死的年轻对象引用，
// 本轮 major 释放后，后续 minor 的终结器预扫/__del__ 会通过死亡年轻对象读到悬垂指针。
// 不标年轻子对象本身（死亡年轻对象仍由后续 minor 正常回收）。
void Heap::visit_old_value_cb(void *ctx, Value *slot) {
    auto *heap = static_cast<Heap *>(ctx);
    if (!slot)
        return;
    Value v = *slot;
    if (!v_is_ptr(v))
        return;
    GCObject *o = v_ptr(v);
    if (!o)
        return;
    if (hb_is_forwarded(o)) {
        GCObject *dst = hb_get_forward(o);
        *slot = v_ptrv(dst);
        if (dst && hb_is_old(dst))
            heap->mark_object(dst);
        return;
    }
    if (hb_is_old(o))
        heap->mark_object(o);
}

void Heap::visit_old_object_cb(void *ctx, GCObject **slot) {
    auto *heap = static_cast<Heap *>(ctx);
    if (!slot || !*slot)
        return;
    GCObject *o = *slot;
    if (hb_is_forwarded(o)) {
        GCObject *dst = hb_get_forward(o);
        *slot = dst;
        if (dst && hb_is_old(dst))
            heap->mark_object(dst);
        return;
    }
    if (hb_is_old(o))
        heap->mark_object(o);
}

void Heap::visit_old_values_cb(void *ctx, Value *slots, uint32_t count) {
    if (!slots)
        return;
    for (uint32_t i = 0; i < count; i++)
        visit_old_value_cb(ctx, &slots[i]);
}

void Heap::trace_old_children_cb(void *ctx, GCObject *obj) {
    auto *heap = static_cast<Heap *>(ctx);
    if (!obj || hb_is_forwarded(obj))
        return;
    const TypeDescriptor &td = heap->type_of(obj->tt);
    if (!td.traverse || (td.flags & kTypeWeak))
        return; // 弱引用对象不在此登记弱槽（避免死亡弱引用提前清 referent/入回调）
    SlotVisitor visitor{heap, &Heap::visit_old_value_cb, &Heap::visit_old_object_cb,
                        &Heap::visit_old_values_cb};
    td.traverse(*heap, obj, visitor);
}

void Heap::pin_all_cb(void *ctx, GCObject *obj) {
    auto *heap = static_cast<Heap *>(ctx);
    if (!obj)
        return;
    if (!(obj->marked & OBJ_PINNED)) {
        obj->marked |= OBJ_PINNED;
        heap->young_.note_pinned();
    }
    // 不得在此 mark_lines：本轮未标黑的死对象也会被整块标 LIVE，sweep 清 alloc_bit 时
    // 不清 line_mark，半活块被误判满块、洞永久回收不了（审计-16 H3）。存活对象的行标
    // 在 ImmixSpace::sweep 的 OBJ_BLACK 分支统一补标。
}

void Heap::destroy_young_cb(void *ctx, GCObject *obj) {
    auto *heap = static_cast<Heap *>(ctx);
    if (!obj)
        return;
    const TypeDescriptor &td = heap->type_of(obj->tt);
    if (td.free_payload)
        td.free_payload(*heap, obj);
}

#if defined(PYLUA_APICHECK)
void Heap::verify_forward_cb(void *ctx, GCObject *obj) {
    auto *heap = static_cast<Heap *>(ctx);
    if (!hb_is_forwarded(obj))
        return;
    GCObject *dst = hb_get_forward(obj);
    // 转发目标必须是活对象且自己不再是转发条目；清扫之后任何被枚举到的对象都不得还是转发条目。
    if (heap->fw_post_ || !dst || dst == obj || hb_is_forwarded(dst) || !heap->is_valid_object_pointer(dst)) {
        std::fprintf(stderr, "[pyl::mm] FATAL: forwarding invariant broken: obj=%p dst=%p post=%d\n", (void *)obj,
                     (void *)dst, (int)heap->fw_post_);
        std::abort();
    }
}

void Heap::verify_forwarding(bool post) {
    fw_post_ = post;
    if (post)
        for_each_object(&Heap::verify_forward_cb, this);
    else
        young_.for_each_collect_object(&Heap::verify_forward_cb, this);
}
#endif

void Heap::resurrect_old_finalizers() {
    // 只扫老年代终结候选表（登记/晋升/动态补扫入表），不再遍历全部老对象。
    for (size_t i = 0; i < old_finalizable_.size(); ++i) {
        GCObject *obj = old_finalizable_[i];
        if (!obj)
            continue;
        if (obj->marked & OBJ_FINALIZED)
            continue;
        if (is_marked_major(obj))
            continue;
        const TypeDescriptor &td = type_of(obj->tt);
        bool fin = (obj->marked & OBJ_FINALIZABLE) || (td.flags & kTypeFinalizable);
        if (!fin && hooks_.is_finalizable)
            fin = hooks_.is_finalizable(hooks_.user, obj);
        if (!fin)
            continue;
        // 先清旧颜色/纪元位再置黑（否则旧纪元位与新纪元按位或会留下错误代际；L4）。
        obj->marked = static_cast<uint16_t>((obj->marked & static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_EPOCH_MASK))) |
                                            OBJ_BLACK | epoch_bits(mark_epoch_) | OBJ_FINALIZABLE | OBJ_FINALIZED);
        push_gray(obj);
        push_or_abort(final_queue_, v_ptrv(obj));
        // 复活对象可能持有幼年子对象；精确记忆集下必须显式入集（它可能此前已被过滤）。
        register_remembered(obj);
    }
}

void Heap::process_weak_slots() {
    for (Value *slot : weak_slots_) {
        if (!slot)
            continue;
        const Value v = *slot;
        if (!v_is_ptr(v))
            continue;

        GCObject *obj = v_ptr(v);
        if (!obj)
            continue;

        if (hb_is_forwarded(obj)) {
            *slot = v_ptrv(hb_get_forward(obj));
            continue;
        }

        bool alive = phase_ == Phase::MinorMark ? is_black(obj) : is_marked_major(obj);
        if (!alive && phase_ == Phase::MinorMark && hb_is_old(obj))
            alive = true;

        if (!alive) {
            const Value dead = *slot;
            *slot = VAL_NONE;
            const bool keep = hooks_.on_weak_clear ? hooks_.on_weak_clear(hooks_.user, slot, dead) : false;
            if (keep) {
                // 回调需要 referent 存活到 drain。mark_object 只置灰/入灰栈，不会标 Line；
                // 而 Immix sweep 按 line_mark 判洞，未标线的活对象会被后续分配当洞覆盖。
                if (young_.owns(obj)) {
                    if (!(obj->marked & OBJ_PINNED)) {
                        obj->marked |= OBJ_PINNED;
                        young_.note_pinned();
                    }
                    young_.mark_lines(obj);
                }
                mark_object(obj);
            }
        }
    }
    weak_slots_.clear();
}

void Heap::drain_finalizers() {
    if (final_queue_.empty())
        return;
    // 由引擎在 GC 状态机之外（phase == Idle 的安全点）调用；GC 内核 collect_minor /
    // major_step / collect_full 本身不执行用户回调，只把死亡可终结对象入 final_queue_。
    // __del__ 内再次 gc.collect() 会嵌套 drain；限制 C 栈递归深度，超限时把队列留在
    // final_queue_（它是精确根），下一轮安全点继续。
    if (finalizer_depth_ >= kMaxFinalizerDepth)
        return;
    struct DepthGuard {
        uint16_t &d;
        explicit DepthGuard(uint16_t &x) : d(x) { ++d; }
        ~DepthGuard() {
            if (d)
                --d;
        }
        DepthGuard(const DepthGuard &) = delete;
        DepthGuard &operator=(const DepthGuard &) = delete;
    } dg(finalizer_depth_);

    // 换出局部队列：回调可重入 GC，GC 入口会清空/重填 final_queue_；直接遍历成员
    // 会因 vector 变更而失效。整个待执行队列一次性挂精确根——若只钉当前项，其余项只
    // 活在不受 GC 扫描的局部 vector 里，回调里的 full GC 会把它们当垃圾释放。
    // 审计-15 M-01：队列项不能直接读局部 vector 的旧 Value——OOM 回退的年轻终结器
    // 未被晋升，前序 __del__ 触发的嵌套 GC 会搬迁它，RootScope 槽位才会被 GC 回写。
    std::vector<Value> queue;
    queue.swap(final_queue_);
    RootScope scope(*this);
    const uint32_t root_base = scope.watermark();
    size_t pinned = 0;
    try {
        for (Value v : queue) {
            (void)scope.pin(v);
            pinned++;
        }
    } catch (...) {
        // 挂根 OOM：尽力放回成员队列（它本身是根），再按原异常上抛。
        try {
            for (size_t i = 0; i < queue.size(); ++i)
                final_queue_.push_back(i < pinned ? scope.get(root_base + (uint32_t)i) : queue[i]);
        } catch (...) {
        }
        throw;
    }
    for (size_t i = 0; i < queue.size(); ++i) {
        try {
            if (hooks_.on_finalize)
                hooks_.on_finalize(hooks_.user, scope.get(root_base + (uint32_t)i));
        } catch (...) {
            // 回调失败：剩余终结器放回队列，下一次安全点继续；原异常照常上抛。
            try {
                for (size_t j = i + 1; j < queue.size(); ++j)
                    final_queue_.push_back(scope.get(root_base + (uint32_t)j));
            } catch (...) {
            }
            throw;
        }
    }
}

// ===========================================================================
// 写屏障
// ===========================================================================
void Heap::write_barrier(GCObject *holder, Value *slot, Value value) {
    if (slot)
        *slot = value;
    write_barrier_value(holder, value);
}

void Heap::write_barrier_value(GCObject *holder, Value value) { write_barrier_impl(holder, value, -1); }

void Heap::write_barrier_dirty_chunk(GCObject *holder, uint32_t chunk, Value value) {
    write_barrier_impl(holder, value, (int64_t)chunk);
}

void Heap::write_barrier_impl(GCObject *holder, Value value, int64_t chunk) {
    if (!v_is_ptr(value))
        return;
    GCObject *child = v_ptr(value);
    if (!child)
        return;

    // 增量 major：黑对象写入本轮未标记对象 → 置灰（Steele 更新屏障）。
    // 判据用 is_marked_major：旧纪元黑（revive 残留）不是本轮已标黑，必须补标（审计-16 C2）。
    if (phase_ == Phase::MajorPropagate || phase_ == Phase::MajorAtomic) {
        if (holder && is_black(holder) && (holder->marked & OBJ_EPOCH_MASK) == epoch_bits(mark_epoch_) &&
            !is_marked_major(child)) {
            mark_object(child);
        }
    }

    // 分代：老 holder 写入年轻 child → 记忆集（kTypeRetraceAtomic 由协程重扫负责）。
    if (!holder || !hb_is_old(holder))
        return;
    if (hb_is_old(child))
        return;
    const TypeDescriptor &td = type_of(holder->tt);
    if (td.flags & kTypeRetraceAtomic)
        return;
    const bool newly_remembered = !(holder->marked & OBJ_REMEMBERED);
    if (newly_remembered) {
        if (!td.traverse)
            return;
        holder->marked |= OBJ_REMEMBERED;
        try {
            remembered_.push_back(holder);
        } catch (...) {
            remembered_overflow_ = true;
            return;
        }
    }
    if (holder->flags & OBJ_FLAG_DIRTY_TRACKED) {
        if (chunk < 0)
            dirty_mark_all(holder); // 无槽位信息：保守全容器标脏
        else
            dirty_mark_chunk(holder, (uint32_t)chunk);
    } else if (newly_remembered && dirty_eligible(holder)) {
        dirty_mark_all(holder);
    }
}

void Heap::write_barrier_holder(GCObject *holder) {
    if (!holder)
        return;
    // 增量 major：holder 已黑且字段被直接改写 → 强制退灰重扫其子图（非仅记忆集）。
    // 仅写 holder 场景（旧路径慢屏障）此前漏掉本分支，违反三色不变式（审计-16 H5）。
    if ((phase_ == Phase::MajorPropagate || phase_ == Phase::MajorAtomic) && is_marked_major(holder)) {
        holder->marked = static_cast<uint16_t>((holder->marked & ~OBJ_COLOR_MASK) | OBJ_GRAY);
        push_gray(holder);
    }
    if (!hb_is_old(holder))
        return;
    const TypeDescriptor &td = type_of(holder->tt);
    if (td.flags & kTypeRetraceAtomic)
        return;
    if (!(holder->marked & OBJ_REMEMBERED)) {
        if (!td.traverse)
            return;
        holder->marked |= OBJ_REMEMBERED;
        try {
            remembered_.push_back(holder);
        } catch (...) {
            remembered_overflow_ = true;
            return;
        }
    }
    if (dirty_eligible(holder))
        dirty_mark_all(holder);
    else if (holder->flags & OBJ_FLAG_DIRTY_TRACKED) {
        if (last_dirty_holder_ == holder) {
            last_dirty_holder_ = nullptr;
            last_dirty_bits_ = nullptr;
        }
        dirty_chunks_.erase(holder);
        holder->flags &= static_cast<uint8_t>(~OBJ_FLAG_DIRTY_TRACKED);
    }
}

// ===========================================================================
// 收集
// ===========================================================================
// peek_interrupt() 定义在 gc.h（回边/safepoint 热路径内联）。
bool Heap::take_interrupt() noexcept {
    const uint32_t ep = InterruptSource::epoch();
    if (ep != seen_interrupt_epoch_) {
        seen_interrupt_epoch_ = ep;
        (void)InterruptSource::take();
        return true;
    }
    return false;
}

void Heap::safepoint() {
    assert_gc_allowed("safepoint");

    // Ctrl+C：信号处理器只置位；这里走常规错误路径（PylThrown）。
    if (take_interrupt())
        raise_keyboard_interrupt();

    if (phase_ != Phase::Idle) {
        // 增量 major 期间（Propagate/Sweep）若年轻代压力达标，先做一轮 Minor 回收，
        // 再推进 major 预算；Atomic 仅在 major_step 内同步执行，不在此分支。
        if (phase_ == Phase::MajorPropagate || phase_ == Phase::MajorSweep) {
            const size_t used = minor_used();
            const size_t small = young_.used_bytes();
            const size_t cap = young_.capacity_bytes();
            const bool threshold_hit = used >= minor_threshold_;
            const bool fill_hit = cap != 0 && small * 10u >= cap * 9u;
            if (threshold_hit || fill_hit)
                collect_minor(false);
        }
        (void)major_step(256u * 1024u);
        return;
    }

    const size_t used = minor_used();
    const size_t small = young_.used_bytes();
    const size_t cap = young_.capacity_bytes();
    const bool threshold_hit = used >= minor_threshold_;
    const bool fill_hit = cap != 0 && small * 10u >= cap * 9u;
    if (threshold_hit || fill_hit)
        collect_minor(false);
}

static void remark_young_cb(void *ctx, GCObject *obj) {
    if (obj)
        static_cast<Heap *>(ctx)->mark_object(obj);
}

// young-large 大对象（OldSpace 大页但按 young 语义）：minor 标记后清扫/晋升。
void Heap::sweep_large_young() noexcept {
    if (large_young_.empty())
        return;
    uint32_t need_age = cfg_.promote_after_minors > 1 ? cfg_.promote_after_minors - 1u : 0u;
    if (need_age > 3u)
        need_age = 3u;
    size_t w = 0;
    for (size_t i = 0; i < large_young_.size(); ++i) {
        GCObject *obj = large_young_[i];
        if (!obj)
            continue;
        const TypeDescriptor &td = type_of(obj->tt);
        if (hb_color(obj) != OBJ_BLACK) {
            const uint32_t sz = obj->size;
            if (!old_.can_release_large_object(obj)) {
                old_.mark_large_young(obj, false);
                obj->marked = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
                if (td.traverse)
                    register_remembered(obj);
                large_young_bytes_ = large_young_bytes_ >= sz ? large_young_bytes_ - sz : 0;
                continue;
            }
            if (td.free_payload &&
                ((td.flags & (kTypeHasPayload | kTypeHasInteriorPointers)) || (obj->flags & OBJ_FLAG_HAS_UID)))
                td.free_payload(*this, obj);
            note_old_object_freed(obj);
            if (old_.release_large_object(obj)) {
                large_young_bytes_ = large_young_bytes_ >= sz ? large_young_bytes_ - sz : 0;
            } else {
                old_.mark_large_young(obj, false);
                obj->marked = static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
                if (td.traverse)
                    register_remembered(obj);
                large_young_bytes_ = large_young_bytes_ >= sz ? large_young_bytes_ - sz : 0;
            }
            continue;
        }
        const uint32_t age_level = (static_cast<uint32_t>(obj->marked & OBJ_AGE_MASK)) >> OBJ_AGE_SHIFT;
        const bool promote = promote_all_ || age_level >= need_age;
        obj->marked &= static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_REMEMBERED | OBJ_EPOCH_MASK));
        obj->marked |= current_white_;
        if (promote) {
            obj->marked = static_cast<uint16_t>((obj->marked & ~OBJ_AGE_MASK) | OBJ_OLD | OBJ_AGE_OLD);
            old_.mark_large_young(obj, false);
            if (td.traverse)
                register_remembered(obj);
            const uint32_t sz = obj->size;
            large_young_bytes_ = large_young_bytes_ >= sz ? large_young_bytes_ - sz : 0;
        } else {
            const uint16_t age = hb_age(obj);
            if (age < (3u << OBJ_AGE_SHIFT))
                hb_set_age(obj, static_cast<uint16_t>(age + (1u << OBJ_AGE_SHIFT)));
            large_young_[w++] = obj;
        }
    }
    large_young_.resize(w);
}

bool Heap::collect_minor(bool promote_all, bool no_move) {
    const Phase saved_phase = phase_;
    // 增量 Major 期间（Propagate/Sweep）允许 STW minor；Atomic 在 major_step 内不可重入。
    if (in_gc_ && saved_phase == Phase::Idle)
        return false;
    if (saved_phase != Phase::Idle && saved_phase != Phase::MajorPropagate && saved_phase != Phase::MajorSweep)
        return false;
    assert_gc_allowed("collect_minor");
    if (take_interrupt())
        raise_keyboard_interrupt();

    ScopedPauseTimer minor_timer(minor_pause_ns_total_, minor_pause_ns_last_, minor_pause_ns_max_);
    const bool saved_in_gc = in_gc_;
    const bool saved_gray_overflow = gray_overflow_;
    std::vector<Value *> saved_weak;
    if (saved_phase != Phase::Idle)
        saved_weak.swap(weak_slots_);
    std::vector<GCObject *> saved_gray;
    if (saved_phase == Phase::MajorPropagate) {
        // 仅保留老年代灰对象：young 幸存者与晋升对象在 minor 结束时会由 promoted_this_minor_ /
        // remark_young_cb 重新置灰；若把 young 指针留在 saved_gray，young_.sweep 释放 chunk 后会 UAF。
        for (GCObject *obj : gray_) {
            // 保留老年代灰对象与 young-large 灰对象（非 Immix、minor 不清扫）；Immix 幼年灰对象
            // 在 minor 结束时会由 promoted_this_minor_ / remark_young_cb 重新置灰，留在
            // saved_gray 会在 young_.sweep 释放 chunk 后 UAF。
            if (obj && (hb_is_old(obj) || !young_.owns(obj)))
                push_or_abort(saved_gray, obj);
        }
    }

    in_gc_ = true;
    in_minor_ = true;
    promote_all_ = promote_all;
    no_move_ = no_move;
    phase_ = Phase::MinorMark;
    // 异常安全：任何异常（元数据 bad_alloc、插件 free 钩子等）逃出时 GC 已处于
    // 半收集状态，恢复是不可能的；直接终止，而不是让 in_gc_/phase_ 永久卡死。
    // 用显式完成标志而不是“phase != Idle”：drain 里的用户代码可能在安全点启动
    // 一个**新的**增量 major，collect_minor 正常返回时 phase_ 可以是活跃的。
    bool minor_state_done = false;
    struct StateGuard {
        Heap &h;
        bool &done;
        StateGuard(Heap &heap, bool &flag) : h(heap), done(flag) {}
        ~StateGuard() {
            if (!done)
                gc_metadata_abort("exception escaped Heap::collect_minor with GC state active");
        }
        StateGuard(const StateGuard &) = delete;
        StateGuard &operator=(const StateGuard &) = delete;
    } state_guard(*this, minor_state_done);
    // Major 进行中不改 major epoch：OldSpace sweep 存活判定依赖 (BLACK+epoch) 一致。
    if (saved_phase == Phase::Idle)
        mark_epoch_ = static_cast<uint8_t>(mark_epoch_ % 3u + 1u);
    moved_bytes_ = 0;
    promoted_bytes_ = 0;

    gray_.clear();
    gray_overflow_ = false;
    promoted_this_minor_.clear();
    weak_slots_.clear();

    // MajorPropagate / MajorSweep 期间嵌套 minor：young 对象可能带有 major 期间染上的
    // OBJ_BLACK（含 revive_in_sweep），必须先清回 current_white_，否则未搬移 young 会因
    // is_black() 早退漏标新增子对象（UAF），不可达陈旧黑对象也会被误留。
    if (saved_phase != Phase::Idle) {
        young_.clear_marks(current_white_);
        for (GCObject *obj : large_young_) {
            if (obj) {
                obj->marked &= static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_REMEMBERED | OBJ_EPOCH_MASK));
                obj->marked |= current_white_;
            }
        }
    }
    young_.begin_collection();

    // 禁搬轮：本轮所有 young 对象原址保留，照常标记/清扫，仅不复制。
    if (no_move_) {
        young_.for_each_collect_object(&Heap::pin_all_cb, this);
    }

    // 1) 保守根：C 栈 + 寄存器 + 注册区间。只 Pin，不改写 C 栈。
    if (cfg_.conservative_stack)
        conservative_pin_current_stack(*this);
    for (const ConservativeRange &r : conservative_ranges_) {
        conservative_pin_range(*this, r.lo, r.hi);
    }

    // 2) 精确根 + 记忆集。
    trace_roots();
    // 精确记忆集：老对象在出生/晋升/复活/写屏障时已入集，minor 只扫集合内 holder。
    // 不再每轮把所有老对象重登一遍（原兜底）；结构边/半建对象的首次登记由
    // “老年代出生即入集”覆盖，运行期改写由各 setter 的 write_barrier 覆盖。
    trace_remembered(saved_phase == Phase::MajorSweep);
    propagate();

    // 3) 老年代弱引用对象：minor 不标记 OLD 子图，但其弱槽必须每轮重新登记。
    //    独立 old_weak_ 集合维护（出生即老/晋升/复活登记，清扫释放摘除）——避免 O(old) 扫描。
    //    下标遍历：trace_object 若触发疏散并 push_back(dst) 到 old_weak_，不发生迭代器失效。
    for (size_t i = 0; i < old_weak_.size(); ++i) {
        GCObject *o = old_weak_[i];
        const TypeDescriptor &td = type_of(o->tt);
        if ((td.flags & kTypeWeak) && td.traverse)
            trace_object(o);
    }
    propagate(); // 老年代 WeakRef 追踪产出的灰对象须在弱槽处理前完成标记

    // 4) 弱引用先按“不可达即清”处理（复活终结器之前，与 atomic_finish 同序；M1）。
    while (!weak_slots_.empty()) {
        process_weak_slots();
        propagate();
    }

    // 5) 终结器复活（未可达且 FINALIZABLE）：复活子图内的 weakref 随后再登记收敛。
    young_.for_each_collect_object(&Heap::finalizer_scan_cb, this);
    propagate();
    while (!weak_slots_.empty()) {
        process_weak_slots();
        propagate();
    }
#if defined(PYLUA_APICHECK)
    // 旧副本还在线（已是转发条目）时验证其 Next 指针；sweep 之后它们即被回收。
    verify_forwarding(false);
#endif
    if (hooks_.before_sweep)
        hooks_.before_sweep(hooks_.user, false);
    young_.sweep(*this);
    if (saved_phase == Phase::Idle)
        sweep_large_young();

    // 5) 晋升到老年代的对象：清掉本轮颜色/运行时位，回白并置 OLD。
    // 保留 OBJ_REMEMBERED：它们刚入记忆集，下一轮 minor 再按“是否有幼年子对象”过滤。
    for (GCObject *obj : promoted_this_minor_) {
        obj->marked &= static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_EPOCH_MASK));
        obj->marked |= static_cast<uint16_t>(current_white_ | OBJ_OLD | OBJ_AGE_OLD);
    }

    young_.finish_collection();

    phase_ = saved_phase;
    in_gc_ = saved_in_gc;
    in_minor_ = false;
    promote_all_ = false;
    no_move_ = false;
    if (saved_phase != Phase::Idle)
        weak_slots_.swap(saved_weak);

    // MajorPropagate 期间刚被 minor 收拢的 young 幸存者与晋升老对象在 Immix/晋升复位时
    // 颜色与 epoch 已被清除；重新置灰并压入 major 灰栈，由 major_step 继续传播其子图
    // （旧子对象保活 + 晋升对象进入随后的 old begin_sweep 快照前获得本轮 major 标记）。
    if (saved_phase == Phase::MajorPropagate) {
        gray_overflow_ = saved_gray_overflow;
        for (GCObject *obj : saved_gray) {
            push_gray(obj);
        }
        for (GCObject *obj : promoted_this_minor_) {
            if (obj)
                mark_object(obj);
        }
        young_.for_each_object(&remark_young_cb, this);
        for (GCObject *obj : large_young_) {
            if (obj)
                mark_object(obj);
        }
    } else if (saved_phase == Phase::MajorSweep) {
        sweep_window_alloc_ += promoted_bytes_;
    }
    promoted_this_minor_.clear();

    old_.note_gc_cycle();
    ++minor_count_;
    minor_state_done = true; // 本次 minor 状态已复位；此后 drain 可合法重入 GC
    if (cfg_.verify_barriers)
        verify_barriers();
    // 注意：不在这里重置 minor_threshold_——它是运行期软配置（set_minor_threshold），
    // 每轮回收后由引擎 gc_update_thresholds 重新计算；内核无条件覆盖会让
    // Heap::safepoint 的判定与引擎策略脱节。

    // 6) 收集收尾钩子必须在 GC 状态复位之后执行（引擎钩子只推进代际/统计，不跑用户代码）。
    // 地址键代际必须在收尾前推进：清扫/搬迁已完成（审计-16 C3）。
    // 终结器回调不再由 GC 内核执行：死亡可终结对象已入 final_queue_（精确根），
    // 由引擎在 GC 状态机之外（phase == Idle 的安全点）调用 drain_pending_finalizers() 排空。
#if defined(PYLUA_APICHECK)
    verify_forwarding(true);
#endif
    minor_timer.stop(); // 暂停口径只计回收本体，不含收集收尾/用户回调
    if (hooks_.on_collection_end)
        hooks_.on_collection_end(hooks_.user, false);
    return true;
}

void Heap::start_major(bool no_move) {
    if (in_gc_ || phase_ != Phase::Idle)
        return;
    assert_gc_allowed("start_major");
    if (take_interrupt())
        raise_keyboard_interrupt();

    // major 期间不分配 young：入口先把现存 young 收口（空 young 也算一次 minor，
    // 与旧引擎“full 前必做 full minor”的计数/语义一致）。
    collect_minor(true, no_move);
    if (phase_ != Phase::Idle)
        return;

    in_gc_ = true;
    // 新 major 周期：epoch 递增，旧周期的黑/灰一律视为未标记；不需要 O(heap) 颜色复位。
    mark_epoch_ = static_cast<uint8_t>(mark_epoch_ % 3u + 1u);
    gray_.clear();
    gray_overflow_ = false;
    reset_step_debt();
    phase_ = Phase::MajorPropagate;
    major_cycle_start_ns_ = gc_pause_now_ns();
    try {
        trace_roots();
    } catch (...) {
        gc_metadata_abort("exception escaped Heap::start_major with GC state active");
    }
}

void Heap::atomic_finish() {
    // 原子收尾：重扫精确根 + 保守 C 栈 + 记忆集，排空灰。
    // 外部注册的保守区间与当前栈扫描共用老年代索引：即使 cfg_.conservative_stack=false，
    // 只要存在 conservative_ranges_ 也必须先建索引，否则 940-942 的扫描恒 miss（审计-16 H4）。
    if (cfg_.conservative_stack || !conservative_ranges_.empty()) {
        if (!old_.prepare_conservative_index()) {
            gc_metadata_abort("OOM building old_space page_map in atomic_finish");
        }
        if (cfg_.conservative_stack)
            conservative_pin_current_stack(*this);
    }
    for (const ConservativeRange &r : conservative_ranges_) {
        conservative_pin_range(*this, r.lo, r.hi);
    }

    trace_roots();
    // 保活死亡年轻对象引用的老对象（见 trace_old_children_cb 注释），再正常传播。
    young_.for_each_object(&Heap::trace_old_children_cb, this);
    for (GCObject *obj : large_young_) {
        if (obj)
            trace_old_children_cb(this, obj);
    }
    propagate();
    // 增量窗口兜底（定向）：优先经钩子遍历协程表重扫 kTypeRetraceAtomic（T_COROUTINE），
    // 避免每次 major atomic 遍历整条老年代。
    if (hooks_.retrace_atomic) {
        hooks_.retrace_atomic(hooks_.user);
    } else {
        old_.for_each([this](GCObject *o) {
            if (is_marked_major(o) && (type_of(o->tt).flags & kTypeRetraceAtomic))
                trace_object(o);
        });
    }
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
    if (hooks_.before_sweep)
        hooks_.before_sweep(hooks_.user, true);
    propagate();
    // O(N) 压缩 old_weak_：在 begin_sweep 前摘除本轮未标记的死弱引用。
    if (!old_weak_.empty()) {
        size_t wkeep = 0;
        for (size_t i = 0; i < old_weak_.size(); ++i) {
            GCObject *wo = old_weak_[i];
            if (wo && is_marked_major(wo))
                old_weak_[wkeep++] = wo;
        }
        old_weak_.resize(wkeep);
    }
    // 同步压缩 old_finalizable_：死亡/本轮已复活的候选在 begin_sweep 前摘除，
    // 避免死亡老对象槽位复用后候选表残留陈旧指针；Sweep 窗口内新建候选天然安全。
    if (!old_finalizable_.empty()) {
        size_t fkeep = 0;
        for (size_t i = 0; i < old_finalizable_.size(); ++i) {
            GCObject *fo = old_finalizable_[i];
            if (fo && is_marked_major(fo) && !(fo->marked & OBJ_FINALIZED)) {
                old_finalizable_[fkeep++] = fo;
            } else if (fo) {
                fo->flags &= static_cast<uint8_t>(~OBJ_FLAG_OLD_FINALIZABLE);
            }
        }
        old_finalizable_.resize(fkeep);
    }
    // 原子收尾完成后进入可续扫：当前 pages_ 快照到 sweep_pages_，新分配使用新页豁免。
    old_.begin_sweep();
    phase_ = Phase::MajorSweep;
    sweep_window_alloc_ = 0; // 豁免本轮的分配从这里开始计（标记窗内的分配仍参与本轮清扫）
}

bool Heap::major_step(size_t budget_bytes) {
    if (phase_ == Phase::Idle)
        return false;
    assert_gc_allowed("major_step");

    ++major_step_count_;
    ScopedPauseTimer step_timer(major_step_ns_total_, major_step_ns_last_, major_step_ns_max_);
    bool finished = false;
    try {
        if (phase_ == Phase::MajorPropagate) {
            propagate(budget_bytes);
            if (!gray_.empty() || gray_overflow_)
                return true;
            phase_ = Phase::MajorAtomic;
            return true;
        }

        if (phase_ == Phase::MajorAtomic) {
            atomic_finish();
            return true;
        }

        if (phase_ == Phase::MajorSweep) {
            if (old_.sweep_step(*this, budget_bytes))
                return true;
            old_.finish_sweep();
            // major 期间 young 只被染色、不被清扫（禁搬基线：存活 young 原址保留）。必须复位
            // young 颜色：否则下一轮 no-move minor 的 mark_object 遇到陈旧 BLACK 会早退，
            // 漏标 major 之后新增的子对象，sweep 后留下悬垂引用。
            young_.clear_marks(current_white_);
            // young-large 对象（终结器回调期间分配、跨入本轮 major 的残留）与 Immix 幼年同口径：
            // 清掉本轮 major 染上的颜色/epoch，留待下一轮 minor 重新标记。
            for (GCObject *obj : large_young_) {
                if (!obj)
                    continue;
                obj->marked &=
                    static_cast<uint16_t>(~(OBJ_COLOR_MASK | OBJ_PINNED | OBJ_REMEMBERED | OBJ_EPOCH_MASK));
                obj->marked |= current_white_;
            }
            // 幸存老对象保留 OBJ_REMEMBERED（旧实现每轮全老重登，故在这里统一清位；
            // 精确记忆集下清位会丢掉“清扫窗口内新登记的老→幼边”，必须保留）。
            // remembered_ 也保持不变，下一轮 minor 按子图过滤。
            phase_ = Phase::Idle;
            in_gc_ = false;
            ++major_count_;
            if (major_cycle_start_ns_) {
                const uint64_t now = gc_pause_now_ns();
                const uint64_t dur = now >= major_cycle_start_ns_ ? now - major_cycle_start_ns_ : 0;
                major_cycle_ns_total_ += dur;
                major_cycle_ns_last_ = dur;
                if (dur > major_cycle_ns_max_)
                    major_cycle_ns_max_ = dur;
                major_cycle_start_ns_ = 0;
            }
            finished = true;
        }
    } catch (...) {
        // 半收集状态不可恢复（元数据 bad_alloc / 插件 free 钩子等）。
        gc_metadata_abort("exception escaped Heap::major_step with GC state active");
    }

    step_timer.stop(); // 暂停口径只计回收步进，不含收集收尾/用户回调
    // 收集收尾钩子在状态复位之后、try 之外执行（引擎钩子，不跑用户代码）。
    // 地址键代际必须在收尾前推进（清扫已释放/复用老对象地址；审计-16 C3）。
    // 终结器回调已移至引擎层（GC 状态机之外的安全点），GC 内核只入队不执行回调。
    if (finished) {
        old_.note_gc_cycle();
#if defined(PYLUA_APICHECK)
        verify_forwarding(true);
#endif
        if (hooks_.on_collection_end)
            hooks_.on_collection_end(hooks_.user, true);
    }
    return false;
}

void Heap::collect_full() {
    assert_gc_allowed("collect_full");
    if (take_interrupt())
        raise_keyboard_interrupt();
    // 旧版以 in_gc_ 做入口锁，但增量 major 的 in_gc_ 在 start_major 后一直为 true
    // 直至清扫完成 → 活跃周期内 collect_full 静默空操作（审计-16 H2）。
    // STW minor 不可从外部重入；增量 major 则先收口当前周期，再重新起一轮完整回收。
    if (phase_ == Phase::MinorMark)
        return;
    if (phase_ != Phase::Idle) {
        while (phase_ != Phase::Idle)
            (void)major_step(SIZE_MAX);
    }
    if (phase_ == Phase::Idle)
        start_major();
    while (phase_ != Phase::Idle)
        (void)major_step(SIZE_MAX);
}

// ===========================================================================
// 统计
// ===========================================================================
HeapStats Heap::stats() const {
    const ImmixSpace::Stats ys = young_.stats();
    HeapStats s;
    s.young_used = ys.used_bytes + large_young_bytes_;
    s.young_live = ys.live_bytes;
    s.young_capacity = ys.capacity_bytes;
    s.young_chunk_bytes = young_.chunk_bytes();
    s.old_bytes = old_bytes();
    s.roots = roots_.size();
    s.moved_bytes = moved_bytes_;
    s.promoted_bytes = promoted_bytes_;
    s.old_finalizable = old_finalizable_.size();
    s.dirty_chunk_scans = dirty_chunk_scans_;
    s.dirty_tracked = dirty_chunks_.size();
    s.blocks_total = ys.blocks_total;
    s.blocks_free = ys.blocks_free;
    s.blocks_recyclable = ys.blocks_recyclable;
    s.blocks_full = ys.blocks_full;
    s.pinned_objects = ys.pinned_objects;
    s.minor_count = minor_count_;
    s.major_count = major_count_;
    s.objects = ys.objects + old_.object_count();
    s.young_objects = ys.objects + large_young_.size();
    s.alloc_bytes_total = alloc_bytes_total_;
    s.reclaim_bytes_total = young_.freed_bytes_total() + old_.freed_bytes_total();
    s.copy_bytes_total = copy_bytes_total_;
    s.promote_bytes_total = promote_bytes_total_;
    const uint64_t now_ns = gc_pause_now_ns();
    s.heap_uptime_ns = now_ns >= start_ns_ ? now_ns - start_ns_ : 0;
    s.minor_pause_ns_total = minor_pause_ns_total_;
    s.minor_pause_ns_last = minor_pause_ns_last_;
    s.minor_pause_ns_max = minor_pause_ns_max_;
    s.major_step_count = major_step_count_;
    s.major_step_ns_total = major_step_ns_total_;
    s.major_step_ns_last = major_step_ns_last_;
    s.major_step_ns_max = major_step_ns_max_;
    s.major_cycle_ns_total = major_cycle_ns_total_;
    s.major_cycle_ns_last = major_cycle_ns_last_;
    s.major_cycle_ns_max = major_cycle_ns_max_;
    s.barrier_checks = barrier_checks_;
    return s;
}

} // namespace pyl::mm

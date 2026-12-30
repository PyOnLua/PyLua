// pyl::mm —— Heap：Immix 年轻代 + 非移动老年代 + 精确根/保守栈扫描
// ============================================================================
// 设计要点（与 docs 下的长跳解决方案文档对齐）：
//
//   1. 零非局部跳转
//      所有错误走 Result<T>/Status 或内部 PylThrown；C 扩展边界在 boundary.h。
//      信号处理器只置原子标志，safepoint 里走 KeyboardInterrupt 的常规抛出路径。
//
//   2. 两类根
//      · 精确根：RootStack 的 Value 槽、global_roots_、HeapHooks::trace_extra_roots。
//        允许搬迁：GC 遍历时原地回写槽。
//      · 保守根：当前线程 C 栈 + 寄存器 + 注册的外部栈区间。
//        只 Pin、不搬迁、不改写 C 栈；下一轮可搬。
//
//   3. Handle 契约
//      可能触发 GC/重入的 API 一律收 Handle<T>，禁止收裸 T*。
//      Handle<T> 只能由 Root<T> 构造；要拿裸指针必须持 NoGCGuard；
//      GC/重入入口在 APICHECK 下断言 no_gc_depth_ == 0。
//
//   4. 分配
//      分配不触发 GC；小对象可搬 → Immix，大对象/非移动 → 老年代。
//      OOM：ErrorState 挂 MemoryError 后 throw PylThrown。
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "allocator.h"
#include "error.h"
#include "immix.h"
#include "interrupt.h"
#include "mm_config.h"
#include "object.h"
#include "old_space.h"
#include "roots.h"

namespace pyl::mm {

// ---------------------------------------------------------------------------
// 异常种类（由 VM 侧工厂构造真正的异常实例）
// ---------------------------------------------------------------------------
enum class ExceptionKind : uint8_t {
    RuntimeError = 0,
    TypeError,
    ValueError,
    MemoryError,
    KeyboardInterrupt,
    SystemExit,
    AttributeError,
    KeyError,
    StopIteration,
    OSError,
};

struct HeapConfig {
    uint32_t initial_blocks = 8;
    uint32_t max_blocks = 16384;
    // BlockArena 区段大小（0 = kBlockArenaChunkBytesDefault；内部归一化到 32 KiB 整数倍）。
    size_t chunk_bytes = 0;
    size_t large_object_threshold = kLargeObjectThreshold;
    size_t minor_threshold_bytes = 256u * 1024u;
    uint32_t promote_after_minors = kPromoteAfterMinors; // N：第 N 次 minor 晋升（年龄级 1..3）
    bool conservative_stack = true;
    // 关闭年轻代：所有对象直接老年代逐次走 alloc_fn（故障注入/自定义分配器契约）。
    bool disable_young = false;
    // 保守扫描是否解包 NaN-boxed Value（TAG_PTR）。mm 默认 true；引擎侧契约要求
    // "Value 局部必须显式挂根"，解包陈旧 Value 会钉住死对象（674 回归），故引擎置 false。
    bool conservative_unpack_values = true;
    // 保留字段：新架构恒按"分配清零"契约执行（未初始化指针会直接破坏 GC 遍历），
    // false 当前不生效。
    bool zero_on_alloc = true;
    // 调试校验（PYLUA_GC_VERIFY_BARRIERS=1）：minor 收尾检查所有老→幼引用 holder 是否在记忆集。
    bool verify_barriers = false;
};

struct HeapHooks {
    void *user = nullptr;

    // VM 的额外精确根（ABI 句柄表、模块表、异常单例等）。
    void (*trace_extra_roots)(void *user, SlotVisitor &visitor) = nullptr;

    // 构造异常实例。返回 GC 对象 Value；返回 VAL_NONE 表示无工厂（仍会抛）。
    Value (*make_exception)(void *user, ExceptionKind kind, const char *message) = nullptr;

    // 对象搬迁后回调（uid 侧表改键等）。必须在复制完成、relocate_fixup 之后调用。
    void (*on_object_moved)(void *user, GCObject *from, GCObject *to) = nullptr;

    // 终结器/弱引用回调（在 GC 收尾、无裸指针窗口内调用）。
    // on_weak_clear 在槽被清空前回调，dead_value 为原 referent（引擎的弱回调需要它）。
    void (*on_finalize)(void *user, Value obj) = nullptr;
    // 返回 true = 该 referent 仍需保活到回调执行（带回调的弱引用）。
    bool (*on_weak_clear)(void *user, Value *slot, Value dead_value) = nullptr;
    // 逐对象终结资格（实例按类 MRO 动态判定 __del__；协程按状态）。禁止分配。
    bool (*is_finalizable)(void *user, GCObject *obj) = nullptr;

    // 清扫前回调（禁止分配）：引擎在 young sweep / old begin_sweep 前处理内核不认识的
    // 跨对象副作用（如死亡 MemView 归还 owner 的导出计数）。major=false 只查年轻代
    // （老年代本轮不清扫），major=true 两代都查（仅本轮已判死者）。
    void (*before_sweep)(void *user, bool major) = nullptr;

    // 收集收尾回调（GC 状态已复位、终结器 drain 之前；禁止分配/执行脚本/抛错）。
    // 引擎在此让地址键 IC 整批失效：清扫/搬迁已释放或复用地址，而随后 drain 会执行
    // 用户代码，必须在进入用户代码前完成代际推进（审计-16 C3）。
    void (*on_collection_end)(void *user, bool major) = nullptr;

    // 原子收尾阶段重扫 kTypeRetraceAtomic 对象（如协程）；未提供时退化为全老年代遍历。
    void (*retrace_atomic)(void *user) = nullptr;
};

struct HeapStats {
    size_t young_used = 0;
    size_t young_live = 0;
    size_t young_capacity = 0;
    size_t young_chunk_bytes = 0; // 实际生效的 BlockArena 区段大小
    size_t old_bytes = 0;
    size_t roots = 0;
    size_t moved_bytes = 0;
    size_t promoted_bytes = 0;
    size_t old_finalizable = 0;
    uint64_t dirty_chunk_scans = 0; // 大容器脏块扫描次数（诊断/回归：应 << 容器块数）
    size_t dirty_tracked = 0;
    uint32_t blocks_total = 0;
    uint32_t blocks_free = 0;
    uint32_t blocks_recyclable = 0;
    uint32_t blocks_full = 0;
    uint32_t pinned_objects = 0;
    uint32_t minor_count = 0;
    uint32_t major_count = 0;
    uint64_t objects = 0;       // 对象总数（young + old）
    uint64_t young_objects = 0; // 其中年轻代对象数
    // 吞吐观测（字节，累计为 VM 生命周期）
    uint64_t alloc_bytes_total = 0;   // 用户对象分配累计（不含 GC 搬迁副本）
    uint64_t reclaim_bytes_total = 0; // 真死对象回收累计（不含搬迁源对象）
    uint64_t copy_bytes_total = 0;    // GC 搬迁复制累计（含晋升）
    uint64_t promote_bytes_total = 0; // 晋升到老年代累计
    uint64_t heap_uptime_ns = 0;      // Heap 创建至今的墙钟时间（steady_clock）
    // 暂停/吞吐观测（steady_clock 纳秒；累计为 VM 生命周期）
    uint64_t minor_pause_ns_total = 0;
    uint64_t minor_pause_ns_last = 0;
    uint64_t minor_pause_ns_max = 0;
    uint64_t major_step_count = 0;
    uint64_t major_step_ns_total = 0;
    uint64_t major_step_ns_last = 0;
    uint64_t major_step_ns_max = 0;
    uint64_t major_cycle_ns_total = 0;
    uint64_t major_cycle_ns_last = 0;
    uint64_t major_cycle_ns_max = 0;
    uint64_t barrier_checks = 0; // 校验遍历的老年代对象数（VERIFY_BARRIERS 开启时递增）
};

// ---------------------------------------------------------------------------
// Heap
// ---------------------------------------------------------------------------
// 终结器 drain 的嵌套上限：__del__ 里再 gc.collect() 会递归进入 drain，必须封顶。
inline constexpr uint16_t kMaxFinalizerDepth = 32;

class Heap {
  public:
    explicit Heap(const Allocator &alloc = default_allocator(), const HeapConfig &cfg = HeapConfig{});
    ~Heap();

    Heap(const Heap &) = delete;
    Heap &operator=(const Heap &) = delete;

    // ---- 类型注册 ----
    void register_type(TypeTag tt, const TypeDescriptor &desc) noexcept;
    [[nodiscard]] const TypeDescriptor &type_of(TypeTag tt) const noexcept;
    [[nodiscard]] const TypeDescriptor *type_table() const noexcept { return types_; }

    // ---- 分配 ----
    // 不触发 GC；返回对象已清零、对象头已初始化。
    // OOM 时 ErrorState 挂 MemoryError 并 throw PylThrown。
    [[nodiscard]] GCObject *allocate(TypeTag tt, size_t size);
    [[nodiscard]] GCObject *allocate_old(TypeTag tt, size_t size);
    // 不抛版本：失败返回 nullptr（引擎 gc_alloc 的 null-返回 OOM 契约）。
    // 常见小对象热路径在头文件内联（跳过跨 TU 调用与重复检查）；慢路径回落 allocate_impl。
    [[nodiscard]] inline GCObject *try_allocate(TypeTag tt, size_t size) noexcept {
        if (PYL_MM_LIKELY(size >= sizeof(GCObject) && size <= cfg_.large_object_threshold &&
                         size <= kMaxSmallObjectBytes && !cfg_.disable_young)) {
            const TypeDescriptor &td = types_[tt < kTypeCount ? tt : 0];
            if (PYL_MM_LIKELY((td.flags & (kTypeNonMoving | kTypeLargeOnly)) == 0)) {
                const size_t as = (size + (kObjectAlign - 1u)) & ~(kObjectAlign - 1u);
                if (PYL_MM_LIKELY(as <= cfg_.large_object_threshold && as <= kMaxSmallObjectBytes)) {
                    GCObject *o = young_.allocate_fast(tt, as);
                    if (PYL_MM_LIKELY(o != nullptr)) {
                        uint16_t flags = static_cast<uint16_t>(current_white_ | OBJ_AGE_NEW);
                        if (td.flags & kTypeFinalizable)
                            flags |= OBJ_FINALIZABLE;
                        o->marked = flags;
                        step_debt_ += as; // 增量 major 的分配债
                        alloc_bytes_total_ += o->size;
                        return o;
                    }
                }
            }
        }
        return allocate_impl(tt, size);
    }
    [[nodiscard]] GCObject *try_allocate_old(TypeTag tt, size_t size) noexcept;
    // 大对象（走老年代 original page）免清零分配：调用方保证立即完整覆写对象载荷与头字段。
    // 小对象/年轻代走 allocate_fast_nozero（仅清 16 B 对象头）或回落 allocate_nozero_impl。
    [[nodiscard]] inline GCObject *try_allocate_nozero(TypeTag tt, size_t size) noexcept {
        if (PYL_MM_LIKELY(size >= sizeof(GCObject) && size <= cfg_.large_object_threshold &&
                          size <= kMaxSmallObjectBytes && !cfg_.disable_young)) {
            const TypeDescriptor &td = types_[tt < kTypeCount ? tt : 0];
            if (PYL_MM_LIKELY((td.flags & (kTypeNonMoving | kTypeLargeOnly)) == 0)) {
                const size_t as = (size + (kObjectAlign - 1u)) & ~(kObjectAlign - 1u);
                if (PYL_MM_LIKELY(as <= cfg_.large_object_threshold && as <= kMaxSmallObjectBytes)) {
                    GCObject *o = young_.allocate_fast_nozero(tt, as);
                    if (PYL_MM_LIKELY(o != nullptr)) {
                        uint16_t flags = static_cast<uint16_t>(current_white_ | OBJ_AGE_NEW);
                        if (td.flags & kTypeFinalizable)
                            flags |= OBJ_FINALIZABLE;
                        o->marked = flags;
                        step_debt_ += as;
                        alloc_bytes_total_ += o->size;
                        return o;
                    }
                }
            }
        }
        return allocate_nozero_impl(tt, size);
    }

    // ---- 原始块（引擎 payload；非 GC 对象）----
    // 走 OldSpace 的原始块页；不触发 GC、不清零。超出接管范围（> OldSpace::kRawMaxBytes）或
    // direct_alloc_ 模式返回 nullptr，调用方回落 alloc。
    [[nodiscard]] void *try_alloc_block(size_t size) noexcept { return old_.alloc_block(size); }
    // 归还原始块；p 不是原始块（alloc_fn 块）时返回 false，调用方自行释放。
    [[nodiscard]] bool free_block(void *p, size_t size) noexcept { return old_.free_block(p, size); }
    // 尺寸未知时按页槽位大小归还；非原始块返回 false。
    [[nodiscard]] bool free_block_any(void *p) noexcept { return old_.free_block_any(p); }
    [[nodiscard]] bool owns_block(const void *p) const noexcept { return old_.owns_block(p); }
    // 请求 size 的块实际占用的槽位字节数（超出接管范围返回 0）。
    [[nodiscard]] static uint32_t block_usable_bytes(size_t size) noexcept {
        return OldSpace::usable_bytes(size);
    }
#ifdef PYLUA_APICHECK
    void check_raw_blocks() const noexcept { old_.check_raw(); } // major 收尾对拍原始块页不变量
#endif

    // ---- 根 ----
    [[nodiscard]] RootStack &roots() noexcept { return roots_; }
    [[nodiscard]] const RootStack &roots() const noexcept { return roots_; }
    [[nodiscard]] uint32_t push_root(Value v);
    void pop_roots_to(uint32_t watermark) noexcept { roots_.truncate(watermark); }

    void add_global_root(Value *slot);
    void add_conservative_range(void *lo, void *hi);
    void remove_conservative_range(const void *lo, const void *hi) noexcept;

    // ---- 安全点 / 收集 ----
    // 三色协议 + 增量 major：
    //   collect_minor：STW 的 Immix 复制 minor（no_move=true 时原址 mark-sweep）；
    //   start_major：先跑 promote_all minor，再进入 MajorPropagate；
    //   major_step：按预算推进 标记→原子收尾→清扫，返回 true 表示周期仍活跃；
    //   collect_full：start_major + 一次跑完（显式 gc.collect/OOM 的 STW 语义）。
    // 以上入口均只入队待终结对象（final_queue_，精确根），不执行 on_finalize 用户回调；
    // 引擎须在 GC 状态机之外（phase == Idle 的安全点）调用 drain_pending_finalizers()。
    enum class Phase : uint8_t { Idle, MinorMark, MajorPropagate, MajorAtomic, MajorSweep };

    void safepoint();
    bool collect_minor(bool promote_all = false, bool no_move = false);
    void collect_full();
    void start_major(bool no_move = false);
    bool major_step(size_t budget_bytes);
    [[nodiscard]] bool major_active() const noexcept { return phase_ != Phase::Idle; }
    [[nodiscard]] bool major_marking() const noexcept {
        return phase_ == Phase::MajorPropagate || phase_ == Phase::MajorAtomic;
    }
    [[nodiscard]] Phase phase() const noexcept { return phase_; }
    [[nodiscard]] bool in_gc() const noexcept { return in_gc_; }
    [[nodiscard]] uint8_t current_white() const noexcept { return current_white_; }
    [[nodiscard]] uint8_t mark_epoch() const noexcept { return mark_epoch_; }
    // 增量 major 存活判定：BLACK 且 epoch==当前。
    [[nodiscard]] bool is_marked_major(const GCObject *o) const noexcept;
    // 清扫窗口内复活本轮已判死的对象（如 strtab 命中的垂死驻留串）：标黑并盖上本轮
    // epoch，使随后的 sweep_step 保留它。仅 MajorSweep 阶段生效；调用方须保证对象尚未
    // 被扫过（仍在其类型侧表/根可见，如驻留串仍在 strtab 中）。
    void revive_in_sweep(GCObject *obj) noexcept;
    // 分配债（增量 major 步进预算来源）。
    void note_allocation(size_t n) noexcept { step_debt_ += n; }
    [[nodiscard]] size_t step_debt() const noexcept { return step_debt_; }
    void reset_step_debt() noexcept { step_debt_ = 0; }
    // 清扫窗（MajorSweep）内新分配、豁免本轮清扫的老对象字节数（进入清扫时清零）。引擎用它把
    // 这部分浮动垃圾从 major 结束时的"存活基线"里扣掉。
    [[nodiscard]] size_t sweep_window_alloc() const noexcept { return sweep_window_alloc_; }
    [[nodiscard]] bool take_old_sweep_relinked() noexcept { return old_.take_sweep_relinked(); }

    // ---- 写屏障 ----
    // 分代：老对象写入年轻对象时登记记忆集。
    // 增量 major：holder 已黑而 value 仍为本轮白时置灰 value（Steele 更新屏障）。
    // 必须通过本函数写槽（或先写槽再调用 holder/value 版本）。
    void write_barrier(GCObject *holder, Value *slot, Value value);
    void write_barrier_value(GCObject *holder, Value value);
    void write_barrier_holder(GCObject *holder);
    // 带槽位块下标的写屏障：大容器只标脏该块（chunk=64 槽/块）；无槽路径保持全块标脏。
    void write_barrier_dirty_chunk(GCObject *holder, uint32_t chunk, Value value);

    // ---- GC 内部使用（也供保守扫描调用） ----
    [[nodiscard]] bool try_pin_conservative(uintptr_t word) noexcept;
    void mark_value(Value *slot);
    void mark_object_slot(GCObject **slot);
    void mark_object(GCObject *obj);
    void retrace_object(GCObject *obj) { trace_object(obj); }
    void note_weak_slot(Value *slot);
    // 老年代对象释放通知（OldSpace sweep/destroy 调用；维护弱类型对象独立链表，避免 minor 扫全老年代）
    void note_old_object_freed(GCObject *obj) noexcept;
    // 把老对象登记进终结候选表 old_finalizable_（动态可终结资格：实例 __del__/协程状态）。
    // 调用方保证对象为老年代；重复登记按 OBJ_FLAG_OLD_FINALIZABLE 去重。
    void note_old_finalizable(GCObject *obj) noexcept;
    // 类 __del__ 可见性变化后补登记既存老对象候选（一次性 O(old)，稳态仍走独立候选表）。
    void scan_old_finalizable_candidates();
    // 永久固定对象地址（可搬类型的侧表键/裸指针借用场景）：之后各轮 minor 不搬迁该对象。
    void pin_forever(GCObject *obj) noexcept {
        if (obj)
            obj->flags |= OBJ_FLAG_FIXED;
    }

    // ---- 错误 ----
    [[nodiscard]] ErrorState &errors() noexcept { return errors_; }
    [[nodiscard]] const ErrorState &errors() const noexcept { return errors_; }
    [[nodiscard]] Value make_exception(ExceptionKind kind, const char *message);
    [[noreturn]] void raise_memory_error(size_t size);
    [[noreturn]] void raise_keyboard_interrupt();

    // ---- hooks / 配置 / 统计 ----
    void set_hooks(const HeapHooks &hooks) noexcept { hooks_ = hooks; }
    [[nodiscard]] const HeapHooks &hooks() const noexcept { return hooks_; }
    // 引擎回边/safepoint 单字门控：老年代/大对象分配后置位（年轻代增长由水位比较覆盖）。
    void set_eval_breaker_hint(uint8_t *p) noexcept { eval_breaker_hint_ = p; }
    [[nodiscard]] const HeapConfig &config() const noexcept { return cfg_; }
    [[nodiscard]] const Allocator &allocator() const noexcept { return alloc_; }
    [[nodiscard]] HeapStats stats() const;

    // 运行期软配置（不重建 Immix）。minor_threshold 是持久值：collect_minor 不再覆盖。
    void set_minor_threshold(size_t bytes) noexcept { minor_threshold_ = bytes ? bytes : (256u * 1024u); }
    [[nodiscard]] size_t minor_threshold() const noexcept { return minor_threshold_; }
    void set_max_blocks(uint32_t n) noexcept { young_.set_max_blocks(n); }
    [[nodiscard]] size_t young_used() const noexcept { return young_.used_bytes() + large_young_bytes_; }
    // minor 触发压力：大对象年轻代按 1/4 权重计入（大内存晚一点收，减少大对象临时分配的 GC 频率）
    [[nodiscard]] size_t minor_used() const noexcept { return young_.used_bytes() + large_young_bytes_ / 4u; }
    [[nodiscard]] size_t young_small_used() const noexcept { return young_.used_bytes(); }
    [[nodiscard]] size_t large_young_bytes() const noexcept { return large_young_bytes_; }
    [[nodiscard]] size_t old_bytes() const noexcept {
        const size_t b = old_.bytes();
        return b >= large_young_bytes_ ? b - large_young_bytes_ : 0;
    }
    // payload 原始块：在外块数 / 仍挂着块的原始块页数（不计入 old_bytes）
    [[nodiscard]] uint64_t old_raw_count() const noexcept { return old_.raw_count(); }
    [[nodiscard]] uint32_t old_raw_pages() const noexcept { return old_.raw_page_count(); }
    [[nodiscard]] size_t old_arena_count() const noexcept { return old_.arena_count(); }
    [[nodiscard]] size_t remembered_count() const noexcept { return remembered_.size(); }
    [[nodiscard]] size_t gray_count() const noexcept { return gray_.size(); }
    [[nodiscard]] bool has_pending_finalizers() const noexcept { return !final_queue_.empty(); }
    [[nodiscard]] bool can_drain_finalizers() const noexcept { return !final_queue_.empty() && finalizer_depth_ < 32; }
    // 立即排空待执行的终结器：由引擎在 GC 状态机之外（phase == Idle 的安全点）调用。
    // 回调是用户代码，可分配/重入 GC；队列会先整体挂根；finalizer_depth_ 限制嵌套 C 栈深度。
    void drain_pending_finalizers() { drain_finalizers(); }

    // 不跑终结器地释放全部对象/载荷/空间（VM 销毁顺序：先于 strtab/uid 表拆除）。
    void destroy_all();
    // 遍历全部已分配对象（诊断/统计；不保证顺序）。
    using ObjectFn = void (*)(void *ctx, GCObject *obj);
    void for_each_object(ObjectFn fn, void *ctx) const;
    // 只遍历年轻代（before_sweep(major=false) 用，避免每轮 minor 扫全堆）。
    void for_each_young_object(ObjectFn fn, void *ctx) const;

    [[nodiscard]] bool is_young(const void *p) const noexcept { return young_.owns(p); }
    [[nodiscard]] bool is_old(const GCObject *o) const noexcept { return hb_is_old(o); }
    // APICHECK：年轻代指针须是 Immix 当前分配位图里的对象起点（非内部指针/陈旧地址）。
    // 老年代非搬移，此处不做线性全链验证（避免 APICHECK 期 O(n) 每次 API 调用）。
    [[nodiscard]] bool is_valid_object_pointer(const void *p) const noexcept {
        if (!young_.owns(p))
            return true;
        return young_.object_start_for(p) == p;
    }

#ifdef PYLUA_APICHECK
    // 转发不变量（旧副本的头是指针类型条目：tt == T_FORWARD，其后 56 位是 Next 指针）：
    //   post=false：搬迁之后、年轻代清扫之前——转发条目的 Next 必须是合法对象地址、不指向自己、
    //               目标自身不再是转发条目；
    //   post=true ：清扫之后——旧副本已回收，任何仍被枚举到的对象都不得还是转发条目。
    void verify_forwarding(bool post);
#endif

    // APICHECK：NoGCGuard 计数。
    void enter_no_gc() noexcept {
#ifdef PYLUA_APICHECK
        ++no_gc_depth_;
#endif
    }
    void leave_no_gc() noexcept {
#ifdef PYLUA_APICHECK
        if (no_gc_depth_ > 0)
            --no_gc_depth_;
#endif
    }
    void assert_gc_allowed(const char *site) const;

    // per-Heap 中断代际检查/消费（避免多 VM 互相抢占 Ctrl+C）。
    // 快查内联：解释器回边/safepoint 每轮都查，跨 TU 调用是纯开销。
    [[nodiscard]] inline bool peek_interrupt() const noexcept {
        return g_interrupt_epoch.load(std::memory_order_acquire) != seen_interrupt_epoch_;
    }
    [[nodiscard]] bool take_interrupt() noexcept;

  private:
    struct ConservativeRange {
        void *lo;
        void *hi;
    };

    [[nodiscard]] GCObject *allocate_impl(TypeTag tt, size_t size) noexcept;
    [[nodiscard]] GCObject *allocate_nozero_impl(TypeTag tt, size_t size) noexcept;
    [[nodiscard]] GCObject *evacuate(GCObject *obj, ImmixBlock *blk = nullptr);
    [[nodiscard]] GCObject *resurrect_finalizer(GCObject *obj);
    void trace_roots();
    void trace_remembered(bool in_major_sweep = false);
    void filter_remembered();
    void verify_barriers();
    void resurrect_old_finalizers();
    void trace_object(GCObject *obj);
    void propagate(size_t budget_bytes = SIZE_MAX);
    void push_gray(GCObject *obj) noexcept;
    void drain_gray_overflow();
    void sweep_large_young() noexcept;
    static void drain_gray_cb(void *ud, GCObject *obj);
    void atomic_finish();
    void process_weak_slots();
    void drain_finalizers();
    // 老年代对象入记忆集（有 traverse 才入；已入集则跳过）。分配/晋升/复活/屏障共用。
    void register_remembered(GCObject *obj) noexcept;
    // 老年代弱类型对象（kTypeWeak）登记：minor 只重扫此表，不再遍历整条老年代链。
    void register_old_weak(GCObject *obj) noexcept;
    // 老年代终结候选（可终结实例/协程/类型标记）；atomic 复活后按表扫描，begin_sweep 前压缩。
    void register_old_finalizable(GCObject *obj) noexcept;
    bool is_finalizer_candidate(const GCObject *obj) const noexcept;
    void write_barrier_impl(GCObject *holder, Value value, int64_t chunk);
    bool dirty_eligible(const GCObject *obj) const noexcept;
    void dirty_mark_all(GCObject *obj);
    void dirty_mark_chunk(GCObject *obj, uint32_t chunk);

    static void visit_value_cb(void *ctx, Value *slot);
    static void visit_object_cb(void *ctx, GCObject **slot);
    static void visit_values_cb(void *ctx, Value *slots, uint32_t count);
    static void finalizer_scan_cb(void *ctx, GCObject *obj);
    static void trace_old_children_cb(void *ctx, GCObject *obj);
    static void visit_old_value_cb(void *ctx, Value *slot);
    static void visit_old_object_cb(void *ctx, GCObject **slot);
    static void visit_old_values_cb(void *ctx, Value *slots, uint32_t count);
    static void pin_all_cb(void *ctx, GCObject *obj);
    static void destroy_young_cb(void *ctx, GCObject *obj);
#ifdef PYLUA_APICHECK
    static void verify_forward_cb(void *ctx, GCObject *obj);
#endif

    Allocator alloc_;
    HeapConfig cfg_;
    TypeDescriptor types_[kTypeCount];

    RootStack roots_;
    ImmixSpace young_;
    OldSpace old_;

    std::vector<Value *> global_roots_;
    std::vector<ConservativeRange> conservative_ranges_;

    std::vector<GCObject *> gray_;
    std::vector<GCObject *> remembered_;
    std::vector<GCObject *> promoted_this_minor_;
    // 大对象年轻化：> large_object_threshold 的 Str/Bytes/Tuple/BigInt 仍落 OldSpace 大页，
    // 但未晋升前按 young 语义由 minor 标记/清扫（不搬移）；晋升后从表移除。
    std::vector<GCObject *> large_young_;
    size_t large_young_bytes_ = 0;
    std::vector<Value *> weak_slots_;
    std::vector<GCObject *> old_weak_;        // 老年代 kTypeWeak 对象（minor 弱槽重扫的独立集合）
    std::vector<GCObject *> old_finalizable_; // 老年代终结候选（替代 resurrect 全老年代遍历）
    std::vector<Value> final_queue_;
    // 大容器脏块位图（键=老年代 holder；块=64 槽；仅 remembered 大容器登记）
    std::unordered_map<GCObject *, std::vector<uint64_t>> dirty_chunks_;
    GCObject *last_dirty_holder_ = nullptr;
    std::vector<uint64_t> *last_dirty_bits_ = nullptr;

    ErrorState errors_;
    HeapHooks hooks_;
    uint8_t *eval_breaker_hint_ = nullptr;

    Phase phase_ = Phase::Idle;
    bool in_gc_ = false;
    bool promote_all_ = false;
    bool in_minor_ = false;
    bool no_move_ = false;
    bool destroyed_ = false;
    bool remembered_overflow_ = false;
    bool gray_overflow_ = false;
#ifdef PYLUA_APICHECK
    bool fw_post_ = false; // verify_forwarding：当前是清扫后复查
#endif

    uint8_t current_white_ = 0; // 0/1；本轮死色（白位翻转）
    uint8_t mark_epoch_ = 0;    // 1..3；增量 major 标记代际

    size_t minor_threshold_ = 256u * 1024u;
    size_t step_debt_ = 0;
    size_t sweep_window_alloc_ = 0;
    size_t traced_slot_bytes_ = 0;
    size_t moved_bytes_ = 0;
    size_t promoted_bytes_ = 0;
    uint32_t minor_count_ = 0;
    uint32_t major_count_ = 0;
    uint64_t dirty_chunk_scans_ = 0;
    uint64_t minor_pause_ns_total_ = 0;
    uint64_t minor_pause_ns_last_ = 0;
    uint64_t minor_pause_ns_max_ = 0;
    uint64_t major_step_count_ = 0;
    uint64_t major_step_ns_total_ = 0;
    uint64_t major_step_ns_last_ = 0;
    uint64_t major_step_ns_max_ = 0;
    uint64_t major_cycle_ns_total_ = 0;
    uint64_t major_cycle_ns_last_ = 0;
    uint64_t major_cycle_ns_max_ = 0;
    uint64_t major_cycle_start_ns_ = 0;
    uint64_t barrier_checks_ = 0;
    uint64_t alloc_bytes_total_ = 0;
    uint64_t copy_bytes_total_ = 0;
    uint64_t promote_bytes_total_ = 0;
    uint64_t start_ns_ = 0;
#ifdef PYLUA_APICHECK
    uint32_t no_gc_depth_ = 0;
#endif
    uint16_t finalizer_depth_ = 0; // 终结器 drain 嵌套深度（防 __del__ 递归打穿 C 栈）
    uint32_t seen_interrupt_epoch_ = 0;
};

// ---------------------------------------------------------------------------
// NoGCGuard：解包裸指针的唯一通行证
// ---------------------------------------------------------------------------
// Release：空类，零开销。
// APICHECK：构造/析构增减 Heap::no_gc_depth_；GC/重入入口断言为 0。
class NoGCGuard {
  public:
    explicit NoGCGuard(Heap &heap) noexcept;
    ~NoGCGuard();

    NoGCGuard(const NoGCGuard &) = delete;
    NoGCGuard &operator=(const NoGCGuard &) = delete;

  private:
#if defined(PYLUA_APICHECK)
    Heap *heap_ = nullptr;
#endif
};

// ---------------------------------------------------------------------------
// Root<T>：RAII 根槽
// ---------------------------------------------------------------------------
template <class T> class Handle;

template <class T> class Root {
    static_assert(std::is_base_of_v<GCObject, T>, "Root<T> 的 T 必须是 GCObject 派生类型");

  public:
    Root(Heap &heap, T *obj) : heap_(&heap) { init(v_ptrv(obj)); }
    explicit Root(Heap &heap, Value v) : heap_(&heap) { init(v); }
    ~Root() { reset(); }

    Root(const Root &) = delete;
    Root &operator=(const Root &) = delete;

    Root(Root &&other) noexcept : heap_(other.heap_), idx_(other.idx_) {
        other.heap_ = nullptr;
        other.idx_ = kNoRootIndex;
    }
    Root &operator=(Root &&other) noexcept {
        if (this != &other) {
            reset();
            heap_ = other.heap_;
            idx_ = other.idx_;
            other.heap_ = nullptr;
            other.idx_ = kNoRootIndex;
        }
        return *this;
    }

    [[nodiscard]] Handle<T> handle() const noexcept;
    [[nodiscard]] Value value() const noexcept {
        return heap_ && idx_ != kNoRootIndex ? heap_->roots().get(idx_) : VAL_NONE;
    }
    void set(Value v) noexcept {
        if (heap_ && idx_ != kNoRootIndex)
            heap_->roots().set(idx_, v);
    }
    void set(T *obj) noexcept { set(v_ptrv(obj)); }

    [[nodiscard]] T *raw(const NoGCGuard &) const noexcept { return static_cast<T *>(v_ptr(value())); }
    T *raw(NoGCGuard &&) const = delete;

    [[nodiscard]] RootStack *roots_ptr() const noexcept { return heap_ ? &heap_->roots() : nullptr; }
    [[nodiscard]] uint32_t index() const noexcept { return idx_; }

  private:
    void init(Value v) { idx_ = heap_->push_root(v); }

    void reset() noexcept {
        if (!heap_ || idx_ == kNoRootIndex)
            return;
        RootStack &r = heap_->roots();
        if (idx_ + 1 == r.size()) {
            r.truncate(idx_);
        } else {
            // 非栈顶销毁：留洞，避免破坏其它 Root 的槽。
            r.set(idx_, VAL_NONE);
        }
        heap_ = nullptr;
        idx_ = kNoRootIndex;
    }

    Heap *heap_ = nullptr;
    uint32_t idx_ = kNoRootIndex;
};

// ---------------------------------------------------------------------------
// Handle<T>：只读句柄，只能由 Root<T> 构造
// ---------------------------------------------------------------------------
template <class T> class Handle {
    static_assert(std::is_base_of_v<GCObject, T>, "Handle<T> 的 T 必须是 GCObject 派生类型");

  public:
    Handle(const Root<T> &root) noexcept : roots_(root.roots_ptr()), idx_(root.index()) {}

    Handle(const Handle &) = default;
    Handle &operator=(const Handle &) = default;

    // 禁止从裸指针隐式/显式构造：必须先有 Root<T>。
    Handle(T *) = delete;
    Handle &operator=(T *) = delete;

    [[nodiscard]] Value value() const noexcept { return roots_ ? roots_->get(idx_) : VAL_NONE; }

    // 解包裸指针必须出示 NoGCGuard。每次调用都从槽重新读取最新地址。
    [[nodiscard]] T *raw(const NoGCGuard &) const noexcept { return static_cast<T *>(v_ptr(value())); }
    T *raw(NoGCGuard &&) const = delete;

    [[nodiscard]] uint32_t index() const noexcept { return idx_; }

  private:
    RootStack *roots_ = nullptr;
    uint32_t idx_ = kNoRootIndex;
};

// ---------------------------------------------------------------------------
// RootScope：水位批量管理
// ---------------------------------------------------------------------------
class RootScope {
  public:
    explicit RootScope(Heap &heap) noexcept : heap_(&heap), wm_(heap.roots().watermark()) {}
    ~RootScope() {
        if (heap_)
            heap_->roots().truncate(wm_);
    }

    RootScope(const RootScope &) = delete;
    RootScope &operator=(const RootScope &) = delete;

    [[nodiscard]] uint32_t watermark() const noexcept { return wm_; }

    [[nodiscard]] uint32_t pin(Value v) { return heap_->push_root(v); }
    void set(uint32_t idx, Value v) noexcept { heap_->roots().set(idx, v); }
    [[nodiscard]] Value get(uint32_t idx) const noexcept { return heap_->roots().get(idx); }

    template <class T> [[nodiscard]] Root<T> root(T *obj) { return Root<T>(*heap_, obj); }
    [[nodiscard]] Root<GCObject> root(Value v) { return Root<GCObject>(*heap_, v); }

  private:
    Heap *heap_;
    uint32_t wm_;
};

// ---------------------------------------------------------------------------
// 内联定义（依赖 Heap 完整类型）
// ---------------------------------------------------------------------------
inline NoGCGuard::NoGCGuard(Heap &heap) noexcept {
#if defined(PYLUA_APICHECK)
    heap_ = &heap;
    heap.enter_no_gc();
#else
    (void)heap;
#endif
}

inline NoGCGuard::~NoGCGuard() {
#if defined(PYLUA_APICHECK)
    if (heap_)
        heap_->leave_no_gc();
#endif
}

template <class T> Handle<T> Root<T>::handle() const noexcept { return Handle<T>(*this); }

} // namespace pyl::mm

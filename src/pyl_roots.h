// pyl_roots.h — 栈协定、精确根(Root/Handle/RootScope)、NoGCGuard 与守卫
#pragma once
#include "pyl_runtime_api.h"

namespace pyl {

void *pyl_realloc_checked(VM &vm, void *p, size_t oldsz, size_t newsz);
// 栈顶收缩：[new_top, old_top) 槽清 VAL_NONE。栈收缩=槽死亡契约：不清则帧间残留死值在后续深调用把 top
// 推回时落入根扫描区，mark 已回收对象 → UAF 写。
inline void stack_shrink_top(Coroutine *co, uint32_t new_top) {
    uint32_t old = co->vs.top;
#ifdef PYLUA_APICHECK
    if (new_top > co->vs.size) { // 栈协议 APICHECK（Lua -DLUA_USE_APICHECK 同型）
        fprintf(stderr, "[apicheck] shrink_top 越界: %u > stacksize %u\n", new_top, co->vs.size);
        abort();
    }
#endif
    if (new_top < old) {
        co->vs.top = new_top;
        for (uint32_t i = new_top; i < old; i++)
            co->vs.slots[i] = VAL_NONE;
    } else if (new_top > old) {
        co->vs.top = new_top; // 语义完整性：入帧 bump 仍允许（不常用）
        if (new_top > co->vs.dead_wm)
            co->vs.dead_wm = new_top; // 只抬不降：不把未清写区误标成清水区（审计-11 M3）
    }
}
// 栈顶抬升契约：活窗 [0, stack_top) 恒为已初始化值。cleared_from = 调用方合法写入终点（调用约定实参寄存器位于 maxstack
// 之外、先写后抬——[old_top, cleared_from) 是实参不得清）；[max(old_top, cleared_from), new_top) 统一清 VAL_NONE
// 后抬升。一切抬升点必须经此入口：旧分散 bump 曾把未写槽圈进活窗 → 根扫描标记旧帧残留 → 滞后 UAF（栈协议洞族，16:500
// 真身）
inline void stack_raise_top(Coroutine *co, uint32_t new_top, uint32_t cleared_from) {
    if (new_top <= co->vs.top)
        return;
#ifdef PYLUA_APICHECK
    if (new_top > co->vs.size || cleared_from > new_top || co->vs.dead_wm < co->vs.top) {
        fprintf(stderr, "[apicheck] raise 契约违规: %u->%u cf=%u wm=%u size=%u\n", co->vs.top, new_top, cleared_from,
                co->vs.dead_wm, co->vs.size);
        abort();
    }
#endif
    uint32_t from = cleared_from > co->vs.top ? cleared_from : co->vs.top;
    for (uint32_t i = from; i < new_top; i++)
        co->vs.slots[i] = VAL_NONE;
    co->vs.top = new_top;
    // [old_top, cleared_from) 为调用方实参区（已写=可能脏）：只抬不降水位（审计-11 M3）
    if (new_top > co->vs.dead_wm)
        co->vs.dead_wm = new_top;
}
inline uint32_t gc_pin(VM &vm, Value v) {
    Coroutine *co = vm.co;
    if (co->roots_n == co->roots_cap) {
        if (co->roots_cap >= 0x40000000u)
            pyl_throw_oom(vm, (size_t)co->roots_cap * sizeof(Value));
        uint32_t nc = co->roots_cap ? co->roots_cap * 2 : 64;
        co->roots = (Value *)gc_block_grow_checked(vm, co->roots, (size_t)co->roots_cap * sizeof(Value),
                                                   (size_t)nc * sizeof(Value));
        co->roots_cap = nc;
    }
    uint32_t slot = co->roots_n++;
    co->roots[slot] = v;
    return slot;
}
inline void gc_unpin_at(Coroutine *co, uint32_t slot) {
#ifdef PYLUA_APICHECK
    if (slot >= co->roots_n) { // 陈旧 / 越界句柄：错 unpin 致命
        fprintf(stderr, "[apicheck] gc_unpin: 句柄越界或陈旧 slot=%u n=%u\n", slot, co->roots_n);
        abort();
    }
#endif
    co->roots[slot] = VAL_NONE;
    if (co->roots_n == slot + 1)
        co->roots_n = slot;
}
inline void gc_unpin(VM &vm, uint32_t slot) { gc_unpin_at(vm.co, slot); }

// ============ 地址锚根（Root<Value> 地址锚态底层）============
// Root<Value>(RootLocalTag, vm, local) 直接持有“局部变量地址”，GC 根扫描对该地址执行
// gc_mark_value，局部量本身随搬迁更新。单线程 VM：侵入链 + 计数水位，无原子/无锁。
// 链节点 AddrRootNode 是 POD；调度循环用裸 AddrRootNode + addr_root_attach/detach——
// 正常出口显式摘链，展开出口按水位批量摘除。
// 挂在当前 Coroutine 上（per-Coroutine 隔离，避免 stackful Fiber 挂起/切换/回收时水位错乱或悬垂）。
struct AddrRootNode {
    Coroutine *co;
    Value *p;
    AddrRootNode *prev;
    AddrRootNode *next;
    bool linked;
};
inline Coroutine *pyl_addr_root_co(VM &vm) { return vm.co ? vm.co : &vm.main_co; }
inline uint32_t pyl_addr_root_depth(const VM &vm) {
    const Coroutine *co = vm.co ? vm.co : &vm.main_co;
    return co->addr_root_n;
}
inline void addr_root_attach(VM &v, AddrRootNode &n, Value &local) {
    Coroutine *co = pyl_addr_root_co(v);
    n.co = co;
    n.p = &local;
    n.prev = nullptr;
    n.next = co->addr_roots;
    n.linked = true;
    if (n.next)
        n.next->prev = &n;
    co->addr_roots = &n;
    co->addr_root_n++;
}
inline void addr_root_detach(AddrRootNode &n) {
    if (!n.linked)
        return;
    Coroutine *co = n.co;
    if (n.prev)
        n.prev->next = n.next;
    else if (co->addr_roots == &n)
        co->addr_roots = n.next;
    if (n.next)
        n.next->prev = n.prev;
    n.prev = n.next = nullptr;
    n.p = nullptr;
    n.linked = false;
    if (co->addr_root_n)
        co->addr_root_n--;
}
// 落点水位：入口记 count；落点把被抛弃帧里的地址锚根批量摘除（不跑析构）。
inline void pyl_addr_root_land_co(Coroutine *co, uint32_t mark) {
    if (!co)
        return;
#ifdef PYLUA_APICHECK
    if (co->addr_root_n < mark) {
        fprintf(stderr, "[apicheck] Root<Value> 地址锚水位倒挂: n=%u < mark=%u\n", co->addr_root_n, mark);
        abort();
    }
#endif
    while (co->addr_root_n > mark && co->addr_roots) {
        AddrRootNode *n = co->addr_roots;
        co->addr_roots = n->next;
        if (co->addr_roots)
            co->addr_roots->prev = nullptr;
        n->prev = n->next = nullptr;
        n->p = nullptr;
        n->linked = false;
        co->addr_root_n--;
    }
}
inline void pyl_addr_root_land(VM &vm, uint32_t mark) {
    pyl_addr_root_land_co(pyl_addr_root_co(vm), mark);
}
// StrBuf 的 RAII 守卫：析构确定性释放缓冲（finish() 已清 p，free_buf 幂等），
// 正常出口与异常展开都无需手工清理链。
struct SbGuard {
    VM &vm;
    StrBuf *sb;
    SbGuard(VM &vm_, StrBuf &s) : vm(vm_), sb(&s) {}
    ~SbGuard() { sb->free_buf(vm); }
    SbGuard(const SbGuard &) = delete;
    SbGuard &operator=(const SbGuard &) = delete;
};
// RootScope 水位：roots 数组的精确上界。批量 pin 一次性回收，LIFO 配对。
inline uint32_t gc_pin_frame(VM &vm) { return vm.co->roots_n; }
inline void gc_unpin_frame(VM &vm, uint32_t frame) {
    Coroutine *co = vm.co;
    // 水位只能回收、不能回抬；截断时清空 [frame, roots_n) 防陈旧 Value 留槽。
    if (frame >= co->roots_n)
        return;
    for (uint32_t i = frame; i < co->roots_n; i++)
        co->roots[i] = VAL_NONE;
    co->roots_n = frame;
}

// ============ 作用域根（精确根）============
// native/host 的唯一临时根机制：所有跨 safepoint 的活值必须进入 roots[0, roots_n)。
struct RootScope {
    // 可变槽句柄：只在所属作用域内有效（出作用域即失效；无代际校验——它不跨函数传递）。
    struct Slot {
        uint32_t idx;
    };
    VM &vm;
    Coroutine *co;
    uint32_t wm;
    explicit RootScope(VM &vm_) : vm(vm_), co(vm_.co), wm(co->roots_n) {}
    ~RootScope() {
#ifdef PYLUA_APICHECK
        if (vm.co != co || co->roots_n < wm) { // 协程被切换 / 水位被压到作用域入口之下
            fprintf(stderr, "[apicheck] RootScope 析构: vm.co 变更或水位倒挂 (roots %u < %u)\n", co->roots_n, wm);
            abort();
        }
#endif
        uint32_t n = co->roots_n;
        if (n > wm) {
            for (uint32_t i = wm; i < n; i++)
                co->roots[i] = VAL_NONE;
            co->roots_n = wm;
        }
    }
    RootScope(const RootScope &) = delete;
    RootScope &operator=(const RootScope &) = delete;
    // 不提供返回原值的 keep。
    //   pin(v)            —— 只挂根、不返回；用于“钉住即可、后续不再取旧值”的现场。
    //   slot(v)/get(s)    —— 会换值的槽；可搬对象一律走这条。
    //   keep_nonmoving(p) —— 仅限结构性非移动类型（Type/Proto/Module/Coroutine/...），
    //                        返回原指针；可搬类型没有重载，误用即编译失败。
    void pin(Value v) { gc_pin(vm, v); }
    Slot slot(Value v) { return Slot{gc_pin(vm, v)}; }  // 可变槽（累加器 / 当前元素）
    void set(Slot s, Value v) { co->roots[s.idx] = v; } // 换值不换槽
    [[nodiscard]] Value get(Slot s) const { return co->roots[s.idx]; }
#define PYL_KEEP_NONMOVING(T)                                                                                          \
    T *keep_nonmoving(T *p) {                                                                                          \
        if (p)                                                                                                         \
            gc_pin(vm, v_ptrv(p));                                                                                     \
        return p;                                                                                                      \
    }
    PYL_KEEP_NONMOVING(Type)
    PYL_KEEP_NONMOVING(Proto)
    PYL_KEEP_NONMOVING(Module)
    PYL_KEEP_NONMOVING(Coroutine)
    PYL_KEEP_NONMOVING(FrameObj)
    PYL_KEEP_NONMOVING(MonitorState)
    PYL_KEEP_NONMOVING(File)
    PYL_KEEP_NONMOVING(Regex)
    PYL_KEEP_NONMOVING(ReMatch)
    PYL_KEEP_NONMOVING(Decimal)
    PYL_KEEP_NONMOVING(DecCtx)
    PYL_KEEP_NONMOVING(Channel)
    PYL_KEEP_NONMOVING(ThreadH)
    PYL_KEEP_NONMOVING(WeakRef)
    PYL_KEEP_NONMOVING(PluginObj)
    PYL_KEEP_NONMOVING(Shape)
    PYL_KEEP_NONMOVING(Native)
    PYL_KEEP_NONMOVING(Upvalue)
    PYL_KEEP_NONMOVING(LruCache)
    PYL_KEEP_NONMOVING(SharedObj)
#undef PYL_KEEP_NONMOVING
};

// ============ NoGCGuard / typed Root<T> / Handle<T> ============
// 把“解包裸指针”变成必须出示令牌的显式动作。
// Release 下 NoGCGuard 为空类；APICHECK 下维护 vm.no_gc_depth，GC/重入入口断言为 0。
struct NoGCGuard {
#ifdef PYLUA_APICHECK
    VM &vm;
    explicit NoGCGuard(VM &vm_) : vm(vm_) {
        ++vm.no_gc_depth;
        if (vm.gc.heap)
            vm.gc.heap->enter_no_gc();
    }
    ~NoGCGuard() {
        if (vm.no_gc_depth)
            --vm.no_gc_depth;
        if (vm.gc.heap)
            vm.gc.heap->leave_no_gc();
    }
    NoGCGuard(const NoGCGuard &) = delete;
    NoGCGuard &operator=(const NoGCGuard &) = delete;
#else
    explicit NoGCGuard(VM &) {}
    NoGCGuard(const NoGCGuard &) = delete;
    NoGCGuard &operator=(const NoGCGuard &) = delete;
#endif
};

inline void gc_assert_allowed(VM &vm, const char *site) {
#ifdef PYLUA_APICHECK
    if (vm.no_gc_depth != 0) {
        fprintf(stderr, "[apicheck] FATAL: GC/reentry at %s inside NoGCGuard (depth=%u)\n", site ? site : "?",
                vm.no_gc_depth);
        abort();
    }
#else
    (void)vm;
    (void)site;
#endif
}

// ============ P0：重入/调用深度守卫（RAII）============
// 两层硬上限相互独立：
//   CallDepthGuard —— C++ 调用入口嵌套（pyl_call_kw/pyl_resume/插件桥）；异常展开自动递减。
//   ReentryGuard   —— native/脚本重入深度别名（描述符/魔术/插件回调越界）；同样 RAII。
// 另附独立 C 栈余量检查：Python 帧递归走 VM 栈（push_pyframe 按 PYL_MAX_FRAME_DEPTH），
// 但任何经 C++ 调用链展开的重入都必须先过 C 栈余量守卫，避免在 OS 栈上先撞墙。
constexpr uint32_t PYL_MAX_CALL_DEPTH = 512;
constexpr uint32_t PYL_MAX_REENTRY_DEPTH = 512;
constexpr uint32_t PYL_MAX_FRAME_DEPTH = 10000;        // 纯 Python 帧硬上限（VM 栈另由 PYL_MAX_STACK 把守）
constexpr uintptr_t PYL_C_STACK_MARGIN = 256u * 1024u; // 距当前线程栈底至少保留的 C 栈字节数
constexpr uintptr_t PYL_C_STACK_BUDGET = 512u * 1024u; // 平台无线程栈边界查询时的锚点回退预算
bool pyl_c_stack_over_budget(const VM &vm);

struct CallDepthGuard {
    VM &vm;
    CallDepthGuard(VM &vm_, const char *site) : vm(vm_) {
        if (vm.call_depth >= PYL_MAX_CALL_DEPTH || pyl_c_stack_over_budget(vm))
            pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded (%s)", site);
        vm.call_depth++;
    }
    ~CallDepthGuard() {
        if (vm.call_depth)
            vm.call_depth--;
    }
    CallDepthGuard(const CallDepthGuard &) = delete;
    CallDepthGuard &operator=(const CallDepthGuard &) = delete;
};

struct ReentryGuard {
    VM &vm;
    ReentryGuard(VM &vm_, const char *site, bool check_c_stack = true) : vm(vm_) {
        if (vm.reentry_depth >= PYL_MAX_REENTRY_DEPTH || (check_c_stack && pyl_c_stack_over_budget(vm)))
            pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded in reentry (%s)", site);
        vm.reentry_depth++;
    }
    ~ReentryGuard() {
        if (vm.reentry_depth)
            vm.reentry_depth--;
    }
    ReentryGuard(const ReentryGuard &) = delete;
    ReentryGuard &operator=(const ReentryGuard &) = delete;
};

// ---- 阶段10：Native 能力标记 / 禁止切换守卫 ----
enum NativeFlags : uint32_t {
    NF_MAY_GC = 1u << 0,
    NF_MAY_YIELD = 1u << 1,
    NF_MAY_REENTER = 1u << 2,
    NF_BLOCKING = 1u << 3,
    NF_NO_SWITCH = 1u << 4,
    NF_THREAD_SAFE = 1u << 5,
};
enum NativeMode : uint8_t {
    NATIVE_SYNC = 0,
    NATIVE_COOPERATIVE = 1,
    NATIVE_BLOCKING = 2,
};
// NoSwitchGuard 独立于 NoGCGuard：只禁止 Fiber 切换/抢占，不隐含禁止 GC。
// 必须作用于当前 Coroutine（每 Fiber 独立深度）；跨越 Fiber 切换的守卫会随该 Fiber 挂起保留。
struct NoSwitchGuard {
    VM &vm;
    Coroutine *co;
    bool armed;
    explicit NoSwitchGuard(VM &vm_) : vm(vm_), co(vm_.co), armed(false) {
        if (co) {
            co->no_switch_depth++;
            armed = true;
        }
    }
    ~NoSwitchGuard() {
        if (armed && co && co->no_switch_depth)
            co->no_switch_depth--;
    }
    NoSwitchGuard(const NoSwitchGuard &) = delete;
    NoSwitchGuard &operator=(const NoSwitchGuard &) = delete;
};
inline bool fiber_can_switch(const VM &vm) {
    const Coroutine *co = vm.co;
    if (!co)
        return false;
    return co->no_switch_depth == 0 && co->status != CO_DEAD;
}

template <class T> class Handle;

// Root<T>：占一个精确根槽；析构退回。T 的首成员必须是 GCObject h（旧对象模型不继承）。
template <class T> class Root {
  public:
    Root(VM &vm, T *obj) : vm_(&vm), co_(vm.co), idx_(obj ? gc_pin(vm, v_ptrv(obj)) : 0xFFFFFFFFu) {}
    explicit Root(VM &vm, Value v)
        : vm_(&vm), co_(vm.co), idx_(v_is_ptr(v) || v != VAL_NONE ? gc_pin(vm, v) : 0xFFFFFFFFu) {}
    ~Root() {
        if (co_ && idx_ != 0xFFFFFFFFu)
            gc_unpin_at(co_, idx_);
    }
    Root(const Root &) = delete;
    Root &operator=(const Root &) = delete;

    [[nodiscard]] Handle<T> handle() const;
    [[nodiscard]] Value value() const { return (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE; }
    // 空根（VAL_NONE）首次写入非 None 值时懒分配槽：调用点可无开销地声明可空 kw 根。
    void set(Value v) {
        if (idx_ == 0xFFFFFFFFu) {
            if (v == VAL_NONE)
                return;
            if (vm_) {
                co_ = vm_->co;
                idx_ = gc_pin(*vm_, v);
            }
        } else {
            co_->roots[idx_] = v;
        }
    }
    void set(T *p) { set(p ? v_ptrv(p) : VAL_NONE); }
    // 裸指针只能凭 NoGCGuard 取出；每次调用都从根槽重读最新地址。
    [[nodiscard]] T *raw(const NoGCGuard &) const {
        Value v = value();
        return (v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr;
    }
    T *raw(NoGCGuard &&) const = delete;
    // 收紧的成员访问代理：operator-> 不暴露可落盘的裸 T*，仅允许单次完整表达式内即时成员访问；
    // 每次 -> 从根槽重取最新地址。需要保存裸指针时一律走 raw(NoGCGuard)。
    struct Arrow {
        T *p;
        [[nodiscard]] T *operator->() const noexcept { return p; }
    };
    [[nodiscard]] Arrow operator->() const {
        Value v = value();
        return Arrow{(v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr};
    }
    explicit operator bool() const { return v_is_ptr(value()); }
    void rebind(T *o) { set(o); }

  private:
    template <class U> friend class Handle;
    VM *vm_;
    mutable Coroutine *co_;
    mutable uint32_t idx_;
};

struct RootLocalTag {};
// Root<Value>：统一未定型 Value 根。
//   根槽态：Root(VM&, Value) —— 槽内真相，get() 返回当前值；
//   地址锚态：Root(VM&, RootLocalTag, Value& local) —— GC 直接写回局部变量。
template <> class Root<Value> {
  public:
    Root(VM &vm, Value v) : vm_(&vm), co_(vm.co), idx_(gc_pin(vm, v)), anchored_(false) {}
    Root(RootLocalTag, VM &vm, Value &local) : vm_(&vm), co_(nullptr), idx_(0xFFFFFFFFu), anchored_(true) {
        addr_root_attach(vm, node_, local);
    }
    ~Root() {
        if (anchored_)
            addr_root_detach(node_);
        else if (co_ && idx_ != 0xFFFFFFFFu)
            gc_unpin_at(co_, idx_);
    }
    Root(const Root &) = delete;
    Root &operator=(const Root &) = delete;
    void check_co() const {
#ifdef PYLUA_APICHECK
        if (!anchored_ && vm_ && co_ && vm_->co != co_) {
            fprintf(stderr, "[apicheck] Root<Value>: 协程切换后仍使用原槽 (co=%p cur=%p)\n", (void *)co_,
                    (void *)vm_->co);
            abort();
        }
#endif
    }
    [[nodiscard]] Value get() const {
        if (anchored_)
            return node_.p ? *node_.p : VAL_NONE;
        check_co();
        return (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE;
    }
    operator Value() const { return get(); }
    [[nodiscard]] Value value() const { return get(); }
    void set(Value v) {
        if (anchored_) {
            if (node_.p)
                *node_.p = v;
            return;
        }
        check_co();
        if (idx_ == 0xFFFFFFFFu) {
            if (v == VAL_NONE)
                return;
            if (vm_) {
                co_ = vm_->co;
                idx_ = gc_pin(*vm_, v);
            }
        } else {
            co_->roots[idx_] = v;
        }
    }
    void rebind(Value v) { set(v); }
    // 放弃本根：落点已按水位把槽批量作废时，析构不得再对陈旧槽 unpin。
    void dismiss() {
        if (anchored_) {
            addr_root_detach(node_);
            anchored_ = false;
        } else {
            idx_ = 0xFFFFFFFFu;
        }
    }

  private:
    VM *vm_;
    Coroutine *co_;
    uint32_t idx_;
    bool anchored_;
    AddrRootNode node_;
};

// 根槽 → Value 的统一无裸转换；内部调用点 `v_ptrv(root)` 一律取根槽真相。
template <class T> inline Value v_ptrv(const Root<T> &r) { return r.value(); }
inline Value v_ptrv(const Root<Value> &r) { return r.value(); }
// Root<List> 直传 list_push/list_reserve：扩容不产生 GC 点，NoGCGuard 窗口内取槽现地址。
inline void list_push(VM &vm, const Root<List> &l, Value v) {
    NoGCGuard ng(vm);
    list_push(vm, l.raw(ng), v);
}
inline void list_reserve(VM &vm, const Root<List> &l, uint32_t need) {
    NoGCGuard ng(vm);
    list_reserve(vm, l.raw(ng), need);
}

// Handle<T>：Root 的只读索引视图；只能由 Root<T> 构造（绑定创建时协程槽）。
// 支持空句柄（co_=nullptr，value()=VAL_NONE）用于可选参数（如 native 的 kw）：
// operator bool 以“槽内是否为对象指针”判定；raw 对空/非指针返回 nullptr。
// 收紧：不提供 operator->()；取裸指针一律 raw(NoGCGuard)（APICHECK 校验协程归属）。
// 归属校验字段严格包在 PYLUA_APICHECK 下，Release 保持 co_+idx_ 轻量视图。
template <class T> class Handle {
  public:
    Handle()
        : co_(nullptr), idx_(0xFFFFFFFFu)
#ifdef PYLUA_APICHECK
          ,
          vm_(nullptr)
#endif
    {
    }
    Handle(const Root<T> &r)
        : co_(r.co_), idx_(r.idx_)
#ifdef PYLUA_APICHECK
          ,
          vm_(r.vm_)
#endif
    {
    }
    Handle(const Handle &) = default;
    Handle &operator=(const Handle &) = default;

    Handle(T *) = delete;
    Handle &operator=(T *) = delete;

    void check_co() const {
#ifdef PYLUA_APICHECK
        if (vm_ && co_ && vm_->co != co_) {
            fprintf(stderr, "[apicheck] Handle: 协程切换后仍使用原槽 (co=%p cur=%p)\n", (void *)co_, (void *)vm_->co);
            abort();
        }
#endif
    }
    [[nodiscard]] Value value() const {
        check_co();
        return (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE;
    }
    [[nodiscard]] explicit operator bool() const {
        Value v = value();
        return v_is_ptr(v) && v_ptr(v) != nullptr;
    }
    [[nodiscard]] bool is_none() const { return !static_cast<bool>(*this); }
    [[nodiscard]] T *raw(const NoGCGuard &) const {
        Value v = value();
        return (v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr;
    }
    T *raw(NoGCGuard &&) const = delete;
    // 收紧的成员访问代理：operator-> 不再返回可直接落盘的裸 T*（裸指针只能走 raw(NoGCGuard)），
    // 仅允许单次完整表达式内的即时成员访问；每次 -> 仍从根槽重取最新地址并校验协程归属。
    struct Arrow {
        T *p;
        [[nodiscard]] T *operator->() const noexcept { return p; }
    };
    [[nodiscard]] Arrow operator->() const {
        check_co();
        Value v = (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE;
        return Arrow{(v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr};
    }

  private:
    Coroutine *co_;
    uint32_t idx_;
#ifdef PYLUA_APICHECK
    VM *vm_;
#endif
};

template <class T> Handle<T> Root<T>::handle() const {
    if (idx_ == 0xFFFFFFFFu && vm_) {
        co_ = vm_->co;
        idx_ = gc_pin(*vm_, VAL_NONE);
    }
    return Handle<T>(*this);
}
// 显式根桥：把裸可移动指针/已有 Handle 接入 Handle<T> 参数（裸指针返回临时 Root<T>，
// 生命周期覆盖整条调用表达式；Handle 原样透传不额外占槽）。直接传裸指针到 Handle 仍编译报错。
template <class T> inline Root<T> root_arg(VM &vm, T *p) { return Root<T>(vm, p); }
template <class T> inline Root<T> root_arg(VM &vm, std::nullptr_t) { return Root<T>(vm, static_cast<T *>(nullptr)); }
template <class T> inline Handle<T> root_arg(VM &, Handle<T> h) { return h; }
template <class T> inline Handle<T> root_arg(VM &, const Root<T> &r) { return r.handle(); }
// 迭代器+当前元素双根（元素 pin 咽喉点化后保留为纵深防御）：next 命中即刷新元素槽。
struct IterGuard {
    VM &vm;
    Root<Value> pit, pelem;
    IterGuard(VM &vm_, Value src) : vm(vm_), pit(vm_, pyl_getiter(vm_, src)), pelem(vm_, VAL_NONE) {}
    IterGuard(const IterGuard &) = delete;
    IterGuard &operator=(const IterGuard &) = delete;
    bool next(Value *out) {
        Value iv = pit.get(); // 迭代器可能被搬迁：从根槽重取（创建期协程）
        if (!pyl_iternext(vm, iv, out))
            return false;
        pelem.rebind(*out); // 当前元素刷新到创建期协程根槽
        return true;
    }
    void rebind(Value v) { pelem.rebind(v); }
};
// ============ 禁 GC 守卫 ============
// 构造把禁 GC 计数加一；析构把计数恢复成构造时的值（覆盖窗口内脚本不配对的
// gc.disable()/enable()）。纯 RAII，异常展开自动恢复。
struct GcPause {
    VM &vm;
    uint8_t pause0;
    uint32_t depth0;
    explicit GcPause(VM &vm_) : vm(vm_), pause0(vm_.gc.user_pause), depth0(vm_.pause_n) {
        if (vm.gc.user_pause != 0xFF)
            vm.gc.user_pause++;
        vm.pause_n++;
    }
    ~GcPause() {
        vm.gc.user_pause = pause0;
        vm.pause_n = depth0;
    }
    GcPause(const GcPause &) = delete;
    GcPause &operator=(const GcPause &) = delete;
};

// ============ 搬迁冻结守卫 ============
// 复杂 native 算法仍持裸对象指针/缓冲时使用：只禁止复制搬迁，GC 照常回收（存活值仍须挂根）。
// 作用域结束自动解除；须覆盖整个持裸指针区间（异常展开同样走析构）。
struct MoveFreeze {
    VM &vm;
    explicit MoveFreeze(VM &vm_) : vm(vm_) { vm.gc.move_freeze++; }
    ~MoveFreeze() { vm.gc.move_freeze--; }
    MoveFreeze(const MoveFreeze &) = delete;
    MoveFreeze &operator=(const MoveFreeze &) = delete;
};

} // namespace pyl

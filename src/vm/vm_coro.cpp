// vm_coro.cpp — OS 栈保留、Frame/Upvalue 池、协程与 inline resume、顶层入口

#include "vm_internal.h"
#include "../core/fiber_event.h"

#include <memory>
#include <new>

namespace pyl {

bool pyl_c_stack_over_budget(const VM &vm) {
    volatile char anchor = 0;
    uintptr_t cur = (uintptr_t)&anchor;
    uintptr_t low = 0, high = 0;
    // 阶段3：当前运行在独立 Fiber C 栈时，使用该 FiberContext 的栈界判断；
    // 不能拿线程栈锚点与 Fiber 栈地址相减（会误判 C 栈耗尽）。
    // stackless generator 自身无 fiber_ctx：沿 prev 链找所在 Fiber（main_co/Fiber/GreenThread）。
    for (Coroutine *c = vm.co; c; c = c->prev) {
        if (!c->fiber_ctx)
            continue;
        uintptr_t flo = c->fiber_ctx->stack_low();
        uintptr_t fhi = c->fiber_ctx->stack_high();
        if (flo && fhi && cur >= flo && cur < fhi)
            return (cur - flo) < PYL_C_STACK_MARGIN;
        break;
    }
#ifdef _WIN32
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    low = (uintptr_t)lo;
    high = (uintptr_t)hi;
#elif defined(__linux__)
    static thread_local uintptr_t t_lo = 0, t_hi = 0;
    static thread_local bool t_init = false;
    if (!t_init) {
        t_init = true;
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            void *base = nullptr;
            size_t sz = 0;
            if (pthread_attr_getstack(&attr, &base, &sz) == 0 && base && sz) {
                t_lo = (uintptr_t)base;
                t_hi = t_lo + sz;
            }
            pthread_attr_destroy(&attr);
        }
    }
    low = t_lo;
    high = t_hi;
#endif
    if (low && high && cur >= low && cur < high) {
        // 支持平台栈向低地址增长；距离栈底不足 PYL_C_STACK_MARGIN 视为预算耗尽。
        return (cur - low) < PYL_C_STACK_MARGIN;
    }
    if (!vm.c_stack_base)
        return false;
    uintptr_t used = vm.c_stack_base > cur ? vm.c_stack_base - cur : cur - vm.c_stack_base;
    return used > PYL_C_STACK_BUDGET;
}

// ---- 栈与调用帧 ----
#define PYL_MAX_STACK (1024u * 1024u)

// ---- 预留虚拟地址栈（item 6）----
// 每个协程 reserve 8MB 地址空间、按需 commit；栈基址永不变化，grow 不再搬移/translate。
// commit 粒度按 4KB 页（512 Values）对齐。reserve 失败回退旧的 alloc_fn+搬移路径。
static uint32_t stack_commit_grain() {
    static uint32_t grain = []() -> uint32_t {
        size_t pg = 4096;
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        if (si.dwPageSize >= sizeof(Value))
            pg = (size_t)si.dwPageSize;
#else
        long sz = sysconf(_SC_PAGESIZE);
        if (sz > 0 && (size_t)sz >= sizeof(Value))
            pg = (size_t)sz;
#endif
        uint32_t g = (uint32_t)(pg / sizeof(Value));
        return g ? g : 512u;
    }();
    return grain;
}
static inline uint32_t stack_page_round(uint32_t n) {
    uint32_t g = stack_commit_grain();
    return ((n + g - 1) / g) * g;
}
static bool stack_os_commit(Value *base, uint32_t oldsz, uint32_t newsz) {
    uint32_t from = stack_page_round(oldsz), to = stack_page_round(newsz);
    if (to <= from)
        return true;
#ifdef _WIN32
    return VirtualAlloc((char *)base + (size_t)from * sizeof(Value), (size_t)(to - from) * sizeof(Value), MEM_COMMIT,
                        PAGE_READWRITE) != nullptr;
#else
    return mprotect((char *)base + (size_t)from * sizeof(Value), (size_t)(to - from) * sizeof(Value),
                    PROT_READ | PROT_WRITE) == 0;
#endif
}
static void stack_os_decommit(Value *base, uint32_t oldsz, uint32_t newsz) {
    uint32_t from = stack_page_round(newsz), to = stack_page_round(oldsz);
    if (to <= from)
        return;
#ifdef _WIN32
    VirtualFree((char *)base + (size_t)from * sizeof(Value), (size_t)(to - from) * sizeof(Value), MEM_DECOMMIT);
#else
    mprotect((char *)base + (size_t)from * sizeof(Value), (size_t)(to - from) * sizeof(Value), PROT_NONE);
#endif
}
Value *stack_reserve(VM &vm, uint32_t want, uint32_t *size_out, uint8_t *os_out) {
    uint32_t sz = stack_page_round(want);
    if (sz > PYL_MAX_STACK)
        sz = PYL_MAX_STACK;
    const size_t resv = (size_t)PYL_MAX_STACK * sizeof(Value);
#ifdef _WIN32
    void *p = VirtualAlloc(nullptr, resv, MEM_RESERVE, PAGE_NOACCESS);
    if (p && VirtualAlloc(p, (size_t)sz * sizeof(Value), MEM_COMMIT, PAGE_READWRITE)) {
        Value *q = (Value *)p;
        for (uint32_t i = 0; i < sz; i++)
            q[i] = VAL_NONE; // OS 零页 != VAL_NONE：初栈契约全 NONE
        *size_out = sz;
        *os_out = 1;
        return q;
    }
    if (p)
        VirtualFree(p, 0, MEM_RELEASE);
#else
    void *p = mmap(nullptr, resv, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p != MAP_FAILED && mprotect(p, (size_t)sz * sizeof(Value), PROT_READ | PROT_WRITE) == 0) {
        Value *q = (Value *)p;
        for (uint32_t i = 0; i < sz; i++)
            q[i] = VAL_NONE;
        *size_out = sz;
        *os_out = 1;
        return q;
    }
    if (p != MAP_FAILED)
        munmap(p, resv);
#endif
    Value *q = (Value *)gc_block_alloc(vm, (size_t)sz * sizeof(Value));
    if (!q)
        return nullptr;
    for (uint32_t i = 0; i < sz; i++)
        q[i] = VAL_NONE;
    *size_out = sz;
    *os_out = 0;
    return q;
}
void stack_release(VM &vm, Value *p, uint32_t size, uint8_t os) {
    if (!p)
        return;
#ifdef _WIN32
    if (os) {
        VirtualFree(p, 0, MEM_RELEASE);
        return;
    }
#else
    if (os) {
        munmap(p, (size_t)PYL_MAX_STACK * sizeof(Value));
        return;
    }
#endif
    gc_block_free(vm, p, (size_t)size * sizeof(Value));
}

// 栈块搬迁公共平移段（grow/shrink 共用，Lua correctstack 同型 + 🔴1 修复）
static void stack_translate(VM &vm, Coroutine *co, Value *ns, uint32_t nsz) {
    // Lua luaD_reallocstack 同型
    uint32_t keep = nsz < co->vs.size ? nsz : co->vs.size;
    if (keep)
        memcpy(ns, co->vs.slots, keep * sizeof(Value));
    for (uint32_t i = keep; i < nsz; i++)
        ns[i] = VAL_NONE;
    intptr_t delta = (intptr_t)(ns - co->vs.slots);
    for (Frame *c = frame_stack_base(co->fs); c; c = c->next) {
        if (c->func)
            c->func += delta;
        if (c->base)
            c->base += delta;
    }
    for (Upvalue *u = co->open_upvals; u; u = u->next_open) {
        if (u->slot)
            u->slot += delta;
    }
}

// 旧栈投毒（法证，PYLUA_GC_POISON 门控）：Heap 迁移后退役。
static void stack_poison_old(VM &vm, Value *old, uint32_t oldsz) {
    (void)vm;
    (void)old;
    (void)oldsz;
}

void stack_grow_slow(VM &vm, Coroutine *co, uint32_t need) {
    if (need <= co->vs.size)
        return;
    if (vm.fiber_limits.max_value_stack && need > vm.fiber_limits.max_value_stack)
        pyl_error(vm, EXC_MEMORY, "fiber value stack limit exceeded (%u)", vm.fiber_limits.max_value_stack);
    if (need > PYL_MAX_STACK)
        pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded (stack overflow)");
    uint32_t nsz = co->vs.size ? co->vs.size : 16u;
    while (nsz < need)
        nsz *= 2;
    if (nsz > PYL_MAX_STACK)
        nsz = PYL_MAX_STACK;
    if (co->vs.os_reserved) {
        // 预留段内只 commit：base 不变，Frame/Upvalue/裸指针全部保持有效
        if (!stack_os_commit(co->vs.slots, co->vs.size, nsz))
            pyl_throw_oom(vm, (size_t)nsz * sizeof(Value));
        for (uint32_t i = co->vs.size; i < nsz; i++)
            co->vs.slots[i] = VAL_NONE;
        co->vs.size = nsz;
        return; // 清水位 dead_wm 不变：[dead_wm, 旧 stacksize) 本就 VAL_NONE
    }
    Value *ns = (Value *)gc_block_alloc_checked(vm, (size_t)nsz * sizeof(Value));
#ifdef PYL_VM_TRACE
    fprintf(stderr, "[stk] GROW co=%p %u->%u top=%u\n", (void *)co, co->vs.size, nsz, co->vs.top);
#endif
    stack_translate(vm, co, ns, nsz);
    stack_poison_old(vm, co->vs.slots, co->vs.size);
    gc_block_free(vm, co->vs.slots, (size_t)co->vs.size * sizeof(Value));
    co->vs.slots = ns;
    co->vs.size = nsz;
}

// pyl.h gc_pin 的扩容后端（stack_grow 对外薄封装）
void stack_ensure(VM &vm, Coroutine *co, uint32_t need) { stack_grow(vm, co, need); }

// Lua 5.4 luaD_shrinkstack 移植：GC 收尾按帧水位收缩栈内存。
void stack_shrink_memory(VM &vm, Coroutine *co) {
    uint32_t inuse = co->vs.top;
    for (Frame *c = co->ci; c && c != frame_stack_base(co->fs); c = c->prev)
        if (c->frame_top > inuse)
            inuse = c->frame_top;
    if (co->vs.size <= 128 || co->vs.size <= inuse * 4)
        return;
    uint32_t nsz = inuse * 2;
    if (nsz < 64)
        nsz = 64;
    if (co->vs.os_reserved) {
        nsz = stack_page_round(nsz);
        if (nsz >= co->vs.size)
            return;
        stack_os_decommit(co->vs.slots, co->vs.size, nsz); // base 不变：只退提交，不搬移
        co->vs.size = nsz;
        if (co->vs.dead_wm > nsz)
            co->vs.dead_wm = nsz;
        return;
    }
    Value *ns = (Value *)gc_block_alloc(vm, (size_t)nsz * sizeof(Value));
    if (!ns)
        return; // 缩容失败无碍（原栈继续用）
#ifdef PYL_VM_TRACE
    fprintf(stderr, "[stk] SHRINK co=%p %u->%u top=%u\n", (void *)co, co->vs.size, nsz, co->vs.top);
#endif
    stack_translate(vm, co, ns, nsz);
    stack_poison_old(vm, co->vs.slots, co->vs.size);
    gc_block_free(vm, co->vs.slots, (size_t)co->vs.size * sizeof(Value));
    co->vs.slots = ns;
    co->vs.size = nsz;
    if (co->vs.dead_wm > nsz)
        co->vs.dead_wm = nsz; // 清水位夹紧（截断段恒 NONE，不变式保持）
}

// ---- FrameStack：base 内联 + 稳定分页（替换旧 CallInfo free-list）----
Frame *frame_stack_push(VM &vm, FrameStack &fs) {
    // 调用方（push_pyframe_impl 与解释器内联压帧）负责初始化全部字段；
    // 这里只清 flags（默认非 init-return / 非 started）。Frame 约 100 B，
    // 每次压帧整帧清零（*f = Frame{}）在调用密集负载上是显著固定开销。
    if (fs.top && fs.top->used < FRAME_PAGE_CAP) {
        Frame *f = &fs.top->frames[fs.top->used++];
        f->flags = 0;
        fs.cur = f;
        fs.top_count++;
        return f;
    }
    FramePage *p = fs.spare;
    if (p) {
        fs.spare = nullptr;
    } else {
        p = (FramePage *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(FramePage));
        if (!p)
            pyl_throw_oom(vm, sizeof(FramePage));
    }
    p->prev = fs.top;
    p->used = 1;
    p->frames[0].flags = 0;
    fs.top = p;
    fs.cur = &p->frames[0];
    fs.top_count++;
    return fs.cur;
}
void frame_stack_pop(VM &vm, FrameStack &fs, Frame *f) {
    if (!f || f == &fs.base || !fs.top)
        return;
    Frame *topf = &fs.top->frames[fs.top->used - 1];
    if (topf != f)
        return; // 帧必须后进先出；非顶帧释放属调用约定错误，保持栈不变并由断言/测试暴露
    fs.top->used--;
    if (fs.top_count)
        fs.top_count--;
    if (fs.top->used == 0 && fs.top->prev) {
        FramePage *p = fs.top;
        fs.top = p->prev;
        if (!fs.spare) {
            fs.spare = p;
        } else {
            p->prev = nullptr;
            vm.alloc_fn(vm.alloc_ud, p, sizeof(FramePage), 0);
        }
    }
    fs.cur = (fs.top && fs.top->used) ? &fs.top->frames[fs.top->used - 1] : &fs.base;
}
void frame_stack_free_pages(VM &vm, FrameStack &fs) {
    FramePage *p = fs.top;
    while (p) {
        FramePage *prev = p->prev;
        vm.alloc_fn(vm.alloc_ud, p, sizeof(FramePage), 0);
        p = prev;
    }
    if (fs.spare) {
        vm.alloc_fn(vm.alloc_ud, fs.spare, sizeof(FramePage), 0);
        fs.spare = nullptr;
    }
    fs.top = nullptr;
    fs.cur = &fs.base;
    fs.top_count = 0;
    fs.base = Frame{};
}

Upvalue *find_open_upval(VM &vm, uint32_t slot_idx) {
    Coroutine *co = vm.co;
    Value *slot = co->vs.slots + slot_idx;
    Upvalue **link = &co->open_upvals;
    while (*link && (*link)->slot > slot)
        link = &(*link)->next_open;
    if (*link && (*link)->slot == slot)
        return *link;
    // 开放 upvalue 随即挂进 co->open_upvals 链（链是根），其间没有 GC 点——不入根
    Upvalue *u = (Upvalue *)gc_alloc_tmp(vm, T_UPVAL, sizeof(Upvalue));
    u->closed = VAL_NONE;
    slot = co->vs.slots + slot_idx; // 分配后重取（稳健写法，见函数头注）
    link = &co->open_upvals;     // 重扫（旧节点已平移）
    while (*link && (*link)->slot > slot)
        link = &(*link)->next_open;
    u->slot = slot;
    u->next_open = *link;
    *link = u;
    return u;
}

void close_upvals_from(VM &vm, Value *from) {
    Coroutine *co = vm.co;
    Upvalue **link = &co->open_upvals;
    while (*link) {
        Upvalue *u = *link;
        if (!u->slot) {
            link = &u->next_open;
            continue;
        } // 空防御（不变量下不可达）
        if (u->slot < from)
            break;
        u->closed = *u->slot;
        u->slot = &u->closed;
        gc_barrier(vm, (GCObject *)u, u->closed);
        *link = u->next_open;
        u->next_open = nullptr;
    }
}

// P0：活跃 Python 帧数 = 当前协程 ci 链上非 base_ci 帧数（含已挂起但尚未弹出的生成器帧）。
// 每次 push 前 +1 检查 PYL_MAX_FRAME_DEPTH；纯 Python 内联调用不消耗 C 栈，也必须受此上限约束。
// 计数缓存于 Coroutine::active_frames，避免深递归每次 O(depth) 遍历（M6）。

// 解释器主循环的返回状态：Returned = 正常返回（含未捕获错误经 err_pending 带出）；
// Yielded = 协程让出（状态已写回协程字段，调用方 pyl_resume 负责收口）。

// ---- 协程 / 生成器 ----
Coroutine *pyl_new_coroutine_tmp(VM &vm, Value func, Handle<List> hargs) {
    if (vm.fiber_limits.max_fibers && vm.fiber_live_count >= vm.fiber_limits.max_fibers)
        pyl_error(vm, EXC_RUNTIME, "max_fibers limit exceeded (%u)", vm.fiber_limits.max_fibers);
    Coroutine *co = (Coroutine *)gc_alloc_tmp(vm, T_COROUTINE, sizeof(Coroutine));
    // gc_alloc 已清零整个对象（半建窗防御由下方初栈分配前字段初始化 + GC 零值保证）；无需二次 memset。
    co->vs.size = 16;
    co->vs.os_reserved = 0;
    co->vs.slots = (Value *)gc_block_alloc(vm, 16 * sizeof(Value));
    if (!co->vs.slots)
        pyl_throw_oom(vm, 16 * sizeof(Value));
    for (uint32_t i = 0; i < 16; i++)
        co->vs.slots[i] = VAL_NONE;
    co->vs.top = 0;
    co->vs.dead_wm = 16;
    co->co_roots_idx = UINT32_MAX;
    co->open_upvals = nullptr;
    frame_stack_init(co->fs);
    co->ci = frame_stack_base(co->fs);
    co->active_frames = 0;
    co->pc = nullptr;
    co->status = CO_NEW;
    co->gen_func = func;
    const Value argsv = hargs ? hargs.value() : v_ptrv((List *)nullptr);
    List *args = hargs ? (List *)v_ptr(argsv) : nullptr;
    co->gen_args = args;
    // 清扫期 T_COROUTINE 出生即 OLD：gen_func/gen_args 可为幼年（精确记忆集后必需）
    gc_barrier(vm, (GCObject *)co, func);
    if (args)
        gc_barrier(vm, (GCObject *)co, argsv);
    co->prev = nullptr;
    co->resume_arg = VAL_NONE;
    co->yield_value = VAL_NONE;
    co->pending_exc = VAL_NONE;
    co->saved_last_exc = VAL_NONE;
    co->err_flag = 0;
    co->asyncgen = 0;
    co->stackless = 0; // 默认 Fiber/GreenThread 栈式；普通生成器调用点显式置 1
    co->may_young = 1; // 新建：字段/栈可能持有幼年引用，先按"需要扫描"处理
    co->fiber_ctx = nullptr; // 阶段3：Fiber C 栈上下文在首次 resume lazy 创建
    co->green_mode = 0;
    co->green_due = 0;
    co->green_quantum = 0;
    co->green_ticks = 0;
    co->green_priority = 0;
    co->green_preempted = 0;
    co->green_expired = 0;
    co->green_cancelled = 0;
    co->green_deadline_set = 0;
    co->green_ticks_used = 0;
    co->green_budget_left = 0;
    co->green_budget_on = 0;
    co->green_deadline_ns = 0;
    co->no_switch_depth = 0;
    co->held_lock_count = 0;
    co->fiber_locals = nullptr;
    co->fiber_cleanup = nullptr;
    co->green_result = VAL_NONE;
    co->green_error = VAL_NONE;
    co->green_wake = VAL_NONE;
    co->green_context = VAL_NONE;
    co->green_state = 0;
    co->green_wake_kind = 0;
    co->fiber_id = 0;
    co->fiber_generation = 0;
    co->owner_token = pyl_thread_shared_new_owner_token();
    co->green_wait_token = 0;
    co->pending_event_flags = 0;
    co->event_mailbox = nullptr;
    co->fiber_counted = 1;
    co->kind = FK_GENERATOR;
    co->caller = nullptr;
    co->sched_next = nullptr;
    co->entry = VAL_NONE;
    co->args = VAL_NONE;
    co->kw = VAL_NONE;
    co->result = VAL_NONE;
    co->closing = 0;
    co->host_entry = nullptr;
    co->host_entry_arg = nullptr;
    gc_track_coroutine(vm, (GCObject *)co);
    // 事件注册/终结候选按需：普通 Python 生成器不访问 fiber id、未挂起也无需 close；
    // 由 fiber.Fiber 创建点（nf_fiber）/fiber 等待 API（_event_handle/_sched_fiber_info/等待登记）
    // 与首次 yield 挂起时补登记，避免每次 def 生成器创建插入哈希表+候选表。
    vm.fiber_live_count++;
    return co;
}
void pyl_fiber_count_release(VM &vm, Coroutine *co) {
    if (!co || !co->fiber_counted)
        return;
    co->fiber_counted = 0;
    if (vm.fiber_live_count)
        vm.fiber_live_count--;
}

void co_finalize_dead(VM &vm, Coroutine *co) {
    pyl_fiber_count_release(vm, co);
    // 清掉协程内部仍挂着的 C 帧与开放 upvalue，收缩栈顶并清空 GC 根字段。
    Coroutine *saved_co = vm.co;
    vm.co = co; // close_upvals_from 按 vm.co 的栈区间归属
    while (co->ci != frame_stack_base(co->fs)) {
        Frame *bad = co->ci;
        if (vm.mon_frames)
            mon_frame_pop_dead(vm, bad);
        close_upvals_from(vm, bad->base);
        co->ci = bad->prev;
        if (co->active_frames)
            co->active_frames--;
        co->ci->next = nullptr;
        ci_free(vm, bad);
    }
    vm.co = saved_co;
    stack_shrink_top(co, 0);
    co->status = CO_DEAD;
    co->active_frames = 0;
    co->roots_n = 0;
    co->yield_value = VAL_NONE;
    co->pending_exc = VAL_NONE;
    co->saved_last_exc = VAL_NONE;
    co->resume_arg = VAL_NONE;
    co->gen_func = VAL_NONE; // 死亡协程不再钉住 Function/参数表
    co->gen_args = nullptr;
    co->fiber_locals = nullptr;
    co->fiber_cleanup = nullptr;
    co->entry = VAL_NONE;
    co->args = VAL_NONE;
    co->kw = VAL_NONE;
    co->result = VAL_NONE;
}

static bool mon_py_resume_guarded(VM &vm, Frame *ci) {
    // 新轨：monitor 回调抛 PylThrown 时由 pyl_resume 的统一 catch 恢复协程/帧状态。
    mon_py_start(vm, ci, true);
    return true;
}

static uint64_t pyl_green_now_ns() {
    return TimerService::now_ns();
}

bool pyl_green_backedge_tick(VM &vm) {
    Coroutine *co = vm.co;
    if (!co || !co->green_mode)
        return false;
    if (co->green_due)
        return true;
    if (co->green_budget_on) {
        if (co->green_budget_left)
            co->green_budget_left--;
        if (co->green_budget_left == 0) {
            co->green_expired = 2;
            co->green_due = 1;
            return true;
        }
    }
    if (co->green_ticks > 1) {
        co->green_ticks--;
        co->green_ticks_used++;
        return false;
    }
    co->green_ticks = co->green_quantum ? co->green_quantum : 1000;
    co->green_ticks_used++;
    if (co->green_deadline_set && co->green_deadline_ns &&
        pyl_green_now_ns() >= co->green_deadline_ns)
        co->green_expired = 1;
    co->green_due = 1;
    return true;
}

void pyl_green_safepoint_tick(VM &vm) {
    Coroutine *co = vm.co;
    if (!co || !co->green_mode)
        return;
    if (co->green_due)
        return;
    if (co->green_budget_on) {
        if (co->green_budget_left)
            co->green_budget_left--;
        if (co->green_budget_left == 0) {
            co->green_expired = 2;
            co->green_due = 1;
            return;
        }
    }
    if (co->green_deadline_set && co->green_deadline_ns &&
        pyl_green_now_ns() >= co->green_deadline_ns) {
        co->green_expired = 1;
        co->green_due = 1;
        return;
    }
    if (co->green_ticks > 1) {
        co->green_ticks--;
        co->green_ticks_used++;
    } else {
        co->green_ticks = co->green_quantum ? co->green_quantum : 1000;
        co->green_ticks_used++;
        co->green_due = 1;
    }
}

bool pyl_green_preempt_take(VM &vm, Instruction *pc, Frame *ci) {
    Coroutine *co = vm.co;
    if (!co || !co->green_due)
        return false;
    if (co->no_switch_depth > 0 || co->held_lock_count > 0 || vm.pause_n > 0 || vm.gc.move_freeze > 0)
        return false; // 临界区/禁GC/持锁期间保留 due，退出后下一安全点处理
    // 嵌套脚本执行（stub/回调/property 经 pyl_call_status 重入）不能以 ExecOutcome.yielded
    // 直接冒泡给外层：保留 due，待回到外层 pylV_execute 的安全点再抢占。
    if (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
        return false;
    if (co->green_cancelled) {
        co->green_due = 0;
        co->green_cancelled = 0;
        pyl_error(vm, EXC_RUNTIME, "fiber cancelled");
    }
    if (co->green_expired) {
        uint8_t kind = co->green_expired;
        co->green_expired = 0;
        co->green_due = 0;
        if (kind == 1) {
            co->green_deadline_set = 0;
            co->green_deadline_ns = 0;
            pyl_error(vm, EXC_TIMEOUT, "fiber deadline exceeded");
        }
        co->green_budget_on = 0;
        co->green_budget_left = 0;
        pyl_error(vm, EXC_TIMEOUT, "fiber instruction budget exceeded");
    }
    if (!pc || !ci || !co->prev)
        return false;
    co->green_due = 0;
    co->green_preempted = 1;
    co->pc = pc;
    co->ci = ci;
    co->status = CO_SUSPENDED;
    co->yield_value = VAL_NONE;
    co->err_flag = 0;
    co->saved_last_exc = VAL_NONE;
    Coroutine *caller = co->prev;
    caller->status = CO_RUNNING;
    vm.co = caller;
    return true;
}

static thread_local VM *g_fiber_vm = nullptr;

bool pyl_fiber_ctx_init_main(VM &vm) {
    if (vm.main_co.fiber_ctx)
        return true;
    // FiberContext 属主先由 unique_ptr 持有：init 失败确定性回收，成功后移交 main_co.fiber_ctx
    // （GC 堆对象布局内的裸指针字段，由 pyl_fiber_ctx_destroy_main / gc_free_coroutine 释放）。
    std::unique_ptr<FiberContext> ctx(new (std::nothrow) FiberContext());
    if (!ctx)
        return false;
    if (!ctx->init_as_main())
        return false;
    vm.main_co.fiber_ctx = ctx.release();
    return true;
}

void pyl_fiber_ctx_destroy_main(VM &vm) {
    if (!vm.main_co.fiber_ctx)
        return;
    // 接管所有权并先置空字段：~FiberContext（经 destroy()）完成平台回收与 pimpl 释放。
    std::unique_ptr<FiberContext> ctx(vm.main_co.fiber_ctx);
    vm.main_co.fiber_ctx = nullptr;
}

static FiberContext *fib_ensure_ctx(VM &vm, Coroutine *co);
static void fiber_coroutine_entry(void *arg);

static FiberContext *fib_ensure_ctx(VM &vm, Coroutine *co) {
    if (!co)
        return nullptr;
    if (co->fiber_ctx)
        return co->fiber_ctx;
    if (co == &vm.main_co) {
        if (!pyl_fiber_ctx_init_main(vm))
            pyl_throw_oom(vm, sizeof(FiberContext));
        return co->fiber_ctx;
    }
    std::unique_ptr<FiberContext> ctx(new (std::nothrow) FiberContext());
    if (!ctx)
        pyl_throw_oom(vm, sizeof(FiberContext));
    size_t cstack_reserve = vm.fiber_limits.max_c_stack ? (size_t)vm.fiber_limits.max_c_stack : 0;
    // fiber_coroutine_entry 的 void* 实参是协程的非拥有观察指针（协程非移动；存活期覆盖 Fiber）。
    if (!ctx->create(fiber_coroutine_entry, co, cstack_reserve, 0, true))
        pyl_throw_oom(vm, sizeof(FiberContext)); // ctx 由 unique_ptr 回收
    co->fiber_ctx = ctx.release();
    return co->fiber_ctx;
}

static FiberContext *fib_enclosing_ctx(VM &vm, Coroutine *co) {
    while (co && co->stackless)
        co = co->prev;
    return fib_ensure_ctx(vm, co ? co : &vm.main_co);
}

// Cleanup Registry：Fiber 正常结束/异常/关闭时逆序执行 defer 回调（异常静默丢弃）。
static void fiber_run_cleanup(VM &vm, Coroutine *co) {
    while (co->fiber_cleanup && co->fiber_cleanup->size) {
        Value cb;
        {
            // 弹出回调的窗口内不产生 GC 点；回调可重入（List 可搬），故每轮经 co->fiber_cleanup 重读。
            NoGCGuard ng(vm);
            List *l = co->fiber_cleanup;
            uint32_t idx = --l->size;
            cb = l->items[idx];
            l->items[idx] = VAL_NONE;
        }
        if (!v_is_ptr(cb))
            continue;
        Value out = VAL_NONE;
        int rc = 0;
        // maybe-reentrant: pyl_call_status 执行清理回调；callee 由入口复制成根（传不钉）。
        // pyl_call_status 的 CallDepthGuard/ReentryGuard 位于其自身 try 之前，越界时直接抛
        // PylThrown；而本函数运行在 coroutine_entry_body 的 try 之外，异常逃出 Fiber 入口会触发
        // trampoline 的 abort()。清理回调失败一律静默丢弃（与下方 rc != 0 同口径）。
        try {
            rc = pyl_call_status(vm, cb, nullptr, 0, Handle<Dict>(), &out);
        } catch (const PylThrown &) {
            rc = 1;
        } catch (...) {
            vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE; // 外来异常按 MemoryError 收口
            vm.err_pending = 1;
            rc = 1;
        }
        if (rc)
            vm_clear_err_pending(vm);
        if (vm.co != co) {
            vm.co = co;
            co->status = CO_RUNNING;
        }
    }
    co->fiber_cleanup = nullptr;
}

// Fiber 入口：在独立 C 栈上运行生成器/协程的 VM 执行循环。
// 每次 yield 后 pylV_execute 返回 ExecOutcome{yielded=1}，本循环切回 caller；
// 下次 resume 再切回本 Fiber，重复调用 pylV_execute 从 co->pc 继续。
// stackless=true：普通生成器/async 协程无 FiberContext，每次 resume 直接在本层执行一个
// 执行片，yield 时把状态留在 Coroutine 后返回调用方 C 栈（不再 switch_to）。
static void coroutine_entry_body(VM &vm, Coroutine *co, bool stackless) {
    const uint32_t co_roots_n0 = co->roots_n;
    bool err = false;
    Value out = VAL_NONE;

    // 未启动生成器收到 throw：不进入帧内执行，不适用 PEP 479。
    if (co->gen_func != VAL_NONE && vm.err_pending) {
        co->gen_func = VAL_NONE;
        co->gen_args = nullptr;
        stack_shrink_top(co, 0);
        out = vm.err;
        err = true;
        Root<Value> late_root(RootLocalTag{}, vm, out);
        co_finalize_dead(vm, co);
        co->yield_value = out;
        gc_barrier(vm, (GCObject *)co, co->yield_value);
        co->err_flag = 1;
        co->status = CO_DEAD;
        vm_clear_err_pending(vm);
        vm.err = VAL_NONE;
        vm.mon_throw = 0;
        Coroutine *caller = co->prev;
        if (caller) {
            caller->status = CO_RUNNING;
            vm.co = caller;
        }
        return;
    }

    bool first_exec = (co->gen_func != VAL_NONE);
    try {
        if (co->gen_func != VAL_NONE) { // 惰性首帧
            List *la = co->gen_args;
            uint32_t n = la ? la->size : (uint32_t)co->gen_nargs;
            Function *fn = (Function *)v_ptr(co->gen_func);
            uint32_t frame_need = n + 2 + fn->p->maxstack;
            stack_grow(vm, co, frame_need < 16 ? 16 : frame_need);
            co->vs.slots[0] = co->gen_func;
            if (la) {
                for (uint32_t i = 0; i < n; i++)
                    co->vs.slots[1 + i] = la->items[i];
            }
            Root<Dict> kwr(vm, VAL_NONE);
            if (co->vs.top == 2 + n && v_is_ptr(co->vs.slots[1 + n]) &&
                v_ptr(co->vs.slots[1 + n])->tt == T_DICT) {
                kwr.set(co->vs.slots[1 + n]);
                co->yield_value = co->vs.slots[1 + n];
                gc_barrier(vm, (GCObject *)co, co->yield_value);
                co->vs.slots[1 + n] = VAL_NONE;
            }
            Handle<Dict> kw = kwr.handle();
            if (co->vs.top < 1 + n)
                stack_raise_top(co, 1 + n, 1 + n);
            else
                stack_shrink_top(co, 1 + n);
            co->gen_func = VAL_NONE;
            co->gen_args = nullptr;
            co->gen_nargs = 0;
            push_pyframe(vm, 0, fn, n, kw);
            co->yield_value = VAL_NONE;
            co->pc = co->ci->proto->code;
        }
        for (;;) {
            if (!first_exec && __builtin_expect(vm.mon_any != 0, 0) && !vm.err_pending && co->ci && co->ci->proto &&
                ci_started(co->ci)) {
                if (!mon_py_resume_guarded(vm, co->ci))
                    throw PylThrown{};
            }
            first_exec = false;
            Instruction *start_pc = co->pc ? co->pc : co->ci->proto->code;
            uint32_t addr0 = co->addr_root_n;
            uint32_t mon0 = vm.mon ? vm.mon->in_cb_mask : 0;
            ExecOutcome ex;
            {
                ExecDepthGuard eg(vm);
                ex = pylV_execute(vm, start_pc, frame_stack_base(co->fs));
            }
            if (vm.mon)
                vm.mon->in_cb_mask = mon0;
            // MISC_YIELD 返回时已把 vm.co 切回 caller，落点必须按当前协程 co 摘除局部地址锚根。
            pyl_addr_root_land_co(co, addr0);
            if (ex.yielded) {
                co->roots_n = co_roots_n0;
                // 首次挂起起才可能需要在 GC 时执行 finally/close：仅首次登记老年代终结候选表
                if (!co->finalizer_registered && vm.gc.heap) {
                    vm.gc.heap->note_old_finalizable((GCObject *)co);
                    co->finalizer_registered = 1;
                }
                if (stackless)
                    return; // 状态已留在 Coroutine（pc/ci/status/yield_value），调用方栈继续
                Coroutine *caller = co->prev;
                FiberContext *cc = fib_enclosing_ctx(vm, caller);
#ifdef PYLUA_APICHECK
                if (vm.pause_n != 0 || vm.gc.move_freeze != 0 || co->no_switch_depth != 0) {
                    fprintf(stderr,
                            "[apicheck] coro_yield_switch: unsafe switch state (pause_n=%u move_freeze=%u no_switch_depth=%u)\n",
                            (unsigned)vm.pause_n, (unsigned)vm.gc.move_freeze, (unsigned)co->no_switch_depth);
                    abort();
                }
                if (vm.gc.heap)
                    vm.gc.heap->assert_gc_allowed("coro_yield_switch");
#endif
                co->fiber_ctx->switch_to(*cc, true);
                // 被再次 resume：pyl_resume 已恢复 vm.co/status/resume_arg。
                vm.co = co;
                co->status = CO_RUNNING;
                co->may_young = 1;
                continue;
            }
            if (vm.err_pending) {
                out = vm.err;
                err = true;
            } else {
                out = ex.val;
            }
            break;
        }
    } catch (const PylThrown &) {
        out = vm.err;
        err = true;
    } catch (...) {
        if (!vm.err_pending) {
            vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE;
            vm.err_pending = 1;
        }
        out = vm.err;
        err = true;
    }

    vm.co = co;
    // out 在 cleanup / PEP479 可能的分配期间必须成根（最终结果/异常已被移出 VM 字段）。
    // 此处已过 yield 循环，用地址锚根，避免 co_finalize_dead 清 roots_n。
    Root<Value> out_root(RootLocalTag{}, vm, out);
    // 清理回调以正常调用上下文执行：先收口当前异常 pending（错误值已存入 out/err）。
    vm_clear_err_pending(vm);
    vm.err = VAL_NONE;
    vm.mon_throw = 0;
    fiber_run_cleanup(vm, co);
    co_finalize_dead(vm, co);
    if (err) {
        vm_clear_err_pending(vm);
        try {
            out = gen_stopiter_to_runtime(vm, out); // PEP 479
        } catch (const PylThrown &) {
            out = vm.err;
            vm_clear_err_pending(vm);
        }
    }
    co->yield_value = out;
    gc_barrier(vm, (GCObject *)co, co->yield_value);
    co->err_flag = err ? 1 : 0;
    co->status = CO_DEAD;
    co->roots_n = co_roots_n0;
    Coroutine *caller = co->prev;
    if (caller) {
        caller->status = CO_RUNNING;
        vm.co = caller;
    }
    // return 后 FiberContext trampoline 标记 finished 并切回 resume_ctx(caller)。
}

static void fiber_coroutine_entry(void *arg) {
    Coroutine *co = (Coroutine *)arg;
    coroutine_entry_body(*g_fiber_vm, co, false);
}

Value pyl_resume(VM &vm, Coroutine *co, Value arg, bool *errored) {
    // 「传不钉」契约：到下方 `co->resume_arg = arg` 之前不得有任何重入。
#ifdef PYLUA_APICHECK
    uint32_t reentry_seq0 = vm.reentry_seq;
#endif
    if (co->status == CO_RUNNING)
        pyl_error(vm, EXC_VALUE, "generator already executing");
    if (co->status == CO_NORMAL)
        pyl_error(vm, EXC_VALUE, "generator already executing");
    if (co->status == CO_DEAD) {
        *errored = true;
        return pyl_make_exc(vm, EXC_STOPITER, "");
    }
    CallDepthGuard call_depth_guard(vm, "pyl_resume");
    ReentryGuard reentry_guard(vm, "pyl_resume", false);
    co->may_young = 1;

    Coroutine *caller = vm.co;
    const bool stackless = co->stackless != 0;
    if (!stackless && caller && caller->no_switch_depth > 0)
        pyl_error(vm, EXC_RUNTIME, "cannot switch during NoSwitchGuard");
    FiberContext *caller_ctx = nullptr;
    FiberContext *co_ctx = nullptr;
    if (!stackless) {
        Coroutine *stackful_caller = caller;
        while (stackful_caller && stackful_caller->stackless)
            stackful_caller = stackful_caller->prev;
        caller_ctx = fib_ensure_ctx(vm, stackful_caller ? stackful_caller : &vm.main_co);
        co_ctx = fib_ensure_ctx(vm, co);
        if (!caller_ctx || !co_ctx) {
            *errored = true;
            return pyl_make_exc(vm, EXC_RUNTIME, "fiber context unavailable");
        }
    }

    ResumeFrame rf;
    rf.prev = vm.resume_top;
    rf.native_depth = vm.native_depth;
    rf.co = co;
    rf.caller = caller;
    rf.roots_n0 = caller->roots_n;
    vm.resume_top = &rf;
    co->prev = caller;
    caller->status = CO_NORMAL;
    co->status = CO_RUNNING;
    vm.co = co;
    co->resume_arg = arg;
#ifdef PYLUA_APICHECK
    if (vm.reentry_seq != reentry_seq0) {
        fprintf(stderr, "[apicheck] pyl_resume: resume_arg 成根之前发生重入（违反传不钉契约）\n");
        abort();
    }
#endif
    gc_barrier(vm, (GCObject *)co, arg);
    gc_assert_allowed(vm, "pyl_resume");

    caller->saved_last_exc = vm.last_exc;
    if (caller != &vm.main_co)
        gc_barrier(vm, (GCObject *)caller, vm.last_exc);
    vm.last_exc = co->saved_last_exc;

    uint32_t addr_root_n0 = caller->addr_root_n;
    uint32_t call_d0 = vm.call_depth;
    uint32_t reentry_d0 = vm.reentry_depth;
    uint16_t exec_d0 = vm.gc.exec_depth;
    uint32_t const mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;

    // throw/close 注入：恢复点即异常点（execute 入口的 err_pending 检查接管）。
    if (co->pending_exc != VAL_NONE) {
        vm.err = co->pending_exc;
        vm.err_pending = 1;
        vm.mon_throw = 1;
        co->pending_exc = VAL_NONE;
    }

    if (stackless) {
        coroutine_entry_body(vm, co, true);
    } else {
        vm.call_depth = call_d0 + co->saved_call_depth;
        vm.reentry_depth = reentry_d0 + co->saved_reentry_depth;
        vm.gc.exec_depth = (uint16_t)(exec_d0 + co->saved_exec_depth);
        g_fiber_vm = &vm;
#ifdef PYLUA_APICHECK
        if (vm.pause_n != 0 || vm.gc.move_freeze != 0) {
            fprintf(stderr,
                    "[apicheck] coro_resume_switch: unsafe switch state (pause_n=%u move_freeze=%u)\n",
                    (unsigned)vm.pause_n, (unsigned)vm.gc.move_freeze);
            abort();
        }
        if (vm.gc.heap)
            vm.gc.heap->assert_gc_allowed("coro_resume_switch");
#endif
        caller_ctx->switch_to(*co_ctx);
    }

    // 已切回 caller（yield 或死亡）；恢复 caller 的 VM/根水位。
    if (!stackless && co->status == CO_SUSPENDED) {
        co->saved_call_depth = (uint16_t)(vm.call_depth >= call_d0 ? vm.call_depth - call_d0 : 0);
        co->saved_reentry_depth = (uint16_t)(vm.reentry_depth >= reentry_d0 ? vm.reentry_depth - reentry_d0 : 0);
        co->saved_exec_depth = (uint16_t)(vm.gc.exec_depth >= exec_d0 ? vm.gc.exec_depth - exec_d0 : 0);
    } else {
        co->saved_call_depth = 0;
        co->saved_reentry_depth = 0;
        co->saved_exec_depth = 0;
    }
    co->saved_last_exc = (co->status == CO_DEAD) ? VAL_NONE : vm.last_exc;
    gc_barrier(vm, (GCObject *)co, co->saved_last_exc);
    vm.last_exc = caller->saved_last_exc;
    caller->saved_last_exc = VAL_NONE;
    if (co->status == CO_DEAD)
        co->prev = nullptr; // 挂起生成器保留 caller 链供帧对象 f_back 读取（死亡后摘除）
    vm.co = caller;
    caller->status = CO_RUNNING;
    vm.resume_top = rf.prev;
    if (vm.mon)
        vm.mon->in_cb_mask = mon_cb0;
    pyl_addr_root_land(vm, addr_root_n0);
    vm.call_depth = call_d0;
    vm.reentry_depth = reentry_d0;
    vm.gc.exec_depth = exec_d0;
    caller->roots_n = rf.roots_n0;
    *errored = co->err_flag != 0;
    Value out = co->yield_value;
    if (co->status == CO_DEAD) {
        // 死而仍被引用的生成器不得持有返回值：交棒后清空结果/异常字段（450_cogen_deadref）。
        co->yield_value = VAL_NONE;
        co->resume_arg = VAL_NONE;
        co->pending_exc = VAL_NONE;
        co->saved_last_exc = VAL_NONE;
        co->err_flag = 0;
    }
    return out;
}

int pyl_run_function(VM &vm, Value f) {
    Value out;
    vm.tb.len = 0; // 空缓冲=新一段输出（StrBuf::need 据此复位不抛错扩容的截断标记）
    tb_pending_clear(vm);
    vm.exit_requested = 0;
    vm.exit_code = 0;
    if (pyl_pcall(vm, f, nullptr, 0, &out) == 0)
        return 0;
    if (exc_is(vm, out, EXC_SYSTEMEXIT)) {
        int code = system_exit_status(vm, out);
        vm.exit_requested = 1;
        vm.exit_code = code;
        return code;
    }
    // 未捕获异常：展开期只记惰性帧；顶层打印时才格式化到 vm.tb（含首帧源码回显）。
    if (vm.tb_frames_n > 0) {
        tb_format_frames(vm, vm.tb_frames, vm.tb_frames_n, vm.tb);
        tb_pending_clear(vm);
    }
    // StrBuf 不自带终止符，%s 打印前必须补。
    std::string frames_owned;
    const char *frames = "";
    if (vm.tb.p) {
        uint32_t n = vm.tb.len;
        vm.tb.putc1(vm, '\0');
        if (vm.tb.len == n && n)
            vm.tb.p[n - 1] = '\0';
        if (vm.tb.len) {
            // 递归打印 cause/context 会执行用户 __str__()，内部异常可能 realloc/重置 vm.tb；
            // 拷贝到独立缓冲，避免 fputs(frames) 读已释放/覆盖的 vm.tb.p（堆 UAF）。
            frames_owned.assign(vm.tb.p, vm.tb.len);
            frames = frames_owned.c_str();
        }
    }
    print_exc_safe(vm, out, frames);
    return 1;
}

// 宿主 / CLI 层：按顶层未捕获异常的格式打印一个已捕获的异常（无栈帧段）。
void pyl_print_exc(VM &vm, Value exc) { print_exc_safe(vm, exc, ""); }

// 编译并构造模块顶层闭包（env 为模块全局字典）
Value pyl_make_module_fn(VM &vm, Proto *p, Handle<Dict> henv) {
    Function *fn = (Function *)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue *));
    fn->p = p;
    gc_barrier(vm, (GCObject *)fn, v_ptrv(p)); // 同 OP_CLOSURE：fn 出生即 OLD / 清扫窗
    fn->nupvals = 1;
    fn->defaults = nullptr;
    fn->kw_defaults = nullptr;
    fn->attrs = nullptr; // 函数属性字典：惰性建
    fn->slots = nullptr; // 槽位属性覆写：惰性建
    fn->upvals = (Upvalue **)((char *)fn + sizeof(Function));
    fn->upvals[0] = nullptr; // 先清槽：gc_alloc 已清零
    Upvalue *u = (Upvalue *)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
    u->closed = henv ? henv.value() : v_ptrv((Dict *)nullptr);
    gc_barrier(vm, (GCObject *)u, u->closed); // 清扫期 Upvalue 为 OLD、env 可为幼年（PERF 精确记忆集后的必需屏障）
    u->slot = &u->closed;
    u->next_open = nullptr;
    fn->upvals[0] = u;
    // fn 出生可能即 OLD（GCS_SWEEP/禁搬窗）：UPVAL 非搬运类型但可为幼年，老函数持幼年 Upvalue 须登记
    gc_barrier(vm, (GCObject *)fn, v_ptrv(u));
    return v_ptrv(fn);
}

static void register_main_module(VM &vm, Handle<Dict> henv) {
    RootScope scope(vm);
    auto es = scope.slot(henv.value());
    auto ENV = [&]() -> Dict * { return (Dict *)v_ptr(scope.get(es)); };
    auto ks = scope.slot(v_ptrv(pyl_str_c(vm, "__main__")));
    auto KMAIN = [&]() -> Str * { return (Str *)v_ptr(scope.get(ks)); };
    Value nm = VAL_UNDEF;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, ENV()), pyl_str_c(vm, "__name__"), &nm) || nm != scope.get(ks))
        return; // 不是主脚本环境（宿主自带的 env 另有模块名）
    Value cur = VAL_UNDEF;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), KMAIN(), &cur) && v_is_ptr(cur) && v_ptr(cur)->tt == T_MODULE &&
        ((Module *)v_ptr(cur))->globals == ENV())
        return;
    // 构造到登记之间只有分配——不是 GC 点；字段先清（gc_alloc 已清零，半建对象被回收扫到时不读垃圾）
    Module *m = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
    Dict *e = ENV();
    m->name = nullptr;
    m->globals = nullptr;
    m->name = KMAIN();
    m->globals = e;
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->name));                      // 清扫期 Module 出生即 OLD、name 可为幼年 Str
    gc_barrier(vm, (GCObject *)m, v_ptrv(ENV()));                        // 清扫期 Module 出生即 OLD、env 可为幼年
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), KMAIN(), v_ptrv(m)); // 登记（m 转 modules 生根）
}

// 脚本文件入口的 __file__ 注入：file 非空 → 绝对路径写入 env（每次调用按 file 覆写；file 为空不设）
static void set_main_file(VM &vm, Handle<Dict> henv, const char *file) {
    if (!file || !*file)
        return;
    RootScope scope(vm);
    auto es = scope.slot(henv.value());
    Str *f = pyl_str_abs_path(vm, file); // 可分配/重入：env 从根槽重取，结果串先成根再写
    if (!f)
        return;
    auto fs = scope.slot(v_ptrv(f));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(scope.get(es))), pyl_str_c(vm, "__file__"), scope.get(fs));
}

// 执行已编译 Proto（.plc 加载路径；env 为空时新建模块环境）
int pyl_run_proto(VM &vm, Proto *p, Handle<Dict> henv, const char *file) {
    RootScope scope(vm);
    scope.pin(v_ptrv(p));
    auto es = scope.slot(henv.value());
    if (!henv) {
        Dict *ne = pyl_new_dict(vm);
        scope.set(es, v_ptrv(ne));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, ne), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
    }
    // v8：env 可搬迁；每次可能触发 GC 的调用前后从根槽重取。
    Dict *env = (Dict *)v_ptr(scope.get(es));
    set_main_file(vm, ::pyl::root_arg(vm, env), file);
    env = (Dict *)v_ptr(scope.get(es));
    register_main_module(vm, ::pyl::root_arg(vm, env));
    env = (Dict *)v_ptr(scope.get(es));
    Value f = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
    return pyl_run_function(vm, f);
}
int pyl_run_proto(VM &vm, Proto *p, Handle<Dict> henv) { return pyl_run_proto(vm, p, henv, nullptr); }

// 受保护的顶层运行（traceback + 退出码）；env 版供 REPL 持久化全局
int pyl_run_source_env(VM &vm, const char *src, uint32_t len, const char *chunkname, Handle<Dict> henv,
                       const char *file) {
    RootScope scope(vm); // 先钉 env：编译期也能 GC，env 可被搬走
    auto es = scope.slot(henv.value());
    Proto *p = pyl_compile(vm, src, len, chunkname, "__main__");
    if (!p)
        return 2;
    scope.pin(v_ptrv(p));
    Dict *env = (Dict *)v_ptr(scope.get(es));
    Value have;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), &have))
        dict_set_str_internal(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
    env = (Dict *)v_ptr(scope.get(es));
    set_main_file(vm, ::pyl::root_arg(vm, env), file);
    env = (Dict *)v_ptr(scope.get(es));
    register_main_module(vm, ::pyl::root_arg(vm, env));
    env = (Dict *)v_ptr(scope.get(es));
    Value f = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
    return pyl_run_function(vm, f);
}
int pyl_run_source_env(VM &vm, const char *src, uint32_t len, const char *chunkname, Handle<Dict> henv) {
    return pyl_run_source_env(vm, src, len, chunkname, henv, nullptr);
}

// 受保护的顶层运行（traceback + 退出码）；返回 0 成功
int pyl_run_source(VM &vm, const char *src, uint32_t len, const char *chunkname, const char *file) {
    Proto *p = pyl_compile(vm, src, len, chunkname, "__main__");
    if (!p)
        return 2;
    RootScope scope(vm);
    scope.pin(v_ptrv(p));
    Dict *env = pyl_new_dict(vm);
    auto es = scope.slot(v_ptrv(env));
    env = (Dict *)v_ptr(scope.get(es));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
    env = (Dict *)v_ptr(scope.get(es));
    set_main_file(vm, ::pyl::root_arg(vm, env), file);
    env = (Dict *)v_ptr(scope.get(es));
    register_main_module(vm, ::pyl::root_arg(vm, env));
    env = (Dict *)v_ptr(scope.get(es));
    Value f = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
    return pyl_run_function(vm, f);
}
int pyl_run_source(VM &vm, const char *src, uint32_t len, const char *chunkname) {
    return pyl_run_source(vm, src, len, chunkname, nullptr);
}

} // namespace pyl

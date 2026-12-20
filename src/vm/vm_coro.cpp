// vm_coro.cpp — OS 栈保留、CallInfo/Upvalue 池、协程与 inline resume、顶层入口

#include "vm_internal.h"

#include <new>

namespace pyl {

bool pyl_c_stack_over_budget(const VM &vm) {
    volatile char anchor = 0;
    uintptr_t cur = (uintptr_t)&anchor;
    uintptr_t low = 0, high = 0;
    // 阶段3：当前运行在独立 Fiber C 栈时，使用该 FiberContext 的栈界判断；
    // 不能拿线程栈锚点与 Fiber 栈地址相减（会误判 C 栈耗尽）。
    if (vm.co && vm.co->fiber_ctx) {
        uintptr_t flo = vm.co->fiber_ctx->stack_low();
        uintptr_t fhi = vm.co->fiber_ctx->stack_high();
        if (flo && fhi && cur >= flo && cur < fhi)
            return (cur - flo) < PYL_C_STACK_MARGIN;
    }
#ifdef _WIN32
    static thread_local uintptr_t t_lo = 0, t_hi = 0;
    static thread_local bool t_init = false;
    if (!t_init) {
        t_init = true;
        ULONG_PTR lo = 0, hi = 0;
        GetCurrentThreadStackLimits(&lo, &hi);
        t_lo = (uintptr_t)lo;
        t_hi = (uintptr_t)hi;
    }
    low = t_lo;
    high = t_hi;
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
static constexpr uint32_t STACK_COMMIT_GRAIN = 512;
static inline uint32_t stack_page_round(uint32_t n) {
    return ((n + STACK_COMMIT_GRAIN - 1) / STACK_COMMIT_GRAIN) * STACK_COMMIT_GRAIN;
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
    Value *q = (Value *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)sz * sizeof(Value));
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
    vm.alloc_fn(vm.alloc_ud, p, (size_t)size * sizeof(Value), 0);
}

// 栈块搬迁公共平移段（grow/shrink 共用，Lua correctstack 同型 + 🔴1 修复）
static void stack_translate(VM &vm, Coroutine *co, Value *ns, uint32_t nsz) {
    // Lua luaD_reallocstack 同型
    uint32_t keep = nsz < co->stacksize ? nsz : co->stacksize;
    if (keep)
        memcpy(ns, co->stack, keep * sizeof(Value));
    for (uint32_t i = keep; i < nsz; i++)
        ns[i] = VAL_NONE;
    intptr_t delta = (intptr_t)(ns - co->stack);
    for (CallInfo *c = &co->base_ci; c; c = c->next) {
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
    if (need <= co->stacksize)
        return;
    if (need > PYL_MAX_STACK)
        pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded (stack overflow)");
    uint32_t nsz = co->stacksize;
    while (nsz < need)
        nsz *= 2;
    if (nsz > PYL_MAX_STACK)
        nsz = PYL_MAX_STACK;
    if (co->stack_os) {
        // 预留段内只 commit：base 不变，CallInfo/Upvalue/裸指针全部保持有效
        if (!stack_os_commit(co->stack, co->stacksize, nsz))
            pyl_throw_oom(vm, (size_t)nsz * sizeof(Value));
        for (uint32_t i = co->stacksize; i < nsz; i++)
            co->stack[i] = VAL_NONE;
        co->stacksize = nsz;
        return; // 清水位 dead_wm 不变：[dead_wm, 旧 stacksize) 本就 VAL_NONE
    }
    Value *ns = (Value *)pyl_realloc_checked(vm, nullptr, 0, nsz * sizeof(Value));
#ifdef PYL_VM_TRACE
    fprintf(stderr, "[stk] GROW co=%p %u->%u top=%u\n", (void *)co, co->stacksize, nsz, co->stack_top);
#endif
    stack_translate(vm, co, ns, nsz);
    stack_poison_old(vm, co->stack, co->stacksize);
    vm.alloc_fn(vm.alloc_ud, co->stack, co->stacksize * sizeof(Value), 0);
    co->stack = ns;
    co->stacksize = nsz;
}

// pyl.h gc_pin 的扩容后端（stack_grow 对外薄封装）
void stack_ensure(VM &vm, Coroutine *co, uint32_t need) { stack_grow(vm, co, need); }

// Lua 5.4 luaD_shrinkstack 移植：GC 收尾按帧水位收缩栈内存。
void stack_shrink_memory(VM &vm, Coroutine *co) {
    uint32_t inuse = co->stack_top;
    for (CallInfo *c = co->ci; c && c != &co->base_ci; c = c->prev)
        if (c->frame_top > inuse)
            inuse = c->frame_top;
    if (co->stacksize <= 128 || co->stacksize <= inuse * 4)
        return;
    uint32_t nsz = inuse * 2;
    if (nsz < 64)
        nsz = 64;
    if (co->stack_os) {
        nsz = stack_page_round(nsz);
        if (nsz >= co->stacksize)
            return;
        stack_os_decommit(co->stack, co->stacksize, nsz); // base 不变：只退提交，不搬移
        co->stacksize = nsz;
        if (co->dead_wm > nsz)
            co->dead_wm = nsz;
        return;
    }
    Value *ns = (Value *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, nsz * sizeof(Value));
    if (!ns)
        return; // 缩容失败无碍（原栈继续用）
#ifdef PYL_VM_TRACE
    fprintf(stderr, "[stk] SHRINK co=%p %u->%u top=%u\n", (void *)co, co->stacksize, nsz, co->stack_top);
#endif
    stack_translate(vm, co, ns, nsz);
    stack_poison_old(vm, co->stack, co->stacksize);
    vm.alloc_fn(vm.alloc_ud, co->stack, co->stacksize * sizeof(Value), 0);
    co->stack = ns;
    co->stacksize = nsz;
    if (co->dead_wm > nsz)
        co->dead_wm = nsz; // 清水位夹紧（截断段恒 NONE，不变式保持）
}

CallInfo *ci_alloc_slow(VM &vm) {
    CallInfo *ci = (CallInfo *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(CallInfo));
    if (!ci)
        pyl_throw_oom(vm, sizeof(CallInfo));
    return ci;
}

Upvalue *find_open_upval(VM &vm, uint32_t slot_idx) {
    Coroutine *co = vm.co;
    Value *slot = co->stack + slot_idx;
    Upvalue **link = &co->open_upvals;
    while (*link && (*link)->slot > slot)
        link = &(*link)->next_open;
    if (*link && (*link)->slot == slot)
        return *link;
    // 开放 upvalue 随即挂进 co->open_upvals 链（链是根），其间没有 GC 点——不入根
    Upvalue *u = (Upvalue *)gc_alloc_tmp(vm, T_UPVAL, sizeof(Upvalue));
    u->closed = VAL_NONE;
    slot = co->stack + slot_idx; // 分配后重取（稳健写法，见函数头注）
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

void unwind_inline_resumes_to(VM &vm, InlineResume *stop_top, uint32_t stop_n, ResumeFrame *stop_resume_top,
                              Coroutine *entry_co, Value exc) {
    while (vm.inl_top && vm.inl_top != stop_top) {
        InlineResume *ir = vm.inl_top;
        Coroutine *gen = ir->gen;
        if (gen) {
            co_finalize_dead(vm, gen);
            gen->err_flag = 1;
            gen->yield_value = exc;
            gc_barrier(vm, (GCObject *)gen, gen->yield_value);
        }
        vm.inl_n = vm.inl_n ? vm.inl_n - 1u : 0u;
        vm.inl_top = ir->prev;
        vm.resume_top = ir->rf.prev;
        Coroutine *caller = gen ? gen->prev : ir->rf.caller;
        if (caller) {
            caller->status = CO_RUNNING;
            caller->roots_n = ir->rf.roots_n0;
            vm.co = caller;
        }
    }
    // 兜底回入口水位（unwind_find 中途抛错时计数/顶部指针可能已部分推进）
    vm.inl_top = stop_top;
    vm.inl_n = stop_n;
    vm.resume_top = stop_resume_top;
    if (entry_co && vm.co != entry_co)
        vm.co = entry_co;
}

// 首帧懒启动（CO_NEW + gen_func）：复刻 pyl_resume 的实参搬运/kw 拆包/push_pyframe，
// 调用前 vm.co 已切到 g 且 g->status == CO_RUNNING。完成后 g->pc 指向入口首指令。
static void inl_resume_prepare_first_frame(VM &vm, Coroutine *g) {
    List *la = g->gen_args;
    uint32_t n = la ? la->size : 0;
    stack_grow(vm, g, n + 2 + 64);
    g->stack[0] = g->gen_func;
    for (uint32_t i = 0; i < n; i++)
        g->stack[1 + i] = la->items[i];
    Root<Dict> kwr(vm, VAL_NONE);
    if (g->stack_top == 2 + n && v_is_ptr(g->stack[1 + n]) && v_ptr(g->stack[1 + n])->tt == T_DICT) {
        kwr.set(g->stack[1 + n]);
        g->yield_value = g->stack[1 + n];
        gc_barrier(vm, (GCObject *)g, g->yield_value);
        g->stack[1 + n] = VAL_NONE;
    }
    Handle<Dict> kw = kwr.handle();
    stack_shrink_top(g, 1 + n);
    Function *fn = (Function *)v_ptr(g->gen_func);
    g->gen_func = VAL_NONE;
    g->gen_args = nullptr;
    push_pyframe(vm, 0, fn, n, kw);
    g->yield_value = VAL_NONE;
    g->pc = g->ci->proto->code;
}

bool inl_resume_begin(VM &vm, Coroutine *g, Instruction *pc_at, uint8_t reg, uint8_t mode, uint8_t op, Value arg,
                      InlineResume **ir_out) {
    (void)vm; (void)g; (void)pc_at; (void)reg; (void)mode; (void)op; (void)arg; (void)ir_out;
    return false; // 阶段3：生成器恢复统一走栈式 Fiber（pyl_resume）
    const bool first = (g->status == CO_NEW && g->gen_func != VAL_NONE);
    if (first) {
        // 未启动 throw/close（需要原生死亡/GeneratorExit 语义）仍走完整 pyl_resume。
        if (g->pending_exc != VAL_NONE)
            return false;
        if (op == (uint8_t)PY_RESUME_THROW || op == (uint8_t)PY_RESUME_CLOSE)
            return false;
    } else {
        if (g->status != CO_SUSPENDED || !g->pc)
            return false;
        if (g->gen_func != VAL_NONE)
            return false;
        if (g->pending_exc != VAL_NONE && op != (uint8_t)PY_RESUME_THROW && op != (uint8_t)PY_RESUME_CLOSE)
            return false;
    }
    if (vm.inl_n >= (uint32_t)(sizeof(vm.inl_pool) / sizeof(vm.inl_pool[0])))
        return false;
    // 与 pyl_resume 同一条不变式：即将运行 ⇒ 挂起期"无需扫描"的标记作废。内联 resume 绕过
    // pyl_resume，若不在此复位，生成器先前被扫描成 may_young=0 后，内联期间新写入栈/根的幼年
    // 引用会在下次 minor 被 gc_rescan_coroutines 跳扫，young 清空后留下悬垂 Value。
    g->may_young = 1;
    InlineResume *ir = &vm.inl_pool[vm.inl_n++];
    ir->prev = vm.inl_top;
    ir->gen = g;
    ir->caller_pc = pc_at;
    ir->reg = reg;
    ir->mode = mode;
    ir->op = op;
    ir->gen_roots_n0 = g->roots_n;
    ir->rf.prev = vm.resume_top;
    ir->rf.native_depth = vm.native_depth;
    ir->rf.co = g;
    ir->rf.caller = vm.co;
    ir->rf.roots_n0 = vm.co->roots_n; // 调用方协程的 RootScope 水位
    vm.resume_top = &ir->rf;
    vm.inl_top = ir;
    g->prev = vm.co;
    vm.co->status = CO_NORMAL;
    g->status = CO_RUNNING;
    vm.co = g;
    g->resume_arg = arg;
    if (v_is_ptr(arg))
        gc_barrier(vm, (GCObject *)g, arg);
    if (mode == 1)
        vm.inl_call_count++;
    *ir_out = ir;
    if (first) {
        inl_resume_prepare_first_frame(vm, g);
        return true;
    }
    if (g->pending_exc != VAL_NONE) {
        // throw/close 注入：恢复点即异常点。以 PylThrown 进入当前 pylV_execute 的异常落点，
        // unwind_find 从生成器当前帧（saved_pc 指向 yield 后）按异常表回溯，可被生成器自身
        // try 块捕获，或跨内联边界传播给调用方。
        vm.err = g->pending_exc;
        vm.err_pending = 1;
        vm.mon_throw = 1;
        g->pending_exc = VAL_NONE;
        throw PylThrown{};
    }
    return true;
}

// 内联 close()：构造 GeneratorExit 并注入挂起生成器。返回 true 表示已切入生成器循环
// （调用方应转去执行 vm.co 的 pc）；false 表示回落 native m_gen_close。pyl_genexit_new
// 可能重入（GeneratorExit 构造走 pyl_call），返回后调用方须重取栈/帧指针。
bool inl_try_close_generator(VM &vm, Value selfv, Instruction *pc_at, uint8_t reg) {
    (void)vm; (void)selfv; (void)pc_at; (void)reg;
    return false; // 阶段3：close 统一走 native pyl_resume 路径
    if (!v_is_ptr(selfv) || v_ptr(selfv)->tt != T_COROUTINE)
        return false;
    Coroutine *rg = (Coroutine *)v_ptr(selfv);
    const uint32_t pool_cap = (uint32_t)(sizeof(vm.inl_pool) / sizeof(vm.inl_pool[0]));
    if (rg->status != CO_SUSPENDED || rg->gen_func != VAL_NONE || vm.inl_n >= pool_cap)
        return false;
    Root<Coroutine> rgr(vm, rg);
    Value gx = pyl_genexit_new(vm); // 可重入：重入期间生成器状态可能变化
    {
        NoGCGuard ng(vm);
        rg = rgr.raw(ng);
    }
    if (rg->status != CO_SUSPENDED || rg->gen_func != VAL_NONE)
        return false;
    rg->pending_exc = gx;
    gc_barrier(vm, (GCObject *)rg, gx);
    InlineResume *ir = nullptr;
    if (inl_resume_begin(vm, rg, pc_at, reg, 1, (uint8_t)PY_RESUME_CLOSE, VAL_NONE, &ir))
        return true;
    rg->pending_exc = VAL_NONE;
    return false;
}

// 内联 resume 切回（生成器 yield / 耗尽 / 异常三种出口共用）。
void inl_resume_end(VM &vm, InlineResume *ir, bool has_value, Value v) {
    Coroutine *g = ir->gen;
    vm.inl_n--;
    vm.inl_top = ir->prev;
    vm.resume_top = ir->rf.prev;
    Coroutine *caller = g->prev;
    caller->status = CO_RUNNING;
    vm.co = caller;
    g->roots_n = ir->gen_roots_n0;     // 生成器内创建、未随返回值上交的临时根
    caller->roots_n = ir->rf.roots_n0; // 调用方 RootScope 水位恢复
    if (has_value)
        caller->ci->base[ir->reg] = v; // 跨 co 栈写：值即将由调用方帧持有
}

// 解释器主循环的返回状态：Returned = 正常返回（含未捕获错误经 err_pending 带出）；
// Yielded = 协程让出（状态已写回协程字段，调用方 pyl_resume 负责收口）。

// ---- 协程 / 生成器 ----
Coroutine *pyl_new_coroutine_tmp(VM &vm, Value func, Handle<List> hargs) {
    Coroutine *co = (Coroutine *)gc_alloc_tmp(vm, T_COROUTINE, sizeof(Coroutine));
    // 半建窗防御：gc_alloc 已清零——下方初栈分配失败即异常抛出，对象已在 GC 链上而 base_ci 链指针/值字段全是垃圾
    memset((char *)co + sizeof(GCObject), 0, sizeof(Coroutine) - sizeof(GCObject));
    co->stacksize = 64;
    co->stack_os = 0;
    co->stack = (Value *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, 64 * sizeof(Value));
    if (!co->stack)
        pyl_throw_oom(vm, 64 * sizeof(Value));
    for (uint32_t i = 0; i < 64; i++)
        co->stack[i] = VAL_NONE;
    co->stack_top = 0;
    co->dead_wm = 64;
    co->co_roots_idx = UINT32_MAX;
    co->open_upvals = nullptr;
    co->base_ci = CallInfo{};
    co->ci = &co->base_ci;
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
    co->err_flag = 0;
    co->asyncgen = 0;
    co->may_young = 1; // 新建：字段/栈可能持有幼年引用，先按"需要扫描"处理
    co->fiber_ctx = nullptr; // 阶段3：Fiber C 栈上下文在首次 resume lazy 创建
    co->green_mode = 0;
    co->green_due = 0;
    co->green_quantum = 0;
    co->green_ticks = 0;
    co->no_switch_depth = 0;
    co->held_lock_count = 0;
    co->fiber_locals = nullptr;
    co->green_result = VAL_NONE;
    co->green_error = VAL_NONE;
    co->green_wake = VAL_NONE;
    co->green_state = 0;
    co->green_wake_kind = 0;
    gc_track_coroutine(vm, (GCObject *)co);
    // 协程出生即老年代；终结资格随 CO_SUSPENDED 动态变化，先入候选表避免全老年代复活扫描。
    if (vm.gc.heap)
        vm.gc.heap->note_old_finalizable((GCObject *)co);
    return co;
}
void co_finalize_dead(VM &vm, Coroutine *co) {
    // 清掉协程内部仍挂着的 C 帧与开放 upvalue，收缩栈顶并清空 GC 根字段。
    Coroutine *saved_co = vm.co;
    vm.co = co; // close_upvals_from 按 vm.co 的栈区间归属
    while (co->ci != &co->base_ci) {
        CallInfo *bad = co->ci;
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
    co->resume_arg = VAL_NONE;
    co->gen_func = VAL_NONE; // 死亡协程不再钉住 Function/参数表
    co->gen_args = nullptr;
}

// 生成器/协程死亡出口公共体（pyl_resume 四处：未启动 throw 注入 / 首帧 bind_args错误 / 未捕获错误传播 / 正常耗尽）
static Value co_die_exit(VM &vm, Coroutine *co, ResumeFrame *rf, Value val, bool err, bool *errored,
                         bool pep479 = true) {
    // 先恢复协程/恢复链状态再执行可分配的 PEP 479 转换，避免 OOM 异常 遗留悬垂 resume_top 栈指针
    co_finalize_dead(vm, co);
    co->err_flag = err ? 1 : 0;
    if (err)
        vm_clear_err_pending(vm);
    vm.mon_throw = 0; // 未进入 execute 的注入（未启动生成器）不产生 PY_THROW 落点
    vm.co = rf->caller;
    vm.co->status = CO_RUNNING;
    vm.co->roots_n = rf->roots_n0; // 生成器内的 RootScope 随死亡出口作废
    vm.resume_top = rf->prev;
    *errored = err;
    if (err && pep479)
        val = gen_stopiter_to_runtime(vm, val); // PEP 479：生成器体内逃出的 StopIteration
    return val;                                 // 未根返回值：调用方必须立即写入扫描区/RootScope
}

static bool mon_py_resume_guarded(VM &vm, CallInfo *ci) {
    // 新轨：monitor 回调抛 PylThrown 时由 pyl_resume 的统一 catch 恢复协程/帧状态。
    mon_py_start(vm, ci, true);
    return true;
}

bool pyl_green_preempt_take(VM &vm, Instruction *pc, CallInfo *ci) {
    Coroutine *co = vm.co;
    if (!co || !co->green_due)
        return false;
    co->green_due = 0;
    if (co->no_switch_depth > 0)
        return false; // NoSwitchGuard 期间延迟抢占到后续安全点
    co->pc = pc;
    co->ci = ci;
    co->status = CO_SUSPENDED;
    co->yield_value = VAL_NONE;
    co->err_flag = 0;
    Coroutine *caller = co->prev;
    if (!caller)
        return false;
    caller->status = CO_RUNNING;
    vm.co = caller;
    return true;
}

static thread_local VM *g_fiber_vm = nullptr;

bool pyl_fiber_ctx_init_main(VM &vm) {
    if (vm.main_co.fiber_ctx)
        return true;
    FiberContext *ctx = new (std::nothrow) FiberContext();
    if (!ctx)
        return false;
    if (!ctx->init_as_main()) {
        delete ctx;
        return false;
    }
    vm.main_co.fiber_ctx = ctx;
    return true;
}

void pyl_fiber_ctx_destroy_main(VM &vm) {
    if (!vm.main_co.fiber_ctx)
        return;
    vm.main_co.fiber_ctx->destroy();
    delete vm.main_co.fiber_ctx;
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
    FiberContext *ctx = new (std::nothrow) FiberContext();
    if (!ctx)
        pyl_throw_oom(vm, sizeof(FiberContext));
    if (!ctx->create(fiber_coroutine_entry, co, 0, 0, true)) {
        delete ctx;
        ctx = nullptr;
        pyl_throw_oom(vm, sizeof(FiberContext));
    }
    co->fiber_ctx = ctx;
    return ctx;
}

// Fiber 入口：在独立 C 栈上运行生成器/协程的 VM 执行循环。
// 每次 yield 后 pylV_execute 返回 ExecOutcome{yielded=1}，本循环切回 caller；
// 下次 resume 再切回本 Fiber，重复调用 pylV_execute 从 co->pc 继续。
static void fiber_coroutine_entry(void *arg) {
    Coroutine *co = (Coroutine *)arg;
    VM &vm = *g_fiber_vm;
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
        co_finalize_dead(vm, co);
        co->yield_value = out;
        co->err_flag = 1;
        co->status = CO_DEAD;
        vm_clear_err_pending(vm);
        Coroutine *caller = co->prev;
        if (caller) {
            caller->status = CO_RUNNING;
            vm.co = caller;
        }
        return;
    }

    try {
        if (co->gen_func != VAL_NONE) { // 惰性首帧
            List *la = co->gen_args;
            uint32_t n = la ? la->size : 0;
            stack_grow(vm, co, n + 2 + 64);
            co->stack[0] = co->gen_func;
            for (uint32_t i = 0; i < n; i++)
                co->stack[1 + i] = la->items[i];
            Root<Dict> kwr(vm, VAL_NONE);
            if (co->stack_top == 2 + n && v_is_ptr(co->stack[1 + n]) &&
                v_ptr(co->stack[1 + n])->tt == T_DICT) {
                kwr.set(co->stack[1 + n]);
                co->yield_value = co->stack[1 + n];
                gc_barrier(vm, (GCObject *)co, co->yield_value);
                co->stack[1 + n] = VAL_NONE;
            }
            Handle<Dict> kw = kwr.handle();
            stack_shrink_top(co, 1 + n);
            Function *fn = (Function *)v_ptr(co->gen_func);
            co->gen_func = VAL_NONE;
            co->gen_args = nullptr;
            push_pyframe(vm, 0, fn, n, kw);
            co->yield_value = VAL_NONE;
            co->pc = co->ci->proto->code;
        }
        bool first_exec = true;
        for (;;) {
            if (!first_exec && __builtin_expect(vm.mon_any != 0, 0) && co->ci && co->ci->proto &&
                ci_started(co->ci)) {
                if (!mon_py_resume_guarded(vm, co->ci))
                    throw PylThrown{};
            }
            first_exec = false;
            Instruction *start_pc = co->pc ? co->pc : co->ci->proto->code;
            uint32_t addr0 = vm.addr_root_n;
            uint32_t mon0 = vm.mon ? vm.mon->in_cb_mask : 0;
            ExecOutcome ex;
            {
                ExecDepthGuard eg(vm);
                ex = pylV_execute(vm, start_pc, &co->base_ci);
            }
            if (vm.mon)
                vm.mon->in_cb_mask = mon0;
            pyl_addr_root_land(vm, addr0);
            if (ex.yielded) {
                co->roots_n = co_roots_n0;
                Coroutine *caller = co->prev;
                FiberContext *cc = fib_ensure_ctx(vm, caller);
                co->fiber_ctx->switch_to(*cc);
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
    FiberContext *caller_ctx = fib_ensure_ctx(vm, caller);
    FiberContext *co_ctx = fib_ensure_ctx(vm, co);
    if (!caller_ctx || !co_ctx) {
        *errored = true;
        return pyl_make_exc(vm, EXC_RUNTIME, "fiber context unavailable");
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

    uint32_t addr_root_n0 = vm.addr_root_n;
    uint16_t exec_d0 = vm.gc.exec_depth;
    uint32_t const mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;

    // throw/close 注入：恢复点即异常点（execute 入口的 err_pending 检查接管）。
    if (co->pending_exc != VAL_NONE) {
        vm.err = co->pending_exc;
        vm.err_pending = 1;
        vm.mon_throw = 1;
        co->pending_exc = VAL_NONE;
    }

    g_fiber_vm = &vm;
    caller_ctx->switch_to(*co_ctx);

    // 已切回 caller（yield 或死亡）；恢复 caller 的 VM/根水位。
    vm.co = caller;
    caller->status = CO_RUNNING;
    vm.resume_top = rf.prev;
    if (vm.mon)
        vm.mon->in_cb_mask = mon_cb0;
    pyl_addr_root_land(vm, addr_root_n0);
    vm.gc.exec_depth = exec_d0;
    caller->roots_n = rf.roots_n0;
    *errored = co->err_flag != 0;
    Value out = co->yield_value;
    if (co->status == CO_DEAD) {
        // 死而仍被引用的生成器不得持有返回值：交棒后清空结果/异常字段（450_cogen_deadref）。
        co->yield_value = VAL_NONE;
        co->resume_arg = VAL_NONE;
        co->pending_exc = VAL_NONE;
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
    Str *kmain = pyl_str_c(vm, "__main__");
    Value nm = VAL_UNDEF;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, ENV()), pyl_str_c(vm, "__name__"), &nm) || nm != v_ptrv(kmain))
        return; // 不是主脚本环境（宿主自带的 env 另有模块名）
    Value cur = VAL_UNDEF;
    if (dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), kmain, &cur) && v_is_ptr(cur) && v_ptr(cur)->tt == T_MODULE &&
        ((Module *)v_ptr(cur))->globals == ENV())
        return;
    // 构造到登记之间只有分配——不是 GC 点；字段先清（gc_alloc 已清零，半建对象被回收扫到时不读垃圾）
    Module *m = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
    Dict *e = ENV();
    m->name = nullptr;
    m->globals = nullptr;
    m->name = kmain;
    m->globals = e;
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->name));                      // 清扫期 Module 出生即 OLD、name 可为幼年 Str
    gc_barrier(vm, (GCObject *)m, v_ptrv(ENV()));                        // 清扫期 Module 出生即 OLD、env 可为幼年
    dict_set_str(vm, ::pyl::root_arg(vm, vm.modules), kmain, v_ptrv(m)); // 登记（m 转 modules 生根）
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
    dict_set_str(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(scope.get(es))), pyl_str_c(vm, "__file__"), scope.get(fs));
}

// 执行已编译 Proto（.plc 加载路径；env 为空时新建模块环境）
int pyl_run_proto(VM &vm, Proto *p, Handle<Dict> henv, const char *file) {
    RootScope scope(vm);
    scope.pin(v_ptrv(p));
    auto es = scope.slot(henv.value());
    if (!henv) {
        Dict *ne = pyl_new_dict(vm);
        scope.set(es, v_ptrv(ne));
        dict_set_str(vm, ::pyl::root_arg(vm, ne), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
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
    if (!dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), &have))
        dict_set_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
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
    dict_set_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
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

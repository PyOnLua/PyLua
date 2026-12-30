// fiber_mod.cpp — 用户级 fiber 模块（阶段3/4 基础）
// 复用栈式 Coroutine/FiberContext：Fiber(fn,*args,**kw) 创建、resume/yield_/current/alive。

#include "stdlib_internal.h"
#include "../core/fiber_event.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <thread>
#include <unordered_map>
#include <functional>
#include <utility>
#include <vector>
#include <string>

namespace pyl {

struct VMEventDispatcher {
    struct Entry {
        uint32_t generation = 0;
        Coroutine *co = nullptr;
    };
    std::shared_ptr<ExternalEventQueue> queue = std::make_shared<ExternalEventQueue>();
    std::unordered_map<uint64_t, Entry> registry;
    uint64_t next_fiber_id = 1;
    uint32_t next_generation = 1;
    uint64_t sequence = 0;
    uint64_t config_version = 0;
    bool dispatching = false;
};

static void ensure_event_registered(VM &vm, Coroutine *co) {
    if (co && co->fiber_id == 0)
        pyl_event_register(vm, co);
}

static Value nf_fiber(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "Fiber() missing target callable");
    Value fv = vm.co->vs.slots[args_base];
    if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION))
        pyl_error(vm, EXC_TYPE, "Fiber target must be a Python function");
    // Function 可搬：目标标志位在取指针的同一 GC 自由窗口内读完，此后不再保存裸 Function*。
    bool is_asyncgen = (((Function *)v_ptr(fv))->p->flags & PF_ASYNCGEN) != 0;
    RootScope scope(vm);
    RootScope::Slot fslot = scope.slot(fv);
    Root<List> rla(vm, pyl_new_list_tmp(vm));
    for (int i = 1; i < nargs; ++i)
        list_push(vm, rla, vm.co->vs.slots[args_base + i]);
    Coroutine *g = pyl_new_coroutine_tmp(vm, scope.get(fslot), rla.handle());
    ensure_event_registered(vm, g); // 用户 fiber/GreenThread 需稳定 fiber_id（事件/诊断/等待登记）
    g->asyncgen = is_asyncgen ? 1 : 0;
    if (kw) {
        NoGCGuard ng(vm); // 扩栈/写槽不产生 GC 点：窗口内从根槽重取参数列表现地址
        List *la = rla.raw(ng);
        uint32_t n = la->size;
        stack_ensure(vm, g, n + 3);
        g->vs.slots[1 + n] = kw.value();
        stack_raise_top(g, 2 + n, 2 + n);
    }
    return v_ptrv(g);
}

// 切出前置守卫（与 vm_exec.cpp 的 OP_YIELD 同口径）：原生函数经 pyl_call_status 回调脚本期间
// （native_depth 高于本恢复边界）不得切出当前 Fiber。挂起的原生帧仍持有地址锚根与按地址键控的
// 全局状态，而 pyl_resume 返回时会按水位摘除地址锚根——恢复者一侧一旦发生搬迁即悬垂。
// 必须在登记等待（rt->waits / WaitQueue / aio watch）之前调用：守卫抛错不得留下半登记状态。
static void fiber_check_not_nested(VM &vm) {
    if (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
        pyl_error(vm, EXC_RUNTIME, "cannot yield across a native call boundary");
}

static Value nf_resume(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "resume() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    Value arg = nargs >= 2 ? vm.co->vs.slots[args_base + 1] : VAL_NONE;
    bool err = false;
    Value r = pyl_resume(vm, co, arg, &err);
    if (err)
        pyl_throw(vm, r);
    return r;
}

static inline Coroutine *enclosing_stackful_caller(Coroutine *caller) {
    while (caller && caller->stackless)
        caller = caller->prev;
    return caller;
}

static Value nf_yield(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Coroutine *co = vm.co;
    Coroutine *caller = co ? co->prev : nullptr;
    Coroutine *caller_stackful = enclosing_stackful_caller(caller);
    if (co == &vm.main_co || !caller || !co->fiber_ctx || !caller_stackful || !caller_stackful->fiber_ctx)
        pyl_error(vm, EXC_RUNTIME, "yield_ outside fiber");
    if (co->no_switch_depth > 0)
        pyl_error(vm, EXC_RUNTIME, "cannot switch during NoSwitchGuard");
    fiber_check_not_nested(vm);
    Value val = nargs >= 1 ? vm.co->vs.slots[args_base] : VAL_NONE;
    co->yield_value = val;
    gc_barrier(vm, (GCObject *)co, val);
    if (vm.gc.heap)
        vm.gc.heap->note_old_finalizable((GCObject *)co);
    co->err_flag = 0;
    co->status = CO_SUSPENDED;
    caller->status = CO_RUNNING;
    vm.co = caller;
    co->fiber_ctx->switch_to(*caller_stackful->fiber_ctx, true);
    vm.co = co;
    co->status = CO_RUNNING;
    if (vm.err_pending)
        throw PylThrown{};
    return co->resume_arg;
}

static Value nf_stackless(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "_stackless() expected Coroutine");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    return co->stackless ? VAL_TRUE : VAL_FALSE;
}

static Value nf_current(VM &vm, uint32_t, int, Handle<Dict>) {
    if (!vm.co || vm.co == &vm.main_co)
        return VAL_NONE;
    return v_ptrv(vm.co);
}

static Value nf_alive(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "alive() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    return co->status != CO_DEAD ? VAL_TRUE : VAL_FALSE;
}

static Value nf_enable_preempt(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !(v_is_ptr(vm.co->vs.slots[args_base]) &&
                       v_ptr(vm.co->vs.slots[args_base])->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "_enable_preempt() expected Fiber");
    Coroutine *co = (Coroutine *)v_ptr(vm.co->vs.slots[args_base]);
    uint32_t ticks = 1000;
    if (nargs >= 2) {
        int64_t v = 0;
        Value tv = vm.co->vs.slots[args_base + 1];
        if (v_is_int(tv))
            v = v_int(tv);
        if (v > 0)
            ticks = (uint32_t)v;
    }
    co->green_mode = 1;
    co->green_due = 0;
    co->green_quantum = ticks;
    co->green_ticks = ticks;
    return VAL_NONE;
}

static Value nf_defer(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.defer(callback) requires callback");
    Coroutine *co = vm.co;
    if (!co)
        pyl_error(vm, EXC_RUNTIME, "fiber.defer: no current fiber");
    Root<Value> rcb(vm, vm.co->vs.slots[args_base]);
    if (!co->fiber_cleanup) {
        List *l = pyl_new_list(vm);
        co->fiber_cleanup = l;
        gc_barrier(vm, (GCObject *)co, v_ptrv(l));
    }
    Root<List> rl(vm, co->fiber_cleanup);
    {
        NoGCGuard ng(vm);
        list_push(vm, rl.raw(ng), rcb.get());
    }
    return VAL_NONE;
}

static Value nf_vm_state(VM &vm, uint32_t, int, Handle<Dict>) {
    static const char *names[] = {"Running", "Stopping", "Cancelling", "Draining", "Destroying", "Stopped"};
    uint8_t st = vm.shutdown_state;
    const char *n = st <= VMS_STOPPED ? names[st] : "?";
    return v_ptrv(pyl_str_c(vm, n));
}

static Dict *ensure_fiber_locals(VM &vm) {
    Coroutine *co = vm.co;
    if (!co)
        return nullptr;
    if (!co->fiber_locals) {
        Dict *d = pyl_new_dict(vm);
        co->fiber_locals = d;
        gc_barrier(vm, (GCObject *)co, v_ptrv(d));
    }
    return co->fiber_locals;
}

static Value nf_local_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "fiber.local_set(key, value) requires 2 arguments");
    Dict *d = ensure_fiber_locals(vm);
    if (!d)
        pyl_error(vm, EXC_RUNTIME, "fiber.local_set: no current fiber");
    Value kv = vm.co->vs.slots[args_base];
    Value vv = vm.co->vs.slots[args_base + 1];
    Root<Value> rk(vm, kv);
    Root<Value> rv(vm, vv);
    Root<Dict> rd(vm, d);
    dict_set(vm, rd.handle(), rk.get(), rv.get());
    return VAL_NONE;
}

static Value nf_local_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.local_get(key[, default]) requires key");
    Coroutine *co = vm.co;
    Dict *d = co ? co->fiber_locals : nullptr;
    if (!d)
        return nargs >= 2 ? vm.co->vs.slots[args_base + 1] : VAL_NONE;
    Value kv = vm.co->vs.slots[args_base];
    Root<Value> rk(vm, kv);
    Root<Dict> rd(vm, d);
    Value out = VAL_NONE;
    if (dict_get(vm, rd.handle(), rk.get(), &out))
        return out;
    return nargs >= 2 ? vm.co->vs.slots[args_base + 1] : VAL_NONE;
}

static Value nf_local_delete(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "fiber.local_delete(key) requires key");
    Coroutine *co = vm.co;
    Dict *d = co ? co->fiber_locals : nullptr;
    if (!d)
        return VAL_FALSE;
    Value kv = vm.co->vs.slots[args_base];
    Root<Value> rk(vm, kv);
    Root<Dict> rd(vm, d);
    bool removed = dict_del(vm, rd.handle(), rk.get());
    return removed ? VAL_TRUE : VAL_FALSE;
}

static Value nf_local_clear(VM &vm, uint32_t, int, Handle<Dict>) {
    if (vm.co)
        vm.co->fiber_locals = nullptr;
    return VAL_NONE;
}

// ===========================================================================
// 原生 GreenThread 调度器 + 原生 WaitState（FIFO / 定时 / join-wait_any-wait_all）
// ===========================================================================
namespace {

enum GreenTraceEv : uint8_t {
    GT_RUN = 1,
    GT_PREEMPT = 2,
    GT_YIELD = 3,
    GT_WAIT = 4,
    GT_DONE = 5,
    GT_FAIL = 6,
    GT_TIMEOUT = 7,
    GT_SPAWN = 8,
    GT_CANCEL = 9,
    GT_DEADLOCK = 10
};

struct GreenWait {
    Coroutine *waiter = nullptr;
    uint8_t mode = 0; // 0=join, 1=wait_any, 2=wait_all, 3=sleep, 4=select
    std::vector<Coroutine *> targets;
    uint64_t token = 0;
    uint64_t deadline_ns = 0;
    uint64_t timer_id = 0;
    uint64_t queue_id = 0; // mode=5：原生 WaitQueue id
    uint64_t io_token = 0; // mode=7：aio 就绪登记 token
    intptr_t io_fd = 0;
    uint32_t io_mask = 0;
    WaitNode node;       // 等待注册节点（token/单次完成协议）
    FiberWaitState state; // WaitState 可观测协议（type/token/pending/completed/result）
};

struct GreenTimer {
    uint64_t id = 0;       // TimerService entry id
    uint32_t root_idx = 0; // vm fiber module _timer_roots 列表索引（[cb, args_list]）
};

struct GreenWaitQueue {
    std::deque<Coroutine *> waiters;
    bool external = false; // 可被跨线程 FiberEvent 唤醒的等待队列（调度器空闲时不得判死锁）
    bool active = false;   // 外部等待是否代表在途工作（false=休眠，不阻止 run() 返回）
};

struct GreenTraceEntry {
    uint64_t seq = 0;
    uint64_t fiber_id = 0;
    uint8_t event = 0;
    uint32_t arg = 0;
};

struct GreenRt {
    std::deque<Coroutine *> ready;
    std::vector<GreenWait> waits;
    std::vector<GreenTimer> timers_callbacks;
    std::vector<uint32_t> free_timer_roots;
    std::unordered_map<uint64_t, GreenWaitQueue> wait_queues;
    uint64_t next_queue_id = 1;
    uint32_t wq_since_sweep = 0; // 自上次空闲清扫以来新建的 WaitQueue 数（每 512 个清扫一次）
    uint64_t next_io_token = 0x4000000000000000ull; // Fiber IO 专属高命名空间
    TimerService timers;
    bool running = false;
    uint64_t next_token = 1;
    uint64_t ready_peak = 0;
    uint64_t completed = 0;
    uint64_t failed = 0;
    // P1 最小可观测性
    uint64_t yield_count = 0;
    uint64_t preempt_count = 0;
    uint64_t wait_count = 0;
    uint64_t timeout_count = 0;
    uint64_t context_switches = 0;
    uint64_t deadlock_count = 0;
    std::string deadlock_info;
    // P1 最小 Priority / Deterministic / Trace 支撑（不做完整 Replay/Span）
    uint64_t rng_state = 1;
    uint64_t aging_epoch = 0;
    uint32_t aging_interval = 8; // 每 8 次调度降低 1 级有效优先级（0=关闭 Aging）
    uint8_t deterministic = 0;
    uint8_t trace_enabled = 0;
    uint64_t trace_seq = 0;
    std::vector<GreenTraceEntry> trace;
};

static bool green_has_active_external_wait(GreenRt *rt) {
    for (auto &w : rt->waits) {
        if (w.mode == 9)
            return true; // 跨线程外部事件等待（blocking_call GreenThread 协作）
        if (w.mode != 5)
            continue;
        auto it = rt->wait_queues.find(w.queue_id);
        if (it != rt->wait_queues.end() && it->second.external && it->second.active)
            return true;
    }
    return false;
}

static bool green_has_non_external_wait(GreenRt *rt) {
    for (auto &w : rt->waits) {
        if (w.mode == 9)
            continue; // 外部事件等待（mode=9）由 active external 判定，不阻止调度器等待
        if (w.mode != 5)
            return true;
        auto it = rt->wait_queues.find(w.queue_id);
        if (it == rt->wait_queues.end() || !it->second.external)
            return true;
    }
    return false;
}

static bool green_has_io_wait(GreenRt *rt) {
    for (auto &w : rt->waits)
        if (w.mode == 7 || w.mode == 8)
            return true;
    return false;
}

struct IoPollEvent {
    uint64_t token = 0;
    int status = 0;
};

struct IoPollCtx {
    std::vector<IoPollEvent> events;
};

static int green_io_event_cb(void *ud, int64_t token, int status, const char *data, uint32_t len) {
    (void)data;
    (void)len;
    IoPollCtx *ctx = (IoPollCtx *)ud;
    uint64_t t = (uint64_t)token;
    if ((t & 0xC000000000000000ull) != 0x4000000000000000ull)
        return 0; // asyncio/插件事件：保留
    IoPollEvent e;
    e.token = t;
    e.status = status;
    ctx->events.push_back(e);
    return 1;
}

static uint64_t green_now_ns() {
    using namespace std::chrono;
    return (uint64_t)duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

static GreenRt *green_rt(VM &vm) {
    if (!vm.green_rt)
        vm.green_rt = new GreenRt();
    return (GreenRt *)vm.green_rt;
}

static void green_trace(VM &vm, GreenRt *rt, Coroutine *co, uint8_t ev, uint32_t arg = 0) {
    if (!rt || !rt->trace_enabled)
        return;
    if (rt->trace.size() >= 4096)
        return; // 有界最小 trace（不做完整 replay）
    GreenTraceEntry e;
    e.seq = ++rt->trace_seq;
    e.fiber_id = co ? co->fiber_id : 0;
    e.event = ev;
    e.arg = arg;
    rt->trace.push_back(e);
    (void)vm;
}

static Module *green_context_module(VM &vm) {
    Value mv;
    if (!dict_get_str(vm, ::pyl::root_arg<Dict>(vm, vm.modules), pyl_str_c(vm, "contextvars"), &mv))
        return nullptr;
    if (!(v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE))
        return nullptr;
    return (Module *)v_ptr(mv);
}

static Value green_context_capture(VM &vm) {
    Module *m = green_context_module(vm);
    if (!m)
        return VAL_NONE;
    Value cur = VAL_NONE;
    if (!dict_get_str(vm, ::pyl::root_arg<Dict>(vm, m->globals), pyl_str_c(vm, "_current"), &cur))
        return VAL_NONE;
    return cur;
}

static void green_context_set_current(VM &vm, Value ctx) {
    Module *m = green_context_module(vm);
    if (!m || !v_is_ptr(ctx))
        return;
    dict_set_str(vm, ::pyl::root_arg<Dict>(vm, m->globals), pyl_str_c(vm, "_current"), ctx);
}

static Module *green_fiber_module(VM &vm) {
    Value mv;
    if (!dict_get_str(vm, ::pyl::root_arg<Dict>(vm, vm.modules), pyl_str_c(vm, "fiber"), &mv))
        return nullptr;
    if (!(v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE))
        return nullptr;
    return (Module *)v_ptr(mv);
}

// _timer_roots 列表的根槽真相（VAL_NONE = 无 fiber 模块 / 未建且不创建）。List 可搬：不外泄裸指针，
// 调用方拿到后立即入根，再用 raw(NoGCGuard) 取现地址。
static Value green_timer_roots(VM &vm, bool create) {
    Module *m = green_fiber_module(vm);
    if (!m)
        return VAL_NONE;
    Root<Dict> rg(vm, m->globals);
    Value rv = VAL_NONE;
    if (!dict_get_str(vm, rg.handle(), pyl_str_c(vm, "_timer_roots"), &rv) ||
        !(v_is_ptr(rv) && v_ptr(rv)->tt == T_LIST)) {
        if (!create)
            return VAL_NONE;
        Root<List> rl(vm, pyl_new_list(vm));
        dict_set_str(vm, rg.handle(), pyl_str_c(vm, "_timer_roots"), v_ptrv(rl));
        return v_ptrv(rl);
    }
    return rv;
}

static void green_timer_clear_root(VM &vm, uint32_t idx) {
    Value rv = green_timer_roots(vm, false);
    if (!(v_is_ptr(rv) && v_ptr(rv)->tt == T_LIST))
        return;
    Root<List> rr(vm, (List *)v_ptr(rv));
    NoGCGuard ng(vm); // 清槽不产生 GC 点：窗口内从根槽重取列表地址
    List *rl = rr.raw(ng);
    if (rl && idx < rl->size)
        rl->items[idx] = VAL_NONE;
}

static bool green_timer_invoke(VM &vm, uint32_t root_idx, Value *err_out) {
    Value rv = green_timer_roots(vm, false);
    if (!(v_is_ptr(rv) && v_ptr(rv)->tt == T_LIST))
        return true;
    Root<List> rroots(vm, (List *)v_ptr(rv));
    Root<Value> rev(vm, VAL_NONE);
    {
        NoGCGuard ng(vm); // 只读取槽：不产生 GC 点
        List *rp = rroots.raw(ng);
        if (!rp || root_idx >= rp->size)
            return true;
        rev.set(rp->items[root_idx]);
    }
    if (!(v_is_ptr(rev.get()) && v_ptr(rev.get())->tt == T_LIST))
        return true;
    Root<List> rentry(vm, (List *)v_ptr(rev.get()));
    Root<Value> rcb(vm, VAL_NONE);
    Value av = VAL_NONE;
    {
        NoGCGuard ng(vm); // 只读取槽：不产生 GC 点
        List *ep = rentry.raw(ng);
        if (!ep || ep->size < 2)
            return true;
        rcb.set(ep->items[0]);
        av = ep->items[1];
    }
    if (!(v_is_ptr(av) && v_ptr(av)->tt == T_LIST))
        return true;
    Root<List> rargs(vm, (List *)v_ptr(av));
    RootScope scope(vm);
    uint32_t cb_idx = scope.slot(rcb.get()).idx;
    std::vector<uint32_t> arg_idx;
    {
        // 槽登记（gc_pin 仅扩 roots 数组，OOM 即抛）与 vector 扩容均不产生 GC 点：一个窗口内登记完参数。
        NoGCGuard ng(vm);
        List *al = rargs.raw(ng);
        uint32_t n = al ? al->size : 0;
        arg_idx.reserve(n);
        for (uint32_t i = 0; i < n; ++i)
            arg_idx.push_back(scope.slot(al->items[i]).idx);
    }
    uint32_t nargs = (uint32_t)arg_idx.size();
    Value *argp = nargs ? &vm.co->roots[arg_idx[0]] : nullptr;
    Value out = VAL_NONE;
    int rc = pyl_call_status(vm, vm.co->roots[cb_idx], argp, nargs, Handle<Dict>(), &out);
    if (rc != 0) {
        *err_out = out;
        return false;
    }
    return true;
}

static Value green_new_value_tuple(VM &vm, const Value *vals, uint32_t n) {
    if (n == 0)
        return v_ptrv(pyl_new_tuple(vm, vals, 0));
    RootScope scope(vm);
    std::vector<uint32_t> slots;
    slots.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        Value v = vals[i];
        slots.push_back(scope.slot(v).idx);
    }
    Tuple *t = pyl_new_tuple_n(vm, n);
    Root<Tuple> rt(vm, t);
    NoGCGuard ng(vm);
    Tuple *tp = rt.raw(ng);
    for (uint32_t i = 0; i < n; ++i) {
        Value v = vm.co->roots[slots[i]];
        tp->items[i] = v;
        if (v_is_ptr(v))
            gc_barrier(vm, (GCObject *)tp, v);
    }
    tp->len = n;
    tp->hash_ok = 0;
    tp->hash = 0;
    return v_ptrv(tp);
}

static void green_timer_erase(VM &vm, GreenRt *rt, uint64_t id) {
    for (size_t i = 0; i < rt->timers_callbacks.size(); ++i) {
        if (rt->timers_callbacks[i].id == id) {
            uint32_t ridx = rt->timers_callbacks[i].root_idx;
            rt->timers_callbacks[i] = rt->timers_callbacks.back();
            rt->timers_callbacks.pop_back();
            green_timer_clear_root(vm, ridx);
            if (ridx != UINT32_MAX)
                rt->free_timer_roots.push_back(ridx);
            return;
        }
    }
}

static Coroutine *as_coro_arg(VM &vm, uint32_t slot, const char *who) {
    Value v = vm.co->vs.slots[slot];
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "%s: expected GreenThread/Fiber", who);
    return (Coroutine *)v_ptr(v);
}

static bool green_done(Coroutine *co) { return co && (co->green_state == 1 || co->green_state == 2); }

static std::string green_wait_graph_text(GreenRt *rt, std::string *cycle_out = nullptr,
                                         bool *has_cycle = nullptr) {
    if (has_cycle)
        *has_cycle = false;
    if (cycle_out)
        cycle_out->clear();
    std::unordered_map<Coroutine *, std::vector<Coroutine *>> adj;
    std::vector<Coroutine *> nodes;
    if (rt) {
        for (auto &w : rt->waits) {
            Coroutine *u = w.waiter;
            if (!u)
                continue;
            if (!adj.count(u))
                nodes.push_back(u);
            auto &edges = adj[u];
            if (w.mode == 0 || w.mode == 1 || w.mode == 2 || w.mode == 4) {
                for (Coroutine *t : w.targets) {
                    if (!t || green_done(t) || t == u)
                        continue;
                    bool exists = false;
                    for (Coroutine *x : edges)
                        if (x == t) {
                            exists = true;
                            break;
                        }
                    if (!exists)
                        edges.push_back(t);
                    if (!adj.count(t))
                        nodes.push_back(t);
                }
            }
        }
    }
    std::unordered_map<Coroutine *, int> color;
    std::vector<Coroutine *> stack;
    std::function<bool(Coroutine *)> dfs = [&](Coroutine *u) -> bool {
        color[u] = 1;
        stack.push_back(u);
        for (Coroutine *v : adj[u]) {
            if (color[v] == 1) {
                if (has_cycle)
                    *has_cycle = true;
                if (cycle_out) {
                    cycle_out->clear();
                    size_t start = 0;
                    while (start < stack.size() && stack[start] != v)
                        start++;
                    for (size_t i = start; i < stack.size(); ++i) {
                        if (i > start)
                            cycle_out->append("->");
                        cycle_out->append("f");
                        cycle_out->append(std::to_string(stack[i]->fiber_id));
                    }
                    cycle_out->append("->f");
                    cycle_out->append(std::to_string(v->fiber_id));
                }
                stack.pop_back();
                color[u] = 2;
                return true;
            }
            if (color[v] == 0 && dfs(v)) {
                stack.pop_back();
                color[u] = 2;
                return true;
            }
        }
        stack.pop_back();
        color[u] = 2;
        return false;
    };
    bool cyc = false;
    for (Coroutine *u : nodes)
        if (color[u] == 0 && dfs(u)) {
            cyc = true;
            break;
        }
    std::string out;
    if (cyc && cycle_out && !cycle_out->empty()) {
        out += "cycle=";
        out += *cycle_out;
        out += " ";
    }
    out += "edges=[";
    bool firstw = true;
    if (rt) {
        for (auto &w : rt->waits) {
            if (!firstw)
                out += ", ";
            firstw = false;
            out += "f";
            out += std::to_string(w.waiter ? w.waiter->fiber_id : 0);
            out += "(";
            out += std::to_string((int)w.mode);
            out += "/t";
            out += std::to_string(w.token);
            out += ")->";
            if (w.mode == 5) {
                out += "q";
                out += std::to_string(w.queue_id);
            } else {
                for (size_t j = 0; j < w.targets.size(); ++j) {
                    Coroutine *t = w.targets[j];
                    if (j)
                        out += ",";
                    out += "f";
                    out += std::to_string(t ? t->fiber_id : 0);
                    if (t && green_done(t))
                        out += "*";
                }
            }
        }
    }
    out += "]";
    if (has_cycle)
        *has_cycle = cyc;
    return out;
}

static void green_wake_waiter(VM &vm, GreenWait &w, Value value, uint8_t kind,
                              WaitCompleteKind wk = WaitCompleteKind::NONE) {
    Coroutine *co = w.waiter;
    if (!co)
        return;
    if (wk == WaitCompleteKind::NONE)
        wk = kind ? WaitCompleteKind::FAILED : WaitCompleteKind::COMPLETED;
    if (w.node.status == WaitStatus::PENDING) {
        w.node.status = WaitStatus::COMPLETED;
        w.node.result_kind = wk;
        w.state.complete(w.node, w.token, w.node.result_a, w.node.result_b, wk);
    }
    w.state.completed_count = 1;
    w.state.result_kind = wk;
    w.state.result_a = w.node.result_a;
    w.state.result_b = w.node.result_b;
    co->green_wait_token = 0;
    co->green_wake = value;
    co->green_wake_kind = kind;
    if (v_is_ptr(value))
        gc_barrier(vm, (GCObject *)co, value);
    co->green_state = 0;
    GreenRt *rt = green_rt(vm);
    co->green_ready_since = rt->aging_epoch;
    rt->ready.push_back(co);
    if (rt->ready.size() > rt->ready_peak)
        rt->ready_peak = rt->ready.size();
}

static void green_drop_wait(VM &vm, GreenRt *rt, size_t i) {
    if (!rt || i >= rt->waits.size())
        return;
    GreenWait &w = rt->waits[i];
    if (w.timer_id) {
        rt->timers.cancel(w.timer_id);
        w.timer_id = 0;
    }
    if (w.mode == 5 && w.queue_id) {
        auto qit = rt->wait_queues.find(w.queue_id);
        if (qit != rt->wait_queues.end()) {
            auto &dq = qit->second.waiters;
            for (auto it = dq.begin(); it != dq.end(); ++it) {
                if (*it == w.waiter) {
                    dq.erase(it);
                    break;
                }
            }
        }
    }
    if ((w.mode == 7 || w.mode == 8) && w.io_token) {
        pyl_aio_unwatch(vm, nullptr, w.io_fd, w.io_mask, (int64_t)w.io_token);
        w.io_token = 0;
    }
    if (i + 1 != rt->waits.size())
        rt->waits[i] = std::move(rt->waits.back()); // GreenWait 只移动：WaitNode::result 唯一持有附加数据
    rt->waits.pop_back();
    (void)vm;
}

// 异常/失败清理：按 (waiter, token) 摘除尚未完成的等待（含 aio watch / timer 清理）。
static bool green_drop_wait_by_token(VM &vm, GreenRt *rt, Coroutine *co, uint64_t token) {
    if (!rt || !co || !token)
        return false;
    for (size_t i = 0; i < rt->waits.size(); ++i) {
        GreenWait &w = rt->waits[i];
        if (w.waiter == co && w.token == token) {
            green_drop_wait(vm, rt, i);
            return true;
        }
    }
    return false;
}

static inline uint64_t green_secs_to_ns(double secs) {
    if (!(secs > 0.0))
        return 0;
    if (secs > 1e9)
        secs = 1e9;
    uint64_t ns = (uint64_t)(secs * 1e9);
    return ns ? ns : 1;
}

static void fiber_check_can_suspend(VM &vm, Coroutine *cur) {
    Coroutine *caller = cur ? cur->prev : nullptr;
    Coroutine *caller_stackful = enclosing_stackful_caller(caller);
    if (!cur || cur == &vm.main_co || !caller || !cur->fiber_ctx || !caller_stackful || !caller_stackful->fiber_ctx)
        pyl_error(vm, EXC_RUNTIME, "greenthread wait outside scheduler");
    if (cur->no_switch_depth > 0)
        pyl_error(vm, EXC_RUNTIME, "cannot switch during NoSwitchGuard");
    fiber_check_not_nested(vm);
}

// 在当前 GreenThread 内挂起到调度器（caller），恢复后读取 resume_arg。
static Value green_suspend_current(VM &vm, Coroutine *cur) {
    fiber_check_can_suspend(vm, cur); // 双保险：各等待原语登记前已检查；此处不得再留下半登记状态
    Coroutine *caller = cur->prev;
    Coroutine *caller_stackful = enclosing_stackful_caller(caller);
    if (vm.gc.heap)
        vm.gc.heap->note_old_finalizable((GCObject *)cur);
    cur->status = CO_SUSPENDED;
    cur->yield_value = VAL_NONE;
    caller->status = CO_RUNNING;
    vm.co = caller;
    cur->fiber_ctx->switch_to(*caller_stackful->fiber_ctx, true);
    // resumed by scheduler (pyl_resume sets pending_exc/vm.err for failure wake)
    vm.co = cur;
    cur->status = CO_RUNNING;
    if (vm.err_pending)
        throw PylThrown{};
    return cur->resume_arg;
}

static Value nf_sched_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_sched_add(fiber[, ticks[, context[, priority]]])");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_add");
    // co 非移动；入 ready 表前跨 green_context_capture（可重入分配）显式挂根。
    RootScope scope(vm);
    co = scope.keep_nonmoving(co);
    if (co == &vm.main_co)
        pyl_error(vm, EXC_RUNTIME, "_sched_add: cannot schedule main fiber");
    if (co->stackless)
        pyl_error(vm, EXC_RUNTIME, "_sched_add: cannot schedule stackless generator");
    if (co->status != CO_NEW && co->status != CO_SUSPENDED)
        pyl_error(vm, EXC_RUNTIME, "_sched_add: fiber must be new or suspended");
    if (co->green_mode && co->green_state == 3)
        pyl_error(vm, EXC_RUNTIME, "_sched_add: fiber is currently waiting");
    int64_t ticks = 1000;
    if (nargs >= 2 && v_is_int(vm.co->vs.slots[args_base + 1]))
        ticks = v_int(vm.co->vs.slots[args_base + 1]);
    if (ticks <= 0)
        ticks = 1000;
    GreenRt *rt = green_rt(vm);
    for (Coroutine *rc : rt->ready) {
        if (rc == co)
            pyl_error(vm, EXC_RUNTIME, "_sched_add: fiber already scheduled");
    }
    if (vm.fiber_limits.max_ready && rt->ready.size() >= vm.fiber_limits.max_ready)
        pyl_error(vm, EXC_RUNTIME, "max_ready limit exceeded (%u)", vm.fiber_limits.max_ready);
    co->green_mode = 1;
    co->green_due = 0;
    co->green_quantum = (uint32_t)ticks;
    co->green_ticks = (uint32_t)ticks;
    co->green_state = 0;
    co->green_wake = VAL_NONE;
    co->green_wake_kind = 0;
    co->green_result = VAL_NONE;
    co->green_error = VAL_NONE;
    co->green_preempted = 0;
    co->green_expired = 0;
    co->green_cancelled = 0;
    if (nargs >= 4 && v_is_int(vm.co->vs.slots[args_base + 3])) {
        int64_t p = v_int(vm.co->vs.slots[args_base + 3]);
        if (p < 0)
            p = 0;
        if (p > 255)
            p = 255;
        co->green_priority = (uint8_t)p;
    } else {
        co->green_priority = 0;
    }
    Value ctx = VAL_NONE;
    if (nargs >= 3)
        ctx = vm.co->vs.slots[args_base + 2];
    if (!v_is_ptr(ctx))
        ctx = green_context_capture(vm);
    co->green_context = ctx;
    if (v_is_ptr(ctx))
        gc_barrier(vm, (GCObject *)co, ctx);
    co->green_ready_since = rt->aging_epoch;
    co->green_run_count = 0;
    co->green_preempt_count = 0;
    rt->ready.push_back(co);
    if (rt->ready.size() > rt->ready_peak)
        rt->ready_peak = rt->ready.size();
    green_trace(vm, rt, co, GT_SPAWN, co->green_priority);
    return VAL_NONE;
}

static Value nf_sched_run(VM &vm, uint32_t, int, Handle<Dict>) {
    pyl_event_dispatch(vm);
    GreenRt *rt = green_rt(vm);
    if (rt->running)
        pyl_error(vm, EXC_RUNTIME, "greenthread scheduler already running");
    if (vm.co != &vm.main_co)
        pyl_error(vm, EXC_RUNTIME, "greenthread.run() must be called from main execution");
    rt->running = true;
    vm.main_co.green_context = green_context_capture(vm);
    try {
        while (true) {
            pyl_event_dispatch(vm);
            uint64_t now = green_now_ns();
            // TimerService 到期处理（sleep / 带超时的 WaitState；不创建每 Timer 线程）
            std::vector<TimerService::TimerEntry> expired;
            rt->timers.poll(now, expired);
            for (auto &te : expired) {
                bool wait_handled = false;
                for (size_t i = 0; i < rt->waits.size(); ++i) {
                    GreenWait &w = rt->waits[i];
                    if (w.timer_id != te.id)
                        continue;
                    w.timer_id = 0;
                    if (w.mode == 3) { // sleep 正常唤醒
                        green_wake_waiter(vm, w, VAL_NONE, 0);
                    } else if (w.mode == 4) { // select 超时返回 []（不抛错）
                        Root<List> rla(vm, pyl_new_list_tmp(vm));
                        rt->timeout_count++;
                        green_trace(vm, rt, w.waiter, GT_TIMEOUT, 4);
                        green_wake_waiter(vm, w, v_ptrv(rla), 0);
                    } else if (w.mode == 8 || w.mode == 9) { // 插件 fd 等待 / 外部事件等待：超时作为正常返回 0
                        rt->timeout_count++;
                        green_trace(vm, rt, w.waiter, GT_TIMEOUT, w.mode);
                        green_wake_waiter(vm, w, VAL_NONE, 0, WaitCompleteKind::TIMEOUT);
                    } else {
                        Value terr = pyl_make_exc(vm, EXC_TIMEOUT, "wait timed out");
                        Root<Value> rterr(vm, terr);
                        rt->timeout_count++;
                        green_trace(vm, rt, w.waiter, GT_TIMEOUT, w.mode);
                        green_wake_waiter(vm, w, rterr.get(), 1, WaitCompleteKind::TIMEOUT);
                    }
                    green_drop_wait(vm, rt, i);
                    wait_handled = true;
                    break;
                }
                if (wait_handled)
                    continue;
                uint32_t cb_root = UINT32_MAX;
                bool one_shot = te.interval_ns == 0;
                for (auto &gt : rt->timers_callbacks) {
                    if (gt.id == te.id) {
                        cb_root = gt.root_idx;
                        break;
                    }
                }
                if (cb_root == UINT32_MAX)
                    continue;
                Value cb_err = VAL_NONE;
                bool ok = green_timer_invoke(vm, cb_root, &cb_err);
                if (!ok) {
                    Root<Value> rerr(vm, cb_err);
                    rt->timers.cancel(te.id);
                    green_timer_erase(vm, rt, te.id);
                    rt->running = false;
                    pyl_throw(vm, rerr.get());
                }
                if (one_shot)
                    green_timer_erase(vm, rt, te.id);
            }
            // 普通等待完成检查
            for (size_t i = 0; i < rt->waits.size();) {
                GreenWait &w = rt->waits[i];
                bool can = false;
                Value wake = VAL_NONE;
                uint8_t kind = 0;
                if (w.mode == 3 || w.mode == 5 || w.mode == 7 || w.mode == 8 || w.mode == 9) {
                    ++i;
                    continue;
                } else if (w.mode == 2) { // wait_all
                    bool all = true;
                    Coroutine *bad = nullptr;
                    for (Coroutine *t : w.targets) {
                        if (!green_done(t)) {
                            all = false;
                            break;
                        }
                        if (t->green_state == 2 && !bad)
                            bad = t;
                    }
                    if (all) {
                        can = true;
                        if (bad) {
                            wake = bad->green_error;
                            kind = 1;
                        } else {
                            Root<List> rla(vm, pyl_new_list_tmp(vm));
                            for (Coroutine *t : w.targets) {
                                Root<Value> rv(vm, t->green_result);
                                {
                                    NoGCGuard ng(vm);
                                    list_push(vm, rla.raw(ng), rv.get());
                                }
                            }
                            wake = v_ptrv(rla);
                        }
                    }
                } else if (w.mode == 1) { // wait_any -> return target coroutine
                    for (Coroutine *t : w.targets) {
                        if (green_done(t)) {
                            can = true;
                            wake = v_ptrv(t);
                            break;
                        }
                    }
                } else if (w.mode == 4) { // select -> currently done list
                    bool any = false;
                    for (Coroutine *t : w.targets) {
                        if (green_done(t)) {
                            any = true;
                            break;
                        }
                    }
                    if (any) {
                        can = true;
                        Root<List> rla(vm, pyl_new_list_tmp(vm));
                        for (Coroutine *t : w.targets) {
                            if (green_done(t)) {
                                Root<Value> rv(vm, v_ptrv(t));
                                NoGCGuard ng(vm);
                                list_push(vm, rla.raw(ng), rv.get());
                            }
                        }
                        wake = v_ptrv(rla);
                    }
                } else { // join single
                    Coroutine *t = w.targets[0];
                    if (green_done(t)) {
                        can = true;
                        if (t->green_state == 2) {
                            wake = t->green_error;
                            kind = 1;
                        } else {
                            wake = t->green_result;
                        }
                    }
                }
                if (can) {
                    green_wake_waiter(vm, w, wake, kind);
                    green_drop_wait(vm, rt, i);
                    continue;
                }
                ++i;
            }
            if (rt->ready.empty()) {
                if (rt->waits.empty() && rt->timers_callbacks.empty())
                    break;
                uint64_t next_deadline = 0;
                bool has_timer = rt->timers.next_deadline(next_deadline);
                if (green_has_io_wait(rt)) {
                    // Fiber I/O 就绪等待：调度器直接驱动 aio poll（只消费 Fiber 专属 token 事件）
                    int timeout_ms = -1;
                    if (has_timer) {
                        uint64_t now2 = green_now_ns();
                        uint64_t wait_ns = next_deadline > now2 ? next_deadline - now2 : 0;
                        if (wait_ns == 0)
                            continue;
                        uint64_t ms = (wait_ns + 999999ull) / 1000000ull;
                        if (ms > 0x7FFFFFFFull)
                            ms = 0x7FFFFFFFull;
                        timeout_ms = (int)ms;
                    }
                    if (green_has_active_external_wait(rt) && (timeout_ms < 0 || timeout_ms > 10))
                        timeout_ms = 10; // 同时有跨线程外部等待：分片回看 ExternalEventQueue
                    IoPollCtx ctx;
                    pyl_aio_poll_events(vm, timeout_ms, green_io_event_cb, &ctx);
                    for (auto &ev : ctx.events) {
                        for (size_t i = 0; i < rt->waits.size(); ++i) {
                            GreenWait &w = rt->waits[i];
                            if ((w.mode != 7 && w.mode != 8) || w.io_token != ev.token)
                                continue;
                            if (ev.status == 3 || ev.status == 4) {
                                Value v = pyl_int(vm, ev.status == 3 ? 1 : 2);
                                green_wake_waiter(vm, w, v, 0);
                            } else {
                                Value err = pyl_make_exc(vm, EXC_IO, "fiber io wait error");
                                Root<Value> re(vm, err);
                                green_wake_waiter(vm, w, re.get(), 1, WaitCompleteKind::FAILED);
                            }
                            green_drop_wait(vm, rt, i);
                            break;
                        }
                    }
                    continue;
                }
                if (!has_timer) {
                    if (rt->waits.empty()) {
                        rt->timers_callbacks.clear();
                        break;
                    }
                    if (green_has_active_external_wait(rt)) {
                        // 跨线程事件驱动的等待：有在途工作时无 timer 也保持阻塞到事件入队。
                        if (vm.event_disp)
                            vm.event_disp->queue->wait_for_event_indefinite();
                        else
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        continue;
                    }
                    if (!green_has_non_external_wait(rt)) {
                        // 只剩休眠的外部等待（如空闲 executor pump）：不阻止 run() 返回。
                        break;
                    }
                    std::string cycle;
                    bool has_cycle = false;
                    std::string edges = green_wait_graph_text(rt, &cycle, &has_cycle);
                    std::string info = "ready=0 waits=" + std::to_string(rt->waits.size()) + " " + edges;
                    rt->deadlock_count++;
                    rt->deadlock_info = info;
                    while (!rt->waits.empty())
                        green_drop_wait(vm, rt, 0);
                    rt->running = false;
                    green_trace(vm, rt, nullptr, GT_DEADLOCK, (uint32_t)rt->deadlock_count);
                    pyl_error(vm, EXC_RUNTIME, "deadlock detected: %s", info.c_str());
                }
                uint64_t now2 = green_now_ns();
                uint64_t wait_ns = next_deadline > now2 ? next_deadline - now2 : 0;
                if (wait_ns == 0)
                    continue;
                if (vm.event_disp) {
                    vm.event_disp->queue->wait_for_event(wait_ns);
                } else {
                    std::this_thread::sleep_for(std::chrono::nanoseconds(wait_ns));
                }
                continue;
            }
            // Priority + Aging：数值越小优先级越高；等待期间按调度 epoch 老化，
            // 老化到同级后以 ready_since 更早者优先，避免持续高优先级 yield 饿死低优先级。
            uint64_t epoch = rt->aging_epoch++;
            unsigned min_eff = 0xFFFFFFFFu;
            uint64_t oldest = UINT64_MAX;
            auto eff_priority = [&](Coroutine *c) -> unsigned {
                unsigned p = c->green_priority;
                if (!rt->aging_interval)
                    return p;
                uint64_t waited = epoch >= c->green_ready_since ? epoch - c->green_ready_since : 0;
                unsigned age = (unsigned)(waited / rt->aging_interval);
                return age >= p ? 0u : p - age;
            };
            for (Coroutine *c : rt->ready) {
                unsigned ep = eff_priority(c);
                if (ep < min_eff || (ep == min_eff && c->green_ready_since < oldest)) {
                    min_eff = ep;
                    oldest = c->green_ready_since;
                }
            }
            size_t cnt = 0;
            for (Coroutine *c : rt->ready)
                if (eff_priority(c) == min_eff && c->green_ready_since == oldest)
                    cnt++;
            size_t want = 0;
            if (rt->deterministic && cnt > 1) {
                uint64_t x = rt->rng_state ? rt->rng_state : 1;
                x ^= x >> 12;
                x ^= x << 25;
                x ^= x >> 27;
                rt->rng_state = x;
                uint64_t r = x * 2685821657736338717ULL;
                want = (size_t)(r % cnt);
            }
            size_t pick = 0;
            size_t seen = 0;
            for (size_t i = 0; i < rt->ready.size(); ++i) {
                Coroutine *c = rt->ready[i];
                if (eff_priority(c) != min_eff || c->green_ready_since != oldest)
                    continue;
                if (seen == want) {
                    pick = i;
                    break;
                }
                seen++;
            }
            Coroutine *co = rt->ready[pick];
            rt->ready.erase(rt->ready.begin() + (long)pick);
            if (!co || co->green_state == 3 || co->green_state == 1 || co->green_state == 2)
                continue;
            // co 已离开 ready 表（H-01 挂根钩子不再覆盖）：本次迭代内显式挂根，覆盖 resume 前后
            // 到重新入表之间的全部窗口。co 非移动，keep_nonmoving 返回原指针。
            RootScope picked(vm);
            co = picked.keep_nonmoving(co);
            // 先做可能分配/触发 GC 的上下文切换与计数，再取走唤醒值：唤醒值取走前位于
            // co->green_wake（GC 根），取走后只以裸 Value 传给 pyl_resume（其入口立即落到 resume_arg）。
            green_context_set_current(vm, co->green_context);
            co->green_preempted = 0;
            co->green_run_count++;
            rt->context_switches++;
            green_trace(vm, rt, co, GT_RUN, co->green_priority);
            Value arg = co->green_wake;
            bool is_err = co->green_wake_kind != 0;
            co->green_wake = VAL_NONE;
            co->green_wake_kind = 0;
            if (is_err) {
                co->pending_exc = arg;
                gc_barrier(vm, (GCObject *)co, arg);
                arg = VAL_NONE;
            }
            bool err = false;
            Value r = pyl_resume(vm, co, arg, &err);
            // 先落盘返回值/异常到 co 字段（GC 根），再做可能分配/触发 GC 的 context 捕获，
            // 避免 GC stress 下 r 仍是未根裸 Value 被搬迁。
            bool dead = co->status == CO_DEAD;
            if (dead) {
                if (err) {
                    co->green_error = r;
                    co->green_state = 2;
                    if (v_is_ptr(r))
                        gc_barrier(vm, (GCObject *)co, r);
                    rt->failed++;
                    green_trace(vm, rt, co, GT_FAIL, 0);
                } else {
                    co->green_result = r;
                    co->green_state = 1;
                    if (v_is_ptr(r))
                        gc_barrier(vm, (GCObject *)co, r);
                    rt->completed++;
                    green_trace(vm, rt, co, GT_DONE, 0);
                }
            }
            {
                Value after = green_context_capture(vm);
                if (v_is_ptr(after)) {
                    co->green_context = after;
                    gc_barrier(vm, (GCObject *)co, after);
                }
                green_context_set_current(vm, vm.main_co.green_context);
            }
            if (!dead) {
                if (co->green_state == 3) {
                    green_trace(vm, rt, co, GT_WAIT, 0);
                } else {
                    if (co->green_preempted) {
                        co->green_preempted = 0;
                        co->green_preempt_count++;
                        rt->preempt_count++;
                        green_trace(vm, rt, co, GT_PREEMPT, 0);
                    } else {
                        rt->yield_count++;
                        green_trace(vm, rt, co, GT_YIELD, 0);
                    }
                    co->green_state = 0;
                    co->green_ready_since = rt->aging_epoch;
                    rt->ready.push_back(co);
                }
            }
        }
    } catch (...) {
        rt->running = false;
        throw;
    }
    rt->running = false;
    return VAL_NONE;
}

static Value nf_sched_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_sched_wait(mode, target[, timeout])");
    Coroutine *cur = vm.co;
    if (!cur || cur == &vm.main_co || !cur->green_mode || !cur->prev)
        pyl_error(vm, EXC_RUNTIME, "_sched_wait outside GreenThread");
    int64_t mode = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    Value tv = vm.co->vs.slots[args_base + 1];
    double timeout_s = 0.0;
    if (nargs >= 3) {
        Value tvtime = vm.co->vs.slots[args_base + 2];
        if (v_is_double(tvtime))
            timeout_s = v_dbl(tvtime);
        else if (v_is_int(tvtime))
            timeout_s = (double)v_int(tvtime);
    }
    if (!(timeout_s >= 0.0))
        pyl_error(vm, EXC_VALUE, "_sched_wait: timeout must be >= 0");
    std::vector<Coroutine *> targets;
    if (mode == 1 || mode == 2 || mode == 4) {
        if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_LIST))
            pyl_error(vm, EXC_TYPE, "_sched_wait expects list of GreenThread/Fiber");
        Root<List> rla(vm, (List *)v_ptr(tv));
        bool bad_item = false;
        {
            NoGCGuard ng(vm); // 只读校验窗口：不产生 GC 点
            List *la = rla.raw(ng);
            for (uint32_t i = 0; i < la->size; ++i) {
                Value x = la->items[i];
                if (!(v_is_ptr(x) && v_ptr(x)->tt == T_COROUTINE)) {
                    bad_item = true;
                    break;
                }
                targets.push_back((Coroutine *)v_ptr(x));
            }
        }
        if (bad_item)
            pyl_error(vm, EXC_TYPE, "_sched_wait list item must be Fiber");
    } else {
        if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_COROUTINE))
            pyl_error(vm, EXC_TYPE, "_sched_wait expects Fiber");
        targets.push_back((Coroutine *)v_ptr(tv));
    }
    if (targets.empty()) {
        if (mode == 4) {
            Root<List> rla(vm, pyl_new_list_tmp(vm));
            return v_ptrv(rla);
        }
        return VAL_NONE;
    }
    // 立即完成快路径
    if (mode == 0) {
        Coroutine *t = targets[0];
        if (green_done(t)) {
            if (t->green_state == 2)
                pyl_throw(vm, t->green_error);
            return t->green_result;
        }
    } else if (mode == 1) {
        for (Coroutine *t : targets)
            if (green_done(t))
                return v_ptrv(t);
    } else if (mode == 2) {
        bool all = true;
        Coroutine *bad = nullptr;
        for (Coroutine *t : targets) {
            if (!green_done(t)) {
                all = false;
                break;
            }
            if (t->green_state == 2 && !bad)
                bad = t;
        }
        if (all) {
            if (bad)
                pyl_throw(vm, bad->green_error);
            Root<List> rla(vm, pyl_new_list_tmp(vm));
            for (Coroutine *t : targets) {
                Root<Value> rv(vm, t->green_result);
                NoGCGuard ng(vm);
                list_push(vm, rla.raw(ng), rv.get());
            }
            return v_ptrv(rla);
        }
    } else if (mode == 4) {
        bool any = false;
        for (Coroutine *t : targets)
            if (green_done(t)) {
                any = true;
                break;
            }
        if (any) {
            Root<List> rla(vm, pyl_new_list_tmp(vm));
            for (Coroutine *t : targets) {
                if (green_done(t)) {
                    Root<Value> rv(vm, v_ptrv(t));
                    NoGCGuard ng(vm);
                    list_push(vm, rla.raw(ng), rv.get());
                }
            }
            return v_ptrv(rla);
        }
    }
    fiber_check_can_suspend(vm, cur); // 登记等待之前
    GreenRt *rt = green_rt(vm);
    GreenWait w;
    w.waiter = cur;
    w.mode = (uint8_t)mode;
    w.targets = targets;
    w.token = rt->next_token++;
    ensure_event_registered(vm, cur);
    w.node.fiber = FiberHandle{cur->fiber_id, cur->fiber_generation};
    w.node.token = w.token;
    w.node.status = WaitStatus::PENDING;
    w.state.type = (mode == 0) ? FiberWaitType::WAIT_JOIN
                              : (mode == 1) ? FiberWaitType::WAIT_ANY
                                            : (mode == 2) ? FiberWaitType::WAIT_ALL
                                                          : (mode == 4) ? FiberWaitType::WAIT_SELECT
                                                                        : FiberWaitType::WAIT_NONE;
    w.state.token = w.token;
    w.state.pending_count = (uint32_t)targets.size();
    w.state.completed_count = 0;
    w.state.result_kind = WaitCompleteKind::NONE;
    if (timeout_s > 0.0) {
        uint64_t ns = green_secs_to_ns(timeout_s);
        w.deadline_ns = green_now_ns() + ns;
        w.timer_id = rt->timers.add(ns);
    }
    cur->green_wait_token = w.token;
    rt->wait_count++;
    rt->waits.push_back(std::move(w));
    cur->green_state = 3;
    Value r = green_suspend_current(vm, cur);
    cur->green_wait_token = 0;
    return r;
}

static Value nf_sched_sleep(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_sched_sleep(seconds)");
    Coroutine *cur = vm.co;
    if (!cur || cur == &vm.main_co || !cur->green_mode || !cur->prev)
        pyl_error(vm, EXC_RUNTIME, "_sched_sleep outside GreenThread");
    Value v = vm.co->vs.slots[args_base];
    double secs = v_is_double(v) ? v_dbl(v) : (v_is_int(v) ? (double)v_int(v) : -1.0);
    if (!(secs >= 0.0))
        pyl_error(vm, EXC_TYPE, "_sched_sleep(seconds): invalid duration");
    if (secs <= 0.0)
        return VAL_NONE;
    fiber_check_can_suspend(vm, cur); // 登记等待之前（零时长快路径不受限）
    GreenRt *rt = green_rt(vm);
    GreenWait w;
    w.waiter = cur;
    w.mode = 3;
    w.token = rt->next_token++;
    uint64_t ns = green_secs_to_ns(secs);
    if (ns == 0)
        ns = 1;
    w.deadline_ns = green_now_ns() + ns;
    w.timer_id = rt->timers.add(ns);
    ensure_event_registered(vm, cur);
    w.node.fiber = FiberHandle{cur->fiber_id, cur->fiber_generation};
    w.node.token = w.token;
    w.node.status = WaitStatus::PENDING;
    w.state.type = FiberWaitType::WAIT_TIMER;
    w.state.token = w.token;
    w.state.pending_count = 1;
    w.state.completed_count = 0;
    w.state.result_kind = WaitCompleteKind::NONE;
    cur->green_wait_token = w.token;
    rt->wait_count++;
    rt->waits.push_back(std::move(w));
    cur->green_state = 3;
    Value r = green_suspend_current(vm, cur);
    cur->green_wait_token = 0;
    return r;
}

// Fiber I/O 就绪等待：注册 aio ReadyWatch（Fiber 专属 token 命名空间），挂起当前 Fiber；
// 调度器空闲时 poll aio 并通过 GreenWait mode=7 唤醒；超时走 TimerService。
static Value nf_io_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_io_wait(fd[, mask[, timeout]])");
    Coroutine *cur = vm.co;
    if (!cur || cur == &vm.main_co || !cur->green_mode || !cur->prev)
        pyl_error(vm, EXC_RUNTIME, "_io_wait outside GreenThread");
    int64_t fd = 0;
    int64_t mask = 1;
    if (!v_as_int64(vm, vm.co->vs.slots[args_base], &fd) || fd < 0 || fd > 0x7FFFFFFF)
        pyl_error(vm, EXC_VALUE, "_io_wait: invalid fd");
    if (nargs >= 2) {
        if (!v_as_int64(vm, vm.co->vs.slots[args_base + 1], &mask))
            pyl_error(vm, EXC_TYPE, "_io_wait: mask must be int");
        if (mask < 1 || mask > 3)
            pyl_error(vm, EXC_VALUE, "_io_wait: mask must be 1, 2 or 3");
    }
    bool has_timeout = false;
    double timeout_s = 0.0;
    if (nargs >= 3) {
        Value tv = vm.co->vs.slots[args_base + 2];
        if (tv != VAL_NONE) {
            if (!v_as_double_chk(vm, tv, &timeout_s))
                pyl_error(vm, EXC_TYPE, "_io_wait: timeout must be a number or None");
            if (timeout_s < 0.0 || timeout_s != timeout_s)
                pyl_error(vm, EXC_VALUE, "_io_wait: timeout must be >= 0");
            has_timeout = true;
        }
    }
    fiber_check_can_suspend(vm, cur); // 登记 aio watch 之前
    GreenRt *rt = green_rt(vm);
    rt->waits.reserve(rt->waits.size() + 1); // 先预留：防 aio_watch/timer_add 后 push_back OOM 泄漏
    uint64_t io_tok = rt->next_io_token++;
    if (pyl_aio_watch(vm, nullptr, (intptr_t)fd, (uint32_t)mask, (int64_t)io_tok, 0) != 0)
        pyl_error(vm, EXC_IO, "cannot watch fd for fiber I/O");
    GreenWait w;
    w.waiter = cur;
    w.mode = 7;
    w.io_token = io_tok;
    w.io_fd = (intptr_t)fd;
    w.io_mask = (uint32_t)mask;
    w.token = rt->next_token++;
    try {
        ensure_event_registered(vm, cur);
        w.node.fiber = FiberHandle{cur->fiber_id, cur->fiber_generation};
        w.node.token = w.token;
        w.node.status = WaitStatus::PENDING;
        w.state.type = FiberWaitType::WAIT_IO;
        w.state.token = w.token;
        w.state.pending_count = 1;
        w.state.completed_count = 0;
        w.state.result_kind = WaitCompleteKind::NONE;
        if (has_timeout) {
            uint64_t ns = timeout_s <= 0.0 ? 1ull : green_secs_to_ns(timeout_s);
            w.deadline_ns = green_now_ns() + ns;
            w.timer_id = rt->timers.add(ns);
        }
        cur->green_wait_token = w.token;
        rt->wait_count++;
        rt->waits.push_back(std::move(w));
    } catch (...) {
        if (w.timer_id)
            rt->timers.cancel(w.timer_id);
        pyl_aio_unwatch(vm, nullptr, (intptr_t)fd, (uint32_t)mask, (int64_t)io_tok);
        throw;
    }
    cur->green_state = 3;
    Value r = green_suspend_current(vm, cur);
    cur->green_wait_token = 0;
    return r;
}

// 插件侧 Fiber 协作等待公共前置检查：返回 0 可挂起；否则写入 *err 错误码并返回 -1。
static int green_plugin_wait_precheck(VM &vm, Coroutine *cur, int *err) {
    if (vm.err_pending) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_ABORTED;
        return -1;
    }
    if (!cur || cur == &vm.main_co || !cur->green_mode || !cur->prev || !cur->fiber_ctx) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_NOT_GREEN;
        return -1;
    }
    Coroutine *caller = cur->prev;
    Coroutine *caller_stackful = enclosing_stackful_caller(caller);
    if (!caller || !caller_stackful || !caller_stackful->fiber_ctx) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_NOT_GREEN;
        return -1;
    }
    if (cur->no_switch_depth > 0 || (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_CANNOT_SUSPEND;
        return -1;
    }
    return 0;
}

// 插件 ABI：在 GreenThread 内等待 fd 可读/可写（等价 fiber._io_wait 的 C 入口，mode=8）。
// 返回 >0=就绪位（1 读 / 2 写），0=超时，-1=失败（*err=PYL_FIBER_WAIT_ERR_*）。
static int fiber_event_wait_impl(VM &vm, intptr_t fd, uint32_t mask, double timeout_s, int *err) {
    if (err)
        *err = 0;
    if (fd < 0 || mask == 0 || (mask & ~((uint32_t)(PYL_AIO_READ | PYL_AIO_WRITE))) != 0 || timeout_s != timeout_s) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_INVALID;
        return -1;
    }
    Coroutine *cur = vm.co;
    if (green_plugin_wait_precheck(vm, cur, err) != 0)
        return -1;
    if (timeout_s == 0.0)
        return 0; // 非阻塞轮询：调用方刚从 recv/connect 等得到 EWOULDBLOCK，直接报告超时
    GreenRt *rt = green_rt(vm);
    ensure_event_registered(vm, cur);
    try {
        rt->waits.reserve(rt->waits.size() + 1);
    } catch (...) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        return -1;
    }
    uint64_t io_tok = rt->next_io_token++;
    if (pyl_aio_watch(vm, nullptr, fd, mask, (int64_t)io_tok, 0) != 0) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        return -1;
    }
    GreenWait w;
    w.waiter = cur;
    w.mode = 8;
    w.io_token = io_tok;
    w.io_fd = fd;
    w.io_mask = mask;
    w.token = rt->next_token++;
    const uint64_t tok = w.token;
    w.node.fiber = FiberHandle{cur->fiber_id, cur->fiber_generation};
    w.node.token = w.token;
    w.node.status = WaitStatus::PENDING;
    w.state.type = FiberWaitType::WAIT_IO;
    w.state.token = w.token;
    w.state.pending_count = 1;
    w.state.completed_count = 0;
    w.state.result_kind = WaitCompleteKind::NONE;
    if (timeout_s > 0.0) {
        uint64_t ns = green_secs_to_ns(timeout_s);
        if (ns == 0)
            ns = 1;
        w.deadline_ns = green_now_ns() + ns;
        w.timer_id = rt->timers.add(ns);
    }
    const uint64_t timer_id = w.timer_id;
    try {
        rt->waits.push_back(std::move(w));
    } catch (...) {
        if (timer_id)
            rt->timers.cancel(timer_id);
        pyl_aio_unwatch(vm, nullptr, fd, mask, (int64_t)io_tok);
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        return -1;
    }
    cur->green_wait_token = tok;
    rt->wait_count++;
    cur->green_state = 3;
    Value r = VAL_NONE;
    try {
        r = green_suspend_current(vm, cur);
    } catch (const PylThrown &) {
        cur->green_wait_token = 0;
        green_drop_wait_by_token(vm, rt, cur, tok);
        if (err)
            *err = PYL_FIBER_WAIT_ERR_ABORTED; // vm.err_pending 保留，调用方须立即返回
        return -1;
    } catch (...) {
        cur->green_wait_token = 0;
        green_drop_wait_by_token(vm, rt, cur, tok);
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        throw;
    }
    cur->green_wait_token = 0;
    if (r == VAL_NONE || !v_is_int(r))
        return 0; // 超时
    int bits = (int)v_int(r);
    return bits > 0 ? bits : 0;
}

// 内部：等待一次外部事件（mode=9；blocking_call GreenThread 协作使用；WAKE 等事件唤醒当前 Fiber）。
// 返回 1=事件唤醒，0=超时，-1=失败（*err=PYL_FIBER_WAIT_ERR_*；ABORTED 时保留 pending 异常）。
static int fiber_external_wait_impl(VM &vm, double timeout_s, int *err) {
    if (err)
        *err = 0;
    if (timeout_s != timeout_s) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_INVALID;
        return -1;
    }
    Coroutine *cur = vm.co;
    if (green_plugin_wait_precheck(vm, cur, err) != 0)
        return -1;
    if (timeout_s == 0.0)
        return 0;
    GreenRt *rt = green_rt(vm);
    ensure_event_registered(vm, cur);
    try {
        rt->waits.reserve(rt->waits.size() + 1);
    } catch (...) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        return -1;
    }
    GreenWait w;
    w.waiter = cur;
    w.mode = 9;
    w.token = rt->next_token++;
    const uint64_t tok = w.token;
    w.node.fiber = FiberHandle{cur->fiber_id, cur->fiber_generation};
    w.node.token = w.token;
    w.node.status = WaitStatus::PENDING;
    w.state.type = FiberWaitType::WAIT_EVENT;
    w.state.token = w.token;
    w.state.pending_count = 1;
    w.state.completed_count = 0;
    w.state.result_kind = WaitCompleteKind::NONE;
    if (timeout_s > 0.0) {
        uint64_t ns = green_secs_to_ns(timeout_s);
        if (ns == 0)
            ns = 1;
        w.deadline_ns = green_now_ns() + ns;
        w.timer_id = rt->timers.add(ns);
    }
    const uint64_t timer_id = w.timer_id;
    try {
        rt->waits.push_back(std::move(w));
    } catch (...) {
        if (timer_id)
            rt->timers.cancel(timer_id);
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        return -1;
    }
    cur->green_wait_token = tok;
    rt->wait_count++;
    cur->green_state = 3;
    Value r = VAL_NONE;
    try {
        r = green_suspend_current(vm, cur);
    } catch (const PylThrown &) {
        cur->green_wait_token = 0;
        green_drop_wait_by_token(vm, rt, cur, tok);
        if (err)
            *err = PYL_FIBER_WAIT_ERR_ABORTED;
        return -1;
    } catch (...) {
        cur->green_wait_token = 0;
        green_drop_wait_by_token(vm, rt, cur, tok);
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        throw;
    }
    cur->green_wait_token = 0;
    return (r != VAL_NONE) ? 1 : 0;
}

// WaitQueue 没有独立于等待者的状态（唤醒不累积：无等待者时的 wake 即丢失），因此无等待者的
// 非 external 队列可以安全擦除；_wq_wait 遇到已回收的 id 会按需重建。external 队列带有
// active 语义（在途工作，供调度器判死锁），生命周期长且数量少，不参与回收。
static void green_wq_sweep_idle(GreenRt *rt) {
    for (auto it = rt->wait_queues.begin(); it != rt->wait_queues.end();) {
        if (!it->second.external && it->second.waiters.empty())
            it = rt->wait_queues.erase(it);
        else
            ++it;
    }
}

static Value nf_wq_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    if (++rt->wq_since_sweep >= 512) {
        rt->wq_since_sweep = 0;
        green_wq_sweep_idle(rt);
    }
    uint64_t id = rt->next_queue_id++;
    bool external = false;
    if (nargs >= 1) {
        Value ev = vm.co->vs.slots[args_base];
        if (v_is_bool(ev))
            external = (ev == VAL_TRUE);
        else if (v_is_int(ev))
            external = v_int(ev) != 0;
    }
    GreenWaitQueue q;
    q.external = external;
    rt->wait_queues[id] = std::move(q);
    return pyl_int(vm, (int64_t)id);
}

static int green_wq_wake_impl(VM &vm, GreenRt *rt, uint64_t qid, uint32_t count, Value value) {
    auto qit = rt->wait_queues.find(qid);
    if (qit == rt->wait_queues.end())
        return 0;
    auto &dq = qit->second.waiters;
    int woken = 0;
    while (woken < (int)count && !dq.empty()) {
        Coroutine *co = dq.front();
        dq.pop_front();
        if (!co || co->status == CO_DEAD)
            continue;
        for (size_t i = 0; i < rt->waits.size(); ++i) {
            GreenWait &w = rt->waits[i];
            if (w.mode == 5 && w.queue_id == qid && w.waiter == co) {
                if (v_is_ptr(value))
                    gc_barrier(vm, (GCObject *)co, value);
                green_wake_waiter(vm, w, value, 0);
                green_drop_wait(vm, rt, i);
                woken++;
                break;
            }
        }
    }
    return woken;
}

static Value nf_wq_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_wq_wait(queue[, timeout])");
    Coroutine *cur = vm.co;
    if (!cur || cur == &vm.main_co || !cur->green_mode || !cur->prev)
        pyl_error(vm, EXC_RUNTIME, "_wq_wait outside GreenThread");
    int64_t qidv = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    if (qidv <= 0)
        pyl_error(vm, EXC_VALUE, "_wq_wait: invalid queue id");
    uint64_t qid = (uint64_t)qidv;
    double timeout_s = 0.0;
    if (nargs >= 2) {
        Value tv = vm.co->vs.slots[args_base + 1];
        if (v_is_double(tv))
            timeout_s = v_dbl(tv);
        else if (v_is_int(tv))
            timeout_s = (double)v_int(tv);
    }
    if (!(timeout_s >= 0.0))
        pyl_error(vm, EXC_VALUE, "_wq_wait: timeout must be >= 0");
    fiber_check_can_suspend(vm, cur); // 登记等待之前
    GreenRt *rt = green_rt(vm);
    if (rt->wait_queues.find(qid) == rt->wait_queues.end()) {
        if (qid >= rt->next_queue_id)
            pyl_error(vm, EXC_VALUE, "_wq_wait: unknown queue id");
        rt->wait_queues[qid] = GreenWaitQueue(); // 空闲回收过的队列：按需重建（非 external）
    }
    GreenWait w;
    w.waiter = cur;
    w.mode = 5;
    w.queue_id = qid;
    w.token = rt->next_token++;
    ensure_event_registered(vm, cur);
    w.node.fiber = FiberHandle{cur->fiber_id, cur->fiber_generation};
    w.node.token = w.token;
    w.node.status = WaitStatus::PENDING;
    w.state.type = FiberWaitType::WAIT_QUEUE;
    w.state.token = w.token;
    w.state.pending_count = 1;
    w.state.completed_count = 0;
    w.state.result_kind = WaitCompleteKind::NONE;
    if (timeout_s > 0.0) {
        uint64_t ns = green_secs_to_ns(timeout_s);
        w.deadline_ns = green_now_ns() + ns;
        w.timer_id = rt->timers.add(ns);
    }
    cur->green_wait_token = w.token;
    rt->wait_count++;
    rt->waits.push_back(std::move(w));
    rt->wait_queues[qid].waiters.push_back(cur);
    cur->green_state = 3;
    Value r = green_suspend_current(vm, cur);
    cur->green_wait_token = 0;
    return r;
}

// 跨线程事件驱动的等待：external WaitQueue 上挂起；若事件先到（落自身 mailbox）则清掉并立即返回，
// 调用方随后重新排空完成表。避免事件先于等待注册时丢失唤醒。
static Value nf_wq_wait_event(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_wq_wait_event(queue)");
    Coroutine *cur = vm.co;
    if (!cur || cur == &vm.main_co || !cur->green_mode || !cur->prev)
        pyl_error(vm, EXC_RUNTIME, "_wq_wait_event outside GreenThread");
    int64_t qidv = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    if (qidv <= 0)
        pyl_error(vm, EXC_VALUE, "_wq_wait_event: invalid queue id");
    uint64_t qid = (uint64_t)qidv;
    GreenRt *rt = green_rt(vm);
    auto qit = rt->wait_queues.find(qid);
    if (qit == rt->wait_queues.end() || !qit->second.external)
        pyl_error(vm, EXC_VALUE, "_wq_wait_event: not an external queue");
    if (cur->event_mailbox && !cur->event_mailbox->empty()) {
        cur->event_mailbox->clear();
        return VAL_NONE;
    }
    fiber_check_can_suspend(vm, cur); // 登记等待之前
    GreenWait w;
    w.waiter = cur;
    w.mode = 5;
    w.queue_id = qid;
    w.token = rt->next_token++;
    ensure_event_registered(vm, cur);
    w.node.fiber = FiberHandle{cur->fiber_id, cur->fiber_generation};
    w.node.token = w.token;
    w.node.status = WaitStatus::PENDING;
    w.state.type = FiberWaitType::WAIT_QUEUE;
    w.state.token = w.token;
    w.state.pending_count = 1;
    w.state.completed_count = 0;
    w.state.result_kind = WaitCompleteKind::NONE;
    cur->green_wait_token = w.token;
    rt->wait_count++;
    rt->waits.push_back(std::move(w));
    rt->wait_queues[qid].waiters.push_back(cur);
    cur->green_state = 3;
    Value r = green_suspend_current(vm, cur);
    cur->green_wait_token = 0;
    return r;
}

static Value nf_wq_set_active(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_wq_set_active(queue, active)");
    int64_t qidv = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    if (qidv <= 0)
        return VAL_FALSE;
    Value av = vm.co->vs.slots[args_base + 1];
    bool active = false;
    if (v_is_bool(av))
        active = (av == VAL_TRUE);
    else if (v_is_int(av))
        active = v_int(av) != 0;
    GreenRt *rt = green_rt(vm);
    auto qit = rt->wait_queues.find((uint64_t)qidv);
    if (qit == rt->wait_queues.end())
        return VAL_FALSE;
    qit->second.active = active;
    return VAL_TRUE;
}

static Value nf_wq_wake(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_wq_wake(queue[, count[, value]])");
    int64_t qidv = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    if (qidv <= 0)
        return pyl_int(vm, 0);
    int64_t cnt = 1;
    if (nargs >= 2 && v_is_int(vm.co->vs.slots[args_base + 1]))
        cnt = v_int(vm.co->vs.slots[args_base + 1]);
    if (cnt < 0)
        cnt = 0;
    Value value = nargs >= 3 ? vm.co->vs.slots[args_base + 2] : VAL_NONE;
    Root<Value> rv(vm, value);
    GreenRt *rt = green_rt(vm);
    int n = green_wq_wake_impl(vm, rt, (uint64_t)qidv, (uint32_t)cnt, rv.get());
    return pyl_int(vm, (int64_t)n);
}

static Value nf_wq_wake_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_wq_wake_all(queue[, value])");
    int64_t qidv = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    if (qidv <= 0)
        return pyl_int(vm, 0);
    Value value = nargs >= 2 ? vm.co->vs.slots[args_base + 1] : VAL_NONE;
    Root<Value> rv(vm, value);
    GreenRt *rt = green_rt(vm);
    auto qit = rt->wait_queues.find((uint64_t)qidv);
    uint32_t all = qit != rt->wait_queues.end() ? (uint32_t)qit->second.waiters.size() : 0;
    int n = green_wq_wake_impl(vm, rt, (uint64_t)qidv, all, rv.get());
    return pyl_int(vm, (int64_t)n);
}

static Value nf_wq_waiting(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_wq_waiting(queue)");
    int64_t qidv = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    GreenRt *rt = green_rt(vm);
    auto qit = rt->wait_queues.find((uint64_t)qidv);
    return pyl_int(vm, qit == rt->wait_queues.end() ? 0 : (int64_t)qit->second.waiters.size());
}

static Value nf_wq_count(VM &vm, uint32_t, int, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    return pyl_int(vm, (int64_t)rt->wait_queues.size());
}

static Value nf_sched_timer_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_sched_timer_add(callback, delay[, interval[, args]])");
    Value cb = vm.co->vs.slots[args_base];
    if (!v_is_ptr(cb))
        pyl_error(vm, EXC_TYPE, "_sched_timer_add: callback must be callable");
    Value dv = vm.co->vs.slots[args_base + 1];
    double delay = v_is_double(dv) ? v_dbl(dv) : (v_is_int(dv) ? (double)v_int(dv) : -1.0);
    if (!(delay >= 0.0))
        pyl_error(vm, EXC_VALUE, "_sched_timer_add: delay must be >= 0");
    double interval = 0.0;
    if (nargs >= 3) {
        Value iv = vm.co->vs.slots[args_base + 2];
        interval = v_is_double(iv) ? v_dbl(iv) : (v_is_int(iv) ? (double)v_int(iv) : 0.0);
    }
    if (!(interval >= 0.0))
        interval = 0.0;
    Value av = nargs >= 4 ? vm.co->vs.slots[args_base + 3] : VAL_NONE;
    Root<Value> rcb(vm, cb);
    Root<Value> rav(vm, av);
    Root<List> rargs(vm, pyl_new_list(vm));
    Value cur_av = rav.get();
    if (v_is_ptr(cur_av) && v_ptr(cur_av)->tt == T_LIST) {
        Root<List> rsrc(vm, (List *)v_ptr(cur_av));
        // 拷参窗口：源表只读，gc_pin / list_push 扩容均不产生 GC 点。
        NoGCGuard ng(vm);
        List *src = rsrc.raw(ng);
        uint32_t n = src->size;
        for (uint32_t i = 0; i < n; ++i) {
            Root<Value> rx(vm, src->items[i]);
            list_push(vm, rargs.raw(ng), rx.get());
        }
    } else if (v_is_ptr(cur_av) && v_ptr(cur_av)->tt == T_TUPLE) {
        Root<Tuple> rsrc(vm, (Tuple *)v_ptr(cur_av));
        NoGCGuard ng(vm);
        Tuple *src = rsrc.raw(ng);
        uint32_t n = src->len;
        for (uint32_t i = 0; i < n; ++i) {
            Root<Value> rx(vm, src->items[i]);
            list_push(vm, rargs.raw(ng), rx.get());
        }
    } else if (cur_av != VAL_NONE) {
        Root<Value> rx(vm, cur_av);
        NoGCGuard ng(vm);
        list_push(vm, rargs.raw(ng), rx.get());
    }
    Root<List> rentry(vm, pyl_new_list(vm));
    {
        NoGCGuard ng(vm);
        list_push(vm, rentry.raw(ng), rcb.get());
        list_push(vm, rentry.raw(ng), rargs.value());
    }
    Value roots = green_timer_roots(vm, true);
    if (!(v_is_ptr(roots) && v_ptr(roots)->tt == T_LIST))
        pyl_error(vm, EXC_RUNTIME, "_sched_timer_add: fiber module root list unavailable");
    Root<List> rroots(vm, (List *)v_ptr(roots));
    GreenRt *rt = green_rt(vm);
    uint64_t delay_ns = green_secs_to_ns(delay);
    if (delay_ns == 0)
        delay_ns = 1;
    uint64_t interval_ns = green_secs_to_ns(interval);
    uint32_t root_idx = UINT32_MAX;
    {
        // 读长度与入表在同一 GC 自由窗口内：root_idx 必须是入表前的槽位。
        NoGCGuard ng(vm);
        List *rl = rroots.raw(ng);
        while (!rt->free_timer_roots.empty()) {
            uint32_t cand = rt->free_timer_roots.back();
            rt->free_timer_roots.pop_back();
            if (cand < rl->size) {
                root_idx = cand;
                rl->items[cand] = rentry.value();
                gc_barrier_chunk(vm, (GCObject *)rl, cand >> 6, rentry.value());
                break;
            }
        }
        if (root_idx == UINT32_MAX) {
            root_idx = rl->size;
            list_push(vm, rl, rentry.value());
        }
    }
    uint64_t id = rt->timers.add(delay_ns, interval_ns);
    GreenTimer gt;
    gt.id = id;
    gt.root_idx = root_idx;
    rt->timers_callbacks.push_back(gt);
    return pyl_int(vm, (int64_t)id);
}

static Value nf_sched_timer_cancel(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_sched_timer_cancel(id)");
    int64_t id = v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    if (id <= 0)
        return VAL_FALSE;
    GreenRt *rt = green_rt(vm);
    bool found = false;
    for (auto &gt : rt->timers_callbacks) {
        if (gt.id == (uint64_t)id) {
            found = true;
            break;
        }
    }
    if (!found)
        return VAL_FALSE;
    rt->timers.cancel((uint64_t)id);
    green_timer_erase(vm, rt, (uint64_t)id);
    return VAL_TRUE;
}

static Value nf_sched_wait_info(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_sched_wait_info(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_wait_info");
    GreenRt *rt = green_rt(vm);
    for (auto &w : rt->waits) {
        if (w.waiter != co)
            continue;
        Value vals[7] = {pyl_int(vm, (int64_t)(uint8_t)w.state.type),
                         pyl_int(vm, (int64_t)w.state.token),
                         pyl_int(vm, (int64_t)w.state.pending_count),
                         pyl_int(vm, (int64_t)w.state.completed_count),
                         pyl_int(vm, (int64_t)(uint8_t)w.state.result_kind),
                         pyl_int(vm, (int64_t)w.state.result_a),
                         pyl_int(vm, (int64_t)w.state.result_b)};
        return v_ptrv(pyl_new_tuple(vm, vals, 7));
    }
    Value vals[7] = {pyl_int(vm, 0), pyl_int(vm, 0), pyl_int(vm, 0), pyl_int(vm, 0),
                     pyl_int(vm, 0), pyl_int(vm, 0), pyl_int(vm, 0)};
    return v_ptrv(pyl_new_tuple(vm, vals, 7));
}

static Value nf_sched_state(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_sched_state(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_state");
    Value st = pyl_int(vm, co->green_state == 1 ? 1 : (co->green_state == 2 ? 2 : 0));
    Value val = co->green_state == 1 ? co->green_result
                                     : (co->green_state == 2 ? co->green_error : VAL_NONE);
    Value vals[2] = {st, val};
    return green_new_value_tuple(vm, vals, 2);
}

static Value nf_sched_stats(VM &vm, uint32_t, int, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    Value vals[4] = {pyl_int(vm, (int64_t)rt->ready.size()), pyl_int(vm, (int64_t)rt->waits.size()),
                     pyl_int(vm, (int64_t)rt->completed), pyl_int(vm, (int64_t)rt->failed)};
    return v_ptrv(pyl_new_tuple(vm, vals, 4));
}

static Value nf_sched_metrics(VM &vm, uint32_t, int, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    Value vals[12] = {
        pyl_int(vm, (int64_t)rt->ready.size()),          pyl_int(vm, (int64_t)rt->waits.size()),
        pyl_int(vm, (int64_t)rt->completed),             pyl_int(vm, (int64_t)rt->failed),
        pyl_int(vm, (int64_t)rt->ready_peak),            pyl_int(vm, (int64_t)rt->preempt_count),
        pyl_int(vm, (int64_t)rt->yield_count),           pyl_int(vm, (int64_t)rt->context_switches),
        pyl_int(vm, (int64_t)rt->timeout_count),         pyl_int(vm, (int64_t)rt->timers.size()),
        pyl_int(vm, (int64_t)rt->trace.size()),          pyl_int(vm, (int64_t)rt->deadlock_count)};
    return v_ptrv(pyl_new_tuple(vm, vals, 12));
}

static Value nf_sched_set_aging(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    int64_t iv = nargs >= 1 && v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 8;
    if (iv < 0)
        iv = 0;
    if (iv > 1000000)
        iv = 1000000;
    rt->aging_interval = (uint32_t)iv;
    return pyl_int(vm, iv);
}

static Value nf_sched_set_priority(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_sched_set_priority(fiber, priority)");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_set_priority");
    int64_t p = v_is_int(vm.co->vs.slots[args_base + 1]) ? v_int(vm.co->vs.slots[args_base + 1]) : 0;
    if (p < 0)
        p = 0;
    if (p > 255)
        p = 255;
    co->green_priority = (uint8_t)p;
    return pyl_int(vm, p);
}

static Value nf_sched_set_deadline(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_sched_set_deadline(fiber, seconds)");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_set_deadline");
    Value tv = vm.co->vs.slots[args_base + 1];
    double secs = v_is_double(tv) ? v_dbl(tv) : (v_is_int(tv) ? (double)v_int(tv) : 0.0);
    if (!(secs > 0.0)) {
        co->green_deadline_set = 0;
        co->green_deadline_ns = 0;
    } else {
        uint64_t ns = green_secs_to_ns(secs);
        co->green_deadline_ns = green_now_ns() + ns;
        co->green_deadline_set = 1;
    }
    return VAL_NONE;
}

static Value nf_sched_set_budget(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_sched_set_budget(fiber, ticks)");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_set_budget");
    int64_t ticks = v_is_int(vm.co->vs.slots[args_base + 1]) ? v_int(vm.co->vs.slots[args_base + 1]) : 0;
    if (ticks <= 0) {
        co->green_budget_on = 0;
        co->green_budget_left = 0;
    } else {
        co->green_budget_on = 1;
        co->green_budget_left = (uint32_t)ticks;
        co->green_expired = 0;
    }
    return VAL_NONE;
}

static Value nf_sched_cancel(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_sched_cancel(fiber[, reason])");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_cancel");
    const char *reason = nullptr;
    if (nargs >= 2) {
        Value rv = vm.co->vs.slots[args_base + 1];
        if (v_is_ptr(rv) && v_ptr(rv)->tt == T_STR)
            reason = ((Str *)v_ptr(rv))->data;
    }
    pyl_green_cancel_fiber(vm, co, reason);
    return VAL_TRUE;
}

static Value nf_sched_config(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    int64_t seed = nargs >= 1 && v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    int64_t deterministic =
        nargs >= 2 && v_is_int(vm.co->vs.slots[args_base + 1]) ? v_int(vm.co->vs.slots[args_base + 1]) : 0;
    int64_t trace =
        nargs >= 3 && v_is_int(vm.co->vs.slots[args_base + 2]) ? v_int(vm.co->vs.slots[args_base + 2]) : 0;
    if (seed >= 0)
        rt->rng_state = seed ? (uint64_t)seed : 1;
    rt->deterministic = deterministic ? 1 : 0;
    rt->trace_enabled = trace ? 1 : 0;
    return VAL_NONE;
}

static Value nf_sched_trace(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    int64_t limit = nargs >= 1 && v_is_int(vm.co->vs.slots[args_base]) ? v_int(vm.co->vs.slots[args_base]) : 0;
    size_t start = 0;
    if (limit > 0 && (size_t)limit < rt->trace.size())
        start = rt->trace.size() - (size_t)limit;
    List *la = pyl_new_list_tmp(vm);
    Root<List> rla(vm, la);
    for (size_t i = start; i < rt->trace.size(); ++i) {
        const GreenTraceEntry &e = rt->trace[i];
        Value vals[4] = {pyl_int(vm, (int64_t)e.seq), pyl_int(vm, (int64_t)e.fiber_id),
                         pyl_int(vm, (int64_t)e.event), pyl_int(vm, (int64_t)e.arg)};
        Value tv = v_ptrv(pyl_new_tuple(vm, vals, 4));
        Root<Value> rtv(vm, tv);
        NoGCGuard ng(vm);
        list_push(vm, rla.raw(ng), rtv.get());
    }
    return rla.value();
}

static Value nf_sched_trace_clear(VM &vm, uint32_t, int, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    rt->trace.clear();
    rt->trace_seq = 0;
    return VAL_NONE;
}

static Value nf_sched_wait_graph(VM &vm, uint32_t, int, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    std::string cycle;
    bool has_cycle = false;
    std::string graph = green_wait_graph_text(rt, &cycle, &has_cycle);
    Root<Value> rcstr(vm, cycle.empty() ? VAL_NONE : v_ptrv(pyl_str_c(vm, cycle.c_str())));
    Root<Value> rgstr(vm, graph.empty() ? VAL_NONE : v_ptrv(pyl_str_c(vm, graph.c_str())));
    Value vals[3] = {has_cycle ? VAL_TRUE : VAL_FALSE, rcstr.get(), rgstr.get()};
    return green_new_value_tuple(vm, vals, 3);
}

static Value nf_fiber_frames(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_fiber_frames(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_fiber_frames");
    List *la = pyl_new_list_tmp(vm);
    Root<List> rla(vm, la);
    for (Frame *c = frame_stack_base(co->fs)->next; c; c = c->next) {
        Proto *p = c->proto;
        if (!p)
            continue;
        uint32_t fault = 0;
        if (c->saved_pc && p->code && c->saved_pc > p->code)
            fault = (uint32_t)(c->saved_pc - p->code) - 1;
        uint32_t line = (p->lines && fault < p->ncode) ? p->lines[fault] : p->first_line;
        Value namev = p->qualname ? v_ptrv(p->qualname) : (p->name ? v_ptrv(p->name) : v_ptrv(pyl_str_c(vm, "<module>")));
        Root<Value> rname(vm, namev);
        Value vals[2] = {rname.get(), pyl_int(vm, (int64_t)line)};
        Value tv = green_new_value_tuple(vm, vals, 2);
        Root<Value> rtv(vm, tv);
        NoGCGuard ng(vm);
        list_push(vm, rla.raw(ng), rtv.get());
    }
    return rla.value();
}

static Value nf_sched_fiber_info(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_sched_fiber_info(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_sched_fiber_info");
    ensure_event_registered(vm, co);
    Value vals[8] = {pyl_int(vm, (int64_t)co->fiber_id),
                     pyl_int(vm, (int64_t)co->fiber_generation),
                     pyl_int(vm, (int64_t)co->green_state),
                     pyl_int(vm, (int64_t)co->green_priority),
                     pyl_int(vm, (int64_t)co->green_run_count),
                     pyl_int(vm, (int64_t)co->green_preempt_count),
                     pyl_int(vm, (int64_t)co->green_ready_since),
                     pyl_int(vm, (int64_t)co->green_wait_token)};
    return v_ptrv(pyl_new_tuple(vm, vals, 8));
}

static Value nf_sched_deadlock_info(VM &vm, uint32_t, int, Handle<Dict>) {
    GreenRt *rt = green_rt(vm);
    Value vals[2] = {pyl_int(vm, (int64_t)rt->deadlock_count),
                     rt->deadlock_info.empty() ? VAL_NONE : v_ptrv(pyl_str_c(vm, rt->deadlock_info.c_str()))};
    return green_new_value_tuple(vm, vals, 2);
}

} // namespace

int pyl_fiber_event_wait(VM &vm, intptr_t fd, uint32_t mask, double timeout_s, int *err) {
    return fiber_event_wait_impl(vm, fd, mask, timeout_s, err);
}

int pyl_fiber_external_wait(VM &vm, double timeout_s, int *err) {
    return fiber_external_wait_impl(vm, timeout_s, err);
}

void pyl_green_cancel_fiber(VM &vm, Coroutine *co, const char *reason) {
    if (!co || co == &vm.main_co || co->status == CO_DEAD)
        return;
    if (!co->green_mode) {
        co->green_cancelled = 1;
        return;
    }
    GreenRt *rt = green_rt(vm);
    for (size_t i = 0; i < rt->waits.size(); ++i) {
        GreenWait &w = rt->waits[i];
        if (w.waiter != co)
            continue;
        w.node.status = WaitStatus::CANCELLED;
        w.node.result_kind = WaitCompleteKind::CANCELLED;
        co->green_cancelled = 0;
        std::string msg = "fiber cancelled";
        if (reason) {
            msg += ": ";
            msg += reason;
        }
        Value err = pyl_make_exc(vm, EXC_RUNTIME, msg.c_str());
        Root<Value> rerr(vm, err);
        green_wake_waiter(vm, w, rerr.get(), 1, WaitCompleteKind::CANCELLED);
        green_drop_wait(vm, rt, i);
        green_trace(vm, rt, co, GT_CANCEL, 0);
        return;
    }
    co->green_cancelled = 1;
    co->green_due = 1;
    green_trace(vm, rt, co, GT_CANCEL, 0);
}

// ===========================================================================
// 事件运行时：VMEventDispatcher / ExternalEventQueue / FiberMailbox / WaitNode
// ===========================================================================
static int event_priority(FiberEventType t) {
    switch (t) {
    case FiberEventType::CANCEL:
    case FiberEventType::THROW:
    case FiberEventType::INTERRUPT:
        return 0;
    case FiberEventType::WAKE:
    case FiberEventType::TASK_COMPLETED:
    case FiberEventType::TASK_FAILED:
    case FiberEventType::TIMEOUT:
        return 1;
    case FiberEventType::CONFIG_CHANGED:
        return 2;
    case FiberEventType::USER_MESSAGE:
        return 3;
    }
    return 4;
}

static bool event_wake_waiting(VM &vm, Coroutine *co, FiberEvent &ev) {
    GreenRt *rt = green_rt(vm);
    for (size_t i = 0; i < rt->waits.size(); ++i) {
        GreenWait &w = rt->waits[i];
        if (w.waiter != co)
            continue;
        if (ev.wait_token != 0 && w.token != ev.wait_token)
            return false;
        uint8_t kind = 0;
        Value wake = VAL_NONE;
        switch (ev.type) {
        case FiberEventType::TASK_COMPLETED:
            wake = pyl_int(vm, (int64_t)ev.payload.a);
            break;
        case FiberEventType::TASK_FAILED:
            wake = pyl_make_exc(vm, EXC_RUNTIME, "fiber task failed");
            kind = 1;
            break;
        case FiberEventType::CANCEL:
            wake = pyl_make_exc(vm, EXC_RUNTIME, "fiber cancelled");
            kind = 1;
            break;
        case FiberEventType::THROW:
            wake = pyl_make_exc(vm, EXC_RUNTIME, "fiber event throw");
            kind = 1;
            break;
        case FiberEventType::TIMEOUT:
        case FiberEventType::WAKE:
            wake = (ev.type == FiberEventType::WAKE && w.mode == 9) ? pyl_int(vm, 1) : VAL_NONE;
            break;
        default:
            wake = pyl_int(vm, (int64_t)ev.payload.a);
            break;
        }
        w.node.status = WaitStatus::COMPLETED;
        w.node.result_kind = kind ? WaitCompleteKind::FAILED : WaitCompleteKind::COMPLETED;
        w.node.result_a = ev.payload.a;
        w.node.result_b = ev.payload.b;
        WaitCompleteKind wk = WaitCompleteKind::COMPLETED;
        if (ev.type == FiberEventType::TIMEOUT)
            wk = WaitCompleteKind::TIMEOUT;
        else if (ev.type == FiberEventType::CANCEL)
            wk = WaitCompleteKind::CANCELLED;
        else if (kind)
            wk = WaitCompleteKind::FAILED;
        green_wake_waiter(vm, w, wake, kind, wk);
        green_drop_wait(vm, rt, i);
        return true;
    }
    return false;
}

static void event_deliver_one(VM &vm, VMEventDispatcher &d, FiberEvent &ev) {
    auto it = d.registry.find(ev.target.id);
    if (it == d.registry.end() || it->second.generation != ev.target.generation ||
        !it->second.co || it->second.co->status == CO_DEAD) {
        ev.payload.clear();
        return;
    }
    Coroutine *co = it->second.co;
    RootScope scope(vm);
    co = scope.keep_nonmoving(co);
    if (ev.type == FiberEventType::CONFIG_CHANGED)
        d.config_version = ev.payload.a;
    if (co->green_state == 3) {
        if (ev.wait_token != 0 && ev.wait_token != co->green_wait_token) {
            ev.payload.clear(); // 迟到事件：token 不匹配，忽略
            return;
        }
        bool wakes_wait = (ev.wait_token != 0) ||
                          (ev.type != FiberEventType::USER_MESSAGE && ev.type != FiberEventType::CONFIG_CHANGED);
        if (wakes_wait && event_wake_waiting(vm, co, ev)) {
            ev.payload.clear();
            return;
        }
    }
    if ((uint8_t)ev.type < 32)
        co->pending_event_flags |= (1u << (uint8_t)ev.type);
    if (!co->event_mailbox)
        co->event_mailbox = new FiberMailbox();
    co->event_mailbox->capacity = vm.fiber_limits.max_mailbox ? vm.fiber_limits.max_mailbox : 256;
    if (co->event_mailbox->capacity == 0)
        co->event_mailbox->capacity = 1;
    if (ev.type == FiberEventType::TASK_COMPLETED || ev.type == FiberEventType::USER_MESSAGE)
        ev.vm_value = pyl_int(vm, (int64_t)ev.payload.a);
    else if (ev.type == FiberEventType::TASK_FAILED)
        ev.vm_value = pyl_make_exc(vm, EXC_RUNTIME, "fiber task failed");
    if (v_is_ptr(ev.vm_value))
        gc_barrier(vm, (GCObject *)co, ev.vm_value);
    // 所有权随移动移交 mailbox（容量满时由 push 的形参析构释放）；此后不得再触碰 ev。
    (void)co->event_mailbox->push(std::move(ev));
}

void pyl_event_register(VM &vm, Coroutine *co) {
    if (!co)
        return;
    if (!vm.event_disp) {
        vm.event_disp = new VMEventDispatcher();
        if (vm.fiber_limits.max_pending_events)
            vm.event_disp->queue->set_capacity(vm.fiber_limits.max_pending_events);
    }
    VMEventDispatcher &d = *vm.event_disp;
    if (co->fiber_id == 0) {
        co->fiber_id = d.next_fiber_id++;
        co->fiber_generation = d.next_generation++;
    }
    d.registry[co->fiber_id] = VMEventDispatcher::Entry{co->fiber_generation, co};
}

void pyl_event_unregister(VM &vm, Coroutine *co) {
    if (!co)
        return;
    if (vm.event_disp) {
        VMEventDispatcher &d = *vm.event_disp;
        auto it = d.registry.find(co->fiber_id);
        if (it != d.registry.end() && it->second.co == co)
            d.registry.erase(it);
    }
    if (co->event_mailbox) {
        // 接管所有权并先置空字段：~FiberMailbox 随容器析构清空事件（各 payload 由属主释放）。
        std::unique_ptr<FiberMailbox> mb(co->event_mailbox);
        co->event_mailbox = nullptr;
    }
    co->fiber_id = 0;
    co->fiber_generation = 0;
    co->green_wait_token = 0;
    co->pending_event_flags = 0;
}

void pyl_event_destroy(VM &vm) {
    if (vm.event_disp) {
        if (vm.event_disp->queue)
            vm.event_disp->queue->close();
        delete vm.event_disp;
        vm.event_disp = nullptr;
    }
}

bool pyl_event_has_pending(VM &vm) {
    return vm.event_disp && vm.event_disp->queue->size() != 0;
}

int pyl_event_dispatch(VM &vm) {
    if (!vm.event_disp)
        return 0;
    VMEventDispatcher &d = *vm.event_disp;
    if (d.dispatching)
        return 0;
    FiberEvent tmp;
    std::vector<FiberEvent> batch;
    while (d.queue->pop(tmp)) {
        tmp.sequence = ++d.sequence;
        batch.push_back(std::move(tmp)); // 所有权移交 batch
    }
    if (batch.empty())
        return 0;
    d.dispatching = true;
    std::stable_sort(batch.begin(), batch.end(), [](const FiberEvent &a, const FiberEvent &b) {
        return event_priority(a.type) < event_priority(b.type);
    });
    int n = 0;
    try {
        for (auto &ev : batch) {
            event_deliver_one(vm, d, ev);
            n++;
        }
    } catch (...) {
        // 未投递事件的 payload 随 batch 析构释放；已入 mailbox 的在移交时已清空属主字段。
        d.dispatching = false;
        throw;
    }
    d.dispatching = false;
    return n;
}

bool pyl_event_post_raw(VM &vm, uint64_t target_id, uint32_t target_gen, uint8_t type, uint64_t a,
                        uint64_t b, uint64_t wait_token) {
    if (!vm.event_disp)
        return false;
    FiberEvent ev;
    ev.type = (FiberEventType)type;
    ev.target.id = target_id;
    ev.target.generation = target_gen;
    ev.payload.a = a;
    ev.payload.b = b;
    ev.wait_token = wait_token;
    return vm.event_disp->queue->push(std::move(ev));
}

std::shared_ptr<ExternalEventQueue> pyl_event_queue_shared(VM &vm) {
    if (!vm.event_disp) {
        vm.event_disp = new VMEventDispatcher();
        if (vm.fiber_limits.max_pending_events)
            vm.event_disp->queue->set_capacity(vm.fiber_limits.max_pending_events);
    }
    return vm.event_disp->queue;
}

ExternalEventQueue *pyl_event_queue_handle(VM &vm) {
    return pyl_event_queue_shared(vm).get();
}

bool pyl_event_queue_post(ExternalEventQueue &queue, uint64_t target_id, uint32_t target_gen, uint8_t type,
                          uint64_t a, uint64_t b, uint64_t wait_token) {
    FiberEvent ev;
    ev.type = (FiberEventType)type;
    ev.target.id = target_id;
    ev.target.generation = target_gen;
    ev.payload.a = a;
    ev.payload.b = b;
    ev.wait_token = wait_token;
    return queue.push(std::move(ev));
}

static uint64_t arg_u64(VM &vm, uint32_t args_base, int nargs, int idx, uint64_t def = 0) {
    if (idx >= nargs)
        return def;
    Value v = vm.co->vs.slots[args_base + idx];
    if (v_is_int(v))
        return (uint64_t)v_int(v);
    if (v_is_double(v))
        return (uint64_t)v_dbl(v);
    return def;
}

static Value nf_event_handle(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_event_handle(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_event_handle");
    ensure_event_registered(vm, co);
    Value vals[2] = {pyl_int(vm, (int64_t)co->fiber_id), pyl_int(vm, (int64_t)co->fiber_generation)};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}

static Value nf_event_wait_token(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_event_wait_token(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_event_wait_token");
    return pyl_int(vm, (int64_t)co->green_wait_token);
}

static Value nf_event_post(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "_event_post(id, generation, type[, a[, b[, wait_token]]])");
    if (!vm.event_disp)
        vm.event_disp = new VMEventDispatcher();
    FiberEvent ev;
    ev.target.id = arg_u64(vm, args_base, nargs, 0);
    ev.target.generation = (uint32_t)arg_u64(vm, args_base, nargs, 1);
    uint64_t raw_type = arg_u64(vm, args_base, nargs, 2);
    if (raw_type > (uint64_t)FiberEventType::INTERRUPT)
        pyl_error(vm, EXC_VALUE, "_event_post: invalid event type");
    ev.type = (FiberEventType)raw_type;
    ev.payload.a = arg_u64(vm, args_base, nargs, 3);
    ev.payload.b = arg_u64(vm, args_base, nargs, 4);
    ev.wait_token = arg_u64(vm, args_base, nargs, 5);
    bool ok = vm.event_disp->queue->push(std::move(ev));
    return ok ? VAL_TRUE : VAL_FALSE;
}

static Value nf_event_dispatch(VM &vm, uint32_t, int, Handle<Dict>) {
    return pyl_int(vm, (int64_t)pyl_event_dispatch(vm));
}

static Value nf_event_pending(VM &vm, uint32_t, int, Handle<Dict>) {
    return pyl_event_has_pending(vm) ? VAL_TRUE : VAL_FALSE;
}

static Value nf_pending_flags(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_pending_flags(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_pending_flags");
    return pyl_int(vm, (int64_t)co->pending_event_flags);
}

static uint32_t *fiber_limit_field(VM &vm, const char *name) {
    FiberLimits &l = vm.fiber_limits;
    if (!strcmp(name, "max_fibers")) return &l.max_fibers;
    if (!strcmp(name, "max_ready")) return &l.max_ready;
    if (!strcmp(name, "max_mailbox")) return &l.max_mailbox;
    if (!strcmp(name, "max_pending_events")) return &l.max_pending_events;
    if (!strcmp(name, "max_value_stack")) return &l.max_value_stack;
    if (!strcmp(name, "max_frame_stack")) return &l.max_frame_stack;
    if (!strcmp(name, "max_c_stack")) return &l.max_c_stack;
    if (!strcmp(name, "max_group_concurrency")) return &l.max_group_concurrency;
    if (!strcmp(name, "max_native_queue")) return &l.max_native_queue;
    return nullptr;
}

static Value nf_set_limit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "_set_limit(name, value)");
    Value kv = vm.co->vs.slots[args_base];
    if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "_set_limit(name, value): name must be str");
    // Str 可搬：在取指针的同一 GC 自由窗口内取出名字；此后只有整型比较与限值写入（不产生 GC 点）。
    const char *name = ((Str *)v_ptr(kv))->data;
    Value vv = vm.co->vs.slots[args_base + 1];
    if (!v_is_int(vv))
        pyl_error(vm, EXC_TYPE, "_set_limit(name, value): value must be int");
    int64_t val = v_int(vv);
    if (val < 0 || val > (int64_t)UINT32_MAX)
        pyl_error(vm, EXC_VALUE, "_set_limit: value must be in [0, 4294967295]");
    uint32_t *f = fiber_limit_field(vm, name);
    if (!f)
        pyl_error(vm, EXC_VALUE, "unknown fiber limit: %s", name);
    *f = (uint32_t)val;
    if (!strcmp(name, "max_pending_events") && vm.event_disp)
        vm.event_disp->queue->set_capacity((size_t)val);
    if (!strcmp(name, "max_native_queue"))
        pyl_blocking_set_queue_limit(vm, (uint64_t)val);
    return VAL_NONE;
}

static Value nf_limits_all(VM &vm, uint32_t, int, Handle<Dict>) {
    FiberLimits &l = vm.fiber_limits;
    Value vals[9] = {pyl_int(vm, l.max_fibers), pyl_int(vm, l.max_ready), pyl_int(vm, l.max_mailbox),
                     pyl_int(vm, l.max_pending_events), pyl_int(vm, l.max_value_stack),
                     pyl_int(vm, l.max_frame_stack), pyl_int(vm, l.max_c_stack),
                     pyl_int(vm, l.max_group_concurrency), pyl_int(vm, l.max_native_queue)};
    return v_ptrv(pyl_new_tuple(vm, vals, 9));
}

static Value nf_mailbox_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "_mailbox_pop(fiber)");
    Coroutine *co = as_coro_arg(vm, args_base, "_mailbox_pop");
    if (!co->event_mailbox || co->event_mailbox->empty())
        return VAL_NONE;
    FiberEvent ev;
    if (!co->event_mailbox->pop(ev))
        return VAL_NONE;
    Value vmval = ev.vm_value;
    Root<Value> rv(vm, vmval);
    Value vals[6] = {pyl_int(vm, (int64_t)(uint8_t)ev.type), pyl_int(vm, (int64_t)ev.sequence),
                     pyl_int(vm, (int64_t)ev.wait_token), pyl_int(vm, (int64_t)ev.payload.a),
                     pyl_int(vm, (int64_t)ev.payload.b), rv.get()};
    ev.payload.clear();
    return green_new_value_tuple(vm, vals, 6);
}

void rt_fiber_green_destroy(VM &vm) {
    if (vm.green_rt) {
        delete (GreenRt *)vm.green_rt;
        vm.green_rt = nullptr;
    }
}

// 调度器表（ready / waits / wait_queues）以裸 Coroutine* 持有可恢复的协程，却不在任何 GC 边上：
// 只被调度器引用的 Fiber（低层 fiber._sched_add / 等待中的目标）会被回收，表内留下悬垂指针，
// gc_mark_roots 经此钩子把表内协程显式挂根。已死亡的协程在表内是暂态的（下一轮调度/等待完成
// 即被移除），一并挂根以保证表内指针恒可解引用。
void rt_fiber_green_mark_roots(VM &vm) {
    GreenRt *rt = (GreenRt *)vm.green_rt;
    if (!rt || !vm.gc.heap)
        return;
    auto mark = [&vm](Coroutine *co) {
        if (co)
            vm.gc.heap->mark_object((GCObject *)co);
    };
    for (Coroutine *co : rt->ready)
        mark(co);
    for (auto &w : rt->waits) {
        mark(w.waiter);
        for (Coroutine *co : w.targets)
            mark(co);
    }
    for (auto &kv : rt->wait_queues)
        for (Coroutine *co : kv.second.waiters)
            mark(co);
}

static Value nf_external_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    double timeout_s = -1.0;
    if (nargs >= 1) {
        Value tv = vm.co->vs.slots[args_base];
        if (tv != VAL_NONE) {
            if (v_is_double(tv))
                timeout_s = v_dbl(tv);
            else if (v_is_int(tv))
                timeout_s = (double)v_int(tv);
            else
                pyl_error(vm, EXC_TYPE, "_external_wait(timeout): number or None expected");
            if (timeout_s < 0.0 || timeout_s != timeout_s)
                pyl_error(vm, EXC_VALUE, "_external_wait(timeout): timeout must be >= 0");
        }
    }
    int err = 0;
    int rc = fiber_external_wait_impl(vm, timeout_s, &err);
    if (rc < 0) {
        if (vm.err_pending)
            throw PylThrown{};
        if (err == PYL_FIBER_WAIT_ERR_NOT_GREEN || err == PYL_FIBER_WAIT_ERR_CANNOT_SUSPEND)
            pyl_error(vm, EXC_RUNTIME, "_external_wait outside GreenThread");
        pyl_error(vm, EXC_RUNTIME, "_external_wait failed");
    }
    return pyl_int(vm, rc);
}

void rt_register_fiber(VM &vm) {
    Module *m = stdlib_new_module(vm, "fiber");
    stdlib_mod_fn(vm, m, "Fiber", nf_fiber);
    stdlib_mod_fn(vm, m, "create", nf_fiber);
    stdlib_mod_fn(vm, m, "resume", nf_resume);
    stdlib_mod_fn(vm, m, "yield_", nf_yield);
    stdlib_mod_fn(vm, m, "suspend", nf_yield);
    stdlib_mod_fn(vm, m, "current", nf_current);
    stdlib_mod_fn(vm, m, "alive", nf_alive);
    stdlib_mod_fn(vm, m, "_stackless", nf_stackless);
    stdlib_mod_fn(vm, m, "_enable_preempt", nf_enable_preempt);
    stdlib_mod_fn(vm, m, "local_set", nf_local_set);
    stdlib_mod_fn(vm, m, "local_get", nf_local_get);
    stdlib_mod_fn(vm, m, "local_delete", nf_local_delete);
    stdlib_mod_fn(vm, m, "local_clear", nf_local_clear);
    stdlib_mod_fn(vm, m, "defer", nf_defer);
    stdlib_mod_fn(vm, m, "vm_state", nf_vm_state);
    stdlib_mod_fn(vm, m, "_sched_add", nf_sched_add);
    stdlib_mod_fn(vm, m, "_sched_run", nf_sched_run);
    stdlib_mod_fn(vm, m, "_sched_wait", nf_sched_wait);
    stdlib_mod_fn(vm, m, "_sched_sleep", nf_sched_sleep);
    stdlib_mod_fn(vm, m, "_sched_state", nf_sched_state);
    stdlib_mod_fn(vm, m, "_sched_wait_info", nf_sched_wait_info);
    stdlib_mod_fn(vm, m, "_sched_stats", nf_sched_stats);
    stdlib_mod_fn(vm, m, "_sched_metrics", nf_sched_metrics);
    stdlib_mod_fn(vm, m, "_wq_new", nf_wq_new);
    stdlib_mod_fn(vm, m, "_wq_wait", nf_wq_wait);
    stdlib_mod_fn(vm, m, "_wq_wait_event", nf_wq_wait_event);
    stdlib_mod_fn(vm, m, "_wq_set_active", nf_wq_set_active);
    stdlib_mod_fn(vm, m, "_wq_wake", nf_wq_wake);
    stdlib_mod_fn(vm, m, "_wq_wake_all", nf_wq_wake_all);
    stdlib_mod_fn(vm, m, "_wq_waiting", nf_wq_waiting);
    stdlib_mod_fn(vm, m, "_wq_count", nf_wq_count);
    stdlib_mod_fn(vm, m, "_io_wait", nf_io_wait);
    stdlib_mod_fn(vm, m, "_external_wait", nf_external_wait);
    stdlib_mod_fn(vm, m, "_sched_timer_add", nf_sched_timer_add);
    stdlib_mod_fn(vm, m, "_sched_timer_cancel", nf_sched_timer_cancel);
    stdlib_mod_fn(vm, m, "_sched_set_aging", nf_sched_set_aging);
    stdlib_mod_fn(vm, m, "_sched_set_priority", nf_sched_set_priority);
    stdlib_mod_fn(vm, m, "_sched_set_deadline", nf_sched_set_deadline);
    stdlib_mod_fn(vm, m, "_sched_set_budget", nf_sched_set_budget);
    stdlib_mod_fn(vm, m, "_sched_cancel", nf_sched_cancel);
    stdlib_mod_fn(vm, m, "_sched_config", nf_sched_config);
    stdlib_mod_fn(vm, m, "_sched_trace", nf_sched_trace);
    stdlib_mod_fn(vm, m, "_sched_trace_clear", nf_sched_trace_clear);
    stdlib_mod_fn(vm, m, "_sched_deadlock_info", nf_sched_deadlock_info);
    stdlib_mod_fn(vm, m, "_sched_wait_graph", nf_sched_wait_graph);
    stdlib_mod_fn(vm, m, "_fiber_frames", nf_fiber_frames);
    stdlib_mod_fn(vm, m, "_sched_fiber_info", nf_sched_fiber_info);
    stdlib_mod_fn(vm, m, "_event_handle", nf_event_handle);
    stdlib_mod_fn(vm, m, "_event_wait_token", nf_event_wait_token);
    stdlib_mod_fn(vm, m, "_event_post", nf_event_post);
    stdlib_mod_fn(vm, m, "_event_dispatch", nf_event_dispatch);
    stdlib_mod_fn(vm, m, "_event_pending", nf_event_pending);
    stdlib_mod_fn(vm, m, "_pending_flags", nf_pending_flags);
    stdlib_mod_fn(vm, m, "_mailbox_pop", nf_mailbox_pop);
    stdlib_mod_fn(vm, m, "_set_limit", nf_set_limit);
    stdlib_mod_fn(vm, m, "_limits_all", nf_limits_all);
    // getattr(fiber, 'yield') 形式（Python 语法不能直接写 fiber.yield）
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "yield", nf_yield);
}

} // namespace pyl

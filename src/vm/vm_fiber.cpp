// vm_fiber.cpp — Fiber 栈式执行原语（阶段3a）
// 在 FiberContext 之上实现 FiberCore 的 resume/yield 状态转换与当前 Fiber 跟踪。

#include "vm_fiber.h"

#include <cstdlib>

namespace pyl {

static thread_local FiberCore *tls_current_fiber = nullptr;

static FiberContext *ensure_ctx(FiberCore *f) {
    if (!f->fiber_ctx) {
        try {
            f->fiber_ctx = new FiberContext();
        } catch (...) {
            return nullptr;
        }
    }
    return f->fiber_ctx;
}

FiberCore *fiber_current() { return tls_current_fiber; }

bool fiber_set_current_main(FiberCore *main) {
    if (!main)
        return false;
    FiberContext *mc = ensure_ctx(main);
    if (!mc || !mc->init_as_main())
        return false;
    main->kind = FK_MAIN;
    main->status = FB_RUNNING;
    tls_current_fiber = main;
    return true;
}

static void fiber_entry_trampoline(void *p) {
    FiberCore *f = (FiberCore *)p;
    if (!f || !f->host_entry)
        std::abort();
    tls_current_fiber = f;
    f->status = FB_RUNNING;
    f->thread_state.capture_current();
    f->host_entry(f);
    if (f->status == FB_RUNNING)
        f->status = FB_COMPLETED;
    // 从这里返回会进入 FiberContext trampoline：标记 finished 并自动切回 resume_ctx。
    // 在切回前更新当前 Fiber 指针（实际切换后父 context 会按键覆盖）。
    if (f->caller)
        tls_current_fiber = f->caller;
}

bool fiber_runtime_create(FiberCore *f, FiberKind kind, void (*entry)(FiberCore *),
                          size_t stack_reserve, size_t stack_commit) {
    if (!f || !entry)
        return false;
    vs_init(f->vs);
    fs_init(f->fs);
    f->roots = nullptr;
    f->roots_n = 0;
    f->roots_cap = 0;
    f->pc = nullptr;
    f->kind = kind;
    f->status = FB_NEW;
    f->caller = nullptr;
    f->sched_next = nullptr;
    f->entry = VAL_NONE;
    f->args = VAL_NONE;
    f->kw = VAL_NONE;
    f->yield_value = VAL_NONE;
    f->resume_arg = VAL_NONE;
    f->pending_exc = VAL_NONE;
    f->result = VAL_NONE;
    f->err_flag = 0;
    f->may_young = 0;
    f->asyncgen = (kind == FK_ASYNCGEN) ? 1 : 0;
    f->stackless = 0;
    f->closing = 0;
    f->ex = FiberExecState{};
    f->sched = FiberScheduling{};
    f->held_lock_count = 0;
    f->owner_token = pyl_thread_shared_new_owner_token();
    f->host_entry = entry;
    FiberContext *fc = ensure_ctx(f);
    return fc && fc->create(fiber_entry_trampoline, f, stack_reserve, stack_commit, true);
}

bool fiber_runtime_resume(FiberCore *target, Value arg) {
    FiberCore *cur = tls_current_fiber;
    if (!cur || !target || target == cur)
        return false;
    if (target->status != FB_NEW && target->status != FB_READY &&
        target->status != FB_SUSPENDED)
        return false;
    FiberContext *cc = ensure_ctx(cur);
    FiberContext *tc = ensure_ctx(target);
    if (!cc || !tc || !cc->valid() || !tc->valid())
        return false;
    target->caller = cur;
    target->resume_arg = arg;
    target->status = FB_RUNNING;
    tls_current_fiber = target;
    cc->switch_to(*tc);
    // 已切回 cur（target yield 或结束）；FiberContext::switch_to 已恢复 cur 线程状态。
    tls_current_fiber = cur;
    if (cur->status == FB_RUNNING)
        cur->status = FB_RUNNING;
    return true;
}

bool fiber_runtime_yield(Value value, Value *resumed) {
    FiberCore *f = tls_current_fiber;
    if (!f || !f->caller || f->kind == FK_MAIN)
        return false;
    if (f->no_switch_depth > 0 || f->held_lock_count > 0)
        return false;
    FiberCore *caller = f->caller;
    FiberContext *fc = ensure_ctx(f);
    FiberContext *cc = ensure_ctx(caller);
    if (!fc || !cc || !fc->valid() || !cc->valid())
        return false;
    f->yield_value = value;
    f->status = FB_SUSPENDED;
    tls_current_fiber = caller;
    fc->switch_to(*cc, true);
    // 被再次 resume 后从切换点继续。
    tls_current_fiber = f;
    f->status = FB_RUNNING;
    if (resumed)
        *resumed = f->resume_arg;
    return true;
}

void fiber_runtime_destroy(FiberCore *f) {
    if (!f)
        return;
    bool is_self = (tls_current_fiber == f);
    if (is_self)
        tls_current_fiber = nullptr;
    if (f->fiber_ctx) {
        bool is_main = f->fiber_ctx->is_main();
        f->fiber_ctx->destroy();
        if (!is_self || is_main)
            delete f->fiber_ctx;
        f->fiber_ctx = nullptr;
    }
    vs_free(f->vs);
    fs_free(f->fs);
    if (f->roots) {
        std::free(f->roots);
        f->roots = nullptr;
        f->roots_n = f->roots_cap = 0;
    }
    f->status = FB_DEAD;
}

} // namespace pyl

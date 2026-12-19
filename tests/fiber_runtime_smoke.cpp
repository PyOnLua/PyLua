// fiber_runtime_smoke.cpp — 阶段3a 最小冒烟：Fiber resume/yield、嵌套 C++ 调用栈挂起
#include "../src/vm/vm_fiber.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>

using namespace pyl;

static bool fail(const char *msg) {
    std::fprintf(stderr, "fiber_runtime_smoke FAIL: %s\n", msg);
    return false;
}

struct ChildState {
    Value first_arg = VAL_NONE;
    int stage = 0;
    bool ok = false;
};

static bool nested_yield(Value v, Value *out) {
    // C++ 调用栈中的多层函数都可挂起/恢复（sorted callback 场景的最小抽象）。
    Value resumed = VAL_NONE;
    if (!fiber_runtime_yield(v, &resumed))
        return false;
    *out = resumed;
    return true;
}

static void child_entry(FiberCore *f) {
    ChildState *st = (ChildState *)f->host_entry_arg;
    st->first_arg = f->resume_arg;
    Value got = VAL_NONE;
    if (!nested_yield((Value)100, &got))
        std::abort();
    if (got != (Value)200)
        std::abort();
    st->stage = 1;
    if (!nested_yield((Value)101, &got))
        std::abort();
    if (got != (Value)300)
        std::abort();
    st->stage = 2;
    st->ok = true;
    f->result = (Value)999;
}

int main() {
    FiberCore main_f;
    if (!fiber_set_current_main(&main_f))
        return fail("set current main") ? 1 : 1;
    if (fiber_current() != &main_f)
        return fail("current main") ? 1 : 1;

    ChildState st;
    FiberCore child;
    child.host_entry_arg = &st;
    if (!fiber_runtime_create(&child, FK_FIBER, &child_entry, 256 * 1024, 64 * 1024))
        return fail("create child") ? 1 : 1;
    child.host_entry_arg = &st;

    if (!fiber_runtime_resume(&child, (Value)10) || child.status != FB_SUSPENDED ||
        child.yield_value != (Value)100)
        return fail("first yield") ? 1 : 1;
    if (st.first_arg != (Value)10 || st.stage != 0)
        return fail("first arg / stage") ? 1 : 1;
    if (fiber_current() != &main_f)
        return fail("current after yield") ? 1 : 1;

    errno = 321;
    if (!fiber_runtime_resume(&child, (Value)200) || child.status != FB_SUSPENDED ||
        child.yield_value != (Value)101 || st.stage != 1)
        return fail("second yield") ? 1 : 1;
    if (errno != 321)
        return fail("main errno after yield") ? 1 : 1;

    if (!fiber_runtime_resume(&child, (Value)300) || child.status != FB_COMPLETED ||
        !st.ok || child.result != (Value)999 || st.stage != 2)
        return fail("finish") ? 1 : 1;
    if (fiber_current() != &main_f)
        return fail("current after finish") ? 1 : 1;
    // 已结束 Fiber 不得再次 resume。
    if (fiber_runtime_resume(&child, (Value)400))
        return fail("resume finished") ? 1 : 1;

    fiber_runtime_destroy(&child);
    std::printf("fiber_runtime_smoke PASS\n");
    return 0;
}

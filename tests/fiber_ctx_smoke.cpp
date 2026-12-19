// fiber_ctx_smoke.cpp — 阶段1 最小冒烟：FiberContext 切换与 FiberThreadState 隔离
#include "../src/vm/fiber_ctx.h"

#include <cerrno>
#include <cfenv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using pyl::FiberContext;

struct SmokeArgs {
    FiberContext *main = nullptr;
    FiberContext *self = nullptr;
    int step = 0;
    bool ok = false;
};

static bool fail(const char *msg) {
    std::fprintf(stderr, "fiber_ctx_smoke FAIL: %s\n", msg);
    return false;
}

static void fiber_main(void *p) {
    SmokeArgs *a = (SmokeArgs *)p;
    if (!a || !a->main || !a->self)
        std::abort();
    // 首次进入：初始线程状态应为 create 时创建者快照（errno=77 / LastError=0x1111）。
    if (errno != 77)
        std::abort();
#ifdef _WIN32
    if (GetLastError() != 0x1111u)
        std::abort();
#endif
    // 修改本 Fiber 的线程级状态与浮点舍入模式。
    errno = 99;
#ifdef _WIN32
    SetLastError(0x2222u);
#endif
    std::fesetround(FE_TOWARDZERO);
    a->step = 1;
    a->self->switch_to(*a->main);
    // 再次恢复：本 Fiber 的线程状态与浮点控制状态必须保留（未被主上下文污染）。
    if (errno != 99)
        std::abort();
#ifdef _WIN32
    if (GetLastError() != 0x2222u)
        std::abort();
#endif
    if (std::fegetround() != FE_TOWARDZERO)
        std::abort();
    a->step = 2;
    a->ok = true;
    // 返回：trampoline 自动切回 main。
}

int main() {
    FiberContext main_ctx;
    if (!main_ctx.init_as_main())
        return fail("init_as_main") ? 1 : 1;
    if (!main_ctx.valid() || !main_ctx.is_main())
        return fail("main flags") ? 1 : 1;
    if (main_ctx.stack_low() == 0 || main_ctx.stack_high() <= main_ctx.stack_low())
        return fail("main stack bounds") ? 1 : 1;

    // create 时的创建者状态快照。
    errno = 77;
#ifdef _WIN32
    SetLastError(0x1111u);
#endif
    std::fesetround(FE_TONEAREST);

    SmokeArgs args;
    args.main = &main_ctx;
    FiberContext fib;
    args.self = &fib;
    if (!fib.create(&fiber_main, &args, 256 * 1024, 64 * 1024, true))
        return fail("fiber create") ? 1 : 1;
    if (!fib.valid() || fib.is_main() || fib.finished())
        return fail("fiber flags") ? 1 : 1;

    // 主上下文切出前状态（与 Fiber 创建时不同）。
    errno = 42;
#ifdef _WIN32
    SetLastError(0xAAAAu);
#endif
    std::fesetround(FE_UPWARD);

    main_ctx.switch_to(fib);
    if (args.step != 1)
        return fail("fiber did not suspend at step 1") ? 1 : 1;
    // 切回主上下文：主上下文线程状态必须保持。
    if (errno != 42)
        return fail("main errno polluted") ? 1 : 1;
#ifdef _WIN32
    if (GetLastError() != 0xAAAAu)
        return fail("main LastError polluted") ? 1 : 1;
#endif
    if (std::fegetround() != FE_UPWARD)
        return fail("main fp rounding polluted") ? 1 : 1;

    // 再次恢复 Fiber：验证 Fiber 自己的线程状态保留并正常完成。
    main_ctx.switch_to(fib);
    if (args.step != 2 || !args.ok || !fib.finished())
        return fail("fiber resume/finish") ? 1 : 1;
    if (errno != 42)
        return fail("main errno after finish") ? 1 : 1;

    fib.destroy();
    std::fesetround(FE_TONEAREST);
    std::printf("fiber_ctx_smoke PASS\n");
    return 0;
}

// 保守扫描必须在任何系统头之前声明 _GNU_SOURCE（pthread_getattr_np）。
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

// GetCurrentThreadStackLimits 需要 Windows 8+ 头。
#if defined(_WIN32) && (!defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0602)
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif

#include "conservative.h"

#include <csetjmp>
#include <cstring>

#if defined(_WIN32)
#include <windows.h>
#if defined(_M_X64) || defined(__x86_64__)
#include <intrin.h>
#endif
#else
#include <pthread.h>
#include <unistd.h>
#endif

#include "gc.h"

namespace pyl::mm {

namespace {
thread_local StackRange tls_stack_range_override{};
} // namespace

void set_conservative_stack_range_override(StackRange range) noexcept { tls_stack_range_override = range; }

ConservativeStackRangeGuard::ConservativeStackRangeGuard(StackRange r) noexcept : prev(tls_stack_range_override) {
    tls_stack_range_override = r;
}
ConservativeStackRangeGuard::~ConservativeStackRangeGuard() noexcept { tls_stack_range_override = prev; }

StackRange current_thread_stack_range() noexcept {
    if (tls_stack_range_override.lo && tls_stack_range_override.hi)
        return tls_stack_range_override;
#if defined(_WIN32)
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return {reinterpret_cast<void *>(low), reinterpret_cast<void *>(high)};
#elif defined(__linux__)
    thread_local StackRange cached{};
    if (cached.lo)
        return cached;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) != 0)
        return {};
    void *addr = nullptr;
    size_t size = 0;
    const int rc = pthread_attr_getstack(&attr, &addr, &size);
    pthread_attr_destroy(&attr);
    if (rc != 0 || !addr || size == 0)
        return {};
    cached = {addr, static_cast<uint8_t *>(addr) + size};
    return cached;
#elif defined(__APPLE__)
    void *hi = pthread_get_stackaddr_np(pthread_self());
    const size_t size = pthread_get_stacksize_np(pthread_self());
    if (!hi || size == 0)
        return {};
    return {static_cast<uint8_t *>(hi) - size, hi};
#else
    return {};
#endif
}

// 在当前帧存活期间捕获寄存器并以其自身 SP 扫描 [sp, hi)：
// 本函数为 noinline 非叶（调用 conservative_pin_range），序言会把调用方的
// callee-saved 寄存器溢出到本帧；若拆成独立叶函数先后捕获，帧弹出后溢出区
// 低于后续捕获的 SP 会漏扫（CRITICAL 寄存器捕获 UAF）。因此寄存器捕获、SP
// 获取与栈扫描必须在同一帧内完成，且不做独立 memset 调用（避免额外破坏寄存器态）。
PYL_MM_NOINLINE void conservative_pin_registers_and_stack(Heap &heap, void *lo, void *hi) noexcept {
    uintptr_t regs[16] = {};
    uintptr_t sp = 0;

#if defined(_MSC_VER) && defined(_M_X64)
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    regs[0] = static_cast<uintptr_t>(ctx.Rax);
    regs[1] = static_cast<uintptr_t>(ctx.Rbx);
    regs[2] = static_cast<uintptr_t>(ctx.Rcx);
    regs[3] = static_cast<uintptr_t>(ctx.Rdx);
    regs[4] = static_cast<uintptr_t>(ctx.Rsi);
    regs[5] = static_cast<uintptr_t>(ctx.Rdi);
    regs[6] = static_cast<uintptr_t>(ctx.Rbp);
    regs[7] = static_cast<uintptr_t>(ctx.Rsp);
    regs[8] = static_cast<uintptr_t>(ctx.R8);
    regs[9] = static_cast<uintptr_t>(ctx.R9);
    regs[10] = static_cast<uintptr_t>(ctx.R10);
    regs[11] = static_cast<uintptr_t>(ctx.R11);
    regs[12] = static_cast<uintptr_t>(ctx.R12);
    regs[13] = static_cast<uintptr_t>(ctx.R13);
    regs[14] = static_cast<uintptr_t>(ctx.R14);
    regs[15] = static_cast<uintptr_t>(ctx.R15);
    sp = static_cast<uintptr_t>(ctx.Rsp);
#elif defined(_MSC_VER) && defined(_M_ARM64)
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    regs[0] = static_cast<uintptr_t>(ctx.X[0]);
    regs[1] = static_cast<uintptr_t>(ctx.X[1]);
    regs[2] = static_cast<uintptr_t>(ctx.X[2]);
    regs[3] = static_cast<uintptr_t>(ctx.X[3]);
    for (int i = 0; i < 10; i++)
        regs[4 + i] = static_cast<uintptr_t>(ctx.X[19 + i]);
    regs[14] = static_cast<uintptr_t>(ctx.Fp);
    regs[15] = static_cast<uintptr_t>(ctx.Lr);
    sp = static_cast<uintptr_t>(ctx.Sp);
#elif defined(_MSC_VER) && defined(_M_IX86)
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    regs[0] = static_cast<uintptr_t>(ctx.Eax);
    regs[1] = static_cast<uintptr_t>(ctx.Ebx);
    regs[2] = static_cast<uintptr_t>(ctx.Ecx);
    regs[3] = static_cast<uintptr_t>(ctx.Edx);
    regs[4] = static_cast<uintptr_t>(ctx.Esi);
    regs[5] = static_cast<uintptr_t>(ctx.Edi);
    regs[6] = static_cast<uintptr_t>(ctx.Ebp);
    regs[7] = static_cast<uintptr_t>(ctx.Esp);
    sp = static_cast<uintptr_t>(ctx.Esp);
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    // 只读取寄存器，不修改它们；out 指针用输入约束。SP 同帧读取。
    __asm__ __volatile__("movq %%rax, 0(%0)\n\t"
                         "movq %%rbx, 8(%0)\n\t"
                         "movq %%rcx, 16(%0)\n\t"
                         "movq %%rdx, 24(%0)\n\t"
                         "movq %%rsi, 32(%0)\n\t"
                         "movq %%rdi, 40(%0)\n\t"
                         "movq %%rbp, 48(%0)\n\t"
                         "movq %%rsp, 56(%0)\n\t"
                         "movq %%r8,  64(%0)\n\t"
                         "movq %%r9,  72(%0)\n\t"
                         "movq %%r10, 80(%0)\n\t"
                         "movq %%r11, 88(%0)\n\t"
                         "movq %%r12, 96(%0)\n\t"
                         "movq %%r13, 104(%0)\n\t"
                         "movq %%r14, 112(%0)\n\t"
                         "movq %%r15, 120(%0)\n\t"
                         :
                         : "r"(regs)
                         : "memory");
    __asm__ __volatile__("movq %%rsp, %0" : "=r"(sp));
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
    // 参数/返回值寄存器 x0-x3 + 被调用者保存寄存器 x19-x30；SP 同帧读取。
    __asm__ __volatile__("stp x0,  x1,  [%0, #0]\n\t"
                         "stp x2,  x3,  [%0, #16]\n\t"
                         "stp x19, x20, [%0, #32]\n\t"
                         "stp x21, x22, [%0, #48]\n\t"
                         "stp x23, x24, [%0, #64]\n\t"
                         "stp x25, x26, [%0, #80]\n\t"
                         "stp x27, x28, [%0, #96]\n\t"
                         "stp x29, x30, [%0, #112]\n\t"
                         :
                         : "r"(regs)
                         : "memory");
    __asm__ __volatile__("mov %0, sp" : "=r"(sp));
#else
    jmp_buf jb;
    (void)setjmp(jb);
    volatile uintptr_t sp_anchor = 0;
    sp = reinterpret_cast<uintptr_t>(const_cast<const uintptr_t *>(&sp_anchor));
#endif

    for (uintptr_t word : regs) {
        if (word != 0)
            (void)heap.try_pin_conservative(word);
    }

    const uintptr_t lo_i = reinterpret_cast<uintptr_t>(lo);
    const uintptr_t hi_i = reinterpret_cast<uintptr_t>(hi);
    if (sp < lo_i || sp >= hi_i)
        return;
    conservative_pin_range(heap, reinterpret_cast<void *>(sp), hi);
    // 阻止尾调用优化：本帧的序言溢出槽必须在扫描时仍存活。
    volatile uintptr_t keep = sp;
    (void)keep;
}

PYL_MM_NO_SANITIZE_ADDRESS
void conservative_pin_range(Heap &heap, void *lo, void *hi) noexcept {
    if (!lo || !hi || lo >= hi)
        return;

    auto cur = reinterpret_cast<uintptr_t>(lo);
    const auto end = reinterpret_cast<uintptr_t>(hi);
    const uintptr_t align = sizeof(uintptr_t);
    cur = (cur + align - 1u) & ~(align - 1u);

    for (; cur + align <= end; cur += align) {
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
        // no_sanitize_address 下避免调用 libc memcpy：ASan 拦截器会把对未知栈区的
        // 直接访问误报为 stack-buffer-overflow；逐字节 volatile 读取保持原语义。
        uintptr_t word = 0;
        const volatile unsigned char *p = reinterpret_cast<const volatile unsigned char *>(cur);
        for (size_t b = 0; b < sizeof(word); ++b)
            word |= static_cast<uintptr_t>(p[b]) << (8u * b);
#else
        uintptr_t word = 0;
        std::memcpy(&word, reinterpret_cast<const void *>(cur), sizeof(word));
#endif
        if (word != 0)
            (void)heap.try_pin_conservative(word);
    }
}

void conservative_pin_current_stack(Heap &heap) noexcept {
    const StackRange range = current_thread_stack_range();
    if (!range.lo || !range.hi)
        return;

    // 绝不从可能尚未提交的保护区低界起扫（Windows 栈底保护页会触发访问异常）；越界即放弃本轮。
    conservative_pin_registers_and_stack(heap, range.lo, range.hi);
}

} // namespace pyl::mm

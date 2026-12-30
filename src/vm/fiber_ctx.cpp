// fiber_ctx.cpp — 平台 FiberContext 实现（Win32 Fiber API / POSIX ucontext）
// 无 Boost / 无第三方上下文库；FiberThreadState 在每次切换保存/恢复。

#include "fiber_ctx.h"
#include "../mm/conservative.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#include <ucontext.h>
#if defined(__linux__)
#include <pthread.h>
#endif
#endif

#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
#define PYL_FIBER_X86_FPU 1
#else
#define PYL_FIBER_X86_FPU 0
#endif

#if (defined(__aarch64__) || defined(_M_ARM64)) && !defined(_MSC_VER)
#define PYL_FIBER_ARM64_FPU 1
#else
#define PYL_FIBER_ARM64_FPU 0
#endif

#if defined(__SANITIZE_ADDRESS__)
#define PYL_FIBER_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define PYL_FIBER_ASAN 1
#endif
#endif
#ifndef PYL_FIBER_ASAN
#define PYL_FIBER_ASAN 0
#endif

#if PYL_FIBER_ASAN
extern "C" void __sanitizer_start_switch_fiber(void **fake_stack_save, const void *bottom,
                                                size_t size);
extern "C" void __sanitizer_finish_switch_fiber(void *fake_stack_save, const void **old_bottom,
                                                 size_t *old_size);
#endif

namespace pyl {

// ---------------------------------------------------------------------------
// FiberThreadState（跨平台 ABI SIMD/FPU 状态隔离）：
//   * Win64：CreateFiberEx / ConvertThreadToFiberEx 带 FIBER_FLAG_FLOAT_SWITCH 时，
//     SwitchToFiber 自动保存/恢复 XMM6-15 非易失寄存器、MXCSR 与 x87 状态；此处额外
//     显式保存/恢复 MXCSR/x87_cw 以覆盖非 FLOAT_SWITCH 或首次启动路径。
//   * POSIX (x86-64 / AArch64)：swapcontext 按平台 ABI 保存/恢复被调用者保存的 SIMD/FP
//     寄存器（x86-64 XMM / AArch64 v8-v15 低 64 位）与 FP 控制字；此处额外显式保存/恢复
//     AArch64 的 FPCR/FPSR，确保舍入模式与异常标志在 Fiber 间严格隔离。
// ---------------------------------------------------------------------------
void FiberThreadState::capture_current() {
    saved_errno = errno;
#ifdef _WIN32
    saved_last_error = (uint32_t)GetLastError();
#endif
#if PYL_FIBER_X86_FPU
    uint32_t mx = 0;
    uint16_t cw = 0;
    __asm__ __volatile__("stmxcsr %0" : "=m"(mx));
    __asm__ __volatile__("fnstcw %0" : "=m"(cw));
    mxcsr = mx;
    x87_cw = cw;
    has_fp = 1;
#elif PYL_FIBER_ARM64_FPU
    uint64_t cr = 0;
    uint64_t sr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(cr));
    __asm__ __volatile__("mrs %0, fpsr" : "=r"(sr));
    fpcr = cr;
    fpsr = sr;
    has_fp = 1;
#else
    has_fp = 0;
#endif
}

void FiberThreadState::restore_current() const {
    errno = saved_errno;
#ifdef _WIN32
    SetLastError((DWORD)saved_last_error);
#endif
#if PYL_FIBER_X86_FPU
    if (has_fp) {
        uint32_t mx = mxcsr;
        uint16_t cw = x87_cw;
        __asm__ __volatile__("ldmxcsr %0" : : "m"(mx));
        __asm__ __volatile__("fldcw %0" : : "m"(cw));
    }
#elif PYL_FIBER_ARM64_FPU
    if (has_fp) {
        uint64_t cr = fpcr;
        uint64_t sr = fpsr;
        __asm__ __volatile__("msr fpcr, %0" : : "r"(cr));
        __asm__ __volatile__("msr fpsr, %0" : : "r"(sr));
    }
#endif
}

// ---------------------------------------------------------------------------
// 平台实现
// ---------------------------------------------------------------------------
static constexpr size_t DEFAULT_STACK_RESERVE = 1024 * 1024;
static constexpr size_t DEFAULT_STACK_COMMIT = 64 * 1024;

struct FiberContextImpl {
    bool is_main = false;
    bool valid = false;
    bool started = false;
    bool finished = false;
    bool converted_main = false;
    FiberContext *self = nullptr;
    FiberContext *resume_ctx = nullptr; // 兼容字段（保留初始化）；实际完成返回目标见 waiter
    FiberContext *waiter = nullptr;     // 当前等待本上下文 yield/结束的调用方上下文
    FiberContext::Entry entry = nullptr;
    void *arg = nullptr;
    FiberThreadState thread_state;
    uintptr_t stack_low = 0;
    uintptr_t stack_high = 0;
    size_t stack_reserve = 0;
    size_t stack_commit = 0;
#if PYL_FIBER_ASAN
    void *asan_fake_stack = nullptr;
#endif

#ifdef _WIN32
    void *handle = nullptr;
#else
    ucontext_t uc;
    // 栈映射属主（RAII）：mmap（最低页 guard）或 malloc 回退；析构按来源释放。
    void *stack_mem = nullptr;
    size_t stack_map_size = 0;
    bool stack_mmap = false;
#endif
    void finish_and_switch();

    FiberContextImpl() = default;
    ~FiberContextImpl() {
#ifndef _WIN32
        release_stack();
#endif
    }
    FiberContextImpl(const FiberContextImpl &) = delete;
    FiberContextImpl &operator=(const FiberContextImpl &) = delete;
#ifndef _WIN32
    void release_stack() noexcept {
        if (!stack_mem)
            return;
        if (stack_mmap)
            munmap(stack_mem, stack_map_size);
        else
            std::free(stack_mem);
        stack_mem = nullptr;
        stack_map_size = 0;
        stack_mmap = false;
    }
#endif
};

static thread_local FiberContextImpl *tls_running = nullptr;
#ifdef _WIN32
static thread_local uint32_t tls_main_fiber_refs = 0;
static thread_local bool tls_thread_converted_by_us = false;
#endif

static inline bool align_up_checked(size_t v, size_t a, size_t *out) {
    if (a == 0 || v > SIZE_MAX - (a - 1))
        return false;
    *out = (v + a - 1) / a * a;
    return true;
}

static void raw_switch_to(FiberContextImpl &from, FiberContextImpl &to, bool exiting = false) {
    if (!to.valid)
        std::abort();
#if PYL_FIBER_ASAN
    __sanitizer_start_switch_fiber(exiting ? nullptr : &from.asan_fake_stack, (const void *)to.stack_low,
                                   to.stack_high > to.stack_low ? to.stack_high - to.stack_low : 0);
#else
    (void)exiting;
#endif
    tls_running = &to;
#ifdef _WIN32
    if (!to.handle)
        std::abort();
    SwitchToFiber(to.handle);
#else
    swapcontext(&from.uc, &to.uc);
#endif
    tls_running = &from;
#if PYL_FIBER_ASAN
    const void *old_bottom = nullptr;
    size_t old_size = 0;
    __sanitizer_finish_switch_fiber(from.asan_fake_stack, &old_bottom, &old_size);
    (void)old_bottom;
    (void)old_size;
#endif
}

static inline void sync_conservative_stack_override(const FiberContextImpl &ctx) noexcept {
    if (!ctx.is_main && ctx.stack_low < ctx.stack_high)
        pyl::mm::set_conservative_stack_range_override({(void *)ctx.stack_low, (void *)ctx.stack_high});
    else
        pyl::mm::set_conservative_stack_range_override({nullptr, nullptr});
}

#ifdef _WIN32
#ifndef FIBER_FLAG_FLOAT_SWITCH
#define FIBER_FLAG_FLOAT_SWITCH 0x01
#endif

static void capture_stack_bounds(FiberContextImpl &impl) {
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    if (lo && hi && hi > lo) {
        impl.stack_low = (uintptr_t)lo;
        impl.stack_high = (uintptr_t)hi;
    }
}

static void WINAPI win_fiber_entry(void *param) {
    // Win32 Fiber 入口为 C 回调（void*）：此处一次性取回 pimpl 的非拥有观察指针。
    FiberContextImpl *impl = (FiberContextImpl *)param;
    if (!impl || !impl->self || !impl->entry)
        std::abort();
    impl->thread_state.restore_current();
    capture_stack_bounds(*impl);
    sync_conservative_stack_override(*impl);
#if PYL_FIBER_ASAN
    {
        const void *old_bottom = nullptr;
        size_t old_size = 0;
        __sanitizer_finish_switch_fiber(nullptr, &old_bottom, &old_size);
        (void)old_bottom;
        (void)old_size;
    }
#endif
    try {
        impl->entry(impl->arg);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "fiber entry escaped std::exception: %s\n", e.what());
        std::abort();
    } catch (...) {
        // 低层上下文边界不允许异常跨 Fiber 逃逸；上层 Fiber trampoline 负责转状态。
        std::fprintf(stderr, "fiber entry escaped unknown exception\n");
        std::abort();
    }
    impl->finish_and_switch();
    std::abort();
}
#else
static thread_local FiberContextImpl *g_posix_start = nullptr;

static void capture_stack_bounds(FiberContextImpl &impl) {
#if defined(__linux__)
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void *base = nullptr;
        size_t sz = 0;
        if (pthread_attr_getstack(&attr, &base, &sz) == 0 && base && sz) {
            impl.stack_low = (uintptr_t)base;
            impl.stack_high = (uintptr_t)base + sz;
        }
        pthread_attr_destroy(&attr);
    }
#elif defined(__APPLE__)
    void *hi = pthread_get_stackaddr_np(pthread_self());
    size_t sz = pthread_get_stacksize_np(pthread_self());
    if (hi && sz) {
        impl.stack_high = (uintptr_t)hi;
        impl.stack_low = impl.stack_high - sz;
    }
#endif
}

static void posix_fiber_entry() {
    FiberContextImpl *impl = g_posix_start;
    g_posix_start = nullptr;
    if (!impl || !impl->self || !impl->entry)
        std::abort();
#if PYL_FIBER_ASAN
    {
        const void *old_bottom = nullptr;
        size_t old_size = 0;
        __sanitizer_finish_switch_fiber(nullptr, &old_bottom, &old_size);
        (void)old_bottom;
        (void)old_size;
    }
#endif
    impl->thread_state.restore_current();
    sync_conservative_stack_override(*impl);
    try {
        impl->entry(impl->arg);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "fiber entry escaped std::exception: %s\n", e.what());
        std::abort();
    } catch (...) {
        std::fprintf(stderr, "fiber entry escaped unknown exception\n");
        std::abort();
    }
    impl->finish_and_switch();
    std::abort();
}
#endif

void FiberContextImpl::finish_and_switch() {
    finished = true;
    // 返回给当前等待本上下文结束的调用方上下文（而非最近一次 yield 的目标）。
    FiberContext *rc = waiter;
    if (!rc || !rc->impl_ || !rc->impl_->valid)
        std::abort();
    sync_conservative_stack_override(*rc->impl_);
    raw_switch_to(*this, *rc->impl_, true);
}

// ---------------------------------------------------------------------------
// FiberContext
// ---------------------------------------------------------------------------
FiberContext::FiberContext() = default;
FiberContext::~FiberContext() { destroy(); }

bool FiberContext::init_as_main() {
    if (impl_ && impl_->valid)
        return true;
    // pimpl 先由 unique_ptr 持有：任一失败出口确定性回收，全部成功后才移交 impl_。
    std::unique_ptr<FiberContextImpl> impl(new (std::nothrow) FiberContextImpl());
    if (!impl)
        return false;
    impl->is_main = true;
    impl->valid = true;
    impl->self = this;
    impl->thread_state.capture_current();
#ifdef _WIN32
    if (IsThreadAFiber()) {
        impl->handle = GetCurrentFiber();
        impl->converted_main = false;
    } else {
        void *h = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        if (!h)
            return false;
        impl->handle = h;
        impl->converted_main = true;
        tls_thread_converted_by_us = true;
    }
    tls_main_fiber_refs++;
    capture_stack_bounds(*impl);
#else
    if (getcontext(&impl->uc) != 0)
        return false;
    capture_stack_bounds(*impl);
#endif
    impl_ = std::move(impl);
    tls_running = impl_.get();
    return true;
}

bool FiberContext::create(Entry fn, void *arg, size_t stack_reserve, size_t stack_commit,
                          bool float_switch) {
    if (!fn)
        return false;
    if (impl_ && impl_->valid)
        return false;
    if (stack_reserve == 0)
        stack_reserve = DEFAULT_STACK_RESERVE;
    if (stack_commit == 0)
        stack_commit = DEFAULT_STACK_COMMIT;
    if (stack_commit > stack_reserve)
        stack_commit = stack_reserve;
#ifdef _WIN32
    // Windows 栈大小由系统按页粒度调整；commit 必须 <= reserve 且 > 0。
    if (stack_commit < 4096)
        stack_commit = 4096;
    if (stack_reserve < stack_commit)
        stack_reserve = stack_commit;
#else
    if (!align_up_checked(stack_reserve, 4096, &stack_reserve) ||
        !align_up_checked(stack_commit, 4096, &stack_commit))
        return false;
    if (stack_commit > stack_reserve)
        stack_commit = stack_reserve;
#endif
    std::unique_ptr<FiberContextImpl> impl(new (std::nothrow) FiberContextImpl());
    if (!impl)
        return false;
    impl->self = this;
    impl->entry = fn;
    impl->arg = arg;
    impl->stack_reserve = stack_reserve;
    impl->stack_commit = stack_commit;
    impl->thread_state = FiberThreadState::capture();
#ifdef _WIN32
    DWORD flags = float_switch ? FIBER_FLAG_FLOAT_SWITCH : 0;
    // CreateFiberEx 的参数是 C 回调入口的 void*：传 pimpl 地址；下方移交 impl_ 后该地址保持有效。
    void *h = CreateFiberEx(stack_commit, stack_reserve, flags, win_fiber_entry, impl.get());
    if (!h)
        return false;
    impl->handle = h;
    impl->valid = true;
#else
    long ps = sysconf(_SC_PAGESIZE);
    size_t page = ps > 0 ? (size_t)ps : 4096u;
    if (!align_up_checked(stack_reserve, page, &stack_reserve) || stack_reserve > SIZE_MAX - page)
        return false;
    size_t map_size = stack_reserve + page; // 低地址一页 guard
    void *mem = mmap(nullptr, map_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem == MAP_FAILED) {
        void *heap = std::malloc(map_size);
        if (!heap)
            return false;
        std::memset(heap, 0, map_size);
        impl->stack_mem = heap;
        impl->stack_map_size = map_size;
        impl->stack_mmap = false;
        impl->stack_low = (uintptr_t)heap;
        impl->stack_high = (uintptr_t)heap + map_size;
    } else {
        // 最低一页 PROT_NONE 作为 guard page；实际栈从 page 起始。
        if (mprotect(mem, page, PROT_NONE) != 0) {
            munmap(mem, map_size);
            return false;
        }
        impl->stack_mem = mem;
        impl->stack_map_size = map_size;
        impl->stack_mmap = true;
        impl->stack_low = (uintptr_t)mem + page;
        impl->stack_high = (uintptr_t)mem + map_size;
    }
    impl->stack_reserve = stack_reserve;
    if (getcontext(&impl->uc) != 0)
        return false; // 栈映射由 ~FiberContextImpl 释放
    impl->uc.uc_stack.ss_sp = (void *)impl->stack_low;
    impl->uc.uc_stack.ss_size = (size_t)(impl->stack_high - impl->stack_low);
    impl->uc.uc_link = nullptr;
    makecontext(&impl->uc, posix_fiber_entry, 0);
    impl->valid = true;
#endif
    impl_ = std::move(impl);
    return true;
}

void FiberContext::switch_to(FiberContext &target, bool is_yield) {
    if (!impl_ || !impl_->valid || !target.impl_ || !target.impl_->valid)
        return;
    FiberContextImpl &dst = *target.impl_;
    if (dst.finished)
        return;
    if (tls_running != impl_.get()) {
        if (impl_->is_main && (tls_running == nullptr || tls_running->is_main))
            tls_running = impl_.get();
        else
            return; // 只能从当前运行上下文切出
    }
    impl_->thread_state.capture_current();
    if (!dst.started) {
        dst.started = true;
#ifndef _WIN32
        g_posix_start = &dst;
#endif
    }
    // 仅在 resume 侧登记与消费 waiter；yield 切回时不得在醒来后解引用 dst（原调用方可能已销毁）。
    if (!is_yield && !dst.waiter)
        dst.waiter = this;
    sync_conservative_stack_override(dst);
    raw_switch_to(*impl_, dst);
    if (!is_yield && dst.waiter == this)
        dst.waiter = nullptr;
    // 恢复本上下文 OS Thread 状态并刷新栈界（POSIX 仅主线程栈需要刷新，非主 Fiber 保持 mmap 栈界）。
    impl_->thread_state.restore_current();
#ifdef _WIN32
    capture_stack_bounds(*impl_);
#else
    if (impl_->is_main)
        capture_stack_bounds(*impl_);
#endif
    sync_conservative_stack_override(*impl_);
}

void FiberContext::destroy() {
    if (!impl_)
        return;
    if (tls_running == impl_.get()) {
        if (!impl_->is_main) {
            // 禁止销毁当前正在运行的非主 Fiber 上下文；保守跳过释放。
            (void)impl_.release();
            return;
        }
        tls_running = nullptr;
    }
    // 先把属主转移到局部：下方任何出口都不再留裸指针，pimpl 由 ~unique_ptr 释放。
    std::unique_ptr<FiberContextImpl> impl = std::move(impl_);
    if (!impl->valid)
        return;
    impl->valid = false;
#ifdef _WIN32
    if (impl->handle) {
        if (impl->is_main) {
            if (tls_main_fiber_refs > 0)
                tls_main_fiber_refs--;
            if (tls_main_fiber_refs == 0 && tls_thread_converted_by_us) {
                ConvertFiberToThread();
                tls_thread_converted_by_us = false;
            }
        } else {
            DeleteFiber(impl->handle);
        }
        impl->handle = nullptr;
    }
#endif
    // POSIX：非 main 上下文的栈映射在 ~FiberContextImpl 中释放（main 无映射，幂等）。
}

bool FiberContext::valid() const { return impl_ && impl_->valid; }
bool FiberContext::is_main() const { return impl_ && impl_->is_main; }
bool FiberContext::finished() const { return impl_ && impl_->finished; }
uintptr_t FiberContext::stack_low() const { return impl_ ? impl_->stack_low : 0; }
uintptr_t FiberContext::stack_high() const { return impl_ ? impl_->stack_high : 0; }
size_t FiberContext::stack_size() const {
    if (!impl_ || impl_->stack_high <= impl_->stack_low)
        return 0;
    return (size_t)(impl_->stack_high - impl_->stack_low);
}

} // namespace pyl

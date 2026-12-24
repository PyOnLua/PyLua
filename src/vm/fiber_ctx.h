#pragma once
// fiber_ctx.h — 平台 Fiber 上下文与 OS Thread 状态虚拟化（阶段1）
//
// 设计约束（无 Boost / 无第三方上下文库）：
//   * Windows 使用 Win32 Fiber API；主线程经 ConvertThreadToFiberEx 转换。
//   * POSIX 使用 ucontext（Linux/glibc 后端）或后续独立汇编后端。
//   * C 栈由平台上下文管理；Windows 不重复分配 c_stack。
//   * 切换时保存/恢复 OS Thread 局部状态（errno / GetLastError / 浮点控制状态），
//     避免多个 Fiber 共用 OS Thread 时互相污染。
//   * Fiber 对象本身必须非移动；FiberContext 以稳定对象持有。

#include <cstddef>
#include <cstdint>
#include <memory>

namespace pyl {

// OS Thread 状态快照：属于 OS Thread，但 Stackful Fiber 切换时需按 Fiber 保存/恢复。
// 注意：C++ thread_local 不在虚拟化范围内（仍是 OS Thread 共享）；FiberLocal 由 VM 管理。
struct FiberThreadState {
    int saved_errno = 0;
#ifdef _WIN32
    uint32_t saved_last_error = 0;
#endif
    uint32_t mxcsr = 0;
    uint16_t x87_cw = 0;
    uint64_t fpcr = 0;
    uint64_t fpsr = 0;
    uint8_t has_fp = 0;

    // 捕获/恢复当前 OS Thread 状态。
    void capture_current();
    void restore_current() const;

    static FiberThreadState capture() {
        FiberThreadState s;
        s.capture_current();
        return s;
    }
};

struct FiberContextImpl;

class FiberContext {
public:
    using Entry = void (*)(void *);

    // 构造/析构均在 fiber_ctx.cpp 外联定义（pimpl 惯用法）：类内 defaulted 的构造需为成员析构
    // 生成 EH 清理，会在 pimpl 不完整的 TU 里实例化 ~unique_ptr<FiberContextImpl>。
    FiberContext();
    ~FiberContext();
    FiberContext(const FiberContext &) = delete;
    FiberContext &operator=(const FiberContext &) = delete;

    // 将当前 OS Thread 初始化为 Fiber 上下文（主上下文）。可在已为 Fiber 的线程上
    // 通过已有 Fiber 句柄接管；成功返回 true。
    bool init_as_main();

    // 创建新 Fiber；首次 switch_to 才运行 entry(arg)；栈 reserve/commit 分离。
    // stack_reserve/stack_commit 为 0 时使用默认值；commit 超过 reserve 自动钳制。
    bool create(Entry fn, void *arg, size_t stack_reserve = 0, size_t stack_commit = 0,
                bool float_switch = true);

    // 从当前上下文切到 target。目标首次切入时由 trampoline 恢复其线程状态并调用 entry。
    // 当其他上下文切回本上下文时本调用返回，并恢复本上下文的 FiberThreadState。
    void switch_to(FiberContext &target, bool is_yield = false);

    // 释放上下文/栈。禁止对当前正在运行的上下文调用；必须在非当前上下文销毁。
    void destroy();

    bool valid() const;
    bool is_main() const;
    bool finished() const;
    uintptr_t stack_low() const;
    uintptr_t stack_high() const;
    size_t stack_size() const;

private:
    // pimpl 属主（RAII）：~FiberContext() 确定性释放；平台句柄/栈映射在释放 pimpl 前由 destroy() 回收。
    std::unique_ptr<FiberContextImpl> impl_;
    friend struct FiberContextImpl;
};

} // namespace pyl

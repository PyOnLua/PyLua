// pyl::mm —— Ctrl+C / SIGINT 中断源
// ============================================================================
// 本文件彻底取消“信号处理器里非局部跳转”的旧做法：
//
//   · 信号处理器只做一件事：把原子 interrupted 置 true。
//     零分配、零锁、零 VM 调用、零非局部跳转。
//   · 解释器安全点（gc_check / gc_safepoint / pyl_gc_poll）进入 GC 入口时由
//     Heap::collect_minor/start_major 调 InterruptSource::take() 取走标志；
//     随后走常规错误路径：
//       raise_keyboard_interrupt() -> ErrorState.set_pending()
//       -> throw PylThrown{} -> C++ 栈展开 -> 脚本 except KeyboardInterrupt
//
// Windows 控制台回调运行在独立线程，因此使用进程级原子标志；
// 任何线程的安全点都可以取走它。
// ============================================================================
#pragma once

#include <atomic>
#include <cstdint>

namespace pyl::mm {

// 中断代际的唯一存储：定义在头文件内联变量，供 Heap::peek_interrupt 内联读取
// （解释器回边/safepoint 快路径每轮都查；跨 TU 函数调用是纯开销）。
inline std::atomic<uint32_t> g_interrupt_epoch{0};

class InterruptSource {
  public:
    // 进程级安装/卸载（幂等）。安装后 Ctrl+C 不再直接终止进程。
    static void install() noexcept;
    static void uninstall() noexcept;

    // 供信号处理器/控制台回调调用：只置位，不做其他事情。
    static void request() noexcept;

    // 取走并清除标志（安全点使用）。
    [[nodiscard]] static bool take() noexcept;

    // 只查询不清除。
    [[nodiscard]] static bool peek() noexcept;

    // 单调中断代际（per-VM/Heap 独立消费，互不抢占）。
    [[nodiscard]] static uint32_t epoch() noexcept;
};

} // namespace pyl::mm

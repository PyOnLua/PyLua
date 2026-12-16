#include "interrupt.h"

#include <atomic>
#include <mutex>

#if defined(_WIN32)
#include <windows.h>
#else
#include <signal.h>
#include <cstring>
#endif

namespace pyl::mm {
namespace {

std::atomic<bool> g_interrupted{false};

static_assert(std::atomic<bool>::is_always_lock_free,
              "interrupted 标志必须无锁，才能安全用于信号处理器");

#if defined(_WIN32)
BOOL WINAPI mm_console_ctrl_handler(DWORD type) noexcept {
  switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
      g_interrupted.store(true, std::memory_order_relaxed);
      return TRUE;  // 已处理，不终止进程
    default:
      return FALSE;
  }
}
#else
extern "C" void mm_sigint_handler(int) noexcept {
  g_interrupted.store(true, std::memory_order_relaxed);
}
#endif

std::atomic<bool> g_installed{false};
#if !defined(_WIN32)
struct sigaction g_prev_action;
bool g_prev_valid = false;
#endif
std::mutex g_sig_mu;  // install/uninstall 串行化（g_prev_action 保护；L5）

}  // namespace

void InterruptSource::install() noexcept {
  std::lock_guard<std::mutex> lk(g_sig_mu);
  bool expected = false;
  if (!g_installed.compare_exchange_strong(expected, true)) return;
#if defined(_WIN32)
  if (!SetConsoleCtrlHandler(mm_console_ctrl_handler, TRUE)) g_installed.store(false);
#else
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_handler = &mm_sigint_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;
  if (sigaction(SIGINT, &sa, &g_prev_action) == 0) {
    g_prev_valid = true;
  } else {
    g_installed.store(false);
  }
#endif
}

void InterruptSource::uninstall() noexcept {
  std::lock_guard<std::mutex> lk(g_sig_mu);
  if (!g_installed.exchange(false)) return;
#if defined(_WIN32)
  SetConsoleCtrlHandler(mm_console_ctrl_handler, FALSE);
#else
  // 恢复安装前的处理器（而不是硬设 SIG_DFL——宿主可能已装自己的 SIGINT 处理）。
  if (g_prev_valid) {
    sigaction(SIGINT, &g_prev_action, nullptr);
    g_prev_valid = false;
  } else {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
  }
#endif
}

void InterruptSource::request() noexcept {
  g_interrupted.store(true, std::memory_order_relaxed);
}

bool InterruptSource::take() noexcept {
  return g_interrupted.exchange(false, std::memory_order_acq_rel);
}

bool InterruptSource::peek() noexcept {
  return g_interrupted.load(std::memory_order_acquire);
}

}  // namespace pyl::mm

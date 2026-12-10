#include "interrupt.h"

#include <atomic>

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

bool g_installed = false;

}  // namespace

void InterruptSource::install() noexcept {
  if (g_installed) return;
#if defined(_WIN32)
  if (SetConsoleCtrlHandler(mm_console_ctrl_handler, TRUE)) g_installed = true;
#else
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_handler = &mm_sigint_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;
  if (sigaction(SIGINT, &sa, nullptr) == 0) g_installed = true;
#endif
}

void InterruptSource::uninstall() noexcept {
  if (!g_installed) return;
#if defined(_WIN32)
  SetConsoleCtrlHandler(mm_console_ctrl_handler, FALSE);
#else
  struct sigaction sa;
  std::memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_DFL;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);
#endif
  g_installed = false;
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

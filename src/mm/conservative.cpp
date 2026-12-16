// 保守扫描必须在任何系统头之前声明 _GNU_SOURCE（pthread_getattr_np）。
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

// GetCurrentThreadStackLimits 需要 Windows 8+ 头。
#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0602
#endif

#include "conservative.h"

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

StackRange current_thread_stack_range() noexcept {
#if defined(_WIN32)
  ULONG_PTR low = 0;
  ULONG_PTR high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  return {reinterpret_cast<void*>(low), reinterpret_cast<void*>(high)};
#elif defined(__linux__)
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) return {};
  void* addr = nullptr;
  size_t size = 0;
  const int rc = pthread_attr_getstack(&attr, &addr, &size);
  pthread_attr_destroy(&attr);
  if (rc != 0 || !addr || size == 0) return {};
  return {addr, static_cast<uint8_t*>(addr) + size};
#elif defined(__APPLE__)
  void* hi = pthread_get_stackaddr_np(pthread_self());
  const size_t size = pthread_get_stacksize_np(pthread_self());
  if (!hi || size == 0) return {};
  return {static_cast<uint8_t*>(hi) - size, hi};
#else
  return {};
#endif
}

PYL_MM_NOINLINE void* capture_stack_pointer() noexcept {
#if defined(_MSC_VER) && defined(_M_X64)
  return _AddressOfReturnAddress();
#elif defined(__x86_64__)
  void* sp = nullptr;
  __asm__ __volatile__("movq %%rsp, %0" : "=r"(sp));
  return sp;
#elif defined(__aarch64__)
  void* sp = nullptr;
  __asm__ __volatile__("mov %0, sp" : "=r"(sp));
  return sp;
#else
  return __builtin_frame_address(0);
#endif
}

PYL_MM_NOINLINE void capture_registers(uintptr_t out[16]) noexcept {
  if (!out) return;
  std::memset(out, 0, sizeof(uintptr_t) * 16);

#if defined(_MSC_VER) && defined(_M_X64)
  CONTEXT ctx;
  RtlCaptureContext(&ctx);
  out[0] = static_cast<uintptr_t>(ctx.Rax);
  out[1] = static_cast<uintptr_t>(ctx.Rbx);
  out[2] = static_cast<uintptr_t>(ctx.Rcx);
  out[3] = static_cast<uintptr_t>(ctx.Rdx);
  out[4] = static_cast<uintptr_t>(ctx.Rsi);
  out[5] = static_cast<uintptr_t>(ctx.Rdi);
  out[6] = static_cast<uintptr_t>(ctx.Rbp);
  out[7] = static_cast<uintptr_t>(ctx.Rsp);
  out[8] = static_cast<uintptr_t>(ctx.R8);
  out[9] = static_cast<uintptr_t>(ctx.R9);
  out[10] = static_cast<uintptr_t>(ctx.R10);
  out[11] = static_cast<uintptr_t>(ctx.R11);
  out[12] = static_cast<uintptr_t>(ctx.R12);
  out[13] = static_cast<uintptr_t>(ctx.R13);
  out[14] = static_cast<uintptr_t>(ctx.R14);
  out[15] = static_cast<uintptr_t>(ctx.R15);
#elif defined(_MSC_VER) && defined(_M_ARM64)
  CONTEXT ctx;
  RtlCaptureContext(&ctx);
  out[0] = static_cast<uintptr_t>(ctx.X[0]);
  out[1] = static_cast<uintptr_t>(ctx.X[1]);
  out[2] = static_cast<uintptr_t>(ctx.X[2]);
  out[3] = static_cast<uintptr_t>(ctx.X[3]);
  for (int i = 0; i < 10; i++) out[4 + i] = static_cast<uintptr_t>(ctx.X[19 + i]);
  out[14] = static_cast<uintptr_t>(ctx.Fp);
  out[15] = static_cast<uintptr_t>(ctx.Lr);
#elif defined(_MSC_VER) && defined(_M_IX86)
  CONTEXT ctx;
  RtlCaptureContext(&ctx);
  out[0] = static_cast<uintptr_t>(ctx.Eax);
  out[1] = static_cast<uintptr_t>(ctx.Ebx);
  out[2] = static_cast<uintptr_t>(ctx.Ecx);
  out[3] = static_cast<uintptr_t>(ctx.Edx);
  out[4] = static_cast<uintptr_t>(ctx.Esi);
  out[5] = static_cast<uintptr_t>(ctx.Edi);
  out[6] = static_cast<uintptr_t>(ctx.Ebp);
  out[7] = static_cast<uintptr_t>(ctx.Esp);
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  // 只读取寄存器，不修改它们；out 指针用输入约束。
  __asm__ __volatile__(
      "movq %%rax, 0(%0)\n\t"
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
      : "r"(out)
      : "memory");
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
  // 参数/返回值寄存器 x0-x3 + 被调用者保存寄存器 x19-x30。栈指针 sp 由
  // conservative_pin_current_stack 的栈扫描起点覆盖（此处不再单独占槽）。
  __asm__ __volatile__(
      "stp x0,  x1,  [%0, #0]\n\t"
      "stp x2,  x3,  [%0, #16]\n\t"
      "stp x19, x20, [%0, #32]\n\t"
      "stp x21, x22, [%0, #48]\n\t"
      "stp x23, x24, [%0, #64]\n\t"
      "stp x25, x26, [%0, #80]\n\t"
      "stp x27, x28, [%0, #96]\n\t"
      "stp x29, x30, [%0, #112]\n\t"
      :
      : "r"(out)
      : "memory");
#endif
}

PYL_MM_NO_SANITIZE_ADDRESS
void conservative_pin_range(Heap& heap, void* lo, void* hi) noexcept {
  if (!lo || !hi || lo >= hi) return;

  auto cur = reinterpret_cast<uintptr_t>(lo);
  const auto end = reinterpret_cast<uintptr_t>(hi);
  const uintptr_t align = sizeof(uintptr_t);
  cur = (cur + align - 1u) & ~(align - 1u);

  for (; cur + align <= end; cur += align) {
    uintptr_t word = 0;
    std::memcpy(&word, reinterpret_cast<const void*>(cur), sizeof(word));
    if (word != 0) (void)heap.try_pin_conservative(word);
  }
}

void conservative_pin_current_stack(Heap& heap) noexcept {
  const StackRange range = current_thread_stack_range();
  if (!range.lo || !range.hi) return;

  uintptr_t regs[16];
  capture_registers(regs);
  for (uintptr_t word : regs) {
    if (word != 0) (void)heap.try_pin_conservative(word);
  }

  void* sp = capture_stack_pointer();
  uintptr_t lo = reinterpret_cast<uintptr_t>(range.lo);
  uintptr_t cur = reinterpret_cast<uintptr_t>(sp);
  uintptr_t hi = reinterpret_cast<uintptr_t>(range.hi);

  // 绝不从可能尚未提交的保护区低界起扫（Windows 栈底保护页会触发访问异常）；越界即放弃本轮。
  if (cur < lo || cur >= hi) return;
  conservative_pin_range(heap, reinterpret_cast<void*>(cur), range.hi);
}

}  // namespace pyl::mm

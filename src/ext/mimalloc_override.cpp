// mimalloc_override.cpp — 可选全进程分配器覆盖（mimalloc 3.7.2）的链接期适配 TU。
//
// 仅在 MIMALLOC=1 构建时编入 build/libmimalloc.a；不并入 libpylua.a，也不编入插件。
// 链接该库的模块内 malloc/calloc/realloc/free/strdup 与 C++ operator new/delete
// （含 aligned / nothrow / sized 版本）全部转到 mimalloc。
//
// 为什么不用上游 MI_MALLOC_OVERRIDE：
// 1) 上游静态覆盖以 `#if defined(MI_MALLOC_OVERRIDE) && !defined(_DLL)` 门控，而 MinGW 的
//    _mingw.h 恒定义 _DLL（其 CRT 就是 msvcrt.dll）——静态覆盖在 MinGW 上不可用。
// 2) Windows 的 CRT 是 DLL：`_getcwd(NULL)`/`_fullpath(NULL)` 等 CRT 内部函数返回 CRT
//    私有堆内存，调用方却经全局 free 释放（如 libstdc++ 的 fs::current_path）；外来指针
//    直接交给 mi_free 会踩页表断言/崩溃。
// 因此本 TU 自持导出面：分配一律 mi_*；释放先按 mi_is_in_heap_region 判定归属，外来指针
// 回落到 CRT 的 free/realloc（GetProcAddress 取函数实址，绕过本 TU 同名导出防递归）。
// 这是"全进程覆盖"在 Windows/mingw 上可持续的形态：仓内与静态 libstdc++ 的分配全走
// mimalloc，只有 CRT 自己产出的内存仍由 CRT 回收。
//
// 生效边界：静态链接的模块（可执行/静态库/libstdc++）；系统 DLL 内部自洽；插件 .pil
// 独立编译不继承覆盖。POSIX 下 glibc 的 malloc 可被符号插入，回落路径正常不触发。

#include <mimalloc.h>
#include <mimalloc-new-delete.h>   // 全局 operator new/delete（仅此一个 TU 引入）

#include <cstddef>

#if defined(_WIN32)
#include <windows.h>
#endif

#if defined(_WIN32)
namespace {
using CrtFreeFn = void (*)(void*);
using CrtReallocFn = void* (*)(void*, std::size_t);
struct CrtAlloc {
  CrtFreeFn free_fn = nullptr;
  CrtReallocFn realloc_fn = nullptr;
};
// CRT 私有堆的释放入口：按进程实际导入的 CRT 模块取函数实址。首次遇外来指针时惰性初始化。
// 🔴 顺序即 CRT 归属：MinGW 默认链 msvcrt.dll（__MSVCRT__），进程里同时可能加载了
// ucrtbase.dll（其它 DLL 带入）——取错模块的 free 会对另一个堆的指针报
// RtlFreeHeap "Invalid address"。故按编译期 CRT 型号优先生成顺序。
const CrtAlloc& crt_alloc() {
  static const CrtAlloc fns = [] {
    CrtAlloc r;
#if defined(__MINGW32__) && !defined(_UCRT)
    const char* names[2] = {"msvcrt.dll", "ucrtbase.dll"};
#else
    const char* names[2] = {"ucrtbase.dll", "msvcrt.dll"};
#endif
    for (const char* n : names) {
      HMODULE m = GetModuleHandleA(n);
      if (!m) continue;
      r.free_fn = (CrtFreeFn)(void*)GetProcAddress(m, "free");
      r.realloc_fn = (CrtReallocFn)(void*)GetProcAddress(m, "realloc");
      if (r.free_fn && r.realloc_fn) break;
    }
    return r;
  }();
  return fns;
}
}  // namespace
#endif

extern "C" {

void* malloc(std::size_t n) { return mi_malloc(n); }
void* calloc(std::size_t n, std::size_t sz) { return mi_calloc(n, sz); }

void* realloc(void* p, std::size_t n) {
  if (p == nullptr) return mi_malloc(n);
  if (mi_is_in_heap_region(p)) return mi_realloc(p, n);
#if defined(_WIN32)
  const CrtAlloc& crt = crt_alloc();
  if (crt.realloc_fn) return crt.realloc_fn(p, n);
#endif
  return nullptr;  // 外来指针且无 CRT 回落入口：保持不崩溃（正常路径不出现）
}

void free(void* p) {
  if (p == nullptr) return;
  if (mi_is_in_heap_region(p)) { mi_free(p); return; }
#if defined(_WIN32)
  const CrtAlloc& crt = crt_alloc();
  if (crt.free_fn) crt.free_fn(p);
#endif
  // 外来指针回落 CRT；无回落入口时宁可泄漏也不交给 mi_free（避免跨堆崩溃）
}

char* strdup(const char* s) { return mi_strdup(s); }

#if defined(_WIN32)
char* _strdup(const char* s) { return mi_strdup(s); }
std::size_t _msize(void* p) {
  if (!p) return 0;
  if (mi_is_in_heap_region(p)) return mi_usable_size(p);
  return 0;
}
void* _aligned_malloc(std::size_t sz, std::size_t align) { return mi_malloc_aligned(sz, align); }
void _aligned_free(void* p) { free(p); }
#else
void* aligned_alloc(std::size_t align, std::size_t sz) { return mi_aligned_alloc(align, sz); }
int posix_memalign(void** p, std::size_t align, std::size_t sz) { return mi_posix_memalign(p, align, sz); }
void* memalign(std::size_t align, std::size_t sz) { return mi_memalign(align, sz); }
char* strndup(const char* s, std::size_t n) { return mi_strndup(s, n); }
void* reallocarray(void* p, std::size_t n, std::size_t sz) { return mi_reallocn(p, n, sz); }
std::size_t malloc_usable_size(void* p) { return p && mi_is_in_heap_region(p) ? mi_usable_size(p) : 0; }
#endif

}  // extern "C"

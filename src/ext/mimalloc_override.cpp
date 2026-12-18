// mimalloc_override.cpp — MIMALLOC=1 时的链接期适配 TU（mimalloc 3.7.2）。
//
// 覆盖分两层：
// 1) 仓内可控源码/内置 C 库：MIMALLOC=1 构建用 -include
//    src/ext/mimalloc_force_include.h（及 _c 变体）引入上游 mimalloc-override.h，
//    处理 _aligned_*/_msize/reallocarray 等扩展名；标准 malloc/calloc/realloc/free/
//    strdup 因可能与结构体成员/CRT 私有堆指针冲突，保留给本 TU 的符号层。
// 2) 静态 libstdc++/第三方静态库等未重编译代码：仍需要全局 malloc/free/calloc/realloc/
//    strdup 符号，本 TU 用 mi_* 提供；free/realloc 遇非 mimalloc 指针时回落 CRT 的
//    free/realloc（GetProcAddress 取实址，绕过本 TU 同名导出防递归）。
//
// 上游 MI_MALLOC_OVERRIDE 的 alloc-override.c 在 MinGW 上被 `!defined(_DLL)` 门控挡住，
// 不能作为静态符号覆盖；因此符号层只保留这一层必要的适配，CRT 扩展函数交给上游
// mimalloc-override.h 的宏，不再手写 _aligned_malloc/_msize/_strdup 等导出，
// 避免 dllimport 警告与跨 TU 覆盖不一致。
//
// 生效边界：静态链接的模块（可执行/静态库/libstdc++）；系统 DLL 内部自洽；插件 .pil
// 独立编译不继承覆盖。POSIX/glibc 下 malloc 可被符号插入；外来指针经 __libc_free/
// __libc_realloc 回落（非 glibc 平台无安全回落入口时宁可泄漏也不跨堆释放）。
// 已知边界：Windows 若进程内混用 msvcrt 与 ucrtbase 两个 CRT 堆，foreign 指针无法
// 可靠判别归属（crt_alloc 按编译期 CRT 顺序取首个模块），此限制记入 docs/已知问题.md。

#include <mimalloc.h>

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <new>

#if defined(_WIN32)
#include <windows.h>
#endif

#if !defined(_WIN32) && defined(__GLIBC__)
extern "C" void __libc_free(void *);
extern "C" void *__libc_realloc(void *, std::size_t);
#endif

namespace {
using CrtFreeFn = void (*)(void *);
using CrtReallocFn = void *(*)(void *, std::size_t);
struct CrtAlloc {
    CrtFreeFn free_fn = nullptr;
    CrtReallocFn realloc_fn = nullptr;
};
#if defined(_WIN32)
// CRT 私有堆的释放入口：按进程实际导入的 CRT 模块取函数实址。首次遇外来指针时惰性初始化。
// 🔴 顺序即 CRT 归属：MinGW 默认链 msvcrt.dll（__MSVCRT__），进程里同时可能加载了
// ucrtbase.dll（其它 DLL 带入）——取错模块的 free 会对另一个堆的指针报
// RtlFreeHeap "Invalid address"。故按编译期 CRT 型号优先生成顺序。
const CrtAlloc &crt_alloc() {
    static const CrtAlloc fns = [] {
        CrtAlloc r;
#if defined(__MINGW32__) && !defined(_UCRT)
        // msvcrt 链为默认；把调试 CRT 也纳入回落候选（M11）。
        const char *names[4] = {"msvcrt.dll", "msvcrtd.dll", "ucrtbase.dll", "ucrtbased.dll"};
#elif defined(_DEBUG) || defined(_CRT_DEBUG)
        // MSVC Debug CRT：优先调试运行库（外来指针可能来自 ucrtbased 私有堆）。
        const char *names[4] = {"ucrtbased.dll", "ucrtbase.dll", "msvcrtd.dll", "msvcrt.dll"};
#else
        const char *names[4] = {"ucrtbase.dll", "msvcrt.dll", "ucrtbased.dll", "msvcrtd.dll"};
#endif
        for (const char *n : names) {
            HMODULE m = GetModuleHandleA(n);
            if (!m)
                continue;
            r.free_fn = (CrtFreeFn)(void *)GetProcAddress(m, "free");
            r.realloc_fn = (CrtReallocFn)(void *)GetProcAddress(m, "realloc");
            if (r.free_fn && r.realloc_fn)
                break;
        }
        return r;
    }();
    return fns;
}
#endif
// 跨堆自由：mimalloc 指针走 mi_free，外来 CRT 指针回落对应 CRT/libc。
// operator delete 与 C free 共用同一判断（审计-17 H26：delete 缺回退会跨堆崩溃）。
void free_any(void *p) noexcept {
    if (!p)
        return;
    if (mi_is_in_heap_region(p)) {
        mi_free(p);
        return;
    }
#if defined(_WIN32)
    const CrtAlloc &crt = crt_alloc();
    if (crt.free_fn)
        crt.free_fn(p);
#elif defined(__GLIBC__)
    __libc_free(p);
#endif
    // 外来指针回落 CRT/libc；无回落入口时宁可泄漏也不交给 mi_free（避免跨堆崩溃）
}
void *new_throw_impl(std::size_t n, std::size_t al) {
    for (;;) {
        void *p = al ? mi_malloc_aligned(n ? n : 1, al) : mi_malloc(n ? n : 1);
        if (p)
            return p;
        std::new_handler h = std::get_new_handler();
        if (!h)
            throw std::bad_alloc();
        h();
    }
}
void *new_nothrow_impl(std::size_t n, std::size_t al) noexcept {
    try {
        return new_throw_impl(n, al);
    } catch (...) {
        return nullptr;
    }
}
} // namespace

// 全局 operator new/delete（仅此一个 TU 定义）。不用上游 mimalloc-new-delete.h：
// 其 operator new 直接调用 C 版 mi_new —— 在 C 编译的 static.c 里 OOM 会 abort()；
// 这里显式检查 mi_malloc* 返回 NULL 并按 C++ new 契约遵循 std::get_new_handler()。
void *operator new(std::size_t n) { return new_throw_impl(n, 0); }
void *operator new[](std::size_t n) { return new_throw_impl(n, 0); }
void *operator new(std::size_t n, const std::nothrow_t &) noexcept { return new_nothrow_impl(n, 0); }
void *operator new[](std::size_t n, const std::nothrow_t &) noexcept { return new_nothrow_impl(n, 0); }
void *operator new(std::size_t n, std::align_val_t al) { return new_throw_impl(n, static_cast<std::size_t>(al)); }
void *operator new[](std::size_t n, std::align_val_t al) { return new_throw_impl(n, static_cast<std::size_t>(al)); }
void *operator new(std::size_t n, std::align_val_t al, const std::nothrow_t &) noexcept {
    return new_nothrow_impl(n, static_cast<std::size_t>(al));
}
void *operator new[](std::size_t n, std::align_val_t al, const std::nothrow_t &) noexcept {
    return new_nothrow_impl(n, static_cast<std::size_t>(al));
}
void operator delete(void *p) noexcept { free_any(p); }
void operator delete[](void *p) noexcept { free_any(p); }
void operator delete(void *p, std::size_t) noexcept { free_any(p); }
void operator delete[](void *p, std::size_t) noexcept { free_any(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { free_any(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { free_any(p); }
void operator delete(void *p, std::align_val_t al) noexcept {
    if (p && mi_is_in_heap_region(p))
        mi_free_aligned(p, static_cast<std::size_t>(al));
    else
        free_any(p);
}
void operator delete[](void *p, std::align_val_t al) noexcept {
    if (p && mi_is_in_heap_region(p))
        mi_free_aligned(p, static_cast<std::size_t>(al));
    else
        free_any(p);
}
void operator delete(void *p, std::size_t, std::align_val_t al) noexcept {
    if (p && mi_is_in_heap_region(p))
        mi_free_aligned(p, static_cast<std::size_t>(al));
    else
        free_any(p);
}
void operator delete[](void *p, std::size_t, std::align_val_t al) noexcept {
    if (p && mi_is_in_heap_region(p))
        mi_free_aligned(p, static_cast<std::size_t>(al));
    else
        free_any(p);
}
// C++17 对齐 nothrow placement delete（M11）
void operator delete(void *p, std::align_val_t al, const std::nothrow_t &) noexcept {
    if (p && mi_is_in_heap_region(p))
        mi_free_aligned(p, static_cast<std::size_t>(al));
    else
        free_any(p);
}
void operator delete[](void *p, std::align_val_t al, const std::nothrow_t &) noexcept {
    if (p && mi_is_in_heap_region(p))
        mi_free_aligned(p, static_cast<std::size_t>(al));
    else
        free_any(p);
}

extern "C" {

void *malloc(std::size_t n) { return mi_malloc(n); }
void *calloc(std::size_t n, std::size_t sz) { return mi_calloc(n, sz); }

void *realloc(void *p, std::size_t n) {
    if (p == nullptr)
        return mi_malloc(n);
    if (mi_is_in_heap_region(p))
        return mi_realloc(p, n);
#if defined(_WIN32)
    const CrtAlloc &crt = crt_alloc();
    if (crt.realloc_fn)
        return crt.realloc_fn(p, n);
#elif defined(__GLIBC__)
    return __libc_realloc(p, n);
#endif
    return nullptr; // 外来指针且无 CRT 回落入口：保持不崩溃（正常路径不出现）
}

void free(void *p) { free_any(p); }

char *strdup(const char *s) { return mi_strdup(s); }

#if !defined(_WIN32)
// POSIX 扩展分配入口补全（H13）：未重编译的 libstdc++/第三方静态库可能直接引用这些
// 符号；缺导出会绕过 mimalloc（或静态库自带旧实现）。外来指针相关入口统一复用本 TU
// 的 free/realloc 回落逻辑，malloc_usable_size 对非 mimalloc 指针返回 0 而非读越界元数据。
int posix_memalign(void **p, std::size_t alignment, std::size_t size) { return mi_posix_memalign(p, alignment, size); }
void *aligned_alloc(std::size_t alignment, std::size_t size) { return mi_aligned_alloc(alignment, size); }
void *memalign(std::size_t alignment, std::size_t size) { return mi_memalign(alignment, size); }
void *valloc(std::size_t size) { return mi_valloc(size); }
void *pvalloc(std::size_t size) { return mi_pvalloc(size); }
void *reallocarray(void *p, std::size_t count, std::size_t size) {
    if (count != 0 && size > (std::size_t)-1 / count) {
        errno = ENOMEM;
        return nullptr;
    }
    return realloc(p, count * size);
}
#if defined(__ANDROID__) || defined(__FreeBSD__) || defined(__DragonFly__) || defined(__EMSCRIPTEN__)
std::size_t malloc_usable_size(const void *p) {
#else
std::size_t malloc_usable_size(void *p) {
#endif
    if (!p)
        return 0;
    if (mi_is_in_heap_region(p))
        return mi_malloc_usable_size(p);
    return 0; // 外来堆指针不按 mimalloc 元数据读（防越界崩溃）
}
void cfree(void *p) { free(p); } // 兼容旧 alias；foreign 指针也经 free 回落
#endif                           // !_WIN32

// 其他 CRT 扩展函数（_strdup/_msize/_aligned_*/...）在仓内仍由 mimalloc-override.h
// 编译期宏改写；POSIX 对外符号见上（H13）。这里不再导出 Windows 专有扩展，避免
// MinGW dllimport 冲突与“本 TU 覆盖、其它 TU 仍走 CRT”的不一致。

} // extern "C"

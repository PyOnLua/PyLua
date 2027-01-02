// ext_dynlib.h — .pil 插件动态库加载公共辅助（header-only）
// ============================================================================
// 多个外置插件在运行期按候选名加载系统共享库（Windows: .pil 同目录 → 可选
// 可执行同目录 → 系统搜索序；POSIX: dlopen）。本头集中这些样板，保持各插件
// 各自的候选名表与搜索顺序语义：
//   * dynlib_load_first：逐候选走完整搜索序（SQL 驱动 / 其它 exe 目录回退）；
//   * dynlib_load_beside_then_system：先 .pil 目录全部候选，再系统序
//     （OpenSSL / hashlib / redis_tls 既有语义）。
// 句柄守卫 LibGuard：默认析构卸载，release() 交出所有权。
// ============================================================================
#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wchar.h>
typedef HMODULE pyl_ext_lib_t;
#else
#include <dlfcn.h>
typedef void *pyl_ext_lib_t;
#endif

namespace pylua::ext {

inline void *dynlib_sym(pyl_ext_lib_t lib, const char *name) noexcept {
#ifdef _WIN32
    return (void *)GetProcAddress(lib, name);
#else
    return dlsym(lib, name);
#endif
}

#ifdef _WIN32
inline pyl_ext_lib_t dynlib_load_in_dir(const wchar_t *dir, const char *name) noexcept {
    if (!dir || !name)
        return NULL;
    wchar_t wn[256], full[1300];
    int k = 0;
    const char *s = name;
    while (*s && k < 255)
        wn[k++] = (wchar_t)(unsigned char)*s++;
    wn[k] = 0;
    size_t dlen = wcslen(dir);
    if (dlen + (size_t)k >= 1300)
        return NULL;
    memcpy(full, dir, dlen * sizeof(wchar_t));
    memcpy(full + dlen, wn, ((size_t)k + 1) * sizeof(wchar_t));
    return LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
}

inline bool dynlib_module_dir(const void *anchor, wchar_t *buf, DWORD cap) noexcept {
    HMODULE mod = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)anchor, &mod) ||
        !mod)
        return false;
    DWORD n = GetModuleFileNameW(mod, buf, cap);
    if (n == 0 || n >= cap)
        return false;
    wchar_t *slash = wcsrchr(buf, L'\\');
    if (!slash)
        return false;
    slash[1] = 0;
    return true;
}

inline bool dynlib_exe_dir(wchar_t *buf, DWORD cap) noexcept {
    DWORD n = GetModuleFileNameW(NULL, buf, cap);
    if (n == 0 || n >= cap)
        return false;
    wchar_t *slash = wcsrchr(buf, L'\\');
    if (!slash)
        return false;
    slash[1] = 0;
    return true;
}
#endif

// 逐候选名加载：Windows 依次尝试 .pil 同目录、（search_exe_dir 时）可执行同目录、
// 系统搜索序；POSIX 直接 dlopen 候选名。anchor 为插件内任意函数地址。
inline pyl_ext_lib_t dynlib_load_first(const void *anchor, const char *const *names, int n, bool search_exe_dir,
                                       bool global_on_posix) noexcept {
#ifdef _WIN32
    (void)global_on_posix;
    wchar_t moddir[1024];
    const bool have_mod = dynlib_module_dir(anchor, moddir, 1024);
    wchar_t exedir[1024];
    bool have_exe = false;
    for (int i = 0; i < n; i++) {
        if (have_mod) {
            HMODULE h = dynlib_load_in_dir(moddir, names[i]);
            if (h)
                return h;
        }
        if (search_exe_dir) {
            if (!have_exe)
                have_exe = dynlib_exe_dir(exedir, 1024);
            if (have_exe) {
                HMODULE h = dynlib_load_in_dir(exedir, names[i]);
                if (h)
                    return h;
            }
        }
        HMODULE h = LoadLibraryA(names[i]);
        if (h)
            return h;
    }
    return NULL;
#else
    (void)anchor;
    (void)search_exe_dir;
    const int flags = RTLD_NOW | (global_on_posix ? RTLD_GLOBAL : RTLD_LOCAL);
    for (int i = 0; i < n; i++) {
        void *h = dlopen(names[i], flags);
        if (h)
            return h;
    }
    return nullptr;
#endif
}

// 先遍历 .pil 同目录的全部候选（Windows），再走系统搜索序；POSIX 直接 dlopen 候选名。
inline pyl_ext_lib_t dynlib_load_beside_then_system(const void *anchor, const char *const *names, int n,
                                                    bool global_on_posix) noexcept {
#ifdef _WIN32
    (void)global_on_posix;
    wchar_t moddir[1024];
    if (dynlib_module_dir(anchor, moddir, 1024)) {
        for (int i = 0; i < n; i++) {
            HMODULE h = dynlib_load_in_dir(moddir, names[i]);
            if (h)
                return h;
        }
    }
    for (int i = 0; i < n; i++) {
        HMODULE h = LoadLibraryA(names[i]);
        if (h)
            return h;
    }
    return NULL;
#else
    (void)anchor;
    const int flags = RTLD_NOW | (global_on_posix ? RTLD_GLOBAL : RTLD_LOCAL);
    for (int i = 0; i < n; i++) {
        void *h = dlopen(names[i], flags);
        if (h)
            return h;
    }
    return nullptr;
#endif
}

// 动态库句柄守卫：析构卸载（空句柄不操作）；release() 交出所有权（进程常驻、不卸载）。
struct LibGuard {
    pyl_ext_lib_t h;
    explicit LibGuard(pyl_ext_lib_t lib) noexcept : h(lib) {}
    ~LibGuard() { reset(); }
    LibGuard(const LibGuard &) = delete;
    LibGuard &operator=(const LibGuard &) = delete;
    pyl_ext_lib_t release() noexcept {
        pyl_ext_lib_t r = h;
        h = nullptr;
        return r;
    }
    void reset() noexcept {
        if (!h)
            return;
#ifdef _WIN32
        FreeLibrary(h);
#else
        dlclose(h);
#endif
        h = nullptr;
    }
};

} // namespace pylua::ext

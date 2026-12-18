// dylib.cpp — 二进制扩展库加载底座：平台动态加载器封装 +进程级注册表。
#include "../pyl.h"
#include "fs_path.h" // fs_u8_valid：区分 Python str（UTF-8）与宿主 ACP 直传路径（审计-11 L4）

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace pyl {

namespace {

struct LibEntry {
    void *handle;
    uint32_t refs;
    std::string norm; // 规范化路径（去重键；Windows 大小写+斜杠归一）
};

std::mutex g_lib_m;
std::vector<LibEntry> g_libs;

// 规范化（尽力而为——不解析符号链接；别名路径重复加载由 OS 引用计数兜底，仅多占一个句柄，无正确性影响）
std::string lib_norm_path(const char *path) {
    std::string s(path);
#ifdef _WIN32
    for (char &c : s) {
        if (c == '\\')
            c = '/';
        c = (char)tolower((unsigned char)c);
    }
#endif
    return s;
}

} // namespace

void *pyl_dylib_open(const char *path, char *errbuf, int errcap) {
    if (errbuf && errcap > 0)
        errbuf[0] = 0;
    if (!path || !*path) {
        if (errbuf && errcap > 0)
            snprintf(errbuf, errcap, "empty path");
        return nullptr;
    }
    std::string key = lib_norm_path(path);
    {
        // 本运行时——比如经 loadlib 再开一个依赖库——会再次来拿 g_lib_m，与加载器的 loader lock形成 ABBA 死锁
        std::lock_guard<std::mutex> lk(g_lib_m);
        for (auto &e : g_libs)
            if (e.norm == key) {
                e.refs++;
                return e.handle;
            }
    }
    void *h = nullptr;
#ifdef _WIN32
    {
        // 宽转换唯一通道（pyl_u8_to_wide，堆分配——不再受 1024 栈缓冲上限）。
        // 非法 UTF-8 = 宿主 ACP 路径（argv 直传）：先按 fs_u8_valid 分流走 ACP 宽转换；
        // pyl_u8_to_wide 对非法 UTF-8 可能返回非空替换串，不能靠 !w 进入回退。
        wchar_t *w = fs_u8_valid(path) ? pyl_u8_to_wide(path, (uint32_t)strlen(path)) : pyl_acp_to_wide(path);
        if (!w) {
            if (errbuf && errcap > 0)
                snprintf(errbuf, errcap, "cannot convert library path encoding");
            return nullptr;
        }
        h = (void *)LoadLibraryW(w);
        free(w);
        w = nullptr; // R12：释放后置空
    }
    if (!h && errbuf && errcap > 0) {
        DWORD e = GetLastError();
        const char *msg = e == 126   ? "module not found (path or dependency missing)"
                          : e == 193 ? "not a valid executable (bitness mismatch?)"
                                     : nullptr;
        if (msg)
            snprintf(errbuf, errcap, "%s: %s", msg, path);
        else
            snprintf(errbuf, errcap, "LoadLibrary failed (GetLastError=%lu): %s", (unsigned long)e, path);
    }
#else
    h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h && errbuf && errcap > 0) {
        const char *m = dlerror();
        snprintf(errbuf, errcap, "%s", m ? m : "dlopen failed");
    }
#endif
    if (!h)
        return nullptr;
    void *dup = nullptr; // 等待加载器期间别的线程已把同一库登记：以先到者为准，后到的句柄退还
    {
        std::lock_guard<std::mutex> lk(g_lib_m);
        bool found = false;
        for (auto &e : g_libs)
            if (e.norm == key) {
                e.refs++;
                found = true;
                dup = h;
                h = e.handle;
                break;
            }
        if (!found)
            g_libs.push_back(LibEntry{h, 1, key});
    }
    if (dup) { // 锁外退还：只减掉自己刚加的那一次引用计数，库仍由先到者的句柄持有（永不 unload 不变）
#ifdef _WIN32
        FreeLibrary((HMODULE)dup);
#else
        dlclose(dup);
#endif
    }
    return h;
}

void *pyl_dylib_sym(void *lib, const char *sym) {
    if (!lib || !sym)
        return nullptr;
#ifdef _WIN32
    return (void *)(uintptr_t)GetProcAddress((HMODULE)lib, sym);
#else
    return dlsym(lib, sym);
#endif
}

} // namespace pyl

// diag.cpp — 进程级排障设施（2026-12-01 已知问题 ①：380_thread_stress 偶发崩在
// winpthreads rwlock.c，文本法证只有异常码/栈 RVA，缺跨线程现场）。
// 只做 opt-in 的崩溃转储：默认零开销；PYLUA_CRASH_DUMP 置位才安装过滤器。
#include "pyl.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#endif

#ifdef _WIN32
namespace {

using MiniDumpWriteDumpFn = BOOL(WINAPI *)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                           PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

// 既有文本法证过滤器（CLI/tests 先装的那个）：写转储后转调，保持原输出不变
LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;
char g_dump_path[1024];
bool g_dump_full = false;
std::once_flag g_install_once; // 并发调用只安装一次；后到者等待初始化完成
// 安装期预加载的系统 dbghelp 函数指针：过滤器内不得再 LoadLibrary（loader lock/劫持/竞态）。
MiniDumpWriteDumpFn g_minidump_write = nullptr;
// 多线程同时崩溃时只允许一个线程写同一路径转储。
std::atomic_flag g_dump_busy = ATOMIC_FLAG_INIT;

bool env_truthy(const char *v) { return v && *v && !(v[0] == '0' && v[1] == '\0'); }

LONG WINAPI crash_dump_filter(EXCEPTION_POINTERS *ep) {
    if (g_dump_busy.test_and_set(std::memory_order_acquire))
        return g_prev_filter ? g_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
    uintptr_t base = 0;
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)(uintptr_t)ep->ExceptionRecord->ExceptionAddress, &mod) &&
        mod)
        base = (uintptr_t)mod;
    const uintptr_t addr = (uintptr_t)ep->ExceptionRecord->ExceptionAddress;
    fprintf(stderr, "[crash-dump] tid=%lu code=0x%08lX addr-rva=0x%llx\n", (unsigned long)GetCurrentThreadId(),
            (unsigned long)ep->ExceptionRecord->ExceptionCode, (unsigned long long)(base ? addr - base : addr));
    bool written = false;
    HANDLE f = CreateFileA(g_dump_path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        if (g_minidump_write) {
            MINIDUMP_EXCEPTION_INFORMATION ei{};
            ei.ThreadId = GetCurrentThreadId();
            ei.ExceptionPointers = ep;
            ei.ClientPointers = FALSE;
            MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithHandleData);
            if (g_dump_full)
                type = (MINIDUMP_TYPE)(type | MiniDumpWithFullMemory);
            written = g_minidump_write(GetCurrentProcess(), GetCurrentProcessId(), f, type, &ei, nullptr, nullptr) != 0;
        }
        CloseHandle(f);
    }
    fprintf(stderr, "[crash-dump] dump %s: %s\n", written ? "written" : "failed", g_dump_path);
    fflush(stderr);
    g_dump_busy.clear(std::memory_order_release);
    // 保持既有文本法证的输出/返回码不变
    return g_prev_filter ? g_prev_filter(ep) : EXCEPTION_CONTINUE_SEARCH;
}

} // namespace
#endif

namespace pyl {

void pyl_install_crash_dump(const char *tag) {
#ifdef _WIN32
    std::call_once(g_install_once, [tag] {
        const char *v = getenv("PYLUA_CRASH_DUMP");
        if (!v || !*v || strcmp(v, "0") == 0)
            return; // 缺省不装：零开销
        if (strcmp(v, "1") == 0)
            snprintf(g_dump_path, sizeof g_dump_path, "%s_crash_%lu.dmp", tag && *tag ? tag : "pylua",
                     (unsigned long)GetCurrentProcessId());
        else
            snprintf(g_dump_path, sizeof g_dump_path, "%s", v); // 显式路径（ASCII；ANSI API）
        g_dump_full = env_truthy(getenv("PYLUA_CRASH_DUMP_FULL"));
        // 仅在 System32 搜索路径预加载 dbghelp，防止应用目录同名 DLL 劫持与崩溃处理中
        // 首次加载的 loader lock 死锁/竞态（H26）。
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#endif
        HMODULE dbg = LoadLibraryExW(L"dbghelp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dbg) {
            g_minidump_write = (MiniDumpWriteDumpFn)(void *)GetProcAddress(dbg, "MiniDumpWriteDump");
            if (!g_minidump_write)
                FreeLibrary(dbg); // 无函数指针时不必保留模块
        }
        g_prev_filter = SetUnhandledExceptionFilter(crash_dump_filter);
    });
#else
    (void)tag; // 非 Windows：无未处理异常过滤器（POSIX 崩溃由信号层另行承担）
#endif
}

} // namespace pyl

#pragma once
// stdlib_internal.h — src/runtime/stdlib_*.cpp 共享内部声明

#include "../nat_args.h"
#include "../pyl.h"
#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <sys/utime.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>
#define MAX_PATH 4096
#endif

namespace pyl {

class ExternalEventQueue; // fiber_event.h：调度器事件队列（下方句柄声明用）

inline Module *stdlib_new_module(VM &vm, const char *name) { return (Module *)v_ptr(native_register_module(vm, name)); }
inline void stdlib_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}
inline void stdlib_mod_num(VM &vm, Module *m, const char *name, double v) {
    bool as_int = v >= -9.2e18 && v <= 9.2e18 && v == (double)(int64_t)v;
    Value val = as_int ? pyl_int(vm, (int64_t)v) : v_dblv(v);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, name), val);
}
inline int stdlib_ec_errno(const std::error_code &ec) {
    std::error_condition c = ec.default_error_condition();
    return (int)(c.category() == std::generic_category() ? c.value() : EIO);
}

// fiber_mod.cpp：调度器事件队列句柄。executor / _blocking 的工作线程在完成回调里经它投递事件——
// 句柄必须由 VM 线程取得（随 pump 登记一并保存），工作线程只调用 pyl_event_queue_post，不得解引用
// VM（vm.event_disp 的惰性创建/销毁与工作线程之间没有同步）。队列属于 VMEventDispatcher，
// vm_destroy 先关闭 executor 与 _blocking 工作池，再 pyl_event_destroy。
// 句柄是队列的非拥有观察指针（ExternalEventQueue 不可拷贝，故不按引用传递生命周期）；调用方保存时
// 用 ExternalEventQueue * 记录，post 时以引用传入。
ExternalEventQueue *pyl_event_queue_handle(VM &vm);
std::shared_ptr<ExternalEventQueue> pyl_event_queue_shared(VM &vm);
bool pyl_event_queue_post(ExternalEventQueue &queue, uint64_t target_id, uint32_t target_gen, uint8_t type,
                          uint64_t a, uint64_t b, uint64_t wait_token);

#define NA1()                                                                                                          \
    do {                                                                                                               \
        if (nargs < 1)                                                                                                 \
            pyl_error(vm, EXC_TYPE, "missing argument");                                                               \
    } while (0)
#define NA2()                                                                                                          \
    do {                                                                                                               \
        if (nargs < 2)                                                                                                 \
            pyl_error(vm, EXC_TYPE, "missing argument (need 2 arguments)");                                            \
    } while (0)

#ifdef _WIN32
inline void pyl_iph_silent(const wchar_t *, const wchar_t *, const wchar_t *, unsigned int, uintptr_t) {}
#if defined(_MSC_VER)
struct IphGuard {
    _invalid_parameter_handler old;
    IphGuard() : old(_set_thread_local_invalid_parameter_handler(pyl_iph_silent)) {}
    ~IphGuard() { _set_thread_local_invalid_parameter_handler(old); }
    IphGuard(const IphGuard &) = delete;
    IphGuard &operator=(const IphGuard &) = delete;
};
#else
inline std::mutex g_iph_mu;
struct IphGuard {
    std::unique_lock<std::mutex> lk;
    _invalid_parameter_handler old;
    IphGuard() : lk(g_iph_mu), old(_set_invalid_parameter_handler(pyl_iph_silent)) {}
    ~IphGuard() { _set_invalid_parameter_handler(old); }
    IphGuard(const IphGuard &) = delete;
    IphGuard &operator=(const IphGuard &) = delete;
};
#endif
#endif

double stdlib_argd(VM &vm, uint32_t args_base, int i);
double stdlib_now_sec();

void stdlib_reg_math_random(VM &vm);
void stdlib_reg_time(VM &vm);
void stdlib_reg_os(VM &vm);
#ifndef _WIN32
void stdlib_reg_os_posix(VM &vm, Module *os);
void stdlib_reg_termios(VM &vm);
#endif
void stdlib_reg_json(VM &vm);

} // namespace pyl

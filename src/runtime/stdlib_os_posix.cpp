// stdlib_os_posix.cpp — _os 的 POSIX 终端/伪终端与进程原语
//
// 为 tty / pty 脚本模块提供底座（CPython posixmodule 对应接口子集）：
//   openpty / forkpty / fork / login_tty / setsid / pipe / _exit /
//   waitpid / execlp / get_blocking / set_blocking / isatty / ttyname
// 仅在 POSIX 编译并注册；Windows 上 os 不暴露这些名称（与 CPython 一致）。
// 资源与异常：fd 在失败路径关闭并保留 errno；fork 子进程内只做 async-signal-safe
// 系统调用，不做分配/异常/VM 操作（与 stdlib_subprocess.cpp 同口径）。

#include "stdlib_os_internal.h"

#ifndef _WIN32

#include <cerrno>
#include <climits>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <vector>

namespace pyl {

namespace {

// 非负 fd 参数（负数按 CPython fildes 口径报 ValueError，越界报 OverflowError）。
static int os_posix_fd_arg(VM &vm, uint32_t args_base, int idx, const char *who) {
    int64_t fd;
    if (!v_as_int64(vm, ARG(idx), &fd))
        pyl_error(vm, EXC_TYPE, "%s() fd must be int", who);
    if (fd < 0)
        pyl_error(vm, EXC_VALUE, "file descriptor cannot be a negative integer (%lld)", (long long)fd);
    if (fd > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "%s() fd out of range", who);
    return (int)fd;
}

static int os_posix_int_arg(VM &vm, uint32_t args_base, int idx, const char *who, const char *name) {
    int64_t v;
    if (!v_as_int64(vm, ARG(idx), &v))
        pyl_error(vm, EXC_TYPE, "%s() %s must be int", who, name);
    if (v < INT_MIN || v > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "%s() %s out of range", who, name);
    return (int)v;
}

static void os_posix_noargs(VM &vm, int nargs, const char *who) {
    if (nargs < 0 || nargs > 0)
        pyl_error(vm, EXC_TYPE, "%s() takes no arguments (%d given)", who, nargs);
}

#ifdef FD_CLOEXEC
static bool os_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0)
        return false;
    return fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}
#else
static bool os_set_cloexec(int) { return true; }
#endif

// 打开伪终端主/从对（posix_openpt + grantpt + unlockpt + ptsname + open slave）。
// 成功 0；失败 -1 且 errno 已设置（已打开 fd 均关闭）。两 fd 均为 CLOEXEC。
static int os_open_pty_pair(int *out_master, int *out_slave) {
    *out_master = -1;
    *out_slave = -1;
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0)
        return -1;
    if (grantpt(master) != 0) {
        int e = errno;
        ::close(master);
        errno = e;
        return -1;
    }
    if (unlockpt(master) != 0) {
        int e = errno;
        ::close(master);
        errno = e;
        return -1;
    }
    char name[256];
    {
        // ptsname 使用进程内静态缓冲：进程多 VM 线程并发 openpty 时用互斥保护并立即拷贝。
        static std::mutex mu;
        std::lock_guard<std::mutex> lk(mu);
        const char *p = ptsname(master);
        if (!p) {
            int e = errno;
            ::close(master);
            errno = e;
            return -1;
        }
        size_t n = strlen(p);
        if (n >= sizeof(name)) {
            ::close(master);
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(name, p, n + 1);
    }
    int slave = ::open(name, O_RDWR | O_NOCTTY);
    if (slave < 0) {
        int e = errno;
        ::close(master);
        errno = e;
        return -1;
    }
    if (!os_set_cloexec(master) || !os_set_cloexec(slave)) {
        int e = errno;
        ::close(master);
        ::close(slave);
        errno = e;
        return -1;
    }
    *out_master = master;
    *out_slave = slave;
    return 0;
}

struct FdGuard {
    int fd;
    explicit FdGuard(int f = -1) noexcept : fd(f) {}
    ~FdGuard() {
        if (fd >= 0)
            ::close(fd);
    }
    FdGuard(const FdGuard &) = delete;
    FdGuard &operator=(const FdGuard &) = delete;
    int release() noexcept {
        int r = fd;
        fd = -1;
        return r;
    }
};

static int dup2_retry(int oldfd, int newfd) {
    for (;;) {
        int r = ::dup2(oldfd, newfd);
        if (r < 0 && errno == EINTR)
            continue;
        return r;
    }
}

// 子进程/当前进程把 fd 设为会话首进程控制终端并重定向 stdio（login_tty 语义）。
static int os_do_login_tty(int fd) {
    if (setsid() < 0)
        return -1;
#if defined(TIOCSCTTY)
    if (ioctl(fd, TIOCSCTTY, 0) < 0)
        return -1;
#endif
    if (dup2_retry(fd, STDIN_FILENO) < 0 || dup2_retry(fd, STDOUT_FILENO) < 0 || dup2_retry(fd, STDERR_FILENO) < 0)
        return -1;
#ifdef FD_CLOEXEC
    if (fd <= STDERR_FILENO) {
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0 && (flags & FD_CLOEXEC)) {
            if (fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC) < 0)
                return -1;
        }
    }
#endif
    if (fd > STDERR_FILENO && close(fd) < 0)
        return -1;
    return 0;
}

static Value os_openpty(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    os_posix_noargs(vm, nargs, "openpty");
    int master = -1, slave = -1;
    if (os_open_pty_pair(&master, &slave) != 0)
        pyl_os_error(vm, errno, nullptr);
    FdGuard gm(master), gs(slave);
    Value vals[2] = {pyl_int(vm, master), pyl_int(vm, slave)};
    Tuple *t = pyl_new_tuple(vm, vals, 2);
    gm.release();
    gs.release();
    return v_ptrv(t);
}

static Value os_forkpty(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    os_posix_noargs(vm, nargs, "forkpty");
    int master = -1, slave = -1;
    if (os_open_pty_pair(&master, &slave) != 0)
        pyl_os_error(vm, errno, nullptr);
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        ::close(master);
        ::close(slave);
        pyl_os_error(vm, e, nullptr);
    }
    if (pid == 0) {
        // 子进程：只做 async-signal-safe 系统调用；失败直接 _exit。
        ::close(master);
        if (os_do_login_tty(slave) != 0)
            _exit(127);
        // 与 CPython os.forkpty 一致：子进程返回 (0, -1)。
        Value vals[2] = {pyl_int(vm, 0), pyl_int(vm, -1)};
        return v_ptrv(pyl_new_tuple(vm, vals, 2));
    }
    ::close(slave);
    FdGuard gm(master);
    Value vals[2] = {pyl_int(vm, (int64_t)pid), pyl_int(vm, master)};
    Tuple *t = pyl_new_tuple(vm, vals, 2);
    gm.release();
    return v_ptrv(t);
}

static Value os_fork(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    os_posix_noargs(vm, nargs, "fork");
    pid_t pid = fork();
    if (pid < 0)
        pyl_os_error(vm, errno, nullptr);
    return pyl_int(vm, (int64_t)pid);
}

static Value os_login_tty(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 1)
        pyl_error(vm, EXC_TYPE, "login_tty() takes exactly 1 argument (%d given)", nargs);
    int fd = os_posix_fd_arg(vm, args_base, 0, "login_tty");
    if (os_do_login_tty(fd) != 0)
        pyl_os_error(vm, errno, nullptr);
    return VAL_NONE;
}

static Value os_setsid(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    os_posix_noargs(vm, nargs, "setsid");
    if (setsid() < 0)
        pyl_os_error(vm, errno, nullptr);
    return VAL_NONE;
}

static Value os_pipe(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    os_posix_noargs(vm, nargs, "pipe");
    int fds[2];
    if (pipe(fds) != 0)
        pyl_os_error(vm, errno, nullptr);
    if (!os_set_cloexec(fds[0]) || !os_set_cloexec(fds[1])) {
        int e = errno;
        ::close(fds[0]);
        ::close(fds[1]);
        pyl_os_error(vm, e, nullptr);
    }
    FdGuard g0(fds[0]), g1(fds[1]);
    Value vals[2] = {pyl_int(vm, fds[0]), pyl_int(vm, fds[1])};
    Tuple *t = pyl_new_tuple(vm, vals, 2);
    g0.release();
    g1.release();
    return v_ptrv(t);
}

static Value os__exit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 1)
        pyl_error(vm, EXC_TYPE, "_exit() takes exactly 1 argument (%d given)", nargs);
    int status = os_posix_int_arg(vm, args_base, 0, "_exit", "status");
    _exit(status);
    return VAL_NONE; // _exit 不返回
}

static Value os_waitpid(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "waitpid() takes exactly 2 arguments (%d given)", nargs);
    int64_t pidv, optv;
    if (!v_as_int64(vm, ARG(0), &pidv))
        pyl_error(vm, EXC_TYPE, "waitpid() pid must be int");
    if (!v_as_int64(vm, ARG(1), &optv))
        pyl_error(vm, EXC_TYPE, "waitpid() options must be int");
    if (pidv < INT_MIN || pidv > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "waitpid() pid out of range");
    if (optv < INT_MIN || optv > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "waitpid() options out of range");
    int status = 0;
    pid_t r;
    do {
        r = waitpid((pid_t)pidv, &status, (int)optv);
    } while (r < 0 && errno == EINTR);
    if (r < 0)
        pyl_os_error(vm, errno, nullptr);
    Value vals[2] = {pyl_int(vm, (int64_t)r), pyl_int(vm, status)};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}

static Value os_execlp(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "execlp() missing required argument 'file'");
    Str *file = arg_str(vm, args_base, 0, "execlp");
    if (nargs < 2)
        pyl_error(vm, EXC_VALUE, "execv() arg 2 must not be empty");
    std::string path(file->data, file->len);
    std::vector<std::string> args;
    args.reserve((size_t)(nargs - 1));
    for (int i = 1; i < nargs; i++) {
        if (!(v_is_ptr(ARG(i)) && v_ptr(ARG(i))->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "execlp() argument %d must be str", i + 1);
        Str *s = (Str *)v_ptr(ARG(i));
        if (memchr(s->data, '\0', s->len))
            pyl_error(vm, EXC_VALUE, "execlp(): embedded null character in argument");
        args.emplace_back(s->data, s->len);
    }
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (std::string &s : args)
        argv.push_back(s.data());
    argv.push_back(nullptr);
    execvp(path.c_str(), argv.data());
    pyl_os_error(vm, errno, file);
}

static Value os_get_blocking(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 1)
        pyl_error(vm, EXC_TYPE, "get_blocking() takes exactly 1 argument (%d given)", nargs);
    // 与 CPython 一致：负数 fd 交给 fcntl，由 EBADF 抛 OSError。
    int64_t fdv;
    if (!v_as_int64(vm, ARG(0), &fdv))
        pyl_error(vm, EXC_TYPE, "get_blocking() fd must be int");
    if (fdv < INT_MIN || fdv > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "get_blocking() fd out of range");
    int fl = fcntl((int)fdv, F_GETFL);
    if (fl < 0)
        pyl_os_error(vm, errno, nullptr);
    return (fl & O_NONBLOCK) ? VAL_FALSE : VAL_TRUE;
}

static Value os_set_blocking(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "set_blocking() takes exactly 2 arguments (%d given)", nargs);
    int64_t fdv;
    if (!v_as_int64(vm, ARG(0), &fdv))
        pyl_error(vm, EXC_TYPE, "set_blocking() fd must be int");
    if (fdv < INT_MIN || fdv > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "set_blocking() fd out of range");
    // maybe-reentrant: pyl_truthy 对自定义对象可执行 __bool__/__len__；fd 为局部 int。
    bool blocking = pyl_truthy(vm, ARG(1));
    int fl = fcntl((int)fdv, F_GETFL);
    if (fl < 0)
        pyl_os_error(vm, errno, nullptr);
    if (blocking)
        fl &= ~O_NONBLOCK;
    else
        fl |= O_NONBLOCK;
    if (fcntl((int)fdv, F_SETFL, fl) < 0)
        pyl_os_error(vm, errno, nullptr);
    return VAL_NONE;
}

static Value os_isatty(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 1)
        pyl_error(vm, EXC_TYPE, "isatty() takes exactly 1 argument (%d given)", nargs);
    int64_t fdv;
    if (!v_as_int64(vm, ARG(0), &fdv))
        pyl_error(vm, EXC_TYPE, "isatty() fd must be int");
    if (fdv < INT_MIN || fdv > INT_MAX)
        pyl_error(vm, EXC_OVERFLOW, "isatty() fd out of range");
    return isatty((int)fdv) == 1 ? VAL_TRUE : VAL_FALSE;
}

static Value os_ttyname(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 1)
        pyl_error(vm, EXC_TYPE, "ttyname() takes exactly 1 argument (%d given)", nargs);
    int fd = os_posix_fd_arg(vm, args_base, 0, "ttyname");
    char buf[4096];
    // ttyname_r 在 glibc/BSD/macOS 上可用；失败返回错误码而非 errno。
    int r = ttyname_r(fd, buf, sizeof(buf));
    if (r != 0)
        pyl_os_error(vm, r, nullptr);
    std::string u8 = narrow_result_u8(std::string(buf));
    return v_ptrv(pyl_str_new(vm, u8.data(), (uint32_t)u8.size(), false));
}

} // namespace

void stdlib_reg_os_posix(VM &vm, Module *os) {
    stdlib_mod_fn(vm, os, "openpty", os_openpty);
    stdlib_mod_fn(vm, os, "forkpty", os_forkpty);
    stdlib_mod_fn(vm, os, "fork", os_fork);
    stdlib_mod_fn(vm, os, "login_tty", os_login_tty);
    stdlib_mod_fn(vm, os, "setsid", os_setsid);
    stdlib_mod_fn(vm, os, "pipe", os_pipe);
    stdlib_mod_fn(vm, os, "_exit", os__exit);
    stdlib_mod_fn(vm, os, "waitpid", os_waitpid);
    stdlib_mod_fn(vm, os, "execlp", os_execlp);
    stdlib_mod_fn(vm, os, "get_blocking", os_get_blocking);
    stdlib_mod_fn(vm, os, "set_blocking", os_set_blocking);
    stdlib_mod_fn(vm, os, "isatty", os_isatty);
    stdlib_mod_fn(vm, os, "ttyname", os_ttyname);

#define OS_POSIX_CONST(x)                                                                                              \
    dict_set_str_internal(vm, ::pyl::root_arg(vm, os->globals), pyl_str_c(vm, #x), pyl_int(vm, (int64_t)(x)))
#ifdef O_NOCTTY
    OS_POSIX_CONST(O_NOCTTY);
#endif
#ifdef O_NONBLOCK
    OS_POSIX_CONST(O_NONBLOCK);
#endif
#ifdef O_CLOEXEC
    OS_POSIX_CONST(O_CLOEXEC);
#endif
#ifdef WNOHANG
    OS_POSIX_CONST(WNOHANG);
#endif
#ifdef WUNTRACED
    OS_POSIX_CONST(WUNTRACED);
#endif
#ifdef WCONTINUED
    OS_POSIX_CONST(WCONTINUED);
#endif
#undef OS_POSIX_CONST
}

} // namespace pyl

#endif // !_WIN32

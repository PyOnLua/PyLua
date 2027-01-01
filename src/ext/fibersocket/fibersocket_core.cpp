// fibersocket_core.cpp — 外置 _fibersocket.pil：面向 Fiber 协作的非阻塞 socket 原生层（ABI v13）
//
// 设计定位：
//   * 原生对象 _fibersocket.Socket 始终以非阻塞模式工作，提供 BSD socket 原语；
//     阻塞/超时/让出由脚本前端 stdlib/fibersocket.pyl 经 fiber._io_wait（或主线程
//     wait_ready 回退）驱动，插件本身不在原生调用内切换 Fiber（ABI 无 Fiber 等待槽）。
//   * 充分使用 ABI v13：
//       - 缓冲区零拷贝：buffer_info / shared_data（发送直读、recv_into 直写、
//         memoryview(sock) 暴露内部接收缓冲视图）、new_bytes_uninit（定长直写）；
//       - 容器直通：new_list_n / list_push / seq_get / dict_next（选项字典遍历）、
//         str_value（选项键转换）、compare（选项边界校验）；
//       - 对象协议钩子：getattr/setattr/delattr/iter/next/len/getitem/setitem/delitem/
//         contains/call/repr/str/bool_val/equal/hash/enter/exit/buffer 全套；
//       - Fiber 协作：green_yield / green_cancelled 在原生长循环中作公平性与取消提示。
//   * v9 错误协议：助手打 pending 后抛出内部 ExtFail，由入口/钩子统一 catch 收口；
//     C++ 异常不穿透 C ABI 边界。
//
// 导出符号：pyl_module__fibersocket（注意模块名 _fibersocket → 双下划线）。

#include "host/pylua_ext.hpp"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <memory>
#include <new>
#include <string>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#define PYL_GNI_LEN_T DWORD
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#define PYL_GNI_LEN_T socklen_t
#endif

#ifndef NI_MAXHOST
#define NI_MAXHOST 1025
#endif
#ifndef SHUT_RD
#define SHUT_RD SD_RECEIVE
#endif
#ifndef SHUT_WR
#define SHUT_WR SD_SEND
#endif
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// ---------------------------------------------------------------- 初始化 / 错误

#ifdef _WIN32
static INIT_ONCE g_wsa_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK wsa_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    WSADATA wd;
    (void)once;
    (void)param;
    (void)ctx;
    return WSAStartup(MAKEWORD(2, 2), &wd) == 0;
}
static int ensure_init(void) { return InitOnceExecuteOnce(&g_wsa_once, wsa_init_cb, NULL, NULL) ? 1 : 0; }
static int last_err(void) { return WSAGetLastError(); }
#else
static int ensure_init(void) { return 1; }
static int last_err(void) { return errno; }
#endif

static int sock_einval(void) {
#ifdef _WIN32
    return WSAEINVAL;
#else
    return EINVAL;
#endif
}
static int sock_ebadf(void) {
#ifdef _WIN32
    return WSAEBADF;
#else
    return EBADF;
#endif
}
static int sock_enotsock(void) {
#ifdef _WIN32
    return WSAENOTSOCK;
#else
    return ENOTSOCK;
#endif
}

static bool would_block_err(int e) {
#ifdef _WIN32
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEALREADY;
#else
    return e == EWOULDBLOCK || e == EAGAIN || e == EINPROGRESS || e == EALREADY;
#endif
}

static bool is_timeout_err(int e) {
#ifdef _WIN32
    return e == WSAETIMEDOUT;
#else
    return e == ETIMEDOUT;
#endif
}

static void close_raw(sock_t s) {
    if (s == SOCK_INVALID)
        return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

static void err_text(int e, char *buf, size_t cap) {
    if (!buf || cap == 0)
        return;
#ifdef _WIN32
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)e, 0, buf,
                             (DWORD)cap, NULL);
    if (n == 0) {
        snprintf(buf, cap, "WinError %lld", (long long)e);
        return;
    }
    while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' '))
        buf[--n] = '\0';
#else
    if (e < 0) {
        const char *s = gai_strerror(e);
        snprintf(buf, cap, "%s", s ? s : "getaddrinfo error");
        return;
    }
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
    const char *m = strerror_r(e, buf, cap);
    if (m && m != buf)
        snprintf(buf, cap, "%s", m);
#else
    if (strerror_r(e, buf, cap) != 0)
        snprintf(buf, cap, "Unknown error %lld", (long long)e);
#endif
#endif
}

// ---- 内部失败信号（pending 已由助手登记，入口/钩子统一 catch） ----
struct ExtFail {};

[[noreturn]] static void fail_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const std::string &msg) {
    api->raise_exception(vm, "builtins", cls, msg.c_str());
    throw ExtFail{};
}

// 构造带 errno/strerror 的 OSError 族实例（经 builtins 类调用，e.errno/e.strerror 可用）。
static pyl_value make_os_exc(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, int err, const char *msg_override) {
    char ebuf[512];
    const char *m = msg_override;
    if (!m) {
        err_text(err, ebuf, sizeof ebuf);
        m = ebuf;
    }
    int e = 0;
    pyl_value c = api->find_global(vm, "builtins", cls, &e);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!e && c != PYL_NONE && c != PYL_UNDEF) {
        pyl_value args[2] = {api->new_int(vm, err), api->new_str(vm, m, strlen(m))};
        if (api->pending(vm))
            return PYL_UNDEF;
        int perr = 0;
        pyl_value ex = api->pcall(vm, c, args, 2, &perr);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (!perr && ex != PYL_UNDEF && ex != PYL_NONE)
            return ex;
    }
    int ee = 0;
    pyl_value ex = api->new_exception(vm, "builtins", cls, m, &ee);
    if (api->pending(vm))
        return PYL_UNDEF;
    return ee ? PYL_UNDEF : ex;
}

[[noreturn]] static void raise_os(const pyl_ApiV1 *api, pyl_vm *vm, int err) {
    const char *cls = would_block_err(err) ? "BlockingIOError" : "OSError";
    pyl_value ex = make_os_exc(api, vm, cls, err, nullptr);
    if (api->pending(vm))
        throw ExtFail{};
    if (ex == PYL_UNDEF || ex == PYL_NONE) {
        api->raise_exception(vm, "builtins", cls, "socket operation failed");
        throw ExtFail{};
    }
    api->raise_value(vm, ex);
    throw ExtFail{};
}

[[noreturn]] static void fail_gai(const pyl_ApiV1 *api, pyl_vm *vm, int rc) {
    char buf[256];
    err_text(rc, buf, sizeof buf);
    char msg[320];
    snprintf(msg, sizeof msg, "getaddrinfo failed: %s", buf);
    pyl_value ex = make_os_exc(api, vm, "OSError", rc, msg);
    if (api->pending(vm))
        throw ExtFail{};
    if (ex == PYL_UNDEF || ex == PYL_NONE) {
        api->raise_exception(vm, "builtins", "OSError", msg);
        throw ExtFail{};
    }
    api->raise_value(vm, ex);
    throw ExtFail{};
}

// ---------------------------------------------------------------- 参数助手

static int64_t need_int(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *fn) {
    int ok = 0;
    int64_t v = api->as_int(vm, api->arg(vm, i), &ok);
    if (api->pending(vm))
        throw ExtFail{};
    if (!ok)
        fail_builtin(api, vm, "TypeError",
                     std::string(fn) + ": argument " + std::to_string(i + 1) + " must be int");
    return v;
}

static int64_t opt_int(const pyl_ApiV1 *api, pyl_vm *vm, int i, int64_t def, const char *fn) {
    pyl_value v = api->arg(vm, i);
    if (api->type(vm, v) == PYL_T_NONE || v == PYL_UNDEF)
        return def;
    return need_int(api, vm, i, fn);
}

static double need_float(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *fn) {
    int ok = 0;
    double v = api->as_float(vm, api->arg(vm, i), &ok);
    if (api->pending(vm))
        throw ExtFail{};
    if (!ok)
        fail_builtin(api, vm, "TypeError",
                     std::string(fn) + ": argument " + std::to_string(i + 1) + " must be a number");
    return v;
}

// 复制 str 值到栈缓冲；拒绝内嵌 NUL 与超长
static void copy_str_value(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, char *out, size_t cap, const char *fn,
                           bool allow_none) {
    int t = api->type(vm, v);
    if (t == PYL_T_NONE || v == PYL_UNDEF) {
        if (!allow_none)
            fail_builtin(api, vm, "TypeError", std::string(fn) + ": host must be str");
        out[0] = '\0';
        return;
    }
    if (t != PYL_T_STR)
        fail_builtin(api, vm, "TypeError", std::string(fn) + ": host must be str");
    size_t n = 0;
    const char *p = api->str_data(vm, v, &n);
    if (api->pending(vm))
        throw ExtFail{};
    if (!p)
        p = "";
    if (n >= cap || (n && memchr(p, 0, n)))
        fail_builtin(api, vm, "ValueError", std::string(fn) + ": host string too long or contains NUL");
    memcpy(out, p, n);
    out[n] = '\0';
}

// 端口值：int（0..65535）或 str（服务名 / 端口串）或 None
static void copy_port_value(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, char *out, size_t cap, const char *fn,
                            bool allow_none) {
    int t = api->type(vm, v);
    if (t == PYL_T_NONE || v == PYL_UNDEF) {
        if (!allow_none)
            fail_builtin(api, vm, "TypeError", std::string(fn) + ": port expected");
        out[0] = '\0';
        return;
    }
    if (t == PYL_T_STR) {
        size_t n = 0;
        const char *p = api->str_data(vm, v, &n);
        if (api->pending(vm))
            throw ExtFail{};
        if (!p)
            p = "";
        if (n >= cap || (n && memchr(p, 0, n)))
            fail_builtin(api, vm, "ValueError", std::string(fn) + ": bad port string");
        memcpy(out, p, n);
        out[n] = '\0';
        return;
    }
    if (t == PYL_T_INT || t == PYL_T_BOOL) {
        int ok = 0;
        int64_t p = api->as_int(vm, v, &ok);
        if (api->pending(vm))
            throw ExtFail{};
        if (!ok || p < 0 || p > 65535)
            fail_builtin(api, vm, "ValueError", std::string(fn) + ": port must be 0..65535");
        snprintf(out, cap, "%lld", (long long)p);
        return;
    }
    fail_builtin(api, vm, "TypeError", std::string(fn) + ": port must be int or str");
}

static void copy_str_arg(const pyl_ApiV1 *api, pyl_vm *vm, int i, char *out, size_t cap, const char *fn,
                         bool allow_none) {
    copy_str_value(api, vm, api->arg(vm, i), out, cap, fn, allow_none);
}

static void copy_port_arg(const pyl_ApiV1 *api, pyl_vm *vm, int i, char *out, size_t cap, const char *fn,
                          bool allow_none) {
    copy_port_value(api, vm, api->arg(vm, i), out, cap, fn, allow_none);
}

// 地址参数：支持 (host, port) 两位置参数，或单个 (host, port[, ...]) 序列（seq_get 直通，ABI v13）
static void read_addr_args(const pyl_ApiV1 *api, pyl_vm *vm, int host_i, int port_i, int nargs, char *host,
                           size_t hcap, char *port, size_t pcap, const char *fn, bool allow_none) {
    if (nargs >= port_i + 1) {
        copy_str_arg(api, vm, host_i, host, hcap, fn, allow_none);
        copy_port_arg(api, vm, port_i, port, pcap, fn, allow_none);
        return;
    }
    pyl_value seq = api->arg(vm, host_i);
    int t = api->type(vm, seq);
    if (nargs < host_i + 1 || (t != PYL_T_LIST && t != PYL_T_TUPLE))
        fail_builtin(api, vm, "TypeError", std::string(fn) + ": expected (host, port) or (host, port) sequence");
    int e1 = 0, e2 = 0;
    pyl_value hv = api->seq_get(vm, seq, 0, &e1);
    if (api->pending(vm))
        throw ExtFail{};
    pyl_value pv = api->seq_get(vm, seq, 1, &e2);
    if (api->pending(vm))
        throw ExtFail{};
    if (e1 || e2)
        fail_builtin(api, vm, "ValueError", std::string(fn) + ": address must have at least 2 items");
    copy_str_value(api, vm, hv, host, hcap, fn, allow_none);
    copy_port_value(api, vm, pv, port, pcap, fn, allow_none);
}

// ---------------------------------------------------------------- Socket 状态

static const size_t kMaxBufSize = 64u * 1024u * 1024u;
static const size_t kTmpReuseMax = 262144u;

struct SocketState {
    sock_t fd = SOCK_INVALID;
    int family = 0;
    int type = 0;
    int proto = 0;
    bool closed = true;
    bool listening = false;
    bool connected = false;
    double timeout = -1.0; // < 0 表示 None（协作式无限等待）；0 非阻塞；> 0 秒
    pylua::MallocPtr<char[]> rx; // 固定容量接收缓冲（不 realloc，memoryview(sock) 指针稳定）
    size_t cap = 0;
    size_t start = 0;
    size_t end = 0;
    pylua::MallocPtr<char[]> tmp_buf; // 可复用临时接收缓冲（避免 recv(65536) 每次 malloc/free）
    size_t tmp_cap = 0;

    ~SocketState() { close_raw(fd); }

    char *ensure_tmp(size_t need) {
        if (tmp_cap < need) {
            pylua::MallocPtr<char[]> nb(static_cast<char *>(malloc(need)));
            if (!nb)
                throw std::bad_alloc();
            tmp_buf = std::move(nb);
            tmp_cap = need;
        }
        return tmp_buf.get();
    }

    void close_now() noexcept {
        close_raw(fd);
        fd = SOCK_INVALID;
        closed = true;
        listening = false;
        tmp_buf.reset();
        tmp_cap = 0;
    }
    size_t rx_avail() const { return end - start; }
    void rx_compact() noexcept {
        if (start > 0) {
            if (end > start)
                memmove(rx.get(), rx.get() + start, end - start);
            end -= start;
            start = 0;
        }
    }
    void rx_clear() noexcept { start = end = 0; }
};

static void chk_open(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, const char *fn) {
    if (!st || st->closed || st->fd == SOCK_INVALID)
        fail_builtin(api, vm, "OSError", std::string(fn) + ": bad file descriptor");
}

static void alloc_rx(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, size_t cap, const char *fn) {
    if (cap == 0 || cap > kMaxBufSize)
        fail_builtin(api, vm, "ValueError", std::string(fn) + ": bufsize out of range");
    // 惰性分配：仅记录容量，首次 recv_into_self 写入时再实际 malloc
    st->rx.reset();
    st->cap = cap;
    st->start = st->end = 0;
}

static void ensure_rx(SocketState *st) {
    if (!st->rx) {
        st->rx.reset(static_cast<char *>(malloc(st->cap)));
        if (!st->rx)
            throw std::bad_alloc();
        st->start = st->end = 0;
    }
}

static bool set_nonblocking(sock_t s) {
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0)
        return false;
    return fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

struct RawFdGuard {
    sock_t fd = SOCK_INVALID;
    RawFdGuard() = default;
    explicit RawFdGuard(sock_t s) : fd(s) {}
    ~RawFdGuard() { close_raw(fd); }
    RawFdGuard(const RawFdGuard &) = delete;
    RawFdGuard &operator=(const RawFdGuard &) = delete;
    sock_t release() {
        sock_t s = fd;
        fd = SOCK_INVALID;
        return s;
    }
};

extern const pyl_obj_hooks FS_SOCKET_HOOKS;

// ---------------------------------------------------------------- 缓冲区零拷贝视图

struct BufRef {
    void *data = nullptr;
    size_t len = 0;
    int readonly = 1;
    int kind = 0;
};

// 先试 shared_data（thread_shared Buffer/Array），再走 buffer_info（bytes/bytearray/memoryview/array/插件缓冲）。
static void get_buf(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, BufRef &out, bool need_write, const char *fn) {
    void *sdata = nullptr;
    size_t slen = 0;
    int swritable = 0;
    if (api->shared_data(vm, v, &sdata, &slen, &swritable)) {
        if (api->pending(vm))
            throw ExtFail{};
        out.data = sdata;
        out.len = slen;
        out.readonly = swritable ? 0 : 1;
        out.kind = PYL_BUF_SHARED;
        if (need_write && out.readonly)
            fail_builtin(api, vm, "TypeError", std::string(fn) + ": buffer is read-only");
        return;
    }
    if (api->pending(vm))
        throw ExtFail{};
    pyl_buffer_info bi{};
    int berr = 0;
    int ok = api->buffer_info(vm, v, &bi, &berr);
    if (api->pending(vm))
        throw ExtFail{};
    if (!ok || berr)
        fail_builtin(api, vm, "TypeError", std::string(fn) + ": object does not support buffer protocol");
    out.data = bi.data;
    out.len = bi.len;
    out.readonly = bi.readonly ? 1 : 0;
    out.kind = bi.kind;
    if (need_write && out.readonly)
        fail_builtin(api, vm, "TypeError", std::string(fn) + ": buffer is read-only");
}

// ---------------------------------------------------------------- 地址解析

struct AddrInfoFree {
    void operator()(struct addrinfo *p) const noexcept {
        if (p)
            freeaddrinfo(p);
    }
};
using AddrInfoPtr = std::unique_ptr<struct addrinfo, AddrInfoFree>;

static bool format_addr(const struct sockaddr *sa, socklen_t sl, char *host, size_t hcap, int &port) {
    if (sa && sa->sa_family == AF_INET && sl >= (socklen_t)sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *sin = reinterpret_cast<const struct sockaddr_in *>(sa);
        if (inet_ntop(AF_INET, &sin->sin_addr, host, (socklen_t)hcap)) {
            port = (int)ntohs(sin->sin_port);
            return true;
        }
    } else if (sa && sa->sa_family == AF_INET6 && sl >= (socklen_t)sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *sin6 = reinterpret_cast<const struct sockaddr_in6 *>(sa);
        if (sin6->sin6_scope_id == 0 && inet_ntop(AF_INET6, &sin6->sin6_addr, host, (socklen_t)hcap)) {
            port = (int)ntohs(sin6->sin6_port);
            return true;
        }
    }
    char serv[32];
    int rc = getnameinfo(sa, sl, host, (PYL_GNI_LEN_T)hcap, serv, (PYL_GNI_LEN_T)sizeof serv,
                         NI_NUMERICHOST | NI_NUMERICSERV);
    if (rc != 0)
        return false;
    port = atoi(serv);
    return true;
}

struct GaiBlockingCtx {
    const char *host;
    const char *port;
    const struct addrinfo *hints;
    struct addrinfo *res;
    int rc;
};

static int gai_blocking_cb(void *ud) {
    GaiBlockingCtx *ctx = static_cast<GaiBlockingCtx *>(ud);
    ctx->rc = getaddrinfo(ctx->host, ctx->port, ctx->hints, &ctx->res);
    return 0;
}

static int gai_coop(const pyl_ApiV1 *api, pyl_vm *vm, const char *host, const char *port,
                    const struct addrinfo *hints, struct addrinfo **out_res) {
    *out_res = nullptr;
    if (host && *host && !(hints->ai_flags & AI_CANONNAME)) {
        struct addrinfo num_hints = *hints;
        num_hints.ai_flags |= AI_NUMERICHOST;
        struct addrinfo *num_res = nullptr;
        if (getaddrinfo(host, port, &num_hints, &num_res) == 0 && num_res) {
            *out_res = num_res;
            return 0;
        }
    }
    GaiBlockingCtx ctx{host, port, hints, nullptr, 0};
    int berr = 0;
    if (api->blocking_call(vm, gai_blocking_cb, &ctx, &berr) == 0 && !berr) {
        *out_res = ctx.res;
        return ctx.rc;
    }
    if (api->pending(vm))
        throw ExtFail{};
    return getaddrinfo(host, port, hints, out_res);
}

static bool parse_numeric_port(const char *port, uint16_t &out_port) {
    if (!port || !*port)
        return false;
    uint32_t v = 0;
    for (const char *p = port; *p; ++p) {
        if (*p < '0' || *p > '9')
            return false;
        v = v * 10u + (uint32_t)(*p - '0');
        if (v > 65535u)
            return false;
    }
    out_port = (uint16_t)v;
    return true;
}

static void resolve_target(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, const char *host, const char *port,
                           bool passive, struct sockaddr_storage &out, socklen_t &outlen, const char *fn) {
    int fam = st ? st->family : AF_UNSPEC;
    if (!host || !*host) {
        if (!passive)
            fail_builtin(api, vm, "ValueError", std::string(fn) + ": empty host");
        host = NULL;
    }
    if (!port || !*port) {
        if (!passive)
            fail_builtin(api, vm, "ValueError", std::string(fn) + ": empty port");
        port = NULL;
    }
    uint16_t num_port = 0;
    if (host && port && parse_numeric_port(port, num_port)) {
        if (fam == AF_INET || fam == AF_UNSPEC) {
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof sin);
            if (inet_pton(AF_INET, host, &sin.sin_addr) == 1) {
                sin.sin_family = AF_INET;
                sin.sin_port = htons(num_port);
                memcpy(&out, &sin, sizeof sin);
                outlen = (socklen_t)sizeof sin;
                return;
            }
        }
        if (fam == AF_INET6 || fam == AF_UNSPEC) {
            struct sockaddr_in6 sin6;
            memset(&sin6, 0, sizeof sin6);
            if (inet_pton(AF_INET6, host, &sin6.sin6_addr) == 1) {
                sin6.sin6_family = AF_INET6;
                sin6.sin6_port = htons(num_port);
                memcpy(&out, &sin6, sizeof sin6);
                outlen = (socklen_t)sizeof sin6;
                return;
            }
        }
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = (fam == AF_INET6) ? AF_INET6 : ((fam == AF_INET) ? AF_INET : AF_UNSPEC);
    hints.ai_socktype = (st && st->type) ? st->type : SOCK_STREAM;
    hints.ai_protocol = st ? st->proto : 0;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    struct addrinfo *raw = NULL;
    int rc = gai_coop(api, vm, host, port, &hints, &raw);
    AddrInfoPtr res(raw);
    if (rc != 0 || !res)
        fail_gai(api, vm, rc ? rc : sock_einval());
    for (struct addrinfo *p = res.get(); p; p = p->ai_next) {
        if (p->ai_addr && p->ai_addrlen > 0 && p->ai_addrlen <= (socklen_t)sizeof out) {
            memcpy(&out, p->ai_addr, p->ai_addrlen);
            outlen = (socklen_t)p->ai_addrlen;
            return;
        }
    }
    fail_gai(api, vm, sock_einval());
}

static void push_val(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value list, pyl_value v) {
    if (api->pending(vm))
        throw ExtFail{};
    if (list == PYL_UNDEF || v == PYL_UNDEF) {
        if (!api->pending(vm))
            api->raise(vm, "_fibersocket: allocation failed");
        throw ExtFail{};
    }
    if (api->list_push(vm, list, v) != 0 || api->pending(vm))
        throw ExtFail{};
}

// [host, port]
static pyl_value addr_pair_list(const pyl_ApiV1 *api, pyl_vm *vm, sock_t s, int peer, const char *fn) {
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    memset(&ss, 0, sizeof ss);
    int rc = peer ? getpeername(s, (struct sockaddr *)&ss, &sl) : getsockname(s, (struct sockaddr *)&ss, &sl);
    if (rc != 0)
        raise_os(api, vm, last_err());
    char host[256];
    int port = 0;
    if (!format_addr((struct sockaddr *)&ss, sl, host, sizeof host, port)) {
        int e = last_err();
        raise_os(api, vm, e ? e : sock_einval());
    }
    pyl_value out = api->new_list_n(vm, 2);
    if (api->pending(vm) || out == PYL_UNDEF)
        throw ExtFail{};
    push_val(api, vm, out, api->new_str(vm, host, strlen(host)));
    push_val(api, vm, out, api->new_int(vm, port));
    return out;
}

static void fill_addr_list(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value list, const struct sockaddr *sa,
                           socklen_t sl) {
    char host[256];
    int port = 0;
    host[0] = '\0';
    if (!format_addr(sa, sl, host, sizeof host, port)) {
        host[0] = '\0';
        port = 0;
    }
    push_val(api, vm, list, api->new_str(vm, host, strlen(host)));
    push_val(api, vm, list, api->new_int(vm, port));
}

// ---------------------------------------------------------------- Socket 对象方法

static int64_t do_send_buf(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, const BufRef &b, int flags,
                           const char *fn) {
    (void)fn;
    if (b.len == 0)
        return 0;
#ifdef _WIN32
    int chunk = b.len > (size_t)INT_MAX ? INT_MAX : (int)b.len;
    int sent = send(st->fd, static_cast<const char *>(b.data), chunk, flags);
#else
    ssize_t sent = send(st->fd, b.data, b.len, flags | MSG_NOSIGNAL);
#endif
    if (sent < 0)
        raise_os(api, vm, last_err());
    return (int64_t)sent;
}

static int64_t do_send_arg(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, pyl_value data, int flags,
                           const char *fn) {
    chk_open(api, vm, st, fn);
    BufRef b;
    get_buf(api, vm, data, b, false, fn);
    return do_send_buf(api, vm, st, b, flags, fn);
}

static void apply_timeout_value(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, pyl_value v) {
    int t = api->type(vm, v);
    if (t == PYL_T_NONE || v == PYL_UNDEF) {
        st->timeout = -1.0;
        return;
    }
    if (t != PYL_T_INT && t != PYL_T_FLOAT && t != PYL_T_BOOL)
        fail_builtin(api, vm, "TypeError", "timeout must be a number or None");
    int ok = 0;
    double d = api->as_float(vm, v, &ok);
    if (api->pending(vm))
        throw ExtFail{};
    if (!ok)
        fail_builtin(api, vm, "TypeError", "timeout must be a number or None");
    if (!(d >= 0.0) || d != d)
        fail_builtin(api, vm, "ValueError", "Timeout value out of range");
    st->timeout = d;
}

struct NamedOpt {
    const char *name;
    int level;
    int opt;
    int kind; // 0 = int 选项；1 = timeout；2 = blocking；9 = 只读 error
};

static const NamedOpt kOpts[] = {
    {"reuseaddr", SOL_SOCKET, SO_REUSEADDR, 0},
    {"keepalive", SOL_SOCKET, SO_KEEPALIVE, 0},
    {"broadcast", SOL_SOCKET, SO_BROADCAST, 0},
    {"sndbuf", SOL_SOCKET, SO_SNDBUF, 0},
    {"rcvbuf", SOL_SOCKET, SO_RCVBUF, 0},
    {"error", SOL_SOCKET, SO_ERROR, 9},
    {"nodelay", IPPROTO_TCP, TCP_NODELAY, 0},
#ifdef IPV6_V6ONLY
    {"v6only", IPPROTO_IPV6, IPV6_V6ONLY, 0},
#else
    {"v6only", IPPROTO_IPV6, 27, 0},
#endif
    {"timeout", 0, 0, 1},
    {"blocking", 0, 0, 2},
};

static const NamedOpt *find_opt(const char *name) {
    for (size_t i = 0; i < sizeof(kOpts) / sizeof(kOpts[0]); i++)
        if (!strcmp(kOpts[i].name, name))
            return &kOpts[i];
    return nullptr;
}

static int getsockopt_int(const pyl_ApiV1 *api, pyl_vm *vm, sock_t s, int level, int opt, const char *fn) {
    int v = 0;
    socklen_t n = (socklen_t)sizeof v;
    if (getsockopt(s, level, opt, (char *)&v, &n) != 0)
        raise_os(api, vm, last_err());
    (void)fn;
    return v;
}

static void option_set_named(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, const char *name, pyl_value val,
                             const char *fn) {
    chk_open(api, vm, st, fn);
    const NamedOpt *o = find_opt(name);
    if (!o)
        fail_builtin(api, vm, "KeyError", name);
    if (o->kind == 1) {
        apply_timeout_value(api, vm, st, val);
        return;
    }
    if (o->kind == 2) {
        int terr = 0;
        int b = api->truth(vm, val, &terr);
        if (api->pending(vm))
            throw ExtFail{};
        if (terr)
            fail_builtin(api, vm, "TypeError", std::string(fn) + ": cannot convert option value to bool");
        st->timeout = b ? -1.0 : 0.0;
        return;
    }
    if (o->kind == 9)
        fail_builtin(api, vm, "TypeError", std::string(fn) + ": option 'error' is read-only");
    int ok = 0;
    int64_t iv64 = api->as_int(vm, val, &ok);
    if (api->pending(vm))
        throw ExtFail{};
    if (!ok)
        fail_builtin(api, vm, "TypeError", std::string(fn) + ": option value must be int");
    if (!strcmp(name, "sndbuf") || !strcmp(name, "rcvbuf")) {
        pyl_value zero = api->new_int(vm, 0);
        int cerr = 0;
        int ge = api->compare(vm, val, zero, PYL_CMP_GE, &cerr);
        if (api->pending(vm))
            throw ExtFail{};
        if (cerr || !ge)
            fail_builtin(api, vm, "ValueError", std::string(fn) + ": buffer size must be >= 0");
    }
    int iv = (int)iv64;
    if (setsockopt(st->fd, o->level, o->opt, (const char *)&iv, (socklen_t)sizeof iv) != 0)
        raise_os(api, vm, last_err());
}

static pyl_value option_get_named(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, const char *name, bool *found,
                                  const char *fn) {
    *found = false;
    const NamedOpt *o = find_opt(name);
    if (!o)
        return PYL_NONE;
    *found = true;
    if (o->kind == 1) {
        if (st->timeout < 0.0)
            return PYL_NONE;
        return api->new_float(st->timeout);
    }
    if (o->kind == 2)
        return st->timeout < 0.0 ? PYL_TRUE : PYL_FALSE;
    chk_open(api, vm, st, fn);
    return api->new_int(vm, getsockopt_int(api, vm, st->fd, o->level, o->opt, fn));
}

static void option_del_named(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, const char *name, bool *found,
                             const char *fn) {
    *found = false;
    const NamedOpt *o = find_opt(name);
    if (!o)
        return;
    *found = true;
    if (o->kind == 1 || o->kind == 2) {
        st->timeout = -1.0;
        return;
    }
    chk_open(api, vm, st, fn);
    int iv = 0;
    if (setsockopt(st->fd, o->level, o->opt, (const char *)&iv, (socklen_t)sizeof iv) != 0)
        raise_os(api, vm, last_err());
}

// 把 dict 选项逐个应用到 Socket（DictCursor 走 ABI v13 dict_next，零迭代器分配）
static void apply_options_state(const pyl_ApiV1 *api, pyl_vm *vm, SocketState *st, pyl_value opts, const char *fn,
                                bool skip_bufsize = false) {
    if (api->type(vm, opts) != PYL_T_DICT)
        fail_builtin(api, vm, "TypeError", std::string(fn) + ": options must be a dict");
    pylua::DictCursor cur(api, vm, opts);
    pyl_value k = PYL_NONE;
    pyl_value v = PYL_NONE;
    size_t n = 0;
    while (cur.next(&k, &v)) {
        if (api->pending(vm))
            throw ExtFail{};
        int err = 0;
        pyl_value ks = api->str_value(vm, k, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (err || api->type(vm, ks) != PYL_T_STR)
            fail_builtin(api, vm, "TypeError", std::string(fn) + ": option name must be str");
        size_t kn = 0;
        const char *kp = api->str_data(vm, ks, &kn);
        if (api->pending(vm))
            throw ExtFail{};
        if (!kp)
            kp = "";
        if (kn >= 64)
            fail_builtin(api, vm, "KeyError", std::string(kp, kn));
        char name[64];
        memcpy(name, kp, kn);
        name[kn] = '\0';
        if (skip_bufsize && !strcmp(name, "bufsize"))
            continue;
        option_set_named(api, vm, st, name, v, fn);
        if ((++n & 63) == 0) {
            if (api->green_cancelled(vm))
                fail_builtin(api, vm, "RuntimeError", "fiber cancelled");
            api->green_yield(vm);
        }
    }
    if (cur.error()) {
        if (!api->pending(vm))
            api->raise(vm, "%s: cannot iterate options", fn);
        throw ExtFail{};
    }
}

static pyl_value wrap_state(const pyl_ApiV1 *api, pyl_vm *vm, std::unique_ptr<SocketState> &st) {
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &FS_SOCKET_HOOKS, st, &box))
        throw ExtFail{};
    return box;
}

static pyl_value wrap_fd(const pyl_ApiV1 *api, pyl_vm *vm, sock_t fd, int family, int type, int proto, size_t cap) {
    auto st = std::make_unique<SocketState>();
    st->fd = fd;
    st->family = family;
    st->type = type;
    st->proto = proto;
    st->closed = false;
    st->timeout = -1.0;
    if (!set_nonblocking(fd))
        raise_os(api, vm, last_err());
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    alloc_rx(api, vm, st.get(), cap, "Socket");
    return wrap_state(api, vm, st);
}

#define FS_ARG0(api, vm) api->arg(vm, 0)

static pyl_value m_fileno(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    return api->new_int(vm, (st && !st->closed && st->fd != SOCK_INVALID) ? (int64_t)(intptr_t)st->fd : -1);
}

static pyl_value m_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)api;
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    if (st) {
        st->close_now();
        st->rx_clear();
    }
    return PYL_NONE;
}

static pyl_value m_detach(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "detach");
    int64_t fd = (int64_t)(intptr_t)st->fd;
    st->fd = SOCK_INVALID;
    st->closed = true;
    st->listening = false;
    st->rx_clear();
    st->tmp_buf.reset();
    st->tmp_cap = 0;
    return api->new_int(vm, fd);
}

static pyl_value m_shutdown(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "shutdown");
    if (nargs < 1)
        fail_builtin(api, vm, "TypeError", "shutdown(how) missing argument");
    int64_t how = need_int(api, vm, 0, "shutdown");
    if (shutdown(st->fd, (int)how) != 0)
        raise_os(api, vm, last_err());
    return PYL_NONE;
}

static pyl_value m_bind(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "bind");
    char host[256], port[32];
    read_addr_args(api, vm, 0, 1, nargs, host, sizeof host, port, sizeof port, "bind", true);
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    memset(&ss, 0, sizeof ss);
    resolve_target(api, vm, st, host, port, true, ss, sl, "bind");
    if (bind(st->fd, (struct sockaddr *)&ss, sl) != 0)
        raise_os(api, vm, last_err());
    return PYL_NONE;
}

static pyl_value m_listen(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "listen");
    int64_t backlog = nargs >= 1 ? need_int(api, vm, 0, "listen") : 128;
    if (backlog < 0)
        backlog = 0;
    if (backlog > INT_MAX)
        backlog = INT_MAX;
    if (listen(st->fd, (int)backlog) != 0)
        raise_os(api, vm, last_err());
    st->listening = true;
    return PYL_NONE;
}

static pyl_value m_accept(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "accept");
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    memset(&ss, 0, sizeof ss);
    sock_t c = accept(st->fd, (struct sockaddr *)&ss, &sl);
    if (c == SOCK_INVALID)
        raise_os(api, vm, last_err());
    RawFdGuard guard(c);
    if (!set_nonblocking(c))
        raise_os(api, vm, last_err());
    int fam = st->family;
    if (ss.ss_family == AF_INET || ss.ss_family == AF_INET6)
        fam = ss.ss_family;
    char host[256];
    int port = 0;
    if (!format_addr((struct sockaddr *)&ss, sl, host, sizeof host, port)) {
        int e = last_err();
        raise_os(api, vm, e ? e : sock_einval());
    }
    auto ns = std::make_unique<SocketState>();
    ns->fd = guard.release();
    ns->family = fam;
    ns->type = st->type;
    ns->proto = st->proto;
    ns->closed = false;
    ns->connected = true;
    ns->timeout = -1.0;
    alloc_rx(api, vm, ns.get(), st->cap, "accept");
    pyl_value box = wrap_state(api, vm, ns);
    pyl_value out = api->new_list_n(vm, 3);
    if (api->pending(vm) || out == PYL_UNDEF)
        throw ExtFail{};
    push_val(api, vm, out, box);
    push_val(api, vm, out, api->new_str(vm, host, strlen(host)));
    push_val(api, vm, out, api->new_int(vm, port));
    return out;
}

static pyl_value m_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "connect");
    char host[256], port[32];
    read_addr_args(api, vm, 0, 1, nargs, host, sizeof host, port, sizeof port, "connect", false);
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    memset(&ss, 0, sizeof ss);
    resolve_target(api, vm, st, host, port, false, ss, sl, "connect");
    if (connect(st->fd, (struct sockaddr *)&ss, sl) != 0) {
        int e = last_err();
#ifdef _WIN32
        if (e == WSAEISCONN) {
            st->connected = true;
            return PYL_NONE;
        }
#else
        if (e == EISCONN) {
            st->connected = true;
            return PYL_NONE;
        }
#endif
        raise_os(api, vm, e);
    }
    st->connected = true;
    return PYL_NONE;
}

static pyl_value m_connect_result(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "connect_result");
    int v = 0;
    socklen_t n = (socklen_t)sizeof v;
    if (getsockopt(st->fd, SOL_SOCKET, SO_ERROR, (char *)&v, &n) != 0)
        raise_os(api, vm, last_err());
    if (v == 0)
        st->connected = true;
    return api->new_int(vm, v);
}

static pyl_value m_send(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    if (nargs < 1)
        fail_builtin(api, vm, "TypeError", "send(data[, flags]) missing data");
    int flags = nargs >= 2 ? (int)need_int(api, vm, 1, "send") : 0;
    int64_t sent = do_send_arg(api, vm, st, api->arg(vm, 0), flags, "send");
    return api->new_int(vm, sent);
}

static pyl_value m_sendto(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    if (nargs < 2)
        fail_builtin(api, vm, "TypeError", "sendto(data, host, port[, flags]) or sendto(data, (host, port))");
    chk_open(api, vm, st, "sendto");
    char host[256], port[32];
    int flags = 0;
    if (nargs >= 3) {
        copy_str_arg(api, vm, 1, host, sizeof host, "sendto", false);
        copy_port_arg(api, vm, 2, port, sizeof port, "sendto", false);
        flags = nargs >= 4 ? (int)need_int(api, vm, 3, "sendto") : 0;
    } else {
        read_addr_args(api, vm, 1, 2, nargs, host, sizeof host, port, sizeof port, "sendto", false);
    }
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    memset(&ss, 0, sizeof ss);
    resolve_target(api, vm, st, host, port, false, ss, sl, "sendto");
    BufRef b;
    get_buf(api, vm, api->arg(vm, 0), b, false, "sendto");
    if (b.len == 0)
        return api->new_int(vm, 0);
#ifdef _WIN32
    int chunk = b.len > (size_t)INT_MAX ? INT_MAX : (int)b.len;
    int sent = sendto(st->fd, static_cast<const char *>(b.data), chunk, flags, (struct sockaddr *)&ss, sl);
#else
    ssize_t sent = sendto(st->fd, b.data, b.len, flags | MSG_NOSIGNAL, (struct sockaddr *)&ss, sl);
#endif
    if (sent < 0)
        raise_os(api, vm, last_err());
    return api->new_int(vm, (int64_t)sent);
}

static pyl_value m_recv(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "recv");
    int64_t want = nargs >= 1 ? need_int(api, vm, 0, "recv") : 65536;
    int flags = nargs >= 2 ? (int)need_int(api, vm, 1, "recv") : 0;
    if (want < 0 || want > (int64_t)kMaxBufSize)
        fail_builtin(api, vm, "ValueError", "recv: bad size");
    char stackbuf[8192];
    pylua::MallocPtr<char[]> heap;
    char *buf = stackbuf;
    if (want > (int64_t)sizeof stackbuf) {
        if ((size_t)want <= kTmpReuseMax) {
            buf = st->ensure_tmp((size_t)want);
        } else {
            heap.reset(static_cast<char *>(malloc((size_t)want)));
            if (!heap)
                throw std::bad_alloc();
            buf = heap.get();
        }
    }
#ifdef _WIN32
    int got = recv(st->fd, buf, (int)want, flags);
#else
    ssize_t got = recv(st->fd, buf, (size_t)want, flags);
#endif
    if (got < 0)
        raise_os(api, vm, last_err());
    pyl_value out = api->new_bytes(vm, buf, (size_t)got);
    if (api->pending(vm) || out == PYL_UNDEF)
        throw ExtFail{};
    return out;
}

static pyl_value m_recv_into(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "recv_into");
    if (nargs < 1)
        fail_builtin(api, vm, "TypeError", "recv_into(buffer[, nbytes[, flags]])");
    int64_t nbytes = nargs >= 2 ? need_int(api, vm, 1, "recv_into") : 0;
    int flags = nargs >= 3 ? (int)need_int(api, vm, 2, "recv_into") : 0;
    BufRef b;
    get_buf(api, vm, api->arg(vm, 0), b, true, "recv_into");
    if (nbytes < 0 || (size_t)nbytes > b.len)
        fail_builtin(api, vm, "ValueError", "recv_into: bad nbytes");
    size_t want = nbytes == 0 ? b.len : (size_t)nbytes;
    if (want == 0)
        return api->new_int(vm, 0);
#ifdef _WIN32
    int got = recv(st->fd, static_cast<char *>(b.data), want > (size_t)INT_MAX ? INT_MAX : (int)want, flags);
#else
    ssize_t got = recv(st->fd, b.data, want, flags);
#endif
    if (got < 0)
        raise_os(api, vm, last_err());
    return api->new_int(vm, (int64_t)got);
}

static pyl_value m_recvfrom(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "recvfrom");
    int64_t want = nargs >= 1 ? need_int(api, vm, 0, "recvfrom") : 65536;
    int flags = nargs >= 2 ? (int)need_int(api, vm, 1, "recvfrom") : 0;
    if (want < 0 || want > (int64_t)kMaxBufSize)
        fail_builtin(api, vm, "ValueError", "recvfrom: bad size");
    char stackbuf[8192];
    pylua::MallocPtr<char[]> heap;
    char *buf = stackbuf;
    if (want > (int64_t)sizeof stackbuf) {
        if ((size_t)want <= kTmpReuseMax) {
            buf = st->ensure_tmp((size_t)want);
        } else {
            heap.reset(static_cast<char *>(malloc((size_t)want)));
            if (!heap)
                throw std::bad_alloc();
            buf = heap.get();
        }
    }
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    memset(&ss, 0, sizeof ss);
#ifdef _WIN32
    int got = recvfrom(st->fd, buf, want > (int64_t)INT_MAX ? INT_MAX : (int)want, flags,
                       (struct sockaddr *)&ss, &sl);
#else
    ssize_t got = recvfrom(st->fd, buf, (size_t)want, flags, (struct sockaddr *)&ss, &sl);
#endif
    if (got < 0)
        raise_os(api, vm, last_err());
    pyl_value data = api->new_bytes(vm, buf, (size_t)got);
    if (api->pending(vm) || data == PYL_UNDEF)
        throw ExtFail{};
    pyl_value out = api->new_list_n(vm, 3);
    if (api->pending(vm) || out == PYL_UNDEF)
        throw ExtFail{};
    push_val(api, vm, out, data);
    fill_addr_list(api, vm, out, (struct sockaddr *)&ss, sl);
    return out;
}

static pyl_value m_recvfrom_into(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "recvfrom_into");
    if (nargs < 1)
        fail_builtin(api, vm, "TypeError", "recvfrom_into(buffer[, nbytes[, flags]])");
    int64_t nbytes = nargs >= 2 ? need_int(api, vm, 1, "recvfrom_into") : 0;
    int flags = nargs >= 3 ? (int)need_int(api, vm, 2, "recvfrom_into") : 0;
    BufRef b;
    get_buf(api, vm, api->arg(vm, 0), b, true, "recvfrom_into");
    if (nbytes < 0 || (size_t)nbytes > b.len)
        fail_builtin(api, vm, "ValueError", "recvfrom_into: bad nbytes");
    size_t want = nbytes == 0 ? b.len : (size_t)nbytes;
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    memset(&ss, 0, sizeof ss);
    int64_t got = 0;
    if (want > 0) {
#ifdef _WIN32
        int g = recvfrom(st->fd, static_cast<char *>(b.data), want > (size_t)INT_MAX ? INT_MAX : (int)want, flags,
                         (struct sockaddr *)&ss, &sl);
#else
        ssize_t g = recvfrom(st->fd, b.data, want, flags, (struct sockaddr *)&ss, &sl);
#endif
        if (g < 0)
            raise_os(api, vm, last_err());
        got = (int64_t)g;
    }
    pyl_value out = api->new_list_n(vm, 3);
    if (api->pending(vm) || out == PYL_UNDEF)
        throw ExtFail{};
    push_val(api, vm, out, api->new_int(vm, got));
    fill_addr_list(api, vm, out, (struct sockaddr *)&ss, sl);
    return out;
}

// 追加式接收进内部缓冲（不 realloc；满了报 BufferError；返回本次 recv 字节数）
static pyl_value m_recv_into_self(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                  void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "recv_into_self");
    int64_t nbytes = nargs >= 1 ? need_int(api, vm, 0, "recv_into_self") : 0;
    int flags = nargs >= 2 ? (int)need_int(api, vm, 1, "recv_into_self") : 0;
    if (nbytes < 0)
        fail_builtin(api, vm, "ValueError", "recv_into_self: bad size");
    ensure_rx(st);
    size_t tail = st->cap - st->end;
    if (st->start > 0 &&
        (tail == 0 || (nbytes > 0 && (size_t)nbytes > tail) || (nbytes == 0 && tail < st->cap / 2)))
        st->rx_compact();
    size_t free_space = st->cap - st->end;
    if (free_space == 0)
        fail_builtin(api, vm, "BufferError", "receive buffer is full");
    size_t want = nbytes == 0 ? free_space : (size_t)nbytes;
    if (want > free_space)
        want = free_space;
    char *dst = st->rx.get() + st->end;
#ifdef _WIN32
    int got = recv(st->fd, dst, want > (size_t)INT_MAX ? INT_MAX : (int)want, flags);
#else
    ssize_t got = recv(st->fd, dst, want, flags);
#endif
    if (got < 0)
        raise_os(api, vm, last_err());
    st->end += (size_t)got;
    return api->new_int(vm, (int64_t)got);
}

static pyl_value m_rx_take(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    if (!st)
        return api->new_bytes(vm, "", 0);
    int64_t n = nargs >= 1 ? need_int(api, vm, 0, "rx_take") : 0;
    if (n < 0)
        fail_builtin(api, vm, "ValueError", "rx_take: negative size");
    size_t avail = st->rx_avail();
    size_t take = (n == 0 || (size_t)n > avail) ? avail : (size_t)n;
    if (take == 0)
        return api->new_bytes(vm, "", 0);
    // ABI v13 new_bytes_uninit：已知长度，直接拷贝不零初始化
    void *dst = nullptr;
    pyl_value out = api->new_bytes_uninit(vm, take, &dst);
    if (api->pending(vm) || out == PYL_UNDEF)
        throw ExtFail{};
    if (dst && take)
        memcpy(dst, st->rx.get() + st->start, take);
    st->start += take;
    if (st->start == st->end)
        st->rx_clear();
    return out;
}

static pyl_value m_rx_clear(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)api;
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    if (st)
        st->rx_clear();
    return PYL_NONE;
}

static pyl_value m_setsockopt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "setsockopt");
    if (nargs < 3)
        fail_builtin(api, vm, "TypeError", "setsockopt(level, optname, value)");
    int level = (int)need_int(api, vm, 0, "setsockopt");
    int opt = (int)need_int(api, vm, 1, "setsockopt");
    pyl_value val = api->arg(vm, 2);
    int ok = 0;
    int64_t iv64 = api->as_int(vm, val, &ok);
    if (api->pending(vm))
        throw ExtFail{};
    if (ok) {
        int iv = (int)iv64;
        if (setsockopt(st->fd, level, opt, (const char *)&iv, (socklen_t)sizeof iv) != 0)
            raise_os(api, vm, last_err());
        return PYL_NONE;
    }
    // 非整数：按缓冲区对象（bytes/bytearray/memoryview/array/共享区）原样传给 setsockopt
    BufRef b;
    get_buf(api, vm, val, b, false, "setsockopt");
    if (b.len > (size_t)INT_MAX)
        fail_builtin(api, vm, "OverflowError", "setsockopt buffer too large");
    if (setsockopt(st->fd, level, opt, static_cast<const char *>(b.data), (socklen_t)b.len) != 0)
        raise_os(api, vm, last_err());
    return PYL_NONE;
}

static pyl_value m_getsockopt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "getsockopt");
    if (nargs < 2)
        fail_builtin(api, vm, "TypeError", "getsockopt(level, optname[, buflen])");
    int level = (int)need_int(api, vm, 0, "getsockopt");
    int opt = (int)need_int(api, vm, 1, "getsockopt");
    int64_t buflen = nargs >= 3 ? need_int(api, vm, 2, "getsockopt") : 4;
    if (buflen <= 0 || buflen > 4096)
        fail_builtin(api, vm, "ValueError", "getsockopt: bad buflen");
    if (buflen <= 4) {
        int v = 0;
        socklen_t n = (socklen_t)sizeof v;
        if (getsockopt(st->fd, level, opt, (char *)&v, &n) != 0)
            raise_os(api, vm, last_err());
        return api->new_int(vm, v);
    }
    char buf[4096];
    socklen_t n = (socklen_t)buflen;
    if (getsockopt(st->fd, level, opt, buf, &n) != 0)
        raise_os(api, vm, last_err());
    pyl_value out = api->new_bytes(vm, buf, (size_t)n);
    if (api->pending(vm) || out == PYL_UNDEF)
        throw ExtFail{};
    return out;
}

static pyl_value m_getsockname(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "getsockname");
    return addr_pair_list(api, vm, st->fd, 0, "getsockname");
}

static pyl_value m_getpeername(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "getpeername");
    return addr_pair_list(api, vm, st->fd, 1, "getpeername");
}

static pyl_value m_apply(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    chk_open(api, vm, st, "apply");
    if (nargs < 1)
        fail_builtin(api, vm, "TypeError", "apply(options: dict)");
    apply_options_state(api, vm, st, api->arg(vm, 0), "apply");
    return PYL_NONE;
}

static pyl_value m_stats(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(user);
    pyl_value d = api->new_dict(vm);
    if (api->pending(vm) || d == PYL_UNDEF)
        throw ExtFail{};
    pyl_value keys[6] = {
        api->new_str(vm, "fd", 2),         api->new_str(vm, "family", 6), api->new_str(vm, "type", 4),
        api->new_str(vm, "closed", 6),     api->new_str(vm, "rx_len", 6), api->new_str(vm, "bufsize", 7),
    };
    if (api->pending(vm))
        throw ExtFail{};
    pyl_value vals[6] = {
        api->new_int(vm, (st && !st->closed && st->fd != SOCK_INVALID) ? (int64_t)(intptr_t)st->fd : -1),
        api->new_int(vm, st ? st->family : 0),
        api->new_int(vm, st ? st->type : 0),
        api->new_int(vm, (!st || st->closed) ? 1 : 0),
        api->new_int(vm, st ? (int64_t)st->rx_avail() : 0),
        api->new_int(vm, st ? (int64_t)st->cap : 0),
    };
    if (api->pending(vm))
        throw ExtFail{};
    for (int i = 0; i < 6; i++) {
        if (api->dict_set(vm, d, keys[i], vals[i]) != 0 || api->pending(vm))
            throw ExtFail{};
    }
    return d;
}

// ---------------------------------------------------------------- 对象协议钩子

// 方法入口统一异常收口（ExtFail → 已登记 pending；bad_alloc/其它 → 转 pending/ RuntimeError）
template <pyl_value (*Fn)(const pyl_ApiV1 *, pyl_vm *, uint32_t, int, pyl_kw *, void *)>
static pyl_value guarded_method(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    try {
        return Fn(api, vm, ab, nargs, kw, user);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped plugin method");
        return PYL_UNDEF;
    }
}

static pyl_value h_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    SocketState *st = static_cast<SocketState *>(self);
    try {
        if (!st || !name) {
            *err = 1;
            return PYL_NONE;
        }
        pyl_cfun_t mfn = nullptr;
        switch (name[0]) {
        case 'a':
            if (!strcmp(name, "accept"))
                mfn = guarded_method<m_accept>;
            else if (!strcmp(name, "apply"))
                mfn = guarded_method<m_apply>;
            break;
        case 'b':
            if (!strcmp(name, "blocking"))
                return st->timeout < 0.0 ? PYL_TRUE : PYL_FALSE;
            if (!strcmp(name, "bufsize"))
                return api->new_int(vm, (int64_t)st->cap);
            if (!strcmp(name, "buffered"))
                return api->new_int(vm, (int64_t)st->rx_avail());
            if (!strcmp(name, "bind"))
                mfn = guarded_method<m_bind>;
            break;
        case 'c':
            if (!strcmp(name, "closed"))
                return st->closed ? PYL_TRUE : PYL_FALSE;
            if (!strcmp(name, "close"))
                mfn = guarded_method<m_close>;
            else if (!strcmp(name, "connect"))
                mfn = guarded_method<m_connect>;
            else if (!strcmp(name, "connect_result"))
                mfn = guarded_method<m_connect_result>;
            break;
        case 'd':
            if (!strcmp(name, "detach"))
                mfn = guarded_method<m_detach>;
            break;
        case 'f':
            if (!strcmp(name, "fd"))
                return api->new_int(vm, (!st->closed && st->fd != SOCK_INVALID) ? (int64_t)(intptr_t)st->fd : -1);
            if (!strcmp(name, "family"))
                return api->new_int(vm, st->family);
            if (!strcmp(name, "fileno"))
                mfn = guarded_method<m_fileno>;
            break;
        case 'g':
            if (!strcmp(name, "getsockopt"))
                mfn = guarded_method<m_getsockopt>;
            else if (!strcmp(name, "getsockname"))
                mfn = guarded_method<m_getsockname>;
            else if (!strcmp(name, "getpeername"))
                mfn = guarded_method<m_getpeername>;
            break;
        case 'l':
            if (!strcmp(name, "listen"))
                mfn = guarded_method<m_listen>;
            break;
        case 'p':
            if (!strcmp(name, "proto"))
                return api->new_int(vm, st->proto);
            break;
        case 'r':
            if (!strcmp(name, "recv"))
                mfn = guarded_method<m_recv>;
            else if (!strcmp(name, "recv_into"))
                mfn = guarded_method<m_recv_into>;
            else if (!strcmp(name, "recv_into_self"))
                mfn = guarded_method<m_recv_into_self>;
            else if (!strcmp(name, "rx_len"))
                return api->new_int(vm, (int64_t)st->rx_avail());
            else if (!strcmp(name, "rx_take"))
                mfn = guarded_method<m_rx_take>;
            else if (!strcmp(name, "rx_clear"))
                mfn = guarded_method<m_rx_clear>;
            else if (!strcmp(name, "recvfrom"))
                mfn = guarded_method<m_recvfrom>;
            else if (!strcmp(name, "recvfrom_into"))
                mfn = guarded_method<m_recvfrom_into>;
            break;
        case 's':
            if (!strcmp(name, "send"))
                mfn = guarded_method<m_send>;
            else if (!strcmp(name, "sendto"))
                mfn = guarded_method<m_sendto>;
            else if (!strcmp(name, "shutdown"))
                mfn = guarded_method<m_shutdown>;
            else if (!strcmp(name, "setsockopt"))
                mfn = guarded_method<m_setsockopt>;
            else if (!strcmp(name, "stats"))
                mfn = guarded_method<m_stats>;
            break;
        case 't':
            if (!strcmp(name, "type"))
                return api->new_int(vm, st->type);
            if (!strcmp(name, "timeout"))
                return st->timeout < 0.0 ? PYL_NONE : api->new_float(st->timeout);
            break;
        default:
            break;
        }
        if (mfn) {
            pyl_value fn = api->new_function(vm, mfn, self);
            if (api->pending(vm))
                return PYL_UNDEF;
            return fn;
        }
        *err = 1;
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped getattr hook");
        return PYL_UNDEF;
    }
}

static int h_setattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, pyl_value v) {
    SocketState *st = static_cast<SocketState *>(self);
    try {
        if (!st || !name)
            return -1;
        if (!strcmp(name, "timeout")) {
            apply_timeout_value(api, vm, st, v);
            return 0;
        }
        if (!strcmp(name, "blocking")) {
            int terr = 0;
            int b = api->truth(vm, v, &terr);
            if (api->pending(vm))
                throw ExtFail{};
            if (terr)
                fail_builtin(api, vm, "TypeError", "blocking must be truthy/falsy");
            st->timeout = b ? -1.0 : 0.0;
            return 0;
        }
        return -1; // 回落脚本属性字典（PYL_OBJ_ALLOW_ATTRS）
    } catch (const ExtFail &) {
        return 0; // pending 已登记；宿主边界重抛
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return 0;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped setattr hook");
        return 0;
    }
}

static int h_delattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name) {
    SocketState *st = static_cast<SocketState *>(self);
    (void)api;
    (void)vm;
    if (!st || !name)
        return -1;
    if (!strcmp(name, "timeout") || !strcmp(name, "blocking")) {
        st->timeout = -1.0;
        return 0;
    }
    return -1; // 回落脚本属性字典
}

static pyl_value h_getitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, int *err) {
    SocketState *st = static_cast<SocketState *>(self);
    try {
        int serr = 0;
        pyl_value ks = api->str_value(vm, key, &serr);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (serr || api->type(vm, ks) != PYL_T_STR) {
            *err = 1;
            return PYL_NONE;
        }
        size_t n = 0;
        const char *p = api->str_data(vm, ks, &n);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (!p)
            p = "";
        if (n >= 64) {
            *err = 1;
            return PYL_NONE;
        }
        char name[64];
        memcpy(name, p, n);
        name[n] = '\0';
        bool found = false;
        pyl_value r = option_get_named(api, vm, st, name, &found, "getitem");
        if (api->pending(vm))
            return PYL_UNDEF;
        if (!found) {
            *err = 1;
            return PYL_NONE;
        }
        return r;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped getitem hook");
        return PYL_UNDEF;
    }
}

static int h_setitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key, pyl_value val) {
    SocketState *st = static_cast<SocketState *>(self);
    try {
        int serr = 0;
        pyl_value ks = api->str_value(vm, key, &serr);
        if (api->pending(vm))
            throw ExtFail{};
        if (serr || api->type(vm, ks) != PYL_T_STR)
            fail_builtin(api, vm, "TypeError", "option name must be str");
        size_t n = 0;
        const char *p = api->str_data(vm, ks, &n);
        if (api->pending(vm))
            throw ExtFail{};
        if (!p)
            p = "";
        if (n >= 64)
            fail_builtin(api, vm, "KeyError", std::string(p, n));
        char name[64];
        memcpy(name, p, n);
        name[n] = '\0';
        option_set_named(api, vm, st, name, val, "setitem");
        return 0;
    } catch (const ExtFail &) {
        return 0; // pending 已登记
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return 0;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped setitem hook");
        return 0;
    }
}

static int h_delitem(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value key) {
    SocketState *st = static_cast<SocketState *>(self);
    try {
        int serr = 0;
        pyl_value ks = api->str_value(vm, key, &serr);
        if (api->pending(vm))
            throw ExtFail{};
        if (serr || api->type(vm, ks) != PYL_T_STR)
            return 1;
        size_t n = 0;
        const char *p = api->str_data(vm, ks, &n);
        if (api->pending(vm))
            throw ExtFail{};
        if (!p)
            p = "";
        if (n >= 64)
            return 1;
        char name[64];
        memcpy(name, p, n);
        name[n] = '\0';
        bool found = false;
        option_del_named(api, vm, st, name, &found, "delitem");
        return found ? 0 : 1;
    } catch (const ExtFail &) {
        return 0;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return 0;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped delitem hook");
        return 0;
    }
}

static int h_iter(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value *out) {
    (void)api;
    (void)vm;
    (void)self;
    (void)out;
    return 0; // 对象自身即迭代器（next 钩子从内部接收缓冲按行产出）
}

static int h_next(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value *out) {
    SocketState *st = static_cast<SocketState *>(self);
    try {
        if (!st || st->start >= st->end) {
            *out = PYL_NONE;
            return 0;
        }
        const char *base = st->rx.get() + st->start;
        size_t avail = st->end - st->start;
        const char *nl = static_cast<const char *>(memchr(base, '\n', avail));
        size_t take = nl ? (size_t)(nl - base) + 1 : 0;
        if (take == 0) {
            *out = PYL_NONE;
            return 0; // 无完整行：保持缓冲待下一次 recv_into_self 追加
        }
        void *dst = nullptr;
        pyl_value b = api->new_bytes_uninit(vm, take, &dst);
        if (api->pending(vm) || b == PYL_UNDEF)
            throw ExtFail{};
        if (dst && take)
            memcpy(dst, base, take);
        st->start += take;
        if (st->start == st->end)
            st->rx_clear();
        *out = b;
        return 1;
    } catch (const ExtFail &) {
        return 0;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return 0;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped next hook");
        return 0;
    }
}

static int64_t h_len(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)api;
    (void)vm;
    (void)err;
    SocketState *st = static_cast<SocketState *>(self);
    return st ? (int64_t)st->rx_avail() : 0;
}

static int h_contains(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value item, int *err) {
    SocketState *st = static_cast<SocketState *>(self);
    try {
        BufRef b;
        get_buf(api, vm, item, b, false, "contains");
        if (!st || st->start >= st->end)
            return 0;
        if (b.len == 0)
            return 1;
        const char *base = st->rx.get() + st->start;
        size_t avail = st->end - st->start;
        if (b.len > avail)
            return 0;
        const char *needle = static_cast<const char *>(b.data);
        size_t last = avail - b.len;
        for (size_t i = 0; i <= last; i++)
            if (base[i] == needle[0] && memcmp(base + i, needle, b.len) == 0)
                return 1;
        return 0;
    } catch (const ExtFail &) {
        return 0;
    } catch (const std::bad_alloc &) {
        *err = 1;
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return 0;
    } catch (...) {
        *err = 1;
        api->raise(vm, "_fibersocket: C++ exception escaped contains hook");
        return 0;
    }
}

static pyl_value h_call(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *self) {
    (void)ab;
    (void)kw;
    SocketState *st = static_cast<SocketState *>(self);
    try {
        int n = api->nargs(vm);
        (void)nargs;
        if (n < 1)
            fail_builtin(api, vm, "TypeError", "socket(data[, flags]) missing data");
        int flags = n >= 2 ? (int)need_int(api, vm, 1, "socket.__call__") : 0;
        int64_t sent = do_send_arg(api, vm, st, api->arg(vm, 0), flags, "__call__");
        return api->new_int(vm, sent);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped call hook");
        return PYL_UNDEF;
    }
}

static pyl_value h_repr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)err;
    SocketState *st = static_cast<SocketState *>(self);
    char buf[160];
    int fd = (st && !st->closed && st->fd != SOCK_INVALID) ? (int)(intptr_t)st->fd : -1;
    int n = snprintf(buf, sizeof buf, "<fibersocket.Socket fd=%d family=%d type=%d %s>", fd,
                     st ? st->family : 0, st ? st->type : 0, (st && !st->closed) ? "open" : "closed");
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof buf)
        n = (int)sizeof buf - 1;
    return api->new_str(vm, buf, (size_t)n);
}

static pyl_value h_str(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)err;
    SocketState *st = static_cast<SocketState *>(self);
    char buf[160];
    int fd = (st && !st->closed && st->fd != SOCK_INVALID) ? (int)(intptr_t)st->fd : -1;
    int n = snprintf(buf, sizeof buf, "fibersocket.Socket(fd=%d, %s, rx=%zu/%zu)", fd,
                     (st && !st->closed) ? "open" : "closed", st ? st->rx_avail() : (size_t)0,
                     st ? st->cap : (size_t)0);
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof buf)
        n = (int)sizeof buf - 1;
    return api->new_str(vm, buf, (size_t)n);
}

static int h_bool_val(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)api;
    (void)vm;
    (void)err;
    SocketState *st = static_cast<SocketState *>(self);
    return (st && !st->closed) ? 1 : 0;
}

static int h_equal(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value other, int *err) {
    (void)err;
    void *oself = nullptr;
    if (api->plugin_self(vm, other, &FS_SOCKET_HOOKS, &oself) != 1)
        return -1; // NotImplemented
    return (oself == self) ? 1 : 0;
}

static uint64_t h_hash(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)api;
    (void)vm;
    (void)err;
    uint64_t h = (uint64_t)(uintptr_t)self;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static pyl_value h_enter(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)self;
    (void)err;
    return api->self_value(vm);
}

static int h_exit(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value exc_type, pyl_value exc_val,
                  pyl_value exc_tb, int *err) {
    (void)api;
    (void)vm;
    (void)exc_type;
    (void)exc_val;
    (void)exc_tb;
    (void)err;
    SocketState *st = static_cast<SocketState *>(self);
    if (st) {
        st->close_now();
        st->rx_clear();
    }
    return 0;
}

static int h_buffer(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_buffer_info *out) {
    (void)api;
    (void)vm;
    SocketState *st = static_cast<SocketState *>(self);
    if (!st || !out)
        return 0;
    static char kEmptyRx = 0;
    out->data = (st->rx && st->end > st->start) ? (void *)(st->rx.get() + st->start)
                                                : (st->rx ? (void *)st->rx.get() : (void *)&kEmptyRx);
    out->len = st->rx_avail();
    out->itemsize = 1;
    out->readonly = 1;
    out->kind = PYL_BUF_PLUGIN;
    return 1;
}

static void h_free(void *self) { delete static_cast<SocketState *>(self); }

const pyl_obj_hooks FS_SOCKET_HOOKS = {
    sizeof(pyl_obj_hooks),
    "_fibersocket.Socket",
    h_getattr,
    h_setattr,
    h_free,
    PYL_OBJ_ALLOW_ATTRS,
    0,
    nullptr, // mark
    h_iter,
    h_next,
    h_len,
    h_getitem,
    h_contains,
    h_call,
    h_repr,
    nullptr, // mark_slots
    h_setitem,
    h_delitem,
    h_delattr,
    h_str,
    h_bool_val,
    h_equal,
    h_hash,
    h_enter,
    h_exit,
    h_buffer,
};

// ---------------------------------------------------------------- 模块级函数

static pyl_value f_create(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    try {
        int64_t family = opt_int(api, vm, 0, AF_INET, "create");
        int64_t type = opt_int(api, vm, 1, SOCK_STREAM, "create");
        int64_t proto = opt_int(api, vm, 2, 0, "create");
        int64_t cap = opt_int(api, vm, 3, 65536, "create");
        pyl_value opts = api->arg(vm, 4);
        bool have_opts = api->type(vm, opts) == PYL_T_DICT && opts != PYL_UNDEF;
        if (have_opts) {
            // ABI v13 dict_get_cstr：快速读取 create 专用选项 bufsize（其余选项交给 DictCursor 遍历）
            int found = 0, derr = 0;
            pyl_value bs = api->dict_get_cstr(vm, opts, "bufsize", &found, &derr);
            if (api->pending(vm))
                throw ExtFail{};
            if (derr)
                fail_builtin(api, vm, "TypeError", "create: options must be a dict");
            if (found) {
                int ok = 0;
                int64_t bv = api->as_int(vm, bs, &ok);
                if (api->pending(vm))
                    throw ExtFail{};
                if (!ok)
                    fail_builtin(api, vm, "TypeError", "create: options['bufsize'] must be int");
                cap = bv;
            }
        }
        if (cap < 1 || (size_t)cap > kMaxBufSize)
            fail_builtin(api, vm, "ValueError", "create: bufsize out of range");
        if (!ensure_init())
            raise_os(api, vm, last_err());
        sock_t s = socket((int)family, (int)type, (int)proto);
        if (s == SOCK_INVALID)
            raise_os(api, vm, last_err());
        auto st = std::make_unique<SocketState>();
        st->fd = s;
        st->family = (int)family;
        st->type = (int)type;
        st->proto = (int)proto;
        st->closed = false;
        st->timeout = -1.0;
        if (!set_nonblocking(s))
            raise_os(api, vm, last_err());
#ifdef SO_NOSIGPIPE
        {
            int one = 1;
            setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        }
#endif
        alloc_rx(api, vm, st.get(), (size_t)cap, "create");
        if (have_opts)
            apply_options_state(api, vm, st.get(), opts, "create", true);
        return wrap_state(api, vm, st);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped create");
        return PYL_UNDEF;
    }
}

static pyl_value f_wrap(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 1)
            fail_builtin(api, vm, "TypeError", "wrap(fd[, family[, type[, proto[, bufsize]]]])");
        int64_t fd64 = need_int(api, vm, 0, "wrap");
        int64_t family = opt_int(api, vm, 1, AF_INET, "wrap");
        int64_t type = opt_int(api, vm, 2, SOCK_STREAM, "wrap");
        int64_t proto = opt_int(api, vm, 3, 0, "wrap");
        int64_t cap = opt_int(api, vm, 4, 65536, "wrap");
        sock_t s = (sock_t)(intptr_t)fd64;
        if (s == SOCK_INVALID || fd64 < 0)
            raise_os(api, vm, sock_ebadf());
        if (!ensure_init())
            raise_os(api, vm, last_err());
        if (cap < 1 || (size_t)cap > kMaxBufSize)
            fail_builtin(api, vm, "ValueError", "wrap: bufsize out of range");
        return wrap_fd(api, vm, s, (int)family, (int)type, (int)proto, (size_t)cap);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped wrap");
        return PYL_UNDEF;
    }
}

static int select_ready(sock_t fd, int mask, double timeout_s) {
#ifdef _WIN32
    for (;;) {
        fd_set rf, wf;
        FD_ZERO(&rf);
        FD_ZERO(&wf);
        if (mask & 1)
            FD_SET(fd, &rf);
        if (mask & 2)
            FD_SET(fd, &wf);
        struct timeval tv;
        struct timeval *ptv = nullptr;
        if (timeout_s >= 0.0) {
            double sec = timeout_s;
            if (sec > 1e7)
                sec = 1e7;
            long s = (long)sec;
            long us = (long)((sec - (double)s) * 1e6);
            if (us < 0)
                us = 0;
            if (us > 999999)
                us = 999999;
            tv.tv_sec = s;
            tv.tv_usec = us;
            ptv = &tv;
        }
        int rc = select(0, (mask & 1) ? &rf : NULL, (mask & 2) ? &wf : NULL, NULL, ptv);
        if (rc < 0)
            return -last_err();
        if (rc == 0)
            return 0;
        int out = 0;
        if ((mask & 1) && FD_ISSET(fd, &rf))
            out |= 1;
        if ((mask & 2) && FD_ISSET(fd, &wf))
            out |= 2;
        return out ? out : 0;
    }
#else
    for (;;) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = 0;
        if (mask & 1)
            pfd.events |= POLLIN;
        if (mask & 2)
            pfd.events |= POLLOUT;
        pfd.revents = 0;
        int tmo = -1;
        if (timeout_s >= 0.0) {
            double ms = timeout_s * 1000.0;
            if (ms > (double)INT_MAX)
                ms = (double)INT_MAX;
            tmo = (int)ms;
        }
        int rc = poll(&pfd, 1, tmo);
        if (rc < 0) {
            int e = last_err();
            if (e == EINTR)
                continue;
            return -e;
        }
        if (rc == 0)
            return 0;
        int out = 0;
        if ((mask & 1) && (pfd.revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)))
            out |= 1;
        if ((mask & 2) && (pfd.revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL)))
            out |= 2;
        return out ? out : 0;
    }
#endif
}

static pyl_value f_wait_ready(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 2)
            fail_builtin(api, vm, "TypeError", "wait_ready(fd, mask[, timeout])");
        int64_t fd = need_int(api, vm, 0, "wait_ready");
        int64_t mask = need_int(api, vm, 1, "wait_ready");
        if (mask < 1 || mask > 3)
            fail_builtin(api, vm, "ValueError", "wait_ready: mask must be 1, 2 or 3");
        double timeout = -1.0;
        pyl_value tv = api->arg(vm, 2);
        if (api->type(vm, tv) != PYL_T_NONE && tv != PYL_UNDEF) {
            int ok = 0;
            timeout = api->as_float(vm, tv, &ok);
            if (api->pending(vm))
                throw ExtFail{};
            if (!ok || !(timeout >= 0.0) || timeout != timeout)
                fail_builtin(api, vm, "ValueError", "wait_ready: timeout must be >= 0 or None");
        }
        if (!ensure_init())
            raise_os(api, vm, last_err());
        sock_t s = (sock_t)(intptr_t)fd;
        if (s == SOCK_INVALID || fd < 0)
            raise_os(api, vm, sock_ebadf());
        int rc = select_ready(s, (int)mask, timeout);
        if (rc < 0)
            raise_os(api, vm, -rc);
        return api->new_int(vm, rc);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped wait_ready");
        return PYL_UNDEF;
    }
}

static pyl_value f_socketpair(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    try {
        if (!ensure_init())
            raise_os(api, vm, last_err());
        RawFdGuard listener(socket(AF_INET, SOCK_STREAM, 0));
        if (listener.fd == SOCK_INVALID)
            raise_os(api, vm, last_err());
        int one = 1;
        setsockopt(listener.fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, (socklen_t)sizeof one);
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listener.fd, (struct sockaddr *)&addr, (socklen_t)sizeof addr) != 0)
            raise_os(api, vm, last_err());
        if (listen(listener.fd, 1) != 0)
            raise_os(api, vm, last_err());
        socklen_t alen = (socklen_t)sizeof addr;
        if (getsockname(listener.fd, (struct sockaddr *)&addr, &alen) != 0)
            raise_os(api, vm, last_err());
        RawFdGuard client(socket(AF_INET, SOCK_STREAM, 0));
        if (client.fd == SOCK_INVALID)
            raise_os(api, vm, last_err());
        if (!set_nonblocking(client.fd))
            raise_os(api, vm, last_err());
        if (connect(client.fd, (struct sockaddr *)&addr, (socklen_t)sizeof addr) != 0) {
            int e = last_err();
            if (!would_block_err(e))
                raise_os(api, vm, e);
            int rc = select_ready(client.fd, 2, 2.0);
            if (rc < 0)
                raise_os(api, vm, -rc);
            if (rc == 0)
                fail_builtin(api, vm, "TimeoutError", "_fibersocket.socketpair: connect timed out");
            int so = 0;
            socklen_t sn = (socklen_t)sizeof so;
            if (getsockopt(client.fd, SOL_SOCKET, SO_ERROR, (char *)&so, &sn) != 0)
                raise_os(api, vm, last_err());
            if (so != 0)
                raise_os(api, vm, so);
        }
        RawFdGuard server;
        for (int tries = 0; tries < 2; tries++) {
            int rc = select_ready(listener.fd, 1, 2.0);
            if (rc < 0)
                raise_os(api, vm, -rc);
            if (rc == 0)
                fail_builtin(api, vm, "TimeoutError", "_fibersocket.socketpair: accept timed out");
            struct sockaddr_in peer;
            socklen_t pn = (socklen_t)sizeof peer;
            memset(&peer, 0, sizeof peer);
            sock_t srv = accept(listener.fd, (struct sockaddr *)&peer, &pn);
            if (srv != SOCK_INVALID) {
                server.fd = srv;
                break;
            }
            int e = last_err();
            if (!would_block_err(e))
                raise_os(api, vm, e);
        }
        if (server.fd == SOCK_INVALID)
            fail_builtin(api, vm, "OSError", "_fibersocket.socketpair: accept failed");
        if (!set_nonblocking(server.fd))
            raise_os(api, vm, last_err());
        // 交付两个对象：client / server；fd 所有权先交给 SocketState，失败路径随属主关闭
        auto stc = std::make_unique<SocketState>();
        stc->fd = client.release();
        stc->family = AF_INET;
        stc->type = SOCK_STREAM;
        stc->proto = 0;
        stc->closed = false;
        stc->connected = true;
        stc->timeout = -1.0;
        alloc_rx(api, vm, stc.get(), 65536, "socketpair");
        auto sts = std::make_unique<SocketState>();
        sts->fd = server.release();
        sts->family = AF_INET;
        sts->type = SOCK_STREAM;
        sts->proto = 0;
        sts->closed = false;
        sts->connected = true;
        sts->timeout = -1.0;
        alloc_rx(api, vm, sts.get(), 65536, "socketpair");
        pyl_value cbox = wrap_state(api, vm, stc);
        pyl_value sbox = wrap_state(api, vm, sts);
        pyl_value out = api->new_list_n(vm, 2);
        if (api->pending(vm) || out == PYL_UNDEF)
            throw ExtFail{};
        push_val(api, vm, out, cbox);
        push_val(api, vm, out, sbox);
        return out;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped socketpair");
        return PYL_UNDEF;
    }
}

static pyl_value f_getaddrinfo(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        char host[256], port[32];
        copy_str_arg(api, vm, 0, host, sizeof host, "getaddrinfo", true);
        copy_port_arg(api, vm, 1, port, sizeof port, "getaddrinfo", false);
        int64_t family = opt_int(api, vm, 2, 0, "getaddrinfo");
        int64_t type = opt_int(api, vm, 3, 0, "getaddrinfo");
        int64_t proto = opt_int(api, vm, 4, 0, "getaddrinfo");
        int64_t flags = opt_int(api, vm, 5, 0, "getaddrinfo");
        if (!ensure_init())
            raise_os(api, vm, last_err());
        struct addrinfo hints;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = (int)family;
        hints.ai_socktype = (int)type;
        hints.ai_protocol = (int)proto;
        hints.ai_flags = (int)flags;
        struct addrinfo *raw = NULL;
        int rc = gai_coop(api, vm, host[0] ? host : NULL, port[0] ? port : NULL, &hints, &raw);
        AddrInfoPtr res(raw);
        if (rc != 0 || !res)
            fail_gai(api, vm, rc ? rc : sock_einval());
        pyl_value out = api->new_list_n(vm, 8);
        if (api->pending(vm) || out == PYL_UNDEF)
            throw ExtFail{};
        uint32_t mark = api->temp_mark(vm);
        uint32_t ni = 0;
        for (struct addrinfo *p = res.get(); p; p = p->ai_next) {
            if ((ni & 63) == 0) {
                if (api->green_cancelled(vm))
                    fail_builtin(api, vm, "RuntimeError", "fiber cancelled");
                api->green_yield(vm);
                api->gc_poll(vm);
            }
            api->temp_release(vm, mark);
            char h[256], svc[32];
            int prt = 0;
            h[0] = '\0';
            if (getnameinfo(p->ai_addr, p->ai_addrlen, h, (PYL_GNI_LEN_T)sizeof h, svc, (PYL_GNI_LEN_T)sizeof svc,
                            NI_NUMERICHOST | NI_NUMERICSERV) == 0)
                prt = atoi(svc);
            pyl_value e = api->new_list_n(vm, 6);
            if (api->pending(vm) || e == PYL_UNDEF)
                throw ExtFail{};
            push_val(api, vm, e, api->new_int(vm, p->ai_family));
            push_val(api, vm, e, api->new_int(vm, p->ai_socktype));
            push_val(api, vm, e, api->new_int(vm, p->ai_protocol));
            const char *cn = p->ai_canonname ? p->ai_canonname : "";
            push_val(api, vm, e, api->new_str(vm, cn, strlen(cn)));
            push_val(api, vm, e, api->new_str(vm, h, strlen(h)));
            push_val(api, vm, e, api->new_int(vm, prt));
            push_val(api, vm, out, e);
            ni++;
        }
        api->temp_release(vm, mark);
        return out;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped getaddrinfo");
        return PYL_UNDEF;
    }
}

static pyl_value f_gethostname(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    try {
        if (!ensure_init())
            raise_os(api, vm, last_err());
        char buf[256];
        if (gethostname(buf, (int)sizeof buf) != 0)
            raise_os(api, vm, last_err());
        buf[sizeof buf - 1] = '\0';
        return api->new_str(vm, buf, strlen(buf));
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped gethostname");
        return PYL_UNDEF;
    }
}

static pyl_value f_gethostbyname(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    try {
        char host[256];
        copy_str_arg(api, vm, 0, host, sizeof host, "gethostbyname", false);
        if (!ensure_init())
            raise_os(api, vm, last_err());
        struct addrinfo hints;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo *raw = NULL;
        int rc = gai_coop(api, vm, host, NULL, &hints, &raw);
        AddrInfoPtr res(raw);
        if (rc != 0 || !res)
            fail_gai(api, vm, rc ? rc : sock_einval());
        char num[256];
        int grc = getnameinfo(res->ai_addr, res->ai_addrlen, num, (PYL_GNI_LEN_T)sizeof num, NULL, 0, NI_NUMERICHOST);
        if (grc != 0)
            fail_gai(api, vm, grc);
        return api->new_str(vm, num, strlen(num));
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped gethostbyname");
        return PYL_UNDEF;
    }
}

static pyl_value f_inet_pton(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 2)
            fail_builtin(api, vm, "TypeError", "inet_pton(family, text)");
        int64_t family = need_int(api, vm, 0, "inet_pton");
        char text[256];
        copy_str_arg(api, vm, 1, text, sizeof text, "inet_pton", false);
        if (!ensure_init())
            raise_os(api, vm, last_err());
        size_t n = 0;
        if (family == AF_INET)
            n = 4;
        else if (family == AF_INET6)
            n = 16;
        else
            fail_builtin(api, vm, "ValueError", "inet_pton: unknown address family");
        // ABI v13 new_bytes_uninit：定长输出直接写入 GC bytes 载荷（无中间拷贝）
        void *dst = nullptr;
        pyl_value out = api->new_bytes_uninit(vm, n, &dst);
        if (api->pending(vm) || out == PYL_UNDEF)
            throw ExtFail{};
        int rc = inet_pton((int)family, text, dst);
        if (rc != 1) {
            int e = last_err();
            if (!e)
                e = sock_einval();
            fail_builtin(api, vm, "OSError", "inet_pton: invalid address");
        }
        return out;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped inet_pton");
        return PYL_UNDEF;
    }
}

static pyl_value f_inet_ntop(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 2)
            fail_builtin(api, vm, "TypeError", "inet_ntop(family, packed)");
        int64_t family = need_int(api, vm, 0, "inet_ntop");
        BufRef b;
        get_buf(api, vm, api->arg(vm, 1), b, false, "inet_ntop");
        if (family == AF_INET) {
            if (b.len != 4)
                fail_builtin(api, vm, "ValueError", "invalid length of packed IP address string");
        } else if (family == AF_INET6) {
            if (b.len != 16)
                fail_builtin(api, vm, "ValueError", "invalid length of packed IP address string");
        } else {
            fail_builtin(api, vm, "ValueError", "unknown address family");
        }
        char text[256];
        if (!inet_ntop((int)family, b.data, text, (socklen_t)sizeof text))
            raise_os(api, vm, last_err());
        return api->new_str(vm, text, strlen(text));
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: C++ exception escaped inet_ntop");
        return PYL_UNDEF;
    }
}

static pyl_value f_error_string(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 1)
            fail_builtin(api, vm, "TypeError", "error_string(errno)");
        int e = (int)need_int(api, vm, 0, "error_string");
        char buf[512];
        err_text(e, buf, sizeof buf);
        return api->new_str(vm, buf, strlen(buf));
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_fibersocket: error_string failed");
        return PYL_UNDEF;
    }
}

// ---------------------------------------------------------------- 模块入口

static void def_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value m, const char *name, int64_t v) {
    api->module_set(vm, m, name, api->new_int(vm, v));
}
static void def_fn(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value m, const char *name, pyl_cfun_t fn) {
    api->module_set(vm, m, name, api->new_function(vm, fn, NULL));
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__fibersocket(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs,
                                            pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (!ensure_init()) {
        api->raise(vm, "_fibersocket: WSAStartup failed");
        return PYL_UNDEF;
    }
    pyl_value m = api->new_module(vm, "_fibersocket");
    if (api->pending(vm) || m == PYL_UNDEF)
        return PYL_UNDEF;

    def_int(api, vm, m, "AF_INET", AF_INET);
    def_int(api, vm, m, "AF_INET6", AF_INET6);
    def_int(api, vm, m, "AF_UNSPEC", AF_UNSPEC);
    def_int(api, vm, m, "SOCK_STREAM", SOCK_STREAM);
    def_int(api, vm, m, "SOCK_DGRAM", SOCK_DGRAM);
    def_int(api, vm, m, "SOL_SOCKET", SOL_SOCKET);
    def_int(api, vm, m, "SO_REUSEADDR", SO_REUSEADDR);
    def_int(api, vm, m, "SO_KEEPALIVE", SO_KEEPALIVE);
    def_int(api, vm, m, "SO_BROADCAST", SO_BROADCAST);
    def_int(api, vm, m, "SO_ERROR", SO_ERROR);
    def_int(api, vm, m, "SO_SNDBUF", SO_SNDBUF);
    def_int(api, vm, m, "SO_RCVBUF", SO_RCVBUF);
    def_int(api, vm, m, "TCP_NODELAY", TCP_NODELAY);
    def_int(api, vm, m, "IPPROTO_TCP", IPPROTO_TCP);
    def_int(api, vm, m, "IPPROTO_IP", IPPROTO_IP);
    def_int(api, vm, m, "IPPROTO_IPV6", IPPROTO_IPV6);
#ifdef IPV6_V6ONLY
    def_int(api, vm, m, "IPV6_V6ONLY", IPV6_V6ONLY);
#else
    def_int(api, vm, m, "IPV6_V6ONLY", 27);
#endif
    def_int(api, vm, m, "SHUT_RD", SHUT_RD);
    def_int(api, vm, m, "SHUT_WR", SHUT_WR);
    def_int(api, vm, m, "SHUT_RDWR", SHUT_RDWR);
    def_int(api, vm, m, "AI_PASSIVE", AI_PASSIVE);
    def_int(api, vm, m, "AI_CANONNAME", AI_CANONNAME);
    def_int(api, vm, m, "AI_NUMERICHOST", AI_NUMERICHOST);
    def_int(api, vm, m, "AI_NUMERICSERV", AI_NUMERICSERV);
#ifdef MSG_PEEK
    def_int(api, vm, m, "MSG_PEEK", MSG_PEEK);
#else
    def_int(api, vm, m, "MSG_PEEK", 2);
#endif
#ifdef MSG_DONTWAIT
    def_int(api, vm, m, "MSG_DONTWAIT", MSG_DONTWAIT);
#endif
#ifdef _WIN32
    def_int(api, vm, m, "EWOULDBLOCK", WSAEWOULDBLOCK);
    def_int(api, vm, m, "EAGAIN", WSAEWOULDBLOCK);
    def_int(api, vm, m, "EINPROGRESS", WSAEWOULDBLOCK);
    def_int(api, vm, m, "EALREADY", WSAEALREADY);
    def_int(api, vm, m, "EISCONN", WSAEISCONN);
    def_int(api, vm, m, "ENOTCONN", WSAENOTCONN);
    def_int(api, vm, m, "ECONNRESET", WSAECONNRESET);
    def_int(api, vm, m, "ECONNREFUSED", WSAECONNREFUSED);
    def_int(api, vm, m, "ETIMEDOUT", WSAETIMEDOUT);
    def_int(api, vm, m, "EADDRINUSE", WSAEADDRINUSE);
    def_int(api, vm, m, "EADDRNOTAVAIL", WSAEADDRNOTAVAIL);
    def_int(api, vm, m, "EINVAL", WSAEINVAL);
    def_int(api, vm, m, "EBADF", WSAEBADF);
    def_int(api, vm, m, "ENOTSOCK", WSAENOTSOCK);
#else
    def_int(api, vm, m, "EWOULDBLOCK", EWOULDBLOCK);
    def_int(api, vm, m, "EAGAIN", EAGAIN);
    def_int(api, vm, m, "EINPROGRESS", EINPROGRESS);
    def_int(api, vm, m, "EALREADY", EALREADY);
    def_int(api, vm, m, "EISCONN", EISCONN);
    def_int(api, vm, m, "ENOTCONN", ENOTCONN);
    def_int(api, vm, m, "ECONNRESET", ECONNRESET);
    def_int(api, vm, m, "ECONNREFUSED", ECONNREFUSED);
    def_int(api, vm, m, "ETIMEDOUT", ETIMEDOUT);
    def_int(api, vm, m, "EADDRINUSE", EADDRINUSE);
    def_int(api, vm, m, "EADDRNOTAVAIL", EADDRNOTAVAIL);
    def_int(api, vm, m, "EINVAL", EINVAL);
    def_int(api, vm, m, "EBADF", EBADF);
    def_int(api, vm, m, "ENOTSOCK", ENOTSOCK);
#endif

    def_fn(api, vm, m, "create", f_create);
    def_fn(api, vm, m, "open", f_create);
    def_fn(api, vm, m, "wrap", f_wrap);
    def_fn(api, vm, m, "socketpair", f_socketpair);
    def_fn(api, vm, m, "wait_ready", f_wait_ready);
    def_fn(api, vm, m, "getaddrinfo", f_getaddrinfo);
    def_fn(api, vm, m, "gethostname", f_gethostname);
    def_fn(api, vm, m, "gethostbyname", f_gethostbyname);
    def_fn(api, vm, m, "inet_pton", f_inet_pton);
    def_fn(api, vm, m, "inet_ntop", f_inet_ntop);
    def_fn(api, vm, m, "error_string", f_error_string);

    if (api->pending(vm))
        return PYL_UNDEF;
    return m;
} catch (const std::bad_alloc &) {
    api->raise_exception(vm, "builtins", "MemoryError", "_fibersocket: out of memory");
    return PYL_UNDEF;
} catch (...) {
    return api->raise(vm, "_fibersocket: C++ exception escaped plugin entry");
}

// socket_core.cpp — 外置 _socket.pil：同步 BSD socket 原语（IPv4/IPv6、TCP/UDP、超时由脚本层组合）
//
// 设计约束（pylua_ext.h v7 精确根）：
//   * 插件不能建 tuple / 类 / 自定义异常；所有可失败原语统一返回 [值, errno] 列表，
//     由 stdlib/socket.pyl 转成 OSError / tuple。
//   * 字符串/字节指针仅在下次 API 调用前有效：本文件先复制到栈缓冲再用。
//   * API 返回值不自动入根：跨 API 调用持有的列表/值无需额外操作。
//   * 句柄（fd）以 int64 传递；Windows SOCKET 亦按现有网络层的 int 约定处理。
//   * 资源纪律（编码规范 §1）：fd 登记表由容器拥有、互斥用 lock_guard；getaddrinfo 结果与
//     堆缓冲分别由 AddrInfoPtr / MallocPtr 唯一持有；socket 交给脚本前由 SockGuard 守卫回滚。
//
// 导出符号：pyl_module__socket（注意模块名 _socket → 双下划线）。

#include "host/pylua_ext.hpp"

#include <errno.h>
#include <forward_list>
#include <limits.h>
#include <math.h>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using pylua::MallocPtr;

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

// Winsock 用 SD_* 而非 SHUT_*；统一到 CPython 的 SHUT_* 数值
#ifndef SHUT_RD
#define SHUT_RD SD_RECEIVE
#endif
#ifndef SHUT_WR
#define SHUT_WR SD_SEND
#endif
#ifndef SHUT_RDWR
#define SHUT_RDWR SD_BOTH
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

static sock_t as_sock(int64_t fd) { return (sock_t)(intptr_t)fd; }
static int sock_einval(void) {
#ifdef _WIN32
    return WSAEINVAL;
#else
    return EINVAL;
#endif
}

// ---- fd → family 登记表 ----
// Windows 上对未 bind 的 socket 调 getsockname 不可靠（可能失败 → 误判 AF_INET），
// 而 connect/bind 需要正确地址族（IPv6）。open/accept 时登记，close 时删除。
// 进程级表：条目由容器拥有（不再手工 malloc/free），互斥由 lock_guard 在所有出口解锁。
struct FamEnt {
    int64_t fd;
    int family;
};
static std::forward_list<FamEnt> g_fams;
static std::mutex g_fam_lock;

static void fam_set(int64_t fd, int family) {
    try {
        std::lock_guard<std::mutex> lk(g_fam_lock);
        for (FamEnt &e : g_fams)
            if (e.fd == fd) {
                e.family = family;
                return;
            }
        g_fams.push_front(FamEnt{fd, family});
    } catch (...) {
        // 容器 OOM：与原先 malloc 失败同样静默（缺失时 resolve_one 回落 getsockname 探测地址族）
    }
}

static int fam_get(int64_t fd) {
    std::lock_guard<std::mutex> lk(g_fam_lock);
    for (const FamEnt &e : g_fams)
        if (e.fd == fd)
            return e.family;
    return 0;
}

static void fam_del(int64_t fd) {
    std::lock_guard<std::mutex> lk(g_fam_lock);
    g_fams.remove_if([fd](const FamEnt &e) { return e.fd == fd; });
}

static int is_type(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int t) { return api->type(vm, v) == t; }

// ---- 非抛出 raise（ABI v9）：C 帧不抛异常 ----
// 插件 C 帧不抛异常：raise 只登记 pending 并返回，调用点必须立即 return。
// C 助手函数（req_int/opt_int/copy_text/sel_fill）打 pending 后返回哨兵，调用方用
// SOCK_PENDING() 统一早退；真正的重抛发生在 ext_trampoline / pcall_native 落点。
#define SOCK_PENDING() (api->pending(vm) != 0)

static int64_t req_int(const pyl_ApiV1 *api, pyl_vm *vm, int i) {
    int ok = 0;
    int64_t v = api->as_int(vm, api->arg(vm, i), &ok);
    if (!ok) {
        api->raise(vm, "_socket: argument %d must be int", i + 1);
        return 0;
    }
    return v;
}

static int64_t opt_int(const pyl_ApiV1 *api, pyl_vm *vm, int i, int64_t def) {
    pyl_value v = api->arg(vm, i);
    if (api->type(vm, v) == PYL_T_NONE)
        return def;
    int ok = 0;
    int64_t r = api->as_int(vm, v, &ok);
    if (!ok) {
        api->raise(vm, "_socket: argument %d must be int", i + 1);
        return 0;
    }
    return r;
}

// 复制 str / bytes 到栈缓冲；返回长度；超长/类型错返回 -1
static int copy_text(const pyl_ApiV1 *api, pyl_vm *vm, int i, char *out, size_t cap) {
    size_t n = 0;
    pyl_value v = api->arg(vm, i);
    int t = api->type(vm, v);
    const char *p;
    if (t == PYL_T_NONE) {
        out[0] = '\0';
        return 0;
    }
    if (t == PYL_T_STR)
        p = api->str_data(vm, v, &n);
    else if (t == PYL_T_BYTES)
        p = (const char *)api->bytes_data(vm, v, &n);
    else
        return -1;
    if (!p) { // 空 bytes/bytearray 的指针可为 NULL（M23）
        if (n > 0)
            return -1;
        p = "";
    }
    if (n >= cap || memchr(p, 0, n))
        return -1; // 内嵌 NUL 拒绝（避免 C 串截断别名）
    memcpy(out, p, n);
    out[n] = '\0';
    return (int)n;
}

static pyl_value pair2(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int err) {
    pyl_value l = api->new_list(vm);
    api->list_push(vm, l, v);
    api->list_push(vm, l, api->new_int(vm, err));
    return l;
}

// fd → pair2。原生 socket 守卫：fd 交付脚本之前（构造返回值的任何出口）由析构摘掉登记并关闭
// socket，不再泄漏 fd 或留下家族表悬挂项；交付后 disarm()。
static void sock_close_raw(sock_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}
struct SockGuard {
    sock_t s;
    bool armed = true;
    explicit SockGuard(sock_t sock) : s(sock) {}
    ~SockGuard() {
        if (armed) {
            fam_del((int64_t)(intptr_t)s);
            sock_close_raw(s);
        }
    }
    SockGuard(const SockGuard &) = delete;
    SockGuard &operator=(const SockGuard &) = delete;
    void disarm() { armed = false; }
};

static pyl_value ok_none(const pyl_ApiV1 *api, pyl_vm *vm) { return pair2(api, vm, PYL_NONE, 0); }

// ---------------------------------------------------------------- 地址辅助

static int sock_family(sock_t s) {
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    memset(&ss, 0, sizeof ss);
    if (getsockname(s, (struct sockaddr *)&ss, &sl) == 0)
        return (int)ss.ss_family;
    return AF_INET;
}

static int sock_type(sock_t s) {
    int t = SOCK_STREAM;
    socklen_t sl = (socklen_t)sizeof t;
    if (getsockopt(s, SOL_SOCKET, SO_TYPE, (char *)&t, &sl) != 0)
        return SOCK_STREAM;
    return t;
}

// getaddrinfo 结果属主：析构 freeaddrinfo（空指针不操作）。
struct AddrInfoFree {
    void operator()(struct addrinfo *p) const noexcept {
        if (p)
            freeaddrinfo(p);
    }
};
using AddrInfoPtr = std::unique_ptr<struct addrinfo, AddrInfoFree>;

// 解析 host/port 到 sockaddr；host 为空串 → INADDR_ANY/IN6ADDR_ANY（passive）
static int resolve_one(sock_t s, const char *host, const char *port, int passive, struct sockaddr_storage &out,
                       socklen_t &outlen, int &out_err) {
    struct addrinfo hints;
    int family = fam_get((int64_t)(intptr_t)s);
    if (family != AF_INET && family != AF_INET6)
        family = sock_family(s);
    int type = sock_type(s);
    memset(&hints, 0, sizeof hints);
    hints.ai_family = (family == AF_INET6) ? AF_INET6 : AF_INET;
    hints.ai_socktype = type;
    hints.ai_flags = passive ? AI_PASSIVE : 0;
    if (!host || !*host) {
        if (!passive) {
#ifdef _WIN32
            out_err = WSAEINVAL;
#else
            out_err = EINVAL;
#endif
            return 0; // connect 不接受空主机
        }
        host = NULL;
    }
    struct addrinfo *raw = NULL;
    int gai_rc = getaddrinfo(host, port, &hints, &raw);
    AddrInfoPtr res(raw); // 属主：所有出口 freeaddrinfo
    if (gai_rc != 0 || !res) {
#ifdef _WIN32
        out_err = gai_rc ? gai_rc : WSAEINVAL;
#else
        out_err = gai_rc ? gai_rc : EINVAL;
#endif
        return 0;
    }
    for (struct addrinfo *p = res.get(); p; p = p->ai_next) { // p：遍历借用
        if (p->ai_addr && p->ai_addrlen <= (socklen_t)sizeof out) {
            memcpy(&out, p->ai_addr, p->ai_addrlen);
            outlen = (socklen_t)p->ai_addrlen;
            return 1;
        }
    }
#ifdef _WIN32
    out_err = WSAEINVAL;
#else
    out_err = EINVAL;
#endif
    return 0;
}

static int format_addr(const struct sockaddr *sa, socklen_t sl, char *host, size_t hcap, int &port) {
    char serv[32];
    int rc = getnameinfo(sa, sl, host, (PYL_GNI_LEN_T)hcap, serv, (PYL_GNI_LEN_T)sizeof serv,
                         NI_NUMERICHOST | NI_NUMERICSERV);
    if (rc != 0)
        return 0;
    port = atoi(serv);
    return 1;
}

// ---------------------------------------------------------------- 原语

static pyl_value f_open(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t family, type, proto;
    sock_t s;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 3) {
        api->raise(vm, "_socket.open expects (family, type, proto)");
        return PYL_UNDEF;
    }
    family = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    type = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    proto = req_int(api, vm, 2);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (!ensure_init())
        return pair2(api, vm, PYL_NONE, last_err());
    s = socket((int)family, (int)type, (int)proto);
    if (s == SOCK_INVALID)
        return pair2(api, vm, PYL_NONE, last_err());
    fam_set((int64_t)(intptr_t)s, (int)family);
#ifdef SO_NOSIGPIPE
    {
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    }
#endif
    SockGuard guard(s); // fd 未交付脚本前：任何出口都摘登记并关闭
    pyl_value out = pair2(api, vm, api->new_int(vm, (int64_t)(intptr_t)s), 0);
    if (SOCK_PENDING())
        return PYL_UNDEF; // v9 槽不抛：OOM 只登记 pending；guard 回滚
    guard.disarm(); // fd 已交付脚本：由脚本层负责 close
    return out;
}

static pyl_value f_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1) {
        api->raise(vm, "_socket.close expects fd");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    fam_del(fd);
#ifdef _WIN32
    closesocket(as_sock(fd));
#else
    close(as_sock(fd));
#endif
    return ok_none(api, vm);
}

static pyl_value f_bind(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd;
    char host[256], port[32];
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 3) {
        api->raise(vm, "_socket.bind expects (fd, host, port)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (copy_text(api, vm, 1, host, sizeof host) < 0) {
        api->raise(vm, "_socket: bad host");
        return PYL_UNDEF;
    }
    if (copy_text(api, vm, 2, port, sizeof port) < 0) {
        api->raise(vm, "_socket: bad port");
        return PYL_UNDEF;
    }
    int rerr = 0;
    if (!resolve_one(as_sock(fd), host, port, 1, ss, sl, rerr))
        return pair2(api, vm, PYL_NONE, rerr);
    if (bind(as_sock(fd), (struct sockaddr *)&ss, sl) != 0)
        return pair2(api, vm, PYL_NONE, last_err());
    return ok_none(api, vm);
}

static pyl_value f_listen(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd, backlog;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.listen expects (fd, backlog)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    backlog = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (listen(as_sock(fd), (int)backlog) != 0)
        return pair2(api, vm, PYL_NONE, last_err());
    return ok_none(api, vm);
}

static pyl_value f_accept(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd;
    sock_t c;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1) {
        api->raise(vm, "_socket.accept expects fd");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    c = accept(as_sock(fd), NULL, NULL);
    if (c == SOCK_INVALID)
        return pair2(api, vm, PYL_NONE, last_err());
    {
        int fam = fam_get(fd);
        if (fam == 0)
            fam = sock_family(as_sock(fd));
        fam_set((int64_t)(intptr_t)c, fam);
    }
    SockGuard guard(c); // fd 未交付脚本前：任何出口都摘登记并关闭
    pyl_value out = pair2(api, vm, api->new_int(vm, (int64_t)(intptr_t)c), 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    guard.disarm(); // fd 已交付脚本：由脚本层负责 close
    return out;
}

static pyl_value f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd;
    char host[256], port[32];
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 3) {
        api->raise(vm, "_socket.connect expects (fd, host, port)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (copy_text(api, vm, 1, host, sizeof host) < 0) {
        api->raise(vm, "_socket: bad host");
        return PYL_UNDEF;
    }
    if (copy_text(api, vm, 2, port, sizeof port) < 0) {
        api->raise(vm, "_socket: bad port");
        return PYL_UNDEF;
    }
    int rerr = 0;
    if (!resolve_one(as_sock(fd), host, port, 0, ss, sl, rerr))
        return pair2(api, vm, PYL_NONE, rerr);
    if (connect(as_sock(fd), (struct sockaddr *)&ss, sl) != 0)
        return pair2(api, vm, PYL_NONE, last_err());
    return ok_none(api, vm);
}

static pyl_value f_send(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd;
    const char *p;
    size_t n = 0;
    int64_t sent;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.send expects (fd, data)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    {
        pyl_value dv = api->arg(vm, 1);
        if (api->type(vm, dv) != PYL_T_BYTES) {
            api->raise(vm, "_socket.send expects bytes");
            return PYL_UNDEF;
        }
        p = (const char *)api->bytes_data(vm, dv, &n);
        if (!p && n > 0) {
            api->raise(vm, "_socket.send expects bytes");
            return PYL_UNDEF;
        }
        if (!p)
            p = "";
    }
#ifdef _WIN32
    sent = send(as_sock(fd), p, n > (size_t)INT_MAX ? INT_MAX : (int)n, 0);
#else
    sent = send(as_sock(fd), p, n, MSG_NOSIGNAL);
#endif
    if (sent < 0)
        return pair2(api, vm, PYL_NONE, last_err());
    return pair2(api, vm, api->new_int(vm, sent), 0);
}

// 小包接收走栈缓冲：<=8KiB 无需 malloc，也没有 OOM 异常需要回滚的堆块
#define SOCK_RECV_STACK 8192
static pyl_value f_recv(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd, want;
    char stackbuf[SOCK_RECV_STACK];
    int got;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.recv expects (fd, size)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    want = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (want < 0 || want > 64 * 1024 * 1024) {
        api->raise(vm, "_socket.recv: bad size");
        return PYL_UNDEF;
    }
    // 小包走栈缓冲（免堆分配）；大包堆分配，MallocPtr 唯一持有——所有出口自动释放。
    MallocPtr<char> heapbuf;
    char *buf = stackbuf;
    if (want > (int64_t)sizeof(stackbuf)) {
        heapbuf.reset(static_cast<char *>(malloc((size_t)want + 1)));
        if (!heapbuf) {
            api->raise(vm, "_socket.recv: out of memory");
            return PYL_UNDEF;
        }
        buf = heapbuf.get();
    }
    got = (int)recv(as_sock(fd), buf, (size_t)want, 0);
    if (got < 0)
        return pair2(api, vm, PYL_NONE, last_err());
    // 宿主拷贝；v9 槽不抛（OOM 只登记 pending）
    pyl_value b = api->new_bytes(vm, buf, (size_t)got);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    return pair2(api, vm, b, 0);
}

static pyl_value f_sendto(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd;
    const char *p;
    size_t n = 0;
    char host[256], port[32];
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    int64_t sent;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 4) {
        api->raise(vm, "_socket.sendto expects (fd, data, host, port)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    {
        pyl_value dv = api->arg(vm, 1);
        if (api->type(vm, dv) != PYL_T_BYTES) {
            api->raise(vm, "_socket.sendto expects bytes");
            return PYL_UNDEF;
        }
        p = (const char *)api->bytes_data(vm, dv, &n);
        if (!p && n > 0) {
            api->raise(vm, "_socket.sendto expects bytes");
            return PYL_UNDEF;
        }
        if (!p)
            p = "";
    }
    if (copy_text(api, vm, 2, host, sizeof host) < 0) {
        api->raise(vm, "_socket: bad host");
        return PYL_UNDEF;
    }
    if (copy_text(api, vm, 3, port, sizeof port) < 0) {
        api->raise(vm, "_socket: bad port");
        return PYL_UNDEF;
    }
    int rerr = 0;
    if (!resolve_one(as_sock(fd), host, port, 0, ss, sl, rerr))
        return pair2(api, vm, PYL_NONE, rerr);
#ifdef _WIN32
    sent = sendto(as_sock(fd), p, n > (size_t)INT_MAX ? INT_MAX : (int)n, 0, (struct sockaddr *)&ss, sl);
#else
    sent = sendto(as_sock(fd), p, n, MSG_NOSIGNAL, (struct sockaddr *)&ss, sl);
#endif
    if (sent < 0)
        return pair2(api, vm, PYL_NONE, last_err());
    return pair2(api, vm, api->new_int(vm, sent), 0);
}

static pyl_value f_recvfrom(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd, want;
    char stackbuf[SOCK_RECV_STACK];
    int got;
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    char host[256];
    int port = 0;
    pyl_value l;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.recvfrom expects (fd, size)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    want = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (want < 0 || want > 64 * 1024 * 1024) {
        api->raise(vm, "_socket.recvfrom: bad size");
        return PYL_UNDEF;
    }
    // 小包走栈缓冲；大包堆分配，MallocPtr 唯一持有——所有出口自动释放。
    MallocPtr<char> heapbuf;
    char *buf = stackbuf;
    if (want > (int64_t)sizeof(stackbuf)) {
        heapbuf.reset(static_cast<char *>(malloc((size_t)want + 1)));
        if (!heapbuf) {
            api->raise(vm, "_socket.recvfrom: out of memory");
            return PYL_UNDEF;
        }
        buf = heapbuf.get();
    }
    memset(&ss, 0, sizeof ss);
    got = (int)recvfrom(as_sock(fd), buf, (size_t)want, 0, (struct sockaddr *)&ss, &sl);
    if (got < 0)
        return pair2(api, vm, PYL_NONE, last_err());
    host[0] = '\0'; // getnameinfo 失败时 host 仍未写：先置空，防 strlen 读未初始化栈
    port = 0;
    (void)format_addr((struct sockaddr *)&ss, sl, host, sizeof host, port);
    // 宿主拷贝；v9 槽不抛（OOM 只登记 pending）
    pyl_value b = api->new_bytes(vm, buf, (size_t)got);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    l = api->new_list(vm);
    api->list_push(vm, l, b);
    api->list_push(vm, l, api->new_str(vm, host, strlen(host)));
    api->list_push(vm, l, api->new_int(vm, port));
    api->list_push(vm, l, api->new_int(vm, 0));
    return l;
}

static pyl_value f_shutdown(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd, how;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.shutdown expects (fd, how)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    how = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (shutdown(as_sock(fd), (int)how) != 0)
        return pair2(api, vm, PYL_NONE, last_err());
    return ok_none(api, vm);
}

static pyl_value f_setblocking(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd, block;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.setblocking expects (fd, flag)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    block = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
#ifdef _WIN32
    {
        u_long mode = block ? 0 : 1;
        if (ioctlsocket(as_sock(fd), FIONBIO, &mode) != 0)
            return pair2(api, vm, PYL_NONE, last_err());
    }
#else
    {
        int flags = fcntl(as_sock(fd), F_GETFL, 0);
        if (flags < 0)
            return pair2(api, vm, PYL_NONE, last_err());
        flags = block ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK);
        if (fcntl(as_sock(fd), F_SETFL, flags) < 0)
            return pair2(api, vm, PYL_NONE, last_err());
    }
#endif
    return ok_none(api, vm);
}

static pyl_value f_setsockopt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd, level, opt, val;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 4) {
        api->raise(vm, "_socket.setsockopt expects (fd, level, opt, value)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    level = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    opt = req_int(api, vm, 2);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (api->type(vm, api->arg(vm, 3)) == PYL_T_BYTES) {
        size_t n = 0;
        const char *p = (const char *)api->bytes_data(vm, api->arg(vm, 3), &n);
        if (!p && n > 0) {
            api->raise(vm, "_socket.setsockopt: bad value");
            return PYL_UNDEF;
        }
        if (!p)
            p = "";
        if (n > (size_t)INT_MAX) {
            api->raise_exception(vm, "builtins", "OverflowError", "setsockopt buffer too large");
            return PYL_UNDEF;
        }
        if (setsockopt(as_sock(fd), (int)level, (int)opt, p, (socklen_t)n) != 0)
            return pair2(api, vm, PYL_NONE, last_err());
    } else {
        val = req_int(api, vm, 3);
        if (SOCK_PENDING())
            return PYL_UNDEF;
        {
            int v = (int)val;
            if (setsockopt(as_sock(fd), (int)level, (int)opt, (const char *)&v, (socklen_t)sizeof v) != 0)
                return pair2(api, vm, PYL_NONE, last_err());
        }
    }
    return ok_none(api, vm);
}

static pyl_value f_getsockopt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t fd, level, opt;
    int v = 0;
    socklen_t n = (socklen_t)sizeof v;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 3) {
        api->raise(vm, "_socket.getsockopt expects (fd, level, opt)");
        return PYL_UNDEF;
    }
    fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    level = req_int(api, vm, 1);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    opt = req_int(api, vm, 2);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (getsockopt(as_sock(fd), (int)level, (int)opt, (char *)&v, &n) != 0)
        return pair2(api, vm, PYL_NONE, last_err());
    return pair2(api, vm, api->new_int(vm, v), 0);
}

static pyl_value name_of(const pyl_ApiV1 *api, pyl_vm *vm, sock_t s, int peer) {
    struct sockaddr_storage ss;
    socklen_t sl = (socklen_t)sizeof ss;
    char host[256];
    int port = 0;
    pyl_value l;
    memset(&ss, 0, sizeof ss);
    if ((peer ? getpeername(s, (struct sockaddr *)&ss, &sl) : getsockname(s, (struct sockaddr *)&ss, &sl)) != 0)
        return pair2(api, vm, PYL_NONE, last_err());
    if (!format_addr((struct sockaddr *)&ss, sl, host, sizeof host, port)) {
        int e = last_err();
#ifdef _WIN32
        if (!e)
            e = WSAEINVAL;
#else
        if (!e)
            e = EINVAL;
#endif
        return pair2(api, vm, PYL_NONE, e);
    }
    l = api->new_list(vm);
    api->list_push(vm, l, api->new_str(vm, host, strlen(host)));
    api->list_push(vm, l, api->new_int(vm, port));
    api->list_push(vm, l, api->new_int(vm, 0));
    return l;
}

static pyl_value f_getsockname(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1) {
        api->raise(vm, "_socket.getsockname expects fd");
        return PYL_UNDEF;
    }
    int64_t fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    return name_of(api, vm, as_sock(fd), 0);
}

static pyl_value f_getpeername(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1) {
        api->raise(vm, "_socket.getpeername expects fd");
        return PYL_UNDEF;
    }
    int64_t fd = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    return name_of(api, vm, as_sock(fd), 1);
}

// addrinfo 链表 → 脚本列表：建表期间分配失败会抛异常，链表须在落点释放。
// r.res 是调用方 AddrInfoPtr 的借用（pcall_native 落点保证不穿透 C++ 异常）。
typedef struct {
    const pyl_ApiV1 *api;
    struct addrinfo *res;
    pyl_value out;
} GaiReq;
static int gai_build_cb(pyl_vm *vm, void *ud) {
    GaiReq *r = (GaiReq *)ud;
    const pyl_ApiV1 *api = r->api;
    pyl_value out = api->new_list(vm);
    uint32_t ni = 0;
    for (struct addrinfo *p = r->res; p; p = p->ai_next) { // p：遍历借用
        if ((ni++ & 255) == 0)
            api->gc_poll(vm); // 句柄本身是根；大 addrinfo 链表周期性回收
        char h[256], svc[32];
        int prt = 0;
        pyl_value e = api->new_list(vm);
        if (getnameinfo(p->ai_addr, p->ai_addrlen, h, (PYL_GNI_LEN_T)sizeof h, svc, (PYL_GNI_LEN_T)sizeof svc,
                        NI_NUMERICHOST | NI_NUMERICSERV) == 0)
            prt = atoi(svc);
        else
            strcpy(h, "");
        api->list_push(vm, e, api->new_int(vm, p->ai_family));
        api->list_push(vm, e, api->new_int(vm, p->ai_socktype));
        api->list_push(vm, e, api->new_int(vm, p->ai_protocol));
        if (p->ai_canonname)
            api->list_push(vm, e, api->new_str(vm, p->ai_canonname, strlen(p->ai_canonname)));
        else
            api->list_push(vm, e, api->new_str(vm, "", 0));
        api->list_push(vm, e, api->new_str(vm, h, strlen(h)));
        api->list_push(vm, e, api->new_int(vm, prt));
        api->list_push(vm, out, e); // e 立即入 out，由 out 可达
    }
    r->out = out;
    return 0;
}

static pyl_value f_getaddrinfo(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char host[256], port[32];
    int64_t family, type, proto, flags;
    struct addrinfo hints;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 6) {
        api->raise(vm, "_socket.getaddrinfo expects 6 args");
        return PYL_UNDEF;
    }
    if (copy_text(api, vm, 0, host, sizeof host) < 0) {
        api->raise(vm, "_socket: bad host");
        return PYL_UNDEF;
    }
    if (copy_text(api, vm, 1, port, sizeof port) < 0) {
        api->raise(vm, "_socket: bad port");
        return PYL_UNDEF;
    }
    family = req_int(api, vm, 2);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    type = req_int(api, vm, 3);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    proto = req_int(api, vm, 4);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    flags = req_int(api, vm, 5);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = (int)family;
    hints.ai_socktype = (int)type;
    hints.ai_protocol = (int)proto;
    hints.ai_flags = (int)flags;
    struct addrinfo *raw = NULL;
    int rc = getaddrinfo(host[0] ? host : NULL, port[0] ? port : NULL, &hints, &raw);
    if (rc != 0 || !raw)
        return pair2(api, vm, PYL_NONE, rc ? rc : sock_einval());
    AddrInfoPtr res(raw); // 属主：所有出口 freeaddrinfo
    GaiReq r{api, res.get(), PYL_NONE};
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, gai_build_cb, &r, &e)) {
        api->raise_value(vm, e);
        return PYL_UNDEF; // C 帧正常返回；pending 由 ext 边界重抛
    }
    return pair2(api, vm, r.out, 0);
}

static pyl_value f_gethostname(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char buf[256];
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (gethostname(buf, (int)sizeof buf) != 0)
        return pair2(api, vm, PYL_NONE, last_err());
    buf[sizeof buf - 1] = '\0';
    return pair2(api, vm, api->new_str(vm, buf, strlen(buf)), 0);
}

static pyl_value f_gethostbyname(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char host[256];
    struct addrinfo hints;
    char num[256];
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1) {
        api->raise(vm, "_socket.gethostbyname expects name");
        return PYL_UNDEF;
    }
    if (copy_text(api, vm, 0, host, sizeof host) < 0) {
        api->raise(vm, "_socket: bad host");
        return PYL_UNDEF;
    }
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *raw = NULL;
    int rc = getaddrinfo(host, NULL, &hints, &raw);
    if (rc != 0 || !raw)
        return pair2(api, vm, PYL_NONE, rc ? rc : sock_einval());
    AddrInfoPtr res(raw); // 属主：所有出口 freeaddrinfo
    int grc = getnameinfo(res->ai_addr, res->ai_addrlen, num, (PYL_GNI_LEN_T)sizeof num, NULL, 0, NI_NUMERICHOST);
    if (grc != 0)
        return pair2(api, vm, PYL_NONE, grc); // 不得丢弃 getnameinfo 的 EAI_* 返回码（M25）
    return pair2(api, vm, api->new_str(vm, num, strlen(num)), 0);
}

static pyl_value f_gethostbyaddr(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char addr[256], name[NI_MAXHOST];
    struct addrinfo hints;
    pyl_value l;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1) {
        api->raise(vm, "_socket.gethostbyaddr expects addr");
        return PYL_UNDEF;
    }
    if (copy_text(api, vm, 0, addr, sizeof addr) < 0) {
        api->raise(vm, "_socket: bad addr");
        return PYL_UNDEF;
    }
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_NUMERICHOST;
    struct addrinfo *raw = NULL;
    int rc = getaddrinfo(addr, NULL, &hints, &raw);
    if (rc != 0 || !raw)
        return pair2(api, vm, PYL_NONE, rc ? rc : sock_einval());
    AddrInfoPtr res(raw); // 属主：所有出口 freeaddrinfo
    int grc = getnameinfo(res->ai_addr, res->ai_addrlen, name, (PYL_GNI_LEN_T)sizeof name, NULL, 0, NI_NAMEREQD);
    if (grc != 0)
        return pair2(api, vm, PYL_NONE, grc); // getnameinfo 自身 EAI_* 返回码，非 last_err()
    l = api->new_list(vm);
    api->list_push(vm, l, api->new_str(vm, name, strlen(name)));
    api->list_push(vm, l, api->new_list(vm));
    {
        pyl_value al = api->new_list(vm);
        api->list_push(vm, al, api->new_str(vm, addr, strlen(addr)));
        api->list_push(vm, l, al); // al 立即入 l：l 已挂根
    }
    return pair2(api, vm, l, 0);
}

static pyl_value f_inet_pton(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t family;
    char text[256];
    unsigned char buf[16];
    int n;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.inet_pton expects (family, text)");
        return PYL_UNDEF;
    }
    family = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    if (copy_text(api, vm, 1, text, sizeof text) < 0) {
        api->raise(vm, "_socket: bad text");
        return PYL_UNDEF;
    }
    n = (family == AF_INET6) ? 16 : 4;
#ifdef _WIN32
    WSASetLastError(0);
#else
    errno = 0;
#endif
    if (inet_pton((int)family, text, buf) != 1) {
        int e = last_err();
#ifdef _WIN32
        if (!e)
            e = WSAEINVAL;
#else
        if (!e)
            e = EINVAL;
#endif
        return pair2(api, vm, PYL_NONE, e);
    }
    return pair2(api, vm, api->new_bytes(vm, buf, (size_t)n), 0);
}

static pyl_value f_inet_ntop(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t family;
    const void *p;
    size_t n = 0;
    char text[256];
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 2) {
        api->raise(vm, "_socket.inet_ntop expects (family, packed)");
        return PYL_UNDEF;
    }
    family = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
    {
        pyl_value dv = api->arg(vm, 1);
        if (api->type(vm, dv) != PYL_T_BYTES) {
            api->raise(vm, "_socket.inet_ntop expects bytes");
            return PYL_UNDEF;
        }
        p = api->bytes_data(vm, dv, &n);
        if (!p && n > 0) {
            api->raise(vm, "_socket.inet_ntop expects bytes");
            return PYL_UNDEF;
        }
        if (!p)
            p = "";
    }
    // inet_ntop 按地址族固定读 4/16 字节：长度不足会越界读堆
    if (family == AF_INET) {
        if (n != 4) {
            api->raise_exception(vm, "builtins", "ValueError", "invalid length of packed IP address string");
            return PYL_UNDEF;
        }
    } else if (family == AF_INET6) {
        if (n != 16) {
            api->raise_exception(vm, "builtins", "ValueError", "invalid length of packed IP address string");
            return PYL_UNDEF;
        }
    } else {
        api->raise_exception(vm, "builtins", "ValueError", "unknown address family");
        return PYL_UNDEF;
    }
    if (!inet_ntop((int)family, p, text, (socklen_t)sizeof text))
        return pair2(api, vm, PYL_NONE, last_err());
    return pair2(api, vm, api->new_str(vm, text, strlen(text)), 0);
}

// select 的 fd_set 容量：Windows 存 SOCKET 句柄（值不受 FD_SETSIZE 限制，条目数受限），
// POSIX 的 fd 值必须 < FD_SETSIZE 且首个参数须为 maxfd+1。
#ifdef _WIN32
#define SEL_SET(fd, s) FD_SET((SOCKET)(fd), (s))
#define SEL_ISSET(fd, s) FD_ISSET((SOCKET)(fd), (s))
#else
#define SEL_SET(fd, s) FD_SET((int)(fd), (s))
#define SEL_ISSET(fd, s) FD_ISSET((int)(fd), (s))
#endif

// 第一遍：校验每个 fd 并填 fd_set（跨平台取值规则见上）。0 = 成功，-1 = 已登记 pending。
static int sel_fill(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value seq, int64_t n, fd_set &set, int64_t &maxfd) {
    int64_t i;
    for (i = 0; i < n; i++) {
        int ok = 0, err = 0;
        pyl_value item = api->getitem(vm, seq, api->new_int(vm, i), &err);
        if (err || api->pending(vm))
            return -1;
        int64_t fd = api->as_int(vm, item, &ok);
        if (!ok) {
            api->raise_exception(vm, "builtins", "TypeError", "select() file descriptor must be an integer");
            return -1;
        }
        if (fd < 0) {
            api->raise_exception(vm, "builtins", "ValueError", "negative file descriptor in select()");
            return -1;
        }
#ifndef _WIN32
        if (fd >= FD_SETSIZE) {
            api->raise_exception(vm, "builtins", "ValueError", "filedescriptor out of range in select()");
            return -1;
        }
#endif
        SEL_SET(fd, &set);
        if (fd > maxfd)
            maxfd = fd;
    }
    return 0;
}

// 第二遍（select 之后）：按输入顺序收集就绪 fd（与 CPython 同形：重复项各出一份）
static void sel_collect(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value seq, int64_t n, const fd_set &set,
                        pyl_value out) {
    int64_t i;
    for (i = 0; i < n; i++) {
        int ok = 0, err = 0;
        pyl_value item = api->getitem(vm, seq, api->new_int(vm, i), &err);
        if (err || api->pending(vm))
            return;
        int64_t fd = api->as_int(vm, item, &ok);
        if (ok && SEL_ISSET(fd, &set))
            api->list_push(vm, out, api->new_int(vm, fd));
    }
}

static pyl_value f_select(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    pyl_value rv = api->arg(vm, 0), wv = api->arg(vm, 1), xv = api->arg(vm, 2);
    pyl_value tv = api->arg(vm, 3);
    int64_t nr, nw, nx;
    int64_t maxfd = -1;
    fd_set rs, ws, xs;
    struct timeval tval, *tp = NULL;
    int rc;
    pyl_value rl, wl, xl, out;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 4) {
        api->raise(vm, "_socket.select expects (r, w, x, timeout)");
        return PYL_UNDEF;
    }
    nr = is_type(api, vm, rv, PYL_T_LIST) ? api->len(vm, rv, NULL) : 0;
    nw = is_type(api, vm, wv, PYL_T_LIST) ? api->len(vm, wv, NULL) : 0;
    nx = is_type(api, vm, xv, PYL_T_LIST) ? api->len(vm, xv, NULL) : 0;
    // fd_set 条目上限（CPython 同文案；POSIX 的 fd 值校验在 sel_fill 里逐项做）
    if (nr > FD_SETSIZE || nw > FD_SETSIZE || nx > FD_SETSIZE) {
        api->raise_exception(vm, "builtins", "ValueError", "too many file descriptors in select()");
        return PYL_UNDEF;
    }
    FD_ZERO(&rs);
    FD_ZERO(&ws);
    FD_ZERO(&xs);
    if (sel_fill(api, vm, rv, nr, rs, maxfd) < 0)
        return PYL_UNDEF;
    if (sel_fill(api, vm, wv, nw, ws, maxfd) < 0)
        return PYL_UNDEF;
    if (sel_fill(api, vm, xv, nx, xs, maxfd) < 0)
        return PYL_UNDEF;
    double sec = 0.0;
    if (api->type(vm, tv) != PYL_T_NONE) {
        int ok = 0;
        sec = api->as_float(vm, tv, &ok);
        // LP64 的 (double)LONG_MAX 会向上舍入到 2^63：sec == 2^63 能过 > 检查，随后 (long)sec
        // 有符号溢出 UB。2^63 本身可精确表示，故 64 位按 >= 2^63 拒绝；32 位 LONG_MAX 精确。
        bool too_big = (sizeof(long) >= 8) ? (sec >= 9223372036854775808.0) : (sec > (double)LONG_MAX);
        if (!ok || isnan(sec) || isinf(sec) || sec < 0.0 || too_big) {
            api->raise(vm, "_socket.select: bad timeout");
            return PYL_UNDEF;
        }
        tval.tv_sec = (long)sec;
        tval.tv_usec = (long)((sec - (double)tval.tv_sec) * 1000000.0 + 0.5);
        if (tval.tv_usec >= 1000000L) {
            if (tval.tv_sec < LONG_MAX)
                tval.tv_sec += 1;
            tval.tv_usec = 0;
        }
        tp = &tval;
    }
#ifdef _WIN32
    if (nr == 0 && nw == 0 && nx == 0) {
        // Winsock 的 select 对全空 fd_set 直接 WSAEINVAL（即使 timeout=NULL）；CPython 同款
        // 语义：有超时按毫秒睡，无超时（None）永久阻塞。
        if (tp) {
            // Win32 下 UINT_MAX == INFINITE：大而有限的超时绝不能映射成 INFINITE（永久挂死）
            DWORD ms = sec > (double)((UINT_MAX - 1u) / 1000u) ? (UINT_MAX - 1u) : (DWORD)(sec * 1000.0);
            Sleep(ms);
        } else {
            Sleep(INFINITE);
        }
        rc = 0;
    } else {
        rc = select(0, &rs, &ws, &xs, tp); // Windows 忽略 nfds（fd_set 自带句柄数组）
    }
#else
    rc = select((int)(maxfd + 1), &rs, &ws, &xs, tp);
#endif
    if (rc < 0)
        return pair2(api, vm, PYL_NONE, last_err());
    out = api->new_list(vm);
    rl = api->new_list(vm);
    api->list_push(vm, out, rl);
    wl = api->new_list(vm);
    api->list_push(vm, out, wl);
    xl = api->new_list(vm);
    api->list_push(vm, out, xl);
    sel_collect(api, vm, rv, nr, rs, rl);
    sel_collect(api, vm, wv, nw, ws, wl);
    sel_collect(api, vm, xv, nx, xs, xl);
    api->list_push(vm, out, api->new_int(vm, 0));
    return out;
}

static pyl_value f_error_string(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t e;
    char buf[512];
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1) {
        api->raise(vm, "_socket.error_string expects errno");
        return PYL_UNDEF;
    }
    e = req_int(api, vm, 0);
    if (SOCK_PENDING())
        return PYL_UNDEF;
#ifdef _WIN32
    {
        DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)e, 0, buf,
                                 (DWORD)sizeof buf, NULL);
        if (n == 0)
            snprintf(buf, sizeof buf, "WinError %lld", (long long)e);
        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n'))
            buf[--n] = '\0';
    }
#else
    if (e < 0) {
        snprintf(buf, sizeof buf, "%s", gai_strerror((int)e));
    } else {
        // 线程安全 strerror_r（M23：全局 strerror 返回静态缓冲）
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
        const char *m = strerror_r((int)e, buf, sizeof buf);
        if (m && m != buf)
            snprintf(buf, sizeof buf, "%s", m);
#else
        if (strerror_r((int)e, buf, sizeof buf) != 0)
            snprintf(buf, sizeof buf, "Unknown error %lld", (long long)e);
#endif
    }
#endif
    return api->new_str(vm, buf, strlen(buf));
}

// ---------------------------------------------------------------- 模块入口

static void def_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value m, const char *name, int64_t v) {
    api->module_set(vm, m, name, api->new_int(vm, v));
}
static void def_fn(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value m, const char *name, pyl_cfun_t fn) {
    api->module_set(vm, m, name, api->new_function(vm, fn, NULL));
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__socket(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (!ensure_init()) {
        api->raise(vm, "_socket: WSAStartup failed");
        return PYL_UNDEF;
    }
    pyl_value m = api->new_module(vm, "_socket");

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
    def_int(api, vm, m, "SO_LINGER", SO_LINGER);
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
    def_int(api, vm, m, "EHOSTUNREACH", WSAEHOSTUNREACH);
    def_int(api, vm, m, "ENETUNREACH", WSAENETUNREACH);
    def_int(api, vm, m, "EBADF", WSAEBADF);
    def_int(api, vm, m, "EINVAL", WSAEINVAL);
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
    def_int(api, vm, m, "EHOSTUNREACH", EHOSTUNREACH);
    def_int(api, vm, m, "ENETUNREACH", ENETUNREACH);
    def_int(api, vm, m, "EBADF", EBADF);
    def_int(api, vm, m, "EINVAL", EINVAL);
#endif

    def_fn(api, vm, m, "open", f_open);
    def_fn(api, vm, m, "close", f_close);
    def_fn(api, vm, m, "bind", f_bind);
    def_fn(api, vm, m, "listen", f_listen);
    def_fn(api, vm, m, "accept", f_accept);
    def_fn(api, vm, m, "connect", f_connect);
    def_fn(api, vm, m, "send", f_send);
    def_fn(api, vm, m, "recv", f_recv);
    def_fn(api, vm, m, "sendto", f_sendto);
    def_fn(api, vm, m, "recvfrom", f_recvfrom);
    def_fn(api, vm, m, "shutdown", f_shutdown);
    def_fn(api, vm, m, "setblocking", f_setblocking);
    def_fn(api, vm, m, "setsockopt", f_setsockopt);
    def_fn(api, vm, m, "getsockopt", f_getsockopt);
    def_fn(api, vm, m, "getsockname", f_getsockname);
    def_fn(api, vm, m, "getpeername", f_getpeername);
    def_fn(api, vm, m, "getaddrinfo", f_getaddrinfo);
    def_fn(api, vm, m, "gethostname", f_gethostname);
    def_fn(api, vm, m, "gethostbyname", f_gethostbyname);
    def_fn(api, vm, m, "gethostbyaddr", f_gethostbyaddr);
    def_fn(api, vm, m, "inet_pton", f_inet_pton);
    def_fn(api, vm, m, "inet_ntop", f_inet_ntop);
    def_fn(api, vm, m, "select", f_select);
    def_fn(api, vm, m, "error_string", f_error_string);

    return m;
} catch (...) {
    return api->raise(vm, "_socket: C++ exception escaped plugin entry");
}

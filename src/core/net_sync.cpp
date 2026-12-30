// net_sync.cpp — 同步（阻塞）socket 底座
#include "aio_internal.h"

namespace pyl {
// ---------------- 同步（阻塞）socket 底座 ----
// 与 async 族完全隔离：不经 AioState/IOCP——阻塞 fd 直调系统 API（CLI 工具/简单客户端的低门槛形态）。
static bool net_ensure_init() {
    static bool ok = [] {
#if defined(_WIN32)
        WSADATA wd;
        return WSAStartup(MAKEWORD(2, 2), &wd) == 0;
#else
        return true;
#endif
    }();
    return ok;
}
static void net_close_fd(int fd) {
#ifdef _WIN32
    closesocket(fd_to_sock(fd));
#else
    close(fd);
#endif
}
#define NET_SOCK(x) (fd_to_sock(x))
static int blocking_sock() {
    if (!net_ensure_init())
        return -1;
#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    return s == INVALID_SOCKET ? -1 : sock_to_fd(s);
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -1;
#ifdef FD_CLOEXEC
    int fdx = fcntl(s, F_GETFD, 0);
    if (fdx >= 0)
        fcntl(s, F_SETFD, fdx | FD_CLOEXEC);
#endif
#ifdef SO_NOSIGPIPE
    int nosig = 1; // BSD/macOS：同步 socket（及 accept 结果）也须设，pyl_net_accept 无兜底
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
    return s;
#endif
}
// host:port → sockaddr_in。host 空串 = INADDR_ANY（bind 语义；connect 调用方不传空）
static bool net_resolve(const char *host, int port, struct sockaddr_in *sa) {
    memset(sa, 0, sizeof(*sa));
    sa->sin_family = AF_INET;
    sa->sin_port = htons((u_short)port);
    if (!host || !*host) {
        sa->sin_addr.s_addr = htonl(INADDR_ANY);
        return true;
    }
    struct addrinfo hints, *res = nullptr;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) {
        if (res)
            freeaddrinfo(res);
        return false;
    }
    *sa = *(struct sockaddr_in *)res->ai_addr;
    sa->sin_port = htons((u_short)port);
    freeaddrinfo(res);
    return true;
}
int pyl_net_connect(const char *host, int port) {
    int fd = blocking_sock();
    if (fd < 0)
        return -1;
    struct sockaddr_in sa;
    if (!net_resolve(host, port, &sa) || connect(NET_SOCK(fd), (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        net_close_fd(fd);
        return -1;
    }
    return fd;
}
static inline bool net_is_eintr() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEINTR;
#else
    return errno == EINTR;
#endif
}
int pyl_net_send(int fd, const char *data, uint32_t len) {
#ifdef _WIN32
    const int send_flags = 0;
#else
    const int send_flags = MSG_NOSIGNAL; // 对端已关：返回 -1 / EPIPE，不由 SIGPIPE 杀进程
#endif
    int64_t total = 0;
    uint32_t off = 0;
    while (off < len) {
        // Windows send 的 len 是 int：分块 <= INT_MAX，避免 uint32 隐式截断成负值（M26）
        uint32_t remain = len - off;
        int chunk = (int)(remain > 0x7FFFFFFFu ? 0x7FFFFFFFu : remain);
        int n;
        do {
            n = (int)send(NET_SOCK(fd), data + off, chunk, send_flags);
        } while (n < 0 && net_is_eintr());
        if (n < 0)
            return total > 0 ? (int)total : -1;
        if (n == 0)
            break;
        total += n;
        off += (uint32_t)n;
        if (total >= 0x7FFFFFFFll)
            break;
    }
    return (int)total;
}
int pyl_net_recv(int fd, char *buf, int maxlen) {
    if (maxlen <= 0)
        return -1; // (size_t)负值会变成巨型长度（审计-11 L4）
    int n;
    do {
        n = (int)recv(NET_SOCK(fd), buf, (size_t)maxlen, 0);
    } while (n < 0 && net_is_eintr());
    return n < 0 ? -1 : n; // 0 = 对端有序关闭（脚本层产 b''）
}
void pyl_net_close(int fd) { net_close_fd(fd); }
int pyl_net_listen(const char *host, int port, int *out_port) {
    int fd = blocking_sock();
    if (fd < 0)
        return -1;
    struct sockaddr_in sa;
    if (!net_resolve(host, port, &sa) || bind(NET_SOCK(fd), (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
        listen(NET_SOCK(fd), 16) != 0) {
        net_close_fd(fd);
        return -1;
    }
    if (out_port) {
        struct sockaddr_in actual;
        socklen_t sl = sizeof(actual);
        *out_port = getsockname(NET_SOCK(fd), (struct sockaddr *)&actual, &sl) == 0 ? ntohs(actual.sin_port) : 0;
    }
    return fd;
}
int pyl_net_accept(int lfd) {
    int fd;
    do {
        fd = sock_to_fd(accept(NET_SOCK(lfd), nullptr, nullptr));
    } while (fd < 0 && net_is_eintr());
#ifdef SO_NOSIGPIPE
    if (fd >= 0) {
        int nosig = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
    }
#endif
    return fd < 0 ? -1 : fd; // INVALID_SOCKET → -1
}

} // namespace pyl

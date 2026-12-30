// aio.cpp — 异步 socket 底座：独立运行时的系统 I/O 框架接入。

#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0601 // WSAPoll（v6 就绪登记）需要 Vista+
#endif
#include "../pyl.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <mswsock.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0 // BSD / macOS 无此标志：由 sock_create 的 SO_NOSIGPIPE 兜住
#endif
#endif

#if defined(_WIN32)
#define AIO_BACKEND_IOCP 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) ||                     \
    defined(__DragonFly__)
#define AIO_BACKEND_KQUEUE 1
#include <sys/event.h>
#elif defined(__linux__) || defined(__ANDROID__)
#define AIO_BACKEND_EPOLL 1
#include <sys/epoll.h>
#else
#define AIO_BACKEND_SELECT 1 // POSIX 后备
#endif

namespace pyl {

namespace {

// Windows SOCKET 是 UINT_PTR（x64 上 64 位），脚本/ABI 侧用 int 承载 fd：
// 统一经这两个 helper 往返，避免混用 (SOCKET)fd 与 (SOCKET)(intptr_t)fd 在
// 高位为 1 时一个零扩展、一个符号扩展。POSIX 下 fd 本身就是 int，恒等转发。
#ifdef _WIN32
static inline SOCKET fd_to_sock(intptr_t fd) { return (SOCKET)(uintptr_t)fd; }
static inline intptr_t sock_to_fd(SOCKET s) { return (intptr_t)s; }
#else
static inline int fd_to_sock(intptr_t fd) { return (int)fd; }
static inline int sock_to_fd(int s) { return s; }
#endif

enum AioOp : uint8_t { OP_CONNECT, OP_READ, OP_WRITE, OP_ACCEPT };

struct AioEvent {
    int64_t token;
    int status; // 0 ok / 1 eof / 2 err / 3 读就绪 / 4 写就绪（v6）
    std::string payload;
};

// v6 就绪登记：插件/脚本对 fd 的可读可写兴趣。
// cb 非空 = 就绪回调（aio_watch_cb，默认电平触发）；cb 为空 = 事件进脚本队列
// （默认 one-shot，置 PYL_AIO_LEVEL 才保持登记——插件侧无消费者时避免空转）。
struct ReadyWatch {
    int64_t token;
    uint32_t mask;  // PYL_AIO_READ / PYL_AIO_WRITE
    uint32_t flags; // PYL_AIO_ONESHOT / PYL_AIO_LEVEL
    void *owner;    // 插件对象 self（GC 回收时宿主按 owner 摘除）；脚本登记为 NULL
    pyl_cfun_t cb;  // aio_watch_cb 的就绪回调；NULL = 走事件队列
    void *cb_user;
    // 注意：T_PLUGIN（PluginObj）在 GC 类型表中注册为 kTypeNonMoving，恒在老年代原址，
    // 不会随 Minor GC 搬迁；这里保存裸指针是弱引用语义（不在此处标根保活），插件对象
    // 回收时由 gc_free_plugin → pyl_aio_release_owner 按 owner 摘除登记与排队 fire。
    PluginObj *owner_obj;
};

// v6 就绪回调待执行项（owner 线程 poll 内产生，pyl_aio_poll_take 内执行）
struct WatchFire {
    pyl_cfun_t fn;
    void *user;
    int64_t token;
    void *owner;
    intptr_t fd;
    uint32_t bit;
    PluginObj *owner_obj;
};

// v6 跨线程投递：aio_post 排队的回调
struct AioPost {
    void *owner;
    pyl_cfun_t fn;
    void *user;
    pyl_value payload;
    uint32_t flags;
};

struct Watcher {
    int token;
    int fd;
    AioOp op;
    uint32_t want;   // READ: maxlen；SEND: 残余偏移（uint64 长度域内的安全偏移；int 会溢出 UB）
    std::string buf; // SEND: 待发数据（残余自 want 起）
#ifdef _WIN32
    OVERLAPPED ov;       // 重叠 I/O 载体（本结构生命周期 = 挂起期间稳定）
    int aux_fd;          // ACCEPT: 预建 socket；CONNECT: 上下文标记
    bool closed = false; // aio_close_fd 已关闭所属 socket（destroy 不再对失效句柄调 CancelIoEx，仅等 ABORTED 完成包）
#endif
};

struct FdEntry {
    std::vector<Watcher *> rd;
    std::vector<Watcher *> wr;
    std::vector<ReadyWatch> rdy; // v6：POSIX 就绪登记（与操作 watcher 同表，共享 poller 注册）
#ifndef _WIN32
    uint32_t reg = 0; // POSIX 当前已注册方向位（1=READ / 2=WRITE），避免重复系统调用
#endif
};

struct AioWake;

#ifdef AIO_BACKEND_IOCP
// Windows 就绪轮询线程 → 事件循环线程的就绪命中项（gen 校验防陈旧快照）
struct ReadyHit {
    intptr_t fd;
    short revents;
    uint64_t gen;
};
#endif

struct AioState {
    bool inited = false;
    int next_token = 1;
    std::deque<AioEvent> events;
    std::map<int, Watcher *> pending;                  // token → watcher（挂起中）
    std::map<int, FdEntry> fds;                        // POSIX: fd → 关注集（操作 watcher + v6 就绪登记）
    std::map<intptr_t, std::vector<ReadyWatch>> ready; // v6 Windows: fd → 就绪登记（WSAPoll）
    std::deque<WatchFire> fires;                  // v6：aio_watch_cb 待执行回调（poll 产生、poll_take 执行）
#ifdef AIO_BACKEND_IOCP
    HANDLE iocp = nullptr;
    LPFN_CONNECTEX connect_ex = nullptr;
    LPFN_ACCEPTEX accept_ex = nullptr;
    OVERLAPPED wake_ov{};  // 跨线程唤醒哨兵（PQCS 载体；GQCS 侧识别即返回）
    OVERLAPPED ready_ov{}; // 就绪轮询线程投递哨兵（PQCS 载体）
    bool wsa_started = false;
    // 就绪轮询线程：独立线程 WSAPoll 就绪表并转成 PQCS 包，事件循环线程只需阻塞在
    // GQCS 上等待（IOCP 完成 / 跨线程唤醒 / 就绪包三者统一），不再固定 2ms 分片轮询。
    std::mutex ready_m;
    std::condition_variable ready_cv;
    std::thread ready_thread;
    bool ready_thread_started = false;
    bool ready_thread_ok = false;
    bool ready_stop = false;              // 销毁请求（ready_m 保护）
    bool ready_pending = false;           // 已投递 ready_ov、等待 owner 处理并 ack
    uint64_t ready_gen = 0;               // ready 表每次变更递增，陈旧命中据此丢弃
    uint64_t ready_applied_gen = 0;       // helper 线程最近一次快照/消费的 gen
    std::deque<ReadyHit> ready_hits;      // helper 产出、owner 消费（ready_m 保护）
    SOCKET ready_wake_r = INVALID_SOCKET; // helper 侧：WSAPoll 监听唤醒读端
    SOCKET ready_wake_w = INVALID_SOCKET; // owner 侧：登记变化/停止时写 1 字节
#endif
#if defined(AIO_BACKEND_EPOLL) || defined(AIO_BACKEND_KQUEUE)
    int pollfd = -1;
#endif
#if !defined(AIO_BACKEND_IOCP)
    int wake_fd = -1;  // self-pipe 读端（注册进 poller；唤醒写 wake_wfd）
    int wake_wfd = -1; // 写端（非阻塞：满 = 已有未取唤醒，达成语义）
#endif
    // 跨线程唤醒端点（pyl_aio_warm 懒建，销毁时关位并 unref）
    AioWake *wake = nullptr;
};

// 跨线程唤醒端点：独立引用计数 + 互斥关闭位，确保 pyl_aio_destroy 可安全释放 AioState/IOCP/FD 而无竞态 UAF
struct AioWake {
    std::mutex m;
    bool closed = false;
    std::atomic<int> refs{1};
    std::deque<AioPost> posts; // v6：aio_post 排队（与 closed 同一把锁）
#ifdef AIO_BACKEND_IOCP
    HANDLE iocp = nullptr;
    OVERLAPPED *wake_ov = nullptr;
#else
    int wake_wfd = -1;
#endif
};

// 懒建 per-VM 状态（仅 owner 线程调用；发送方经注册表互斥锁获得 happens-before）
AioState *aio_get(VM &vm) {
    if (!vm.aio_state)
        vm.aio_state = new AioState();
    return (AioState *)vm.aio_state;
}

// ---------------- 跨线程唤醒通道 ----
#if !defined(AIO_BACKEND_IOCP)
bool wake_init(AioState &st) {
    int pfd[2];
    if (pipe(pfd) != 0)
        return false;
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(pfd[i], F_GETFL, 0);
        if (fl >= 0)
            fcntl(pfd[i], F_SETFL, fl | O_NONBLOCK);
#ifdef FD_CLOEXEC
        int fdx = fcntl(pfd[i], F_GETFD, 0);
        if (fdx >= 0)
            fcntl(pfd[i], F_SETFD, fdx | FD_CLOEXEC);
#endif
    }
    st.wake_fd = pfd[0];
    st.wake_wfd = pfd[1];
#if defined(AIO_BACKEND_EPOLL)
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = st.wake_fd;
    if (epoll_ctl(st.pollfd, EPOLL_CTL_ADD, st.wake_fd, &ev) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        st.wake_fd = st.wake_wfd = -1;
        return false;
    }
#elif defined(AIO_BACKEND_KQUEUE)
    struct kevent ch;
    EV_SET(&ch, st.wake_fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    if (kevent(st.pollfd, &ch, 1, nullptr, 0, nullptr) != 0) {
        close(pfd[0]);
        close(pfd[1]);
        st.wake_fd = st.wake_wfd = -1;
        return false;
    }
#endif
    // SELECT 后备：poll 时把 wake_fd 计入读集即可
    return true;
}

void wake_drain(AioState &st) {
    char buf[256];
    while (read(st.wake_fd, buf, sizeof(buf)) > 0) {
    }
}
#endif // !IOCP

// ---------------- 初始化 ----
bool aio_init(AioState &st) {
    if (st.inited)
        return true;
#ifdef AIO_BACKEND_IOCP
    WSADATA wd;
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0)
        return false; // 进程级引用计数（Win 内建）
    st.wsa_started = true;
    st.iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    if (!st.iocp) {
        WSACleanup(); // 建端口失败：上面那次 WSAStartup 要配对收回，否则引用计数只增不减
        st.wsa_started = false;
        return false;
    }
#endif
#if defined(AIO_BACKEND_EPOLL)
    st.pollfd = epoll_create1(EPOLL_CLOEXEC);
    if (st.pollfd < 0)
        return false;
#endif
#if defined(AIO_BACKEND_KQUEUE)
    st.pollfd = kqueue();
    if (st.pollfd < 0)
        return false;
#ifdef FD_CLOEXEC
    fcntl(st.pollfd, F_SETFD, fcntl(st.pollfd, F_GETFD, 0) | FD_CLOEXEC);
#endif
#endif
#if !defined(AIO_BACKEND_IOCP)
    if (!wake_init(st)) {
#if defined(AIO_BACKEND_EPOLL) || defined(AIO_BACKEND_KQUEUE)
        if (st.pollfd >= 0) {
            close(st.pollfd);
            st.pollfd = -1;
        }
#endif
        return false;
    }
#endif
    st.inited = true;
    return true;
}

void ev_push(AioState &st, int64_t token, int status, std::string payload) {
    st.events.push_back({token, status, std::move(payload)});
}

void err_push(AioState &st, int64_t token, const char *msg) { ev_push(st, token, 2, msg); }

// ---------------- socket 基础 ----
int sock_create(AioState &st) {
    if (!aio_init(st))
        return -1;
#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET)
        return -1;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    if (!CreateIoCompletionPort((HANDLE)s, st.iocp, (ULONG_PTR)s, 0)) {
        closesocket(s);
        return -1;
    }
    return sock_to_fd(s);
#else
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -1;
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0)
        fcntl(s, F_SETFL, fl | O_NONBLOCK);
#ifdef FD_CLOEXEC
    int fdx = fcntl(s, F_GETFD, 0);
    if (fdx >= 0)
        fcntl(s, F_SETFD, fdx | FD_CLOEXEC);
#endif
#ifdef SO_NOSIGPIPE
    int nosig = 1; // BSD / macOS：对端关闭后写不触发 SIGPIPE（Linux 用 MSG_NOSIGNAL）
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
    return s;
#endif
}

bool set_blocking_hint_connect(int fd) { // Win ConnectEx 前置 bind
#ifdef _WIN32
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    return bind(fd_to_sock(fd), (struct sockaddr *)&a, sizeof(a)) == 0;
#else
    (void)fd;
    return true;
#endif
}

// ---------------- POSIX 就绪型：fd 关注集维护 ----
#ifndef _WIN32
static bool rdy_want(const std::vector<ReadyWatch> &v, uint32_t bit) {
    for (const ReadyWatch &r : v)
        if (r.mask & bit)
            return true;
    return false;
}

bool fd_rearm(AioState &st, int fd) {
    FdEntry &e = st.fds[fd];
    bool want_rd = !e.rd.empty() || rdy_want(e.rdy, PYL_AIO_READ);
    bool want_wr = !e.wr.empty() || rdy_want(e.rdy, PYL_AIO_WRITE);
    const uint32_t want = (want_rd ? 1u : 0u) | (want_wr ? 2u : 0u);
#if defined(AIO_BACKEND_EPOLL)
    if (st.pollfd < 0)
        return false;
    if (want == e.reg)
        return true; // 掩码未变：跳过系统调用
    if (want == 0) {
        if (e.reg && epoll_ctl(st.pollfd, EPOLL_CTL_DEL, fd, nullptr) != 0 && errno != ENOENT && errno != EBADF)
            return false;
        e.reg = 0;
        return true;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.data.fd = fd;
    if (want_rd)
        ev.events |= EPOLLIN;
    if (want_wr)
        ev.events |= EPOLLOUT;
    if (e.reg == 0) {
        if (epoll_ctl(st.pollfd, EPOLL_CTL_ADD, fd, &ev) != 0)
            return false;
    } else {
        if (epoll_ctl(st.pollfd, EPOLL_CTL_MOD, fd, &ev) != 0)
            return false;
    }
    e.reg = want;
    return true;
#elif defined(AIO_BACKEND_KQUEUE)
    if (st.pollfd < 0)
        return false;
    if (want == e.reg)
        return true; // 掩码未变：跳过系统调用
    // 两个过滤器按当前掩码差异批量提交（一次 kevent）：某侧清空而另一侧仍有等待者时也必须撤销已空侧，否则 EVFILT_WRITE
    // 持续就绪致忙等空转
    struct kevent ch[2];
    int n = 0;
    if (want_rd != ((e.reg & 1u) != 0))
        EV_SET(&ch[n++], fd, EVFILT_READ, want_rd ? EV_ADD : EV_DELETE, 0, 0, nullptr);
    if (want_wr != ((e.reg & 2u) != 0))
        EV_SET(&ch[n++], fd, EVFILT_WRITE, want_wr ? EV_ADD : EV_DELETE, 0, 0, nullptr);
    if (n == 0)
        return true;
    if (kevent(st.pollfd, ch, n, nullptr, 0, nullptr) != 0) {
        if (want == 0 && (errno == ENOENT || errno == EBADF)) {
            e.reg = 0;
            return true;
        }
        return false;
    }
    e.reg = want;
    return true;
#else
    // SELECT 后备：poll 时从 fds 表重建 fd_set，无需注册；越界 fd 无法等待
    (void)st;
    return fd >= 0 && fd < FD_SETSIZE;
#endif
}

void watch_attach(AioState &st, Watcher *w) {
    FdEntry &e = st.fds[w->fd];
    if (w->op == OP_READ || w->op == OP_ACCEPT)
        e.rd.push_back(w);
    else
        e.wr.push_back(w); // OP_CONNECT / OP_WRITE
    fd_rearm(st, w->fd);
}

static void entry_drop(std::vector<Watcher *> &v, Watcher *w) {
    for (size_t i = 0; i < v.size(); i++)
        if (v[i] == w) {
            v.erase(v.begin() + (long)i);
            return;
        }
}

void watch_detach(AioState &st, Watcher *w) {
    auto it = st.fds.find(w->fd);
    if (it == st.fds.end())
        return;
    FdEntry &e = it->second;
    entry_drop(e.rd, w);
    entry_drop(e.wr, w);
    // 最后一个 watcher/登记摘除时也必须先从 poller 注销再摘表项
    if (e.rd.empty() && e.wr.empty() && e.rdy.empty()) {
        fd_rearm(st, w->fd);
        st.fds.erase(w->fd);
    } else {
        fd_rearm(st, w->fd);
    }
}

// 就绪事件 → 执行一次 syscall 转完成
void posix_dispatch_ready(AioState &st, Watcher *w) {
    int fd = w->fd;
    if (w->op == OP_READ) {
        char buf[65536];
        int n = (int)recv(fd, buf, w->want < 65536 ? w->want : 65536, 0);
        if (n > 0)
            ev_push(st, w->token, 0, std::string(buf, (size_t)n));
        else if (n == 0)
            ev_push(st, w->token, 1, "");
        else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return; // LT 再触发/信号中断
        else
            err_push(st, w->token, strerror(errno));
    } else if (w->op == OP_ACCEPT) {
        int c = accept(fd, nullptr, nullptr);
        if (c >= 0) {
#ifdef SO_NOSIGPIPE
            int nosig = 1;
            setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
            int fl = fcntl(c, F_GETFL, 0);
            if (fl >= 0)
                fcntl(c, F_SETFL, fl | O_NONBLOCK);
#ifdef FD_CLOEXEC
            int fdx = fcntl(c, F_GETFD, 0);
            if (fdx >= 0)
                fcntl(c, F_SETFD, fdx | FD_CLOEXEC);
#endif
            ev_push(st, w->token, 0, std::to_string(c));
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return;
        else
            err_push(st, w->token, strerror(errno));
    } else if (w->op == OP_CONNECT) {
        int soerr = 0;
        socklen_t sl = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr == 0)
            ev_push(st, w->token, 0, "");
        else
            err_push(st, w->token, strerror(soerr));
    } else { // OP_WRITE（sendall 残余推进）
        const char *p = w->buf.data() + w->want;
        size_t left = w->buf.size() - (size_t)w->want;
        ssize_t n = send(fd, p, left, MSG_NOSIGNAL); // 对端已关：要 EPIPE，不要 SIGPIPE 杀进程
        if (n >= 0) {
            w->want += (uint32_t)n;
            if ((size_t)w->want == w->buf.size())
                ev_push(st, w->token, 0, std::to_string(w->buf.size()));
            // 部分发送：留 watcher 等下次可写
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            err_push(st, w->token, strerror(errno));
        }
    }
}

// v6：把本次 poll 的就绪方向转成就绪事件（电平触发；同一 token 单次 poll 至多一个事件）。
// ready 为 (fd, writable) 列表（epoll/kqueue/select 共用）。
void posix_ready_emit(AioState &st, const std::vector<std::pair<int, bool>> &ready) {
    for (const auto &r : ready) {
        auto it = st.fds.find(r.first);
        if (it == st.fds.end())
            continue;
        std::vector<ReadyWatch> &v = it->second.rdy;
        if (v.empty())
            continue;
        uint32_t bit = r.second ? PYL_AIO_WRITE : PYL_AIO_READ;
        int status = r.second ? 4 : 3;
        bool dropped = false;
        for (size_t i = 0; i < v.size();) {
            if (!(v[i].mask & bit)) {
                i++;
                continue;
            }
            // 回调登记 → 交给 poll_take 在循环线程执行；无回调 → 事件进脚本队列
            if (v[i].cb)
                st.fires.push_back({v[i].cb, v[i].cb_user, v[i].token, v[i].owner, r.first, bit, v[i].owner_obj});
            else
                ev_push(st, v[i].token, status, "");
            // 移除规则：显式 ONESHOT；无回调登记默认 one-shot（脚本 add_reader 会置 LEVEL）
            bool oneshot = (v[i].flags & PYL_AIO_ONESHOT) || (!v[i].cb && !(v[i].flags & PYL_AIO_LEVEL));
            if (oneshot) {
                v.erase(v.begin() + (long)i);
                dropped = true;
            } else
                i++;
        }
        if (dropped) {
            fd_rearm(st, r.first); // 只要移除过就重算内核掩码（防部分移除后残留旧事件导致忙等）
            if (it->second.rd.empty() && it->second.wr.empty() && it->second.rdy.empty())
                st.fds.erase(it);
        }
    }
}
#endif // !_WIN32

// ---------------- Windows IOCP：完成分发 ----
// 返回 true = 本 watcher 已终结（调用方 erase + delete）；false = 已续发、仍在途
#ifdef AIO_BACKEND_IOCP
bool iocp_dispatch(AioState &st, Watcher *w, BOOL ok, DWORD bytes, int wsa_err) {
    (void)st;
    int fd = w->fd;
    if (!ok && wsa_err == ERROR_OPERATION_ABORTED) {
        if (w->op == OP_ACCEPT && w->aux_fd >= 0)
            closesocket(fd_to_sock(w->aux_fd));
        return true;
    }
    if (w->closed) {
        // aio_close_fd 已 closesocket(fd)：迟到的完成包不得再对可能被 OS 复用的句柄发 WSASend/setsockopt
        if (w->op == OP_ACCEPT && w->aux_fd >= 0)
            closesocket(fd_to_sock(w->aux_fd));
        return true;
    }
    switch (w->op) {
    case OP_CONNECT:
        if (!ok)
            err_push(st, w->token, "connect failed");
        else {
            setsockopt(fd_to_sock(fd), SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
            ev_push(st, w->token, 0, "");
        }
        break;
    case OP_READ:
        if (!ok)
            err_push(st, w->token, "recv failed");
        else if (bytes == 0)
            ev_push(st, w->token, 1, "");
        else
            ev_push(st, w->token, 0, w->buf.substr(0, bytes));
        break;
    case OP_WRITE: {
        if (!ok) {
            err_push(st, w->token, "send failed");
            break;
        }
        w->want += (uint32_t)bytes;
        if ((size_t)w->want < w->buf.size()) {
            WSABUF wb;
            wb.len = (ULONG)(w->buf.size() - (size_t)w->want);
            wb.buf = w->buf.data() + w->want;
            DWORD sent = 0;
            memset(&w->ov, 0, sizeof(w->ov)); // 重叠结构复用前清零
            int r = WSASend(fd_to_sock(fd), &wb, 1, &sent, 0, &w->ov, nullptr);
            if (r == 0 || WSAGetLastError() == WSA_IO_PENDING)
                return false; // 等续发的完成包
            err_push(st, w->token, "send failed");
            break;
        }
        ev_push(st, w->token, 0, std::to_string((unsigned long long)w->want));
        break;
    }
    case OP_ACCEPT: {
        if (!ok) {
            err_push(st, w->token, "accept failed");
            closesocket(fd_to_sock(w->aux_fd));
            break;
        }
        int c = w->aux_fd;
        // 选项值是 SOCKET（x64 上 8 字节）：原先传 int fd 的地址与 sizeof(int)，WSAEFAULT，且不检查返回值。
        SOCKET listener = fd_to_sock(fd);
        if (setsockopt(fd_to_sock(c), SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&listener, sizeof(listener)) ==
            SOCKET_ERROR) {
            err_push(st, w->token, "accept failed: SO_UPDATE_ACCEPT_CONTEXT");
            closesocket(fd_to_sock(c));
            break;
        }
        u_long nb = 1;
        ioctlsocket(fd_to_sock(c), FIONBIO, &nb);
        // aux_fd 由 sock_create 创建时已绑定到 st.iocp（CreateIoCompletionPort 已检查返回值），
        // 此处不得重复绑定（对已绑定句柄重复绑定会失败）。
        ev_push(st, w->token, 0, std::to_string(c));
        break;
    }
    }
    return true;
}
#endif

#ifdef AIO_BACKEND_IOCP
// v6 就绪登记：处理单个 fd 的 revents（调用方持 ready_m 锁）
static void win_ready_apply_locked(AioState &st, intptr_t fd, short re) {
    auto it = st.ready.find(fd);
    if (it == st.ready.end())
        return;
    if (re & POLLNVAL) { // 句柄失效：摘除登记（有回调的先给一次 wake，非回调发错误事件）
        for (const ReadyWatch &r : it->second) {
            if (r.cb)
                st.fires.push_back({r.cb, r.cb_user, r.token, r.owner, fd, r.mask, r.owner_obj});
            else
                ev_push(st, r.token, 2, "invalid socket");
        }
        st.ready.erase(it);
        return;
    }
    // POLLERR/POLLHUP：按可读+可写处理（真正的错误由插件随后的 recv/send 报出）。
    // 只注册 WRITE 的 watcher 遇错误/挂断也必须触发，否则永不摘除且 WSAPoll 每轮立即
    // 返回错误造成永久挂起+空转（H20；对齐 POSIX epoll 的 bad → rd/wr）。
    bool bad = (re & (POLLERR | POLLHUP)) != 0;
    bool rd = bad || (re & POLLRDNORM) != 0;
    bool wr = bad || (re & POLLWRNORM) != 0;
    if (!rd && !wr)
        return;
    for (size_t j = 0; j < it->second.size();) {
        ReadyWatch &r = it->second[j];
        bool oneshot = (r.flags & PYL_AIO_ONESHOT) || (!r.cb && !(r.flags & PYL_AIO_LEVEL));
        if (rd && (r.mask & PYL_AIO_READ)) {
            if (r.cb)
                st.fires.push_back({r.cb, r.cb_user, r.token, r.owner, fd, PYL_AIO_READ, r.owner_obj});
            else
                ev_push(st, r.token, 3, "");
            if (oneshot) {
                it->second.erase(it->second.begin() + (long)j);
                continue;
            }
        }
        if (wr && (r.mask & PYL_AIO_WRITE)) {
            if (r.cb)
                st.fires.push_back({r.cb, r.cb_user, r.token, r.owner, fd, PYL_AIO_WRITE, r.owner_obj});
            else
                ev_push(st, r.token, 4, "");
            if (oneshot) {
                it->second.erase(it->second.begin() + (long)j);
                continue;
            }
        }
        j++;
    }
    if (it->second.empty())
        st.ready.erase(it);
}

// 就绪轮询线程唤醒通道（owner → helper）：UDP loopback 单字节
static void win_wake_send(AioState &st) {
    if (st.ready_wake_w == INVALID_SOCKET)
        return;
    char c = 1;
    send(st.ready_wake_w, &c, 1, 0);
}
static void win_wake_drain(AioState &st) {
    if (st.ready_wake_r == INVALID_SOCKET)
        return;
    char buf[64];
    while (recv(st.ready_wake_r, buf, (int)sizeof(buf), 0) > 0) {
    }
}

// 独立线程：WSAPoll 就绪表 → PQCS 投递 ready_ov，使事件循环线程可统一阻塞在 GQCS
// 上等待（IOCP 完成 / 跨线程唤醒 / 就绪命中），不再固定 2ms 分片轮询。
static void win_ready_thread_main(AioState *st) {
    std::vector<WSAPOLLFD> fds;
    std::vector<intptr_t> keys;
    std::vector<ReadyHit> hits;
    for (;;) {
        fds.clear();
        keys.clear();
        hits.clear();
        uint64_t gen = 0;
        bool pending = false;
        {
            std::lock_guard<std::mutex> g(st->ready_m);
            if (st->ready_stop) {
                st->ready_applied_gen = st->ready_gen;
                st->ready_cv.notify_all();
                break;
            }
            pending = st->ready_pending;
            if (!pending) {
                gen = st->ready_gen;
                for (auto &kv : st->ready) {
                    if (kv.second.empty())
                        continue;
                    WSAPOLLFD pfd;
                    memset(&pfd, 0, sizeof(pfd));
                    pfd.fd = fd_to_sock(kv.first);
                    for (const ReadyWatch &r : kv.second) {
                        if (r.mask & PYL_AIO_READ)
                            pfd.events |= POLLRDNORM;
                        if (r.mask & PYL_AIO_WRITE)
                            pfd.events |= POLLWRNORM;
                    }
                    if (!pfd.events)
                        continue;
                    fds.push_back(pfd);
                    keys.push_back(kv.first);
                }
            }
            st->ready_applied_gen = st->ready_gen;
            st->ready_cv.notify_all();
        }
        WSAPOLLFD wp;
        memset(&wp, 0, sizeof(wp));
        wp.fd = st->ready_wake_r;
        wp.events = POLLRDNORM;
        if (pending) {
            // 上一次就绪包尚未被 owner 消费：只等 ack/停止唤醒，避免重复堆积
            int n = WSAPoll(&wp, 1, -1);
            if (n < 0) {
                bool stop = false;
                {
                    std::lock_guard<std::mutex> g(st->ready_m);
                    stop = st->ready_stop;
                }
                if (stop)
                    break;
                Sleep(1);
                continue;
            }
            if (n > 0 && (wp.revents & (POLLRDNORM | POLLERR | POLLHUP | POLLNVAL)))
                win_wake_drain(*st);
            continue;
        }
        fds.push_back(wp);
        int n = WSAPoll(fds.data(), (ULONG)fds.size(), -1);
        if (n < 0) {
            bool stop = false;
            {
                std::lock_guard<std::mutex> g(st->ready_m);
                stop = st->ready_stop;
            }
            if (stop)
                break;
            Sleep(1);
            continue;
        }
        if (n == 0)
            continue;
        bool any = false;
        for (size_t i = 0; i < keys.size(); i++) {
            short re = fds[i].revents;
            if (re) {
                hits.push_back({keys[i], re, gen});
                any = true;
            }
        }
        if (fds.back().revents & (POLLRDNORM | POLLERR | POLLHUP | POLLNVAL))
            win_wake_drain(*st);
        if (!any)
            continue;
        bool stop = false;
        {
            std::lock_guard<std::mutex> g(st->ready_m);
            if (st->ready_stop) {
                stop = true;
            } else if (st->ready_gen == gen && !st->ready_pending) {
                for (const ReadyHit &h : hits)
                    st->ready_hits.push_back(h);
                st->ready_pending = true;
                if (!PostQueuedCompletionStatus(st->iocp, 0, 0, &st->ready_ov)) {
                    st->ready_pending = false;
                    st->ready_hits.clear();
                }
            }
        }
        if (stop)
            break;
    }
    {
        std::lock_guard<std::mutex> g(st->ready_m);
        st->ready_applied_gen = st->ready_gen;
        st->ready_cv.notify_all();
    }
}

static bool win_ready_ensure_thread(AioState &st) {
    if (st.ready_thread_started)
        return st.ready_thread_ok;
    st.ready_thread_started = true;
    SOCKET r = socket(AF_INET, SOCK_DGRAM, 0);
    SOCKET w = socket(AF_INET, SOCK_DGRAM, 0);
    if (r == INVALID_SOCKET || w == INVALID_SOCKET) {
        if (r != INVALID_SOCKET)
            closesocket(r);
        if (w != INVALID_SOCKET)
            closesocket(w);
        st.ready_thread_ok = false;
        return false;
    }
    struct sockaddr_in ar, aw;
    memset(&ar, 0, sizeof(ar));
    ar.sin_family = AF_INET;
    ar.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ar.sin_port = 0;
    memset(&aw, 0, sizeof(aw));
    aw.sin_family = AF_INET;
    aw.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    aw.sin_port = 0;
    int arlen = (int)sizeof(ar);
    int awlen = (int)sizeof(aw);
    if (bind(r, (struct sockaddr *)&ar, sizeof(ar)) != 0 || getsockname(r, (struct sockaddr *)&ar, &arlen) != 0 ||
        bind(w, (struct sockaddr *)&aw, sizeof(aw)) != 0 || getsockname(w, (struct sockaddr *)&aw, &awlen) != 0 ||
        connect(w, (struct sockaddr *)&ar, sizeof(ar)) != 0 || connect(r, (struct sockaddr *)&aw, sizeof(aw)) != 0) {
        closesocket(r);
        closesocket(w);
        st.ready_thread_ok = false;
        return false;
    }
    u_long nb = 1;
    ioctlsocket(r, FIONBIO, &nb);
    ioctlsocket(w, FIONBIO, &nb);
    st.ready_wake_r = r;
    st.ready_wake_w = w;
    try {
        st.ready_thread = std::thread(win_ready_thread_main, &st);
        st.ready_thread_ok = true;
    } catch (...) {
        closesocket(r);
        closesocket(w);
        st.ready_wake_r = st.ready_wake_w = INVALID_SOCKET;
        st.ready_thread_ok = false;
    }
    return st.ready_thread_ok;
}

static void win_ready_kick(AioState &st) {
    std::lock_guard<std::mutex> g(st.ready_m);
    if (!st.ready_stop)
        win_wake_send(st);
}

// owner 线程消费 helper 投递的就绪包（ready_ov 到达时调用）
static void win_ready_process(AioState &st) {
    std::lock_guard<std::mutex> g(st.ready_m);
    std::deque<ReadyHit> hits;
    hits.swap(st.ready_hits);
    for (const ReadyHit &h : hits) {
        if (h.gen != st.ready_gen)
            continue; // 快照后 ready 表已变：丢弃陈旧命中（电平触发会再报）
        win_ready_apply_locked(st, h.fd, h.revents);
    }
    st.ready_pending = false;
    if (!st.ready_stop)
        win_wake_send(st); // ack：允许 helper 重新轮询
}

// 后备（helper 线程起不来时）：同步 WSAPoll 探测，aio_poll 仍按 2ms 分片
bool win_poll_ready(AioState &st, int timeout_ms) {
    if (st.ready.empty())
        return false;
    std::vector<WSAPOLLFD> fds;
    std::vector<intptr_t> keys;
    {
        std::lock_guard<std::mutex> g(st.ready_m);
        for (auto &kv : st.ready) {
            if (kv.second.empty())
                continue;
            WSAPOLLFD pfd;
            memset(&pfd, 0, sizeof(pfd));
            pfd.fd = fd_to_sock(kv.first);
            for (const ReadyWatch &r : kv.second) {
                if (r.mask & PYL_AIO_READ)
                    pfd.events |= POLLRDNORM;
                if (r.mask & PYL_AIO_WRITE)
                    pfd.events |= POLLWRNORM;
            }
            if (!pfd.events)
                continue;
            fds.push_back(pfd);
            keys.push_back(kv.first);
        }
    }
    if (fds.empty())
        return false;
    int n = WSAPoll(fds.data(), (ULONG)fds.size(), timeout_ms);
    if (n <= 0)
        return false;
    std::lock_guard<std::mutex> g(st.ready_m);
    for (size_t i = 0; i < fds.size(); i++) {
        short re = fds[i].revents;
        if (!re)
            continue;
        win_ready_apply_locked(st, keys[i], re);
    }
    return true;
}
#endif

// ---------------- 提交接口 ----
int tok_alloc(AioState &st) {
    // next_token 是 int：递增不得到 INT_MAX 后溢出（有符号 UB），且回绕后不得撞上
    // 仍在 pending 的 token（watch_new 会覆盖 map 项 → watcher 永久泄漏）。
    const size_t tries = st.pending.size() + 1;
    for (size_t i = 0; i < tries; i++) {
        const int t = st.next_token;
        st.next_token = (t >= INT_MAX || t <= 0) ? 1 : t + 1;
        if (!st.pending.count(t))
            return t;
    }
    return st.next_token;
}

Watcher *watch_new(AioState &st, int fd, AioOp op, int token) {
    // 禁对含 std::string 的结构 memset（技术性 UB——换标准库实现/消毒器即炸）
    Watcher *w = new Watcher{};
    w->fd = fd;
    w->op = op;
    w->token = token;
    w->want = 0;
    st.pending[token] = w;
    return w;
}

// 返回 token；失败返回 -1（watcher 释放）
int aio_connect(AioState &st, int fd, const char *host, int port) {
    if (!aio_init(st))
        return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((unsigned short)port);
    // IP 字面量走 inet_pton 快路径（无系统解析、不阻塞事件循环）。
    // 注意：非字面量 host 仍同步调用 getaddrinfo（可能因慢 DNS 阻塞循环线程）；
    // 异步 socket 底座只承诺 IPv4 + IP 字面量/本地解析，hostname 建议上层预先异步解析。
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        struct addrinfo hints, *res = nullptr;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res)
            return -1;
        memcpy(&sa, res->ai_addr, sizeof(sa));
        freeaddrinfo(res);
        sa.sin_port = htons((unsigned short)port);
    }
    int token = tok_alloc(st);
#ifdef _WIN32
    if (!st.connect_ex) {
        GUID g = WSAID_CONNECTEX;
        DWORD d;
        WSAIoctl(fd_to_sock(fd), SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof(g), &st.connect_ex,
                 sizeof(st.connect_ex), &d, nullptr, nullptr);
    }
    if (!st.connect_ex || !set_blocking_hint_connect(fd)) {
        st.pending.erase(token);
        return -1;
    }
    Watcher *w = watch_new(st, fd, OP_CONNECT, token);
    w->aux_fd = 0;
    DWORD sent = 0;
    BOOL ok = st.connect_ex(fd_to_sock(fd), (struct sockaddr *)&sa, sizeof(sa), nullptr, 0, &sent, &w->ov);
    if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
        st.pending.erase(token);
        delete w;
        return -1;
    }
    return token;
#else
    int r = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (r == 0) { // 立即成功（环回常见）：直接完成
        ev_push(st, token, 0, "");
        return token;
    }
    if (errno != EINPROGRESS && errno != EWOULDBLOCK)
        return -1;
    Watcher *w = watch_new(st, fd, OP_CONNECT, token);
    watch_attach(st, w);
    return token;
#endif
}

int aio_recv(AioState &st, int fd, int maxlen) {
    if (!aio_init(st) || maxlen <= 0)
        return -1;
    int token = tok_alloc(st);
#ifdef _WIN32
    Watcher *w = watch_new(st, fd, OP_READ, token);
    w->buf.resize((size_t)maxlen);
    WSABUF wb;
    wb.len = (ULONG)maxlen;
    wb.buf = w->buf.data();
    DWORD flags = 0, recvd = 0;
    int r = WSARecv(fd_to_sock(fd), &wb, 1, &recvd, &flags, &w->ov, nullptr);
    if (r != 0 && WSAGetLastError() != WSA_IO_PENDING) {
        st.pending.erase(token);
        delete w;
        return -1;
    }
    return token;
#else
    Watcher *w = watch_new(st, fd, OP_READ, token);
    w->want = maxlen;
    watch_attach(st, w);
    return token;
#endif
}

int aio_send(AioState &st, int fd, const char *data, uint32_t len) {
    if (!aio_init(st))
        return -1;
    int token = tok_alloc(st);
#ifdef _WIN32
    Watcher *w = watch_new(st, fd, OP_WRITE, token);
    w->buf.assign(data, len);
    WSABUF wb;
    wb.len = (ULONG)len;
    wb.buf = w->buf.data();
    DWORD sent = 0;
    int r = WSASend(fd_to_sock(fd), &wb, 1, &sent, 0, &w->ov, nullptr);
    if (r != 0 && WSAGetLastError() != WSA_IO_PENDING) {
        st.pending.erase(token);
        delete w;
        // 与 POSIX 统一：同步失败也以 token + status=2 错误事件上报（不返回 -1 让 native 抛同步异常）
        err_push(st, token, "send failed");
        return token;
    }
    return token;
#else
    // 同 fd 已有排队写（残余 OP_WRITE 或未完成的 OP_CONNECT）：新写必须排队在队尾，
    // 否则后一个 send 会越过前一个只发了一半的残余字节，破坏 TCP 字节序。
    auto fit = st.fds.find(fd);
    if (fit != st.fds.end() && !fit->second.wr.empty()) {
        Watcher *w = watch_new(st, fd, OP_WRITE, token);
        w->buf.assign(data, len);
        w->want = 0;
        watch_attach(st, w);
        return token;
    }
    // 先同步尝试一次（非阻塞）：全发完立即完成；部分/EAGAIN 转残余 watcher
    ssize_t n;
    do {
        n = len ? send(fd, data, len, MSG_NOSIGNAL) : 0;
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        err_push(st, token, strerror(errno)); // 真错误（EBADF/EPIPE…）立即完成，旧版注册 watcher 永久挂起
        return token;
    }
    if (n >= 0 && (uint32_t)n == len) {
        ev_push(st, token, 0, std::to_string(len));
        return token;
    }
    Watcher *w = watch_new(st, fd, OP_WRITE, token);
    w->buf.assign(data, len);
    w->want = n > 0 ? (uint32_t)n : 0;
    watch_attach(st, w);
    return token;
#endif
}

int aio_accept(AioState &st, int lfd) {
    if (!aio_init(st))
        return -1;
    int token = tok_alloc(st);
#ifdef _WIN32
    if (!st.accept_ex) {
        GUID g = WSAID_ACCEPTEX;
        DWORD d;
        WSAIoctl(fd_to_sock(lfd), SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof(g), &st.accept_ex,
                 sizeof(st.accept_ex), &d, nullptr, nullptr);
    }
    if (!st.accept_ex) {
        st.pending.erase(token);
        return -1;
    }
    Watcher *w = watch_new(st, lfd, OP_ACCEPT, token);
    w->aux_fd = sock_create(st); // 预建 socket（AcceptEx 要求）
    if (w->aux_fd < 0) {
        st.pending.erase(token);
        delete w;
        return -1;
    }
    w->buf.resize(88); // 2×(sizeof(sockaddr_in)+16)
    DWORD recvd = 0;
    BOOL ok = st.accept_ex(fd_to_sock(lfd), fd_to_sock(w->aux_fd), w->buf.data(), 0, 40, 40, &recvd, &w->ov);
    if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
        int c = w->aux_fd;
        st.pending.erase(token);
        delete w;
        closesocket(fd_to_sock(c));
        return -1;
    }
    return token;
#else
    Watcher *w = watch_new(st, lfd, OP_ACCEPT, token);
    watch_attach(st, w);
    return token;
#endif
}

void aio_close_fd(AioState &st, int fd) {
#ifdef _WIN32
    for (auto &kv : st.pending) {
        Watcher *w = kv.second;
        if (w->fd == fd && !w->closed) {
            w->closed = true;
            CancelIoEx((HANDLE)fd_to_sock(fd), &w->ov);
            err_push(st, w->token, "socket closed"); // 与 POSIX 统一：挂起操作以错误事件完成，避免等待方永久挂起
        }
    }
    // 就绪登记与已排队的就绪回调一并摘除：否则 WSAPoll 仍轮询旧句柄（可能已被复用的
    // 同值 socket 会串号），排队回调还会在已关闭的 fd 上执行
    bool need_wait = false;
    uint64_t target_gen = 0;
    {
        std::lock_guard<std::mutex> g(st.ready_m);
        auto it = st.ready.find(fd);
        if (it != st.ready.end()) {
            st.ready.erase(it);
            target_gen = ++st.ready_gen;
            need_wait = st.ready_thread_ok && !st.ready_stop;
        }
    }
    win_ready_kick(st);
    if (need_wait) {
        std::unique_lock<std::mutex> lk(st.ready_m);
        st.ready_cv.wait_for(lk, std::chrono::milliseconds(50),
                             [&] { return st.ready_applied_gen >= target_gen || st.ready_stop; });
    }
    st.fires.erase(std::remove_if(st.fires.begin(), st.fires.end(), [&](const WatchFire &f) { return f.fd == fd; }),
                   st.fires.end());
    closesocket(fd_to_sock(fd)); // 挂起 op 以 ABORTED 完成 → dispatch 静默丢弃
#else
    auto it = st.fds.find(fd);
    if (it != st.fds.end()) {
        std::vector<Watcher *> kill = it->second.rd;   // 拷贝出该 fd 的全部 watcher（随后摘表项）
        kill.insert(kill.end(), it->second.wr.begin(), // 就绪型无 abort 事件——直接释放并从 pending 摘除
                    it->second.wr.end());
        st.fds.erase(it);
        for (Watcher *w : kill) {
            st.pending.erase(w->token);
            err_push(st, w->token, "socket closed"); // 关闭即取消挂起操作：通知等待方，避免永久挂起
            delete w;
        }
#if defined(AIO_BACKEND_EPOLL)
        epoll_ctl(st.pollfd, EPOLL_CTL_DEL, fd, nullptr);
#elif defined(AIO_BACKEND_KQUEUE)
        struct kevent ch[2];
        EV_SET(&ch[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
        EV_SET(&ch[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
        kevent(st.pollfd, ch, 2, nullptr, 0, nullptr);
#endif
    }
    // 就绪登记与已排队 fire 必须无条件摘除：oneshot 已把 fd 从 st.fds 移除并留下 fire，
    // 若只在 fds 命中时清，关闭后仍会执行该 fd 的回调。
    {
        auto rit = st.ready.find(fd);
        if (rit != st.ready.end())
            st.ready.erase(rit);
    }
    st.fires.erase(std::remove_if(st.fires.begin(), st.fires.end(), [&](const WatchFire &f) { return f.fd == fd; }),
                   st.fires.end());
    close(fd);
#endif
}

int aio_listen(AioState &st, int port) {
    int fd = sock_create(st);
    if (fd < 0)
        return -1;
#ifndef _WIN32
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)); // 固定端口重启避免 TIME_WAIT EADDRINUSE
#endif
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 独立运行：仅环回监听（安全默认）
    sa.sin_port = htons((unsigned short)port);
    if (bind(fd_to_sock(fd), (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        aio_close_fd(st, fd);
        return -1;
    }
    if (listen(fd_to_sock(fd), 128) != 0) {
        aio_close_fd(st, fd);
        return -1;
    }
    return fd;
}

int aio_local_port(int fd) {
    struct sockaddr_in sa;
    socklen_t sl = sizeof(sa);
    if (getsockname(fd_to_sock(fd), (struct sockaddr *)&sa, &sl) != 0)
        return 0;
    return ntohs(sa.sin_port);
}

size_t aio_pending(AioState &st) {
#ifdef _WIN32
    size_t n = 0;
    for (const auto &kv : st.pending)
        if (!kv.second->closed)
            n++; // 已关闭 watcher 等 ABORTED 完成包回收，不再计入挂起
    {
        std::lock_guard<std::mutex> g(st.ready_m);
        for (const auto &kv : st.ready)
            n += kv.second.size();
    }
#else
    size_t n = st.pending.size();
    for (const auto &kv : st.fds)
        n += kv.second.rdy.size();
#endif
    return n;
}

// poll 一批（timeout ms，-1 无限）→ 事件已在 st.events；跨线程唤醒 = 提前返回
void aio_poll(AioState &st, int timeout_ms) {
    if (!aio_init(st))
        return;
    if (!st.events.empty() || !st.fires.empty())
        timeout_ms = 0; // 已有待取事件/回调：禁止阻塞 poll
#ifdef AIO_BACKEND_IOCP
    // v6：就绪登记由独立轮询线程 WSAPoll 后经 PQCS 投递 ready_ov；本线程始终只阻塞在
    // GQCS 上（IOCP 完成 / 跨线程唤醒 / 就绪包统一唤醒），无固定 2ms 分片轮询。
    // helper 线程起不来时才退回旧的 2ms 分片探测。
    if (!st.ready.empty()) {
        if (!st.ready_thread_started)
            (void)win_ready_ensure_thread(st);
        if (!st.ready_thread_ok) {
            if (win_poll_ready(st, 0))
                timeout_ms = 0;
            else if (timeout_ms < 0 || timeout_ms > 2)
                timeout_ms = 2;
        }
    }
    DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
    for (int batch = 0; batch < 64; batch++) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED *ov = nullptr;
        BOOL ok = GetQueuedCompletionStatus(st.iocp, &bytes, &key, &ov, ms);
        if (!ov)
            break; // 超时/空
        if (ov == &st.wake_ov)
            break;                // 跨线程唤醒：立即返回（事件可能为空）
        if (ov == &st.ready_ov) { // 就绪轮询线程投递：消费命中后返回给脚本
            win_ready_process(st);
            break;
        }
        ms = 0; // 本批后续不再等待
        // ov → watcher
        Watcher *w = (Watcher *)((char *)ov - offsetof(Watcher, ov));
        if (!st.pending.count(w->token) || st.pending[w->token] != w)
            continue;
        int werr = ok ? 0 : GetLastError();
        if (!iocp_dispatch(st, w, ok, bytes, werr))
            continue; // 已续发：watcher 仍在途
        st.pending.erase(w->token);
        delete w;
        w = nullptr; // R12：规范 §8 释放后置空
    }
#else
    // POSIX：等一批就绪 → 逐 watcher 执行 syscall（转完成）
    std::vector<std::pair<int, bool>> ready; // fd, writable
#if defined(AIO_BACKEND_EPOLL)
    struct epoll_event evs[64];
    int timeout = timeout_ms < 0 ? -1 : timeout_ms;
    int n = epoll_wait(st.pollfd, evs, 64, timeout);
    for (int i = 0; i < n; i++) {
        // 先拷进局部变量再入队：epoll_event 是 packed 结构，GCC 14 起不允许把它的字段绑定到引用（pair
        // 的初始化列表形参是 const T&）
        int fd = evs[i].data.fd;
        if (fd == st.wake_fd) {
            wake_drain(st);
            continue;
        }
        bool bad = (evs[i].events & (EPOLLERR | EPOLLHUP)) != 0;
        bool wr = bad || (evs[i].events & EPOLLOUT);
        bool rd = bad || (evs[i].events & EPOLLIN);
        // 每兴趣恰一条（原 rd&&!wr 分支重复入队同一读 watcher，rd&&wr 三条）
        if (rd)
            ready.push_back({fd, false});
        if (wr)
            ready.push_back({fd, true});
    }
#elif defined(AIO_BACKEND_KQUEUE)
    struct kevent kevs[64];
    struct timespec ts;
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000;
    }
    int n = kevent(st.pollfd, nullptr, 0, kevs, 64, timeout_ms < 0 ? nullptr : &ts);
    for (int i = 0; i < n; i++) {
        if ((int)kevs[i].ident == st.wake_fd) {
            wake_drain(st);
            continue;
        }
        ready.push_back({(int)kevs[i].ident, kevs[i].filter == EVFILT_WRITE});
    }
#else // SELECT 后备
    fd_set rs, ws;
    FD_ZERO(&rs);
    FD_ZERO(&ws);
    int maxfd = 0;
    std::vector<int> fds;
    std::vector<int> bad_fds; // 越界 fd：先推错，循环后摘除 watcher（旧版每次 poll 重复推错且永不释放）
    for (auto &kv : st.fds) {
        int fd = kv.first;
        // select 的 fd_set 是固定位图：越界的 fd 无法关注，直接按错误完成
        if (fd < 0 || fd >= FD_SETSIZE) {
            for (Watcher *w : kv.second.rd)
                err_push(st, w->token, "fd >= FD_SETSIZE (select backend)");
            for (Watcher *w : kv.second.wr)
                err_push(st, w->token, "fd >= FD_SETSIZE (select backend)");
            bad_fds.push_back(fd);
            continue;
        }
        if (!kv.second.rd.empty() || rdy_want(kv.second.rdy, PYL_AIO_READ))
            FD_SET(fd, &rs);
        if (!kv.second.wr.empty() || rdy_want(kv.second.rdy, PYL_AIO_WRITE))
            FD_SET(fd, &ws);
        if (fd > maxfd)
            maxfd = fd;
        fds.push_back(fd);
    }
    for (int fd : bad_fds) {
        auto it = st.fds.find(fd);
        if (it == st.fds.end())
            continue;
        for (Watcher *w : it->second.rd) {
            st.pending.erase(w->token);
            delete w;
            w = nullptr;
        }
        for (Watcher *w : it->second.wr) {
            st.pending.erase(w->token);
            delete w;
            w = nullptr;
        }
        st.fds.erase(it);
    }
    if (st.wake_fd >= 0 && st.wake_fd < FD_SETSIZE) { // 唤醒管道读端常驻读集
        FD_SET(st.wake_fd, &rs);
        if (st.wake_fd > maxfd)
            maxfd = st.wake_fd;
    }
    struct timeval tv;
    if (timeout_ms >= 0) {
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = timeout_ms % 1000 * 1000;
    }
    int n = select(maxfd + 1, &rs, &ws, nullptr, timeout_ms < 0 ? nullptr : &tv);
    if (st.wake_fd >= 0 && n > 0 && FD_ISSET(st.wake_fd, &rs))
        wake_drain(st);
    if (n > 0)
        for (int fd : fds) {
            if (FD_ISSET(fd, &ws))
                ready.push_back({fd, true});
            if (FD_ISSET(fd, &rs))
                ready.push_back({fd, false});
        }
#endif
    posix_ready_emit(st, ready); // v6：先发就绪事件（随后操作分发可能摘表项）
    for (auto &r : ready) {
        int fd = r.first;
        if (r.second) {
            // 写侧严格队首推进：同一 fd 仅允许最前面的 watcher（OP_CONNECT / OP_WRITE）前进，
            // 前一个写只发了一半时后续排队写必须等待，避免并发 aio_send 交错字节流。
            for (;;) {
                auto cur = st.fds.find(fd);
                if (cur == st.fds.end() || cur->second.wr.empty())
                    break;
                Watcher *w = cur->second.wr.front();
                size_t before = st.events.size();
                posix_dispatch_ready(st, w);
                if (st.events.size() > before) { // 已完成/出错：释放队首，继续尝试下一个排队写
                    watch_detach(st, w);
                    st.pending.erase(w->token);
                    delete w;
                    w = nullptr;
                    continue;
                }
                break; // 部分发送 / EAGAIN / 连接仍在途：保留队首，后续等待
            }
            continue;
        }
        auto it = st.fds.find(fd);
        if (it == st.fds.end())
            continue;
        // 读侧的全部 watcher
        // 逐个推进（拷贝一份：分发中会摘除）。电平触发下一次还会再报，取不到的（EAGAIN）留在表里等下次
        std::vector<Watcher *> ws = it->second.rd;
        for (Watcher *w : ws) {
            auto cur = st.fds.find(fd);
            if (cur == st.fds.end())
                break; // 表项已在前序分发包里被整体摘除（如 close）
            std::vector<Watcher *> &live = cur->second.rd;
            bool still = false;
            for (Watcher *x : live)
                still = still || x == w;
            if (!still)
                continue;
            size_t before = st.events.size();
            posix_dispatch_ready(st, w);
            if (st.events.size() > before) { // 已完成：释放
                watch_detach(st, w);
                st.pending.erase(w->token);
                delete w;
            }
        }
    }
#endif
}

} // namespace

// ---------------- VM 桥（runtime.cpp 经由；全部 per-VM） ----
int pyl_aio_socket(VM &vm) { return sock_create(*aio_get(vm)); }
int pyl_aio_listen(VM &vm, int port) { return aio_listen(*aio_get(vm), port); }
int pyl_aio_local_port(VM &vm, int fd) {
    (void)vm;
    return aio_local_port(fd);
}
int pyl_aio_connect(VM &vm, int fd, const char *host, int port) { return aio_connect(*aio_get(vm), fd, host, port); }
int pyl_aio_recv(VM &vm, int fd, int maxlen) { return aio_recv(*aio_get(vm), fd, maxlen); }
int pyl_aio_send(VM &vm, int fd, const char *data, uint32_t len) { return aio_send(*aio_get(vm), fd, data, len); }
int pyl_aio_accept(VM &vm, int lfd) { return aio_accept(*aio_get(vm), lfd); }
void pyl_aio_close(VM &vm, int fd) { aio_close_fd(*aio_get(vm), fd); }
size_t pyl_aio_pending(VM &vm) { return aio_pending(*aio_get(vm)); }
// v6：在 owner 线程执行一次插件回调（ext 实参 = [payload]）。
// 本地 catch 落点保护：回调抛错时恢复 VM 上下文后重抛给脚本层（循环顶层口径）。
static void invoke_ext_cb(VM &vm, pyl_cfun_t fn, void *user, pyl_value payload, PluginObj *owner_obj = nullptr,
                          bool is_abi_handle = true) {
    if (!fn)
        return;
    uint32_t ab = vm.co->vs.top;
    uint32_t volatile save_base = vm.ext_args_base;
    int32_t volatile save_n = vm.ext_nargs;
    Value save_kw_v = vm.ext_kw ? v_ptrv(vm.ext_kw) : VAL_NONE;
    Root<Value> lp_skw(RootLocalTag{}, vm, save_kw_v);
    // 保存/恢复原 ext_self：回调期间 vm.ext_self 可能被 owner_obj 覆盖，若原对象仅靠
    // vm.ext_self 保活，GC 会将其回收；地址锚根同时保证（若未来类型可搬）指针随搬迁更新。
    Value save_self_v = vm.ext_self ? v_ptrv(vm.ext_self) : VAL_NONE;
    Root<Value> lp_ss(RootLocalTag{}, vm, save_self_v);
    vm.ext_args_base = ab;
    vm.ext_nargs = 1;
    vm.ext_kw = nullptr;
    if (owner_obj)
        vm.ext_self = owner_obj;
    Coroutine *volatile co0 = vm.co;
    Frame *volatile ci0 = vm.co->ci;
    uint32_t volatile top0 = ab; // 落点只回退到进入时水位：stack_ensure 失败时 ab+1 可能越界
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile save_abi_floor = vm.abi_temp_floor;
    uint32_t abi_base = abi_frame_mark(vm);
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    vm.abi_temp_floor = abi_base;
    try {
        {
            // ABI v8：payload 是"立即数或句柄"，ext 实参槽必须放解码后的 Value（api->arg 直接读栈）。
            // 解码放在受保护落点内：陈旧句柄 pyl_error 走本层 catch，不穿透插件 C 栈帧（审计-11 M8）。
            Value pv = is_abi_handle ? abi_handle_get(vm, payload) : payload;
            stack_ensure(vm, vm.co, ab + 1);
            vm.co->vs.slots[ab] = pv;
            vm.co->vs.top = ab + 1;
            if (vm.co->vs.dead_wm < ab + 1)
                vm.co->vs.dead_wm = ab + 1;
            fn(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, ab, 1, nullptr, user);
            // ABI v9 非抛出 raise：C 回调正常返回后必须在这里把挂起异常重新抛成 PylThrown，
            // 否则 aio 通知链会静默吞掉插件错误。
            if (vm.err_pending)
                throw PylThrown{};
        }
    } catch (const PylThrown &) {
        pyl_land_recover(vm, co0, ci0, top0, entry_roots_n, pause_d0, addr_root_n0);
        abi_frame_release(vm, abi_base);
        vm.abi_temp_floor = save_abi_floor;
        vm.ext_self = (v_is_ptr(save_self_v) && v_ptr(save_self_v)) ? (PluginObj *)v_ptr(save_self_v) : nullptr;
        vm.ext_args_base = save_base;
        vm.ext_nargs = save_n;
        vm.ext_kw = v_is_ptr(save_kw_v) ? (Dict *)v_ptr(save_kw_v) : nullptr;
        stack_shrink_top(vm.co, ab);
        throw;
    } catch (...) {
        pyl_land_recover(vm, co0, ci0, top0, entry_roots_n, pause_d0, addr_root_n0);
        abi_frame_release(vm, abi_base);
        vm.abi_temp_floor = save_abi_floor;
        vm.ext_self = (v_is_ptr(save_self_v) && v_ptr(save_self_v)) ? (PluginObj *)v_ptr(save_self_v) : nullptr;
        vm.ext_args_base = save_base;
        vm.ext_nargs = save_n;
        vm.ext_kw = v_is_ptr(save_kw_v) ? (Dict *)v_ptr(save_kw_v) : nullptr;
        stack_shrink_top(vm.co, ab);
        throw;
    }
    abi_frame_release(vm, abi_base);
    vm.abi_temp_floor = save_abi_floor;
    vm.ext_self = (v_is_ptr(save_self_v) && v_ptr(save_self_v)) ? (PluginObj *)v_ptr(save_self_v) : nullptr;
    vm.ext_args_base = save_base;
    vm.ext_nargs = save_n;
    vm.ext_kw = v_is_ptr(save_kw_v) ? (Dict *)v_ptr(save_kw_v) : nullptr;
    stack_shrink_top(vm.co, ab);
}

// poll + 取事件（转脚本 list[tuple(token,status,payload)]；GC pin 由调用方管理）payload
void pyl_aio_poll_take(VM &vm, int timeout_ms, Handle<List> hout) {
    Value outv = hout.value();
    Root<Value> lp_out(RootLocalTag{}, vm, outv);
    AioState &st = *aio_get(vm);
    aio_poll(st, timeout_ms);
    // v6：先执行就绪回调（aio_watch_cb）——回调里可能继续 aio_post/调脚本回调
    while (!st.fires.empty()) {
        WatchFire f = st.fires.front();
        st.fires.pop_front();
        RootScope scope(vm);
        bool has_own = f.owner_obj != nullptr;
        RootScope::Slot sown{0};
        if (has_own)
            sown = scope.slot(v_ptrv(f.owner_obj)); // 先钉住 owner 再分配 token
        RootScope::Slot stok = scope.slot(pyl_int(vm, f.token));
        PluginObj *own = nullptr;
        if (has_own) {
            Value ov = scope.get(sown);
            if (v_is_ptr(ov) && v_ptr(ov))
                own = (PluginObj *)v_ptr(ov);
        }
        invoke_ext_cb(vm, f.fn, f.user, scope.get(stok), own, false);
    }
    while (!st.events.empty()) {
        AioEvent &e = st.events.front();
        RootScope scope(vm);
        Value pv = e.status == 2 ? v_ptrv(pyl_str_new(vm, e.payload.data(), (uint32_t)e.payload.size(), false))
                                 : v_ptrv(pyl_new_bytes(vm, e.payload.data(), (uint32_t)e.payload.size()));
        RootScope::Slot spv = scope.slot(pv);
        RootScope::Slot stok = scope.slot(pyl_int(vm, e.token));
        RootScope::Slot sst = scope.slot(pyl_int(vm, e.status));
        Tuple *tup = pyl_new_tuple_n(vm, 3);
        tup->items[0] = scope.get(stok);
        tup->items[1] = scope.get(sst);
        tup->items[2] = scope.get(spv);
        tup->len = 3;
        if (gc_fill_barrier_needed(vm, (GCObject *)tup))
            for (int i = 0; i < 3; i++)
                gc_barrier(vm, (GCObject *)tup, tup->items[i]);
        RootScope::Slot stup = scope.slot(v_ptrv(tup));
        list_push(vm, (List *)v_ptr(outv), scope.get(stup));
        st.events.pop_front();
    }
}

struct AioKeptGuard {
    AioState &st;
    std::deque<AioEvent> &kept;
    ~AioKeptGuard() {
        while (!kept.empty()) {
            st.events.push_front(std::move(kept.back()));
            kept.pop_back();
        }
    }
};

size_t pyl_aio_poll_events(VM &vm, int timeout_ms, PylAioEventFn cb, void *ud) {
    if (!cb)
        return 0;
    AioState &st = *aio_get(vm);
    aio_poll(st, timeout_ms);
    // 先执行插件就绪回调（aio_watch_cb）；再按消费/保留协议分发事件。
    while (!st.fires.empty()) {
        WatchFire f = st.fires.front();
        st.fires.pop_front();
        RootScope scope(vm);
        bool has_own = f.owner_obj != nullptr;
        RootScope::Slot sown{0};
        if (has_own)
            sown = scope.slot(v_ptrv(f.owner_obj));
        RootScope::Slot stok = scope.slot(pyl_int(vm, f.token));
        PluginObj *own = nullptr;
        if (has_own) {
            Value ov = scope.get(sown);
            if (v_is_ptr(ov) && v_ptr(ov))
                own = (PluginObj *)v_ptr(ov);
        }
        invoke_ext_cb(vm, f.fn, f.user, scope.get(stok), own, false);
    }
    if (st.events.empty())
        return 0;
    std::deque<AioEvent> kept;
    AioKeptGuard kg{st, kept};
    size_t consumed = 0;
    while (!st.events.empty()) {
        AioEvent e = std::move(st.events.front());
        st.events.pop_front();
        if (cb(ud, e.token, e.status, e.payload.data(), (uint32_t)e.payload.size()))
            consumed++;
        else
            kept.push_back(std::move(e));
    }
    return consumed;
}

// 登记跨线程等待前调用（owner 线程）：确保底座与唤醒通道就绪——此后任意线程的 pyl_aio_wake
// 必有有效投递目标（消息不丢失的前置）。
void *pyl_aio_warm(VM &vm) {
    AioState &st = *aio_get(vm);
    if (!aio_init(st))
        return nullptr; // 底座建不起来时不得缓存坏 AioWake
    if (!st.wake) {
        AioWake *w = new AioWake();
#ifdef AIO_BACKEND_IOCP
        w->iocp = st.iocp;
        w->wake_ov = &st.wake_ov;
#else
        w->wake_wfd = st.wake_wfd;
#endif
        st.wake = w;
    }
    return (void *)st.wake;
}

// 本 VM 的唤醒句柄；未 warm 过（或未建状态）返回 nullptr
void *pyl_aio_wake_handle(VM &vm) {
    AioState *st = (AioState *)vm.aio_state;
    return (st && st->wake) ? (void *)st->wake : nullptr;
}

void pyl_aio_wake_ref(void *wake_handle) {
    if (!wake_handle)
        return;
    ((AioWake *)wake_handle)->refs.fetch_add(1, std::memory_order_relaxed);
}

void pyl_aio_wake_unref(void *wake_handle) {
    if (!wake_handle)
        return;
    AioWake *w = (AioWake *)wake_handle;
    if (w->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        delete w;
}

// 锁内投递唤醒（pyl_aio_wake / pyl_aio_post 共用；调用方已持 w->m）
bool wake_post_locked(AioWake *w) {
#ifdef AIO_BACKEND_IOCP
    if (!w->iocp)
        return false;
    return PostQueuedCompletionStatus(w->iocp, 0, 0, w->wake_ov) != 0;
#else
    if (w->wake_wfd < 0)
        return false;
    char c = 1;
    ssize_t n;
    do {
        n = write(w->wake_wfd, &c, 1);
    } while (n < 0 && errno == EINTR); // 信号中断重试，避免已入队 AioPost 丢失唤醒
    if (n == 1)
        return true;
    // EAGAIN/EWOULDBLOCK（管道满）= 已有未取唤醒，语义达成（原返回 false 被当投递失败）
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
#endif
}

// 跨线程唤醒（任意线程）：目标 VM 阻塞中的 poll 提前返回。
bool pyl_aio_wake(void *wake_handle) {
    AioWake *w = (AioWake *)wake_handle;
    if (!w)
        return false;
    std::lock_guard<std::mutex> g(w->m);
    if (w->closed)
        return false;
    return wake_post_locked(w);
}

// v6：把回调排入事件循环线程（任意线程）。payload 须调用方事先 pin。
int pyl_aio_post(void *wake_handle, void *owner, pyl_cfun_t fn, void *user, pyl_value payload, uint32_t flags) {
    AioWake *w = (AioWake *)wake_handle;
    if (!w || !fn)
        return 0;
    std::lock_guard<std::mutex> g(w->m);
    if (w->closed)
        return 0;
    w->posts.push_back(AioPost{owner, fn, user, payload, flags});
    wake_post_locked(w);
    return 1;
}

// v6：登记 fd 就绪兴趣（仅 owner 线程）。返回 0 成功 / -1 失败（fd 不可等待）。
int pyl_aio_watch(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags) {
    return pyl_aio_watch_cb(vm, owner, fd, mask, token, flags, nullptr, nullptr);
}

int pyl_aio_watch_cb(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags, pyl_cfun_t fn,
                     void *user, PluginObj *owner_obj) {
    if (!(mask & (PYL_AIO_READ | PYL_AIO_WRITE)))
        return -1;
#ifdef _WIN32
    if (fd == (intptr_t)INVALID_SOCKET)
        return -1;
#else
    if (fd < 0 || fd > INT_MAX)
        return -1;
#endif
    AioState &st = *aio_get(vm);
    if (!aio_init(st))
        return -1;
    ReadyWatch r{token, mask, flags, owner, fn, user, owner_obj};
#ifdef _WIN32
    // Windows 只有 socket 可用 WSAPoll 等：非 socket 句柄在注册期直接失败
    int type = 0, tl = (int)sizeof(type);
    if (getsockopt(fd_to_sock(fd), SOL_SOCKET, SO_TYPE, (char *)&type, &tl) != 0)
        return -1;
    {
        std::lock_guard<std::mutex> g(st.ready_m);
        st.ready[fd].push_back(r);
        st.ready_gen++;
    }
    if (win_ready_ensure_thread(st))
        win_ready_kick(st);
#else
    int pfd = (int)fd;
    // fd 有效性先探一次（已关闭 → -1；epoll_ctl/kevent 注册失败必须回滚并报错）
    if (fcntl(pfd, F_GETFD) < 0)
        return -1;
#if defined(AIO_BACKEND_SELECT)
    if (pfd >= FD_SETSIZE)
        return -1; // select fd_set 位图越界不可等待
#endif
    st.fds[pfd].rdy.push_back(r);
    if (!fd_rearm(st, pfd)) {
        auto it = st.fds.find(pfd);
        if (it != st.fds.end()) {
            if (!it->second.rdy.empty())
                it->second.rdy.pop_back();
            if (it->second.rd.empty() && it->second.wr.empty() && it->second.rdy.empty())
                st.fds.erase(it);
            else
                (void)fd_rearm(st, pfd); // 恢复已有 watcher 的内核注册
        }
        return -1;
    }
#endif
    return 0;
}

int pyl_aio_unwatch(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token) {
    AioState *sp = (AioState *)vm.aio_state;
    if (!sp)
        return -1;
    AioState &st = *sp;
    // 只摘请求的位：按 mask 重叠判定会整条删除，丢掉未取消的另一方向兴趣（审计-11 M8）。
    bool hit = false;
#ifdef _WIN32
    bool need_wait = false;
    uint64_t target_gen = 0;
    {
        std::lock_guard<std::mutex> g(st.ready_m);
        auto it = st.ready.find(fd);
        if (it != st.ready.end()) {
            auto &v = it->second;
            for (size_t i = 0; i < v.size();) {
                ReadyWatch &r = v[i];
                if (r.token == token && (!owner || r.owner == owner) && (r.mask & mask)) {
                    r.mask &= ~mask;
                    hit = true;
                    if (!r.mask) {
                        v.erase(v.begin() + (std::ptrdiff_t)i);
                        continue;
                    }
                }
                i++;
            }
            if (v.empty())
                st.ready.erase(it);
            if (hit) {
                target_gen = ++st.ready_gen;
                need_wait = st.ready_thread_ok && !st.ready_stop;
            }
        }
    }
    if (hit) {
        win_ready_kick(st);
        if (need_wait) {
            std::unique_lock<std::mutex> lk(st.ready_m);
            st.ready_cv.wait(lk, [&] { return st.ready_applied_gen >= target_gen || st.ready_stop; });
        }
    }
#else
    if (fd < 0 || fd > INT_MAX)
        return -1;
    int pfd = (int)fd;
    auto it = st.fds.find(pfd);
    if (it != st.fds.end()) {
        auto &v = it->second.rdy;
        for (size_t i = 0; i < v.size();) {
            ReadyWatch &r = v[i];
            if (r.token == token && (!owner || r.owner == owner) && (r.mask & mask)) {
                r.mask &= ~mask;
                hit = true;
                if (!r.mask) {
                    v.erase(v.begin() + (std::ptrdiff_t)i);
                    continue;
                }
            }
            i++;
        }
        if (it->second.rd.empty() && it->second.wr.empty() && it->second.rdy.empty()) {
            fd_rearm(st, pfd); // 全空：先从 poller 注销
            st.fds.erase(it);
        } else if (hit) {
            fd_rearm(st, pfd); // 掩码变化：重挂兴趣
        }
    }
#endif
    size_t fires_before = st.fires.size();
    st.fires.erase(std::remove_if(st.fires.begin(), st.fires.end(),
                                  [&](const WatchFire &f) {
                                      return f.fd == fd && f.token == token && (f.bit & mask) != 0 &&
                                             (!owner || f.owner == owner);
                                  }),
                   st.fires.end());
    if (st.fires.size() != fires_before)
        hit = true;
    return hit ? 0 : -1;
}

// GC 回收插件对象：摘除其全部就绪登记、丢弃其排队回调（不调用任何插件代码）
void pyl_aio_release_owner(VM &vm, void *owner) {
    AioState *sp = (AioState *)vm.aio_state;
    if (!sp || !owner)
        return;
    AioState &st = *sp;
    auto own = [&](const ReadyWatch &r) { return r.owner == owner; };
#ifdef _WIN32
    bool changed = false;
    bool need_wait = false;
    uint64_t target_gen = 0;
    {
        std::lock_guard<std::mutex> g(st.ready_m);
        for (auto it = st.ready.begin(); it != st.ready.end();) {
            size_t before = it->second.size();
            it->second.erase(std::remove_if(it->second.begin(), it->second.end(), own), it->second.end());
            if (it->second.size() != before)
                changed = true;
            if (it->second.empty())
                it = st.ready.erase(it);
            else
                ++it;
        }
        if (changed) {
            target_gen = ++st.ready_gen;
            need_wait = st.ready_thread_ok && !st.ready_stop;
        }
    }
    if (changed) {
        win_ready_kick(st);
        if (need_wait) {
            std::unique_lock<std::mutex> lk(st.ready_m);
            st.ready_cv.wait(lk, [&] { return st.ready_applied_gen >= target_gen || st.ready_stop; });
        }
    }
#else
    for (auto it = st.fds.begin(); it != st.fds.end();) {
        size_t before = it->second.rdy.size();
        it->second.rdy.erase(std::remove_if(it->second.rdy.begin(), it->second.rdy.end(), own), it->second.rdy.end());
        if (it->second.rd.empty() && it->second.wr.empty() && it->second.rdy.empty()) {
            int fd = it->first;
            fd_rearm(st, fd);
            it = st.fds.erase(it);
        } else {
            if (it->second.rdy.size() != before)
                fd_rearm(st, it->first);
            ++it;
        }
    }
#endif
    st.fires.erase(
        std::remove_if(st.fires.begin(), st.fires.end(), [&](const WatchFire &f) { return f.owner == owner; }),
        st.fires.end());
    if (st.wake) {
        std::lock_guard<std::mutex> g(st.wake->m);
        auto &q = st.wake->posts;
        q.erase(std::remove_if(q.begin(), q.end(), [&](const AioPost &p) { return p.owner == owner; }), q.end());
    }
}

int pyl_aio_running(VM &vm) { return vm.aio_loop_running ? 1 : 0; }

// v6：在事件循环线程执行 aio_post 排队的回调（_run_once 每轮顶部调用）。
// 逐条从队列弹出执行（不建本地容器——回调抛错时不会跳过容器析构）。
// GC 标记期枚举 aio_post 队列（owner 线程 STW）。回调只准 gc_mark_value/改写槽，禁分配/禁 VM api；
// 与 pyl_aio_post / drain / release_owner 共用 w->m，锁内只做纯枚举/槽写回。
void pyl_aio_mark_posts(VM &vm, void (*cb)(void *ud, Value *slot), void *ud) {
    if (!cb)
        return;
    AioState *sp = (AioState *)vm.aio_state;
    if (!sp || !sp->wake)
        return;
    AioWake *w = sp->wake;
    std::lock_guard<std::mutex> g(w->m);
    if (w->closed)
        return;
    for (AioPost &p : w->posts)
        // payload 可为 ABI v8 句柄：句柄表本身由 gc_mark_abi_handles 整体挂根，所指对象已经标记；
        // 这里只补标"立即数/裸 Value"形态。禁止在此解码（陈旧句柄会 pyl_error，不能在 STW 期抛）。
        if (p.payload != PYL_UNDEF)
            cb(ud, (Value *)&p.payload);
}

int pyl_aio_drain_posts(VM &vm) {
    AioState *sp = (AioState *)vm.aio_state;
    if (!sp || !sp->wake)
        return 0;
    AioWake *w = sp->wake;
    int n = 0;
    for (;;) {
        AioPost p;
        {
            std::lock_guard<std::mutex> g(w->m);
            if (w->closed || w->posts.empty())
                break;
            p = w->posts.front();
            w->posts.pop_front();
        }
        invoke_ext_cb(vm, p.fn, p.user, p.payload);
        n++;
    }
    return n;
}

// vm_destroy 调用（owner 线程）。
void pyl_aio_destroy(VM &vm) {
    AioState *st = (AioState *)vm.aio_state;
    if (!st)
        return;
    vm.aio_state = nullptr;
    if (st->wake) {
        // 先在锁内置 closed=true，确保之后任意线程的 pyl_aio_wake 不再触碰即将关闭的 IOCP/FD
        {
            std::lock_guard<std::mutex> g(st->wake->m);
            st->wake->closed = true;
        }
        pyl_aio_wake_unref(st->wake);
        st->wake = nullptr;
    }
#ifdef AIO_BACKEND_IOCP
    // 先停就绪轮询线程并回收其唤醒 socket，再处理 IOCP 挂起完成包
    if (st->ready_thread_started) {
        {
            std::lock_guard<std::mutex> g(st->ready_m);
            st->ready_stop = true;
            win_wake_send(*st);
        }
        if (st->ready_thread.joinable())
            st->ready_thread.join();
    }
    if (st->ready_wake_r != INVALID_SOCKET)
        closesocket(st->ready_wake_r);
    if (st->ready_wake_w != INVALID_SOCKET)
        closesocket(st->ready_wake_w);
    st->ready_wake_r = st->ready_wake_w = INVALID_SOCKET;
    // 挂起操作在释放之前先取消，并精确按 OVERLAPPED* 集合等它们的完成包出队
    std::vector<OVERLAPPED *> wait_ovs;
    for (auto &kv : st->pending) {
        Watcher *w = kv.second;
        if (w->closed) {
            wait_ovs.push_back(&w->ov);
        } else if (w->fd >= 0 && CancelIoEx((HANDLE)fd_to_sock(w->fd), &w->ov)) {
            wait_ovs.push_back(&w->ov);
        }
    }
    ULONGLONG deadline = GetTickCount64() + 2000; // 保险丝：取消的完成包理论上即时到达
    while (!wait_ovs.empty() && GetTickCount64() < deadline) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED *ov = nullptr;
        BOOL ok = GetQueuedCompletionStatus(st->iocp, &bytes, &key, &ov, 200);
        (void)ok;
        if (!ov)
            continue;
        for (size_t i = 0; i < wait_ovs.size(); i++) {
            if (wait_ovs[i] == ov) {
                wait_ovs.erase(wait_ovs.begin() + (ptrdiff_t)i);
                break;
            }
        }
    }
    for (auto &kv : st->pending) {
        Watcher *w = kv.second;
        bool still_in_flight = false;
        for (OVERLAPPED *p : wait_ovs)
            if (p == &w->ov) {
                still_in_flight = true;
                break;
            }
        if (w->op == OP_ACCEPT && w->aux_fd >= 0)
            closesocket(fd_to_sock(w->aux_fd)); // 预建的 accept socket 随 watcher 一起收
        if (!still_in_flight)
            delete w; // 极端超时兜底：宁可不释放也不让内核写已释放内存
    }
    if (st->iocp)
        CloseHandle(st->iocp);
    if (st->wsa_started)
        WSACleanup();
#else
    for (auto &kv : st->pending)
        delete kv.second; // POSIX 销毁时释放残留 watcher（防泄漏）
    st->pending.clear();
#if defined(AIO_BACKEND_EPOLL) || defined(AIO_BACKEND_KQUEUE)
    if (st->pollfd >= 0)
        close(st->pollfd);
#endif
    if (st->wake_fd >= 0)
        close(st->wake_fd);
    if (st->wake_wfd >= 0)
        close(st->wake_wfd);
#endif
    delete st;
}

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

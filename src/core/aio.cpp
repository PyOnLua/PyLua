// aio.cpp — 异步 socket 底座：通用初始化、提交接口与 VM 桥
#include "aio_internal.h"

namespace pyl {

AioState *aio_get(VM &vm) {
    if (!vm.aio_state)
        vm.aio_state = new AioState();
    return (AioState *)vm.aio_state;
}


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
    if (!st.fires.empty()) {
        RootScope scope(vm);
        RootScope::Slot sown = scope.slot(VAL_NONE); // 循环复用根槽
        RootScope::Slot stok = scope.slot(VAL_NONE);
        while (!st.fires.empty()) {
            WatchFire f = st.fires.front();
            st.fires.pop_front();
            bool has_own = f.owner_obj != nullptr;
            scope.set(sown, has_own ? v_ptrv(f.owner_obj) : VAL_NONE); // 先钉住 owner 再分配 token
            scope.set(stok, pyl_int(vm, f.token));
            PluginObj *own = nullptr;
            if (has_own) {
                Value ov = scope.get(sown);
                if (v_is_ptr(ov) && v_ptr(ov))
                    own = (PluginObj *)v_ptr(ov);
            }
            invoke_ext_cb(vm, f.fn, f.user, scope.get(stok), own, false);
        }
    }
    if (!st.events.empty()) {
        RootScope scope(vm);
        RootScope::Slot spv = scope.slot(VAL_NONE);  // 循环复用根槽
        RootScope::Slot stok = scope.slot(VAL_NONE);
        RootScope::Slot sst = scope.slot(VAL_NONE);
        RootScope::Slot stup = scope.slot(VAL_NONE);
        while (!st.events.empty()) {
            AioEvent &e = st.events.front();
            Value pv = e.status == 2 ? v_ptrv(pyl_str_new(vm, e.payload.data(), (uint32_t)e.payload.size(), false))
                                     : v_ptrv(pyl_new_bytes(vm, e.payload.data(), (uint32_t)e.payload.size()));
            scope.set(spv, pv);
            scope.set(stok, pyl_int(vm, e.token));
            scope.set(sst, pyl_int(vm, e.status));
            Tuple *tup = pyl_new_tuple_n(vm, 3);
            tup->items[0] = scope.get(stok);
            tup->items[1] = scope.get(sst);
            tup->items[2] = scope.get(spv);
            tup->len = 3;
            if (gc_fill_barrier_needed(vm, (GCObject *)tup))
                for (int i = 0; i < 3; i++)
                    gc_barrier(vm, (GCObject *)tup, tup->items[i]);
            scope.set(stup, v_ptrv(tup));
            list_push(vm, (List *)v_ptr(outv), scope.get(stup));
            st.events.pop_front();
        }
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
    if (!st.fires.empty()) {
        RootScope scope(vm);
        RootScope::Slot sown = scope.slot(VAL_NONE); // 循环复用根槽
        RootScope::Slot stok = scope.slot(VAL_NONE);
        while (!st.fires.empty()) {
            WatchFire f = st.fires.front();
            st.fires.pop_front();
            bool has_own = f.owner_obj != nullptr;
            scope.set(sown, has_own ? v_ptrv(f.owner_obj) : VAL_NONE);
            scope.set(stok, pyl_int(vm, f.token));
            PluginObj *own = nullptr;
            if (has_own) {
                Value ov = scope.get(sown);
                if (v_is_ptr(ov) && v_ptr(ov))
                    own = (PluginObj *)v_ptr(ov);
            }
            invoke_ext_cb(vm, f.fn, f.user, scope.get(stok), own, false);
        }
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


} // namespace pyl

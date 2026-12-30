// aio_win.cpp — Windows IOCP + WSAPoll 就绪线程后端
#include "aio_internal.h"

namespace pyl {
#ifdef AIO_BACKEND_IOCP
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
void win_ready_apply_locked(AioState &st, intptr_t fd, short re) {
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
void win_wake_send(AioState &st) {
    if (st.ready_wake_w == INVALID_SOCKET)
        return;
    char c = 1;
    send(st.ready_wake_w, &c, 1, 0);
}
void win_wake_drain(AioState &st) {
    if (st.ready_wake_r == INVALID_SOCKET)
        return;
    char buf[64];
    while (recv(st.ready_wake_r, buf, (int)sizeof(buf), 0) > 0) {
    }
}

// 独立线程：WSAPoll 就绪表 → PQCS 投递 ready_ov，使事件循环线程可统一阻塞在 GQCS
// 上等待（IOCP 完成 / 跨线程唤醒 / 就绪命中），不再固定 2ms 分片轮询。
void win_ready_thread_main(AioState *st) {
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

bool win_ready_ensure_thread(AioState &st) {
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

void win_ready_kick(AioState &st) {
    std::lock_guard<std::mutex> g(st.ready_m);
    if (!st.ready_stop)
        win_wake_send(st);
}

// owner 线程消费 helper 投递的就绪包（ready_ov 到达时调用）
void win_ready_process(AioState &st) {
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

#endif // AIO_BACKEND_IOCP
} // namespace pyl

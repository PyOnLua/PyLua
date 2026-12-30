// aio_posix.cpp — POSIX epoll / kqueue / select 后端
#include "aio_internal.h"

namespace pyl {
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

#endif // !AIO_BACKEND_IOCP
} // namespace pyl

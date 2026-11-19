// aio.cpp — 异步 socket 底座（v0.9，路径 A）：独立运行时的系统 I/O 框架接入。
// 平台矩阵（编译期选择，各平台最优）：
//   Windows  → IOCP（完成型：ConnectEx/AcceptEx/WSARecv/WSASend + GetQueuedCompletionStatus）
//   Linux/Android → epoll（LT；就绪后由本层执行一次 syscall 转完成）
//   macOS/iOS/BSD → kqueue（LT；同上）
//   其余 POSIX   → select 后备
// 统一出口（与 asyncio 注入契约对齐）：一切挂起操作 = Watcher(token)，完成/
// 就绪归一为事件 {token, status, payload} 入队，`__aio_poll_take(timeout)` 取走。
//   status 0=ok / 1=eof / 2=err；payload：recv=数据(字节原样入 str)、send=字节数、
//   accept=connfd 十进制串、connect=''、err=消息。
// 线程纪律（D7）：无后台线程——重叠 I/O/内核就绪由 poll 调用线程取回，全部在
// VM 线程；事件队列无锁。fd 以 int 暴露脚本侧（显式 close；token 表在 asyncio）。
// 限制：IPv4 + SOCK_STREAM；host 解析为同步 getaddrinfo（少量阻塞，文档注明）。

#include "../pyl.h"
#include <string>
#include <deque>
#include <vector>
#include <map>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/select.h>
#endif

#if defined(_WIN32)
#define AIO_BACKEND_IOCP 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__) || defined(__DragonFly__)
#define AIO_BACKEND_KQUEUE 1
#include <sys/event.h>
#elif defined(__linux__) || defined(__ANDROID__)
#define AIO_BACKEND_EPOLL 1
#include <sys/epoll.h>
#else
#define AIO_BACKEND_SELECT 1  // POSIX 后备
#endif

namespace pyl {

namespace {

enum AioOp : uint8_t { OP_CONNECT, OP_READ, OP_WRITE, OP_ACCEPT };

struct AioEvent {
  int token;
  int status;  // 0 ok / 1 eof / 2 err
  std::string payload;
};

struct Watcher {
  int token;
  int fd;
  AioOp op;
  int want;            // READ: maxlen；SEND: 残余偏移
  std::string buf;     // SEND: 待发数据（残余自 want 起）
#ifdef _WIN32
  OVERLAPPED ov;       // 重叠 I/O 载体（本结构生命周期 = 挂起期间稳定）
  int aux_fd;          // ACCEPT: 预建 socket；CONNECT: 上下文标记
#endif
};

struct FdEntry {  // POSIX 就绪型：同 fd 的读写关注合并注册
  Watcher* rd = nullptr;
  Watcher* wr = nullptr;
};

struct AioState {
  bool inited = false;
  int next_token = 1;
  std::deque<AioEvent> events;
  std::map<int, Watcher*> pending;   // token → watcher（挂起中）
  std::map<int, FdEntry> fds;        // POSIX: fd → 关注集
#ifdef AIO_BACKEND_IOCP
  HANDLE iocp = nullptr;
  LPFN_CONNECTEX connect_ex = nullptr;
  LPFN_ACCEPTEX accept_ex = nullptr;
#endif
#if defined(AIO_BACKEND_EPOLL) || defined(AIO_BACKEND_KQUEUE)
  int pollfd = -1;
#endif
};
AioState g_aio;

// ---------------- 初始化 ----------------
bool aio_init() {
  if (g_aio.inited) return true;
#ifdef AIO_BACKEND_IOCP
  WSADATA wd;
  if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return false;
  g_aio.iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
  if (!g_aio.iocp) return false;
#endif
#if defined(AIO_BACKEND_EPOLL)
  g_aio.pollfd = epoll_create1(0);
  if (g_aio.pollfd < 0) return false;
#endif
#if defined(AIO_BACKEND_KQUEUE)
  g_aio.pollfd = kqueue();
  if (g_aio.pollfd < 0) return false;
#endif
  g_aio.inited = true;
  return true;
}

void ev_push(int token, int status, std::string payload) {
  g_aio.events.push_back({token, status, std::move(payload)});
}

void err_push(int token, const char* msg) { ev_push(token, 2, msg); }

// ---------------- socket 基础 ----------------
int sock_create() {
  if (!aio_init()) return -1;
#ifdef _WIN32
  SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == INVALID_SOCKET) return -1;
  u_long nb = 1;
  ioctlsocket(s, FIONBIO, &nb);
  if (!CreateIoCompletionPort((HANDLE)s, g_aio.iocp, (ULONG_PTR)s, 0)) {
    closesocket(s);
    return -1;
  }
  return (int)s;
#else
  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return -1;
  int fl = fcntl(s, F_GETFL, 0);
  fcntl(s, F_SETFL, fl | O_NONBLOCK);
  return s;
#endif
}

bool set_blocking_hint_connect(int fd) {  // Win ConnectEx 前置 bind
#ifdef _WIN32
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  return bind((SOCKET)fd, (struct sockaddr*)&a, sizeof(a)) == 0;
#else
  (void)fd;
  return true;
#endif
}

// ---------------- POSIX 就绪型：fd 关注集维护 ----------------
#ifndef _WIN32
void fd_rearm(int fd) {
  FdEntry& e = g_aio.fds[fd];
#if defined(AIO_BACKEND_EPOLL)
  if (g_aio.pollfd < 0) return;
  struct epoll_event ev;
  memset(&ev, 0, sizeof(ev));
  ev.data.fd = fd;
  if (e.rd) ev.events |= EPOLLIN;
  if (e.wr) ev.events |= EPOLLOUT;
  epoll_ctl(g_aio.pollfd, EPOLL_CTL_DEL, fd, nullptr);
  if (ev.events) epoll_ctl(g_aio.pollfd, EPOLL_CTL_ADD, fd, &ev);
#elif defined(AIO_BACKEND_KQUEUE)
  if (g_aio.pollfd < 0) return;
  struct kevent changes[2];
  int n = 0;
  if (e.rd) {
    EV_SET(&changes[n], fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    n++;
  }
  if (e.wr) {
    EV_SET(&changes[n], fd, EVFILT_WRITE, EV_ADD, 0, 0, nullptr);
    n++;
  }
  kevent(g_aio.pollfd, changes, e.rd || e.wr ? n : 0, nullptr, 0, nullptr);
#endif
  // SELECT 后备：poll 时从 fds 表重建 fd_set，无需注册
}

void watch_attach(Watcher* w) {
  FdEntry& e = g_aio.fds[w->fd];
  if (w->op == OP_READ || w->op == OP_ACCEPT) e.rd = w;
  else e.wr = w;  // OP_CONNECT / OP_WRITE
  fd_rearm(w->fd);
}

void watch_detach(Watcher* w) {
  auto it = g_aio.fds.find(w->fd);
  if (it == g_aio.fds.end()) return;
  FdEntry& e = it->second;
  if (e.rd == w) e.rd = nullptr;
  if (e.wr == w) e.wr = nullptr;
  if (!e.rd && !e.wr) g_aio.fds.erase(it);
  else fd_rearm(w->fd);
}

// 就绪事件 → 执行一次 syscall 转完成
void posix_dispatch_ready(Watcher* w) {
  int fd = w->fd;
  if (w->op == OP_READ) {
    char buf[65536];
    int n = (int)recv(fd, buf, w->want < 65536 ? w->want : 65536, 0);
    if (n > 0) ev_push(w->token, 0, std::string(buf, (size_t)n));
    else if (n == 0) ev_push(w->token, 1, "");
    else if (errno == EAGAIN || errno == EWOULDBLOCK) return;  // LT 再触发
    else err_push(w->token, strerror(errno));
  } else if (w->op == OP_ACCEPT) {
    int c = accept(fd, nullptr, nullptr);
    if (c >= 0) {
      int fl = fcntl(c, F_GETFL, 0);
      fcntl(c, F_SETFL, fl | O_NONBLOCK);
      ev_push(w->token, 0, std::to_string(c));
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) return;
    else err_push(w->token, strerror(errno));
  } else if (w->op == OP_CONNECT) {
    int soerr = 0;
    socklen_t sl = sizeof(soerr);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr == 0) ev_push(w->token, 0, "");
    else err_push(w->token, strerror(soerr));
  } else {  // OP_WRITE（sendall 残余推进）
    const char* p = w->buf.data() + w->want;
    size_t left = w->buf.size() - (size_t)w->want;
    ssize_t n = send(fd, p, left, 0);
    if (n >= 0) {
      w->want += (int)n;
      if ((size_t)w->want == w->buf.size())
        ev_push(w->token, 0, std::to_string(w->buf.size()));
      // 部分发送：留 watcher 等下次可写
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
      err_push(w->token, strerror(errno));
    }
  }
}
#endif  // !_WIN32

// ---------------- Windows IOCP：完成分发 ----------------
#ifdef AIO_BACKEND_IOCP
void iocp_dispatch(Watcher* w, BOOL ok, DWORD bytes, int wsa_err) {
  int fd = w->fd;
  if (!ok && wsa_err == ERROR_OPERATION_ABORTED) {
    // close 触发：脚本 REG 无此 token（close 已处理）→ 静默丢弃
    return;
  }
  switch (w->op) {
    case OP_CONNECT:
      if (!ok) err_push(w->token, "connect failed");
      else {
        setsockopt((SOCKET)fd, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
        ev_push(w->token, 0, "");
      }
      break;
    case OP_READ:
      if (!ok) err_push(w->token, "recv failed");
      else if (bytes == 0) ev_push(w->token, 1, "");
      else ev_push(w->token, 0, w->buf.substr(0, bytes));
      break;
    case OP_WRITE:
      if (!ok) err_push(w->token, "send failed");
      else ev_push(w->token, 0, std::to_string((unsigned long long)bytes));
      break;
    case OP_ACCEPT: {
      if (!ok) {
        err_push(w->token, "accept failed");
        closesocket((SOCKET)w->aux_fd);
        break;
      }
      int c = w->aux_fd;
      setsockopt((SOCKET)c, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                 (char*)&fd, sizeof(fd));
      u_long nb = 1;
      ioctlsocket((SOCKET)c, FIONBIO, &nb);
      CreateIoCompletionPort((HANDLE)c, g_aio.iocp, (ULONG_PTR)c, 0);
      ev_push(w->token, 0, std::to_string(c));
      break;
    }
  }
}
#endif

// ---------------- 提交接口 ----------------
int tok_alloc() { return g_aio.next_token++; }

Watcher* watch_new(int fd, AioOp op, int token) {
  Watcher* w = new Watcher();
  memset(w, 0, sizeof(*w));
  w->fd = fd;
  w->op = op;
  w->token = token;
  w->want = 0;
  g_aio.pending[token] = w;
  return w;
}

// 返回 token；失败返回 -1（watcher 释放）
int aio_connect(int fd, const char* host, int port) {
  if (!aio_init()) return -1;
  struct addrinfo hints, *res = nullptr;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return -1;
  struct sockaddr_in sa;
  memcpy(&sa, res->ai_addr, sizeof(sa));
  freeaddrinfo(res);
  sa.sin_port = htons((unsigned short)port);
  int token = tok_alloc();
#ifdef _WIN32
  if (!g_aio.connect_ex) {
    GUID g = WSAID_CONNECTEX;
    DWORD d;
    WSAIoctl((SOCKET)fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof(g),
             &g_aio.connect_ex, sizeof(g_aio.connect_ex), &d, nullptr, nullptr);
  }
  if (!g_aio.connect_ex || !set_blocking_hint_connect(fd)) {
    g_aio.pending.erase(token);
    return -1;
  }
  Watcher* w = watch_new(fd, OP_CONNECT, token);
  w->aux_fd = 0;
  DWORD sent = 0;
  BOOL ok = g_aio.connect_ex((SOCKET)fd, (struct sockaddr*)&sa, sizeof(sa),
                             nullptr, 0, &sent, &w->ov);
  if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
    g_aio.pending.erase(token);
    delete w;
    return -1;
  }
  return token;
#else
  int r = connect(fd, (struct sockaddr*)&sa, sizeof(sa));
  if (r == 0) {  // 立即成功（环回常见）：直接完成
    ev_push(token, 0, "");
    return token;
  }
  if (errno != EINPROGRESS && errno != EWOULDBLOCK) return -1;
  Watcher* w = watch_new(fd, OP_CONNECT, token);
  watch_attach(w);
  return token;
#endif
}

int aio_recv(int fd, int maxlen) {
  if (!aio_init() || maxlen <= 0) return -1;
  int token = tok_alloc();
#ifdef _WIN32
  Watcher* w = watch_new(fd, OP_READ, token);
  w->buf.resize((size_t)maxlen);
  WSABUF wb;
  wb.len = (ULONG)maxlen;
  wb.buf = w->buf.data();
  DWORD flags = 0, recvd = 0;
  int r = WSARecv((SOCKET)fd, &wb, 1, &recvd, &flags, &w->ov, nullptr);
  if (r != 0 && WSAGetLastError() != WSA_IO_PENDING) {
    g_aio.pending.erase(token);
    delete w;
    return -1;
  }
  return token;
#else
  Watcher* w = watch_new(fd, OP_READ, token);
  w->want = maxlen;
  watch_attach(w);
  return token;
#endif
}

int aio_send(int fd, const char* data, uint32_t len) {
  if (!aio_init()) return -1;
  int token = tok_alloc();
#ifdef _WIN32
  Watcher* w = watch_new(fd, OP_WRITE, token);
  w->buf.assign(data, len);
  WSABUF wb;
  wb.len = (ULONG)len;
  wb.buf = w->buf.data();
  DWORD sent = 0;
  int r = WSASend((SOCKET)fd, &wb, 1, &sent, 0, &w->ov, nullptr);
  if (r != 0 && WSAGetLastError() != WSA_IO_PENDING) {
    g_aio.pending.erase(token);
    delete w;
    return -1;
  }
  return token;
#else
  // 先同步尝试一次（非阻塞）：全发完立即完成；部分/EAGAIN 转残余 watcher
  ssize_t n = len ? send(fd, data, len, 0) : 0;
  if (n >= 0 && (uint32_t)n == len) {
    ev_push(token, 0, std::to_string(len));
    return token;
  }
  Watcher* w = watch_new(fd, OP_WRITE, token);
  w->buf.assign(data, len);
  w->want = n > 0 ? (int)n : 0;
  watch_attach(w);
  return token;
#endif
}

int aio_accept(int lfd) {
  if (!aio_init()) return -1;
  int token = tok_alloc();
#ifdef _WIN32
  if (!g_aio.accept_ex) {
    GUID g = WSAID_ACCEPTEX;
    DWORD d;
    WSAIoctl((SOCKET)lfd, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof(g),
             &g_aio.accept_ex, sizeof(g_aio.accept_ex), &d, nullptr, nullptr);
  }
  if (!g_aio.accept_ex) {
    g_aio.pending.erase(token);
    return -1;
  }
  Watcher* w = watch_new(lfd, OP_ACCEPT, token);
  w->aux_fd = sock_create();  // 预建 socket（AcceptEx 要求）
  if (w->aux_fd < 0) {
    g_aio.pending.erase(token);
    delete w;
    return -1;
  }
  w->buf.resize(88);  // 2×(sizeof(sockaddr_in)+16)
  DWORD recvd = 0;
  BOOL ok = g_aio.accept_ex((SOCKET)lfd, (SOCKET)w->aux_fd, w->buf.data(),
                            0, 40, 40, &recvd, &w->ov);
  if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
    int c = w->aux_fd;
    g_aio.pending.erase(token);
    delete w;
    closesocket((SOCKET)c);
    return -1;
  }
  return token;
#else
  Watcher* w = watch_new(lfd, OP_ACCEPT, token);
  watch_attach(w);
  return token;
#endif
}

void aio_close_fd(int fd) {
#ifdef _WIN32
  closesocket((SOCKET)fd);  // 挂起 op 以 ABORTED 完成 → dispatch 静默丢弃
#else
  auto it = g_aio.fds.find(fd);
  if (it != g_aio.fds.end()) {
    FdEntry e = it->second;  // 摘注册（watcher 由 close 完成事件清理路径处理：
    g_aio.fds.erase(it);     // 就绪型无 abort 事件——直接释放并从 pending 摘除）
    struct { Watcher* ws[2]; } kill = {{e.rd, e.wr}};
    for (Watcher* w : kill.ws) {
      if (!w) continue;
      g_aio.pending.erase(w->token);
      delete w;
    }
#if defined(AIO_BACKEND_EPOLL)
    epoll_ctl(g_aio.pollfd, EPOLL_CTL_DEL, fd, nullptr);
#elif defined(AIO_BACKEND_KQUEUE)
    struct kevent ch[2];
    EV_SET(&ch[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    EV_SET(&ch[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    kevent(g_aio.pollfd, ch, 2, nullptr, 0, nullptr);
#endif
  }
  close(fd);
#endif
}

int aio_listen(int port) {
  int fd = sock_create();
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 独立运行：仅环回监听（安全默认）
  sa.sin_port = htons((unsigned short)port);
  if (bind(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
    aio_close_fd(fd);
    return -1;
  }
  if (listen(fd, 128) != 0) {
    aio_close_fd(fd);
    return -1;
  }
  return fd;
}

int aio_local_port(int fd) {
  struct sockaddr_in sa;
  socklen_t sl = sizeof(sa);
  if (getsockname(fd, (struct sockaddr*)&sa, &sl) != 0) return 0;
  return ntohs(sa.sin_port);
}

size_t aio_pending() { return g_aio.pending.size(); }

// poll 一批（timeout ms，-1 无限）→ 事件已在 g_aio.events
void aio_poll(int timeout_ms) {
  if (!aio_init()) return;
#ifdef AIO_BACKEND_IOCP
  DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
  for (int batch = 0; batch < 64; batch++) {
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED* ov = nullptr;
    BOOL ok = GetQueuedCompletionStatus(g_aio.iocp, &bytes, &key, &ov, ms);
    if (!ov) break;  // 超时/空
    ms = 0;          // 本批后续不再等待
    // ov → watcher（线性扫——挂起规模小；watcher 在 ABORTED 完成到达前不释放，
    // ov 指向稳定）
    Watcher* w = nullptr;
    for (auto& kv : g_aio.pending)
      if (&kv.second->ov == ov) { w = kv.second; break; }
    if (!w) continue;
    int werr = ok ? 0 : GetLastError();
    iocp_dispatch(w, ok, bytes, werr);
    g_aio.pending.erase(w->token);
    delete w;
  }
#else
  // POSIX：等一批就绪 → 逐 watcher 执行 syscall（转完成）
  std::vector<std::pair<int, bool>> ready;  // fd, writable
#if defined(AIO_BACKEND_EPOLL)
  struct epoll_event evs[64];
  int timeout = timeout_ms < 0 ? -1 : timeout_ms;
  int n = epoll_wait(g_aio.pollfd, evs, 64, timeout);
  for (int i = 0; i < n; i++) {
    bool wr = evs[i].events & EPOLLOUT;
    bool rd = evs[i].events & EPOLLIN;
    ready.push_back({evs[i].data.fd, wr});
    if (rd && !wr) ready.push_back({evs[i].data.fd, false});
    if (rd && wr) ready.back().second = true, ready.push_back({evs[i].data.fd, false});
  }
#elif defined(AIO_BACKEND_KQUEUE)
  struct kevent kevs[64];
  struct timespec ts;
  if (timeout_ms >= 0) {
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000;
  }
  int n = kevent(g_aio.pollfd, nullptr, 0, kevs, 64,
                 timeout_ms < 0 ? nullptr : &ts);
  for (int i = 0; i < n; i++)
    ready.push_back({(int)kevs[i].ident, kevs[i].filter == EVFILT_WRITE});
#else  // SELECT 后备
  fd_set rs, ws;
  FD_ZERO(&rs);
  FD_ZERO(&ws);
  int maxfd = 0;
  std::vector<int> fds;
  for (auto& kv : g_aio.fds) {
    int fd = kv.first;
    if (kv.second.rd) FD_SET(fd, &rs);
    if (kv.second.wr) FD_SET(fd, &ws);
    if (fd > maxfd) maxfd = fd;
    fds.push_back(fd);
  }
  struct timeval tv;
  if (timeout_ms >= 0) {
    tv.tv_sec = timeout_ms / 1000000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
  }
  int n = select(maxfd + 1, &rs, &ws, nullptr,
                 timeout_ms < 0 ? nullptr : &tv);
  if (n > 0)
    for (int fd : fds) {
      if (FD_ISSET(fd, &ws)) ready.push_back({fd, true});
      if (FD_ISSET(fd, &rs)) ready.push_back({fd, false});
    }
#endif
  for (auto& r : ready) {
    auto it = g_aio.fds.find(r.first);
    if (it == g_aio.fds.end()) continue;
    Watcher* w = r.second ? it->second.wr : it->second.rd;
    if (!w) continue;
    size_t before = g_aio.events.size();
    posix_dispatch_ready(w);
    if (g_aio.events.size() > before) {  // 已完成：释放
      watch_detach(w);
      g_aio.pending.erase(w->token);
      delete w;
    }
  }
#endif
}

}  // namespace

// ---------------- VM 桥（runtime.cpp 经由）----------------
int pyl_aio_socket() { return sock_create(); }
int pyl_aio_listen(int port) { return aio_listen(port); }
int pyl_aio_local_port(int fd) { return aio_local_port(fd); }
int pyl_aio_connect(int fd, const char* host, int port) {
  return aio_connect(fd, host, port);
}
int pyl_aio_recv(int fd, int maxlen) { return aio_recv(fd, maxlen); }
int pyl_aio_send(int fd, const char* data, uint32_t len) {
  return aio_send(fd, data, len);
}
int pyl_aio_accept(int lfd) { return aio_accept(lfd); }
void pyl_aio_close(int fd) { aio_close_fd(fd); }
size_t pyl_aio_pending() { return aio_pending(); }
// poll + 取事件（转脚本 list[tuple(token,status,str)]；GC pin 由调用方管理）
void pyl_aio_poll_take(VM& vm, int timeout_ms, List* out) {
  aio_poll(timeout_ms);
  while (!g_aio.events.empty()) {
    AioEvent& e = g_aio.events.front();
    Value items[3] = {pyl_int(vm, e.token), pyl_int(vm, e.status),
                      v_ptrv(pyl_str_new(vm, e.payload.data(),
                                         (uint32_t)e.payload.size(), false))};
    uint32_t p1 = gc_pin(vm, items[2]);
    list_push(vm, out, v_ptrv(pyl_new_tuple(vm, items, 3)));
    gc_unpin(vm, p1);
    g_aio.events.pop_front();
  }
}

}  // namespace pyl

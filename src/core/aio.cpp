// aio.cpp — 异步 socket 底座（v0.9 路径 A → v0.10 per-VM 化）：独立运行时的系统 I/O 框架接入。
// 平台矩阵（编译期选择，各平台最优）：
//   Windows  → IOCP（完成型：ConnectEx/AcceptEx/WSARecv/WSASend + GetQueuedCompletionStatus）
//   Linux/Android → epoll（LT；就绪后由本层执行一次 syscall 转完成）
//   macOS/iOS/BSD → kqueue（LT；同上）
//   其余 POSIX   → select 后备
// 统一出口（与 asyncio 注入契约对齐）：一切挂起操作 = Watcher(token)，完成/
// 就绪归一为事件 {token, status, payload} 入队，`__aio_poll_take(timeout)` 取走。
//   status 0=ok / 1=eof / 2=err；payload：recv=数据(字节原样入 str)、send=字节数、
//   accept=connfd 十进制串、connect=''、err=消息。
// 线程纪律（D7，v0.10 修订）：VM 单线程不变；底座状态 per-VM（每 VM 独立 IOCP/epoll
// 句柄与事件队列，多 VM 各 poll 各的，零锁）。新增跨线程唤醒 pyl_aio_wake（按
// pyl_aio_warm 返回的句柄，不碰目标 VM 结构体）：
//   Win=PQCS 投递 wake_ov 哨兵 / POSIX=self-pipe 注册进 poller——供 threads 模块
//   （channel/线程完成）唤醒本 VM 阻塞中的 poll（任意线程可调；目标须先 pyl_aio_warm）。
// 生命周期：状态懒建（首次 I/O 操作 / warm），vm_destroy → pyl_aio_destroy 释放；
//   登记过跨线程唤醒的 VM 保留句柄与状态不释放（防释放与在途唤醒竞态；进程退出回收）。
// 限制：IPv4 + SOCK_STREAM；host 解析为同步 getaddrinfo（少量阻塞，文档注明）。

#include "../pyl.h"
#include <string>
#include <deque>
#include <vector>
#include <map>
#include <cstring>
#include <atomic>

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
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0  // BSD / macOS 无此标志：由 sock_create 的 SO_NOSIGPIPE 兜住
#endif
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
  bool closed = false; // aio_close_fd 已关闭所属 socket（destroy 不再对失效句柄调 CancelIoEx，仅等 ABORTED 完成包）
#endif
};

struct FdEntry {  // POSIX 就绪型：同 fd 的读写关注合并注册；每侧可挂多个 watcher
                   //（2026-11-26：原先是单槽——同一监听套接字上并发的多个 accept 只有最后登记的
                   // 会得到分发，其余永远挂着；IOCP 侧无此限制）
  std::vector<Watcher*> rd;
  std::vector<Watcher*> wr;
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
  OVERLAPPED wake_ov{};              // 跨线程唤醒哨兵（PQCS 载体；GQCS 侧识别即返回）
  bool wsa_started = false;          // 本 VM 确实调成了 WSAStartup（destroy 才配对 WSACleanup；2026-11-25）
#endif
#if defined(AIO_BACKEND_EPOLL) || defined(AIO_BACKEND_KQUEUE)
  int pollfd = -1;
#endif
#if !defined(AIO_BACKEND_IOCP)
  int wake_fd = -1;                  // self-pipe 读端（注册进 poller；唤醒写 wake_wfd）
  int wake_wfd = -1;                 // 写端（非阻塞：满 = 已有未取唤醒，达成语义）
#endif
  // 登记过跨线程唤醒（warm）后置 true：destroy 保留句柄与状态不释放——防"释放与
  // 在途 PQCS/write"竞态（仅用过 threads 的 VM 有此保留；进程退出回收）
  std::atomic<bool> ext_wake{false};
};

// 懒建 per-VM 状态（仅 owner 线程调用；发送方经注册表互斥锁获得 happens-before）
AioState* aio_get(VM& vm) {  // notneedpin
  if (!vm.aio_state) vm.aio_state = new AioState();
  return (AioState*)vm.aio_state;
}

// ---------------- 跨线程唤醒通道 ----------------
#if !defined(AIO_BACKEND_IOCP)
void wake_init(AioState& st) {  // notneedpin
  int pfd[2];
  if (pipe(pfd) != 0) return;
  for (int i = 0; i < 2; i++) {
    int fl = fcntl(pfd[i], F_GETFL, 0);
    fcntl(pfd[i], F_SETFL, fl | O_NONBLOCK);
#ifdef FD_CLOEXEC
    int fdx = fcntl(pfd[i], F_GETFD, 0);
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
  epoll_ctl(st.pollfd, EPOLL_CTL_ADD, st.wake_fd, &ev);
#elif defined(AIO_BACKEND_KQUEUE)
  struct kevent ch;
  EV_SET(&ch, st.wake_fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
  kevent(st.pollfd, &ch, 1, nullptr, 0, nullptr);
#endif
  // SELECT 后备：poll 时把 wake_fd 计入读集即可
}

void wake_drain(AioState& st) {  // notneedpin
  char buf[256];
  while (read(st.wake_fd, buf, sizeof(buf)) > 0) {
  }
}
#endif  // !IOCP

// ---------------- 初始化 ----------------
bool aio_init(AioState& st) {  // notneedpin
  if (st.inited) return true;
#ifdef AIO_BACKEND_IOCP
  WSADATA wd;
  if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) return false;  // 进程级引用计数（Win 内建）
  st.wsa_started = true;
  st.iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
  if (!st.iocp) {
    WSACleanup();  // 建端口失败：上面那次 WSAStartup 要配对收回，否则引用计数只增不减
    st.wsa_started = false;
    return false;
  }
#endif
#if defined(AIO_BACKEND_EPOLL)
  st.pollfd = epoll_create1(0);
  if (st.pollfd < 0) return false;
#endif
#if defined(AIO_BACKEND_KQUEUE)
  st.pollfd = kqueue();
  if (st.pollfd < 0) return false;
#endif
#if !defined(AIO_BACKEND_IOCP)
  wake_init(st);
#endif
  st.inited = true;
  return true;
}

void ev_push(AioState& st, int token, int status, std::string payload) {  // notneedpin
  st.events.push_back({token, status, std::move(payload)});
}

void err_push(AioState& st, int token, const char* msg) { ev_push(st, token, 2, msg); }  // notneedpin

// ---------------- socket 基础 ----------------
int sock_create(AioState& st) {  // notneedpin
  if (!aio_init(st)) return -1;
#ifdef _WIN32
  SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
  if (s == INVALID_SOCKET) return -1;
  u_long nb = 1;
  ioctlsocket(s, FIONBIO, &nb);
  if (!CreateIoCompletionPort((HANDLE)s, st.iocp, (ULONG_PTR)s, 0)) {
    closesocket(s);
    return -1;
  }
  return (int)s;
#else
  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return -1;
  int fl = fcntl(s, F_GETFL, 0);
  fcntl(s, F_SETFL, fl | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
  int nosig = 1;  // BSD / macOS：对端关闭后写不触发 SIGPIPE（Linux 用 MSG_NOSIGNAL）
  setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
  return s;
#endif
}

// notneedpin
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
void fd_rearm(AioState& st, int fd) {  // notneedpin
  FdEntry& e = st.fds[fd];
#if defined(AIO_BACKEND_EPOLL)
  if (st.pollfd < 0) return;
  struct epoll_event ev;
  memset(&ev, 0, sizeof(ev));
  ev.data.fd = fd;
  if (!e.rd.empty()) ev.events |= EPOLLIN;
  if (!e.wr.empty()) ev.events |= EPOLLOUT;
  epoll_ctl(st.pollfd, EPOLL_CTL_DEL, fd, nullptr);
  if (ev.events) epoll_ctl(st.pollfd, EPOLL_CTL_ADD, fd, &ev);
#elif defined(AIO_BACKEND_KQUEUE)
  if (st.pollfd < 0) return;
  struct kevent changes[2];
  int n = 0;
  if (!e.rd.empty() || !e.wr.empty()) {
    if (!e.rd.empty()) {
      EV_SET(&changes[n], fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
      n++;
    }
    if (!e.wr.empty()) {
      EV_SET(&changes[n], fd, EVFILT_WRITE, EV_ADD, 0, 0, nullptr);
      n++;
    }
  } else {  // 两侧都不再关注：注销两个过滤器。逐个提交：某过滤器未注册时报错，合在一张
             // change 表里 kevent 会在此中断、后面的不再处理
    struct kevent ch;
    EV_SET(&ch, fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
    kevent(st.pollfd, &ch, 1, nullptr, 0, nullptr);
    EV_SET(&ch, fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
    kevent(st.pollfd, &ch, 1, nullptr, 0, nullptr);
    return;
  }
  kevent(st.pollfd, changes, n, nullptr, 0, nullptr);
#endif
  // SELECT 后备：poll 时从 fds 表重建 fd_set，无需注册
}

void watch_attach(AioState& st, Watcher* w) {  // notneedpin
  FdEntry& e = st.fds[w->fd];
  if (w->op == OP_READ || w->op == OP_ACCEPT) e.rd.push_back(w);
  else e.wr.push_back(w);  // OP_CONNECT / OP_WRITE
  fd_rearm(st, w->fd);
}

static void entry_drop(std::vector<Watcher*>& v, Watcher* w) {  // notneedpin
  for (size_t i = 0; i < v.size(); i++)
    if (v[i] == w) {
      v.erase(v.begin() + (long)i);
      return;
    }
}

void watch_detach(AioState& st, Watcher* w) {  // notneedpin
  auto it = st.fds.find(w->fd);
  if (it == st.fds.end()) return;
  FdEntry& e = it->second;
  entry_drop(e.rd, w);
  entry_drop(e.wr, w);
  // 最后一个 watcher 摘除时也必须先从 poller 注销再摘表项（2026-11-26，审核报告高危 13）：
  // 原先直接 erase，epoll / kqueue 里的注册残留——监听套接字恒可读，aio_poll 从此永不阻塞
  if (e.rd.empty() && e.wr.empty()) {
    fd_rearm(st, w->fd);
    st.fds.erase(w->fd);
  } else {
    fd_rearm(st, w->fd);
  }
}

// 就绪事件 → 执行一次 syscall 转完成
void posix_dispatch_ready(AioState& st, Watcher* w) {  // notneedpin
  int fd = w->fd;
  if (w->op == OP_READ) {
    char buf[65536];
    int n = (int)recv(fd, buf, w->want < 65536 ? w->want : 65536, 0);
    if (n > 0) ev_push(st, w->token, 0, std::string(buf, (size_t)n));
    else if (n == 0) ev_push(st, w->token, 1, "");
    else if (errno == EAGAIN || errno == EWOULDBLOCK) return;  // LT 再触发
    else err_push(st, w->token, strerror(errno));
  } else if (w->op == OP_ACCEPT) {
    int c = accept(fd, nullptr, nullptr);
    if (c >= 0) {
      int fl = fcntl(c, F_GETFL, 0);
      fcntl(c, F_SETFL, fl | O_NONBLOCK);
      ev_push(st, w->token, 0, std::to_string(c));
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) return;
    else err_push(st, w->token, strerror(errno));
  } else if (w->op == OP_CONNECT) {
    int soerr = 0;
    socklen_t sl = sizeof(soerr);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr == 0) ev_push(st, w->token, 0, "");
    else err_push(st, w->token, strerror(soerr));
  } else {  // OP_WRITE（sendall 残余推进）
    const char* p = w->buf.data() + w->want;
    size_t left = w->buf.size() - (size_t)w->want;
    ssize_t n = send(fd, p, left, MSG_NOSIGNAL);  // 对端已关：要 EPIPE，不要 SIGPIPE 杀进程
    if (n >= 0) {
      w->want += (int)n;
      if ((size_t)w->want == w->buf.size())
        ev_push(st, w->token, 0, std::to_string(w->buf.size()));
      // 部分发送：留 watcher 等下次可写
    } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
      err_push(st, w->token, strerror(errno));
    }
  }
}
#endif  // !_WIN32

// ---------------- Windows IOCP：完成分发 ----------------
// 返回 true = 本 watcher 已终结（调用方 erase + delete）；false = 已续发、仍在途
#ifdef AIO_BACKEND_IOCP
bool iocp_dispatch(AioState& st, Watcher* w, BOOL ok, DWORD bytes, int wsa_err) {  // notneedpin
  (void)st;
  int fd = w->fd;
  if (!ok && wsa_err == ERROR_OPERATION_ABORTED) {
    // close 触发：脚本 REG 无此 token（close 已处理）→ 静默丢弃。预建的 accept socket 随之关掉
    //（2026-11-26，审核报告高危 13：原先直接 return，每次取消的 accept 泄漏一个句柄）
    if (w->op == OP_ACCEPT && w->aux_fd >= 0) closesocket((SOCKET)w->aux_fd);
    return true;
  }
  switch (w->op) {
    case OP_CONNECT:
      if (!ok) err_push(st, w->token, "connect failed");
      else {
        setsockopt((SOCKET)fd, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, nullptr, 0);
        ev_push(st, w->token, 0, "");
      }
      break;
    case OP_READ:
      if (!ok) err_push(st, w->token, "recv failed");
      else if (bytes == 0) ev_push(st, w->token, 1, "");
      else ev_push(st, w->token, 0, w->buf.substr(0, bytes));
      break;
    case OP_WRITE: {
      if (!ok) {
        err_push(st, w->token, "send failed");
        break;
      }
      // sendall 语义（2026-11-26，审核报告高危 13）：w->want 累计已发；未发完的余量续发，
      // 完成包到齐才上报总字节数（原先只上报单次 WSASend 的 bytes，不比较、不续发）
      w->want += (int)bytes;
      if (w->want >= 0 && (size_t)w->want < w->buf.size()) {
        WSABUF wb;
        wb.len = (ULONG)(w->buf.size() - (size_t)w->want);
        wb.buf = w->buf.data() + w->want;
        DWORD sent = 0;
        memset(&w->ov, 0, sizeof(w->ov));  // 重叠结构复用前清零
        int r = WSASend((SOCKET)fd, &wb, 1, &sent, 0, &w->ov, nullptr);
        if (r == 0 || WSAGetLastError() == WSA_IO_PENDING) return false;  // 等续发的完成包
        err_push(st, w->token, "send failed");
        break;
      }
      ev_push(st, w->token, 0, std::to_string((unsigned long long)(w->want > 0 ? w->want : 0)));
      break;
    }
    case OP_ACCEPT: {
      if (!ok) {
        err_push(st, w->token, "accept failed");
        closesocket((SOCKET)w->aux_fd);
        break;
      }
      int c = w->aux_fd;
      // 选项值是 SOCKET（x64 上 8 字节）：原先传 int fd 的地址与 sizeof(int)，WSAEFAULT
      //（实测 optlen=4 → 10014），且不检查返回值。失败即关掉已接受的连接并报错
      SOCKET listener = (SOCKET)fd;
      if (setsockopt((SOCKET)c, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                     (char*)&listener, sizeof(listener)) == SOCKET_ERROR) {
        err_push(st, w->token, "accept failed: SO_UPDATE_ACCEPT_CONTEXT");
        closesocket((SOCKET)c);
        break;
      }
      u_long nb = 1;
      ioctlsocket((SOCKET)c, FIONBIO, &nb);
      CreateIoCompletionPort((HANDLE)c, st.iocp, (ULONG_PTR)c, 0);
      ev_push(st, w->token, 0, std::to_string(c));
      break;
    }
  }
  return true;
}
#endif

// ---------------- 提交接口 ----------------
int tok_alloc(AioState& st) { return st.next_token++; }  // notneedpin

Watcher* watch_new(AioState& st, int fd, AioOp op, int token) {  // notneedpin
  // B10：禁对含 std::string 的结构 memset（技术性 UB——换标准库实现/消毒器即炸）；
  // new Watcher{} 已值初始化全部成员，显式赋值逐字段即可
  Watcher* w = new Watcher{};
  w->fd = fd;
  w->op = op;
  w->token = token;
  w->want = 0;
  st.pending[token] = w;
  return w;
}

// 返回 token；失败返回 -1（watcher 释放）
int aio_connect(AioState& st, int fd, const char* host, int port) {
  if (!aio_init(st)) return -1;
  struct addrinfo hints, *res = nullptr;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, nullptr, &hints, &res) != 0 || !res) return -1;
  struct sockaddr_in sa;
  memcpy(&sa, res->ai_addr, sizeof(sa));
  freeaddrinfo(res);
  sa.sin_port = htons((unsigned short)port);
  int token = tok_alloc(st);
#ifdef _WIN32
  if (!st.connect_ex) {
    GUID g = WSAID_CONNECTEX;
    DWORD d;
    WSAIoctl((SOCKET)fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof(g),
             &st.connect_ex, sizeof(st.connect_ex), &d, nullptr, nullptr);
  }
  if (!st.connect_ex || !set_blocking_hint_connect(fd)) {
    st.pending.erase(token);
    return -1;
  }
  Watcher* w = watch_new(st, fd, OP_CONNECT, token);
  w->aux_fd = 0;
  DWORD sent = 0;
  BOOL ok = st.connect_ex((SOCKET)fd, (struct sockaddr*)&sa, sizeof(sa),
                          nullptr, 0, &sent, &w->ov);
  if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
    st.pending.erase(token);
    delete w;
    return -1;
  }
  return token;
#else
  int r = connect(fd, (struct sockaddr*)&sa, sizeof(sa));
  if (r == 0) {  // 立即成功（环回常见）：直接完成
    ev_push(st, token, 0, "");
    return token;
  }
  if (errno != EINPROGRESS && errno != EWOULDBLOCK) return -1;
  Watcher* w = watch_new(st, fd, OP_CONNECT, token);
  watch_attach(st, w);
  return token;
#endif
}

int aio_recv(AioState& st, int fd, int maxlen) {  // notneedpin
  if (!aio_init(st) || maxlen <= 0) return -1;
  int token = tok_alloc(st);
#ifdef _WIN32
  Watcher* w = watch_new(st, fd, OP_READ, token);
  w->buf.resize((size_t)maxlen);
  WSABUF wb;
  wb.len = (ULONG)maxlen;
  wb.buf = w->buf.data();
  DWORD flags = 0, recvd = 0;
  int r = WSARecv((SOCKET)fd, &wb, 1, &recvd, &flags, &w->ov, nullptr);
  if (r != 0 && WSAGetLastError() != WSA_IO_PENDING) {
    st.pending.erase(token);
    delete w;
    return -1;
  }
  return token;
#else
  Watcher* w = watch_new(st, fd, OP_READ, token);
  w->want = maxlen;
  watch_attach(st, w);
  return token;
#endif
}

int aio_send(AioState& st, int fd, const char* data, uint32_t len) {  // notneedpin
  if (!aio_init(st)) return -1;
  int token = tok_alloc(st);
#ifdef _WIN32
  Watcher* w = watch_new(st, fd, OP_WRITE, token);
  w->buf.assign(data, len);
  WSABUF wb;
  wb.len = (ULONG)len;
  wb.buf = w->buf.data();
  DWORD sent = 0;
  int r = WSASend((SOCKET)fd, &wb, 1, &sent, 0, &w->ov, nullptr);
  if (r != 0 && WSAGetLastError() != WSA_IO_PENDING) {
    st.pending.erase(token);
    delete w;
    return -1;
  }
  return token;
#else
  // 先同步尝试一次（非阻塞）：全发完立即完成；部分/EAGAIN 转残余 watcher
  ssize_t n = len ? send(fd, data, len, MSG_NOSIGNAL) : 0;
  if (n >= 0 && (uint32_t)n == len) {
    ev_push(st, token, 0, std::to_string(len));
    return token;
  }
  Watcher* w = watch_new(st, fd, OP_WRITE, token);
  w->buf.assign(data, len);
  w->want = n > 0 ? (int)n : 0;
  watch_attach(st, w);
  return token;
#endif
}

int aio_accept(AioState& st, int lfd) {
  if (!aio_init(st)) return -1;
  int token = tok_alloc(st);
#ifdef _WIN32
  if (!st.accept_ex) {
    GUID g = WSAID_ACCEPTEX;
    DWORD d;
    WSAIoctl((SOCKET)lfd, SIO_GET_EXTENSION_FUNCTION_POINTER, &g, sizeof(g),
             &st.accept_ex, sizeof(st.accept_ex), &d, nullptr, nullptr);
  }
  if (!st.accept_ex) {
    st.pending.erase(token);
    return -1;
  }
  Watcher* w = watch_new(st, lfd, OP_ACCEPT, token);
  w->aux_fd = sock_create(st);  // 预建 socket（AcceptEx 要求）
  if (w->aux_fd < 0) {
    st.pending.erase(token);
    delete w;
    return -1;
  }
  w->buf.resize(88);  // 2×(sizeof(sockaddr_in)+16)
  DWORD recvd = 0;
  BOOL ok = st.accept_ex((SOCKET)lfd, (SOCKET)w->aux_fd, w->buf.data(),
                         0, 40, 40, &recvd, &w->ov);
  if (!ok && WSAGetLastError() != WSA_IO_PENDING) {
    int c = w->aux_fd;
    st.pending.erase(token);
    delete w;
    closesocket((SOCKET)c);
    return -1;
  }
  return token;
#else
  Watcher* w = watch_new(st, lfd, OP_ACCEPT, token);
  watch_attach(st, w);
  return token;
#endif
}

void aio_close_fd(AioState& st, int fd) {  // notneedpin
#ifdef _WIN32
  // 先对仍挂在本 fd 上的 watcher 标记 closed 并取消（在 closesocket 之前调用 CancelIoEx，
  // 避免 destroy 时对已关闭甚至被他线程复用的句柄调 CancelIoEx；第二轮审核 Reg-6）
  for (auto& kv : st.pending) {
    Watcher* w = kv.second;
    if (w->fd == fd && !w->closed) {
      w->closed = true;
      CancelIoEx((HANDLE)(intptr_t)fd, &w->ov);
    }
  }
  closesocket((SOCKET)fd);  // 挂起 op 以 ABORTED 完成 → dispatch 静默丢弃
#else
  auto it = st.fds.find(fd);
  if (it != st.fds.end()) {
    std::vector<Watcher*> kill = it->second.rd;  // 拷贝出该 fd 的全部 watcher（随后摘表项）：
    kill.insert(kill.end(), it->second.wr.begin(),  // 就绪型无 abort 事件——直接释放并从 pending 摘除
                it->second.wr.end());
    st.fds.erase(it);
    for (Watcher* w : kill) {
      st.pending.erase(w->token);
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
  close(fd);
#endif
}

int aio_listen(AioState& st, int port) {  // notneedpin
  int fd = sock_create(st);
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 独立运行：仅环回监听（安全默认）
  sa.sin_port = htons((unsigned short)port);
  if (bind(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
    aio_close_fd(st, fd);
    return -1;
  }
  if (listen(fd, 128) != 0) {
    aio_close_fd(st, fd);
    return -1;
  }
  return fd;
}

int aio_local_port(int fd) {  // notneedpin
  struct sockaddr_in sa;
  socklen_t sl = sizeof(sa);
  if (getsockname(fd, (struct sockaddr*)&sa, &sl) != 0) return 0;
  return ntohs(sa.sin_port);
}

size_t aio_pending(AioState& st) { return st.pending.size(); }  // notneedpin

// poll 一批（timeout ms，-1 无限）→ 事件已在 st.events；跨线程唤醒 = 提前返回
void aio_poll(AioState& st, int timeout_ms) {  // notneedpin
  if (!aio_init(st)) return;
#ifdef AIO_BACKEND_IOCP
  DWORD ms = timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms;
  for (int batch = 0; batch < 64; batch++) {
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED* ov = nullptr;
    BOOL ok = GetQueuedCompletionStatus(st.iocp, &bytes, &key, &ov, ms);
    if (!ov) break;  // 超时/空
    if (ov == &st.wake_ov) break;  // 跨线程唤醒：立即返回（事件可能为空）
    ms = 0;          // 本批后续不再等待
    // ov → watcher（线性扫——挂起规模小；watcher 在 ABORTED 完成到达前不释放，
    // ov 指向稳定）
    Watcher* w = nullptr;
    for (auto& kv : st.pending)
      if (&kv.second->ov == ov) { w = kv.second; break; }
    if (!w) continue;
    int werr = ok ? 0 : GetLastError();
    if (!iocp_dispatch(st, w, ok, bytes, werr)) continue;  // 已续发：watcher 仍在途
    st.pending.erase(w->token);
    delete w;
    w = nullptr;  // R12：规范 §8 释放后置空
  }
#else
  // POSIX：等一批就绪 → 逐 watcher 执行 syscall（转完成）
  std::vector<std::pair<int, bool>> ready;  // fd, writable
#if defined(AIO_BACKEND_EPOLL)
  struct epoll_event evs[64];
  int timeout = timeout_ms < 0 ? -1 : timeout_ms;
  int n = epoll_wait(st.pollfd, evs, 64, timeout);
  for (int i = 0; i < n; i++) {
    // 先拷进局部变量再入队：epoll_event 是 packed 结构，GCC 14 起不允许把它的字段绑定到引用
    //（pair 的初始化列表形参是 const T&）——原先直接 push_back({evs[i].data.fd, ...}) 编不过
    int fd = evs[i].data.fd;
    if (fd == st.wake_fd) { wake_drain(st); continue; }
    // EPOLLERR / EPOLLHUP 不带 IN/OUT 也会上报：视为读写两侧都就绪，让对应的 syscall 取到
    // 真实的错误（连接被拒 / 对端复位）——原先忽略，失败的 connect 永不完成
    //（2026-11-26，审核报告高危 13）
    bool bad = (evs[i].events & (EPOLLERR | EPOLLHUP)) != 0;
    bool wr = bad || (evs[i].events & EPOLLOUT);
    bool rd = bad || (evs[i].events & EPOLLIN);
    // B9：每兴趣恰一条（原 rd&&!wr 分支重复入队同一读 watcher，rd&&wr 三条）
    if (rd) ready.push_back({fd, false});
    if (wr) ready.push_back({fd, true});
  }
#elif defined(AIO_BACKEND_KQUEUE)
  struct kevent kevs[64];
  struct timespec ts;
  if (timeout_ms >= 0) {
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000;
  }
  int n = kevent(st.pollfd, nullptr, 0, kevs, 64,
                 timeout_ms < 0 ? nullptr : &ts);
  for (int i = 0; i < n; i++) {
    if ((int)kevs[i].ident == st.wake_fd) { wake_drain(st); continue; }
    ready.push_back({(int)kevs[i].ident, kevs[i].filter == EVFILT_WRITE});
  }
#else  // SELECT 后备
  fd_set rs, ws;
  FD_ZERO(&rs);
  FD_ZERO(&ws);
  int maxfd = 0;
  std::vector<int> fds;
  for (auto& kv : st.fds) {
    int fd = kv.first;
    // select 的 fd_set 是固定位图：越界的 fd 无法关注，直接按错误完成（原先 FD_SET 越界写栈）
    if (fd < 0 || fd >= FD_SETSIZE) {
      for (Watcher* w : kv.second.rd) err_push(st, w->token, "fd >= FD_SETSIZE (select backend)");
      for (Watcher* w : kv.second.wr) err_push(st, w->token, "fd >= FD_SETSIZE (select backend)");
      continue;
    }
    if (!kv.second.rd.empty()) FD_SET(fd, &rs);
    if (!kv.second.wr.empty()) FD_SET(fd, &ws);
    if (fd > maxfd) maxfd = fd;
    fds.push_back(fd);
  }
  if (st.wake_fd >= 0 && st.wake_fd < FD_SETSIZE) {  // 唤醒管道读端常驻读集
    FD_SET(st.wake_fd, &rs);
    if (st.wake_fd > maxfd) maxfd = st.wake_fd;
  }
  struct timeval tv;
  if (timeout_ms >= 0) {
    tv.tv_sec = timeout_ms / 1000;              // B9：单位修正（原 /1000000——60000ms 变 0 秒忙转）
    tv.tv_usec = timeout_ms % 1000 * 1000;
  }
  int n = select(maxfd + 1, &rs, &ws, nullptr,
                 timeout_ms < 0 ? nullptr : &tv);
  if (st.wake_fd >= 0 && n > 0 && FD_ISSET(st.wake_fd, &rs)) wake_drain(st);
  if (n > 0)
    for (int fd : fds) {
      if (FD_ISSET(fd, &ws)) ready.push_back({fd, true});
      if (FD_ISSET(fd, &rs)) ready.push_back({fd, false});
    }
#endif
  for (auto& r : ready) {
    auto it = st.fds.find(r.first);
    if (it == st.fds.end()) continue;
    // 该侧的全部 watcher 逐个推进（拷贝一份：分发中会摘除）。电平触发下一次还会再报，
    // 取不到的（EAGAIN）留在表里等下次
    std::vector<Watcher*> ws = r.second ? it->second.wr : it->second.rd;
    for (Watcher* w : ws) {
      auto cur = st.fds.find(r.first);
      if (cur == st.fds.end()) break;  // 表项已在前序分发包里被整体摘除（如 close）
      std::vector<Watcher*>& live = r.second ? cur->second.wr : cur->second.rd;
      bool still = false;
      for (Watcher* x : live) still = still || x == w;
      if (!still) continue;
      size_t before = st.events.size();
      posix_dispatch_ready(st, w);
      if (st.events.size() > before) {  // 已完成：释放
        watch_detach(st, w);
        st.pending.erase(w->token);
        delete w;
      }
    }
  }
#endif
}

}  // namespace

// ---------------- VM 桥（runtime.cpp 经由；全部 per-VM）----------------
int pyl_aio_socket(VM& vm) { return sock_create(*aio_get(vm)); }  // notneedpin
int pyl_aio_listen(VM& vm, int port) { return aio_listen(*aio_get(vm), port); }  // notneedpin
int pyl_aio_local_port(VM& vm, int fd) {  // notneedpin
  (void)vm;
  return aio_local_port(fd);
}
int pyl_aio_connect(VM& vm, int fd, const char* host, int port) {
  return aio_connect(*aio_get(vm), fd, host, port);
}
int pyl_aio_recv(VM& vm, int fd, int maxlen) {  // notneedpin
  return aio_recv(*aio_get(vm), fd, maxlen);
}
int pyl_aio_send(VM& vm, int fd, const char* data, uint32_t len) {  // notneedpin
  return aio_send(*aio_get(vm), fd, data, len);
}
int pyl_aio_accept(VM& vm, int lfd) { return aio_accept(*aio_get(vm), lfd); }
void pyl_aio_close(VM& vm, int fd) { aio_close_fd(*aio_get(vm), fd); }  // notneedpin
size_t pyl_aio_pending(VM& vm) { return aio_pending(*aio_get(vm)); }  // notneedpin
// poll + 取事件（转脚本 list[tuple(token,status,payload)]；GC pin 由调用方管理）
// payload：st==2（err）为 str 消息；其余（recv 数据/connect ''/send 计数/accept fd
// 的十进制串）为 bytes（v0.10 载荷切换——recv 二进制安全）
void pyl_aio_poll_take(VM& vm, int timeout_ms, List* out) {  // notneedpin
  AioState& st = *aio_get(vm);
  aio_poll(st, timeout_ms);
  while (!st.events.empty()) {
    AioEvent& e = st.events.front();
    Value pv = e.status == 2
                   ? v_ptrv(pyl_str_new(vm, e.payload.data(),
                                        (uint32_t)e.payload.size(), false))
                   : v_ptrv(pyl_new_bytes(vm, e.payload.data(),
                                          (uint32_t)e.payload.size()));
    Value items[3] = {pyl_int(vm, e.token), pyl_int(vm, e.status), pv};
    list_push(vm, out, v_ptrv(pyl_new_tuple(vm, items, 3)));
    st.events.pop_front();
  }
}

// 登记跨线程等待前调用（owner 线程）：确保底座与唤醒通道就绪——此后任意线程
// 的 pyl_aio_wake 必有有效投递目标（消息不丢失的前置）。返回唤醒句柄（= AioState）：
// ext_wake 置位后 pyl_aio_destroy 不再释放它，句柄不随 VM 销毁而失效——登记方必须
// 存句柄而不是 VM*（审核报告致命 13：抄走 VM* 后解锁再唤醒，与目标线程 vm_destroy 竞态）
void* pyl_aio_warm(VM& vm) {  // notneedpin
  AioState& st = *aio_get(vm);
  aio_init(st);
  st.ext_wake.store(true, std::memory_order_relaxed);
  return (void*)&st;
}

// 本 VM 的唤醒句柄；未 warm 过（或未建状态）返回 nullptr
void* pyl_aio_wake_handle(VM& vm) {  // notneedpin
  AioState* st = (AioState*)vm.aio_state;
  return (st && st->ext_wake.load(std::memory_order_relaxed)) ? (void*)st : nullptr;
}

// 跨线程唤醒（任意线程）：目标 VM 阻塞中的 poll 提前返回。契约：仅可唤醒已
// warm 过的句柄（threads 注册表互斥锁提供 happens-before）；未建底座 = 无阻塞
// poll 可能 → 返回 false（无害：消息在队列，下次 poll 前的 try_recv 会命中）
bool pyl_aio_wake(void* wake_handle) {  // notneedpin
  AioState* st = (AioState*)wake_handle;
  if (!st || !st->inited) return false;
#ifdef AIO_BACKEND_IOCP
  return PostQueuedCompletionStatus(st->iocp, 0, 0, &st->wake_ov) != 0;
#else
  if (st->wake_wfd < 0) return false;
  char c = 1;
  ssize_t n = write(st->wake_wfd, &c, 1);
  return n == 1;  // EAGAIN（管道满）= 已有未取唤醒，语义达成
#endif
}

// vm_destroy 调用（owner 线程）。登记过跨线程唤醒的 VM：句柄与状态永久保留
// （防"释放与在途唤醒"竞态；一组句柄 + ~200B，进程退出回收），其余完整释放
void pyl_aio_destroy(VM& vm) {  // notneedpin
  AioState* st = (AioState*)vm.aio_state;
  if (!st) return;
  if (st->ext_wake.load(std::memory_order_relaxed)) return;  // 永久保留
  vm.aio_state = nullptr;
#ifdef AIO_BACKEND_IOCP
  // 挂起操作在释放之前先取消，并精确按 OVERLAPPED* 集合等它们的完成包出队（第二轮审核 Reg-6）：
  // 原先只用 int inflight 计数，若 w1 已完成（CancelIoEx 返回 FALSE 未计入）而 w2 仍在途，
  // GQCS 取出 w1 的包会错扣 inflight 提前退出并 delete w2（内核 UAF）；同时已 closesocket 的
  // watcher 不再调 CancelIoEx，直接纳入 wait_ovs 等其 ABORTED 完成包
  std::vector<OVERLAPPED*> wait_ovs;
  for (auto& kv : st->pending) {
    Watcher* w = kv.second;
    if (w->closed) {
      wait_ovs.push_back(&w->ov);
    } else if (w->fd >= 0 && CancelIoEx((HANDLE)(intptr_t)w->fd, &w->ov)) {
      wait_ovs.push_back(&w->ov);
    }
  }
  ULONGLONG deadline = GetTickCount64() + 2000;  // 保险丝：取消的完成包理论上即时到达
  while (!wait_ovs.empty() && GetTickCount64() < deadline) {
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED* ov = nullptr;
    BOOL ok = GetQueuedCompletionStatus(st->iocp, &bytes, &key, &ov, 200);
    (void)ok;
    if (!ov) continue;
    for (size_t i = 0; i < wait_ovs.size(); i++) {
      if (wait_ovs[i] == ov) {
        wait_ovs.erase(wait_ovs.begin() + (ptrdiff_t)i);
        break;
      }
    }
  }
  for (auto& kv : st->pending) {
    Watcher* w = kv.second;
    bool still_in_flight = false;
    for (OVERLAPPED* p : wait_ovs)
      if (p == &w->ov) { still_in_flight = true; break; }
    if (w->op == OP_ACCEPT && w->aux_fd >= 0)
      closesocket((SOCKET)w->aux_fd);  // 预建的 accept socket 随 watcher 一起收
    if (!still_in_flight) delete w;    // 极端超时兜底：宁可不释放也不让内核写已释放内存
  }
  if (st->iocp) CloseHandle(st->iocp);
  // 【2026-11-22 批3】WSAStartup 配对：aio_init 每 VM 递增进程级引用计数（Win 内建），
  // 此处配对递减——嵌入方 create/destroy 循环不再累积 WSA 引用。有意不配对的两路：
  // ext_wake 永久保留路径（上方 return，与其句柄同寿）；同步底座 net_ensure_init
  //（magic-static 进程寿命）。宿主独立使用 Winsock 不受扰（引用计数制）。
  // 🔴 只在本 VM 确实调成过 WSAStartup 时才配对（2026-11-25，审核报告"致命 14"）：pyl_aio_close /
  // pyl_aio_pending 只经 aio_get 懒建状态、不走 aio_init，这种 VM 从未 WSAStartup，此前照样
  // WSACleanup——进程级引用计数被多减一次，之后新建的 VM listen 直接失败
  if (st->wsa_started) WSACleanup();
#else
  for (auto& kv : st->pending) delete kv.second;  // POSIX 销毁时释放残留 watcher（防泄漏）
  st->pending.clear();
  if (st->pollfd >= 0) close(st->pollfd);
  if (st->wake_fd >= 0) close(st->wake_fd);
  if (st->wake_wfd >= 0) close(st->wake_wfd);
#endif
  delete st;
}

// ---------------- 同步（阻塞）socket 底座（v0.12：prelude "socket" 脚本模块专用）----------------
// 与 async 族完全隔离：不经 AioState/IOCP——阻塞 fd 直调系统 API（CLI 工具/简单
// 客户端的低门槛形态）。WSAStartup 为进程级引用计数（Win 内建），独立一次性
// ensure（不依赖任何 VM 的 aio 底座初始化；magic static 线程安全）。fd 口径同
// async 族：int；INVALID_SOCKET→int 截断后为 -1（负值即失败哨兵）
static bool net_ensure_init() {  // notneedpin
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
static void net_close_fd(int fd) {  // notneedpin
#ifdef _WIN32
  closesocket((SOCKET)fd);
#else
  close(fd);
#endif
}
#ifdef _WIN32
#define NET_SOCK(x) ((SOCKET)(x))
#else
#define NET_SOCK(x) (x)
#endif
static int blocking_sock() {  // notneedpin
  if (!net_ensure_init()) return -1;
#ifdef _WIN32
  SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
  return s == INVALID_SOCKET ? -1 : (int)s;
#else
  return socket(AF_INET, SOCK_STREAM, 0);
#endif
}
// host:port → sockaddr_in。host 空串 = INADDR_ANY（bind 语义；connect 调用方不传空）
static bool net_resolve(const char* host, int port, struct sockaddr_in* sa) {  // notneedpin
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
    if (res) freeaddrinfo(res);
    return false;
  }
  *sa = *(struct sockaddr_in*)res->ai_addr;
  sa->sin_port = htons((u_short)port);
  freeaddrinfo(res);
  return true;
}
int pyl_net_connect(const char* host, int port) {  // notneedpin
  int fd = blocking_sock();
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  if (!net_resolve(host, port, &sa) ||
      connect(NET_SOCK(fd), (struct sockaddr*)&sa, sizeof(sa)) != 0) {
    net_close_fd(fd);
    return -1;
  }
  return fd;
}
int pyl_net_send(int fd, const char* data, uint32_t len) {  // notneedpin
#ifdef _WIN32
  const int send_flags = 0;
#else
  const int send_flags = MSG_NOSIGNAL;  // 对端已关：返回 -1 / EPIPE，不由 SIGPIPE 杀进程
#endif
  int n = (int)send(NET_SOCK(fd), data, len, send_flags);
  return n < 0 ? -1 : n;  // 阻塞 fd：n==0 罕见（len 0），照实上报
}
int pyl_net_recv(int fd, char* buf, int maxlen) {  // notneedpin
  int n = (int)recv(NET_SOCK(fd), buf, (size_t)maxlen, 0);
  return n < 0 ? -1 : n;  // 0 = 对端有序关闭（脚本层产 b''）
}
void pyl_net_close(int fd) { net_close_fd(fd); }  // notneedpin
int pyl_net_listen(const char* host, int port, int* out_port) {  // notneedpin
  int fd = blocking_sock();
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  if (!net_resolve(host, port, &sa) ||
      bind(NET_SOCK(fd), (struct sockaddr*)&sa, sizeof(sa)) != 0 ||
      listen(NET_SOCK(fd), 16) != 0) {
    net_close_fd(fd);
    return -1;
  }
  if (out_port) {
    struct sockaddr_in actual;
    socklen_t sl = sizeof(actual);
    *out_port = getsockname(NET_SOCK(fd), (struct sockaddr*)&actual, &sl) == 0
                    ? ntohs(actual.sin_port) : 0;
  }
  return fd;
}
int pyl_net_accept(int lfd) {  // notneedpin
  int fd = (int)accept(NET_SOCK(lfd), nullptr, nullptr);
  return fd < 0 ? -1 : fd;  // INVALID_SOCKET 截断 → -1
}

}  // namespace pyl

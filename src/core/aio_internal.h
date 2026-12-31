#pragma once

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

AioState *aio_get(VM &vm);
bool aio_init(AioState &st);
void ev_push(AioState &st, int64_t token, int status, std::string payload);
void err_push(AioState &st, int64_t token, const char *msg);
int sock_create(AioState &st);
bool set_blocking_hint_connect(int fd);

#ifdef AIO_BACKEND_IOCP
bool iocp_dispatch(AioState &st, Watcher *w, BOOL ok, DWORD bytes, int wsa_err);
void win_ready_apply_locked(AioState &st, intptr_t fd, short re);
void win_wake_send(AioState &st);
void win_wake_drain(AioState &st);
bool win_ready_ensure_thread(AioState &st);
void win_ready_kick(AioState &st);
void win_ready_process(AioState &st);
bool win_poll_ready(AioState &st, int timeout_ms);
#else
bool wake_init(AioState &st);
void wake_drain(AioState &st);
bool fd_rearm(AioState &st, int fd);
void watch_attach(AioState &st, Watcher *w);
void watch_detach(AioState &st, Watcher *w);
void posix_dispatch_ready(AioState &st, Watcher *w);
void posix_ready_emit(AioState &st, const std::vector<std::pair<int, bool>> &ready);
void fd_flush_ready(AioState &st, int fd, short revents);
void posix_poll_step(AioState &st, int timeout_ms);
#endif

} // namespace pyl

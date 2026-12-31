// redis_tls.cpp — _redis 原生 TLS 传输层（运行期动态加载 OpenSSL 3.x）
// ============================================================================
// 设计（对齐 docs/Redis脚本库设计.md §4.5）：
//   * 不链接 OpenSSL / 不 vendor hiredis_ssl：运行期 LoadLibrary/dlopen 加载
//     libssl/libcrypto（优先 .pil 同目录），复用 _ssl.pil 的动态符号口径。
//   * 通过 hiredis redisContextFuncs 接入 read/write/close/free_privctx；
//     状态放 redisContext->privctx，对上层暴露普通 redisContext。
//   * 同步连接在 _redis.connect 内完成握手；异步连接（非阻塞 socket）由
//     read/write 回调按 WANT_READ/WANT_WRITE 逐步驱动握手，失败经 c->err
//     走 hiredis 断连路径。
// ============================================================================
#include "redis_internal.h"

extern "C" {
#include "net.h"
#include "async.h"
}

#include <chrono>
#include <ctype.h>
#include <limits.h>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <wchar.h>
typedef HMODULE tls_lib_t;
#else
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
typedef void *tls_lib_t;
#endif

typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct ssl_method_st SSL_METHOD;
typedef struct x509_verify_param_st X509_VERIFY_PARAM;

#define TLS_SSL_ERROR_NONE 0
#define TLS_SSL_ERROR_SSL 1
#define TLS_SSL_ERROR_WANT_READ 2
#define TLS_SSL_ERROR_WANT_WRITE 3
#define TLS_SSL_ERROR_SYSCALL 5
#define TLS_SSL_ERROR_ZERO_RETURN 6
#define TLS_SSL_ERROR_WANT_ACCEPT 8

#define TLS_SSL_VERIFY_NONE 0
#define TLS_SSL_VERIFY_PEER 1
#define TLS_SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define TLS_TLSEXT_NAMETYPE_host_name 0
#define TLS_SSL_CTRL_SET_MIN_PROTO_VERSION 123
#define TLS_SSL_CTRL_SET_MAX_PROTO_VERSION 124
#define TLS_SSL_CTRL_MODE 33
#define TLS_SSL_MODE_ENABLE_PARTIAL_WRITE 0x00000001L
#define TLS_SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER 0x00000002L
#define TLS_X509_V_OK 0

typedef struct TlsApi {
    tls_lib_t lssl, lcrypto;
    int ok;
    char err[256];

    void (*OPENSSL_init_ssl)(uint64_t, const void *);
    const SSL_METHOD *(*TLS_client_method)(void);
    SSL_CTX *(*SSL_CTX_new)(const SSL_METHOD *);
    void (*SSL_CTX_free)(SSL_CTX *);
    int (*SSL_CTX_use_certificate_chain_file)(SSL_CTX *, const char *);
    int (*SSL_CTX_use_PrivateKey_file)(SSL_CTX *, const char *, int);
    int (*SSL_CTX_check_private_key)(const SSL_CTX *);
    int (*SSL_CTX_load_verify_locations)(SSL_CTX *, const char *, const char *);
    int (*SSL_CTX_set_default_verify_paths)(SSL_CTX *);
    void (*SSL_CTX_set_verify)(SSL_CTX *, int, void *);
    long (*SSL_CTX_ctrl)(SSL_CTX *, int, long, void *);
    int (*SSL_CTX_set_cipher_list)(SSL_CTX *, const char *);
    int (*SSL_CTX_set_ciphersuites)(SSL_CTX *, const char *);
    SSL *(*SSL_new)(SSL_CTX *);
    void (*SSL_free)(SSL *);
    int (*SSL_set_fd)(SSL *, int);
    void (*SSL_set_connect_state)(SSL *);
    long (*SSL_ctrl)(SSL *, int, long, void *);
    int (*SSL_set1_host)(SSL *, const char *);
    X509_VERIFY_PARAM *(*SSL_get0_param)(SSL *);
    int (*X509_VERIFY_PARAM_set1_ip_asc)(X509_VERIFY_PARAM *, const char *);
    int (*SSL_do_handshake)(SSL *);
    int (*SSL_read)(SSL *, void *, int);
    int (*SSL_write)(SSL *, const void *, int);
    int (*SSL_shutdown)(SSL *);
    int (*SSL_get_error)(const SSL *, int);
    long (*SSL_get_verify_result)(const SSL *);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_error_string_n)(unsigned long, char *, size_t);
    void (*ERR_clear_error)(void);
} TlsApi;

static TlsApi g;

static std::mutex g_tls_lock; // 只保护一次性的符号表初始化

static void *tls_sym_raw(const char *name) {
#ifdef _WIN32
    void *p = (void *)GetProcAddress(g.lssl, name);
    if (!p)
        p = (void *)GetProcAddress(g.lcrypto, name);
    return p;
#else
    void *p = dlsym(g.lssl, name);
    if (!p)
        p = dlsym(g.lcrypto, name);
    return p;
#endif
}

#define TLS_SYM(field, name)                                                                                           \
    do {                                                                                                               \
        *(void **)(&g.field) = tls_sym_raw(name);                                                                      \
        if (!g.field)                                                                                                  \
            missing = name;                                                                                            \
    } while (0)

static tls_lib_t tls_load_lib(const char *const *names, int n) {
#ifdef _WIN32
    wchar_t wpath[1024];
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&tls_load_lib, &self);
    if (self) {
        DWORD n2 = GetModuleFileNameW(self, wpath, 1024);
        if (n2 > 0 && n2 < 1024) {
            wchar_t *slash = wcsrchr(wpath, L'\\');
            if (slash) {
                slash[1] = 0;
                for (int i = 0; i < n; i++) {
                    wchar_t full[1300];
                    wchar_t wn[256];
                    int k = 0;
                    const char *s = names[i];
                    while (*s && k < 255)
                        wn[k++] = (wchar_t)(unsigned char)*s++;
                    wn[k] = 0;
                    lstrcpyW(full, wpath);
                    lstrcatW(full, wn);
                    HMODULE h = LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
                    if (h)
                        return h;
                }
            }
        }
    }
    for (int i = 0; i < n; i++) {
        HMODULE h = LoadLibraryA(names[i]);
        if (h)
            return h;
    }
    return NULL;
#else
    for (int i = 0; i < n; i++) {
        void *h = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
        if (h)
            return h;
    }
    return NULL;
#endif
}

// 动态库句柄守卫：release() 之前离开作用域即卸载（一次性初始化的失败路径用）
struct TlsLibGuard {
    tls_lib_t h;
    explicit TlsLibGuard(tls_lib_t lib) : h(lib) {}
    ~TlsLibGuard() {
        if (!h)
            return;
#ifdef _WIN32
        FreeLibrary(h);
#else
        dlclose(h);
#endif
    }
    TlsLibGuard(const TlsLibGuard &) = delete;
    TlsLibGuard &operator=(const TlsLibGuard &) = delete;
    tls_lib_t release() {
        tls_lib_t r = h;
        h = NULL;
        return r;
    }
};

static void tls_api_init(void) {
    static const char *crypto_names[] = {
#ifdef _WIN32
        "libcrypto-3-x64.dll",
        "libcrypto-3-arm64.dll",
        "libcrypto-3.dll",
#else
        "libcrypto.so.3",
        "libcrypto.so",
#endif
    };
    static const char *ssl_names[] = {
#ifdef _WIN32
        "libssl-3-x64.dll",
        "libssl-3-arm64.dll",
        "libssl-3.dll",
#else
        "libssl.so.3",
        "libssl.so",
#endif
    };
    const char *missing = NULL;
    std::lock_guard<std::mutex> lock(g_tls_lock);
    if (g.ok || g.lssl) {
        return;
    }
    // 库句柄先由守卫持有：任一加载失败即随作用域退出卸载；符号齐备后移交全局表常驻进程
    TlsLibGuard crypto(tls_load_lib(crypto_names, (int)(sizeof crypto_names / sizeof crypto_names[0])));
    TlsLibGuard ssl(tls_load_lib(ssl_names, (int)(sizeof ssl_names / sizeof ssl_names[0])));
    if (!crypto.h || !ssl.h) {
        snprintf(g.err, sizeof g.err, "OpenSSL 3 not found (libssl/libcrypto)");
        return;
    }
    g.lcrypto = crypto.release();
    g.lssl = ssl.release();
    TLS_SYM(OPENSSL_init_ssl, "OPENSSL_init_ssl");
    TLS_SYM(TLS_client_method, "TLS_client_method");
    TLS_SYM(SSL_CTX_new, "SSL_CTX_new");
    TLS_SYM(SSL_CTX_free, "SSL_CTX_free");
    TLS_SYM(SSL_CTX_use_certificate_chain_file, "SSL_CTX_use_certificate_chain_file");
    TLS_SYM(SSL_CTX_use_PrivateKey_file, "SSL_CTX_use_PrivateKey_file");
    TLS_SYM(SSL_CTX_check_private_key, "SSL_CTX_check_private_key");
    TLS_SYM(SSL_CTX_load_verify_locations, "SSL_CTX_load_verify_locations");
    TLS_SYM(SSL_CTX_set_default_verify_paths, "SSL_CTX_set_default_verify_paths");
    TLS_SYM(SSL_CTX_set_verify, "SSL_CTX_set_verify");
    TLS_SYM(SSL_CTX_ctrl, "SSL_CTX_ctrl");
    TLS_SYM(SSL_CTX_set_cipher_list, "SSL_CTX_set_cipher_list");
    TLS_SYM(SSL_CTX_set_ciphersuites, "SSL_CTX_set_ciphersuites");
    TLS_SYM(SSL_new, "SSL_new");
    TLS_SYM(SSL_free, "SSL_free");
    TLS_SYM(SSL_set_fd, "SSL_set_fd");
    TLS_SYM(SSL_set_connect_state, "SSL_set_connect_state");
    TLS_SYM(SSL_ctrl, "SSL_ctrl");
    TLS_SYM(SSL_set1_host, "SSL_set1_host");
    TLS_SYM(SSL_get0_param, "SSL_get0_param");
    TLS_SYM(X509_VERIFY_PARAM_set1_ip_asc, "X509_VERIFY_PARAM_set1_ip_asc");
    TLS_SYM(SSL_do_handshake, "SSL_do_handshake");
    TLS_SYM(SSL_read, "SSL_read");
    TLS_SYM(SSL_write, "SSL_write");
    TLS_SYM(SSL_shutdown, "SSL_shutdown");
    TLS_SYM(SSL_get_error, "SSL_get_error");
    TLS_SYM(SSL_get_verify_result, "SSL_get_verify_result");
    TLS_SYM(ERR_get_error, "ERR_get_error");
    TLS_SYM(ERR_error_string_n, "ERR_error_string_n");
    TLS_SYM(ERR_clear_error, "ERR_clear_error");
    if (!missing) {
        g.OPENSSL_init_ssl(0, NULL);
        g.ok = 1;
    } else {
        snprintf(g.err, sizeof g.err, "OpenSSL symbol missing: %s", missing);
    }
}

static double tls_now_sec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

static void tls_set_err(redisContext &c, int type, const char *msg) {
    c.err = type;
    if (msg)
        snprintf(c.errstr, sizeof c.errstr, "%s", msg);
    else
        c.errstr[0] = '\0';
}

#ifndef _WIN32
static inline const char *tls_strerror_pick(int rc, char *buf, size_t cap) {
    if (rc != 0)
        snprintf(buf, cap, "errno %d", rc);
    return buf;
}
static inline const char *tls_strerror_pick(char *res, char *buf, size_t cap) {
    if (res && res != buf)
        snprintf(buf, cap, "%s", res);
    return buf;
}
static const char *tls_strerror(int errnum, char *buf, size_t cap) {
    buf[0] = '\0';
    return tls_strerror_pick(strerror_r(errnum, buf, cap), buf, cap);
}
#endif

static void tls_ssl_error_text(char *out, size_t cap, const char *fallback) {
    unsigned long e = g.ERR_get_error ? g.ERR_get_error() : 0;
    if (e) {
        g.ERR_error_string_n(e, out, cap);
        if (g.ERR_clear_error)
            g.ERR_clear_error();
    } else {
        snprintf(out, cap, "%s", fallback ? fallback : "SSL error");
    }
}

static void tls_fail_ssl(redisContext &c, const char *prefix) {
    char detail[220];
    tls_ssl_error_text(detail, sizeof detail, prefix);
    char msg[320];
    snprintf(msg, sizeof msg, "%s: %s", prefix, detail);
    tls_set_err(c, REDIS_ERR_IO, msg);
}

// 主机名是否为 IP 字面量（IPv4 点分十进制 / 含冒号的 IPv6）
static int tls_host_is_ip(const char *host) {
    const char *p;
    int part;
    if (!host || !*host)
        return 0;
    if (strchr(host, ':'))
        return 1;
    p = host;
    for (part = 0; part < 4; part++) {
        int val = 0, nd = 0;
        if (part) {
            if (*p != '.')
                return 0;
            p++;
        }
        if (*p < '0' || *p > '9')
            return 0;
        while (*p >= '0' && *p <= '9') {
            if (++nd > 3)
                return 0;
            val = val * 10 + (*p - '0');
            if (val > 255)
                return 0;
            p++;
        }
        if (!nd)
            return 0;
    }
    return *p == 0;
}

#ifdef _WIN32
static int tls_set_nonblocking(redisFD fd, int nb) {
    u_long mode = nb ? 1 : 0;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0 ? 0 : -1;
}
#else
static int tls_set_nonblocking(redisFD fd, int nb) {
    int f = fcntl(fd, F_GETFL, 0);
    if (f < 0)
        return -1;
    if (nb)
        f |= O_NONBLOCK;
    else
        f &= ~O_NONBLOCK;
    return fcntl(fd, F_SETFL, f) == 0 ? 0 : -1;
}
#endif

// 等待 fd 就绪：1=就绪 0=超时 -1=错误；timeout<0 无限等待
static int tls_wait_fd(redisFD fd, int want_write, double timeout) {
    for (;;) {
#ifdef _WIN32
        fd_set rfds, wfds, efds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        SOCKET s = (SOCKET)fd;
        if (want_write) {
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
        } else {
            FD_SET(s, &rfds);
        }
        struct timeval tv;
        struct timeval *ptv = NULL;
        if (timeout >= 0) {
            if (timeout > 2100000.0)
                timeout = 2100000.0;
            tv.tv_sec = (long)timeout;
            tv.tv_usec = (long)((timeout - (double)tv.tv_sec) * 1e6);
            if (tv.tv_usec < 0)
                tv.tv_usec = 0;
            ptv = &tv;
        }
        int r = select(0, want_write ? NULL : &rfds, want_write ? &wfds : NULL, want_write ? &efds : NULL, ptv);
        if (r > 0)
            return 1;
        if (r == 0)
            return 0;
        if (WSAGetLastError() == WSAEINTR)
            continue;
        return -1;
#else
        struct pollfd pfd;
        pfd.fd = (int)fd;
        pfd.events = want_write ? POLLOUT : POLLIN;
        pfd.revents = 0;
        int ms = -1;
        if (timeout >= 0) {
            if (timeout > 2100000.0)
                timeout = 2100000.0;
            double dms = timeout * 1000.0;
            ms = dms >= (double)INT_MAX ? INT_MAX : (int)dms;
            if (ms == 0 && timeout > 0.0)
                ms = 1;
        }
        int r = poll(&pfd, 1, ms);
        if (r > 0)
            return 1;
        if (r == 0)
            return 0;
        if (errno == EINTR)
            continue;
        return -1;
#endif
    }
}

namespace {

// OpenSSL 对象属主：释放函数来自运行期加载的符号表（g.*，可能缺失）
struct TlsCtxFree {
    void operator()(SSL_CTX *p) const noexcept {
        if (g.SSL_CTX_free)
            g.SSL_CTX_free(p);
    }
};
struct TlsSslFree {
    void operator()(SSL *p) const noexcept {
        if (g.SSL_free)
            g.SSL_free(p);
    }
};
using TlsCtxPtr = std::unique_ptr<SSL_CTX, TlsCtxFree>;
using TlsSslPtr = std::unique_ptr<SSL, TlsSslFree>;

// 挂在 redisContext::privctx 上的 TLS 状态（hiredis 经 funcs->free_privctx 释放）
struct TlsConn {
    TlsCtxPtr ctx;
    TlsSslPtr ssl; // 声明在 ctx 之后：析构时先释放 ssl 再释放 ctx
    int handshake_done = 0;
    int verify_peer = 0;
    int check_hostname = 0;
    int is_async = 0;
};

} // namespace

// ---- hiredis redisContextFuncs ----
// tls_close/tls_read/tls_write 是 hiredis 的 C ABI 回调：入参 c 契约上非空；
// privctx 可空（未挂 TLS），只借用、所有权归上下文。

static void tls_free_privctx(void *p) { delete static_cast<TlsConn *>(p); }

static void tls_close(redisContext *c) {
    TlsConn *t = (TlsConn *)c->privctx;
    if (t && t->ssl && t->handshake_done && g.SSL_shutdown) {
        g.ERR_clear_error();
        (void)g.SSL_shutdown(t->ssl.get());
        g.ERR_clear_error();
    }
    if (c->fd != REDIS_INVALID_FD)
        redisNetClose(c);
}

// 非阻塞握手推进一步：1=完成 0=仍需等待 -1=失败（c.err 已置）
static int tls_handshake_step(redisContext &c, TlsConn &t) {
    g.ERR_clear_error();
    int r = g.SSL_do_handshake(t.ssl.get());
    if (r == 1) {
        if (t.verify_peer && g.SSL_get_verify_result) {
            long vr = g.SSL_get_verify_result(t.ssl.get());
            if (vr != TLS_X509_V_OK) {
                char msg[160];
                snprintf(msg, sizeof msg, "SSL certificate verify failed (code %ld)", vr);
                tls_set_err(c, REDIS_ERR_IO, msg);
                return -1;
            }
        }
        t.handshake_done = 1;
        return 1;
    }
    int e = g.SSL_get_error(t.ssl.get(), r);
    if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) {
        if (t.is_async) {
            redisAsyncContext *ac = (redisAsyncContext *)&c;
            if (e == TLS_SSL_ERROR_WANT_READ) {
                if (ac->ev.addRead)
                    ac->ev.addRead(ac->ev.data);
                if (ac->ev.delWrite)
                    ac->ev.delWrite(ac->ev.data);
            } else {
                if (ac->ev.addWrite)
                    ac->ev.addWrite(ac->ev.data);
                if (ac->ev.delRead)
                    ac->ev.delRead(ac->ev.data);
            }
        }
        return 0;
    }
    if (e == TLS_SSL_ERROR_ZERO_RETURN) {
        tls_set_err(c, REDIS_ERR_EOF, "Server closed the connection");
        return -1;
    }
    tls_fail_ssl(c, "SSL handshake failed");
    return -1;
}

static ssize_t tls_read(redisContext *c, char *buf, size_t cap) {
    TlsConn *t = (TlsConn *)c->privctx;
    if (!t || !t->ssl) {
        tls_set_err(*c, REDIS_ERR_IO, "TLS state missing");
        return -1;
    }
    if (!t->handshake_done) {
        int hr = tls_handshake_step(*c, *t);
        if (hr < 0)
            return -1;
        if (hr == 0)
            return 0;
    }
    int want = cap > (size_t)INT_MAX ? INT_MAX : (int)cap;
    if (want <= 0)
        return 0;
    g.ERR_clear_error();
    int n = g.SSL_read(t->ssl.get(), buf, want);
    if (n > 0)
        return (ssize_t)n;
    int e = g.SSL_get_error(t->ssl.get(), n);
    if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) {
        if (t->is_async) {
            redisAsyncContext *ac = (redisAsyncContext *)c;
            if (e == TLS_SSL_ERROR_WANT_WRITE && ac->ev.addWrite)
                ac->ev.addWrite(ac->ev.data);
            else if (e == TLS_SSL_ERROR_WANT_READ && ac->ev.addRead)
                ac->ev.addRead(ac->ev.data);
        }
        return 0;
    }
    if (e == TLS_SSL_ERROR_ZERO_RETURN) {
        tls_set_err(*c, REDIS_ERR_EOF, "Server closed the connection");
        return -1;
    }
    if (e == TLS_SSL_ERROR_SYSCALL) {
#ifdef _WIN32
        int err = WSAGetLastError();
        if (err == WSAEINTR)
            return 0;
        if (err == WSAEWOULDBLOCK) {
            if (!(c->flags & REDIS_BLOCK))
                return 0;
            tls_set_err(*c, REDIS_ERR_TIMEOUT, "recv timeout");
            return -1;
        }
        if (err == WSAETIMEDOUT) {
            tls_set_err(*c, REDIS_ERR_TIMEOUT, "recv timeout");
            return -1;
        }
        if (err == 0 || err == WSAECONNRESET) {
            tls_set_err(*c, REDIS_ERR_EOF, "Server closed the connection");
            return -1;
        }
        char ebuf[128];
        snprintf(ebuf, sizeof ebuf, "WinSock error %d", err);
        tls_set_err(*c, REDIS_ERR_IO, ebuf);
        return -1;
#else
        int err = errno;
        if (err == EINTR)
            return 0;
        if (err == EAGAIN || err == EWOULDBLOCK) {
            if (!(c->flags & REDIS_BLOCK))
                return 0;
            tls_set_err(*c, REDIS_ERR_TIMEOUT, "recv timeout");
            return -1;
        }
        if (err == ETIMEDOUT) {
            tls_set_err(*c, REDIS_ERR_TIMEOUT, "recv timeout");
            return -1;
        }
        if (err == 0 || err == ECONNRESET) {
            tls_set_err(*c, REDIS_ERR_EOF, "Server closed the connection");
            return -1;
        }
        {
            char ebuf[128];
            tls_set_err(*c, REDIS_ERR_IO, tls_strerror(err, ebuf, sizeof ebuf));
        }
        return -1;
#endif
    }
    tls_fail_ssl(*c, "SSL_read failed");
    return -1;
}

static ssize_t tls_write(redisContext *c) {
    TlsConn *t = (TlsConn *)c->privctx;
    if (!t || !t->ssl) {
        tls_set_err(*c, REDIS_ERR_IO, "TLS state missing");
        return -1;
    }
    if (!t->handshake_done) {
        int hr = tls_handshake_step(*c, *t);
        if (hr < 0)
            return -1;
        if (hr == 0)
            return 0;
    }
    size_t len = sdslen(c->obuf);
    if (len == 0)
        return 0;
    int want = len > (size_t)INT_MAX ? INT_MAX : (int)len;
    g.ERR_clear_error();
    int n = g.SSL_write(t->ssl.get(), c->obuf, want);
    if (n > 0)
        return (ssize_t)n;
    int e = g.SSL_get_error(t->ssl.get(), n);
    if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) {
        if (t->is_async) {
            redisAsyncContext *ac = (redisAsyncContext *)c;
            if (e == TLS_SSL_ERROR_WANT_WRITE && ac->ev.addWrite)
                ac->ev.addWrite(ac->ev.data);
            else if (e == TLS_SSL_ERROR_WANT_READ && ac->ev.addRead)
                ac->ev.addRead(ac->ev.data);
        }
        return 0;
    }
    if (e == TLS_SSL_ERROR_ZERO_RETURN) {
        tls_set_err(*c, REDIS_ERR_EOF, "Server closed the connection");
        return -1;
    }
    if (e == TLS_SSL_ERROR_SYSCALL) {
#ifdef _WIN32
        int err = WSAGetLastError();
        if (err == WSAEINTR || (err == WSAEWOULDBLOCK && !(c->flags & REDIS_BLOCK)))
            return 0;
        if (err != 0) {
            char ebuf[128];
            snprintf(ebuf, sizeof ebuf, "WinSock error %d", err);
            tls_set_err(*c, REDIS_ERR_IO, ebuf);
        } else {
            tls_set_err(*c, REDIS_ERR_IO, "SSL_write syscall error");
        }
        return -1;
#else
        int err = errno;
        if (err == EINTR || ((err == EAGAIN || err == EWOULDBLOCK) && !(c->flags & REDIS_BLOCK)))
            return 0;
        if (err != 0) {
            char ebuf[128];
            tls_set_err(*c, REDIS_ERR_IO, tls_strerror(err, ebuf, sizeof ebuf));
        } else {
            tls_set_err(*c, REDIS_ERR_IO, "SSL_write syscall error");
        }
        return -1;
#endif
    }
    tls_fail_ssl(*c, "SSL_write failed");
    return -1;
}

static const redisContextFuncs TLS_FUNCS = {
    tls_close,        /* close */
    tls_free_privctx, /* free_privctx */
    redisAsyncRead,   /* async_read */
    redisAsyncWrite,  /* async_write */
    tls_read,         /* read */
    tls_write         /* write */
};

// ---- 选项解析 ----

static pyl_value tls_kw(const pyl_ApiV1 *api, pyl_vm *vm, const char *name) {
    return api->kwarg(vm, name);
}

static int tls_kw_bool(const pyl_ApiV1 *api, pyl_vm *vm, const char *name, int def) {
    pyl_value v = tls_kw(api, vm, name);
    if (v == PYL_UNDEF || v == PYL_NONE)
        return def;
    int err = 0;
    int t = api->truth(vm, v, &err);
    if (err) {
        if (!api->pending(vm))
            api->raise(vm, "_redis: option '%s' must be bool", name);
        throw ExtFail{};
    }
    return t != 0;
}

static std::string tls_kw_str(const pyl_ApiV1 *api, pyl_vm *vm, const char *name) {
    pyl_value v = tls_kw(api, vm, name);
    if (v == PYL_UNDEF || v == PYL_NONE)
        return std::string();
    if (api->type(vm, v) != PYL_T_STR) {
        api->raise(vm, "_redis: option '%s' must be str", name);
        throw ExtFail{};
    }
    size_t n = 0;
    const char *s = api->str_data(vm, v, &n);
    if (memchr(s ? s : "", '\0', n) != NULL) {
        api->raise(vm, "_redis: option '%s' contains NUL byte", name);
        throw ExtFail{};
    }
    return std::string(s ? s : "", n);
}

static int tls_parse_version(const pyl_ApiV1 *api, pyl_vm *vm, const char *name) {
    pyl_value v = tls_kw(api, vm, name);
    if (v == PYL_UNDEF || v == PYL_NONE)
        return 0;
    int ok = 0;
    if (api->type(vm, v) == PYL_T_STR) {
        size_t n = 0;
        const char *s = api->str_data(vm, v, &n);
        std::string sval(s ? s : "", n);
        for (size_t i = 0; i < sval.size(); i++) {
            if (sval[i] == '.' || sval[i] == '_' || sval[i] == ' ')
                sval[i] = 'v';
        }
        if (sval == "TLSv1" || sval == "TLSv1v0" || sval == "TLS1" || sval == "TLS1v0")
            return 0x0301;
        if (sval == "TLSv1v1" || sval == "TLS1v1")
            return 0x0302;
        if (sval == "TLSv1v2" || sval == "TLS1v2")
            return 0x0303;
        if (sval == "TLSv1v3" || sval == "TLS1v3")
            return 0x0304;
        api->raise(vm, "_redis: unsupported %s value '%s'", name, sval.c_str());
        throw ExtFail{};
    }
    int64_t iv = api->as_int(vm, v, &ok);
    if (!ok) {
        api->raise(vm, "_redis: option '%s' must be int or str", name);
        throw ExtFail{};
    }
    return (int)iv;
}

static int tls_parse_cert_reqs(const pyl_ApiV1 *api, pyl_vm *vm) {
    pyl_value v = tls_kw(api, vm, "ssl_cert_reqs");
    if (v == PYL_UNDEF || v == PYL_NONE)
        return 1; // required
    if (api->type(vm, v) == PYL_T_STR) {
        size_t n = 0;
        const char *s = api->str_data(vm, v, &n);
        std::string val;
        for (size_t i = 0; i < n; i++)
            val.push_back((char)tolower((unsigned char)(s ? s[i] : 0)));
        if (val == "required" || val == "optional")
            return 1;
        if (val == "none")
            return 0;
        api->raise(vm, "_redis: invalid ssl_cert_reqs '%s'", val.c_str());
        throw ExtFail{};
    }
    int ok = 0;
    int64_t iv = api->as_int(vm, v, &ok);
    if (!ok || (iv != 0 && iv != 1 && iv != 2)) {
        api->raise(vm, "_redis: invalid ssl_cert_reqs");
        throw ExtFail{};
    }
    return iv == 0 ? 0 : 1;
}

void redis_tls_parse_opts(const pyl_ApiV1 *api, pyl_vm *vm, RedisTlsConfig &cfg) {
    cfg.enabled = tls_kw_bool(api, vm, "ssl", 0);
    if (!cfg.enabled)
        return;
    cfg.verify_peer = tls_parse_cert_reqs(api, vm);
    cfg.check_hostname = tls_kw_bool(api, vm, "ssl_check_hostname", 1);
    cfg.min_version = tls_parse_version(api, vm, "ssl_minimum_version");
    cfg.ca_certs = tls_kw_str(api, vm, "ssl_ca_certs");
    cfg.ca_path = tls_kw_str(api, vm, "ssl_ca_path");
    cfg.certfile = tls_kw_str(api, vm, "ssl_certfile");
    cfg.keyfile = tls_kw_str(api, vm, "ssl_keyfile");
    cfg.ciphers = tls_kw_str(api, vm, "ssl_ciphers");
    cfg.server_hostname = tls_kw_str(api, vm, "server_hostname");
}

// ---- 连接挂接 ----

static TlsCtxPtr tls_make_ctx(redisContext &c, const RedisTlsConfig &cfg) {
    g.ERR_clear_error();
    TlsCtxPtr ctx(g.SSL_CTX_new(g.TLS_client_method())); // 失败出口统一在作用域末 SSL_CTX_free
    if (!ctx) {
        tls_fail_ssl(c, "SSL_CTX_new failed");
        return nullptr;
    }
    if (g.SSL_CTX_ctrl) {
        (void)g.SSL_CTX_ctrl(ctx.get(), TLS_SSL_CTRL_MODE,
                             TLS_SSL_MODE_ENABLE_PARTIAL_WRITE | TLS_SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER, NULL);
    }
    g.SSL_CTX_set_verify(ctx.get(), cfg.verify_peer ? TLS_SSL_VERIFY_PEER : TLS_SSL_VERIFY_NONE, NULL);
    if (cfg.verify_peer) {
        if (!cfg.ca_certs.empty() || !cfg.ca_path.empty()) {
            if (g.SSL_CTX_load_verify_locations(ctx.get(), cfg.ca_certs.empty() ? NULL : cfg.ca_certs.c_str(),
                                                cfg.ca_path.empty() ? NULL : cfg.ca_path.c_str()) != 1) {
                tls_fail_ssl(c, "ssl: failed to load CA certificates");
                return nullptr;
            }
        } else {
            // 系统默认路径；失败不直接拒绝（与 CPython load_default_certs 宽松口径接近）
            g.ERR_clear_error();
            (void)g.SSL_CTX_set_default_verify_paths(ctx.get());
            g.ERR_clear_error();
        }
    }
    if (!cfg.certfile.empty()) {
        if (g.SSL_CTX_use_certificate_chain_file(ctx.get(), cfg.certfile.c_str()) != 1) {
            tls_fail_ssl(c, "ssl: failed to load client certificate");
            return nullptr;
        }
        const char *key = cfg.keyfile.empty() ? cfg.certfile.c_str() : cfg.keyfile.c_str();
        if (g.SSL_CTX_use_PrivateKey_file(ctx.get(), key, 1 /* SSL_FILETYPE_PEM */) != 1) {
            tls_fail_ssl(c, "ssl: failed to load client private key");
            return nullptr;
        }
        if (g.SSL_CTX_check_private_key(ctx.get()) != 1) {
            tls_fail_ssl(c, "ssl: client private key does not match certificate");
            return nullptr;
        }
    } else if (!cfg.keyfile.empty()) {
        tls_set_err(c, REDIS_ERR_IO, "ssl: ssl_keyfile requires ssl_certfile");
        return nullptr;
    }
    if (!cfg.ciphers.empty()) {
        g.ERR_clear_error();
        int ok12 = g.SSL_CTX_set_cipher_list && g.SSL_CTX_set_cipher_list(ctx.get(), cfg.ciphers.c_str()) == 1;
        int ok13 = g.SSL_CTX_set_ciphersuites && g.SSL_CTX_set_ciphersuites(ctx.get(), cfg.ciphers.c_str()) == 1;
        if (!ok12 && !ok13) {
            tls_fail_ssl(c, "ssl: invalid ssl_ciphers");
            return nullptr;
        }
        g.ERR_clear_error();
    }
    if (cfg.min_version > 0) {
        g.ERR_clear_error();
        if (!g.SSL_CTX_ctrl ||
            g.SSL_CTX_ctrl(ctx.get(), TLS_SSL_CTRL_SET_MIN_PROTO_VERSION, (long)cfg.min_version, NULL) != 1) {
            tls_fail_ssl(c, "ssl: failed to set ssl_minimum_version");
            return nullptr;
        }
    }
    g.ERR_clear_error();
    return ctx;
}

// 同步连接握手：非阻塞推进 + select 等待，完成后按原 blocking 状态恢复
static int tls_handshake_sync(redisContext &c, TlsConn &t, double timeout) {
    int was_blocking = (c.flags & REDIS_BLOCK) != 0;
    redisFD fd = c.fd;
    double deadline = timeout > 0 ? tls_now_sec() + timeout : -1;
    if (!was_blocking) {
        // 同步非阻塞模式：等 TCP connect 完成（写就绪）并检查 SO_ERROR
        double rem = deadline < 0 ? -1 : deadline - tls_now_sec();
        int w = tls_wait_fd(fd, 1, rem);
        if (w == 0) {
            tls_set_err(c, REDIS_ERR_TIMEOUT, "Timeout connecting to server");
            return -1;
        }
        if (w < 0) {
            tls_set_err(c, REDIS_ERR_IO, "Error waiting for socket write readiness");
            return -1;
        }
        int soerr = 0;
#ifdef _WIN32
        int soerrlen = (int)sizeof(soerr);
        if (getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &soerrlen) == 0 && soerr != 0) {
            tls_set_err(c, REDIS_ERR_IO, "TCP connect failed");
            return -1;
        }
#else
        socklen_t soerrlen = (socklen_t)sizeof(soerr);
        if (getsockopt((int)fd, SOL_SOCKET, SO_ERROR, &soerr, &soerrlen) == 0 && soerr != 0) {
            char ebuf[128];
            tls_set_err(c, REDIS_ERR_IO, tls_strerror(soerr, ebuf, sizeof ebuf));
            return -1;
        }
#endif
    }
    if (tls_set_nonblocking(fd, 1) != 0) {
        tls_set_err(c, REDIS_ERR_IO, "failed to set socket nonblocking for TLS handshake");
        return -1;
    }
    int ret = 0;
    for (;;) {
        g.ERR_clear_error();
        int r = g.SSL_do_handshake(t.ssl.get());
        if (r == 1) {
            if (t.verify_peer && g.SSL_get_verify_result) {
                long vr = g.SSL_get_verify_result(t.ssl.get());
                if (vr != TLS_X509_V_OK) {
                    char msg[160];
                    snprintf(msg, sizeof msg, "SSL certificate verify failed (code %ld)", vr);
                    tls_set_err(c, REDIS_ERR_IO, msg);
                    ret = -1;
                }
            }
            if (ret == 0)
                t.handshake_done = 1;
            break;
        }
        int e = g.SSL_get_error(t.ssl.get(), r);
        if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) {
            double rem = deadline < 0 ? -1 : deadline - tls_now_sec();
            if (deadline >= 0 && rem <= 0) {
                tls_set_err(c, REDIS_ERR_TIMEOUT, "Timeout connecting to server");
                ret = -1;
                break;
            }
            int w = tls_wait_fd(fd, e == TLS_SSL_ERROR_WANT_WRITE, rem);
            if (w == 0) {
                tls_set_err(c, REDIS_ERR_TIMEOUT, "Timeout connecting to server");
                ret = -1;
                break;
            }
            if (w < 0) {
                tls_set_err(c, REDIS_ERR_IO, "Error waiting for socket readiness during TLS handshake");
                ret = -1;
                break;
            }
            continue;
        }
        if (e == TLS_SSL_ERROR_ZERO_RETURN)
            tls_set_err(c, REDIS_ERR_EOF, "Server closed the connection");
        else
            tls_fail_ssl(c, "SSL handshake failed");
        ret = -1;
        break;
    }
    if (was_blocking)
        (void)tls_set_nonblocking(fd, 0);
    if (ret != 0)
        g.ERR_clear_error();
    return ret;
}

int redis_tls_attach(redisContext &c, const RedisTlsConfig &cfg, const char *host, int do_handshake,
                     double timeout) {
    if (!cfg.enabled)
        return 0;
    tls_api_init();
    if (!g.ok) {
        char msg[320];
        snprintf(msg, sizeof msg, "ssl: OpenSSL not available: %s", g.err);
        tls_set_err(c, REDIS_ERR_IO, msg);
        return -1;
    }
    // TLS 状态先由 t 持有：所有失败出口随作用域退出释放（先 SSL_free 后 SSL_CTX_free）；
    // 挂到 c.privctx 后移交 hiredis（经 funcs->free_privctx 释放）
    std::unique_ptr<TlsConn> t(new (std::nothrow) TlsConn());
    if (!t) {
        tls_set_err(c, REDIS_ERR_IO, "out of memory");
        return -1;
    }
    TlsConn &tc = *t; // 借用：移交后握手仍要用
    tc.ctx = tls_make_ctx(c, cfg);
    if (!tc.ctx)
        return -1;
    g.ERR_clear_error();
    tc.ssl.reset(g.SSL_new(tc.ctx.get()));
    if (!tc.ssl) {
        tls_fail_ssl(c, "SSL_new failed");
        return -1;
    }
    SSL *ssl = tc.ssl.get(); // 借用：供 OpenSSL C 接口使用
    if ((uint64_t)c.fd > (uint64_t)INT_MAX) {
        tls_set_err(c, REDIS_ERR_IO, "SOCKET handle out of range for SSL_set_fd");
        return -1;
    }
    if (g.SSL_set_fd(ssl, (int)c.fd) != 1) {
        tls_fail_ssl(c, "SSL_set_fd failed");
        return -1;
    }
    // SSL_do_handshake 不像 SSL_connect 会自动置客户端状态机方向，须显式设置
    g.SSL_set_connect_state(ssl);
    std::string vhost = cfg.server_hostname.empty() ? std::string(host ? host : "") : cfg.server_hostname;
    if (!vhost.empty()) {
        int is_ip = tls_host_is_ip(vhost.c_str());
        if (!is_ip) {
            if (!g.SSL_ctrl ||
                g.SSL_ctrl(ssl, TLS_SSL_CTRL_SET_TLSEXT_HOSTNAME, TLS_TLSEXT_NAMETYPE_host_name,
                           (void *)vhost.c_str()) != 1) {
                tls_fail_ssl(c, "ssl: cannot set SNI hostname");
                return -1;
            }
            if (cfg.verify_peer && cfg.check_hostname) {
                if (!g.SSL_set1_host || g.SSL_set1_host(ssl, vhost.c_str()) != 1) {
                    tls_fail_ssl(c, "ssl: cannot set hostname for verification");
                    return -1;
                }
            }
        } else if (cfg.verify_peer && cfg.check_hostname) {
            char ipbuf[256];
            const char *iph = vhost.c_str();
            size_t hl = vhost.size();
            if (hl >= 2 && vhost[0] == '[' && vhost[hl - 1] == ']' && hl - 2 < sizeof ipbuf) {
                memcpy(ipbuf, vhost.c_str() + 1, hl - 2);
                ipbuf[hl - 2] = 0;
                iph = ipbuf;
            }
            // 返回值归 SSL 所有（借用，不需释放）
            X509_VERIFY_PARAM *param = g.SSL_get0_param ? g.SSL_get0_param(ssl) : NULL;
            if (!param || !g.X509_VERIFY_PARAM_set1_ip_asc ||
                g.X509_VERIFY_PARAM_set1_ip_asc(param, iph) != 1) {
                tls_fail_ssl(c, "ssl: cannot set IP address for verification");
                return -1;
            }
        }
    } else if (cfg.verify_peer && cfg.check_hostname) {
        tls_set_err(c, REDIS_ERR_IO, "ssl: check_hostname requires a server hostname");
        return -1;
    }
    tc.verify_peer = cfg.verify_peer;
    tc.check_hostname = cfg.check_hostname;
    tc.is_async = (do_handshake == 0) ? 1 : 0;
    c.funcs = &TLS_FUNCS;
    c.privctx = t.release();
    if (do_handshake) {
        if (tls_handshake_sync(c, tc, timeout) != 0)
            return -1;
    }
    return 0;
}

// redis_conn.cpp — _redis 原生连接对象（同步阻塞/非阻塞模式、超时与批量 append）
// ============================================================================
// 公开对象：redis.NativeConnection
//   command(argv) / append(argv) / flush(timeout=None)
//   read_reply(timeout=None, accept_push=False) / close() / is_connected() / fd()
// 回复统一转为 VM 值；`-`/`!` 错误帧返回 ErrorReply 薄对象（不在这里抛）。
// 传输/协议错误以 redis.exceptions.{ConnectionError,TimeoutError,InvalidResponse} 抛出。
// ============================================================================
#include "redis_internal.h"

#ifndef _WIN32
#include <poll.h>
#endif
#include <chrono>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <string>

namespace {

double now_sec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

void conn_free_fn(void *self) { delete static_cast<ConnObj *>(self); }

void raise_timeout(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, const char *op) {
    char msg[256];
    snprintf(msg, sizeof msg, "Timeout %s %s:%d", op, co.host.c_str(), co.port);
    api->raise_exception(vm, "redis.exceptions", "TimeoutError", msg);
    throw ExtFail{};
}

void fail_write_or_read(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, const char *op);

// 等待 fd 就绪：timeout<0 无限等待。返回 1=就绪 0=超时 -1=错误
int wait_ready(redisFD fd, bool want_write, double timeout) {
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

// hiredis 回复的唯一属主（跳过 ATTR/PUSH 与取到应答两条路径都在作用域末释放）
struct ReplyFree {
    void operator()(redisReply *r) const noexcept { freeReplyObject(r); }
};
using ReplyPtr = std::unique_ptr<redisReply, ReplyFree>;

} // namespace

void redis_fail_ctx(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, const char *op) {
    redisContext *c = co.c.get(); // 借用：生命周期归 co.c
    if (!c || c->err == 0) {
        char msg[256];
        snprintf(msg, sizeof msg, "Error %s %s:%d", op, co.host.c_str(), co.port);
        redis_fail_exc(api, vm, "ConnectionError", msg);
    }
    int e = c->err;
    char errstr[128];
    memcpy(errstr, c->errstr, sizeof errstr);
    errstr[sizeof errstr - 1] = '\0';
    int is_timeout = (e == REDIS_ERR_TIMEOUT) || strstr(errstr, "timeout") != NULL ||
                     strstr(errstr, "timed out") != NULL || strstr(errstr, "temporarily unavailable") != NULL;
    if (is_timeout) {
        char msg[256];
        snprintf(msg, sizeof msg, "Timeout %s %s:%d", op, co.host.c_str(), co.port);
        redis_fail_exc(api, vm, "TimeoutError", msg);
    }
    if (e == REDIS_ERR_OOM) {
        api->raise(vm, "_redis: out of memory");
        throw ExtFail{};
    }
    if (e == REDIS_ERR_PROTOCOL) {
        char msg[256];
        snprintf(msg, sizeof msg, "Protocol error: %s", errstr);
        redis_fail_exc(api, vm, "InvalidResponse", msg);
    }
    if (e == REDIS_ERR_EOF) {
        redis_fail_exc(api, vm, "ConnectionError", "Server closed the connection");
    }
    redis_fail_exc(api, vm, "ConnectionError", errstr[0] ? errstr : "Connection error");
}

namespace {

void fail_write_or_read(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, const char *op) {
    redis_fail_ctx(api, vm, co, op);
}

// 把 obuf 写完（timeout<0 使用连接配置；阻塞模式由 socket 超时负责）
void flush_impl(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, bool has_timeout, double timeout_val) {
    redisContext *c = co.c.get(); // 借用：生命周期归 co.c
    if (!c)
        redis_fail_exc(api, vm, "ConnectionError", "Connection closed");
    if (!c->obuf || sdslen(c->obuf) == 0)
        return;
    double deadline = -1;
    if (co.mode == 1) {
        if (has_timeout) {
            deadline = timeout_val >= 0 ? now_sec() + timeout_val : -1;
        } else if (co.socket_timeout > 0) {
            deadline = now_sec() + co.socket_timeout;
        }
    }
    for (;;) {
        int done = 0;
        if (redisBufferWrite(c, &done) == REDIS_ERR)
            fail_write_or_read(api, vm, co, "writing to");
        if (done)
            return;
        if (co.mode == 1) {
            double rem = deadline < 0 ? -1 : deadline - now_sec();
            if (deadline >= 0 && rem <= 0)
                raise_timeout(api, vm, co, "writing to");
            int w = wait_ready(c->fd, true, rem);
            if (w == 0)
                raise_timeout(api, vm, co, "writing to");
            if (w < 0)
                redis_fail_exc(api, vm, "ConnectionError", "Error waiting for socket write readiness");
            continue;
        }
        // 阻塞 socket：send 内部会阻塞直到可写；循环直到写完
    }
}

void append_impl(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, const std::vector<std::string> &args) {
    redisContext *c = co.c.get(); // 借用：生命周期归 co.c
    if (!c)
        redis_fail_exc(api, vm, "ConnectionError", "Connection closed");
    if (args.empty()) {
        api->raise(vm, "_redis: command argv must not be empty");
        throw ExtFail{};
    }
    std::vector<const char *> ptrs;
    std::vector<size_t> lens;
    ptrs.reserve(args.size());
    lens.reserve(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        ptrs.push_back(args[i].data());
        lens.push_back(args[i].size());
    }
    if (redisAppendCommandArgv(c, (int)args.size(), ptrs.data(), lens.data()) != REDIS_OK) {
        if (c->err)
            fail_write_or_read(api, vm, co, "writing to");
        api->raise(vm, "_redis: failed to format command");
        throw ExtFail{};
    }
}

// 从 reader 取一个应答（跳过 ATTR；accept_push=false 时跳过 PUSH）。1=取到（out 有效）/0=暂无
int try_drain_reply(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, bool accept_push, pyl_value &out) {
    redisContext *c = co.c.get(); // 借用：生命周期归 co.c
    for (;;) {
        void *reply = NULL; // hiredis C ABI 出参
        if (redisGetReplyFromReader(c, &reply) == REDIS_ERR)
            fail_write_or_read(api, vm, co, "reading from");
        if (!reply)
            return 0;
        ReplyPtr hold((redisReply *)reply);
        int rtype = hold->type;
        if (rtype == REDIS_REPLY_ATTR)
            continue;
        if (rtype == REDIS_REPLY_PUSH && !accept_push)
            continue;
        out = redis_convert_reply(api, vm, hold.get(), 0);
        return 1;
    }
}

// 读一个回复（跳过 ATTR；accept_push=false 时跳过 PUSH）；超时返回 PYL_NONE（连接保持可用）
pyl_value read_impl(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, bool has_timeout, double timeout_val,
                    bool accept_push) {
    redisContext *c = co.c.get(); // 借用：生命周期归 co.c
    if (!c)
        redis_fail_exc(api, vm, "ConnectionError", "Connection closed");
    double deadline = -1;
    bool nonblock = (co.mode == 1);
    bool use_deadline = false;
    if (nonblock) {
        if (has_timeout) {
            if (timeout_val >= 0) {
                deadline = now_sec() + timeout_val;
                use_deadline = true;
            }
        } else if (co.socket_timeout > 0) {
            deadline = now_sec() + co.socket_timeout;
            use_deadline = true;
        }
    } else if (has_timeout) {
        // 阻塞连接显式读超时：等待就绪后超时报 TimeoutError（默认走 socket SO_RCVTIMEO）
        if (timeout_val >= 0) {
            deadline = now_sec() + timeout_val;
            use_deadline = true;
        }
    }
    for (;;) {
        // 1) 先消费 reader 里已解析的答复（pipeline 批量回复可能已全部在缓冲中，
        //    不得先 recv —— 连接已 EOF 时 recv 会报错而丢掉缓冲里的有效应答）
        pyl_value out = PYL_NONE;
        if (try_drain_reply(api, vm, co, accept_push, out))
            return out;
        // 2) 非阻塞写缓冲：待发送命令先写出去
        if (nonblock && c->obuf && sdslen(c->obuf) > 0) {
            double rem = deadline < 0 ? -1 : deadline - now_sec();
            if (use_deadline && rem <= 0)
                return PYL_NONE;
            flush_impl(api, vm, co, true, rem);
        }
        // 3) 从 socket 读取更多字节
        if (nonblock) {
            if (redisBufferRead(c) == REDIS_ERR)
                fail_write_or_read(api, vm, co, "reading from");
            if (try_drain_reply(api, vm, co, accept_push, out))
                return out;
            double rem = deadline < 0 ? -1 : deadline - now_sec();
            if (use_deadline && rem <= 0)
                return PYL_NONE;
            int w = wait_ready(c->fd, false, rem);
            if (w == 0)
                return PYL_NONE;
            if (w < 0)
                redis_fail_exc(api, vm, "ConnectionError", "Error waiting for socket read readiness");
        } else {
            if (use_deadline) {
                double rem = deadline - now_sec();
                if (rem <= 0)
                    raise_timeout(api, vm, co, "reading from");
                int w = wait_ready(c->fd, false, rem);
                if (w == 0)
                    raise_timeout(api, vm, co, "reading from");
                if (w < 0)
                    redis_fail_exc(api, vm, "ConnectionError", "Error waiting for socket read readiness");
            }
            if (redisBufferRead(c) == REDIS_ERR)
                fail_write_or_read(api, vm, co, "reading from");
        }
    }
}

bool get_opt_bool(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, bool def) {
    if (v == PYL_UNDEF || v == PYL_NONE)
        return def;
    int err = 0;
    int t = api->truth(vm, v, &err);
    if (err) {
        if (!api->pending(vm))
            api->raise(vm, "_redis: invalid boolean argument");
        throw ExtFail{};
    }
    return t != 0;
}

bool get_opt_timeout(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, double &out) {
    if (v == PYL_UNDEF || v == PYL_NONE)
        return false;
    int ok = 0;
    double d = api->as_float(vm, v, &ok);
    if (!ok || isnan(d) || isinf(d) || d < 0.0 || d > 2100000.0) {
        api->raise(vm, "_redis: timeout must be a non-negative finite number or None");
        throw ExtFail{};
    }
    out = d;
    return true;
}

} // namespace

// ---- 对象方法（user/self 即 ConnObj，宿主 C ABI 边界保证非空） ----

pyl_value f_conn_command(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    ConnObj &co = *(ConnObj *)user;
    if (nargs < 1) {
        api->raise(vm, "_redis: command() missing argv");
        throw ExtFail{};
    }
    std::vector<std::string> args;
    redis_collect_argv(api, vm, api->arg(vm, 0), args);
    if (!co.c)
        redis_fail_exc(api, vm, "ConnectionError", "Connection closed");
    append_impl(api, vm, co, args);
    flush_impl(api, vm, co, false, 0);
    return read_impl(api, vm, co, false, 0, false);
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}

pyl_value f_conn_append(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    ConnObj &co = *(ConnObj *)user;
    if (nargs < 1) {
        api->raise(vm, "_redis: append() missing argv");
        throw ExtFail{};
    }
    std::vector<std::string> args;
    redis_collect_argv(api, vm, api->arg(vm, 0), args);
    append_impl(api, vm, co, args);
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}

pyl_value f_conn_flush(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    ConnObj &co = *(ConnObj *)user;
    bool has = false;
    double tv = 0;
    if (kw) {
        pyl_value v = api->kwarg(vm, "timeout");
        has = get_opt_timeout(api, vm, v, tv);
    }
    flush_impl(api, vm, co, has, tv);
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}

pyl_value f_conn_read_reply(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    ConnObj &co = *(ConnObj *)user;
    bool has = false;
    double tv = 0;
    bool accept_push = false;
    if (kw) {
        pyl_value v = api->kwarg(vm, "timeout");
        has = get_opt_timeout(api, vm, v, tv);
        accept_push = get_opt_bool(api, vm, api->kwarg(vm, "accept_push"), false);
    }
    return read_impl(api, vm, co, has, tv, accept_push);
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}

pyl_value f_conn_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)api;
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    ConnObj &co = *(ConnObj *)user;
    co.c.reset();
    return PYL_NONE;
}

pyl_value f_conn_is_connected(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    ConnObj &co = *(ConnObj *)user;
    return (co.c && co.c->err == 0 && co.c->fd != REDIS_INVALID_FD) ? PYL_TRUE : PYL_FALSE;
}

pyl_value f_conn_fd(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    ConnObj &co = *(ConnObj *)user;
    if (!co.c)
        return api->new_int(vm, -1);
    return api->new_int(vm, (int64_t)co.c->fd);
}

pyl_value h_conn_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    ConnObj *co = (ConnObj *)self; // C ABI 边界：作为绑定方法的 user 回传宿主（非空）
    if (strcmp(name, "command") == 0)
        return api->new_function(vm, f_conn_command, co);
    if (strcmp(name, "append") == 0)
        return api->new_function(vm, f_conn_append, co);
    if (strcmp(name, "flush") == 0)
        return api->new_function(vm, f_conn_flush, co);
    if (strcmp(name, "read_reply") == 0)
        return api->new_function(vm, f_conn_read_reply, co);
    if (strcmp(name, "close") == 0)
        return api->new_function(vm, f_conn_close, co);
    if (strcmp(name, "is_connected") == 0)
        return api->new_function(vm, f_conn_is_connected, co);
    if (strcmp(name, "fd") == 0)
        return api->new_function(vm, f_conn_fd, co);
    if (strcmp(name, "mode") == 0)
        return api->new_str(vm, co->mode ? "nonblocking" : "blocking", co->mode ? 11 : 8);
    if (strcmp(name, "host") == 0)
        return api->new_str(vm, co->host.c_str(), co->host.size());
    if (strcmp(name, "port") == 0)
        return api->new_int(vm, co->port);
    if (strcmp(name, "socket_timeout") == 0) {
        if (co->socket_timeout > 0)
            return api->new_float(co->socket_timeout);
        return PYL_NONE;
    }
    *err = 1;
    return PYL_NONE;
}

static const pyl_obj_hooks CONN_HOOKS = {sizeof(pyl_obj_hooks), "redis.NativeConnection", h_conn_getattr, NULL,
                                         conn_free_fn};

const pyl_obj_hooks *conn_hooks() { return &CONN_HOOKS; }

// ---- 模块级 connect(options...) ----

namespace {
pyl_value kw_or_arg(const pyl_ApiV1 *api, pyl_vm *vm, const char *name, int idx) {
    pyl_value v = api->kwarg(vm, name);
    if (v != PYL_UNDEF)
        return v;
    if (idx >= 0 && idx < api->nargs(vm))
        return api->arg(vm, idx);
    return PYL_UNDEF;
}

std::string opt_str(const pyl_ApiV1 *api, pyl_vm *vm, const char *name, int idx, const char *def) {
    pyl_value v = kw_or_arg(api, vm, name, idx);
    if (v == PYL_UNDEF || v == PYL_NONE)
        return def ? std::string(def) : std::string();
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
} // namespace

pyl_value redis_f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    std::string host = opt_str(api, vm, "host", 0, "127.0.0.1");
    int port = 6379;
    {
        pyl_value v = kw_or_arg(api, vm, "port", 1);
        if (v != PYL_UNDEF && v != PYL_NONE) {
            int ok = 0;
            int64_t p = api->as_int(vm, v, &ok);
            if (!ok || p < 0 || p > 65535) {
                api->raise(vm, "_redis: option 'port' must be int in 0..65535");
                throw ExtFail{};
            }
            port = (int)p;
        }
    }
    std::string unix_sock = opt_str(api, vm, "unix_socket", -1, "");
    std::string mode = opt_str(api, vm, "mode", -1, "blocking");
    int nonblock = 0;
    if (mode == "nonblocking") {
        nonblock = 1;
    } else if (mode != "blocking") {
        api->raise(vm, "_redis: unsupported connection mode '%s'", mode.c_str());
        throw ExtFail{};
    }
    bool keepalive = get_opt_bool(api, vm, kw_or_arg(api, vm, "keepalive", -1), false);

    double ct = 0, st = 0;
    bool has_ct = get_opt_timeout(api, vm, kw_or_arg(api, vm, "connect_timeout", -1), ct);
    bool has_st = get_opt_timeout(api, vm, kw_or_arg(api, vm, "socket_timeout", -1), st);
    struct timeval ctv, stv;
    if (has_ct && ct > 0) {
        ctv.tv_sec = (long)ct;
        ctv.tv_usec = (long)((ct - (double)ctv.tv_sec) * 1e6);
    }
    if (has_st && st > 0) {
        stv.tv_sec = (long)st;
        stv.tv_usec = (long)((st - (double)stv.tv_sec) * 1e6);
    }

    redisOptions opt;
    memset(&opt, 0, sizeof opt);
    if (has_ct && ct > 0)
        opt.connect_timeout = &ctv;
    if (has_st && st > 0)
        opt.command_timeout = &stv;
    if (nonblock)
        opt.options |= REDIS_OPT_NONBLOCK;
    opt.options |= REDIS_OPT_NO_PUSH_AUTOFREE; // PUSH 由脚本层/read_reply 决定是否消费
    if (!unix_sock.empty())
        REDIS_OPTIONS_SET_UNIX(&opt, unix_sock.c_str());
    else
        REDIS_OPTIONS_SET_TCP(&opt, host.c_str(), port);

    RedisTlsConfig tls;
    redis_tls_parse_opts(api, vm, tls);

    // 上下文先由 c 持有；连接成功后移交给 ConnObj，之后随对象析构
    RedisCtxPtr c(redisConnectWithOptions(&opt));
    if (!c) {
        api->raise(vm, "_redis: out of memory");
        throw ExtFail{};
    }
    if (!c->err && tls.enabled) {
        double hs_timeout = (has_ct && ct > 0) ? ct : -1;
        (void)redis_tls_attach(*c, tls, host.c_str(), 1, hs_timeout);
    }
    if (c->err) {
        char errstr[128];
        memcpy(errstr, c->errstr, sizeof errstr);
        errstr[sizeof errstr - 1] = '\0';
        int e = c->err;
        c.reset();
        int is_timeout = (e == REDIS_ERR_TIMEOUT) || strstr(errstr, "timeout") != NULL ||
                         strstr(errstr, "timed out") != NULL;
        if (is_timeout) {
            redis_fail_exc(api, vm, "TimeoutError", "Timeout connecting to server");
        }
        char msg[320];
        snprintf(msg, sizeof msg, "Error %s connecting to %s:%d.", errstr, host.c_str(), port);
        redis_fail_exc(api, vm, "ConnectionError", msg);
    }
    if (keepalive)
        redisEnableKeepAlive(c.get());

    // OOM 走 bad_alloc → 入口 catch（与原 calloc 失败同一报错文本）；co 析构时连带释放 c
    std::unique_ptr<ConnObj> co(new ConnObj());
    co->c = std::move(c);
    co->mode = nonblock;
    co->socket_timeout = (has_st && st > 0) ? st : 0;
    co->port = port;
    co->host = unix_sock.empty() ? host : unix_sock;
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, conn_hooks(), co, &box))
        throw ExtFail{};
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: unexpected C++ exception");
}

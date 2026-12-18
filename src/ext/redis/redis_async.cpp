// redis_async.cpp — _redis 原生异步连接（hiredis redisAsyncContext + VM aio 桥）
// ============================================================================
// 事件驱动模型（不建后台线程 / 不自建定时线程）：
//   * 自定义 redisAsyncEv：addRead/addWrite/delRead/delWrite 经 api->aio_watch_cb /
//     api->aio_unwatch 登记到宿主事件循环（owner=本插件对象 self，GC 自动摘除）；
//     就绪回调在循环线程调用 redisAsyncHandleRead/Write。
//   * 回复/连接/断开事件经脚本注册的 dispatcher 函数回调（持久句柄 + mark_slots）：
//       notify(token, kind, payload)
//       token=0：连接生命周期；kind=2 连接成功(payload=None)，kind=1 连接失败/断开(payload=错误文本)
//       token>0：命令回复；kind=0 成功(payload=转换后的 VM 值/ErrorReply)，kind=1 传输/断开错误
//   * 超时/取消由脚本层 wait_for/任务取消驱动，取消即关闭本连接（迟到回复随连接丢弃）。
// ============================================================================
#include "redis_internal.h"

extern "C" {
#include "async.h"
}

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

namespace {

const int64_t ASYNC_TOK_READ = 1;
const int64_t ASYNC_TOK_WRITE = 2;

struct AsyncConn {
    redisAsyncContext *ac;
    const pyl_ApiV1 *api;
    pyl_vm *vm;
    char *host;
    int port;
    int fd;
    int read_armed;
    int write_armed;
    uint32_t write_mask; // 实际登记的 mask（Windows 非阻塞 connect 期读+写）
    int connected;
    int silent;    // 主动关闭：抑制事件通知
    int destroying; // GC free 钩子内：禁止任何 VM api（除 handle_release）
    pyl_value handler;
    int has_handler;
};

pyl_value watch_read_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);
pyl_value watch_write_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);

void async_notify_msg(AsyncConn *a, int64_t token, int kind, const char *msg) {
    if (!a || a->destroying || a->silent || !a->has_handler || !a->api || !a->vm)
        return;
    const pyl_ApiV1 *api = a->api;
    pyl_vm *vm = a->vm;
    if (api->pending(vm))
        return;
    pyl_value sv = api->new_str(vm, msg ? msg : "", msg ? strlen(msg) : 0);
    if (api->pending(vm))
        return;
    pyl_value args[3];
    args[0] = api->new_int(vm, token);
    args[1] = api->new_int(vm, kind);
    args[2] = sv;
    if (api->pending(vm))
        return;
    int err = 0;
    api->pcall(vm, a->handler, args, 3, &err); // 异常吞掉：dispatcher 自身按 Future 收口
}

void async_notify_value(AsyncConn *a, int64_t token, int kind, pyl_value payload) {
    if (!a || a->destroying || a->silent || !a->has_handler || !a->api || !a->vm)
        return;
    const pyl_ApiV1 *api = a->api;
    pyl_vm *vm = a->vm;
    if (api->pending(vm))
        return;
    pyl_value args[3];
    args[0] = api->new_int(vm, token);
    args[1] = api->new_int(vm, kind);
    args[2] = payload;
    if (api->pending(vm))
        return;
    int err = 0;
    api->pcall(vm, a->handler, args, 3, &err);
}

void async_reply_cb(redisAsyncContext *ac, void *reply, void *privdata) {
    AsyncConn *a = (AsyncConn *)ac->data;
    int64_t token = (int64_t)(intptr_t)privdata;
    if (!a || a->destroying || a->silent)
        return;
    if (!reply) {
        char msg[200];
        const char *es = ac->c.errstr;
        if (!es || !*es)
            es = "Server closed the connection";
        snprintf(msg, sizeof msg, "%s", es);
        async_notify_msg(a, token, 1, msg);
        return;
    }
    const pyl_ApiV1 *api = a->api;
    pyl_vm *vm = a->vm;
    if (!api || !vm || api->pending(vm))
        return;
    int rtype = ((redisReply *)reply)->type;
    if (rtype == REDIS_REPLY_ATTR)
        return; // 属性帧不占用命令应答（RESP3 属性前置帧边角；暂忽略）
    try {
        pyl_value val = redis_convert_reply(api, vm, (const redisReply *)reply, 0);
        if (api->pending(vm))
            return;
        async_notify_value(a, token, 0, val);
    } catch (const ExtFail &) {
        // 转换失败（pending 已登记）：不要从 aio 回调抛出，丢弃该完成
    } catch (const std::bad_alloc &) {
    }
}

void async_on_connect(const redisAsyncContext *cac, int status) {
    redisAsyncContext *ac = (redisAsyncContext *)cac;
    AsyncConn *a = (AsyncConn *)ac->data;
    if (!a) {
        if (status != REDIS_OK)
            ac->data = NULL;
        return;
    }
    if (status == REDIS_OK) {
        a->connected = 1;
        if (!a->destroying && !a->silent)
            async_notify_value(a, 0, 2, PYL_NONE);
    } else {
        a->connected = 0;
        char msg[256];
        const char *es = ac->errstr ? ac->errstr : ac->c.errstr;
        if (!es || !*es)
            es = "Connection failed";
        snprintf(msg, sizeof msg, "Error %s connecting to %s:%d.", es, a->host ? a->host : "server", a->port);
        if (!a->destroying && !a->silent)
            async_notify_msg(a, 0, 1, msg);
        a->ac = NULL; // hiredis 在本回调返回后释放上下文
    }
}

void async_on_disconnect(const redisAsyncContext *cac, int status) {
    (void)status;
    redisAsyncContext *ac = (redisAsyncContext *)cac;
    AsyncConn *a = (AsyncConn *)ac->data;
    if (!a)
        return;
    a->connected = 0;
    a->ac = NULL; // hiredis 在本回调返回后释放上下文
    if (a->destroying || a->silent)
        return;
    char msg[200];
    const char *es = ac->errstr ? ac->errstr : ac->c.errstr;
    if (!es || !*es)
        es = "Server closed the connection";
    snprintf(msg, sizeof msg, "%s", es);
    async_notify_msg(a, 0, 1, msg);
}

void ev_add_read(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || a->destroying || a->read_armed || !a->ac || !a->api || !a->vm)
        return;
    redisFD fd = a->ac->c.fd;
    if (fd == REDIS_INVALID_FD)
        return;
    if (a->api->aio_watch_cb(a->vm, a, (int)fd, PYL_AIO_READ, ASYNC_TOK_READ, PYL_AIO_LEVEL, watch_read_cb, a) != 0)
        return;
    a->fd = (int)fd;
    a->read_armed = 1;
}

void ev_del_read(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || !a->read_armed)
        return;
    if (!a->destroying && a->api && a->vm)
        a->api->aio_unwatch(a->vm, a, a->fd, PYL_AIO_READ, ASYNC_TOK_READ);
    a->read_armed = 0;
}

void ev_add_write(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || a->destroying || a->write_armed || !a->ac || !a->api || !a->vm)
        return;
    redisFD fd = a->ac->c.fd;
    if (fd == REDIS_INVALID_FD)
        return;
    uint32_t mask = PYL_AIO_WRITE;
#ifdef _WIN32
    // Windows WSAPoll 对失败的非阻塞 connect 可能不报可写就绪；连接完成前同时关注
    // 读就绪（对端拒绝/挂断会以读/错误就绪唤醒同一回调，HandleWrite 再检查 SO_ERROR）
    if (!(a->ac->c.flags & REDIS_CONNECTED))
        mask |= PYL_AIO_READ;
#endif
    if (a->api->aio_watch_cb(a->vm, a, (int)fd, mask, ASYNC_TOK_WRITE, PYL_AIO_LEVEL, watch_write_cb, a) != 0)
        return;
    a->fd = (int)fd;
    a->write_mask = mask;
    a->write_armed = 1;
}

void ev_del_write(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a || !a->write_armed)
        return;
    if (!a->destroying && a->api && a->vm)
        a->api->aio_unwatch(a->vm, a, a->fd, a->write_mask, ASYNC_TOK_WRITE);
    a->write_armed = 0;
}

void ev_cleanup(void *data) {
    AsyncConn *a = (AsyncConn *)data;
    if (!a)
        return;
    if (!a->destroying && a->api && a->vm) {
        if (a->read_armed)
            a->api->aio_unwatch(a->vm, a, a->fd, PYL_AIO_READ, ASYNC_TOK_READ);
        if (a->write_armed)
            a->api->aio_unwatch(a->vm, a, a->fd, a->write_mask, ASYNC_TOK_WRITE);
    }
    a->read_armed = 0;
    a->write_armed = 0;
}

pyl_value watch_read_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)api;
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user;
    if (a && !a->destroying && a->ac)
        redisAsyncHandleRead(a->ac);
    return PYL_NONE;
}

pyl_value watch_write_cb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)api;
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user;
    if (a && !a->destroying && a->ac)
        redisAsyncHandleWrite(a->ac);
    return PYL_NONE;
}

void async_free_fn(void *self) {
    AsyncConn *a = (AsyncConn *)self;
    if (!a)
        return;
    a->destroying = 1;
    a->silent = 1;
    if (a->has_handler && a->api) {
        a->api->handle_release(a->vm, a->handler);
    }
    a->has_handler = 0;
    a->handler = PYL_NONE;
    a->api = NULL;
    a->vm = NULL;
    if (a->ac) {
        redisAsyncContext *ac = a->ac;
        a->ac = NULL;
        ac->data = NULL; // 抑制 free 期间的脚本事件回调
        redisAsyncFree(ac);
    }
    free(a->host);
    free(a);
}

void async_mark_slots(pyl_vm *vm, void *self, pyl_mark_slots_fn cb, void *ud) {
    (void)vm;
    AsyncConn *a = (AsyncConn *)self;
    if (!a)
        return;
    if (a->has_handler)
        cb(ud, &a->handler);
}

// ---- 对象方法 ----

pyl_value f_async_start(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user;
    if (nargs < 1) {
        api->raise(vm, "_redis: start(handler) expects one callable");
        throw ExtFail{};
    }
    if (!a->ac)
        redis_fail_exc(api, vm, "ConnectionError", "Connection is closed");
    pyl_value nh = api->arg(vm, 0);
    int hr = api->handle_retain_slot(vm, &nh);
    if (hr < 0 || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_redis: failed to retain async handler");
        throw ExtFail{};
    }
    if (a->has_handler)
        api->handle_release(vm, a->handler);
    a->handler = nh;
    a->has_handler = 1;
    a->api = api;
    a->vm = vm;
    api->barrier(vm, a->handler);

    redisAsyncContext *ac = a->ac;
    ac->ev.data = a;
    ac->ev.addRead = ev_add_read;
    ac->ev.delRead = ev_del_read;
    ac->ev.addWrite = ev_add_write;
    ac->ev.delWrite = ev_del_write;
    ac->ev.cleanup = ev_cleanup;
    ac->ev.scheduleTimer = NULL;
    ac->data = a;
    if (redisAsyncSetConnectCallback(ac, async_on_connect) != REDIS_OK) {
        api->raise(vm, "_redis: async connect callback already set");
        throw ExtFail{};
    }
    if (redisAsyncSetDisconnectCallback(ac, async_on_disconnect) != REDIS_OK) {
        api->raise(vm, "_redis: async disconnect callback already set");
        throw ExtFail{};
    }
    // 立即探测一次连接完成状态（同步失败/立即完成路径在此收口；Windows WSAPoll
    // 对失败的非阻塞 connect 可能不报可写就绪，不能只等事件）
    if (a->ac == ac)
        redisAsyncHandleWrite(ac);
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
}

pyl_value f_async_command(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user;
    if (nargs < 2) {
        api->raise(vm, "_redis: command(argv, token) expects two arguments");
        throw ExtFail{};
    }
    int ok = 0;
    int64_t token = api->as_int(vm, api->arg(vm, 1), &ok);
    if (!ok || token <= 0) {
        api->raise(vm, "_redis: async command token must be a positive int");
        throw ExtFail{};
    }
    std::vector<std::string> args;
    redis_collect_argv(api, vm, api->arg(vm, 0), args);
    if (args.empty()) {
        api->raise(vm, "_redis: command argv must not be empty");
        throw ExtFail{};
    }
    if (!a->ac || a->silent)
        redis_fail_exc(api, vm, "ConnectionError", "Connection is closed");
    if (!a->has_handler || !a->api)
        redis_fail_exc(api, vm, "ConnectionError", "Async connection is not started");
    std::vector<const char *> ptrs;
    std::vector<size_t> lens;
    ptrs.reserve(args.size());
    lens.reserve(args.size());
    for (size_t i = 0; i < args.size(); i++) {
        ptrs.push_back(args[i].data());
        lens.push_back(args[i].size());
    }
    int r = redisAsyncCommandArgv(a->ac, async_reply_cb, (void *)(intptr_t)token, (int)args.size(), ptrs.data(),
                                  lens.data());
    if (r != REDIS_OK) {
        char msg[200];
        const char *es = a->ac->c.errstr;
        if (!es || !*es)
            es = "Connection closed";
        snprintf(msg, sizeof msg, "%s", es);
        redis_fail_exc(api, vm, "ConnectionError", msg);
    }
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
}

pyl_value f_async_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)vm;
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)api;
    AsyncConn *a = (AsyncConn *)user;
    if (!a)
        return PYL_NONE;
    if (a->has_handler && a->api) {
        a->api->handle_release(a->vm, a->handler);
        a->has_handler = 0;
        a->handler = PYL_NONE;
    }
    if (a->ac) {
        a->silent = 1;
        a->connected = 0;
        redisAsyncContext *ac = a->ac;
        a->ac = NULL;
        ac->data = NULL; // 抑制 free 期间的回调通知
        redisAsyncFree(ac); // ev.cleanup 在此调用（api 仍有效，可 unwatch）
    }
    a->connected = 0;
    a->api = NULL;
    a->vm = NULL;
    a->read_armed = 0;
    a->write_armed = 0;
    return PYL_NONE;
}

pyl_value f_async_is_connected(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user;
    (void)api;
    (void)vm;
    return (a && a->connected && a->ac) ? PYL_TRUE : PYL_FALSE;
}

pyl_value f_async_fd(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    AsyncConn *a = (AsyncConn *)user;
    if (!a || !a->ac)
        return api->new_int(vm, -1);
    return api->new_int(vm, (int64_t)a->ac->c.fd);
}

pyl_value async_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    AsyncConn *a = (AsyncConn *)self;
    if (strcmp(name, "start") == 0)
        return api->new_function(vm, f_async_start, a);
    if (strcmp(name, "command") == 0)
        return api->new_function(vm, f_async_command, a);
    if (strcmp(name, "close") == 0)
        return api->new_function(vm, f_async_close, a);
    if (strcmp(name, "is_connected") == 0)
        return api->new_function(vm, f_async_is_connected, a);
    if (strcmp(name, "fd") == 0)
        return api->new_function(vm, f_async_fd, a);
    if (strcmp(name, "host") == 0)
        return api->new_str(vm, a->host ? a->host : "", strlen(a->host ? a->host : ""));
    if (strcmp(name, "port") == 0)
        return api->new_int(vm, a->port);
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks ASYNC_HOOKS = {sizeof(pyl_obj_hooks),
                                   "redis.AsyncConnection",
                                   async_getattr,
                                   NULL,
                                   async_free_fn,
                                   0,
                                   0,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   NULL,
                                   async_mark_slots};

// ---- 选项解析（与同步 connect 同口径） ----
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

const pyl_obj_hooks *async_hooks() { return &ASYNC_HOOKS; }

pyl_value redis_f_async_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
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
    std::string mode = opt_str(api, vm, "mode", -1, "async");
    if (mode != "async" && mode != "nonblocking") {
        api->raise(vm, "_redis: unsupported async connection mode '%s'", mode.c_str());
        throw ExtFail{};
    }
    pyl_value kv = kw_or_arg(api, vm, "keepalive", -1);
    int keepalive = 0;
    if (kv != PYL_UNDEF && kv != PYL_NONE) {
        int terr = 0;
        keepalive = api->truth(vm, kv, &terr) != 0;
        if (terr) {
            if (!api->pending(vm))
                api->raise(vm, "_redis: invalid boolean argument");
            throw ExtFail{};
        }
    }
    // 超时参数由脚本层 wait_for 管理；这里接收以兼容统一选项形状
    (void)kw_or_arg(api, vm, "connect_timeout", -1);

    RedisTlsConfig tls;
    redis_tls_parse_opts(api, vm, tls);

    redisOptions opt;
    memset(&opt, 0, sizeof opt);
    opt.options |= REDIS_OPT_NONBLOCK;
    if (!unix_sock.empty())
        REDIS_OPTIONS_SET_UNIX(&opt, unix_sock.c_str());
    else
        REDIS_OPTIONS_SET_TCP(&opt, host.c_str(), port);

    redisAsyncContext *ac = redisAsyncConnectWithOptions(&opt);
    if (!ac) {
        api->raise(vm, "_redis: out of memory");
        throw ExtFail{};
    }
    if (ac->err) {
        char errstr[128];
        const char *src = ac->errstr ? ac->errstr : ac->c.errstr;
        snprintf(errstr, sizeof errstr, "%s", src ? src : "Connection failed");
        int e = ac->err;
        redisAsyncFree(ac);
        int is_timeout = (e == REDIS_ERR_TIMEOUT) || strstr(errstr, "timeout") != NULL ||
                         strstr(errstr, "timed out") != NULL;
        if (is_timeout)
            redis_fail_exc(api, vm, "TimeoutError", "Timeout connecting to server");
        char msg[320];
        snprintf(msg, sizeof msg, "Error %s connecting to %s:%d.", errstr, host.c_str(), port);
        redis_fail_exc(api, vm, "ConnectionError", msg);
    }
    if (tls.enabled) {
        if (redis_tls_attach(&ac->c, tls, host.c_str(), 0, -1) != 0) {
            char errstr[160];
            snprintf(errstr, sizeof errstr, "%s", ac->c.errstr[0] ? ac->c.errstr : "TLS setup failed");
            redisAsyncFree(ac);
            char msg[320];
            snprintf(msg, sizeof msg, "Error %s connecting to %s:%d.", errstr, host.c_str(), port);
            redis_fail_exc(api, vm, "ConnectionError", msg);
        }
    }
    if (keepalive)
        redisEnableKeepAlive(&ac->c);

    AsyncConn *a = (AsyncConn *)calloc(1, sizeof(AsyncConn));
    if (!a) {
        redisAsyncFree(ac);
        api->raise(vm, "_redis: out of memory");
        throw ExtFail{};
    }
    a->ac = ac;
    a->host = strdup(unix_sock.empty() ? host.c_str() : unix_sock.c_str());
    if (!a->host) {
        redisAsyncFree(ac);
        free(a);
        api->raise(vm, "_redis: out of memory");
        throw ExtFail{};
    }
    a->port = port;
    a->fd = -1;
    a->handler = PYL_NONE;
    ac->data = a;
    return redis_new_object_protected(api, vm, async_hooks(), a, async_free_fn);
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
}

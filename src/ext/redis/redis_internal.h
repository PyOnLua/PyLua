// redis_internal.h — _redis.pil 内部结构、错误收口与回复转换声明
// ============================================================================
// 原生层只做连接/传输、hiredis 协议解析、原生回复 → VM 值转换；脚本层
// （stdlib/redis/）负责 API 外形、握手、编码/解码、异常映射与连接池。
// ============================================================================
#pragma once

#include "host/pylua_ext.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <poll.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#endif

extern "C" {
#include "hiredis.h"
}

#include <errno.h>
#include <limits.h>
#include <memory>
#include <new>
#include <string.h>
#include <string>
#include <vector>

#include "host/pylua_ext.hpp"

// 插件内部失败统一走 C++ 异常：raise/raise_value 仍只登记 pending，入口单一 catch
// 返回 PYL_UNDEF，公共 C ABI 的“非抛出”契约不变。
struct ExtFail {};
#define EXT_FAIL(api, vm, ...)                                                                                         \
    do {                                                                                                               \
        (api)->raise((vm), __VA_ARGS__);                                                                               \
        throw ExtFail{};                                                                                               \
    } while (0)

// 等待 fd 就绪：timeout<0 无限等待。返回 1=就绪 0=超时 -1=错误
static inline int redis_wait_ready(redisFD fd, bool want_write, double timeout) {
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

// connect / async_connect 选项解析（与同步 connect 同口径）
static inline pyl_value redis_kw_or_arg(const pyl_ApiV1 *api, pyl_vm *vm, const char *name, int idx) {
    pyl_value v = api->kwarg(vm, name);
    if (v != PYL_UNDEF)
        return v;
    if (idx >= 0 && idx < api->nargs(vm))
        return api->arg(vm, idx);
    return PYL_UNDEF;
}

static inline std::string redis_opt_str(const pyl_ApiV1 *api, pyl_vm *vm, const char *name, int idx,
                                        const char *def) {
    pyl_value v = redis_kw_or_arg(api, vm, name, idx);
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

// 以 redis.exceptions 模块里的异常类登记 pending 并展开（缺失时宿主回落 RuntimeError）
static inline void redis_fail_exc(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *msg) {
    api->raise_exception(vm, "redis.exceptions", cls, msg);
    throw ExtFail{};
}

// hiredis 同步上下文的唯一属主（析构调 redisFree）
struct RedisCtxFree {
    void operator()(redisContext *c) const noexcept { redisFree(c); }
};
using RedisCtxPtr = std::unique_ptr<redisContext, RedisCtxFree>;

// 同步连接对象（redis.NativeConnection 的插件 self）；close() 即置空 c
struct ConnObj {
    RedisCtxPtr c;
    int mode = 0; // 0 = blocking, 1 = nonblocking
    double socket_timeout = 0;
    std::string host;
    int port = 0;
};

// TLS 选项（redis_tls.cpp）：naked-None/缺省由脚本层与原生层共同归一化
struct RedisTlsConfig {
    int enabled;
    int verify_peer;
    int check_hostname;
    int min_version;
    std::string ca_certs;
    std::string ca_path;
    std::string certfile;
    std::string keyfile;
    std::string ciphers;
    std::string server_hostname;
    RedisTlsConfig() : enabled(0), verify_peer(1), check_hostname(1), min_version(0) {}
};

// 解析 connect/async_connect 的 ssl_* / server_hostname 关键字选项；错误登记 pending 并抛 ExtFail
void redis_tls_parse_opts(const pyl_ApiV1 *api, pyl_vm *vm, RedisTlsConfig &cfg);
// 为 redisContext 挂接 TLS 传输。do_handshake=0 用于异步连接（由 read/write 回调推进握手）；
// 失败时写入 c->err/c->errstr 并返回 -1（已创建的 TLS 资源自行清理）
int redis_tls_attach(redisContext &c, const RedisTlsConfig &cfg, const char *host, int do_handshake,
                     double timeout);

const pyl_obj_hooks *conn_hooks();
const pyl_obj_hooks *err_hooks();
const pyl_obj_hooks *bignum_hooks();

// 回复转换：递归把 redisReply 转为 VM 值；深度超限/分配失败抛 ExtFail（pending 已登记）
pyl_value redis_convert_reply(const pyl_ApiV1 *api, pyl_vm *vm, const redisReply *r, int depth);
// 传输/协议错误 → redis.exceptions.{ConnectionError,TimeoutError,InvalidResponse}（pending + 抛 ExtFail）
void redis_fail_ctx(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj &co, const char *op);
// 从脚本值取 argv（list/tuple of bytes-like），失败登记 pending 并抛 ExtFail
void redis_collect_argv(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value argv, std::vector<std::string> &out);
// ErrorReply / BigNum 访问助手
pyl_value redis_error_message(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v);
pyl_value redis_bignum_text(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v);
// 模块 connect 入口
pyl_value redis_f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);
// 模块 async_connect 入口（redis_async.cpp）
pyl_value redis_f_async_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);

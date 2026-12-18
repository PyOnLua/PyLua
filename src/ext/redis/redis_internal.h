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
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#endif

extern "C" {
#include "hiredis.h"
}

#include <errno.h>
#include <new>
#include <string>
#include <vector>

// 插件内部失败统一走 C++ 异常：raise/raise_value 仍只登记 pending，入口单一 catch
// 返回 PYL_UNDEF，公共 C ABI 的“非抛出”契约不变。
struct ExtFail {};
#define EXT_FAIL(api, vm, ...)                                                                                         \
    do {                                                                                                               \
        (api)->raise((vm), __VA_ARGS__);                                                                               \
        throw ExtFail{};                                                                                               \
    } while (0)

// 以 redis.exceptions 模块里的异常类登记 pending 并展开（缺失时宿主回落 RuntimeError）
static inline void redis_fail_exc(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *msg) {
    api->raise_exception(vm, "redis.exceptions", cls, msg);
    throw ExtFail{};
}

struct ConnObj {
    redisContext *c;
    int mode; // 0 = blocking, 1 = nonblocking
    double socket_timeout;
    char *host;
    int port;
};

const pyl_obj_hooks *conn_hooks();
const pyl_obj_hooks *err_hooks();
const pyl_obj_hooks *bignum_hooks();

// 回复转换：递归把 redisReply 转为 VM 值；深度超限/分配失败抛 ExtFail（pending 已登记）
pyl_value redis_convert_reply(const pyl_ApiV1 *api, pyl_vm *vm, const redisReply *r, int depth);
// 传输/协议错误 → redis.exceptions.{ConnectionError,TimeoutError,InvalidResponse}（pending + 抛 ExtFail）
void redis_fail_ctx(const pyl_ApiV1 *api, pyl_vm *vm, ConnObj *co, const char *op);
// 从脚本值取 argv（list/tuple of bytes-like），失败登记 pending 并抛 ExtFail
void redis_collect_argv(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value argv, std::vector<std::string> &out);
// 受保护构造插件对象（OOM/脚本异常经 pcall_native 收口；失败调 on_fail(self) 并抛 ExtFail）
pyl_value redis_new_object_protected(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks *hooks, void *self,
                                     void (*on_fail)(void *));
// ErrorReply / BigNum 访问助手
pyl_value redis_error_message(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v);
pyl_value redis_bignum_text(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v);
// 模块 connect 入口
pyl_value redis_f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);
// 模块 async_connect 入口（redis_async.cpp）
pyl_value redis_f_async_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);

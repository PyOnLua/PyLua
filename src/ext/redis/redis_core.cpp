// redis_core.cpp — _redis.pil 模块入口（ABI v9）
// ============================================================================
// Redis 脚本库（stdlib/redis/）的二进制底座：同步/非阻塞连接、hiredis
// RESP2/RESP3 协议解析、原生回复 → VM 值转换。脚本层永远看不到 hiredis 的
// redisReply*/redisContext*。
//
// 协议/传输底座：third_party/hiredis（1.5.1，MANIFEST.sha256 锁定）。
// ============================================================================
#include "redis_internal.h"

#include <string.h>

namespace {

pyl_value f_abi_version(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_int(vm, PYL_ABI_VERSION);
}

pyl_value f_is_error_reply(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (nargs < 1)
        return PYL_FALSE;
    void *p = NULL;
    return api->plugin_self(vm, api->arg(vm, 0), err_hooks(), &p) ? PYL_TRUE : PYL_FALSE;
}

pyl_value f_error_message(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (nargs < 1)
        return PYL_NONE;
    return redis_error_message(api, vm, api->arg(vm, 0));
}

pyl_value f_is_bignum(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (nargs < 1)
        return PYL_FALSE;
    void *p = NULL;
    return api->plugin_self(vm, api->arg(vm, 0), bignum_hooks(), &p) ? PYL_TRUE : PYL_FALSE;
}

pyl_value f_bignum_value(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (nargs < 1)
        return PYL_NONE;
    return redis_bignum_text(api, vm, api->arg(vm, 0));
}

} // namespace

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__redis(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                       void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value m = api->new_module(vm, "_redis");
    if (api->pending(vm))
        throw ExtFail{};
    api->module_set(vm, m, "abi_version", api->new_function(vm, f_abi_version, NULL));
    api->module_set(vm, m, "ABI_VERSION", api->new_int(vm, PYL_ABI_VERSION));
    api->module_set(vm, m, "connect", api->new_function(vm, redis_f_connect, NULL));
    api->module_set(vm, m, "async_connect", api->new_function(vm, redis_f_async_connect, NULL));
    api->module_set(vm, m, "is_error_reply", api->new_function(vm, f_is_error_reply, NULL));
    api->module_set(vm, m, "error_message", api->new_function(vm, f_error_message, NULL));
    api->module_set(vm, m, "is_bignum", api->new_function(vm, f_is_bignum, NULL));
    api->module_set(vm, m, "bignum_value", api->new_function(vm, f_bignum_value, NULL));
    if (api->pending(vm))
        throw ExtFail{};
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF; // pending 已由 EXT_FAIL / raise_value 登记
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: C++ exception escaped plugin entry");
}

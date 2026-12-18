// redis_core.cpp — _redis.pil 原生核（ABI v9）
// ============================================================================
// Redis 脚本库（stdlib/redis/）的二进制底座：同步/非阻塞连接、hiredis
// RESP2/RESP3 协议解析、原生回复 → VM 值转换。脚本层永远看不到 hiredis 的
// redisReply*/redisContext*。
//
// 协议/传输底座：third_party/hiredis（1.5.1，MANIFEST.sha256 锁定）。
// 编译：g++ -shared -fPIC -std=c++20 -fexceptions -fno-rtti -Isrc -Ithird_party/hiredis
//       src/ext/redis/*.cpp（hiredis .c 由 gcc 编成对象后链接）-lws2_32
//       -o build/Lib/_redis.pil
// ============================================================================
#include "host/pylua_ext.h"

#include <new>
#include <stdlib.h>
#include <string.h>

// 插件内部失败统一走 C++ 异常：raise/raise_value 仍只登记 pending，模块入口单一
// catch 返回 PYL_UNDEF，公共 C ABI 的“非抛出”契约不变。
struct ExtFail {};
#define EXT_FAIL(api, vm, ...)                                                                                         \
    do {                                                                                                               \
        (api)->raise((vm), __VA_ARGS__);                                                                               \
        throw ExtFail{};                                                                                               \
    } while (0)

namespace {

// f_abi_version() -> int：本插件编译时的 ABI 版本（测试/诊断用）
pyl_value f_abi_version(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_int(vm, PYL_ABI_VERSION);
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
    api->module_set(vm, m, "abi_version", api->new_function(vm, f_abi_version, NULL));
    api->module_set(vm, m, "ABI_VERSION", api->new_int(vm, PYL_ABI_VERSION));
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF; // pending 已由 EXT_FAIL / raise_value 登记
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_redis: out of memory");
} catch (...) {
    return api->raise(vm, "_redis: C++ exception escaped plugin entry");
}

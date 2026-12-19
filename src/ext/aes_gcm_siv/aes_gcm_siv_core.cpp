// aes_gcm_siv_core.cpp — _aes_gcm_siv.pil 原生核（v4 C ABI）
// ============================================================================
// LINE aes-gcm-siv 1.6.0（RFC 8452）的 PyOnLua 胶水层。算法实现在
// third_party/aes-gcm-siv/（MANIFEST.sha256 锁定，唯一本地修改见其 README：
// 移除进程级 CPU 特性缓存；USE_ROM_TABLES 编译开关消除可写 AES 表）。
//
// 本文件只做三件事：
//   1. new(key) → T_PLUGIN 对象（持有 aes_gcmsiv_ctx；key 已在入口设置）；
//   2. encrypt(nonce, data, aad) → bytes（ciphertext || tag）；
//   3. decrypt(nonce, ct, aad) → bytes；认证失败返回 None（前端抛 InvalidTag）。
//
// 无进程共享可变状态：模块级仅 static const hooks；可变数据都在每个插件对象
// （归属单个 VM）里。加密/解密按上游契约对已 set_key 的 ctx 可并发。
//
// 编译（build.sh 同口径）：
//   g++ -shared -fPIC -std=c++20 -fexceptions -fno-rtti -Isrc -Ithird_party/aes-gcm-siv/include \
//       -Ithird_party/aes-gcm-siv/src -DUSE_ROM_TABLES ... \
//       src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp third_party/aes-gcm-siv/src/*.c \
//       -o build/Lib/_aes_gcm_siv.pil
// ============================================================================
#include "aes_gcmsiv.h"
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

typedef struct {
    struct aes_gcmsiv_ctx ctx;
    size_t key_size;
} AesSivObj;

// 取 bytes/bytearray 实参；类型不符直接抛（RuntimeError；前端已先做 TypeError）。
static void get_bytes(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *what, const void **p, size_t *n) {
    if (api->type(vm, v) != PYL_T_BYTES) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: %s must be bytes", what);
    }
    *p = api->bytes_data(vm, v, n);
    if (!*p && *n != 0) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: %s is not a contiguous buffer", what);
    }
}

// new_bytes 在 OOM 时长跳到 pcall_native 落点；据此保证临时缓冲必被释放。
typedef struct {
    const pyl_ApiV1 *api;
    const void *p;
    size_t n;
    pyl_value out;
} BytesRet;

static int ret_bytes(pyl_vm *vm, void *ud) {
    BytesRet *r = (BytesRet *)ud;
    r->out = r->api->new_bytes(vm, r->p, r->n);
    return 0;
}

// 敏感缓冲清零（volatile 防优化消除；M22）
static void secure_zero(void *p, size_t n) {
    volatile unsigned char *vp = (volatile unsigned char *)p;
    while (n--)
        *vp++ = 0;
}

// 把 malloc 缓冲交给脚本（拷贝语义）；成功后释放缓冲，OOM 也先释放再重抛。
static pyl_value take_bytes(const pyl_ApiV1 *api, pyl_vm *vm, void *buf, size_t n) {
    BytesRet r;
    pyl_value err = PYL_NONE;
    r.api = api;
    r.p = buf;
    r.n = n;
    r.out = PYL_NONE;
    if (api->pcall_native(vm, ret_bytes, &r, &err) != 0) {
        secure_zero(buf, n);
        free(buf);
        buf = nullptr;
        api->raise_value(vm, err); // v9：只登记 pending
        throw ExtFail{};
    }
    secure_zero(buf, n);
    free(buf);
    return r.out;
}

[[noreturn]] static void fail_status(const pyl_ApiV1 *api, pyl_vm *vm, aes_gcmsiv_status_t st) {
    api->raise(vm, "_aes_gcm_siv: %s", aes_gcmsiv_get_status_code_msg(st));
    throw ExtFail{};
}

static pyl_value f_encrypt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    AesSivObj *o = (AesSivObj *)user;
    const void *nonce_p = NULL, *data_p = NULL, *aad_p = NULL;
    size_t nonce_n = 0, data_n = 0, aad_n = 0, out_sz = 0, written = 0;
    unsigned char nonce[AES_GCMSIV_NONCE_SIZE];
    alignas(16) unsigned char small[4096];
    unsigned char *out = NULL;
    int heap;
    aes_gcmsiv_status_t st;

    get_bytes(api, vm, api->arg(vm, 0), "nonce", &nonce_p, &nonce_n);
    if (nonce_n != AES_GCMSIV_NONCE_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: nonce must be %d bytes", AES_GCMSIV_NONCE_SIZE);
    }
    memcpy(nonce, nonce_p, AES_GCMSIV_NONCE_SIZE);

    get_bytes(api, vm, api->arg(vm, 1), "data", &data_p, &data_n);
    if ((uint64_t)data_n > AES_GCMSIV_MAX_PLAINTEXT_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: plaintext too large");
    }
    if (data_n == 0)
        data_p = NULL;

    if (nargs > 2) {
        get_bytes(api, vm, api->arg(vm, 2), "aad", &aad_p, &aad_n);
        if ((uint64_t)aad_n > AES_GCMSIV_MAX_AAD_SIZE) {
            EXT_FAIL(api, vm, "_aes_gcm_siv: aad too large");
        }
    }
    if (aad_n == 0)
        aad_p = NULL;

    out_sz = data_n + AES_GCMSIV_TAG_SIZE;
    // 小包走栈缓冲：免堆分配与"拷贝后释放"的受保护落点（大包仍堆分配 + 保护）
    if (out_sz <= sizeof small) {
        out = small;
        heap = 0;
    } else {
        out = (unsigned char *)malloc(out_sz ? out_sz : 1);
        if (!out) {
            EXT_FAIL(api, vm, "_aes_gcm_siv: out of memory");
        }
        heap = 1;
    }

    st = aes_gcmsiv_encrypt_with_tag(&o->ctx, nonce, AES_GCMSIV_NONCE_SIZE, (const uint8_t *)data_p, data_n,
                                     (const uint8_t *)aad_p, aad_n, out, out_sz, &written);
    if (st != AES_GCMSIV_SUCCESS) {
        if (heap) {
            free(out);
            out = nullptr;
        }
        fail_status(api, vm, st); // 抛出 ExtFail
    }
    if (written != out_sz) { // 仅防御：尺寸契约固定为 plain_sz + 16
        if (heap) {
            free(out);
            out = nullptr;
        }
        EXT_FAIL(api, vm, "_aes_gcm_siv: unexpected output size");
    }
    if (!heap)
        return api->new_bytes(vm, small, written);
    return take_bytes(api, vm, out, written);
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_aes_gcm_siv: out of memory");
}

static pyl_value f_decrypt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    AesSivObj *o = (AesSivObj *)user;
    const void *nonce_p = NULL, *ct_p = NULL, *aad_p = NULL;
    size_t nonce_n = 0, ct_n = 0, aad_n = 0, plain_n = 0, written = 0;
    unsigned char nonce[AES_GCMSIV_NONCE_SIZE];
    alignas(16) unsigned char small[4096];
    unsigned char *plain = NULL;
    int heap;
    aes_gcmsiv_status_t st;

    get_bytes(api, vm, api->arg(vm, 0), "nonce", &nonce_p, &nonce_n);
    if (nonce_n != AES_GCMSIV_NONCE_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: nonce must be %d bytes", AES_GCMSIV_NONCE_SIZE);
    }
    memcpy(nonce, nonce_p, AES_GCMSIV_NONCE_SIZE);

    get_bytes(api, vm, api->arg(vm, 1), "ciphertext", &ct_p, &ct_n);
    if (ct_n < AES_GCMSIV_TAG_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: ciphertext shorter than tag");
    }
    plain_n = ct_n - AES_GCMSIV_TAG_SIZE;

    if (nargs > 2) {
        get_bytes(api, vm, api->arg(vm, 2), "aad", &aad_p, &aad_n);
        if ((uint64_t)aad_n > AES_GCMSIV_MAX_AAD_SIZE) {
            EXT_FAIL(api, vm, "_aes_gcm_siv: aad too large");
        }
    }
    if (aad_n == 0)
        aad_p = NULL;

    if (plain_n <= sizeof small) {
        plain = small;
        heap = 0;
    } else {
        plain = (unsigned char *)malloc(plain_n ? plain_n : 1);
        if (!plain) {
            EXT_FAIL(api, vm, "_aes_gcm_siv: out of memory");
        }
        heap = 1;
    }

    st = aes_gcmsiv_decrypt_and_check(&o->ctx, nonce, AES_GCMSIV_NONCE_SIZE, (const uint8_t *)ct_p, ct_n,
                                      (const uint8_t *)aad_p, aad_n, plain, plain_n, &written);
    if (st == AES_GCMSIV_INVALID_TAG) {
        secure_zero(plain, plain_n);
        if (heap)
            free(plain);
        return PYL_NONE; // 前端转成 InvalidTag
    }
    if (st != AES_GCMSIV_SUCCESS) {
        secure_zero(plain, plain_n);
        if (heap) {
            free(plain);
            plain = nullptr;
        }
        fail_status(api, vm, st); // 抛出 ExtFail
    }
    if (written != plain_n) { // 仅防御
        secure_zero(plain, plain_n);
        if (heap) {
            free(plain);
            plain = nullptr;
        }
        EXT_FAIL(api, vm, "_aes_gcm_siv: unexpected output size");
    }
    if (!heap) {
        pyl_value res = api->new_bytes(vm, small, written);
        secure_zero(small, sizeof small);
        return res;
    }
    return take_bytes(api, vm, plain, written);
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_aes_gcm_siv: out of memory");
}

static pyl_value h_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    AesSivObj *o = (AesSivObj *)self;
    if (strcmp(name, "encrypt") == 0)
        return api->new_function(vm, f_encrypt, self);
    if (strcmp(name, "decrypt") == 0)
        return api->new_function(vm, f_decrypt, self);
    if (strcmp(name, "key_size") == 0)
        return api->new_int(vm, (int64_t)o->key_size);
    *err = 1;
    return PYL_NONE;
}

static void h_free(void *self) {
    AesSivObj *o = (AesSivObj *)self;
    aes_gcmsiv_free(&o->ctx);
    free(o);
}

/* setattr = NULL：只读类型（宿主写即 AttributeError） */
static const pyl_obj_hooks HOOKS = {sizeof(pyl_obj_hooks), "aes_gcm_siv", h_getattr, NULL, h_free};

// new_object 受保护：建盒本身走 gc_alloc / 类型懒建，OOM 会抛异常；失败先释放
// 刚建的 ctx/对象再重抛（宿主在失败窗口清空 hooks/self，GC 不会再替我们释放）。
typedef struct {
    const pyl_ApiV1 *api;
    const pyl_obj_hooks *hooks;
    void *self;
    pyl_value box;
} NewObjReq;
static int new_obj_cb(pyl_vm *vm, void *ud) {
    NewObjReq *r = (NewObjReq *)ud;
    r->box = r->api->new_object(vm, r->hooks, r->self);
    return 0;
}
static pyl_value new_object_protected(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks *hooks, void *self,
                                      void (*on_fail)(void *)) {
    NewObjReq r = {api, hooks, self, PYL_NONE};
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, new_obj_cb, &r, &e)) {
        if (on_fail)
            on_fail(self);
        api->raise_value(vm, e);
        throw ExtFail{}; // pending 已登记；入口统一返回 PYL_UNDEF
    }
    return r.box;
}

static pyl_value f_new(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    const void *key = NULL;
    size_t key_n = 0;
    AesSivObj *o;
    aes_gcmsiv_status_t st;

    get_bytes(api, vm, api->arg(vm, 0), "key", &key, &key_n);
    if (key_n != 16 && key_n != 32) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: key must be 16 or 32 bytes");
    }

    o = (AesSivObj *)malloc(sizeof(AesSivObj));
    if (!o) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: out of memory");
    }
    aes_gcmsiv_init(&o->ctx);
    o->key_size = key_n;
    st = aes_gcmsiv_set_key(&o->ctx, (const uint8_t *)key, key_n);
    if (st != AES_GCMSIV_SUCCESS) {
        aes_gcmsiv_free(&o->ctx);
        free(o);
        o = nullptr;
        fail_status(api, vm, st); // 抛出 ExtFail
    }
    return new_object_protected(api, vm, &HOOKS, o, h_free);
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_aes_gcm_siv: out of memory");
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__aes_gcm_siv(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                             void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value m = api->new_module(vm, "_aes_gcm_siv");
    api->module_set(vm, m, "new", api->new_function(vm, f_new, NULL));
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF; // pending 已由 EXT_FAIL / raise_value 登记
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_aes_gcm_siv: out of memory");
} catch (...) {
    return api->raise(vm, "_aes_gcm_siv: C++ exception escaped plugin entry");
}

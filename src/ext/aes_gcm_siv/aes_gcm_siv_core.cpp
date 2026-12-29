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
// 资源纪律（编码规范 §1）：对象由 unique_ptr 持有至建盒成功移交宿主（h_free 即 delete，
// ctx 的 init/free 归构造/析构）；加解密输出缓冲由 OutBuf 唯一持有——正常返回、EXT_FAIL
// 展开与 api 失败都经析构清零并释放，不再逐条出口手写 free。
//
// 编译（build.sh 同口径）：
//   g++ -shared -fPIC -std=c++20 -fexceptions -fno-rtti -Isrc -Ithird_party/aes-gcm-siv/include
//       -Ithird_party/aes-gcm-siv/src -DUSE_ROM_TABLES ... src/ext/aes_gcm_siv/aes_gcm_siv_core.cpp
//       third_party/aes-gcm-siv/src/*.c -o build/Lib/_aes_gcm_siv.pil
// ============================================================================
#include "aes_gcmsiv.h"
#include "host/pylua_ext.hpp"

#include <new>
#include <stdlib.h>
#include <string.h>

using pylua::MallocPtr;

// 插件内部失败统一走 C++ 异常：raise/raise_value 仍只登记 pending，模块入口单一
// catch 返回 PYL_UNDEF，公共 C ABI 的“非抛出”契约不变。
struct ExtFail {};
#define EXT_FAIL(api, vm, ...)                                                                                         \
    do {                                                                                                               \
        (api)->raise((vm), __VA_ARGS__);                                                                               \
        throw ExtFail{};                                                                                               \
    } while (0)

// 插件对象：已 set_key 的 aes_gcmsiv_ctx。ctx 由构造 init、析构 free（上游契约：init 之后
// 任意时刻可 free，set_key 失败同样成立）。
struct AesSivObj {
    struct aes_gcmsiv_ctx ctx;
    size_t key_size = 0;
    AesSivObj() { aes_gcmsiv_init(&ctx); }
    ~AesSivObj() { aes_gcmsiv_free(&ctx); }
    AesSivObj(const AesSivObj &) = delete;
    AesSivObj &operator=(const AesSivObj &) = delete;
};

// bytes/bytearray 实参的借用视图（有效至下次 api 调用）。
struct BytesView {
    const void *p = nullptr;
    size_t n = 0;
};

// 取 bytes/bytearray 实参；类型不符直接抛（RuntimeError；前端已先做 TypeError）。
static BytesView get_bytes(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *what) {
    if (api->type(vm, v) != PYL_T_BYTES) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: %s must be bytes", what);
    }
    BytesView b;
    b.p = api->bytes_data(vm, v, &b.n);
    if (!b.p && b.n != 0) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: %s is not a contiguous buffer", what);
    }
    return b;
}

// 敏感缓冲清零（volatile 防优化消除；M22）
static void secure_zero(void *p, size_t n) {
    volatile unsigned char *vp = (volatile unsigned char *)p;
    while (n--)
        *vp++ = 0;
}

// 加解密输出缓冲属主：小包走内联栈缓冲（免堆分配），超出才堆分配（MallocPtr 唯一持有）。
// 析构先清零再释放堆块——正常返回、EXT_FAIL 展开与 api 失败都经同一路径收口。
class OutBuf {
public:
    explicit OutBuf(size_t n) : n_(n), heap_(n > sizeof small_) {
        if (heap_)
            heap_buf_.reset(static_cast<unsigned char *>(malloc(n_ ? n_ : 1)));
    }
    ~OutBuf() {
        if (unsigned char *p = get())
            secure_zero(p, n_);
    } // 先于 heap_buf_ 析构（成员后析构）
    OutBuf(const OutBuf &) = delete;
    OutBuf &operator=(const OutBuf &) = delete;
    bool ok() const { return !heap_ || heap_buf_.get() != nullptr; }
    unsigned char *get() { return heap_ ? heap_buf_.get() : small_; }
    size_t size() const { return n_; }

private:
    size_t n_;
    bool heap_;
    MallocPtr<unsigned char> heap_buf_;
    alignas(16) unsigned char small_[4096];
};

[[noreturn]] static void fail_status(const pyl_ApiV1 *api, pyl_vm *vm, aes_gcmsiv_status_t st) {
    api->raise(vm, "_aes_gcm_siv: %s", aes_gcmsiv_get_status_code_msg(st));
    throw ExtFail{};
}

static pyl_value f_encrypt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    AesSivObj &o = *static_cast<AesSivObj *>(user);
    unsigned char nonce[AES_GCMSIV_NONCE_SIZE];

    BytesView nb = get_bytes(api, vm, api->arg(vm, 0), "nonce");
    if (nb.n != AES_GCMSIV_NONCE_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: nonce must be %d bytes", AES_GCMSIV_NONCE_SIZE);
    }
    memcpy(nonce, nb.p, AES_GCMSIV_NONCE_SIZE);

    BytesView data = get_bytes(api, vm, api->arg(vm, 1), "data");
    if ((uint64_t)data.n > AES_GCMSIV_MAX_PLAINTEXT_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: plaintext too large");
    }

    BytesView aad;
    if (nargs > 2) {
        aad = get_bytes(api, vm, api->arg(vm, 2), "aad");
        if ((uint64_t)aad.n > AES_GCMSIV_MAX_AAD_SIZE) {
            EXT_FAIL(api, vm, "_aes_gcm_siv: aad too large");
        }
    }

    OutBuf out(data.n + AES_GCMSIV_TAG_SIZE);
    if (!out.ok()) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: out of memory");
    }
    size_t written = 0;
    aes_gcmsiv_status_t st = aes_gcmsiv_encrypt_with_tag(
        &o.ctx, nonce, AES_GCMSIV_NONCE_SIZE, (const uint8_t *)(data.n ? data.p : nullptr), data.n,
        (const uint8_t *)(aad.n ? aad.p : nullptr), aad.n, out.get(), out.size(), &written);
    if (st != AES_GCMSIV_SUCCESS) {
        fail_status(api, vm, st); // 抛出 ExtFail；out 析构清零并释放
    }
    if (written != out.size()) { // 仅防御：尺寸契约固定为 plain_sz + 16
        EXT_FAIL(api, vm, "_aes_gcm_siv: unexpected output size");
    }
    pyl_value res = api->new_bytes(vm, out.get(), written); // 宿主拷贝；v9 槽不抛
    if (api->pending(vm))
        throw ExtFail{}; // OOM 已登记；out 析构清零并释放
    return res;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_aes_gcm_siv: out of memory");
} catch (...) {
    return api->raise(vm, "_aes_gcm_siv: unexpected C++ exception");
}

static pyl_value f_decrypt(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    AesSivObj &o = *static_cast<AesSivObj *>(user);
    unsigned char nonce[AES_GCMSIV_NONCE_SIZE];

    BytesView nb = get_bytes(api, vm, api->arg(vm, 0), "nonce");
    if (nb.n != AES_GCMSIV_NONCE_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: nonce must be %d bytes", AES_GCMSIV_NONCE_SIZE);
    }
    memcpy(nonce, nb.p, AES_GCMSIV_NONCE_SIZE);

    BytesView ct = get_bytes(api, vm, api->arg(vm, 1), "ciphertext");
    if (ct.n < AES_GCMSIV_TAG_SIZE) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: ciphertext shorter than tag");
    }
    const size_t plain_n = ct.n - AES_GCMSIV_TAG_SIZE;

    BytesView aad;
    if (nargs > 2) {
        aad = get_bytes(api, vm, api->arg(vm, 2), "aad");
        if ((uint64_t)aad.n > AES_GCMSIV_MAX_AAD_SIZE) {
            EXT_FAIL(api, vm, "_aes_gcm_siv: aad too large");
        }
    }

    OutBuf plain(plain_n);
    if (!plain.ok()) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: out of memory");
    }
    size_t written = 0;
    aes_gcmsiv_status_t st = aes_gcmsiv_decrypt_and_check(
        &o.ctx, nonce, AES_GCMSIV_NONCE_SIZE, (const uint8_t *)(ct.n ? ct.p : nullptr), ct.n,
        (const uint8_t *)(aad.n ? aad.p : nullptr), aad.n, plain.get(), plain_n, &written);
    if (st == AES_GCMSIV_INVALID_TAG) {
        return PYL_NONE; // 前端转成 InvalidTag；plain 析构清零并释放
    }
    if (st != AES_GCMSIV_SUCCESS) {
        fail_status(api, vm, st); // 抛出 ExtFail；plain 析构清零并释放
    }
    if (written != plain_n) { // 仅防御
        EXT_FAIL(api, vm, "_aes_gcm_siv: unexpected output size");
    }
    pyl_value res = api->new_bytes(vm, plain.get(), written); // 宿主拷贝；v9 槽不抛
    if (api->pending(vm))
        throw ExtFail{}; // OOM 已登记；plain 析构清零并释放
    return res;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_aes_gcm_siv: out of memory");
} catch (...) {
    return api->raise(vm, "_aes_gcm_siv: unexpected C++ exception");
}

static pyl_value h_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    AesSivObj &o = *static_cast<AesSivObj *>(self);
    if (strcmp(name, "encrypt") == 0)
        return api->new_function(vm, f_encrypt, self);
    if (strcmp(name, "decrypt") == 0)
        return api->new_function(vm, f_decrypt, self);
    if (strcmp(name, "key_size") == 0)
        return api->new_int(vm, (int64_t)o.key_size);
    *err = 1;
    return PYL_NONE;
}

// GC 回收钩子：对象由 unique_ptr 建出、建盒成功即移交宿主，这里即属主析构（~AesSivObj
// 释放 ctx）。
static void h_free(void *self) { delete static_cast<AesSivObj *>(self); }

/* setattr = NULL：只读类型（宿主写即 AttributeError） */
static const pyl_obj_hooks HOOKS = {sizeof(pyl_obj_hooks), "aes_gcm_siv", h_getattr, NULL, h_free};

static pyl_value f_new(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;

    BytesView key = get_bytes(api, vm, api->arg(vm, 0), "key");
    if (key.n != 16 && key.n != 32) {
        EXT_FAIL(api, vm, "_aes_gcm_siv: key must be 16 or 32 bytes");
    }

    std::unique_ptr<AesSivObj> o(new AesSivObj()); // OOM 抛 bad_alloc：入口 catch 转 out of memory
    o->key_size = key.n;
    aes_gcmsiv_status_t st = aes_gcmsiv_set_key(&o->ctx, (const uint8_t *)key.p, key.n);
    if (st != AES_GCMSIV_SUCCESS) {
        fail_status(api, vm, st); // 抛出 ExtFail；o 析构释放 ctx 与对象
    }
    pyl_value box;
    if (pylua::new_object_protected(api, vm, &HOOKS, o, &box))
        throw ExtFail{}; // pending 已登记；o 由属主析构回收
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_aes_gcm_siv: out of memory");
} catch (...) {
    return api->raise(vm, "_aes_gcm_siv: unexpected C++ exception");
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

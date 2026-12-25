// hashlib_core.cpp — _hashlib.pil 原生核（v2 C ABI）
// ============================================================================
// 2026-12-03 hashlib 迁移轮：加密哈希底座（MD5/SHA1/SHA224/SHA256/SHA384/
// SHA512）。算法实现在 third_party/hashlib/（MANIFEST.sha256 锁定）；本文件仅做
// T_PLUGIN 胶水：new(name) 返回带 update/digest/hexdigest/copy 的对象。
// 语言层 stdlib/hashlib.pyl 提供 new/md5/sha*/pbkdf2_hmac/file_digest 形状。
// 编译：g++ -shared -fPIC -std=c++20 -fexceptions -fno-rtti -Isrc -Ithird_party/hashlib \
//       src/ext/hashlib/hashlib_core.cpp（vendored .c 由 gcc 编成对象后链接）
//       -o build/Lib/_hashlib.pil
// ============================================================================
// 资源纪律（编码规范 §1）：HashObj 由 unique_ptr 持有至建盒成功移交宿主（h_free 即 delete）；
// 摘要输出缓冲由 MallocPtr 唯一持有、SecureBuf 负责清零——不再手工配对 free。
// ============================================================================
#include "host/pylua_ext.hpp"
// 算法底座按 C 编译（third_party/hashlib/*.c）：其头未带 C++ 链接守卫，这里显式 extern "C"。
extern "C" {
#include "hashlib_impl.h"
}
#include <new>
#include <stdio.h>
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

enum { ALG_MD5 = 0, ALG_SHA1, ALG_SHA224, ALG_SHA256, ALG_SHA384, ALG_SHA512 };

typedef struct {
    int alg;
    union {
        md5_ctx md5;
        sha1_ctx sha1;
        sha256_ctx sha256;
        sha512_ctx sha512;
    } u;
} HashObj;

static const char *const ALG_NAMES[] = {"md5", "sha1", "sha224", "sha256", "sha384", "sha512"};
static const int ALG_DIGEST_SIZE[] = {16, 20, 28, 32, 48, 64};
static const int ALG_BLOCK_SIZE[] = {64, 64, 64, 64, 128, 128};

static int alg_from_name(const char *s) {
    // CPython/OpenSSL 口径：大小写不敏感，并忽略 SHA-256/SHA_256 类分隔符
    char norm[16];
    size_t j = 0;
    for (size_t i = 0; s[i] && j + 1 < sizeof(norm); i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '-' || c == '_')
            continue;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c - 'A' + 'a');
        norm[j++] = (char)c;
    }
    norm[j] = '\0';
    int i;
    for (i = 0; i < 6; i++)
        if (strcmp(norm, ALG_NAMES[i]) == 0)
            return i;
    return -1;
}

static void hash_init(HashObj &h, int alg) {
    h.alg = alg;
    switch (alg) {
    case ALG_MD5:
        md5_init(&h.u.md5);
        break;
    case ALG_SHA1:
        sha1_init(&h.u.sha1);
        break;
    case ALG_SHA224:
        sha224_init(&h.u.sha256);
        break;
    case ALG_SHA256:
        sha256_init(&h.u.sha256);
        break;
    case ALG_SHA384:
        sha384_init(&h.u.sha512);
        break;
    default:
        sha512_init(&h.u.sha512);
        break;
    }
}

static void hash_update(HashObj &h, const void *data, size_t len) {
    switch (h.alg) {
    case ALG_MD5:
        md5_update(&h.u.md5, data, len);
        break;
    case ALG_SHA1:
        sha1_update(&h.u.sha1, data, len);
        break;
    case ALG_SHA224:
    case ALG_SHA256:
        sha256_update(&h.u.sha256, data, len);
        break;
    case ALG_SHA384:
    case ALG_SHA512:
        sha512_update(&h.u.sha512, data, len);
        break;
    }
}

static size_t hash_final(HashObj &h, unsigned char *out) {
    switch (h.alg) {
    case ALG_MD5:
        md5_final(&h.u.md5, out);
        break;
    case ALG_SHA1:
        sha1_final(&h.u.sha1, out);
        break;
    case ALG_SHA224:
        sha224_final(&h.u.sha256, out);
        break;
    case ALG_SHA256:
        sha256_final(&h.u.sha256, out);
        break;
    case ALG_SHA384:
        sha384_final(&h.u.sha512, out);
        break;
    default:
        sha512_final(&h.u.sha512, out);
        break;
    }
    return (size_t)ALG_DIGEST_SIZE[h.alg];
}

static pyl_value f_update(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    HashObj &h = *static_cast<HashObj *>(user);
    size_t n = 0;
    const void *p;
    // 参数个数/类型必须显式校验：缺参或 str/int 会被 bytes_data 报成 (NULL,0)，
    // 静默无操作产出错误摘要（且 memcpy(dst,NULL,0) 是 UB）。
    if (nargs < 1) {
        EXT_FAIL(api, vm, "update() takes exactly one argument");
    }
    if (api->type(vm, api->arg(vm, 0)) != PYL_T_BYTES) {
        EXT_FAIL(api, vm, "update() argument must be bytes-like");
    }
    p = api->bytes_data(vm, api->arg(vm, 0), &n);
    if (!p && n) {
        EXT_FAIL(api, vm, "update(): buffer unavailable");
    }
    if (n)
        hash_update(h, p, n); // 空更新不触碰缓冲
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value f_digest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    HashObj tmp = *static_cast<HashObj *>(user);
    unsigned char out[64];
    size_t n = hash_final(tmp, out);
    return api->new_bytes(vm, out, n);
}

static pyl_value f_hexdigest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    static const char *hex = "0123456789abcdef";
    HashObj tmp = *static_cast<HashObj *>(user);
    unsigned char out[64];
    char text[129];
    size_t n = hash_final(tmp, out);
    size_t i;
    for (i = 0; i < n; i++) {
        text[i * 2] = hex[out[i] >> 4];
        text[i * 2 + 1] = hex[out[i] & 15];
    }
    text[n * 2] = '\0';
    return api->new_str(vm, text, n * 2);
}

static const pyl_obj_hooks *hooks_for(int alg);
static void h_free(void *self);

static pyl_value f_copy(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    std::unique_ptr<HashObj> dst(new HashObj(*static_cast<HashObj *>(user))); // OOM 抛 bad_alloc
    pyl_value box;
    if (pylua::new_object_protected(api, vm, hooks_for(dst->alg), dst, &box))
        throw ExtFail{}; // pending 已登记；dst 由属主析构回收
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value h_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    HashObj &h = *static_cast<HashObj *>(self);
    if (strcmp(name, "update") == 0)
        return api->new_function(vm, f_update, self);
    if (strcmp(name, "digest") == 0)
        return api->new_function(vm, f_digest, self);
    if (strcmp(name, "hexdigest") == 0)
        return api->new_function(vm, f_hexdigest, self);
    if (strcmp(name, "copy") == 0)
        return api->new_function(vm, f_copy, self);
    if (strcmp(name, "name") == 0)
        return api->new_str(vm, ALG_NAMES[h.alg], strlen(ALG_NAMES[h.alg]));
    if (strcmp(name, "digest_size") == 0)
        return api->new_int(vm, ALG_DIGEST_SIZE[h.alg]);
    if (strcmp(name, "block_size") == 0)
        return api->new_int(vm, ALG_BLOCK_SIZE[h.alg]);
    *err = 1;
    return PYL_NONE;
}

// GC 回收钩子：对象由 unique_ptr 建出、建盒成功即移交宿主，这里即属主析构。
static void h_free(void *self) { delete static_cast<HashObj *>(self); }

/* setattr = NULL：只读类型（宿主写即 AttributeError） */
static const pyl_obj_hooks HOOKS[6] = {{sizeof(pyl_obj_hooks), "md5", h_getattr, NULL, h_free},
                                       {sizeof(pyl_obj_hooks), "sha1", h_getattr, NULL, h_free},
                                       {sizeof(pyl_obj_hooks), "sha224", h_getattr, NULL, h_free},
                                       {sizeof(pyl_obj_hooks), "sha256", h_getattr, NULL, h_free},
                                       {sizeof(pyl_obj_hooks), "sha384", h_getattr, NULL, h_free},
                                       {sizeof(pyl_obj_hooks), "sha512", h_getattr, NULL, h_free}};

static const pyl_obj_hooks *hooks_for(int alg) { return &HOOKS[alg]; }

// ---- HMAC 对象（2026-12-25 性能轮）：ipad/opad 基态在 native 构造，脚本层免逐字节循环 ----
struct HmacObj {
    int alg;
    HashObj inner;
    HashObj outer;
};

static pyl_value hm_update(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    HmacObj &h = *static_cast<HmacObj *>(user);
    size_t n = 0;
    if (nargs < 1)
        EXT_FAIL(api, vm, "update() takes exactly one argument");
    if (api->type(vm, api->arg(vm, 0)) != PYL_T_BYTES)
        EXT_FAIL(api, vm, "update() argument must be bytes-like");
    const void *p = api->bytes_data(vm, api->arg(vm, 0), &n);
    if (!p && n)
        EXT_FAIL(api, vm, "update(): buffer unavailable");
    if (n)
        hash_update(h.inner, p, n);
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value hm_digest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    HmacObj tmp = *static_cast<HmacObj *>(user);
    unsigned char idig[64], out[64];
    size_t hn = hash_final(tmp.inner, idig);
    hash_update(tmp.outer, idig, hn);
    size_t n = hash_final(tmp.outer, out);
    return api->new_bytes(vm, out, n);
}

static pyl_value hm_hexdigest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    static const char *hex = "0123456789abcdef";
    HmacObj tmp = *static_cast<HmacObj *>(user);
    unsigned char idig[64], out[64];
    char text[129];
    size_t hn = hash_final(tmp.inner, idig);
    hash_update(tmp.outer, idig, hn);
    size_t n = hash_final(tmp.outer, out);
    size_t i;
    for (i = 0; i < n; i++) {
        text[i * 2] = hex[out[i] >> 4];
        text[i * 2 + 1] = hex[out[i] & 15];
    }
    text[n * 2] = '\0';
    return api->new_str(vm, text, n * 2);
}

static void hm_free(void *self) { delete static_cast<HmacObj *>(self); }

static pyl_value hm_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err);
static pyl_value hm_copy(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user);

static const pyl_obj_hooks HOOKS_HMAC = {sizeof(pyl_obj_hooks), "hmac.HMAC", hm_getattr, NULL, hm_free};

static pyl_value hm_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    HmacObj &h = *static_cast<HmacObj *>(self);
    if (strcmp(name, "update") == 0)
        return api->new_function(vm, hm_update, self);
    if (strcmp(name, "digest") == 0)
        return api->new_function(vm, hm_digest, self);
    if (strcmp(name, "hexdigest") == 0)
        return api->new_function(vm, hm_hexdigest, self);
    if (strcmp(name, "copy") == 0)
        return api->new_function(vm, hm_copy, self);
    if (strcmp(name, "name") == 0) {
        char nm[32];
        snprintf(nm, sizeof nm, "hmac-%s", ALG_NAMES[h.alg]);
        return api->new_str(vm, nm, strlen(nm));
    }
    if (strcmp(name, "digest_size") == 0)
        return api->new_int(vm, ALG_DIGEST_SIZE[h.alg]);
    if (strcmp(name, "block_size") == 0)
        return api->new_int(vm, ALG_BLOCK_SIZE[h.alg]);
    *err = 1;
    return PYL_NONE;
}

static pyl_value hm_copy(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    std::unique_ptr<HmacObj> dst(new HmacObj(*static_cast<HmacObj *>(user)));
    pyl_value box;
    if (pylua::new_object_protected(api, vm, &HOOKS_HMAC, dst, &box))
        throw ExtFail{};
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value f_hmac_new(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    (void)user;
    size_t nlen = 0, klen = 0, mlen = 0;
    const char *namep;
    const void *keyp = NULL, *msgp = NULL;
    char name[16];
    int alg;
    if (nargs < 2)
        EXT_FAIL(api, vm, "_hashlib.hmac_new expects 2 or 3 arguments");
    namep = api->str_data(vm, api->arg(vm, 0), &nlen);
    if (!namep || nlen >= sizeof(name) || (nlen > 0 && memchr(namep, '\0', nlen) != NULL))
        EXT_FAIL(api, vm, "_hashlib: unsupported hash type");
    memcpy(name, namep, nlen);
    name[nlen] = '\0';
    alg = alg_from_name(name);
    if (alg < 0)
        EXT_FAIL(api, vm, "_hashlib: unsupported hash type '%s'", name);
    if (api->type(vm, api->arg(vm, 1)) != PYL_T_BYTES)
        EXT_FAIL(api, vm, "hmac key must be bytes");
    keyp = api->bytes_data(vm, api->arg(vm, 1), &klen);
    if (!keyp && klen)
        EXT_FAIL(api, vm, "_hashlib: buffer unavailable");
    if (nargs >= 3 && api->arg(vm, 2) != PYL_NONE) {
        if (api->type(vm, api->arg(vm, 2)) != PYL_T_BYTES)
            EXT_FAIL(api, vm, "hmac msg must be bytes");
        msgp = api->bytes_data(vm, api->arg(vm, 2), &mlen);
        if (!msgp && mlen)
            EXT_FAIL(api, vm, "_hashlib: buffer unavailable");
    }
    std::unique_ptr<HmacObj> h(new HmacObj());
    unsigned char kbuf[128], ipad[128], opad[128];
    int blk = ALG_BLOCK_SIZE[alg];
    int hlen = ALG_DIGEST_SIZE[alg];
    h->alg = alg;
    if (klen > (size_t)blk) {
        HashObj kh;
        hash_init(kh, alg);
        hash_update(kh, keyp, klen);
        hash_final(kh, kbuf);
        if (hlen < blk)
            memset(kbuf + hlen, 0, (size_t)(blk - hlen));
    } else {
        if (klen)
            memcpy(kbuf, keyp, klen);
        if (klen < (size_t)blk)
            memset(kbuf + klen, 0, (size_t)blk - klen);
    }
    for (int i = 0; i < blk; i++) {
        ipad[i] = (unsigned char)(kbuf[i] ^ 0x36);
        opad[i] = (unsigned char)(kbuf[i] ^ 0x5c);
    }
    hash_init(h->inner, alg);
    hash_update(h->inner, ipad, (size_t)blk);
    if (mlen)
        hash_update(h->inner, msgp, mlen);
    hash_init(h->outer, alg);
    hash_update(h->outer, opad, (size_t)blk);
    pyl_value box;
    if (pylua::new_object_protected(api, vm, &HOOKS_HMAC, h, &box))
        throw ExtFail{};
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value f_new(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    size_t n = 0;
    const char *s = api->str_data(vm, api->arg(vm, 0), &n);
    char name[16];
    int alg;
    std::unique_ptr<HashObj> h;
    if (!s || n >= sizeof(name) || (n > 0 && memchr(s, '\0', n) != NULL)) {
        EXT_FAIL(api, vm, "_hashlib: unsupported hash type");
    }
    memcpy(name, s, n);
    name[n] = '\0';
    alg = alg_from_name(name);
    if (alg < 0) {
        EXT_FAIL(api, vm, "_hashlib: unsupported hash type '%s'", name);
    }
    h.reset(new HashObj()); // OOM 抛 bad_alloc：入口 catch 转 out of memory
    hash_init(*h, alg);
    pyl_value box;
    if (pylua::new_object_protected(api, vm, hooks_for(alg), h, &box))
        throw ExtFail{}; // pending 已登记；h 由属主析构回收
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
}

// PBKDF2-HMAC（RFC 8018）：ipad/opad 基态预计算后每轮 HMAC 仅做两次哈希拷贝+更新，
// 避免脚本层每迭代新建 HashObj/做密钥填充与字节异或（原实现约慢 90x）。
static pyl_value f_pbkdf2_hmac(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) try {
    (void)ab;
    (void)kw;
    (void)user;
    size_t nlen = 0, klen = 0, slen = 0;
    const char *namep;
    const void *keyp;
    const void *saltp;
    char name[16];
    int alg;
    int64_t iterations = 0, dklen = 0;
    int ok = 0;
    if (nargs != 5) {
        EXT_FAIL(api, vm, "_hashlib.pbkdf2_hmac expects 5 arguments");
    }
    namep = api->str_data(vm, api->arg(vm, 0), &nlen);
    if (!namep || nlen >= sizeof(name) || (nlen > 0 && memchr(namep, '\0', nlen) != NULL)) {
        EXT_FAIL(api, vm, "_hashlib: unsupported hash type");
    }
    memcpy(name, namep, nlen);
    name[nlen] = '\0';
    alg = alg_from_name(name);
    if (alg < 0)
        EXT_FAIL(api, vm, "_hashlib: unsupported hash type '%s'", name);
    if (api->type(vm, api->arg(vm, 1)) != PYL_T_BYTES || api->type(vm, api->arg(vm, 2)) != PYL_T_BYTES) {
        EXT_FAIL(api, vm, "_hashlib.pbkdf2_hmac expects bytes password/salt");
    }
    keyp = api->bytes_data(vm, api->arg(vm, 1), &klen);
    saltp = api->bytes_data(vm, api->arg(vm, 2), &slen);
    if ((!keyp && klen) || (!saltp && slen)) {
        EXT_FAIL(api, vm, "_hashlib.pbkdf2_hmac: buffer unavailable");
    }
    iterations = api->as_int(vm, api->arg(vm, 3), &ok);
    if (!ok || iterations < 1) {
        EXT_FAIL(api, vm, "_hashlib.pbkdf2_hmac: invalid iterations");
    }
    dklen = api->as_int(vm, api->arg(vm, 4), &ok);
    if (!ok || dklen < 0) {
        EXT_FAIL(api, vm, "_hashlib.pbkdf2_hmac: invalid dklen");
    }
    if (dklen == 0)
        return api->new_bytes(vm, "", 0);

    const unsigned char *key = (const unsigned char *)keyp;
    const unsigned char *salt = (const unsigned char *)saltp;
    unsigned char kbuf[128], ipad[128], opad[128];
    unsigned char idig[64], udig[64], tdig[64], counter[4];
    // 敏感中间量（密钥/派生密钥/IPAD/OPAD）作用域结束或异常展开时清零（M22）。
    // 守卫只负责清零、不拥有缓冲：栈数组由栈管理，堆缓冲另由 MallocPtr 唯一持有。
    struct WipeBuf {
        void *p;
        size_t n;
        ~WipeBuf() {
            volatile unsigned char *vp = (volatile unsigned char *)p;
            while (n--)
                *vp++ = 0;
        }
    } w_kbuf{kbuf, sizeof kbuf}, w_ipad{ipad, sizeof ipad}, w_opad{opad, sizeof opad}, w_idig{idig, sizeof idig},
        w_udig{udig, sizeof udig}, w_tdig{tdig, sizeof tdig}, w_counter{counter, sizeof counter};
    int blk = ALG_BLOCK_SIZE[alg];
    int hlen = ALG_DIGEST_SIZE[alg];
    HashObj inner_base, outer_base;
    if (klen > (size_t)blk) {
        HashObj kh;
        hash_init(kh, alg);
        hash_update(kh, key, klen);
        hash_final(kh, kbuf);
        if (hlen < blk)
            memset(kbuf + hlen, 0, (size_t)(blk - hlen));
    } else {
        if (klen)
            memcpy(kbuf, key, klen);
        if (klen < (size_t)blk)
            memset(kbuf + klen, 0, (size_t)blk - klen);
    }
    {
        int i;
        for (i = 0; i < blk; i++) {
            ipad[i] = (unsigned char)(kbuf[i] ^ 0x36);
            opad[i] = (unsigned char)(kbuf[i] ^ 0x5c);
        }
    }
    hash_init(inner_base, alg);
    hash_update(inner_base, ipad, (size_t)blk);
    hash_init(outer_base, alg);
    hash_update(outer_base, opad, (size_t)blk);

    if ((uint64_t)dklen > (uint64_t)SIZE_MAX) {
        EXT_FAIL(api, vm, "_hashlib.pbkdf2_hmac: dklen too large");
    }
    size_t need = (size_t)dklen;
    MallocPtr<unsigned char> outbuf((unsigned char *)malloc(need));
    if (!outbuf)
        EXT_FAIL(api, vm, "_hashlib: out of memory");
    unsigned char *ob = outbuf.get();
    WipeBuf w_out{ob, need}; // 晚于 outbuf 构造：先清零、再由属主释放（所有出口，含异常展开）
    size_t produced = 0;
    uint64_t block_index = 1;
    while (produced < need) {
        HashObj ih = inner_base;
        HashObj oh = outer_base;
        if (slen)
            hash_update(ih, salt, slen);
        counter[0] = (unsigned char)(block_index >> 24);
        counter[1] = (unsigned char)(block_index >> 16);
        counter[2] = (unsigned char)(block_index >> 8);
        counter[3] = (unsigned char)(block_index);
        hash_update(ih, counter, 4);
        hash_final(ih, idig);
        hash_update(oh, idig, (size_t)hlen);
        hash_final(oh, udig);
        memcpy(tdig, udig, (size_t)hlen);
        for (int64_t j = 1; j < iterations; j++) {
            int k;
            ih = inner_base;
            hash_update(ih, udig, (size_t)hlen);
            hash_final(ih, idig);
            oh = outer_base;
            hash_update(oh, idig, (size_t)hlen);
            hash_final(oh, udig);
            for (k = 0; k < hlen; k++)
                tdig[k] ^= udig[k];
        }
        size_t take = need - produced;
        if (take > (size_t)hlen)
            take = (size_t)hlen;
        memcpy(ob + produced, tdig, take);
        produced += take;
        block_index++;
    }
    return api->new_bytes(vm, ob, need); // 宿主拷贝；w_out 清零、outbuf 释放
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value f_algorithms(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value list = api->new_list(vm);
    int i;
    for (i = 0; i < 6; i++)
        api->list_push(vm, list, api->new_str(vm, ALG_NAMES[i], strlen(ALG_NAMES[i])));
    return list;
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__hashlib(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value m = api->new_module(vm, "_hashlib");
    api->module_set(vm, m, "new", api->new_function(vm, f_new, NULL));
    api->module_set(vm, m, "hmac_new", api->new_function(vm, f_hmac_new, NULL));
    api->module_set(vm, m, "pbkdf2_hmac", api->new_function(vm, f_pbkdf2_hmac, NULL));
    api->module_set(vm, m, "algorithms", api->new_function(vm, f_algorithms, NULL));
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF; // pending 已由 EXT_FAIL / raise_value 登记
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
    return api->raise(vm, "_hashlib: C++ exception escaped plugin entry");
}

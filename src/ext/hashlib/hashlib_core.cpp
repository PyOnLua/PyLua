// hashlib_core.cpp — _hashlib.pil 原生核（v2 C ABI）
// ============================================================================
// 2026-12-03 hashlib 迁移轮：加密哈希底座（MD5/SHA1/SHA224/SHA256/SHA384/
// SHA512）。算法实现在 third_party/hashlib/（MANIFEST.sha256 锁定）；本文件仅做
// T_PLUGIN 胶水：new(name) 返回带 update/digest/hexdigest/copy 的对象。
// 2026-12-28 OpenSSL 后端：模块引用时动态探测 libcrypto（不链接 OpenSSL、不依赖
// 头件/导入库）；存在且算法可用则走 EVP 原生实现，缺失/不可用则回退内置实现。
// 语言层 stdlib/hashlib.pyl 提供 new/md5/sha*/pbkdf2_hmac/file_digest 形状。
// 编译：g++ -shared -fPIC -std=c++20 -fexceptions -fno-rtti -Isrc -Ithird_party/hashlib \
//       src/ext/hashlib/hashlib_core.cpp（vendored .c 由 gcc 编成对象后链接）
//       -o build/Lib/_hashlib.pil
// ============================================================================
// 资源纪律（编码规范 §1）：HashObj 由 unique_ptr 持有至建盒成功移交宿主（h_free 即 delete）；
// EVP 上下文由 EvpCtxPtr 唯一持有；摘要输出缓冲由 MallocPtr 唯一持有、SecureBuf 负责清零——
// 不再手工配对 free。
// ============================================================================
#include "host/pylua_ext.hpp"
// 算法底座按 C 编译（third_party/hashlib/*.c）：其头未带 C++ 链接守卫，这里显式 extern "C"。
extern "C" {
#include "hashlib_impl.h"
}
#include <limits.h>
#include <memory>
#include <mutex>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>
typedef HMODULE lib_t;
#else
#include <dlfcn.h>
typedef void *lib_t;
#endif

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
enum { BE_BUILTIN = 0, BE_OPENSSL = 1 };

typedef struct evp_md_ctx_st EVP_MD_CTX;
typedef struct evp_md_st EVP_MD;

// OpenSSL 函数表：运行期按名解析，不依赖 OpenSSL 头件/导入库。
typedef struct OpenSslApi {
    lib_t h = nullptr;
    int openssl_ok = 0;
    int has_version = 0;
    char version[256] = {0};
    int (*OPENSSL_init_crypto)(uint64_t, const void *);
    EVP_MD_CTX *(*EVP_MD_CTX_new)(void);
    void (*EVP_MD_CTX_free)(EVP_MD_CTX *);
    int (*EVP_MD_CTX_copy_ex)(EVP_MD_CTX *, const EVP_MD_CTX *);
    int (*EVP_DigestInit_ex)(EVP_MD_CTX *, const EVP_MD *, void *);
    int (*EVP_DigestUpdate)(EVP_MD_CTX *, const void *, size_t);
    int (*EVP_DigestFinal_ex)(EVP_MD_CTX *, unsigned char *, unsigned int *);
    const EVP_MD *(*EVP_md5)(void);
    const EVP_MD *(*EVP_sha1)(void);
    const EVP_MD *(*EVP_sha224)(void);
    const EVP_MD *(*EVP_sha256)(void);
    const EVP_MD *(*EVP_sha384)(void);
    const EVP_MD *(*EVP_sha512)(void);
    int (*PKCS5_PBKDF2_HMAC)(const char *, int, const unsigned char *, int, int, const EVP_MD *, int, unsigned char *);
    const char *(*OpenSSL_version)(int);
    const char *(*SSLeay_version)(int);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_error_string_n)(unsigned long, char *, size_t);
    void (*ERR_clear_error)(void);
} OpenSslApi;

static OpenSslApi g;
static std::once_flag g_probe_once;
static const EVP_MD *g_md[6] = {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
static int g_alg_ok[6] = {0, 0, 0, 0, 0, 0};

static void *sym_raw(const char *name) {
#ifdef _WIN32
    return (void *)GetProcAddress(g.h, name);
#else
    return dlsym(g.h, name);
#endif
}

#define SYM_REQ(field, name)                                                                                           \
    do {                                                                                                               \
        *(void **)(&g.field) = sym_raw(name);                                                                          \
        if (!g.field)                                                                                                  \
            missing = name;                                                                                            \
    } while (0)

#define SYM_OPT(field, name)                                                                                           \
    do {                                                                                                               \
        *(void **)(&g.field) = sym_raw(name);                                                                          \
    } while (0)

static lib_t load_lib(const char *const *names, int n) {
#ifdef _WIN32
    wchar_t wpath[1024];
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&load_lib, &self);
    if (self) {
        DWORD n2 = GetModuleFileNameW(self, wpath, 1024);
        if (n2 > 0 && n2 < 1024) {
            wchar_t *slash = wcsrchr(wpath, L'\\');
            if (slash) {
                slash[1] = 0;
                for (int i = 0; i < n; i++) {
                    // wpath 最长 1023 + 文件名 255 + NUL：1300 才够
                    wchar_t full[1300];
                    wchar_t wn[256];
                    int k = 0;
                    const char *s = names[i];
                    while (*s && k < 255) {
                        wn[k++] = (wchar_t)(unsigned char)*s++;
                    }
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

// 动态库句柄守卫：析构卸载（空句柄不操作）；release() 交出所有权（进程常驻、不卸载）
struct LibGuard {
    lib_t h;
    explicit LibGuard(lib_t lib) : h(lib) {}
    ~LibGuard() {
        if (!h)
            return;
#ifdef _WIN32
        FreeLibrary(h);
#else
        dlclose(h);
#endif
    }
    LibGuard(const LibGuard &) = delete;
    LibGuard &operator=(const LibGuard &) = delete;
    lib_t release() {
        lib_t r = h;
        h = nullptr;
        return r;
    }
};

static void openssl_err(char *buf, size_t cap) {
    if (cap)
        buf[0] = 0;
    if (!g.ERR_get_error)
        return;
    unsigned long e = g.ERR_get_error();
    if (e && g.ERR_error_string_n && cap)
        g.ERR_error_string_n(e, buf, cap);
    if (g.ERR_clear_error)
        g.ERR_clear_error();
}

static int openssl_probe_algs(void) {
    const EVP_MD *(*funcs[6])(void) = {g.EVP_md5, g.EVP_sha1, g.EVP_sha224, g.EVP_sha256, g.EVP_sha384, g.EVP_sha512};
    int any = 0;
    for (int i = 0; i < 6; i++) {
        g_md[i] = nullptr;
        g_alg_ok[i] = 0;
        if (!funcs[i])
            continue;
        const EVP_MD *md = funcs[i]();
        if (!md)
            continue;
        EVP_MD_CTX *ctx = g.EVP_MD_CTX_new();
        if (!ctx)
            continue;
        int ok = g.EVP_DigestInit_ex(ctx, md, nullptr);
        g.EVP_MD_CTX_free(ctx);
        if (ok == 1) {
            g_md[i] = md;
            g_alg_ok[i] = 1;
            any = 1;
        }
    }
    if (g.ERR_clear_error)
        g.ERR_clear_error();
    return any;
}

static void openssl_load_and_init(void) {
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
    LibGuard lib(load_lib(crypto_names, (int)(sizeof crypto_names / sizeof crypto_names[0])));
    if (!lib.h)
        return;
    g.h = lib.h;
    const char *missing = nullptr;
    SYM_REQ(OPENSSL_init_crypto, "OPENSSL_init_crypto");
    SYM_REQ(EVP_MD_CTX_new, "EVP_MD_CTX_new");
    SYM_REQ(EVP_MD_CTX_free, "EVP_MD_CTX_free");
    SYM_REQ(EVP_MD_CTX_copy_ex, "EVP_MD_CTX_copy_ex");
    SYM_REQ(EVP_DigestInit_ex, "EVP_DigestInit_ex");
    SYM_REQ(EVP_DigestUpdate, "EVP_DigestUpdate");
    SYM_REQ(EVP_DigestFinal_ex, "EVP_DigestFinal_ex");
    SYM_REQ(EVP_md5, "EVP_md5");
    SYM_REQ(EVP_sha1, "EVP_sha1");
    SYM_REQ(EVP_sha224, "EVP_sha224");
    SYM_REQ(EVP_sha256, "EVP_sha256");
    SYM_REQ(EVP_sha384, "EVP_sha384");
    SYM_REQ(EVP_sha512, "EVP_sha512");
    SYM_REQ(PKCS5_PBKDF2_HMAC, "PKCS5_PBKDF2_HMAC");
    SYM_REQ(ERR_get_error, "ERR_get_error");
    SYM_REQ(ERR_error_string_n, "ERR_error_string_n");
    SYM_REQ(ERR_clear_error, "ERR_clear_error");
    SYM_OPT(OpenSSL_version, "OpenSSL_version");
    SYM_OPT(SSLeay_version, "SSLeay_version");
    if (missing) {
        memset(&g, 0, sizeof g);
        return;
    }
    if (g.OPENSSL_init_crypto(0, nullptr) != 1) {
        if (g.ERR_clear_error)
            g.ERR_clear_error();
        memset(&g, 0, sizeof g);
        return;
    }
    if (g.OpenSSL_version) {
        const char *v = g.OpenSSL_version(0);
        if (v) {
            snprintf(g.version, sizeof g.version, "%s", v);
            g.has_version = 1;
        }
    } else if (g.SSLeay_version) {
        const char *v = g.SSLeay_version(0);
        if (v) {
            snprintf(g.version, sizeof g.version, "%s", v);
            g.has_version = 1;
        }
    }
    if (!openssl_probe_algs()) {
        g.h = nullptr;
        return;
    }
    g.h = lib.release(); // 成功：进程常驻，不卸载
    g.openssl_ok = 1;
}

static void probe_once(void) {
    std::call_once(g_probe_once, [] {
        const char *env = getenv("PYLUA_HASHLIB_BACKEND");
        if (env && strcmp(env, "builtin") == 0)
            return;
        openssl_load_and_init();
    });
}

static int openssl_alg_available(int alg) {
    return alg >= 0 && alg < 6 && g.openssl_ok && g_alg_ok[alg] && g_md[alg] != nullptr;
}

union BuiltinCtx {
    md5_ctx md5;
    sha1_ctx sha1;
    sha256_ctx sha256;
    sha512_ctx sha512;
};

// EVP 上下文属主：释放走动态解析的函数表 g；空句柄不操作。
struct EvpCtxDeleter {
    void operator()(EVP_MD_CTX *p) const noexcept {
        if (p && g.EVP_MD_CTX_free)
            g.EVP_MD_CTX_free(p);
    }
};
using EvpCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpCtxDeleter>;

struct HashObj {
    int alg = 0;
    int backend = BE_BUILTIN;
    BuiltinCtx builtin{};
    EvpCtxPtr evp;

    HashObj() = default;
    ~HashObj() {
        if (backend == BE_BUILTIN) {
            volatile unsigned char *vp = reinterpret_cast<volatile unsigned char *>(&builtin);
            for (size_t i = 0; i < sizeof(builtin); ++i)
                vp[i] = 0;
        }
    }
    HashObj(const HashObj &) = delete;
    HashObj &operator=(const HashObj &) = delete;
    HashObj(HashObj &&o) noexcept : alg(o.alg), backend(o.backend), builtin(o.builtin), evp(std::move(o.evp)) {}
    HashObj &operator=(HashObj &&o) noexcept {
        if (this != &o) {
            alg = o.alg;
            backend = o.backend;
            builtin = o.builtin;
            evp = std::move(o.evp);
        }
        return *this;
    }
};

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

static void hash_init_builtin(HashObj &h, int alg) {
    h.alg = alg;
    h.backend = BE_BUILTIN;
    h.evp.reset();
    switch (alg) {
    case ALG_MD5:
        md5_init(&h.builtin.md5);
        break;
    case ALG_SHA1:
        sha1_init(&h.builtin.sha1);
        break;
    case ALG_SHA224:
        sha224_init(&h.builtin.sha256);
        break;
    case ALG_SHA256:
        sha256_init(&h.builtin.sha256);
        break;
    case ALG_SHA384:
        sha384_init(&h.builtin.sha512);
        break;
    default:
        sha512_init(&h.builtin.sha512);
        break;
    }
}

static void hash_init(HashObj &h, int alg) {
    if (openssl_alg_available(alg)) {
        EVP_MD_CTX *ctx = g.EVP_MD_CTX_new();
        if (ctx) {
            if (g.EVP_DigestInit_ex(ctx, g_md[alg], nullptr) == 1) {
                h.alg = alg;
                h.backend = BE_OPENSSL;
                h.evp.reset(ctx);
                return;
            }
            g.EVP_MD_CTX_free(ctx);
            if (g.ERR_clear_error)
                g.ERR_clear_error();
        }
    }
    hash_init_builtin(h, alg);
}

static bool hash_update(HashObj &h, const void *data, size_t len) {
    if (!len)
        return true;
    if (h.backend == BE_OPENSSL) {
        if (!h.evp)
            return false;
        if (g.EVP_DigestUpdate(h.evp.get(), data, len) != 1) {
            if (g.ERR_clear_error)
                g.ERR_clear_error();
            return false;
        }
        return true;
    }
    switch (h.alg) {
    case ALG_MD5:
        md5_update(&h.builtin.md5, data, len);
        break;
    case ALG_SHA1:
        sha1_update(&h.builtin.sha1, data, len);
        break;
    case ALG_SHA224:
    case ALG_SHA256:
        sha256_update(&h.builtin.sha256, data, len);
        break;
    case ALG_SHA384:
    case ALG_SHA512:
        sha512_update(&h.builtin.sha512, data, len);
        break;
    }
    return true;
}

static size_t hash_final(HashObj &h, unsigned char *out) {
    if (h.backend == BE_OPENSSL) {
        unsigned int olen = 0;
        if (!h.evp || g.EVP_DigestFinal_ex(h.evp.get(), out, &olen) != 1) {
            if (g.ERR_clear_error)
                g.ERR_clear_error();
            return 0;
        }
        return (size_t)olen;
    }
    switch (h.alg) {
    case ALG_MD5:
        md5_final(&h.builtin.md5, out);
        break;
    case ALG_SHA1:
        sha1_final(&h.builtin.sha1, out);
        break;
    case ALG_SHA224:
        sha224_final(&h.builtin.sha256, out);
        break;
    case ALG_SHA256:
        sha256_final(&h.builtin.sha256, out);
        break;
    case ALG_SHA384:
        sha384_final(&h.builtin.sha512, out);
        break;
    default:
        sha512_final(&h.builtin.sha512, out);
        break;
    }
    return (size_t)ALG_DIGEST_SIZE[h.alg];
}

// 深拷贝哈希上下文（copy()/digest()/HMAC 使用）；失败返回 false。
static bool hash_clone(const HashObj &src, HashObj &dst) {
    dst.alg = src.alg;
    dst.backend = src.backend;
    dst.evp.reset();
    if (src.backend == BE_OPENSSL) {
        if (!src.evp)
            return false;
        EVP_MD_CTX *ctx = g.EVP_MD_CTX_new();
        if (!ctx)
            return false;
        if (g.EVP_MD_CTX_copy_ex(ctx, src.evp.get()) != 1) {
            g.EVP_MD_CTX_free(ctx);
            if (g.ERR_clear_error)
                g.ERR_clear_error();
            return false;
        }
        dst.evp.reset(ctx);
        return true;
    }
    dst.builtin = src.builtin;
    return true;
}

static pyl_value raise_openssl(const pyl_ApiV1 *api, pyl_vm *vm, const char *what) {
    char ebuf[192];
    openssl_err(ebuf, sizeof ebuf);
    if (ebuf[0])
        return api->raise(vm, "_hashlib: %s failed: %s", what, ebuf);
    return api->raise(vm, "_hashlib: %s failed", what);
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
    if (n && !hash_update(h, p, n)) { // 空更新不触碰缓冲
        char ebuf[192];
        openssl_err(ebuf, sizeof ebuf);
        if (ebuf[0])
            EXT_FAIL(api, vm, "_hashlib: update failed: %s", ebuf);
        EXT_FAIL(api, vm, "_hashlib: update failed");
    }
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
    return api->raise(vm, "_hashlib: unexpected C++ exception");
}

static pyl_value f_digest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    HashObj tmp;
    if (!hash_clone(*static_cast<HashObj *>(user), tmp))
        return raise_openssl(api, vm, "digest context copy");
    unsigned char out[64];
    size_t n = hash_final(tmp, out);
    if (n == 0)
        return raise_openssl(api, vm, "digest");
    return api->new_bytes(vm, out, n);
}

static pyl_value f_hexdigest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    static const char *hex = "0123456789abcdef";
    HashObj tmp;
    if (!hash_clone(*static_cast<HashObj *>(user), tmp))
        return raise_openssl(api, vm, "digest context copy");
    unsigned char out[64];
    char text[129];
    size_t n = hash_final(tmp, out);
    if (n == 0)
        return raise_openssl(api, vm, "digest");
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
    const HashObj *src = static_cast<HashObj *>(user);
    std::unique_ptr<HashObj> dst(new HashObj()); // OOM 抛 bad_alloc
    if (!hash_clone(*src, *dst)) {
        char ebuf[192];
        openssl_err(ebuf, sizeof ebuf);
        if (ebuf[0])
            EXT_FAIL(api, vm, "_hashlib: copy failed: %s", ebuf);
        EXT_FAIL(api, vm, "_hashlib: copy failed");
    }
    pyl_value box;
    if (pylua::new_object_protected(api, vm, hooks_for(dst->alg), dst, &box))
        throw ExtFail{}; // pending 已登记；dst 由属主析构回收
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
    return api->raise(vm, "_hashlib: unexpected C++ exception");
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
    int alg = 0;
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
    if (n && !hash_update(h.inner, p, n)) {
        char ebuf[192];
        openssl_err(ebuf, sizeof ebuf);
        if (ebuf[0])
            EXT_FAIL(api, vm, "_hashlib: update failed: %s", ebuf);
        EXT_FAIL(api, vm, "_hashlib: update failed");
    }
    return PYL_NONE;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
    return api->raise(vm, "_hashlib: unexpected C++ exception");
}

static int hmac_final(HmacObj &h, unsigned char *out, size_t *outn) {
    HashObj tin;
    HashObj tout;
    unsigned char idig[64];
    if (!hash_clone(h.inner, tin))
        return 0;
    size_t hn = hash_final(tin, idig);
    if (hn == 0)
        return 0;
    if (!hash_clone(h.outer, tout))
        return 0;
    if (!hash_update(tout, idig, hn))
        return 0;
    size_t n = hash_final(tout, out);
    if (n == 0)
        return 0;
    *outn = n;
    return 1;
}

static pyl_value hm_digest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    HmacObj &h = *static_cast<HmacObj *>(user);
    unsigned char out[64];
    size_t n = 0;
    if (!hmac_final(h, out, &n))
        return raise_openssl(api, vm, "hmac digest");
    return api->new_bytes(vm, out, n);
}

static pyl_value hm_hexdigest(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    static const char *hex = "0123456789abcdef";
    HmacObj &h = *static_cast<HmacObj *>(user);
    unsigned char out[64];
    char text[129];
    size_t n = 0;
    if (!hmac_final(h, out, &n))
        return raise_openssl(api, vm, "hmac digest");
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
    const HmacObj *src = static_cast<HmacObj *>(user);
    std::unique_ptr<HmacObj> dst(new HmacObj());
    dst->alg = src->alg;
    if (!hash_clone(src->inner, dst->inner) || !hash_clone(src->outer, dst->outer)) {
        char ebuf[192];
        openssl_err(ebuf, sizeof ebuf);
        if (ebuf[0])
            EXT_FAIL(api, vm, "_hashlib: copy failed: %s", ebuf);
        EXT_FAIL(api, vm, "_hashlib: copy failed");
    }
    pyl_value box;
    if (pylua::new_object_protected(api, vm, &HOOKS_HMAC, dst, &box))
        throw ExtFail{};
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
    return api->raise(vm, "_hashlib: unexpected C++ exception");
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
    struct WipeBuf {
        void *p;
        size_t n;
        ~WipeBuf() {
            if (p && n) {
                volatile unsigned char *vp = (volatile unsigned char *)p;
                while (n--)
                    *vp++ = 0;
            }
        }
    };
    unsigned char kbuf[128], ipad[128], opad[128];
    WipeBuf w_kbuf{kbuf, sizeof kbuf}, w_ipad{ipad, sizeof ipad}, w_opad{opad, sizeof opad};
    int blk = ALG_BLOCK_SIZE[alg];
    int hlen = ALG_DIGEST_SIZE[alg];
    h->alg = alg;
    if (klen > (size_t)blk) {
        HashObj kh;
        hash_init(kh, alg);
        if (!hash_update(kh, keyp, klen) || hash_final(kh, kbuf) == 0)
            EXT_FAIL(api, vm, "_hashlib: hmac key hash failed");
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
    if (!hash_update(h->inner, ipad, (size_t)blk))
        EXT_FAIL(api, vm, "_hashlib: hmac init failed");
    if (mlen && !hash_update(h->inner, msgp, mlen))
        EXT_FAIL(api, vm, "_hashlib: hmac update failed");
    hash_init(h->outer, alg);
    if (!hash_update(h->outer, opad, (size_t)blk))
        EXT_FAIL(api, vm, "_hashlib: hmac init failed");
    pyl_value box;
    if (pylua::new_object_protected(api, vm, &HOOKS_HMAC, h, &box))
        throw ExtFail{};
    return box;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
    return api->raise(vm, "_hashlib: unexpected C++ exception");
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
} catch (...) {
    return api->raise(vm, "_hashlib: unexpected C++ exception");
}

// PBKDF2-HMAC（RFC 8018）：OpenSSL 可用时走 PKCS5_PBKDF2_HMAC；否则用内置实现
// （ipad/opad 基态预计算后每轮 HMAC 仅做两次哈希拷贝+更新）。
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
    if ((uint64_t)dklen > (uint64_t)SIZE_MAX) {
        EXT_FAIL(api, vm, "_hashlib.pbkdf2_hmac: dklen too large");
    }

    const unsigned char *key = (const unsigned char *)keyp;
    const unsigned char *salt = (const unsigned char *)saltp;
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
    };
    size_t need = (size_t)dklen;
    MallocPtr<unsigned char> outbuf((unsigned char *)malloc(need));
    if (!outbuf)
        EXT_FAIL(api, vm, "_hashlib: out of memory");
    unsigned char *ob = outbuf.get();
    WipeBuf w_out{ob, need}; // 晚于 outbuf 构造：先清零、再由属主释放（所有出口，含异常展开）

    if (openssl_alg_available(alg) && iterations <= (int64_t)INT_MAX && dklen <= (int64_t)INT_MAX &&
        klen <= (size_t)INT_MAX && slen <= (size_t)INT_MAX) {
        const char *pw = klen ? (const char *)key : "";
        const unsigned char *st = slen ? salt : (const unsigned char *)"";
        if (g.PKCS5_PBKDF2_HMAC(pw, (int)klen, st, (int)slen, (int)iterations, g_md[alg], (int)dklen, ob) == 1)
            return api->new_bytes(vm, ob, need); // 宿主拷贝；w_out 清零、outbuf 释放
        if (g.ERR_clear_error)
            g.ERR_clear_error(); // 失败回退内置实现，保持可用性
    }

    unsigned char kbuf[128], ipad[128], opad[128];
    unsigned char idig[64], udig[64], tdig[64], counter[4];
    WipeBuf w_kbuf{kbuf, sizeof kbuf}, w_ipad{ipad, sizeof ipad}, w_opad{opad, sizeof opad}, w_idig{idig, sizeof idig},
        w_udig{udig, sizeof udig}, w_tdig{tdig, sizeof tdig}, w_counter{counter, sizeof counter};
    int blk = ALG_BLOCK_SIZE[alg];
    int hlen = ALG_DIGEST_SIZE[alg];
    HashObj inner_base, outer_base;
    if (klen > (size_t)blk) {
        HashObj kh;
        hash_init_builtin(kh, alg);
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
    hash_init_builtin(inner_base, alg);
    hash_update(inner_base, ipad, (size_t)blk);
    hash_init_builtin(outer_base, alg);
    hash_update(outer_base, opad, (size_t)blk);

    size_t produced = 0;
    uint64_t block_index = 1;
    while (produced < need) {
        HashObj ih;
        HashObj oh;
        hash_clone(inner_base, ih);
        hash_clone(outer_base, oh);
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
            hash_clone(inner_base, ih);
            hash_update(ih, udig, (size_t)hlen);
            hash_final(ih, idig);
            hash_clone(outer_base, oh);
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
} catch (...) {
    return api->raise(vm, "_hashlib: unexpected C++ exception");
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

static pyl_value f_backend(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    probe_once();
    const char *name = g.openssl_ok ? "openssl" : "builtin";
    return api->new_str(vm, name, strlen(name));
}

static pyl_value f_openssl_version(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    probe_once();
    if (!g.openssl_ok || !g.has_version)
        return PYL_NONE;
    return api->new_str(vm, g.version, strlen(g.version));
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__hashlib(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    probe_once(); // 引用 _hashlib 时完成一次 OpenSSL 探测（失败静默回退内置实现）
    pyl_value m = api->new_module(vm, "_hashlib");
    api->module_set(vm, m, "new", api->new_function(vm, f_new, NULL));
    api->module_set(vm, m, "hmac_new", api->new_function(vm, f_hmac_new, NULL));
    api->module_set(vm, m, "pbkdf2_hmac", api->new_function(vm, f_pbkdf2_hmac, NULL));
    api->module_set(vm, m, "algorithms", api->new_function(vm, f_algorithms, NULL));
    api->module_set(vm, m, "backend", api->new_function(vm, f_backend, NULL));
    api->module_set(vm, m, "openssl_version", api->new_function(vm, f_openssl_version, NULL));
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF; // pending 已由 EXT_FAIL / raise_value 登记
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
    return api->raise(vm, "_hashlib: C++ exception escaped plugin entry");
}

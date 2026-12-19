// ssl_core.cpp — 外置 _ssl.pil：OpenSSL 3.x 动态加载封装
//
// 设计：
//   * 不依赖 OpenSSL 头件/导入库：运行期 LoadLibrary/dlopen 后按名解析符号。
//   * Windows 只支持 OpenSSL 3.x；优先从 .pil 同目录找 libssl-3-x64/arm64.dll。
//   * 插件对象只持 C 指针；错误以列表返回，由 stdlib/ssl.pyl 转异常。
//   * 导出：pyl_module__ssl（模块名 _ssl → 双下划线）。

#include "host/pylua_ext.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <wchar.h>
typedef HMODULE lib_t;
#else
#include <dlfcn.h>
#include <unistd.h>
typedef void *lib_t;
#endif

typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;
typedef struct ssl_method_st SSL_METHOD;
typedef struct x509_st X509;
typedef struct x509_store_st X509_STORE;
typedef struct x509_name_st PSSL_X509_NAME;
typedef struct asn1_string_st ASN1_TIME;
typedef struct bio_st BIO;
typedef struct ssl_cipher_st SSL_CIPHER;
typedef struct x509_verify_param_st X509_VERIFY_PARAM;

#define SSL_ERROR_NONE 0
#define SSL_ERROR_SSL 1
#define SSL_ERROR_WANT_READ 2
#define SSL_ERROR_WANT_WRITE 3
#define SSL_ERROR_SYSCALL 5
#define SSL_ERROR_ZERO_RETURN 6
// OpenSSL 3 中 8 = SSL_ERROR_WANT_ACCEPT（不是 EOF；L11 修正宏冲突）
#define SSL_ERROR_WANT_ACCEPT 8

#define SSL_VERIFY_NONE 0
#define SSL_VERIFY_PEER 1

#define SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define TLSEXT_NAMETYPE_host_name 0
#define SSL_CTRL_SET_MIN_PROTO_VERSION 123
#define SSL_CTRL_SET_MAX_PROTO_VERSION 124

typedef struct SslApi {
    lib_t lssl, lcrypto;
    int ok;
    char err[256];

    void (*OPENSSL_init_ssl)(uint64_t, const void *);
    const SSL_METHOD *(*TLS_client_method)(void);
    const SSL_METHOD *(*TLS_server_method)(void);
    SSL_CTX *(*SSL_CTX_new)(const SSL_METHOD *);
    void (*SSL_CTX_free)(SSL_CTX *);
    int (*SSL_CTX_use_certificate_chain_file)(SSL_CTX *, const char *);
    int (*SSL_CTX_use_PrivateKey_file)(SSL_CTX *, const char *, int);
    int (*SSL_CTX_check_private_key)(const SSL_CTX *);
    int (*SSL_CTX_load_verify_locations)(SSL_CTX *, const char *, const char *);
    int (*SSL_CTX_set_default_verify_paths)(SSL_CTX *);
    X509_STORE *(*SSL_CTX_get_cert_store)(const SSL_CTX *);
    void (*SSL_CTX_set_verify)(SSL_CTX *, int, void *);
    long (*SSL_CTX_ctrl)(SSL_CTX *, int, long, void *);
    int (*SSL_CTX_set_cipher_list)(SSL_CTX *, const char *);
    int (*SSL_CTX_set_ciphersuites)(SSL_CTX *, const char *);
    int (*SSL_CTX_set_alpn_protos)(SSL_CTX *, const unsigned char *, unsigned int);
    SSL *(*SSL_new)(SSL_CTX *);
    void (*SSL_free)(SSL *);
    int (*SSL_set_fd)(SSL *, int);
    long (*SSL_ctrl)(SSL *, int, long, void *);
    int (*SSL_set1_host)(SSL *, const char *);
    X509_VERIFY_PARAM *(*SSL_get0_param)(SSL *);
    int (*X509_VERIFY_PARAM_set1_ip_asc)(X509_VERIFY_PARAM *, const char *);
    int (*SSL_connect)(SSL *);
    int (*SSL_accept)(SSL *);
    int (*SSL_do_handshake)(SSL *);
    int (*SSL_read)(SSL *, void *, int);
    int (*SSL_write)(SSL *, const void *, int);
    int (*SSL_shutdown)(SSL *);
    int (*SSL_get_error)(const SSL *, int);
    long (*SSL_get_verify_result)(const SSL *);
    const char *(*SSL_get_version)(const SSL *);
    const SSL_CIPHER *(*SSL_get_current_cipher)(const SSL *);
    const char *(*SSL_CIPHER_get_name)(const SSL_CIPHER *);
    int (*SSL_CIPHER_get_bits)(const SSL_CIPHER *, int *);
    const char *(*SSL_CIPHER_get_version)(const SSL_CIPHER *);
    void (*SSL_get0_alpn_selected)(const SSL *, const unsigned char **, unsigned int *);
    int (*SSL_pending)(const SSL *);
    X509 *(*SSL_get1_peer_certificate)(const SSL *);
    void (*X509_free)(X509 *);
    PSSL_X509_NAME *(*X509_get_subject_name)(const X509 *);
    PSSL_X509_NAME *(*X509_get_issuer_name)(const X509 *);
    char *(*X509_NAME_oneline)(const PSSL_X509_NAME *, char *, int);
    long (*X509_get_version)(const X509 *);
    const ASN1_TIME *(*X509_get0_notBefore)(const X509 *);
    const ASN1_TIME *(*X509_get0_notAfter)(const X509 *);
    int (*i2d_X509)(const X509 *, unsigned char **);
    X509 *(*d2i_X509)(X509 **, const unsigned char **, long);
    int (*X509_STORE_add_cert)(X509_STORE *, X509 *);
    BIO *(*BIO_new)(const void *);
    const void *(*BIO_s_mem)(void);
    int (*BIO_read)(BIO *, void *, int);
    int (*BIO_free)(BIO *);
    int (*ASN1_TIME_print)(BIO *, const ASN1_TIME *);
    int (*RAND_bytes)(unsigned char *, int);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_error_string_n)(unsigned long, char *, size_t);
    void (*ERR_clear_error)(void);
} SslApi;

static SslApi g;
#ifdef _WIN32
static SRWLOCK g_lock = SRWLOCK_INIT;
#define LK() AcquireSRWLockExclusive(&g_lock)
#define UL() ReleaseSRWLockExclusive(&g_lock)
#else
#include <pthread.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
#define LK() pthread_mutex_lock(&g_lock)
#define UL() pthread_mutex_unlock(&g_lock)
#endif

static void *sym_raw(const char *name) {
#ifdef _WIN32
    void *p = (void *)GetProcAddress(g.lssl, name);
    if (!p)
        p = (void *)GetProcAddress(g.lcrypto, name);
    return p;
#else
    void *p = dlsym(g.lssl, name);
    if (!p)
        p = dlsym(g.lcrypto, name);
    return p;
#endif
}

#define SYM(field, name)                                                                                               \
    do {                                                                                                               \
        *(void **)(&g.field) = sym_raw(name);                                                                          \
        if (!g.field)                                                                                                  \
            missing = name;                                                                                            \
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
                    // wpath 最长 1023 + 文件名 255 + NUL：1300 才够（1200 可被长路径写穿）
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

static void api_init(void) {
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
    static const char *ssl_names[] = {
#ifdef _WIN32
        "libssl-3-x64.dll",
        "libssl-3-arm64.dll",
        "libssl-3.dll",
#else
        "libssl.so.3",
        "libssl.so",
#endif
    };
    const char *missing = NULL;
    LK();
    if (g.ok || g.lssl) {
        UL();
        return;
    }
    g.lcrypto = load_lib(crypto_names, (int)(sizeof crypto_names / sizeof crypto_names[0]));
    g.lssl = load_lib(ssl_names, (int)(sizeof ssl_names / sizeof ssl_names[0]));
    if (!g.lcrypto || !g.lssl) {
        snprintf(g.err, sizeof g.err, "OpenSSL 3 not found (libssl/libcrypto)");
        // 半成功（只加载到一个库）：必须卸载并清槽，否则下次重试会覆盖 g.lcrypto 泄漏句柄
        if (g.lcrypto) {
#ifdef _WIN32
            FreeLibrary(g.lcrypto);
#else
            dlclose(g.lcrypto);
#endif
            g.lcrypto = NULL;
        }
        if (g.lssl) {
#ifdef _WIN32
            FreeLibrary(g.lssl);
#else
            dlclose(g.lssl);
#endif
            g.lssl = NULL;
        }
        UL();
        return;
    }
    SYM(OPENSSL_init_ssl, "OPENSSL_init_ssl");
    SYM(TLS_client_method, "TLS_client_method");
    SYM(TLS_server_method, "TLS_server_method");
    SYM(SSL_CTX_new, "SSL_CTX_new");
    SYM(SSL_CTX_free, "SSL_CTX_free");
    SYM(SSL_CTX_use_certificate_chain_file, "SSL_CTX_use_certificate_chain_file");
    SYM(SSL_CTX_use_PrivateKey_file, "SSL_CTX_use_PrivateKey_file");
    SYM(SSL_CTX_check_private_key, "SSL_CTX_check_private_key");
    SYM(SSL_CTX_load_verify_locations, "SSL_CTX_load_verify_locations");
    SYM(SSL_CTX_set_default_verify_paths, "SSL_CTX_set_default_verify_paths");
    SYM(SSL_CTX_get_cert_store, "SSL_CTX_get_cert_store");
    SYM(SSL_CTX_set_verify, "SSL_CTX_set_verify");
    SYM(SSL_CTX_ctrl, "SSL_CTX_ctrl");
    SYM(SSL_CTX_set_cipher_list, "SSL_CTX_set_cipher_list");
    SYM(SSL_CTX_set_ciphersuites, "SSL_CTX_set_ciphersuites");
    SYM(SSL_CTX_set_alpn_protos, "SSL_CTX_set_alpn_protos");
    SYM(SSL_new, "SSL_new");
    SYM(SSL_free, "SSL_free");
    SYM(SSL_set_fd, "SSL_set_fd");
    SYM(SSL_ctrl, "SSL_ctrl");
    SYM(SSL_set1_host, "SSL_set1_host");
    SYM(SSL_get0_param, "SSL_get0_param");
    SYM(X509_VERIFY_PARAM_set1_ip_asc, "X509_VERIFY_PARAM_set1_ip_asc");
    SYM(SSL_connect, "SSL_connect");
    SYM(SSL_accept, "SSL_accept");
    SYM(SSL_do_handshake, "SSL_do_handshake");
    SYM(SSL_read, "SSL_read");
    SYM(SSL_write, "SSL_write");
    SYM(SSL_shutdown, "SSL_shutdown");
    SYM(SSL_get_error, "SSL_get_error");
    SYM(SSL_get_verify_result, "SSL_get_verify_result");
    SYM(SSL_get_version, "SSL_get_version");
    SYM(SSL_get_current_cipher, "SSL_get_current_cipher");
    SYM(SSL_CIPHER_get_name, "SSL_CIPHER_get_name");
    SYM(SSL_CIPHER_get_bits, "SSL_CIPHER_get_bits");
    SYM(SSL_CIPHER_get_version, "SSL_CIPHER_get_version");
    SYM(SSL_get0_alpn_selected, "SSL_get0_alpn_selected");
    SYM(SSL_pending, "SSL_pending");
    SYM(SSL_get1_peer_certificate, "SSL_get1_peer_certificate");
    SYM(X509_free, "X509_free");
    SYM(X509_get_subject_name, "X509_get_subject_name");
    SYM(X509_get_issuer_name, "X509_get_issuer_name");
    SYM(X509_NAME_oneline, "X509_NAME_oneline");
    SYM(X509_get_version, "X509_get_version");
    SYM(X509_get0_notBefore, "X509_get0_notBefore");
    SYM(X509_get0_notAfter, "X509_get0_notAfter");
    SYM(i2d_X509, "i2d_X509");
    SYM(d2i_X509, "d2i_X509");
    SYM(X509_STORE_add_cert, "X509_STORE_add_cert");
    SYM(BIO_new, "BIO_new");
    SYM(BIO_s_mem, "BIO_s_mem");
    SYM(BIO_read, "BIO_read");
    SYM(BIO_free, "BIO_free");
    SYM(ASN1_TIME_print, "ASN1_TIME_print");
    SYM(RAND_bytes, "RAND_bytes");
    SYM(ERR_get_error, "ERR_get_error");
    SYM(ERR_error_string_n, "ERR_error_string_n");
    SYM(ERR_clear_error, "ERR_clear_error");
    if (!missing) {
        g.OPENSSL_init_ssl(0, NULL);
        g.ok = 1;
    } else {
        snprintf(g.err, sizeof g.err, "OpenSSL symbol missing: %s", missing);
    }
    UL();
}

// ---------------------------------------------------------------- 对象

typedef struct CtxObj {
    SSL_CTX *ctx;
    int verify_mode;
} CtxObj;
typedef struct SslObj {
    SSL *ssl;
    int fd;
    int server_side;
} SslObj;

static pyl_value pair(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int status) {
    pyl_value l = api->new_list(vm);
    api->list_push(vm, l, v);
    api->list_push(vm, l, api->new_int(vm, status));
    return l;
}

static pyl_value pair_msg(const pyl_ApiV1 *api, pyl_vm *vm, int ok) {
    pyl_value l = api->new_list(vm);
    const char *msg = g.ok ? "" : g.err;
    api->list_push(vm, l, api->new_int(vm, ok));
    api->list_push(vm, l, api->new_str(vm, msg, strlen(msg)));
    if (g.ERR_clear_error)
        g.ERR_clear_error(); // 不遗留 OpenSSL 错误队列（M22）
    return l;
}

// 受保护构造：new_bytes/new_object 走 gc_alloc，OOM 会抛异常；失败先释放调用方 C 资源再重抛
typedef struct {
    const pyl_ApiV1 *api;
    const void *p;
    size_t n;
    pyl_value out;
} BytesReq;
static int bytes_req_cb(pyl_vm *vm, void *ud) {
    BytesReq *r = (BytesReq *)ud;
    r->out = r->api->new_bytes(vm, r->p, r->n);
    return 0;
}
static pyl_value new_bytes_protected(const pyl_ApiV1 *api, pyl_vm *vm, const void *p, size_t n, void (*on_fail)(void *),
                                     void *fail_ud) {
    BytesReq r = {api, p, n, PYL_NONE};
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, bytes_req_cb, &r, &e)) {
        if (on_fail)
            on_fail(fail_ud);
        api->raise_value(vm, e);
        return PYL_UNDEF;
    }
    return r.out;
}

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
        return 0;
    }
    return r.box;
}

static pyl_value io_result(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int status, int err) {
    pyl_value l = api->new_list(vm);
    char msg[256];
    // 先取再做错误字符串：ERR_clear_error 在前会把本次操作的错误队列清零（全部丢失）。
    unsigned long e = g.ERR_get_error();
    if (e)
        g.ERR_error_string_n(e, msg, sizeof msg);
    else
        msg[0] = 0;
    g.ERR_clear_error(); // 清掉余下队列（已取一条），避免跨操作累积
    api->list_push(vm, l, v);
    api->list_push(vm, l, api->new_int(vm, status));
    api->list_push(vm, l, api->new_int(vm, err));
    api->list_push(vm, l, api->new_str(vm, msg, strlen(msg)));
    return l;
}

static int text_arg(const pyl_ApiV1 *api, pyl_vm *vm, int i, char *out, size_t cap) {
    size_t n = 0;
    const char *s = api->str_data(vm, api->arg(vm, i), &n);
    if (!s || n >= cap)
        return 0;
    if (memchr(s, 0, n))
        return 0; // 内嵌 NUL 拒绝（C 串截断别名）
    memcpy(out, s, n);
    out[n] = 0;
    return 1;
}

static int int_arg(const pyl_ApiV1 *api, pyl_vm *vm, int i, int64_t *out) {
    int ok = 0;
    *out = api->as_int(vm, api->arg(vm, i), &ok);
    return ok;
}

// 主机名是否为 IP 字面量（IPv4 点分十进制 / 含冒号的 IPv6）：IP 字面量不得发送 SNI，
// 证书校验应走 X509_VERIFY_PARAM_set1_ip_asc 而非主机名匹配。
static int host_is_ip_literal(const char *host) {
    const char *p;
    int part;
    if (!host || !*host)
        return 0;
    if (strchr(host, ':'))
        return 1; // IPv6（含方括号形态）
    p = host;
    for (part = 0; part < 4; part++) {
        int val = 0, nd = 0;
        if (part) {
            if (*p != '.')
                return 0;
            p++;
        }
        if (*p < '0' || *p > '9')
            return 0;
        while (*p >= '0' && *p <= '9') {
            if (++nd > 3)
                return 0;
            val = val * 10 + (*p - '0');
            if (val > 255)
                return 0;
            p++;
        }
        if (!nd)
            return 0;
    }
    return *p == 0;
}

#ifdef _WIN32
// Windows 系统存储中的证书是否可用于服务器认证（未被禁用且 EKU 含 serverAuth/任意用途）。
// CertGetEnhancedKeyUsage 空集且 GetLastError()==S_OK 表示已禁用/无有效用途，须跳过。
static int win_cert_server_auth_ok(PCCERT_CONTEXT c) {
    DWORD sz = 0;
    DWORD gle = 0;
    CERT_ENHKEY_USAGE *u;
    BOOL ok;
    int allow = 0;
    SetLastError(0);
    if (!CertGetEnhancedKeyUsage(c, 0, NULL, &sz))
        return 0;
    if (sz < sizeof(CERT_ENHKEY_USAGE))
        return 0;
    u = (CERT_ENHKEY_USAGE *)malloc(sz);
    if (!u)
        return 0;
    SetLastError(0);
    ok = CertGetEnhancedKeyUsage(c, 0, u, &sz);
    gle = GetLastError();
    if (ok) {
        if (u->cUsageIdentifier == 0) {
            allow = (gle == CRYPT_E_NOT_FOUND); // 无 EKU 扩展=不限用途；S_OK 空集=已禁用
        } else {
            for (DWORD i = 0; i < u->cUsageIdentifier; i++) {
                const char *oid = u->rgpszUsageIdentifier[i];
                if (oid && (!strcmp(oid, szOID_PKIX_KP_SERVER_AUTH) || !strcmp(oid, szOID_ANY_APPLICATION_POLICY) ||
                            !strcmp(oid, "2.5.29.37.0"))) { // anyExtendedKeyUsage
                    allow = 1;
                    break;
                }
            }
        }
    }
    free(u);
    return allow;
}
#endif

// ---------------------------------------------------------------- SSL 对象方法

static pyl_value ssl_do_handshake(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj *so = (SslObj *)user;
    int rc;
    (void)ab;
    (void)nargs;
    (void)kw;
    g.ERR_clear_error();
    rc = so->server_side ? g.SSL_accept(so->ssl) : g.SSL_connect(so->ssl);
    if (rc == 1) {
        long vr = g.SSL_get_verify_result(so->ssl);
        return io_result(api, vm, PYL_NONE, 0, (int)vr);
    }
    return io_result(api, vm, PYL_NONE, g.SSL_get_error(so->ssl, rc), 0);
}

static pyl_value ssl_read(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj *so = (SslObj *)user;
    int64_t n = 0;
    const int64_t kStack = 4096;
    alignas(16) char stackbuf[4096];
    char *buf;
    int heap;
    int rc;
    (void)ab;
    (void)kw;
    if (nargs < 1 || !int_arg(api, vm, 0, &n) || n <= 0 || n > 64 * 1024 * 1024) {
        api->raise(vm, "_ssl: read(n)");
        return PYL_UNDEF;
    }
    heap = n > kStack; // 小包走栈缓冲：免堆分配与 OOM 落点保护
    if (heap) {
        buf = (char *)malloc((size_t)n);
        if (!buf) {
            if (!buf)
                api->raise(vm, "_ssl: out of memory");
            return PYL_UNDEF;
        }
    } else {
        buf = stackbuf;
    }
    g.ERR_clear_error();
    rc = g.SSL_read(so->ssl, buf, (int)n);
    if (rc > 0) {
        pyl_value b;
        if (heap) {
            b = new_bytes_protected(api, vm, buf, (size_t)rc, free, buf);
            if (api->pending(vm))
                return PYL_UNDEF; // on_fail 已释放 buf，勿二次 free
            free(buf);
            buf = nullptr;
        } else {
            b = api->new_bytes(vm, buf, (size_t)rc); // 栈缓冲：OOM 异常无 C 资源可漏
        }
        return io_result(api, vm, b, 0, 0);
    }
    if (heap)
        free(buf);
    {
        int e = g.SSL_get_error(so->ssl, rc);
        return io_result(api, vm, PYL_NONE, e, 0);
    }
}

static pyl_value ssl_write(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj *so = (SslObj *)user;
    size_t n = 0;
    const void *p;
    int rc;
    (void)ab;
    (void)kw;
    if (nargs < 1) {
        if (nargs < 1)
            api->raise(vm, "_ssl: write(data)");
        return PYL_UNDEF;
    }
    if (api->type(vm, api->arg(vm, 0)) != PYL_T_BYTES) {
        api->raise(vm, "_ssl: write expects bytes");
        return PYL_UNDEF;
    }
    p = api->bytes_data(vm, api->arg(vm, 0), &n);
    if (!p && n) {
        if (!p && n)
            api->raise(vm, "_ssl: write expects bytes");
        return PYL_UNDEF;
    }
    if (n > (size_t)INT_MAX) {
        if (n > (size_t)INT_MAX)
            api->raise(vm, "_ssl: write() data too large"); // int 截断
        return PYL_UNDEF;
    }
    if (n == 0)
        return io_result(api, vm, api->new_int(vm, 0), 0, 0); // 空写不调库
    g.ERR_clear_error();
    rc = g.SSL_write(so->ssl, p, (int)n);
    if (rc > 0)
        return io_result(api, vm, api->new_int(vm, rc), 0, 0);
    return io_result(api, vm, PYL_NONE, g.SSL_get_error(so->ssl, rc), 0);
}

static pyl_value ssl_shutdown(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj *so = (SslObj *)user;
    int rc;
    (void)ab;
    (void)nargs;
    (void)kw;
    g.ERR_clear_error();
    rc = g.SSL_shutdown(so->ssl);
    return pair(api, vm, api->new_int(vm, rc), rc < 0 ? g.SSL_get_error(so->ssl, rc) : 0);
}

static pyl_value time_str(const pyl_ApiV1 *api, pyl_vm *vm, const ASN1_TIME *t) {
    BIO *b;
    char buf[128];
    int n;
    if (!t)
        return PYL_NONE;
    b = g.BIO_new(g.BIO_s_mem());
    if (!b)
        return PYL_NONE;
    g.ASN1_TIME_print(b, t);
    n = g.BIO_read(b, buf, (int)sizeof buf - 1);
    g.BIO_free(b);
    if (n <= 0)
        return PYL_NONE;
    buf[n] = 0;
    return api->new_str(vm, buf, (size_t)n);
}

// 证书 → dict：建 dict/str/int 期间分配失败会抛异常，X509 须在落点释放
typedef struct {
    const pyl_ApiV1 *api;
    X509 *x;
    pyl_value out;
} CertDictReq;
static int cert_dict_cb(pyl_vm *vm, void *ud) {
    CertDictReq *r = (CertDictReq *)ud;
    const pyl_ApiV1 *api = r->api;
    X509 *x = r->x;
    char sbuf[1024], ibuf[1024];
    pyl_value d = api->new_dict(vm);
    char *s = g.X509_NAME_oneline(g.X509_get_subject_name(x), sbuf, (int)sizeof sbuf);
    char *i = g.X509_NAME_oneline(g.X509_get_issuer_name(x), ibuf, (int)sizeof ibuf);
    api->dict_set(vm, d, api->new_str(vm, "subject", 7), api->new_str(vm, s ? s : "", s ? strlen(s) : 0));
    api->dict_set(vm, d, api->new_str(vm, "issuer", 6), api->new_str(vm, i ? i : "", i ? strlen(i) : 0));
    api->dict_set(vm, d, api->new_str(vm, "version", 7), api->new_int(vm, g.X509_get_version(x) + 1));
    api->dict_set(vm, d, api->new_str(vm, "notBefore", 9), time_str(api, vm, g.X509_get0_notBefore(x)));
    api->dict_set(vm, d, api->new_str(vm, "notAfter", 8), time_str(api, vm, g.X509_get0_notAfter(x)));
    r->out = d;
    return 0;
}

static void cert_x509_free(void *p) {
    if (p)
        g.X509_free((X509 *)p);
}

typedef struct {
    unsigned char *der;
    X509 *x;
} CertDerFail;
static void cert_der_fail(void *p) {
    CertDerFail *f = (CertDerFail *)p;
    free(f->der);
    if (f->x)
        g.X509_free(f->x);
}

static pyl_value ssl_get_peer_cert(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj *so = (SslObj *)user;
    X509 *x;
    int binary = 0;
    (void)ab;
    (void)kw;
    if (nargs >= 1) {
        int ok = 0;
        binary = (int)api->as_int(vm, api->arg(vm, 0), &ok);
    }
    g.ERR_clear_error();
    x = g.SSL_get1_peer_certificate(so->ssl);
    if (!x)
        return pair(api, vm, PYL_NONE, 0);
    if (binary) {
        int len = g.i2d_X509(x, NULL);
        if (len > 0) {
            unsigned char *der = (unsigned char *)malloc((size_t)len);
            unsigned char *p = der;
            if (der) {
                CertDerFail f;
                pyl_value b;
                int n2 = g.i2d_X509(x, &p);
                if (n2 != len) { // 第二次编码失败/长度变化：不得返回未初始化堆内存（M22）
                    free(der);
                    g.X509_free(x);
                    return pair(api, vm, PYL_NONE, 1);
                }
                f.der = der;
                f.x = x;
                b = new_bytes_protected(api, vm, der, (size_t)len, cert_der_fail, &f);
                if (api->pending(vm))
                    return PYL_UNDEF; // cert_der_fail 已释放 der + X509
                free(der);
                g.X509_free(x);
                return pair(api, vm, b, 0);
            }
        }
        g.X509_free(x);
        return pair(api, vm, PYL_NONE, 1);
    } else {
        CertDictReq r;
        pyl_value e = PYL_NONE;
        r.api = api;
        r.x = x;
        r.out = PYL_NONE;
        if (api->pcall_native(vm, cert_dict_cb, &r, &e)) {
            g.X509_free(x);
            api->raise_value(vm, e);
            return PYL_UNDEF;
        }
        g.X509_free(x);
        return pair(api, vm, r.out, 0);
    }
}

static pyl_value ssl_version(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const char *s = g.SSL_get_version(((SslObj *)user)->ssl);
    (void)ab;
    (void)nargs;
    (void)kw;
    return s ? api->new_str(vm, s, strlen(s)) : PYL_NONE;
}

static pyl_value ssl_cipher(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const SSL_CIPHER *c = g.SSL_get_current_cipher(((SslObj *)user)->ssl);
    pyl_value l;
    int bits = 0;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!c)
        return pair(api, vm, PYL_NONE, 0);
    bits = g.SSL_CIPHER_get_bits(c, NULL);
    l = api->new_list(vm);
    api->list_push(vm, l, api->new_str(vm, g.SSL_CIPHER_get_name(c), strlen(g.SSL_CIPHER_get_name(c))));
    api->list_push(vm, l, api->new_str(vm, g.SSL_CIPHER_get_version(c), strlen(g.SSL_CIPHER_get_version(c))));
    api->list_push(vm, l, api->new_int(vm, bits));
    return pair(api, vm, l, 0);
}

static pyl_value ssl_selected_alpn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const unsigned char *data = NULL;
    unsigned int len = 0;
    (void)ab;
    (void)nargs;
    (void)kw;
    g.SSL_get0_alpn_selected(((SslObj *)user)->ssl, &data, &len);
    if (!data || len == 0)
        return PYL_NONE;
    return api->new_str(vm, (const char *)data, len);
}

static pyl_value ssl_pending(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    return api->new_int(vm, g.SSL_pending(((SslObj *)user)->ssl));
}

static pyl_value ssl_verify_result(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    return api->new_int(vm, g.SSL_get_verify_result(((SslObj *)user)->ssl));
}

static pyl_value s_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (!strcmp(name, "do_handshake"))
        return api->new_function(vm, ssl_do_handshake, self);
    if (!strcmp(name, "read"))
        return api->new_function(vm, ssl_read, self);
    if (!strcmp(name, "write"))
        return api->new_function(vm, ssl_write, self);
    if (!strcmp(name, "shutdown"))
        return api->new_function(vm, ssl_shutdown, self);
    if (!strcmp(name, "get_peer_cert"))
        return api->new_function(vm, ssl_get_peer_cert, self);
    if (!strcmp(name, "version"))
        return api->new_function(vm, ssl_version, self);
    if (!strcmp(name, "cipher"))
        return api->new_function(vm, ssl_cipher, self);
    if (!strcmp(name, "selected_alpn"))
        return api->new_function(vm, ssl_selected_alpn, self);
    if (!strcmp(name, "pending"))
        return api->new_function(vm, ssl_pending, self);
    if (!strcmp(name, "verify_result"))
        return api->new_function(vm, ssl_verify_result, self);
    *err = 1;
    return PYL_NONE;
}

static void s_free(void *self) {
    SslObj *so = (SslObj *)self;
    if (so->ssl)
        g.SSL_free(so->ssl);
    free(so);
}

static const pyl_obj_hooks SSL_HOOKS = {sizeof(pyl_obj_hooks), "ssl.SSLObject", s_getattr, NULL, s_free};

// ---------------------------------------------------------------- CTX 方法

static pyl_value ctx_load_cert(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    CtxObj *co = (CtxObj *)user;
    char cert[1024], key[1024];
    int ok = 0;
    (void)ab;
    (void)kw;
    if (!g.ok)
        return pair_msg(api, vm, 0);
    if (nargs < 1 || !text_arg(api, vm, 0, cert, sizeof cert)) {
        api->raise(vm, "_ssl: load_cert_chain(certfile)");
        return PYL_UNDEF;
    }
    key[0] = 0;
    if (nargs >= 2 && api->type(vm, api->arg(vm, 1)) != PYL_T_NONE) {
        if (!text_arg(api, vm, 1, key, sizeof key)) {
            api->raise(vm, "_ssl: load_cert_chain(keyfile)");
            return PYL_UNDEF;
        }
    }
    g.ERR_clear_error();
    ok = g.SSL_CTX_use_certificate_chain_file(co->ctx, cert) == 1;
    if (ok)
        ok = g.SSL_CTX_use_PrivateKey_file(co->ctx, key[0] ? key : cert, 1) == 1;
    if (ok)
        ok = g.SSL_CTX_check_private_key(co->ctx) == 1;
    return pair_msg(api, vm, ok);
}

static pyl_value ctx_load_verify(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    CtxObj *co = (CtxObj *)user;
    char cafile[1024], capath[1024];
    int ok = 0;
    (void)ab;
    (void)kw;
    if (!g.ok)
        return pair_msg(api, vm, 0);
    cafile[0] = capath[0] = 0;
    if (nargs >= 1 && api->type(vm, api->arg(vm, 0)) != PYL_T_NONE) {
        if (!text_arg(api, vm, 0, cafile, sizeof cafile)) {
            api->raise(vm, "_ssl: load_verify_locations(cafile)");
            return PYL_UNDEF;
        }
    }
    if (nargs >= 2 && api->type(vm, api->arg(vm, 1)) != PYL_T_NONE) {
        if (!text_arg(api, vm, 1, capath, sizeof capath)) {
            api->raise(vm, "_ssl: load_verify_locations(capath)");
            return PYL_UNDEF;
        }
    }
    g.ERR_clear_error();
    ok = g.SSL_CTX_load_verify_locations(co->ctx, cafile[0] ? cafile : NULL, capath[0] ? capath : NULL) == 1;
    return pair_msg(api, vm, ok);
}

static pyl_value ctx_set_default_paths(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                       void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!g.ok)
        return pair_msg(api, vm, 0);
    g.ERR_clear_error();
    return pair_msg(api, vm, g.SSL_CTX_set_default_verify_paths(((CtxObj *)user)->ctx) == 1);
}

static pyl_value ctx_load_default_certs(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) {
    CtxObj *co = (CtxObj *)user;
    X509_STORE *store;
    int added = 0;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!g.ok)
        return pair_msg(api, vm, 0);
    store = g.SSL_CTX_get_cert_store(co->ctx);
    if (!store)
        return pair_msg(api, vm, 0);
#ifdef _WIN32
    {
        const wchar_t *names[2] = {L"ROOT", L"CA"};
        int k;
        for (k = 0; k < 2; k++) {
            HCERTSTORE h = CertOpenSystemStoreW(0, names[k]);
            PCCERT_CONTEXT c = NULL;
            if (!h)
                continue;
            while ((c = CertEnumCertificatesInStore(h, c)) != NULL) {
                // 过滤已禁用/非 ServerAuth 证书（ROOT/CA 存储可能含禁用 CTL 项或无关用途 EKU）。
                if (!win_cert_server_auth_ok(c))
                    continue;
                const unsigned char *p = c->pbCertEncoded;
                X509 *x = g.d2i_X509(NULL, &p, (long)c->cbCertEncoded);
                if (x) {
                    if (g.X509_STORE_add_cert(store, x) == 1)
                        added++;
                    else
                        g.ERR_clear_error();
                    g.X509_free(x);
                }
            }
            CertCloseStore(h, 0);
        }
    }
#else
    added = g.SSL_CTX_set_default_verify_paths(co->ctx) == 1;
#endif
    return pair_msg(api, vm, added > 0 ? 1 : 0);
}

static pyl_value ctx_set_verify(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t mode = 0;
    (void)ab;
    (void)kw;
    if (nargs < 1 || !int_arg(api, vm, 0, &mode)) {
        if (nargs < 1 || !int_arg(api, vm, 0, &mode))
            api->raise(vm, "_ssl: set_verify(mode)");
        return PYL_UNDEF;
    }
    CtxObj *co = (CtxObj *)user;
    co->verify_mode = (int)mode;
    if (g.ok)
        g.SSL_CTX_set_verify(co->ctx, (int)mode, NULL);
    return PYL_NONE;
}

static pyl_value ctx_set_minmax(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user,
                                int which) {
    int64_t v = 0;
    (void)ab;
    (void)kw;
    if (nargs < 1 || !int_arg(api, vm, 0, &v)) {
        if (nargs < 1 || !int_arg(api, vm, 0, &v))
            api->raise(vm, "_ssl: version");
        return PYL_UNDEF;
    }
    if (g.ok)
        g.SSL_CTX_ctrl(((CtxObj *)user)->ctx, which, (long)v, NULL);
    return PYL_NONE;
}
static pyl_value ctx_set_min(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    return ctx_set_minmax(api, vm, ab, nargs, kw, user, SSL_CTRL_SET_MIN_PROTO_VERSION);
}
static pyl_value ctx_set_max(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    return ctx_set_minmax(api, vm, ab, nargs, kw, user, SSL_CTRL_SET_MAX_PROTO_VERSION);
}

static pyl_value ctx_set_ciphers(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char buf[2048];
    int ok = 0;
    (void)ab;
    (void)kw;
    if (nargs < 1 || !text_arg(api, vm, 0, buf, sizeof buf)) {
        api->raise(vm, "_ssl: ciphers");
        return PYL_UNDEF;
    }
    if (!g.ok)
        return pair_msg(api, vm, 0);
    g.ERR_clear_error();
    // TLS 1.3 套件只能经 set_ciphersuites 设置；纯 TLS1.3 套件串时 set_cipher_list 会失败，
    // 旧实现因此把合法配置当失败并遗留错误队列（M22）
    {
        int ok12 = g.SSL_CTX_set_cipher_list(((CtxObj *)user)->ctx, buf) == 1;
        int ok13 = 0;
        if (g.SSL_CTX_set_ciphersuites)
            ok13 = g.SSL_CTX_set_ciphersuites(((CtxObj *)user)->ctx, buf) == 1;
        ok = ok12 || ok13;
        g.ERR_clear_error();
    }
    return pair_msg(api, vm, ok);
}

static pyl_value ctx_set_alpn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    size_t n = 0;
    const void *p;
    (void)ab;
    (void)kw;
    if (nargs < 1) {
        if (nargs < 1)
            api->raise(vm, "_ssl: set_alpn_protocols(bytes)");
        return PYL_UNDEF;
    }
    if (api->type(vm, api->arg(vm, 0)) != PYL_T_BYTES) {
        api->raise(vm, "_ssl: set_alpn_protocols expects bytes");
        return PYL_UNDEF;
    }
    p = api->bytes_data(vm, api->arg(vm, 0), &n);
    if (!p && n) {
        if (!p && n)
            api->raise(vm, "_ssl: set_alpn_protocols expects bytes");
        return PYL_UNDEF;
    }
    if (n > 0xFFFFFFFFull) {
        if (n > 0xFFFFFFFFull)
            api->raise(vm, "_ssl: ALPN data too large"); // unsigned 截断
        return PYL_UNDEF;
    }
    if (!g.ok)
        return pair_msg(api, vm, 0);
    g.ERR_clear_error();
    return pair_msg(
        api, vm,
        g.SSL_CTX_set_alpn_protos(((CtxObj *)user)->ctx, (const unsigned char *)(p ? p : ""), (unsigned)n) == 0);
}

static pyl_value ctx_check_key(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!g.ok)
        return api->new_int(vm, 0);
    return api->new_int(vm, g.SSL_CTX_check_private_key(((CtxObj *)user)->ctx) == 1);
}

static pyl_value ctx_wrap_socket(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    CtxObj *co = (CtxObj *)user;
    int64_t fd = -1, server_side = 0;
    char host[256];
    int check_host = 0;
    SSL *ssl;
    SslObj *so;
    (void)ab;
    (void)kw;
    if (!g.ok) {
        pyl_value l = api->new_list(vm);
        api->list_push(vm, l, PYL_NONE);
        api->list_push(vm, l, api->new_int(vm, 1));
        api->list_push(vm, l, api->new_str(vm, g.err, strlen(g.err)));
        return l;
    }
    if (nargs < 4) {
        if (nargs < 4)
            api->raise(vm, "_ssl: wrap_socket(fd, server_side, hostname, check_hostname)");
        return PYL_UNDEF;
    }
    if (!int_arg(api, vm, 0, &fd) || !int_arg(api, vm, 1, &server_side)) {
        api->raise(vm, "_ssl: wrap_socket fd/server_side must be int");
        return PYL_UNDEF;
    }
    host[0] = 0;
    if (api->type(vm, api->arg(vm, 2)) == PYL_T_STR) {
        // 长主机名不得静默置空 host（否则跳过 SNI/证书主机名校验）
        if (!text_arg(api, vm, 2, host, sizeof host)) {
            api->raise(vm, "_ssl: hostname too long");
            return PYL_UNDEF;
        }
    }
    {
        int64_t chk = 0;
        if (!int_arg(api, vm, 3, &chk)) {
            api->raise(vm, "_ssl: wrap_socket check_hostname must be int");
            return PYL_UNDEF;
        }
        check_host = (int)chk;
    }
    if (!server_side && check_host && !host[0]) {
        api->raise(vm, "_ssl: check_hostname requires a server hostname"); // CPython 同
        return PYL_UNDEF;
    }
    g.ERR_clear_error();
    ssl = g.SSL_new(co->ctx);
    if (!ssl) {
        pyl_value l = api->new_list(vm);
        api->list_push(vm, l, PYL_NONE);
        api->list_push(vm, l, api->new_int(vm, 1));
        api->list_push(vm, l, api->new_str(vm, "SSL_new failed", 14));
        return l;
    }
    if (g.SSL_set_fd(ssl, (int)fd) != 1) {
        g.SSL_free(ssl);
        api->raise(vm, "_ssl: SSL_set_fd failed");
        return PYL_UNDEF;
    }
    if (!server_side && host[0]) {
        if (!host_is_ip_literal(host)) {
            if (g.SSL_ctrl(ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, (void *)host) != 1) {
                g.SSL_free(ssl);
                api->raise(vm, "_ssl: cannot set SNI hostname");
                return PYL_UNDEF;
            }
            if (check_host && g.SSL_set1_host(ssl, host) != 1) {
                g.SSL_free(ssl);
                api->raise(vm, "_ssl: cannot set hostname for verification");
                return PYL_UNDEF;
            }
        } else if (check_host) {
            // IP 字面量：不发 SNI（RFC 6066 禁止），改用 IP 地址校验证书。
            char ipbuf[256];
            const char *iph = host;
            size_t hl = strlen(host);
            if (hl >= 2 && host[0] == '[' && host[hl - 1] == ']' && hl - 2 < sizeof ipbuf) {
                memcpy(ipbuf, host + 1, hl - 2);
                ipbuf[hl - 2] = 0;
                iph = ipbuf;
            }
            X509_VERIFY_PARAM *param = g.SSL_get0_param ? g.SSL_get0_param(ssl) : NULL;
            if (!param || !g.X509_VERIFY_PARAM_set1_ip_asc || g.X509_VERIFY_PARAM_set1_ip_asc(param, iph) != 1) {
                g.SSL_free(ssl);
                api->raise(vm, "_ssl: cannot set IP address for verification");
                return PYL_UNDEF;
            }
        }
    }
    so = (SslObj *)calloc(1, sizeof *so);
    if (!so) {
        g.SSL_free(ssl);
        api->raise(vm, "_ssl: out of memory");
        return PYL_UNDEF;
    }
    so->ssl = ssl;
    so->fd = (int)fd;
    so->server_side = server_side ? 1 : 0;
    {
        // 先建盒（失败时 new_object_protected 走 s_free，不泄漏 SSL）；盒是句柄（本身是根），
        // 再建返回列表。
        pyl_value obj = new_object_protected(api, vm, &SSL_HOOKS, so, s_free);
        if (api->pending(vm))
            return PYL_UNDEF; // s_free 已释放 so
        pyl_value l = api->new_list(vm);
        api->list_push(vm, l, obj);
        api->list_push(vm, l, api->new_int(vm, 0));
        api->list_push(vm, l, api->new_str(vm, "", 0));
        return l;
    }
}

static pyl_value ctx_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (!strcmp(name, "load_cert_chain"))
        return api->new_function(vm, ctx_load_cert, self);
    if (!strcmp(name, "load_verify_locations"))
        return api->new_function(vm, ctx_load_verify, self);
    if (!strcmp(name, "set_default_verify_paths"))
        return api->new_function(vm, ctx_set_default_paths, self);
    if (!strcmp(name, "load_default_certs"))
        return api->new_function(vm, ctx_load_default_certs, self);
    if (!strcmp(name, "set_verify"))
        return api->new_function(vm, ctx_set_verify, self);
    if (!strcmp(name, "set_min_version"))
        return api->new_function(vm, ctx_set_min, self);
    if (!strcmp(name, "set_max_version"))
        return api->new_function(vm, ctx_set_max, self);
    if (!strcmp(name, "set_ciphers"))
        return api->new_function(vm, ctx_set_ciphers, self);
    if (!strcmp(name, "set_alpn_protocols"))
        return api->new_function(vm, ctx_set_alpn, self);
    if (!strcmp(name, "check_private_key"))
        return api->new_function(vm, ctx_check_key, self);
    if (!strcmp(name, "wrap_socket"))
        return api->new_function(vm, ctx_wrap_socket, self);
    if (!strcmp(name, "verify_mode"))
        return api->new_int(vm, ((CtxObj *)self)->verify_mode);
    *err = 1;
    return PYL_NONE;
}

static void ctx_free(void *self) {
    CtxObj *co = (CtxObj *)self;
    if (co->ctx)
        g.SSL_CTX_free(co->ctx);
    free(co);
}

static const pyl_obj_hooks CTX_HOOKS = {sizeof(pyl_obj_hooks), "ssl.SSLContext", ctx_getattr, NULL, ctx_free};

static pyl_value f_ctx_new(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t server = 0;
    const SSL_METHOD *m;
    SSL_CTX *ctx;
    CtxObj *co;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs >= 1)
        int_arg(api, vm, 0, &server);
    if (!g.ok) {
        if (!g.ok)
            api->raise(vm, "_ssl: OpenSSL not available: %s", g.err);
        return PYL_UNDEF;
    }
    m = server ? g.TLS_server_method() : g.TLS_client_method();
    ctx = g.SSL_CTX_new(m);
    if (!ctx) {
        if (!ctx)
            api->raise(vm, "_ssl: SSL_CTX_new failed");
        return PYL_UNDEF;
    }
    co = (CtxObj *)calloc(1, sizeof *co);
    if (!co) {
        g.SSL_CTX_free(ctx);
        api->raise(vm, "_ssl: out of memory");
        return PYL_UNDEF;
    }
    co->ctx = ctx;
    pyl_value box = new_object_protected(api, vm, &CTX_HOOKS, co, ctx_free);
    if (api->pending(vm))
        return PYL_UNDEF; // ctx_free 已释放 co/ctx
    return box;
}

static pyl_value f_available(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_int(vm, g.ok ? 1 : 0);
}

static pyl_value f_error(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_str(vm, g.ok ? "" : g.err, strlen(g.ok ? "" : g.err));
}

static pyl_value f_rand_bytes(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t n;
    unsigned char *buf;
    pyl_value l;
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1 || !int_arg(api, vm, 0, &n) || n < 0 || n > 1024 * 1024) {
        api->raise(vm, "_ssl: rand_bytes(n)");
        return PYL_UNDEF;
    }
    if (!g.ok) {
        if (!g.ok)
            api->raise(vm, "_ssl: OpenSSL not available");
        return PYL_UNDEF;
    }
    buf = (unsigned char *)malloc(n ? (size_t)n : 1); // malloc(0) 可能返回 NULL：空产出不误报 OOM
    if (!buf) {
        if (!buf)
            api->raise(vm, "_ssl: out of memory");
        return PYL_UNDEF;
    }
    if (g.RAND_bytes(buf, (int)n) != 1) {
        free(buf);
        api->raise(vm, "_ssl: RAND_bytes failed");
        return PYL_UNDEF;
    }
    {
        // 先造 bytes（失败落点 free）；成功后再建列表（句柄本身是根），不泄漏也不悬垂
        pyl_value b = new_bytes_protected(api, vm, buf, (size_t)n, free, buf);
        if (api->pending(vm))
            return PYL_UNDEF; // on_fail 已释放 buf
        free(buf);
        l = api->new_list(vm);
        api->list_push(vm, l, b);
    }
    api->list_push(vm, l, api->new_int(vm, 1));
    return l;
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__ssl(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                     void *user) try {
    pyl_value m = api->new_module(vm, "_ssl");
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    api_init();
    api->module_set(vm, m, "available", api->new_function(vm, f_available, NULL));
    api->module_set(vm, m, "error", api->new_function(vm, f_error, NULL));
    api->module_set(vm, m, "ctx_new", api->new_function(vm, f_ctx_new, NULL));
    api->module_set(vm, m, "rand_bytes", api->new_function(vm, f_rand_bytes, NULL));
    return m;
} catch (...) {
    return api->raise(vm, "_ssl: C++ exception escaped plugin entry");
}

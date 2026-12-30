// ssl_core.cpp — 外置 _ssl.pil：OpenSSL 3.x 动态加载封装
//
// 设计：
//   * 不依赖 OpenSSL 头件/导入库：运行期 LoadLibrary/dlopen 后按名解析符号。
//   * Windows 只支持 OpenSSL 3.x；优先从 .pil 同目录找 libssl-3-x64/arm64.dll。
//   * 插件对象只持 C 句柄属主（SslCtxPtr / SslPtr：RAII，free 钩子即 delete）；错误以列表返回，
//     由 stdlib/ssl.pyl 转异常。
//   * 导出：pyl_module__ssl（模块名 _ssl → 双下划线）。

#include "host/pylua_ext.hpp"

#include <limits.h>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using pylua::MallocPtr;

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
// 与 stdlib/ssl.pyl 的 SSL_ERROR_EOF = 8 对齐（io_result 统一重映射）
#define PYL_SSL_ERROR_EOF 8

#define SSL_VERIFY_NONE 0
#define SSL_VERIFY_PEER 1

#define SSL_CTRL_MODE 33
#define SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER 0x2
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
    BIO *(*BIO_new_mem_buf)(const void *, int);
    const void *(*BIO_s_mem)(void);
    int (*BIO_read)(BIO *, void *, int);
    int (*BIO_free)(BIO *);
    X509 *(*PEM_read_bio_X509)(BIO *, X509 **, void *, void *);
    int (*ASN1_TIME_print)(BIO *, const ASN1_TIME *);
    int (*RAND_bytes)(unsigned char *, int);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_error_string_n)(unsigned long, char *, size_t);
    void (*ERR_clear_error)(void);
} SslApi;

static SslApi g;
static std::mutex g_lock; // 串行化并发首次加载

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
    std::lock_guard<std::mutex> lock(g_lock); // 各出口自动解锁
    if (g.ok || g.lssl)
        return;
    // 两个句柄先由守卫持有：半成功（只加载到一个库）时随作用域卸载，槽保持为空，
    // 下次重试不会覆盖泄漏句柄
    LibGuard crypto(load_lib(crypto_names, (int)(sizeof crypto_names / sizeof crypto_names[0])));
    LibGuard ssl(load_lib(ssl_names, (int)(sizeof ssl_names / sizeof ssl_names[0])));
    if (!crypto.h || !ssl.h) {
        snprintf(g.err, sizeof g.err, "OpenSSL 3 not found (libssl/libcrypto)");
        return;
    }
    g.lcrypto = crypto.release(); // 成功：进程常驻，不卸载
    g.lssl = ssl.release();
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
    SYM(BIO_new_mem_buf, "BIO_new_mem_buf");
    SYM(BIO_s_mem, "BIO_s_mem");
    SYM(BIO_read, "BIO_read");
    SYM(BIO_free, "BIO_free");
    SYM(PEM_read_bio_X509, "PEM_read_bio_X509");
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
}

// ---------------------------------------------------------------- 对象

// OpenSSL 句柄属主（RAII）：释放走动态解析的函数表 g（api_init 之后有效）；析构即释放，
// 空句柄不操作。借用中的句柄（SSL_get0_param、X509_NAME_oneline 等的返回值）仍以裸指针传递。
struct SslCtxFree {
    void operator()(SSL_CTX *p) const noexcept {
        if (p)
            g.SSL_CTX_free(p);
    }
};
struct SslFree {
    void operator()(SSL *p) const noexcept {
        if (p)
            g.SSL_free(p);
    }
};
struct X509Free {
    void operator()(X509 *p) const noexcept {
        if (p)
            g.X509_free(p);
    }
};
struct BioFree {
    void operator()(BIO *p) const noexcept {
        if (p)
            g.BIO_free(p);
    }
};
using SslCtxPtr = std::unique_ptr<SSL_CTX, SslCtxFree>;
using SslPtr = std::unique_ptr<SSL, SslFree>;
using X509Ptr = std::unique_ptr<X509, X509Free>;
using BioPtr = std::unique_ptr<BIO, BioFree>;

// 插件对象（hooks 的 self）：各持一个 OpenSSL 句柄属主。对象由 unique_ptr 建出、建盒成功即
// 移交宿主，free 钩子即 delete（~CtxObj / ~SslObj 释放句柄）。
struct CtxObj {
    SslCtxPtr ctx;
    int verify_mode = 0;
};
struct SslObj {
    SslPtr ssl;
    int fd = 0;
    int server_side = 0;
};

static pyl_value pair(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int status) {
    pyl_value l = api->new_list_n(vm, 2);
    api->list_push(vm, l, v);
    api->list_push(vm, l, api->new_int(vm, status));
    return l;
}

static pyl_value pair_msg(const pyl_ApiV1 *api, pyl_vm *vm, int ok) {
    pyl_value l = api->new_list_n(vm, 2);
    const char *msg = g.ok ? "" : g.err;
    api->list_push(vm, l, api->new_int(vm, ok));
    api->list_push(vm, l, api->new_str(vm, msg, strlen(msg)));
    if (g.ERR_clear_error)
        g.ERR_clear_error(); // 不遗留 OpenSSL 错误队列（M22）
    return l;
}

static int contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle)
        return 0;
    for (const char *p = hay; *p; p++) {
        const char *a = p, *b = needle;
        while (*a && *b) {
            char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
            char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
            if (ca != cb)
                break;
            a++;
            b++;
        }
        if (!*b)
            return 1;
    }
    return 0;
}

static pyl_value io_result(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int status, int err) {
    pyl_value l = api->new_list_n(vm, 4);
    char msg[256];
    // 先取再做错误字符串：ERR_clear_error 在前会把本次操作的错误队列清零（全部丢失）。
    unsigned long e = g.ERR_get_error();
    if (e)
        g.ERR_error_string_n(e, msg, sizeof msg);
    else
        msg[0] = 0;
    g.ERR_clear_error(); // 清掉余下队列（已取一条），避免跨操作累积
    if (status == SSL_ERROR_WANT_ACCEPT)
        status = SSL_ERROR_WANT_READ;
    else if (status == SSL_ERROR_SSL && contains_ci(msg, "unexpected eof"))
        status = PYL_SSL_ERROR_EOF;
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
    BOOL ok;
    int allow = 0;
    SetLastError(0);
    if (!CertGetEnhancedKeyUsage(c, 0, NULL, &sz))
        return 0;
    if (sz < sizeof(CERT_ENHKEY_USAGE))
        return 0;
    MallocPtr<CERT_ENHKEY_USAGE> u(static_cast<CERT_ENHKEY_USAGE *>(malloc(sz))); // 属主：所有出口释放
    if (!u)
        return 0;
    SetLastError(0);
    ok = CertGetEnhancedKeyUsage(c, 0, u.get(), &sz);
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
    return allow; // u 由属主析构释放
}
#endif

// ---------------------------------------------------------------- SSL 对象方法

static pyl_value ssl_do_handshake(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj &so = *static_cast<SslObj *>(user);
    int rc;
    (void)ab;
    (void)nargs;
    (void)kw;
    g.ERR_clear_error();
    rc = so.server_side ? g.SSL_accept(so.ssl.get()) : g.SSL_connect(so.ssl.get());
    if (rc == 1) {
        long vr = g.SSL_get_verify_result(so.ssl.get());
        return io_result(api, vm, PYL_NONE, 0, (int)vr);
    }
    return io_result(api, vm, PYL_NONE, g.SSL_get_error(so.ssl.get(), rc), 0);
}

static pyl_value ssl_read(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj &so = *static_cast<SslObj *>(user);
    int64_t n = 0;
    const int64_t kStack = 16384;
    alignas(16) char stackbuf[16384];
    // 小包走栈缓冲（免堆分配）；大包堆分配，MallocPtr 唯一持有——所有出口自动释放。
    MallocPtr<char> heapbuf;
    char *buf = stackbuf;
    int rc;
    (void)ab;
    (void)kw;
    if (nargs < 1 || !int_arg(api, vm, 0, &n) || n <= 0 || n > 64 * 1024 * 1024) {
        api->raise(vm, "_ssl: read(n)");
        return PYL_UNDEF;
    }
    if (n > kStack) {
        heapbuf.reset(static_cast<char *>(malloc((size_t)n)));
        if (!heapbuf) {
            api->raise(vm, "_ssl: out of memory");
            return PYL_UNDEF;
        }
        buf = heapbuf.get();
    }
    g.ERR_clear_error();
    rc = g.SSL_read(so.ssl.get(), buf, (int)n);
    if (rc > 0) {
        pyl_value b = api->new_bytes(vm, buf, (size_t)rc); // 宿主拷贝；v9 槽不抛（OOM 只登记 pending）
        if (api->pending(vm))
            return PYL_UNDEF;
        return io_result(api, vm, b, 0, 0);
    }
    {
        int e = g.SSL_get_error(so.ssl.get(), rc);
        if (e == SSL_ERROR_SYSCALL && rc == 0)
            e = PYL_SSL_ERROR_EOF;
        return io_result(api, vm, PYL_NONE, e, 0);
    }
}

static pyl_value ssl_write(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj &so = *static_cast<SslObj *>(user);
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
    rc = g.SSL_write(so.ssl.get(), p, (int)n);
    if (rc > 0)
        return io_result(api, vm, api->new_int(vm, rc), 0, 0);
    return io_result(api, vm, PYL_NONE, g.SSL_get_error(so.ssl.get(), rc), 0);
}

static pyl_value ssl_shutdown(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj &so = *static_cast<SslObj *>(user);
    int rc;
    (void)ab;
    (void)nargs;
    (void)kw;
    g.ERR_clear_error();
    rc = g.SSL_shutdown(so.ssl.get());
    return pair(api, vm, api->new_int(vm, rc), rc < 0 ? g.SSL_get_error(so.ssl.get(), rc) : 0);
}

static pyl_value time_str(const pyl_ApiV1 *api, pyl_vm *vm, const ASN1_TIME *t) {
    char buf[128];
    int n;
    if (!t)
        return PYL_NONE;
    BioPtr b(g.BIO_new(g.BIO_s_mem())); // 属主：出作用域即 BIO_free
    if (!b)
        return PYL_NONE;
    g.ASN1_TIME_print(b.get(), t);
    n = g.BIO_read(b.get(), buf, (int)sizeof buf - 1);
    if (n <= 0)
        return PYL_NONE;
    buf[n] = 0;
    return api->new_str(vm, buf, (size_t)n);
}

// 证书 → dict：建 dict/str/int 在 pcall_native 落点内执行。x 是调用方 X509Ptr 的借用
// （落点保证不穿透 C++ 异常，调用方的属主在返回后释放）。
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
    if (api->pending(vm))
        return -1;
    api->dict_set(vm, d, api->new_str(vm, "issuer", 6), api->new_str(vm, i ? i : "", i ? strlen(i) : 0));
    if (api->pending(vm))
        return -1;
    api->dict_set(vm, d, api->new_str(vm, "version", 7), api->new_int(vm, g.X509_get_version(x) + 1));
    if (api->pending(vm))
        return -1;
    api->dict_set(vm, d, api->new_str(vm, "notBefore", 9), time_str(api, vm, g.X509_get0_notBefore(x)));
    if (api->pending(vm))
        return -1;
    api->dict_set(vm, d, api->new_str(vm, "notAfter", 8), time_str(api, vm, g.X509_get0_notAfter(x)));
    if (api->pending(vm))
        return -1;
    r->out = d;
    return 0;
}

static pyl_value ssl_get_peer_cert(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    SslObj &so = *static_cast<SslObj *>(user);
    int binary = 0;
    (void)ab;
    (void)kw;
    if (nargs >= 1) {
        int ok = 0;
        binary = (int)api->as_int(vm, api->arg(vm, 0), &ok);
    }
    g.ERR_clear_error();
    X509Ptr x(g.SSL_get1_peer_certificate(so.ssl.get())); // 属主：所有出口 X509_free
    if (!x)
        return pair(api, vm, PYL_NONE, 0);
    if (binary) {
        int len = g.i2d_X509(x.get(), NULL);
        if (len > 0) {
            void *out_p = NULL;
            pyl_value b = api->new_bytes_uninit(vm, (size_t)len, &out_p);
            if (api->pending(vm))
                return PYL_UNDEF;
            if (b != PYL_UNDEF && out_p) {
                unsigned char *p = static_cast<unsigned char *>(out_p);
                int n2 = g.i2d_X509(x.get(), &p);
                if (n2 != len) { // 第二次编码失败/长度变化：不得返回未初始化堆内存（M22）
                    volatile unsigned char *vp = static_cast<unsigned char *>(out_p);
                    for (int zi = 0; zi < len; zi++)
                        vp[zi] = 0;
                    return pair(api, vm, PYL_NONE, 1);
                }
                return pair(api, vm, b, 0);
            }
        }
        return pair(api, vm, PYL_NONE, 1);
    } else {
        CertDictReq r{api, x.get(), PYL_NONE};
        pyl_value e = PYL_NONE;
        if (api->pcall_native(vm, cert_dict_cb, &r, &e)) {
            api->raise_value(vm, e);
            return PYL_UNDEF;
        }
        return pair(api, vm, r.out, 0);
    }
}

static pyl_value ssl_version(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const char *s = g.SSL_get_version(static_cast<SslObj *>(user)->ssl.get());
    (void)ab;
    (void)nargs;
    (void)kw;
    return s ? api->new_str(vm, s, strlen(s)) : PYL_NONE;
}

static pyl_value ssl_cipher(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const SSL_CIPHER *c = g.SSL_get_current_cipher(static_cast<SslObj *>(user)->ssl.get());
    pyl_value l;
    int bits = 0;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!c)
        return pair(api, vm, PYL_NONE, 0);
    bits = g.SSL_CIPHER_get_bits(c, NULL);
    l = api->new_list_n(vm, 3);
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
    g.SSL_get0_alpn_selected(static_cast<SslObj *>(user)->ssl.get(), &data, &len);
    if (!data || len == 0)
        return PYL_NONE;
    return api->new_str(vm, (const char *)data, len);
}

static pyl_value ssl_pending(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    return api->new_int(vm, g.SSL_pending(static_cast<SslObj *>(user)->ssl.get()));
}

static pyl_value ssl_verify_result(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    return api->new_int(vm, g.SSL_get_verify_result(static_cast<SslObj *>(user)->ssl.get()));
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

// GC 回收钩子：对象由 unique_ptr 建出、建盒成功即移交宿主，这里即属主析构（~SslObj 释放 SSL）。
static void s_free(void *self) { delete static_cast<SslObj *>(self); }

static const pyl_obj_hooks SSL_HOOKS = {sizeof(pyl_obj_hooks), "ssl.SSLObject", s_getattr, NULL, s_free};

// ---------------------------------------------------------------- CTX 方法

static pyl_value ctx_load_cert(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    CtxObj &co = *static_cast<CtxObj *>(user);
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
    ok = g.SSL_CTX_use_certificate_chain_file(co.ctx.get(), cert) == 1;
    if (ok)
        ok = g.SSL_CTX_use_PrivateKey_file(co.ctx.get(), key[0] ? key : cert, 1) == 1;
    if (ok)
        ok = g.SSL_CTX_check_private_key(co.ctx.get()) == 1;
    return pair_msg(api, vm, ok);
}

static pyl_value ctx_load_verify(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    CtxObj &co = *static_cast<CtxObj *>(user);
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
    ok = 1;
    if (cafile[0] || capath[0]) {
        ok = g.SSL_CTX_load_verify_locations(co.ctx.get(), cafile[0] ? cafile : NULL, capath[0] ? capath : NULL) == 1;
    }
    if (ok && nargs >= 3) {
        pyl_value cadata = api->arg(vm, 2);
        int ctype = api->type(vm, cadata);
        if (ctype != PYL_T_NONE) {
            X509_STORE *store = g.SSL_CTX_get_cert_store(co.ctx.get());
            if (!store) {
                ok = 0;
            } else if (ctype == PYL_T_STR) {
                size_t len = 0;
                const char *pem = api->str_data(vm, cadata, &len);
                if (!pem || len == 0 || len > (size_t)INT_MAX) {
                    ok = 0;
                } else {
                    BioPtr bio(g.BIO_new_mem_buf(pem, (int)len));
                    if (!bio) {
                        ok = 0;
                    } else {
                        int added = 0;
                        for (;;) {
                            X509Ptr x(g.PEM_read_bio_X509(bio.get(), NULL, NULL, NULL));
                            if (!x)
                                break;
                            if (g.X509_STORE_add_cert(store, x.get()) == 1) {
                                added++;
                            } else {
                                unsigned long err = g.ERR_get_error();
                                // X509_R_CERT_ALREADY_IN_HASH_TABLE == 101 (OpenSSL 3.x)
                                if ((err & 0xFFFu) == 101u)
                                    added++;
                                else {
                                    ok = 0;
                                    break;
                                }
                            }
                        }
                        if (ok && added == 0)
                            ok = 0;
                    }
                }
            } else if (ctype == PYL_T_BYTES) {
                size_t len = 0;
                const unsigned char *der = (const unsigned char *)api->bytes_data(vm, cadata, &len);
                if (!der || len == 0 || len > (size_t)LONG_MAX) {
                    ok = 0;
                } else {
                    const unsigned char *p = der;
                    const unsigned char *end = der + len;
                    int added = 0;
                    while (p < end) {
                        X509Ptr x(g.d2i_X509(NULL, &p, (long)(end - p)));
                        if (!x) {
                            ok = 0;
                            break;
                        }
                        if (g.X509_STORE_add_cert(store, x.get()) == 1) {
                            added++;
                        } else {
                            unsigned long err = g.ERR_get_error();
                            if ((err & 0xFFFu) == 101u)
                                added++;
                            else {
                                ok = 0;
                                break;
                            }
                        }
                    }
                    if (ok && added == 0)
                        ok = 0;
                }
            } else {
                api->raise(vm, "_ssl: cadata should be an ASCII str or bytes");
                return PYL_UNDEF;
            }
        }
    }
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
    return pair_msg(api, vm, g.SSL_CTX_set_default_verify_paths(static_cast<CtxObj *>(user)->ctx.get()) == 1);
}

#ifdef _WIN32
// 系统证书存储句柄守卫：析构 CertCloseStore（空句柄不操作）。
struct CertStoreGuard {
    HCERTSTORE h;
    explicit CertStoreGuard(HCERTSTORE store) : h(store) {}
    ~CertStoreGuard() {
        if (h)
            CertCloseStore(h, 0);
    }
    CertStoreGuard(const CertStoreGuard &) = delete;
    CertStoreGuard &operator=(const CertStoreGuard &) = delete;
};
#endif

static pyl_value ctx_load_default_certs(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) {
    CtxObj &co = *static_cast<CtxObj *>(user);
    X509_STORE *store; // 借用 ctx 的证书存储（不拥有）
    int added = 0;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!g.ok)
        return pair_msg(api, vm, 0);
    store = g.SSL_CTX_get_cert_store(co.ctx.get());
    if (!store)
        return pair_msg(api, vm, 0);
#ifdef _WIN32
    {
        const wchar_t *names[2] = {L"ROOT", L"CA"};
        int k;
        for (k = 0; k < 2; k++) {
            // h 由守卫关闭；c 的生存期由 CertEnumCertificatesInStore 管理（每次枚举释放上一枚，
            // 返回 NULL 时释放最后一枚）。
            CertStoreGuard guard{CertOpenSystemStoreW(0, names[k])};
            PCCERT_CONTEXT c = NULL;
            if (!guard.h)
                continue;
            while ((c = CertEnumCertificatesInStore(guard.h, c)) != NULL) {
                // 过滤已禁用/非 ServerAuth 证书（ROOT/CA 存储可能含禁用 CTL 项或无关用途 EKU）。
                if (!win_cert_server_auth_ok(c))
                    continue;
                const unsigned char *p = c->pbCertEncoded;
                X509Ptr x(g.d2i_X509(NULL, &p, (long)c->cbCertEncoded)); // 属主：本轮迭代末 X509_free
                if (x) {
                    if (g.X509_STORE_add_cert(store, x.get()) == 1)
                        added++;
                    else
                        g.ERR_clear_error();
                }
            }
        }
    }
#else
    added = g.SSL_CTX_set_default_verify_paths(co.ctx.get()) == 1;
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
    CtxObj &co = *static_cast<CtxObj *>(user);
    co.verify_mode = (int)mode;
    if (g.ok)
        g.SSL_CTX_set_verify(co.ctx.get(), (int)mode, NULL);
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
    if (g.ok && g.SSL_CTX_ctrl(static_cast<CtxObj *>(user)->ctx.get(), which, (long)v, NULL) != 1) {
        api->raise(vm, "_ssl: invalid protocol version");
        return PYL_UNDEF;
    }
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
    if (!g.ok || buf[0] == '\0')
        return pair_msg(api, vm, 0);
    g.ERR_clear_error();
    // TLS 1.3 套件只能经 set_ciphersuites 设置；纯 TLS1.3 套件串时 set_cipher_list 会失败，
    // 旧实现因此把合法配置当失败并遗留错误队列（M22）
    {
        int ok12 = g.SSL_CTX_set_cipher_list(static_cast<CtxObj *>(user)->ctx.get(), buf) == 1;
        int ok13 = 0;
        if (g.SSL_CTX_set_ciphersuites)
            ok13 = g.SSL_CTX_set_ciphersuites(static_cast<CtxObj *>(user)->ctx.get(), buf) == 1;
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
        g.SSL_CTX_set_alpn_protos(static_cast<CtxObj *>(user)->ctx.get(), (const unsigned char *)(p ? p : ""), (unsigned)n) == 0);
}

static pyl_value ctx_check_key(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!g.ok)
        return api->new_int(vm, 0);
    return api->new_int(vm, g.SSL_CTX_check_private_key(static_cast<CtxObj *>(user)->ctx.get()) == 1);
}

static pyl_value ctx_wrap_socket(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    CtxObj &co = *static_cast<CtxObj *>(user);
    int64_t fd = -1, server_side = 0;
    char host[256];
    int check_host = 0;
    (void)ab;
    (void)kw;
    if (!g.ok) {
        pyl_value l = api->new_list_n(vm, 3);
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
    if (fd < 0 || fd > (int64_t)INT_MAX) {
        api->raise(vm, "_ssl: fd out of range");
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
    // SSL 句柄由属主持有：移交 SslObj 之前的每个失败出口都自动 SSL_free。
    SslPtr ssl(g.SSL_new(co.ctx.get()));
    if (!ssl) {
        pyl_value l = api->new_list_n(vm, 3);
        api->list_push(vm, l, PYL_NONE);
        api->list_push(vm, l, api->new_int(vm, 1));
        api->list_push(vm, l, api->new_str(vm, "SSL_new failed", 14));
        return l;
    }
    if (g.SSL_set_fd(ssl.get(), (int)fd) != 1) {
        api->raise(vm, "_ssl: SSL_set_fd failed");
        return PYL_UNDEF;
    }
    if (!server_side && host[0]) {
        if (!host_is_ip_literal(host)) {
            if (g.SSL_ctrl(ssl.get(), SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, (void *)host) != 1) {
                api->raise(vm, "_ssl: cannot set SNI hostname");
                return PYL_UNDEF;
            }
            if (check_host && g.SSL_set1_host(ssl.get(), host) != 1) {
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
            X509_VERIFY_PARAM *param = g.SSL_get0_param ? g.SSL_get0_param(ssl.get()) : NULL; // 借用 ssl 的参数
            if (!param || !g.X509_VERIFY_PARAM_set1_ip_asc || g.X509_VERIFY_PARAM_set1_ip_asc(param, iph) != 1) {
                api->raise(vm, "_ssl: cannot set IP address for verification");
                return PYL_UNDEF;
            }
        }
    }
    // 对象 OOM 走非抛出路径（本模块错误协议：pending + 返回哨兵）。
    std::unique_ptr<SslObj> so(new (std::nothrow) SslObj());
    if (!so) {
        api->raise(vm, "_ssl: out of memory");
        return PYL_UNDEF;
    }
    so->ssl = std::move(ssl);
    so->fd = (int)fd;
    so->server_side = server_side ? 1 : 0;
    // 先建盒（失败时 so 连同 SSL 由属主析构回收，不泄漏）；盒是句柄（本身是根），再建返回列表。
    pyl_value obj;
    if (pylua::new_object_protected(api, vm, &SSL_HOOKS, so, &obj))
        return PYL_UNDEF;
    pyl_value l = api->new_list_n(vm, 3);
    api->list_push(vm, l, obj);
    api->list_push(vm, l, api->new_int(vm, 0));
    api->list_push(vm, l, api->new_str(vm, "", 0));
    return l;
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
        return api->new_int(vm, static_cast<CtxObj *>(self)->verify_mode);
    *err = 1;
    return PYL_NONE;
}

// GC 回收钩子：对象由 unique_ptr 建出、建盒成功即移交宿主，这里即属主析构（~CtxObj 释放 SSL_CTX）。
static void ctx_free(void *self) { delete static_cast<CtxObj *>(self); }

static const pyl_obj_hooks CTX_HOOKS = {sizeof(pyl_obj_hooks), "ssl.SSLContext", ctx_getattr, NULL, ctx_free};

static pyl_value f_ctx_new(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    int64_t server = 0;
    const SSL_METHOD *m;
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
    SslCtxPtr ctx(g.SSL_CTX_new(m)); // 属主：移交 CtxObj 之前的出口都自动 SSL_CTX_free
    if (!ctx) {
        if (!ctx)
            api->raise(vm, "_ssl: SSL_CTX_new failed");
        return PYL_UNDEF;
    }
    // 对象 OOM 走非抛出路径（本模块错误协议：pending + 返回哨兵）。
    std::unique_ptr<CtxObj> co(new (std::nothrow) CtxObj());
    if (!co) {
        api->raise(vm, "_ssl: out of memory");
        return PYL_UNDEF;
    }
    if (g.SSL_CTX_ctrl)
        g.SSL_CTX_ctrl(ctx.get(), SSL_CTRL_MODE, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER, NULL);
    co->ctx = std::move(ctx);
    pyl_value box;
    return pylua::new_object_protected(api, vm, &CTX_HOOKS, co, &box) ? PYL_UNDEF : box;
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
    void *out_p = NULL;
    pyl_value b = api->new_bytes_uninit(vm, (size_t)n, &out_p);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (b == PYL_UNDEF || (n > 0 && !out_p)) {
        api->raise(vm, "_ssl: out of memory");
        return PYL_UNDEF;
    }
    unsigned char dummy = 0;
    if (g.RAND_bytes(out_p ? static_cast<unsigned char *>(out_p) : &dummy, (int)n) != 1) {
        if (out_p && n > 0) {
            volatile unsigned char *vp = static_cast<unsigned char *>(out_p);
            for (int64_t zi = 0; zi < n; zi++)
                vp[zi] = 0;
        }
        api->raise(vm, "_ssl: RAND_bytes failed");
        return PYL_UNDEF;
    }
    l = api->new_list_n(vm, 2);
    api->list_push(vm, l, b);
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

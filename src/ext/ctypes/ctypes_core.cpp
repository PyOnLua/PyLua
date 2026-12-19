// ctypes_core.cpp — _ctypes.pil：ctypes 二进制接口底座
// 分层契约（裁定：外置 .pil + 脚本前端 stdlib/ctypes.pyl）：- 脚本层承载全部形状层（c_* 类族/CDLL/Structure/property
// 注入/懒布局/ CFUNCTYPE 工厂）——本插件不出建类；- 数据面全走整数地址（addr/kind/offset）：盒（缓冲盒/类型盒）只作 GC
// keepalive 锚（hooks 仅挂 free），脚本层在实例属性上持盒保活；- 类型规约 "spec"：0..12 = 原始 kind 码；≥0x10000 =
// CtType 地址（用户态地址恒 ≥64KB，判据无歧义）。嵌套 struct 字段在 kinds 列表里同此表示；- GC 契约（ABI v9 句柄）：盒
// self 禁持 pyl_value——keepalive 一律脚本侧属性持有；API 返回值是句柄（本身即根），长循环每 N 次调 api->gc_poll；-
// 回调仅 VM 线程内。kind 码（脚本层 ctypes.pyl 共享同值常量）：K_VOID=0 K_I8=1 K_U8=2 K_I16=3 K_U16=4 K_I32=5 K_U32=6
// K_I64=7 K_U64=8 K_F32=9 K_F64=10 K_PTR=11 K_CP=12（c_char_p）底座：libffi 3.4.8
// vendored（third_party/libffi；构建接线见 build.sh）。🔴 两条实证纪律：小返回类型 rvalue 一律 8
// 字节暂存后窄化；dlmalloc 不独立编译。
#include "host/pylua_ext.h"

#include <ffi.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <pthread.h>
#endif

// 可选 ABI 版本探测符号（v2 表编译；宿主门放行 plugin ≤ host）
extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

// ---------------- kind 码 ----
enum {
    K_VOID = 0,
    K_I8,
    K_U8,
    K_I16,
    K_U16,
    K_I32,
    K_U32,
    K_I64,
    K_U64,
    K_F32,
    K_F64,
    K_PTR,
    K_CP,
    K_WCHAR,
    K_WCP,
};

// wchar 转码器前置声明（定义见文件尾 wchar 族段；编组点散布全文件）
static int64_t ct_utf8_to_wchar(const char *s, size_t n, wchar_t *out, size_t cap);
static char *ct_wchar_to_utf8(const wchar_t *w, int64_t len, size_t *out_n);
static int64_t ct_wstrlen(const wchar_t *w, int64_t cap);
#define CT_TYPE_ADDR_MIN 0x10000 // spec ≥ 此值 = CtType 地址（用户态地址恒 ≥64KB）

static ffi_type *ct_prim_ffi(int kind) {
    switch (kind) {
    case K_I8:
        return &ffi_type_sint8;
    case K_U8:
        return &ffi_type_uint8;
    case K_I16:
        return &ffi_type_sint16;
    case K_U16:
        return &ffi_type_uint16;
    case K_I32:
        return &ffi_type_sint32;
    case K_U32:
        return &ffi_type_uint32;
    case K_I64:
        return &ffi_type_sint64;
    case K_U64:
        return &ffi_type_uint64;
    case K_F32:
        return &ffi_type_float;
    case K_F64:
        return &ffi_type_double;
    case K_PTR:
    case K_CP:
        return &ffi_type_pointer;
    case K_WCHAR:
        return sizeof(wchar_t) == 2 ? &ffi_type_uint16 : &ffi_type_uint32;
    case K_WCP:
        return &ffi_type_pointer;
    default:
        return NULL;
    }
}

// ---------------- T_PLUGIN 盒（keepalive 锚；数据面走整数地址） ----
typedef struct {
    unsigned char *data;
    uint32_t size;
} CtBuf;

static void ct_buf_free(void *self) {
    CtBuf *b = (CtBuf *)self;
    free(b->data);
    free(b);
}

static const pyl_obj_hooks g_buf_hooks = {
    sizeof(g_buf_hooks), "ctypes.buffer", NULL, NULL, ct_buf_free, 0, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

// 类型盒：ffi_type + 自有 elements 数组（struct/union 复合类型）。
typedef struct {
    ffi_type ft;         // type=FFI_TYPE_STRUCT
    ffi_type **elements; // 自有 malloc（末元素 NULL）
} CtType;

static void ct_type_free(void *self) {
    CtType *t = (CtType *)self;
    free(t->elements);
    free(t);
}

static const pyl_obj_hooks g_type_hooks = {
    sizeof(g_type_hooks),
    "ctypes.ctype",
    NULL,
    NULL,
    ct_type_free,
    0,
    0,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

// spec → ffi_type（原始 kind 或 CtType 地址）
static ffi_type *ct_spec_ffi(int64_t spec) {
    if (spec >= CT_TYPE_ADDR_MIN)
        return &((CtType *)(uintptr_t)spec)->ft;
    return ct_prim_ffi((int)spec);
}

// ---------------- per-VM 状态（ABI v4 状态槽；随 VM 销毁） ----------------
// 存活契约：import .pil 必注册 vm.modules → 模块值恒有根（del sys.modules['_ctypes'] 边缘形态不支持）。
// 状态只由所属 VM 线程访问，无需锁；状态析构在 VM 的 GC 对象全清之后（free 钩子仍可用本状态）。
#define CT_MAX_LIBS 256

// ffi_cif 签名缓存（f_call_function 热路径）：只缓存全标量签名（struct/array 的 ffi_type 属于
// GC 盒，缓存裸指针会悬垂）。ffi_cif 内含指向 at[] 的指针，故 at/kinds 与 cif 同放定长条目，
// 条目数组固定不搬；直接映射 8 槽，冲突即重建（调用方签名交替的极端场景退化为旧行为）。
#define CT_CIF_CACHE_N 8
typedef struct CtCifEnt {
    uint64_t hash; // 0 = 空
    uint32_t n;
    int32_t nfixed;
    int64_t rspec;
    int64_t kinds[64];
    ffi_type *at[65];
    ffi_cif cif;
} CtCifEnt;

typedef struct {
    const struct pyl_ApiV1 *api; // 析构期释放 clo_roots 持久句柄
    pyl_vm *vm;
    pyl_value clo_roots;
    uint32_t *clo_free;
    uint32_t clo_free_n;
    uint32_t clo_free_cap;
    uint32_t clo_free_dirty; // [dirty,n) 是"根表条目尚未清"的空闲槽（每槽只清一次）
    void *dead_clos;         // 盒已回收但仍在 ffi_call 窗内的闭包（回调可能再被 C 调用）
    int c_call_depth;        // f_call_function 的 ffi_call 嵌套深度
    void *libs[CT_MAX_LIBS]; // 本 VM 的目标库句柄表（按句柄去重；库永不 dlclose）
    int nlibs;
    CtCifEnt *cif_cache; // 懒分配（calloc），ct_state_free 释放
} CtState;

static CtCifEnt *ct_cif_cache(CtState *st) {
    if (!st)
        return NULL;
    if (!st->cif_cache)
        st->cif_cache = (CtCifEnt *)calloc(CT_CIF_CACHE_N, sizeof(CtCifEnt));
    return st->cif_cache;
}
static uint64_t ct_cif_hash(const int64_t *ks, uint32_t n, int64_t rspec, int32_t nfixed) {
    uint64_t h = 1469598103934665603ull;
    h = (h ^ (uint64_t)n) * 1099511628211ull;
    h = (h ^ (uint64_t)(uint32_t)nfixed) * 1099511628211ull;
    h = (h ^ (uint64_t)rspec) * 1099511628211ull;
    for (uint32_t i = 0; i < n; i++)
        h = (h ^ (uint64_t)ks[i]) * 1099511628211ull;
    return h ? h : 1;
}

static const char ct_state_key = 0; // 状态槽 key（地址身份）

static CtState *ct_state(const pyl_ApiV1 *api, pyl_vm *vm) { return (CtState *)api->vm_state_get(vm, &ct_state_key); }
static void ct_clo_drain_dead(CtState *st); // 定义在 CtClo 段（ffi_call 窗出口回收延迟闭包）

static void ct_state_free(void *p) {
    CtState *st = (CtState *)p;
    if (!st)
        return;
    // ffi_call 窗内延迟释放的闭包：VM 析构时 c_call_depth 必为 0，先排空再释放状态，
    // 否则这些 CtClo + ffi_closure 永久泄漏（它们已不在 GC 盒里，没人再调 free 钩子）。
    ct_clo_drain_dead(st);
    // clo_roots 由 handle_retain_slot 升级为持久句柄（refs=1）：本模块只在 VM 生命周期内
    // 持有它，析构时必须配对 release。状态回调先于 abi_handles_destroy 执行，表仍有效。
    if (st->api && st->vm && st->clo_roots != PYL_NONE && st->clo_roots != 0)
        st->api->handle_release(st->vm, st->clo_roots);
    free(st->cif_cache);
    free(st->clo_free);
    free(st);
}

static void *ct_lib_open(const char *path, char *err, size_t errcap) {
    // 句柄去重交 OS loader（同路径 LoadLibrary/dlopen 返同句柄 + 引用计数）
#ifdef _WIN32
    wchar_t w[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 1023);
    if (n <= 0) {
        snprintf(err, errcap, "invalid path encoding");
        return NULL;
    }
    w[n] = 0;
    HMODULE h = LoadLibraryW(w);
    if (!h) {
        DWORD e = GetLastError();
        const char *why = "unknown error";
        if (e == 126)
            why = "module not found";
        else if (e == 127)
            why = "procedure not found";
        else if (e == 193)
            why = "not a valid Win32 application";
        snprintf(err, errcap, "%s (GetLastError=%lu)", why, (unsigned long)e);
        return NULL;
    }
    return (void *)h;
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        snprintf(err, errcap, "%s", dlerror());
        return NULL;
    }
    return h;
#endif
}

static void ct_lib_close(void *h) {
    if (!h)
        return;
#ifdef _WIN32
    FreeLibrary((HMODULE)h);
#else
    dlclose(h);
#endif
}

static void *ct_lib_sym(CtState *st, int handle, const char *name) {
    if (!st || handle < 0 || handle >= st->nlibs)
        return NULL;
    void *h = st->libs[handle];
    if (!h)
        return NULL;
#ifdef _WIN32
    return (void *)GetProcAddress((HMODULE)h, name);
#else
    return dlsym(h, name);
#endif
}

// ---------------- 闭包根空闲槽（per-VM 状态内） ----------------
static void ct_clo_free_push(CtState *st, uint32_t slot) {
    if (!st)
        return;
    if (st->clo_free_n == st->clo_free_cap) {
        uint32_t ncap = st->clo_free_cap ? st->clo_free_cap * 2 : 16;
        uint32_t *p = (uint32_t *)realloc(st->clo_free, (size_t)ncap * sizeof(uint32_t));
        if (!p)
            return; // 分配失败仅损失槽位复用，不影响正确性
        st->clo_free = p;
        st->clo_free_cap = ncap;
    }
    st->clo_free[st->clo_free_n++] = slot;
}

static int ct_clo_free_pop(CtState *st, uint32_t *out_slot) {
    if (!st || st->clo_free_n == 0)
        return 0;
    *out_slot = st->clo_free[--st->clo_free_n];
    if (st->clo_free_dirty > st->clo_free_n)
        st->clo_free_dirty = st->clo_free_n;
    return 1;
}

// make_struct 的半成品释放（t 还没交给盒子时用；offs 可空）
static void ct_free_type(CtType *t, size_t *offs) {
    if (t)
        free(t->elements);
    free(offs);
    free(t);
}

// new_object 的受保护包装：建盒本身走 gc_alloc，OOM 会抛异常。若直接调用，调用方手里
// 刚 malloc 的 CtBuf/CtType/CtClo 会永久泄漏。失败时先跑 on_fail（就是各 hooks 的 free）
// 再原样重抛，成功则所有权移交 GC 盒。
typedef struct {
    const pyl_ApiV1 *api;
    const pyl_obj_hooks *h;
    void *self;
    pyl_value box;
} CtNewObjCtx;
static int ct_new_obj_cb(pyl_vm *vm, void *ud) {
    CtNewObjCtx *x = (CtNewObjCtx *)ud;
    x->box = x->api->new_object(vm, x->h, x->self);
    return 0;
}
static pyl_value ct_new_obj_protected(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks *h, void *self,
                                      void (*on_fail)(void *), void *fail_ud) {
    CtNewObjCtx x = {api, h, self, PYL_NONE};
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, ct_new_obj_cb, &x, &e)) {
        if (on_fail)
            on_fail(fail_ud);
        api->raise_value(vm, e);
        return PYL_UNDEF; // C 帧正常返回；pending 由 ext 边界重抛
    }
    return x.box;
}

// new_str 受保护：转码缓冲跨 new_str 的 OOM 异常时先释放再重抛
typedef struct {
    const pyl_ApiV1 *api;
    const char *p;
    size_t n;
    pyl_value out;
} CtStrReq;
static int ct_str_cb(pyl_vm *vm, void *ud) {
    CtStrReq *r = (CtStrReq *)ud;
    r->out = r->api->new_str(vm, r->p, r->n);
    return 0;
}
static pyl_value ct_new_str_protected(const pyl_ApiV1 *api, pyl_vm *vm, const char *p, size_t n,
                                      void (*on_fail)(void *), void *fail_ud) {
    CtStrReq r = {api, p, n, PYL_NONE};
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, ct_str_cb, &r, &e)) {
        if (on_fail)
            on_fail(fail_ud);
        api->raise_value(vm, e);
        return PYL_UNDEF; // C 帧正常返回；pending 由 ext 边界重抛
    }
    return r.out;
}

// ArgumentError 抛出（脚本层在模块上回挂 ArgumentError 类后生效；缺失回落 RuntimeError）
static void ct_raise_arg(const pyl_ApiV1 *api, pyl_vm *vm, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    CtState *st = ct_state(api, vm);
    (void)st;
    if (st) { // 模块值不缓存（sys.modules 可能被移除）：按限定名现查回挂的 ArgumentError
        int err = 0;
        pyl_value cls = api->find_global(vm, "_ctypes", "ArgumentError", &err);
        if (!err && api->type(vm, cls) == PYL_T_TYPE) {
            pyl_value sarg = api->new_str(vm, msg, strlen(msg));
            pyl_value cargs[1] = {sarg};
            int cerr = 0;
            pyl_value exc = api->pcall(vm, cls, cargs, 1, &cerr);
            if (!cerr) {
                api->raise_value(vm, exc);
                return; // 调用方用 api->pending(vm) 早退
            }
        }
    }
    api->raise(vm, "ctypes argument error: %s", msg); // 回落 RuntimeError
}

// ---------------- 小工具 ----
static int64_t ct_arg_int(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *who) {
    int ok = 0;
    int64_t x = api->as_int(vm, api->arg(vm, i), &ok);
    if (!ok) {
        api->raise(vm, "%s: arg %d expected int", who, i);
        return 0;
    }
    return x;
}

// 数值域检查 + 写入（按 kind）。0 = 成功，-1 = 已登记 pending（ArgumentError）。
#define CT_STORE_FAIL(...)                                                                                             \
    do {                                                                                                               \
        ct_raise_arg(api, vm, __VA_ARGS__);                                                                            \
        return -1;                                                                                                     \
    } while (0)
static int ct_store_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int kind, void *dst, const char *who) {
    int ok = 0;
    if (kind == K_U64) {
        uint64_t u = api->as_int_u64(vm, v, &ok);
        if (!ok)
            CT_STORE_FAIL("%s: expected uint64", who);
        *(uint64_t *)dst = u;
        return 0;
    }
    if (kind == K_PTR || kind == K_CP) {
        // 指针域必须先走宽读：>INT64_MAX 的高位地址在 as_int 就被拒（旧版 u64 回退是死代码）；
        // 负值按二补码（as_int_u64 只收正域），与 CPython PyLong_AsVoidPtr 口径一致。
        int64_t xs = api->as_int(vm, v, &ok);
        if (ok) {
            *(uintptr_t *)dst = (uintptr_t)xs;
            return 0;
        }
        ok = 0;
        uint64_t u = api->as_int_u64(vm, v, &ok);
        if (!ok)
            CT_STORE_FAIL("%s: bad pointer value", who);
        *(uintptr_t *)dst = (uintptr_t)u;
        return 0;
    }
    int64_t x = api->as_int(vm, v, &ok);
    if (!ok)
        CT_STORE_FAIL("%s: expected int", who);
    switch (kind) {
    case K_I8:
        if (x < -128 || x > 127)
            CT_STORE_FAIL("%s: int8 overflow %lld", who, (long long)x);
        *(int8_t *)dst = (int8_t)x;
        break;
    case K_U8:
        if (x < 0 || x > 255)
            CT_STORE_FAIL("%s: uint8 overflow %lld", who, (long long)x);
        *(uint8_t *)dst = (uint8_t)x;
        break;
    case K_I16:
        if (x < -32768 || x > 32767)
            CT_STORE_FAIL("%s: int16 overflow %lld", who, (long long)x);
        *(int16_t *)dst = (int16_t)x;
        break;
    case K_U16:
        if (x < 0 || x > 65535)
            CT_STORE_FAIL("%s: uint16 overflow %lld", who, (long long)x);
        *(uint16_t *)dst = (uint16_t)x;
        break;
    case K_I32:
        if (x < INT32_MIN || x > INT32_MAX)
            CT_STORE_FAIL("%s: int32 overflow %lld", who, (long long)x);
        *(int32_t *)dst = (int32_t)x;
        break;
    case K_U32:
        if (x < 0 || x > (int64_t)UINT32_MAX)
            CT_STORE_FAIL("%s: uint32 overflow %lld", who, (long long)x);
        *(uint32_t *)dst = (uint32_t)x;
        break;
    case K_I64:
        *(int64_t *)dst = x;
        break;
    case K_WCHAR: {
        // 单码元（Win=16bit / POSIX=32bit 无符号域）
        if (x < 0)
            CT_STORE_FAIL("%s: wchar unit overflow %lld", who, (long long)x);
        if (sizeof(wchar_t) == 2) {
            if (x > 0xFFFF)
                CT_STORE_FAIL("%s: wchar unit overflow %lld", who, (long long)x);
            *(uint16_t *)dst = (uint16_t)x;
        } else {
            if (x > 0xFFFFFFFFll)
                CT_STORE_FAIL("%s: wchar unit overflow %lld", who, (long long)x);
            *(uint32_t *)dst = (uint32_t)x;
        }
        break;
    }
    default:
        CT_STORE_FAIL("%s: not an integer kind (%d)", who, kind);
    }
    return 0;
}
#undef CT_STORE_FAIL

static double ct_arg_float(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *who) {
    int ok = 0;
    double d = api->as_float(vm, v, &ok);
    if (!ok) {
        ct_raise_arg(api, vm, "%s: expected float", who);
        return 0.0; // 调用方用 api->pending(vm) 早退
    }
    return d;
}

// ---------------- 模块函数面 ----

// ffi_version → "libffi 3.4.8"
static pyl_value f_ffi_version(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    (void)vm;
    (void)api;
    return api->new_str(vm, "libffi 3.4.8", 12); // 长度原写 13：多带一个 NUL（'libffi 3.4.8\x00'）
}

// load_library(path) → int 句柄
static pyl_value f_load_library(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 1) {
        api->raise(vm, "load_library expects (path: str)");
        return PYL_UNDEF;
    }
    CtState *st = ct_state(api, vm);
    if (!st) {
        api->raise(vm, "load_library: _ctypes state missing");
        return PYL_UNDEF;
    }
    size_t n = 0;
    const char *path = api->str_data(vm, api->arg(vm, 0), &n);
    if (!path || n == 0 || n >= 1000 || memchr(path, 0, n)) {
        api->raise(vm, "load_library: bad path");
        return PYL_UNDEF;
    }
    char pbuf[1024];
    memcpy(pbuf, path, n);
    pbuf[n] = 0;
    char err[192] = {0};
    void *h = ct_lib_open(pbuf, err, sizeof err);
    if (!h) {
        char msg[320];
        snprintf(msg, sizeof msg, "could not load library '%s': %s", pbuf, err);
        api->raise(vm, "%s", msg);
        return PYL_UNDEF;
    }
    // 本 VM 库表按句柄去重：OS loader 对同路径返同句柄，这里要把多取的那次引用还掉
    for (int i = 0; i < st->nlibs; i++) {
        if (st->libs[i] == h) {
            ct_lib_close(h);
            return api->new_int(vm, i);
        }
    }
    if (st->nlibs >= CT_MAX_LIBS) {
        ct_lib_close(h);
        api->raise(vm, "load_library: too many libraries");
        return PYL_UNDEF;
    }
    int idx = st->nlibs;
    st->libs[st->nlibs++] = h;
    return api->new_int(vm, idx);
}

// find_symbol(handle:int, name:str) → int 地址
static pyl_value f_find_symbol(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 2) {
        api->raise(vm, "find_symbol expects (handle: int, name: str)");
        return PYL_UNDEF;
    }
    int64_t h = ct_arg_int(api, vm, 0, "find_symbol");
    if (api->pending(vm))
        return PYL_UNDEF;
    size_t n = 0;
    const char *name = api->str_data(vm, api->arg(vm, 1), &n);
    if (!name || n == 0 || n >= 256 || memchr(name, 0, n)) {
        api->raise(vm, "find_symbol: bad arguments");
        return PYL_UNDEF;
    }
    char nbuf[256];
    memcpy(nbuf, name, n);
    nbuf[n] = 0;
    void *sym = ct_lib_sym(ct_state(api, vm), (int)h, nbuf);
    if (!sym) {
        api->raise(vm, "undefined symbol '%s' (handle %lld)", nbuf, (long long)h);
        return PYL_UNDEF;
    }
    return api->new_int_u64(vm, (uint64_t)(uintptr_t)sym);
}

// make_buffer(size:int) → [box, addr]（盒 = keepalive 锚；数据面用 addr）
static pyl_value f_make_buffer(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 1) {
        api->raise(vm, "make_buffer expects (size: int)");
        return PYL_UNDEF;
    }
    int64_t sz = ct_arg_int(api, vm, 0, "make_buffer");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (sz < 0 || sz > (1 << 30)) {
        api->raise(vm, "make_buffer: bad size");
        return PYL_UNDEF;
    }
    CtBuf *b = (CtBuf *)malloc(sizeof(CtBuf));
    if (!b) {
        api->raise(vm, "make_buffer: out of memory");
        return PYL_UNDEF;
    }
    b->data = (unsigned char *)calloc(1, (size_t)sz + 8); // +8 尾垫（小返回 8B 写越界防护）
    if (!b->data) {
        free(b);
        api->raise(vm, "make_buffer: out of memory");
        return PYL_UNDEF;
    }
    b->size = (uint32_t)sz;
    pyl_value box = ct_new_obj_protected(api, vm, &g_buf_hooks, b, ct_buf_free, b);
    if (api->pending(vm))
        return PYL_UNDEF; // on_fail 已释放 b
    // box → new_list → list_push 之间只有分配、无 GC 安全点：建出即入结果列表
    pyl_value out = api->new_list(vm); // 零间隙交付（规则 a）
    api->list_push(vm, out, box);
    api->list_push(vm, out, api->new_int_u64(vm, (uint64_t)(uintptr_t)b->data));
    return out;
}

// make_struct 的受保护构造段：布局计算/offsets 列表/建盒全程可 OOM 长跳——
// 放在 pcall_native 里，失败由外层统一释放 t/offs（盒子已接管则交给 ct_type_free 钩子）。
typedef struct {
    const pyl_ApiV1 *api;
    pyl_vm *vm;
    CtType *t;
    size_t *offs;
    int64_t n;
    int64_t want_size;
    int64_t want_align;
    pyl_value kinds;
    pyl_value offsets;
    int owns_t; // 1 = t 已交给盒子（含建盒失败时 on_fail 已释放）
    pyl_value out;
} MakeStructCtx;

static int make_struct_build(pyl_vm *vm, void *ud) {
    MakeStructCtx *c = (MakeStructCtx *)ud;
    const pyl_ApiV1 *api = c->api;
    int err = 0;
    for (int64_t i = 0; i < c->n; i++) {
        pyl_value kv = api->getitem(vm, c->kinds, api->new_int(vm, i), &err);
        if (err) {
            api->raise(vm, "make_struct: kinds read failed");
            return -1;
        }
        int kok = 0;
        int64_t k = api->as_int(vm, kv, &kok);
        if (!kok) {
            api->raise(vm, "make_struct: bad kind at %lld", (long long)i);
            return -1;
        }
        ffi_type *ft = ct_spec_ffi(k);
        if (!ft) {
            api->raise(vm, "make_struct: bad kind %lld", (long long)k);
            return -1;
        }
        c->t->elements[i] = ft;
    }
    c->t->elements[c->n] = NULL;

    ffi_status st = ffi_get_struct_offsets(FFI_DEFAULT_ABI, &c->t->ft, c->offs);
    if (st != FFI_OK) {
        api->raise(vm, "make_struct: libffi layout failed (%d)", (int)st);
        return -1;
    }
    if ((int64_t)c->t->ft.size != c->want_size || (int64_t)c->t->ft.alignment != c->want_align) {
        api->raise(vm, "make_struct: layout mismatch with C ABI (size %zu vs %lld, align %u vs %lld)", c->t->ft.size,
                   (long long)c->want_size, c->t->ft.alignment, (long long)c->want_align);
        return -1;
    }

    pyl_value ol = api->new_list(vm); // 句柄本身是根
    for (int64_t i = 0; i < c->n; i++) {
        if ((i & 1023) == 0)
            api->gc_poll(vm);
        pyl_value ov = api->getitem(vm, c->offsets, api->new_int(vm, i), &err);
        if (err) {
            api->raise(vm, "make_struct: offsets read failed");
            return -1;
        }
        int ook = 0;
        int64_t want = api->as_int(vm, ov, &ook);
        if (!ook || (int64_t)c->offs[i] != want) {
            ct_raise_arg(api, vm, "make_struct: field %lld offset %zu != expected %lld", (long long)i, c->offs[i],
                         (long long)want);
            return -1;
        }
        api->list_push(vm, ol, api->new_int(vm, (int64_t)c->offs[i]));
    }
    free(c->offs);
    c->offs = NULL;
    // 建盒失败时 ct_new_obj_protected 会先跑 ct_type_free(t)；先置 owns_t 避免外层二次释放。
    c->owns_t = 1;
    pyl_value box = ct_new_obj_protected(api, vm, &g_type_hooks, c->t, ct_type_free, c->t);
    if (api->pending(vm))
        return -1; // on_fail 已释放 c->t，勿再解引用
    // box → new_list → list_push 之间只有分配、无 GC 安全点：建出即入结果列表
    pyl_value out = api->new_list(vm);
    api->list_push(vm, out, box);
    api->list_push(vm, out, api->new_int_u64(vm, (uint64_t)(uintptr_t)c->t));
    api->list_push(vm, out, api->new_int(vm, (int64_t)c->t->ft.size));
    api->list_push(vm, out, api->new_int(vm, (int64_t)c->t->ft.alignment));
    api->list_push(vm, out, ol); // ol 经 out 持根
    c->out = out;
    return 0;
}

// make_struct(kinds:list, offsets:list, size:int, align:int) →[box, type_addr, ffi_size, ffi_align, ffi_offsets:list]
// kinds 元素：原始 kind 码（<0x10000）或嵌套类型地址（≥0x10000）。libffi 经 ffi_get_struct_offsets 计算 C 布局——offsets
// 与脚本期望逐项比对，不一致即抛（二进制接口兼容性防线：布局分歧立刻显形而非静默错位）。
static pyl_value f_make_struct(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 4) {
        api->raise(vm, "make_struct expects (kinds, offsets, size, align)");
        return PYL_UNDEF;
    }
    int64_t want_size = ct_arg_int(api, vm, 2, "make_struct");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t want_align = ct_arg_int(api, vm, 3, "make_struct");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t n = api->len(vm, api->arg(vm, 0), NULL);
    if (n < 0 || n > (1 << 20)) { // 与 _mk_array 上限一致
        api->raise(vm, "make_struct: bad field count");
        return PYL_UNDEF;
    }
    int64_t n2 = api->len(vm, api->arg(vm, 1), NULL);
    if (n != n2) {
        api->raise(vm, "make_struct: kinds/offs length mismatch");
        return PYL_UNDEF;
    }

    CtType *t = (CtType *)calloc(1, sizeof(CtType));
    if (!t) {
        api->raise(vm, "make_struct: out of memory");
        return PYL_UNDEF;
    }
    t->elements = (ffi_type **)calloc((size_t)n + 1, sizeof(ffi_type *));
    size_t *offs = (size_t *)calloc((size_t)n + 1, sizeof(size_t));
    if (!t->elements || !offs) {
        free(t->elements);
        free(offs);
        free(t);
        api->raise(vm, "make_struct: out of memory");
        return PYL_UNDEF;
    }
    t->ft.size = 0;
    t->ft.alignment = 0;
    t->ft.type = FFI_TYPE_STRUCT;
    t->ft.elements = t->elements;

    MakeStructCtx ctx = {api, vm, t, offs, n, want_size, want_align, api->arg(vm, 0), api->arg(vm, 1), 0, PYL_NONE};
    pyl_value exc = PYL_NONE;
    if (api->pcall_native(vm, make_struct_build, &ctx, &exc)) {
        if (!ctx.owns_t)
            ct_free_type(ctx.t, ctx.offs);
        api->raise_value(vm, exc);
        return PYL_UNDEF; // C 帧正常返回；pending 由 ext 边界重抛
    }
    return ctx.out;
}

// getfield(addr:int, offset:int, kind:int) → value
static pyl_value f_getfield(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 3) {
        api->raise(vm, "getfield expects (addr, offset, kind)");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "getfield");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t off = ct_arg_int(api, vm, 1, "getfield");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t kind = ct_arg_int(api, vm, 2, "getfield");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (addr == 0) {
        api->raise(vm, "getfield: null address");
        return PYL_UNDEF;
    }
    unsigned char *p = (unsigned char *)(uintptr_t)addr + off;
    switch (kind) {
    case K_I8:
        return api->new_int(vm, *(int8_t *)p);
    case K_U8:
        return api->new_int(vm, *(uint8_t *)p);
    case K_I16:
        return api->new_int(vm, *(int16_t *)p);
    case K_U16:
        return api->new_int(vm, *(uint16_t *)p);
    case K_I32:
        return api->new_int(vm, *(int32_t *)p);
    case K_U32:
        return api->new_int(vm, (int64_t)*(uint32_t *)p);
    case K_I64:
        return api->new_int(vm, *(int64_t *)p);
    case K_U64:
        return api->new_int_u64(vm, *(uint64_t *)p);
    case K_F32:
        return api->new_float((double)*(float *)p);
    case K_F64:
        return api->new_float(*(double *)p);
    case K_PTR:
        return api->new_int_u64(vm, (uint64_t)*(uintptr_t *)p);
    case K_CP: {
        const char *s = *(const char *const *)p;
        if (!s)
            return PYL_NONE;
        size_t n = strnlen(s, 1 << 20);
        return api->new_bytes(vm, s, n);
    }
    case K_WCHAR:
        return api->new_int(vm, (int64_t)(sizeof(wchar_t) == 2 ? *(uint16_t *)p : *(uint32_t *)p));
    case K_WCP: {
        const wchar_t *w = *(const wchar_t *const *)p;
        if (!w)
            return PYL_NONE;
        size_t un = 0;
        char *u = ct_wchar_to_utf8(w, ct_wstrlen(w, 1 << 20), &un);
        if (!u) {
            api->raise(vm, "getfield: out of memory");
            return PYL_UNDEF;
        }
        {
            pyl_value out = ct_new_str_protected(api, vm, u, un, free, u);
            if (api->pending(vm))
                return PYL_UNDEF; // on_fail 已释放 u
            free(u);
            return out;
        }
    }
    default:
        api->raise(vm, "getfield: bad kind %lld", (long long)kind);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

// setfield(addr:int, offset:int, kind:int, value) → None
static pyl_value f_setfield(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 4) {
        api->raise(vm, "setfield expects (addr, offset, kind, value)");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "setfield");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t off = ct_arg_int(api, vm, 1, "setfield");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t kind = ct_arg_int(api, vm, 2, "setfield");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (addr == 0) {
        api->raise(vm, "setfield: null address");
        return PYL_UNDEF;
    }
    unsigned char *p = (unsigned char *)(uintptr_t)addr + off;
    pyl_value v = api->arg(vm, 3);
    switch (kind) {
    case K_F32: {
        double d = ct_arg_float(api, vm, v, "setfield");
        if (api->pending(vm))
            return PYL_UNDEF;
        *(float *)p = (float)d;
        return PYL_NONE;
    }
    case K_F64: {
        double d = ct_arg_float(api, vm, v, "setfield");
        if (api->pending(vm))
            return PYL_UNDEF;
        *(double *)p = d;
        return PYL_NONE;
    }
    case K_PTR:
    case K_CP:
    case K_WCP: {
        // None → NULL；int → 指针值（u64 全域读）；str（wchar_p）经 make_wstr_box 后传址
        if (v == PYL_NONE) {
            *(uintptr_t *)p = 0;
            return PYL_NONE;
        }
        int ok = 0;
        uint64_t u = api->as_int_u64(vm, v, &ok);
        if (!ok) {
            ct_raise_arg(api, vm, "setfield: pointer field expects int or None");
            return PYL_UNDEF;
        }
        *(uintptr_t *)p = (uintptr_t)u;
        return PYL_NONE;
    }
    default:
        if (ct_store_int(api, vm, v, (int)kind, p, "setfield") < 0)
            return PYL_UNDEF; // ct_store_int 已登记 pending
        return PYL_NONE;
    }
}

static pyl_value f_setfields_many(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 4) {
        api->raise(vm, "setfields_many expects (addr, kind, stride, values)");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "setfields_many");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t kind = ct_arg_int(api, vm, 1, "setfields_many");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t stride = ct_arg_int(api, vm, 2, "setfields_many");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (stride <= 0) {
        api->raise(vm, "setfields_many: bad stride");
        return PYL_UNDEF;
    }
    pyl_value vals = api->arg(vm, 3);
    int err = 0;
    int64_t n = api->len(vm, vals, &err);
    if (err || n < 0) {
        api->raise(vm, "setfields_many: values must be a sequence");
        return PYL_UNDEF;
    }
    if (n > (1 << 20)) {
        api->raise(vm, "setfields_many: too many values");
        return PYL_UNDEF;
    }
    if (n > 0 && (addr == 0 || (uint64_t)stride > (uint64_t)INT64_MAX / (uint64_t)n)) {
        api->raise(vm, "setfields_many: null address or stride*count overflow");
        return PYL_UNDEF;
    }
    unsigned char *base = (unsigned char *)(uintptr_t)addr;
    for (int64_t i = 0; i < n; i++) {
        if ((i & 1023) == 0)
            api->gc_poll(vm);
        pyl_value v = api->getitem(vm, vals, api->new_int(vm, i), &err);
        if (err) {
            api->raise(vm, "setfields_many: values read failed at %lld", (long long)i);
            return PYL_UNDEF;
        }
        unsigned char *p = base + (size_t)i * (size_t)stride;
        if (kind == K_F32) {
            int ok = 0;
            double d = api->as_float(vm, v, &ok);
            if (!ok) {
                ct_raise_arg(api, vm, "setfields_many: expected number");
                return PYL_UNDEF;
            }
            *(float *)p = (float)d;
        } else if (kind == K_F64) {
            int ok = 0;
            double d = api->as_float(vm, v, &ok);
            if (!ok) {
                ct_raise_arg(api, vm, "setfields_many: expected number");
                return PYL_UNDEF;
            }
            *(double *)p = d;
        } else if (ct_store_int(api, vm, v, (int)kind, p, "setfields_many") < 0) {
            return PYL_UNDEF; // ct_store_int 已登记 pending
        }
    }
    return PYL_NONE;
}

// getfields_many(addr, kind, stride, n) → list —— 标量数组批量读。
static pyl_value f_getfields_many(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 4) {
        api->raise(vm, "getfields_many expects (addr, kind, stride, n)");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "getfields_many");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t kind = ct_arg_int(api, vm, 1, "getfields_many");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t stride = ct_arg_int(api, vm, 2, "getfields_many");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t n = ct_arg_int(api, vm, 3, "getfields_many");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (stride <= 0) {
        api->raise(vm, "getfields_many: bad stride");
        return PYL_UNDEF;
    }
    if (n < 0 || n > (1 << 20)) {
        api->raise(vm, "getfields_many: bad n");
        return PYL_UNDEF;
    }
    if (n > 0 && (addr == 0 || (uint64_t)stride > (uint64_t)INT64_MAX / (uint64_t)n)) {
        api->raise(vm, "getfields_many: null address or stride*count overflow");
        return PYL_UNDEF;
    }
    unsigned char *base = (unsigned char *)(uintptr_t)addr;
    pyl_value out = api->new_list(vm);
    for (int64_t i = 0; i < n; i++) {
        if ((i & 1023) == 0)
            api->gc_poll(vm);
        unsigned char *p = base + (size_t)i * (size_t)stride;
        switch (kind) {
        case K_I8:
            api->list_push(vm, out, api->new_int(vm, *(int8_t *)p));
            break;
        case K_U8:
            api->list_push(vm, out, api->new_int(vm, *(uint8_t *)p));
            break;
        case K_I16:
            api->list_push(vm, out, api->new_int(vm, *(int16_t *)p));
            break;
        case K_U16:
            api->list_push(vm, out, api->new_int(vm, *(uint16_t *)p));
            break;
        case K_I32:
            api->list_push(vm, out, api->new_int(vm, *(int32_t *)p));
            break;
        case K_U32:
            api->list_push(vm, out, api->new_int(vm, (int64_t)*(uint32_t *)p));
            break;
        case K_I64:
            api->list_push(vm, out, api->new_int(vm, *(int64_t *)p));
            break;
        case K_U64:
            api->list_push(vm, out, api->new_int_u64(vm, *(uint64_t *)p));
            break;
        case K_F32:
            api->list_push(vm, out, api->new_float((double)*(float *)p));
            break;
        case K_F64:
            api->list_push(vm, out, api->new_float(*(double *)p));
            break;
        case K_WCHAR:
            api->list_push(vm, out,
                           api->new_int(vm, (int64_t)(sizeof(wchar_t) == 2 ? *(uint16_t *)p : *(uint32_t *)p)));
            break;
        default:
            api->raise(vm, "getfields_many: bad kind %lld", (long long)kind);
            return PYL_UNDEF;
        }
    }
    return out;
}

// read_bytes(addr, offset, n) → bytes
static pyl_value f_read_bytes(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 3) {
        api->raise(vm, "read_bytes expects (addr, offset, n)");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "read_bytes");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t off = ct_arg_int(api, vm, 1, "read_bytes");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t n = ct_arg_int(api, vm, 2, "read_bytes");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (n < 0 || n > (1 << 28)) {
        api->raise(vm, "read_bytes: bad n");
        return PYL_UNDEF;
    }
    if (n > 0 && addr == 0) {
        api->raise(vm, "read_bytes: null address");
        return PYL_UNDEF;
    }
    return api->new_bytes(vm, (unsigned char *)(uintptr_t)addr + off, (size_t)n);
}

static pyl_value f_write_bytes(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 3) {
        api->raise(vm, "write_bytes expects (addr, offset, bytes)");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "write_bytes");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t off = ct_arg_int(api, vm, 1, "write_bytes");
    if (api->pending(vm))
        return PYL_UNDEF;
    size_t n = 0;
    pyl_value bv = api->arg(vm, 2);
    if (api->type(vm, bv) != PYL_T_BYTES) {
        api->raise(vm, "write_bytes: expected bytes");
        return PYL_UNDEF;
    }
    const void *p = api->bytes_data(vm, bv, &n);
    if (!p && n > 0) { // 空 bytes/bytearray 的指针可为 NULL（M23）
        api->raise(vm, "write_bytes: expected bytes");
        return PYL_UNDEF;
    }
    if (!p)
        p = "";
    if (n > 0 && addr == 0) {
        api->raise(vm, "write_bytes: null address");
        return PYL_UNDEF;
    }
    if (n)
        memcpy((unsigned char *)(uintptr_t)addr + off, p, n);
    return PYL_NONE;
}

// memset_addr(addr, offset, n, byte) / memmove_addr(dst, src, n) → None
static pyl_value f_memset_addr(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 4) {
        api->raise(vm, "memset_addr expects (addr, offset, n, byte)");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "memset_addr");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t off = ct_arg_int(api, vm, 1, "memset_addr");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t n = ct_arg_int(api, vm, 2, "memset_addr");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t by = ct_arg_int(api, vm, 3, "memset_addr");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (n < 0 || by < 0 || by > 255) {
        api->raise(vm, "memset_addr: bad args");
        return PYL_UNDEF;
    }
    if (n > 0 && addr == 0) {
        api->raise(vm, "memset_addr: null address");
        return PYL_UNDEF;
    }
    memset((unsigned char *)(uintptr_t)addr + off, (int)by, (size_t)n);
    return PYL_NONE;
}

static pyl_value f_memmove_addr(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 3) {
        api->raise(vm, "memmove_addr expects (dst, src, n)");
        return PYL_UNDEF;
    }
    int64_t dst = ct_arg_int(api, vm, 0, "memmove_addr");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t src = ct_arg_int(api, vm, 1, "memmove_addr");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t n = ct_arg_int(api, vm, 2, "memmove_addr");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (n < 0 || n > (1 << 30)) {
        api->raise(vm, "memmove_addr: bad n");
        return PYL_UNDEF;
    }
    if (n > 0 && (dst == 0 || src == 0)) {
        api->raise(vm, "memmove_addr: null address");
        return PYL_UNDEF;
    }
    memmove((void *)(uintptr_t)dst, (void *)(uintptr_t)src, (size_t)n);
    return PYL_NONE;
}

// call_function(addr:int, argtypes:list, restype:spec, args:list, nfixed:int=-1)→ restype 决定形态：原始 kind →
// 值；类型地址 → [box, addr]（struct 返回）；K_VOID → None；K_CP → bytes|None nfixed ≥ 0 →
// 变参（ffi_prep_cif_var；平台不支持则显式报错）
static pyl_value f_call_function(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    CtState *stt = ct_state(api, vm);
    if (nargs < 4 || nargs > 5) {
        api->raise(vm, "call_function expects (addr, argtypes, restype, args[, nfixed])");
        return PYL_UNDEF;
    }
    int64_t faddr = ct_arg_int(api, vm, 0, "call_function");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (faddr == 0) {
        api->raise(vm, "call_function: null function address");
        return PYL_UNDEF;
    }
    pyl_value at_list = api->arg(vm, 1);
    int64_t rspec = ct_arg_int(api, vm, 2, "call_function");
    if (api->pending(vm))
        return PYL_UNDEF;
    pyl_value args_list = api->arg(vm, 3);
    int64_t nfixed = nargs == 5 ? ct_arg_int(api, vm, 4, "call_function") : -1;
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t nt = api->len(vm, at_list, NULL);
    int64_t na = api->len(vm, args_list, NULL);
    if (nt < 0 || na < 0) {
        api->raise(vm, "call_function: argtypes/args must be lists");
        return PYL_UNDEF;
    }
    if (nt != na) {
        ct_raise_arg(api, vm, "call_function: %lld args for %lld argtypes", (long long)na, (long long)nt);
        return PYL_UNDEF;
    }
    if (nt > 64) {
        api->raise(vm, "call_function: too many arguments (max 64)");
        return PYL_UNDEF;
    }
    uint32_t n = (uint32_t)nt;

    ffi_type *at[65];
    void *av[65];
    int64_t ks[64];
    pyl_value argvs[64];
    alignas(16) unsigned char scratch[64][16];  // 每参编组暂存（16B 足容纳最大标量）
    unsigned char *cp_copies[64];               // char_p 实参的 C 拷贝（调用后释放）
    alignas(16) unsigned char cp_short[64][32]; // ≤31B 的 NUL 拷贝走栈，免 malloc/free
    int ncp = 0;
// 非抛出 raise（v9）：清理本次调用的 C 资源后正常返回，pending 由 ext 边界重抛。
#define CT_CALL_FAIL(...)                                                                                              \
    do {                                                                                                               \
        for (int j = 0; j < ncp; j++)                                                                                  \
            free(cp_copies[j]);                                                                                        \
        api->raise(vm, __VA_ARGS__);                                                                                   \
        return PYL_UNDEF;                                                                                              \
    } while (0)
#define CT_CALL_ARG_FAIL(...)                                                                                          \
    do {                                                                                                               \
        for (int j = 0; j < ncp; j++)                                                                                  \
            free(cp_copies[j]);                                                                                        \
        ct_raise_arg(api, vm, __VA_ARGS__);                                                                            \
        return PYL_UNDEF;                                                                                              \
    } while (0)
// 助手函数已登记 pending（如 ct_store_int 失败）：只清理资源并返回。
#define CT_CALL_ABORT()                                                                                                \
    do {                                                                                                               \
        for (int j = 0; j < ncp; j++)                                                                                  \
            free(cp_copies[j]);                                                                                        \
        return PYL_UNDEF;                                                                                              \
    } while (0)

    // 先一次性快照 argtypes / args 并解析 ffi_type
    for (uint32_t i = 0; i < n; i++) {
        int err = 0;
        pyl_value tv = api->getitem(vm, at_list, api->new_int(vm, (int64_t)i), &err);
        if (err)
            CT_CALL_FAIL("call_function: argtypes read failed");
        int ok = 0;
        int64_t k = api->as_int(vm, tv, &ok);
        if (!ok)
            CT_CALL_FAIL("call_function: bad argtype at %u", i);
        ffi_type *ft = ct_spec_ffi(k);
        if (!ft)
            CT_CALL_FAIL("call_function: bad argtype kind %lld", (long long)k);
        ks[i] = k;
        at[i] = ft;
        av[i] = NULL;
        argvs[i] = api->getitem(vm, args_list, api->new_int(vm, (int64_t)i), &err);
        if (err)
            CT_CALL_FAIL("call_function: args read failed");
    }

    // 两趟编组：第一趟只做标量实参（转换助手 ct_arg_float / ct_store_int 自己会抛错——此时还没有任何拷贝可漏）
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t i = 0; i < n; i++) {
            int64_t k = ks[i];
            pyl_value a = argvs[i];
            int scalar = (k < CT_TYPE_ADDR_MIN) && k != K_WCP && k != K_CP && k != K_PTR;
            if (pass == (scalar ? 1 : 0))
                continue; // 不属于本趟

            if (k >= CT_TYPE_ADDR_MIN) {
                // struct 实参（按值）：脚本已归一为缓冲 addr（实例持盒保活）
                int64_t badr = 0;
                if (a == PYL_NONE) {
                    CT_CALL_ARG_FAIL("call_function: arg %u expected struct/array instance argument", i);
                } else {
                    int aok = 0;
                    int64_t x = api->as_int(vm, a, &aok);
                    if (!aok)
                        CT_CALL_ARG_FAIL("call_function: arg %u expected buffer address", i);
                    if (x == 0)
                        CT_CALL_ARG_FAIL("call_function: arg %u null struct buffer address", i);
                    badr = x;
                }
                av[i] = (void *)(uintptr_t)badr;
            } else if (k == K_F32 || k == K_F64) {
                double d = ct_arg_float(api, vm, a, "call_function");
                if (api->pending(vm))
                    CT_CALL_ABORT(); // ct_arg_float 已登记 pending
                if (k == K_F32) {
                    *(float *)scratch[i] = (float)d;
                    av[i] = scratch[i];
                } else {
                    *(double *)scratch[i] = d;
                    av[i] = scratch[i];
                }
            } else if (k == K_WCP) {
                // wchar_p 实参：None→NULL；str→转码拷贝（调用毕释放）；int→裸地址
                if (a == PYL_NONE) {
                    *(uintptr_t *)scratch[i] = 0;
                    av[i] = scratch[i];
                } else if (api->type(vm, a) == PYL_T_STR) {
                    size_t sn = 0;
                    const char *sp = api->str_data(vm, a, &sn);
                    int64_t need = ct_utf8_to_wchar(sp ? sp : "", sn, NULL, 0);
                    if (need < 0)
                        CT_CALL_ARG_FAIL("call_function: invalid str for wchar_p arg %u", i);
                    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1) * sizeof(wchar_t));
                    if (!w)
                        CT_CALL_FAIL("call_function: out of memory");
                    ct_utf8_to_wchar(sp, sn, w, (size_t)need + 1);
                    w[need] = 0;
                    cp_copies[ncp++] = (unsigned char *)w; // 与 char_p 同释放通道
                    *(uintptr_t *)scratch[i] = (uintptr_t)w;
                    av[i] = scratch[i];
                } else {
                    int aok = 0;
                    uint64_t x = api->as_int_u64(vm, a, &aok);
                    if (!aok)
                        CT_CALL_ARG_FAIL("call_function: wchar_p arg %u expects str/int/None", i);
                    *(uintptr_t *)scratch[i] = (uintptr_t)x;
                    av[i] = scratch[i];
                }
            } else if (k == K_CP || k == K_PTR) {
                // 指针族实参：None→NULL
                if (a == PYL_NONE) {
                    *(uintptr_t *)scratch[i] = 0;
                    av[i] = scratch[i];
                } else {
                    size_t bn = 0;
                    const void *bp = NULL;
                    int is_buf = api->type(vm, a) == PYL_T_BYTES; // 空 bytearray/b'' 也是合法缓冲（M23）
                    if (is_buf) {
                        bp = api->bytes_data(vm, a, &bn);
                        if (!bp && bn > 0)
                            CT_CALL_ARG_FAIL("call_function: pointer arg %u expects bytes/int/None", i);
                        if (!bp)
                            bp = "";
                    }
                    if (is_buf) {
                        unsigned char *c;
                        if (bn + 1 <= sizeof(cp_short[0])) {
                            c = cp_short[i]; // 短字节串：栈缓冲（按实参下标独占，无需登记释放）
                        } else {
                            c = (unsigned char *)malloc(bn + 1);
                            if (!c)
                                CT_CALL_FAIL("call_function: out of memory");
                            cp_copies[ncp++] = c;
                        }
                        if (bn)
                            memcpy(c, bp, bn);
                        c[bn] = 0;
                        *(uintptr_t *)scratch[i] = (uintptr_t)c;
                        av[i] = scratch[i];
                    } else {
                        int aok = 0;
                        uint64_t x = api->as_int_u64(vm, a, &aok); // 允许直接传地址 int
                        if (!aok)
                            CT_CALL_ARG_FAIL("call_function: pointer arg %u expects bytes/int/None", i);
                        *(uintptr_t *)scratch[i] = (uintptr_t)x;
                        av[i] = scratch[i];
                    }
                }
            } else {
                // 整数/指针族
                if (ct_store_int(api, vm, a, (int)k, scratch[i], "call_function") < 0)
                    CT_CALL_ABORT(); // ct_store_int 已登记 pending：清理本次调用的 C 资源后返回
                av[i] = scratch[i];
            }
        }

    ffi_type *rt = (rspec == K_VOID) ? &ffi_type_void : ct_spec_ffi(rspec);
    if (!rt)
        CT_CALL_FAIL("call_function: bad restype");

    // ffi_cif：全标量签名走 per-VM 签名缓存（直接映射 8 槽）；含 struct/array 的签名不缓存
    // （其 ffi_type 属于 GC 盒，缓存裸指针会悬垂）。缓存条目内的 at[] 是 cif 的宿主且不搬。
    // 🔴CFUNCTYPE 回调可重入 f_call_function：外层 ffi_call 期间（c_call_depth>0）命中同槽会
    // 原地覆写 e->cif/e->at[]，外层返回即写错返回 ABI——重入期一律绕过缓存走栈 cif。
    ffi_cif stack_cif;
    ffi_cif *cifp = &stack_cif;
    int32_t nf = -1; // 先归一化再哈希/比较：64→32 位截断会让不同 nfixed 共用条目
    if (nfixed >= 0) {
        if (nfixed > (int64_t)n)
            CT_CALL_FAIL("call_function: nfixed > nargs");
        nf = (int32_t)nfixed;
    }
    int cacheable = rspec < CT_TYPE_ADDR_MIN && !(stt && stt->c_call_depth > 0);
    for (uint32_t i = 0; cacheable && i < n; i++)
        if (ks[i] >= CT_TYPE_ADDR_MIN)
            cacheable = false;
    CtCifEnt *cif_cache = cacheable ? ct_cif_cache(stt) : NULL;
    if (cif_cache) {
        uint64_t h = ct_cif_hash(ks, n, rspec, nf);
        CtCifEnt *e = &cif_cache[(uint32_t)(h % CT_CIF_CACHE_N)];
        if (e->hash != h || e->n != n || e->nfixed != nf || e->rspec != rspec ||
            memcmp(e->kinds, ks, (size_t)n * sizeof(int64_t)) != 0) {
            e->hash = 0; // 先失效：prep 失败不留半成品条目
            for (uint32_t i = 0; i < n; i++)
                e->at[i] = at[i];
            e->at[n] = NULL;
            ffi_status st;
            if (nf >= 0) {
                st = ffi_prep_cif_var(&e->cif, FFI_DEFAULT_ABI, (unsigned)nf, n, rt, e->at);
                if (st != FFI_OK)
                    CT_CALL_FAIL("call_function: variadic calls not supported on this platform (libffi %d)", (int)st);
            } else {
                st = ffi_prep_cif(&e->cif, FFI_DEFAULT_ABI, n, rt, e->at);
                if (st != FFI_OK)
                    CT_CALL_FAIL("call_function: ffi_prep_cif failed (%d)", (int)st);
            }
            e->n = n;
            e->nfixed = nf;
            e->rspec = rspec;
            memcpy(e->kinds, ks, (size_t)n * sizeof(int64_t));
            e->hash = h;
        }
        cifp = &e->cif;
    } else {
        ffi_status st;
        if (nf >= 0) {
            st = ffi_prep_cif_var(&stack_cif, FFI_DEFAULT_ABI, (unsigned)nf, n, rt, at);
            if (st != FFI_OK)
                CT_CALL_FAIL("call_function: variadic calls not supported on this platform (libffi %d)", (int)st);
        } else {
            st = ffi_prep_cif(&stack_cif, FFI_DEFAULT_ABI, n, rt, at);
            if (st != FFI_OK)
                CT_CALL_FAIL("call_function: ffi_prep_cif failed (%d)", (int)st);
        }
    }

    // rvalue：🔴 小返回类型 8 字节暂存纪律；struct 返回 = max(size,8) 缓冲盒
    pyl_value out = PYL_NONE;
    if (rspec >= CT_TYPE_ADDR_MIN) {
        CtType *t = (CtType *)(uintptr_t)rspec;
        size_t rs = t->ft.size < 8 ? 8 : t->ft.size;
        CtBuf *b = (CtBuf *)malloc(sizeof(CtBuf));
        if (!b)
            CT_CALL_FAIL("call_function: out of memory");
        b->data = (unsigned char *)calloc(1, rs + 8);
        if (!b->data) {
            free(b);
            b = nullptr;
            CT_CALL_FAIL("call_function: out of memory");
        }
        b->size = (uint32_t)t->ft.size;
        if (stt)
            stt->c_call_depth++;
        ffi_call(cifp, (void (*)(void))(uintptr_t)faddr, b->data, av);
        if (stt && --stt->c_call_depth == 0)
            ct_clo_drain_dead(stt);
        for (int j = 0; j < ncp; j++)
            free(cp_copies[j]);
        pyl_value box = ct_new_obj_protected(api, vm, &g_buf_hooks, b, ct_buf_free, b);
        if (api->pending(vm))
            return PYL_UNDEF; // on_fail 已释放 b
        // box → new_list → list_push 之间只有分配、无 GC 安全点
        out = api->new_list(vm);
        api->list_push(vm, out, box);
        api->list_push(vm, out, api->new_int_u64(vm, (uint64_t)(uintptr_t)b->data));
        return out;
    }

    alignas(16) unsigned char rscratch[16]; // 8B 纪律（+余量）
    memset(rscratch, 0, sizeof rscratch);
    if (stt)
        stt->c_call_depth++;
    ffi_call(cifp, (void (*)(void))(uintptr_t)faddr, rscratch, av);
    if (stt && --stt->c_call_depth == 0)
        ct_clo_drain_dead(stt);
    for (int j = 0; j < ncp; j++)
        free(cp_copies[j]);

    switch (rspec) {
    case K_VOID:
        return PYL_NONE;
    case K_F32:
        return api->new_float((double)*(float *)rscratch);
    case K_F64:
        return api->new_float(*(double *)rscratch);
    case K_CP: {
        const char *s = *(const char *const *)rscratch;
        if (!s)
            return PYL_NONE;
        size_t sn = strnlen(s, 1 << 20);
        return api->new_bytes(vm, s, sn);
    }
    case K_WCP: {
        const wchar_t *w = *(const wchar_t *const *)rscratch;
        if (!w)
            return PYL_NONE;
        size_t un = 0;
        char *u = ct_wchar_to_utf8(w, ct_wstrlen(w, 1 << 20), &un);
        if (!u) {
            api->raise(vm, "call_function: out of memory");
            return PYL_UNDEF;
        }
        pyl_value out = ct_new_str_protected(api, vm, u, un, free, u);
        if (api->pending(vm))
            return PYL_UNDEF; // on_fail 已释放 u
        free(u);
        return out;
    }
    case K_WCHAR:
        return api->new_int(vm, (int64_t)(sizeof(wchar_t) == 2 ? *(uint16_t *)rscratch : *(uint32_t *)rscratch));
    case K_U64:
        return api->new_int_u64(vm, *(uint64_t *)rscratch);
    case K_PTR:
        return api->new_int_u64(vm, (uint64_t)*(uintptr_t *)rscratch);
    case K_U8:
        return api->new_int(vm, (int64_t)*(uint8_t *)rscratch);
    case K_U16:
        return api->new_int(vm, (int64_t)*(uint16_t *)rscratch);
    case K_U32:
        return api->new_int(vm, (int64_t)*(uint32_t *)rscratch);
    case K_I8:
        return api->new_int(vm, (int64_t)*(int8_t *)rscratch);
    case K_I16:
        return api->new_int(vm, (int64_t)*(int16_t *)rscratch);
    case K_I32:
        return api->new_int(vm, (int64_t)*(int32_t *)rscratch);
    case K_I64:
        return api->new_int(vm, *(int64_t *)rscratch);
    default:
        api->raise(vm, "call_function: bad restype kind %lld", (long long)rspec);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

// make_bytes_box(bytes) → [box, addr]
static pyl_value f_make_bytes_box(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 1) {
        api->raise(vm, "make_bytes_box expects (bytes)");
        return PYL_UNDEF;
    }
    size_t n = 0;
    pyl_value bv = api->arg(vm, 0);
    if (api->type(vm, bv) != PYL_T_BYTES) { // 空 bytearray/b'' 亦为合法缓冲（M23）
        api->raise(vm, "make_bytes_box: expected bytes");
        return PYL_UNDEF;
    }
    const void *p = api->bytes_data(vm, bv, &n);
    if (!p && n > 0) {
        api->raise(vm, "make_bytes_box: expected bytes");
        return PYL_UNDEF;
    }
    if (!p)
        p = "";
    CtBuf *b = (CtBuf *)malloc(sizeof(CtBuf));
    if (!b) {
        api->raise(vm, "make_bytes_box: out of memory");
        return PYL_UNDEF;
    }
    b->data = (unsigned char *)malloc(n + 1);
    if (!b->data) {
        free(b);
        api->raise(vm, "make_bytes_box: out of memory");
        return PYL_UNDEF;
    }
    if (n)
        memcpy(b->data, p, n);
    b->data[n] = 0;
    b->size = (uint32_t)n;
    pyl_value box = ct_new_obj_protected(api, vm, &g_buf_hooks, b, ct_buf_free, b);
    if (api->pending(vm))
        return PYL_UNDEF; // on_fail 已释放 b
    // box → new_list → list_push 之间只有分配、无 GC 安全点
    pyl_value out = api->new_list(vm);
    api->list_push(vm, out, box);
    api->list_push(vm, out, api->new_int_u64(vm, (uint64_t)(uintptr_t)b->data));
    return out;
}

// read_cstr(addr:int, max:int=1MB) → bytes（string_at 通道；无 NUL 截到 max）
static pyl_value f_read_cstr(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1 || nargs > 2) {
        api->raise(vm, "read_cstr expects (addr[, max])");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "read_cstr");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t mx = nargs == 2 ? ct_arg_int(api, vm, 1, "read_cstr") : (1 << 20);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (mx < 0 || mx > (1 << 28)) {
        api->raise(vm, "read_cstr: bad max");
        return PYL_UNDEF;
    }
    if (addr == 0) {
        api->raise(vm, "read_cstr: null address");
        return PYL_UNDEF;
    }
    const char *s = (const char *)(uintptr_t)addr;
    size_t n = strnlen(s, (size_t)mx);
    return api->new_bytes(vm, s, n);
}

// ---------------- CFUNCTYPE 回调 ----
// 按 VM 归属的闭包根表（存放在 CtModEnt.clo_roots 上，经 _ctypes._clo_roots 保活）。
typedef struct CtClo {
    ffi_cif cif;
    ffi_closure *clo;
    void *code;
    const pyl_ApiV1 *api; // 蹦床期的 api 表（进程级 const——零宿主符号耦合的替代）
    pyl_vm *vm;
    CtState *st; // 所属 VM 的 _ctypes 状态（GC free 时归还闭包根空闲槽）
    int32_t root_slot;
    int32_t active;   // 回调执行中：盒被 GC 回收时延迟释放 C 资源（回调仍在用 c/clo）
    int32_t dead;     // 盒已回收
    int32_t deferred; // 已挂进 CtState.dead_clos（ffi_call 窗内延迟）
    struct CtClo *next_dead;
#ifdef _WIN32
    uint32_t owner_tid;
#else
    pthread_t owner_tid;
#endif
    int32_t nfixed_specs;
    int64_t rspec;
    int64_t aspecs[64];
    ffi_type *at_owns[65]; // cif.arg_types 的宿主：cif 存活期长于建栈帧（悬垂实证）
} CtClo;

// C 侧资源释放（禁止任何 VM/api 调用——GC free 钩子与回调出口共用）。
static void ct_clo_dispose(CtClo *c) {
    if (!c)
        return;
    if (c->clo) {
        ffi_closure_free(c->clo);
        c->clo = NULL;
    }
    if (c->root_slot >= 0) {
        ct_clo_free_push(c->st, (uint32_t)c->root_slot);
        c->root_slot = -1;
    }
    free(c);
}

static void ct_clo_maybe_dispose(CtClo *c) {
    if (!c || !c->dead || c->active || c->deferred)
        return;
    // ffi_call 窗内：C 代码仍持有代码指针，可能再次回调——延迟到 f_call_function 返回。
    if (c->st && c->st->c_call_depth > 0) {
        c->next_dead = (CtClo *)c->st->dead_clos;
        c->st->dead_clos = c;
        c->deferred = 1;
        return;
    }
    ct_clo_dispose(c);
}

static void ct_clo_drain_dead(CtState *st) {
    while (st && st->dead_clos) {
        CtClo *c = (CtClo *)st->dead_clos;
        st->dead_clos = c->next_dead;
        c->next_dead = NULL;
        c->deferred = 0;
        if (c->active) { // 理论上外层层已归零；防御性回挂
            c->next_dead = (CtClo *)st->dead_clos;
            st->dead_clos = c;
            c->deferred = 1;
            break;
        }
        ct_clo_dispose(c);
    }
}

static void ct_clo_free(void *self) {
    CtClo *c = (CtClo *)self;
    if (!c)
        return;
    c->dead = 1;
    // 回调仍在执行：ct_clo_bind 出口在 active 归零后走 maybe_dispose。
    // 提前 ffi_closure_free/free 即 UAF（378）。
    ct_clo_maybe_dispose(c);
}

// CtClo 自身不再持脚本值：callable/wrapper 由 _clo_roots[root_slot] 强根，
// 回调入口按槽现取；box 只在本回调执行期由 active 计数保证 C 资源存活。
static const pyl_obj_hooks g_clo_hooks = {
    sizeof(g_clo_hooks),
    "ctypes.closure",
    NULL,
    NULL,
    ct_clo_free,
    0,
    0,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};

// 按 rspec 精确清零（struct = 调用方缓冲，勿越界；标量 8B——闭包 asm 整读 8 字节）
static void ct_clo_zero(const CtClo *c, void *ret) {
    if (c->rspec >= CT_TYPE_ADDR_MIN) {
        memset(ret, 0, ((CtType *)(uintptr_t)c->rspec)->ft.size);
    } else if (c->rspec != K_VOID && c->rspec != K_F32) {
        *(uint64_t *)ret = 0;
    } else if (c->rspec == K_F32) {
        *(float *)ret = 0.0f;
    }
}

// 蹦床（ffi 绑定形）：原始实参 → raw list → pcall(wrapper, callable, raw) → 按rspec 写回 ret。
static void ct_clo_run(CtClo *c, pyl_value callable, pyl_value wrapper, void *ret, void **args);

// 回调封送全程（new_list/list_push/getitem/new_str…）都可能 OOM 异常。ct_clo_bind 是
// libffi 蹦床，异常不能穿越外部 C/qsort + libffi 帧（无 EH 表，必须由 pcall_native 收口）。整段封送放进 v3
// 受保护原生调用。
typedef struct {
    CtClo *c;
    void *ret;
    void **args;
} CtCloRunCtx;
static int ct_clo_run_protected(pyl_vm *vm, void *ud) {
    CtCloRunCtx *x = (CtCloRunCtx *)ud;
    const pyl_ApiV1 *api = x->c->api;
    // callable/wrapper 由 _clo_roots[root_slot] 强根；每次回调现取（盒已死也仍可取到，
    // 根表槽在 ct_clo_dispose 之前不会被回收/复用）。
    pyl_value callable = PYL_NONE, wrapper = PYL_NONE;
    int e = 0;
    if (x->c->root_slot >= 0 && x->c->st && x->c->st->clo_roots != PYL_NONE) {
        pyl_value pair = api->getitem(vm, x->c->st->clo_roots, api->new_int(vm, x->c->root_slot), &e);
        if (!e)
            callable = api->getitem(vm, pair, api->new_int(vm, 0), &e);
        if (!e)
            wrapper = api->getitem(vm, pair, api->new_int(vm, 1), &e);
    } else {
        e = 1;
    }
    if (e) {
        api->raise(vm, "ctypes: closure root missing");
        return -1;
    }
    ct_clo_run(x->c, callable, wrapper, x->ret, x->args);
    return 0;
}

static void ct_clo_bind(ffi_cif *cif, void *ret, void **args, void *ud) {
    CtClo *c = (CtClo *)ud;
    (void)cif;
    ct_clo_zero(c, ret);
#ifdef _WIN32
    if (GetCurrentThreadId() != c->owner_tid) {
        fprintf(stderr, "ctypes: callback invoked from foreign thread (unsupported) "
                        "— returning zero\n");
        return;
    }
#else
    if (!pthread_equal(pthread_self(), c->owner_tid)) {
        fprintf(stderr, "ctypes: callback invoked from foreign thread (unsupported) "
                        "— returning zero\n");
        return;
    }
#endif
    pyl_vm *vm = c->vm;
    CtCloRunCtx cx = {c, ret, args};
    pyl_value exc = PYL_NONE;
    // 回调封送产生的临时句柄按本次回调释放（qsort 等长循环不累积到外层插件入口）。
    uint32_t tmk = c->api->temp_mark(vm);
    c->active++;
    int rc = c->api->pcall_native(vm, ct_clo_run_protected, &cx, &exc);
    c->active--;
    c->api->temp_release(vm, tmk);
    if (c->dead) { // 回调期间盒已被回收：ffi_call 窗内延迟，窗口结束统一释放
        ct_clo_maybe_dispose(c);
        return;
    }
    if (rc) {
        ct_clo_zero(c, ret); // 封送中途异常：返回值按零写回，异常在回调边界吞掉
    }
}

static void ct_clo_run(CtClo *c, pyl_value callable, pyl_value wrapper, void *ret, void **args) {
    const pyl_ApiV1 *api = c->api;
    pyl_vm *vm = c->vm;
    pyl_value raw = api->new_list(vm);
    if (api->pending(vm) || raw == PYL_UNDEF)
        return; // OOM：不把 PYL_UNDEF 当实参传入 pcall
    for (int32_t i = 0; i < c->nfixed_specs; i++) {
        int64_t k = c->aspecs[i];
        void *p = args[i];
        pyl_value v = PYL_NONE;
        if (k >= CT_TYPE_ADDR_MIN) {
            // struct 实参（按值）：ffi 给的是值指针 → 拷贝成 [box, addr]
            CtType *t = (CtType *)(uintptr_t)k;
            size_t sz = t->ft.size;
            CtBuf *b = (CtBuf *)malloc(sizeof(CtBuf));
            if (b) {
                b->data = (unsigned char *)malloc(sz + 8);
                if (b->data) {
                    memcpy(b->data, p, sz);
                    memset(b->data + sz, 0, 8);
                    b->size = (uint32_t)sz;
                    pyl_value box = ct_new_obj_protected(api, vm, &g_buf_hooks, b, ct_buf_free, b);
                    // box → pair → raw 之间只有分配、无 GC 安全点；失败时 on_fail 已释放 b
                    if (api->pending(vm)) {
                        v = PYL_UNDEF;
                    } else {
                        pyl_value pair = api->new_list(vm);
                        if (api->pending(vm) || pair == PYL_UNDEF)
                            return;
                        if (api->list_push(vm, pair, box) != 0 || api->pending(vm))
                            return;
                        pyl_value addr = api->new_int_u64(vm, (uint64_t)(uintptr_t)b->data);
                        if (api->pending(vm) || addr == PYL_UNDEF)
                            return;
                        if (api->list_push(vm, pair, addr) != 0 || api->pending(vm))
                            return;
                        v = pair;
                    }
                } else {
                    free(b);
                }
            }
        } else if (k == K_F64) {
            v = api->new_float(*(double *)p);
        } else if (k == K_F32) {
            v = api->new_float((double)*(float *)p);
        } else if (k == K_CP) {
            const char *s = *(const char *const *)p;
            v = s ? api->new_bytes(vm, s, strnlen(s, 1 << 20)) : PYL_NONE;
        } else if (k == K_WCP) {
            const wchar_t *w = *(const wchar_t *const *)p;
            if (w) {
                size_t un = 0;
                char *u = ct_wchar_to_utf8(w, ct_wstrlen(w, 1 << 20), &un);
                if (u) {
                    v = ct_new_str_protected(api, vm, u, un, free, u);
                    if (!api->pending(vm))
                        free(u); // 失败时 on_fail 已释放 u
                } else {
                    v = PYL_NONE;
                }
            }
        } else if (k == K_WCHAR) {
            v = api->new_int(vm, (int64_t)(sizeof(wchar_t) == 2 ? *(const uint16_t *)p : *(const uint32_t *)p));
        } else if (k == K_U64) {
            v = api->new_int_u64(vm, *(uint64_t *)p);
        } else if (k == K_PTR) {
            v = api->new_int_u64(vm, (uint64_t)*(uintptr_t *)p);
        } else {
            // 小整数族：按 kind 宽度取值（args[i] 指向窄值本体）
            switch (k) {
            case K_I8:
                v = api->new_int(vm, *(int8_t *)p);
                break;
            case K_U8:
                v = api->new_int(vm, *(uint8_t *)p);
                break;
            case K_I16:
                v = api->new_int(vm, *(int16_t *)p);
                break;
            case K_U16:
                v = api->new_int(vm, *(uint16_t *)p);
                break;
            case K_I32:
                v = api->new_int(vm, *(int32_t *)p);
                break;
            case K_U32:
                v = api->new_int(vm, (int64_t)*(uint32_t *)p);
                break;
            case K_I64:
                v = api->new_int(vm, *(int64_t *)p);
                break;
            default:
                v = PYL_NONE;
                break;
            }
        }
        if (api->pending(vm) || v == PYL_UNDEF)
            return; // 封送失败：不把 PYL_UNDEF 传入 Python
        if (api->list_push(vm, raw, v) != 0 || api->pending(vm))
            return;
    }
    if (api->pending(vm))
        return;
    pyl_value cargs[2] = {callable, raw};
    int err = 0;
    pyl_value out = api->pcall(vm, wrapper, cargs, 2, &err);
    if (err) {
        // 诊断可开（PYLUA_CTYPES_VERBOSE=1）；缺省静默——suite 比较 2>&1 合流不被污染
        if (getenv("PYLUA_CTYPES_VERBOSE"))
            fprintf(stderr, "ctypes: exception in callback — returning zero\n");
        ct_clo_zero(c, ret);
        return;
    }
    // 返回值按 rspec 写回
    if (c->rspec == K_VOID) {
        return;
    }
    if (c->rspec >= CT_TYPE_ADDR_MIN) {
        CtType *t = (CtType *)(uintptr_t)c->rspec;
        if (api->type(vm, out) == PYL_T_LIST) { // [box, addr]
            int e2 = 0;
            pyl_value av2 = api->getitem(vm, out, api->new_int(vm, 1), &e2);
            if (!e2) {
                int ok2 = 0;
                uint64_t src = api->as_int_u64(vm, av2, &ok2);
                if (ok2 && src) {
                    // 按结构体实际大小清零：尺寸不是 1/2/4/8 的小结构体经隐藏指针返回，ret 是调用方缓冲
                    memset(ret, 0, t->ft.size);
                    memcpy(ret, (void *)(uintptr_t)src, t->ft.size);
                }
            }
        }
        return;
    }
    if (c->rspec == K_F32) {
        int ok2 = 0;
        double d = api->as_float(vm, out, &ok2);
        if (ok2)
            *(float *)ret = (float)d;
        return;
    }
    if (c->rspec == K_F64) {
        int ok2 = 0;
        double d = api->as_float(vm, out, &ok2);
        if (ok2)
            *(double *)ret = d;
        return;
    }
    if (out == PYL_NONE)
        return; // 指针族 NULL
    int ok2 = 0;
    // 按 libffi 闭包返回规范：窄于 ffi_arg 的整数须按符号/零扩展写 ffi_sarg/ffi_arg
    switch (c->rspec) {
    case K_I8: {
        int64_t x = api->as_int(vm, out, &ok2);
        if (ok2)
            *(ffi_sarg *)ret = (ffi_sarg)(int8_t)x;
        break;
    }
    case K_I16: {
        int64_t x = api->as_int(vm, out, &ok2);
        if (ok2)
            *(ffi_sarg *)ret = (ffi_sarg)(int16_t)x;
        break;
    }
    case K_I32: {
        int64_t x = api->as_int(vm, out, &ok2);
        if (ok2)
            *(ffi_sarg *)ret = (ffi_sarg)(int32_t)x;
        break;
    }
    case K_I64: {
        int64_t x = api->as_int(vm, out, &ok2);
        if (ok2)
            *(int64_t *)ret = x;
        break;
    }
    case K_U8: {
        uint64_t u = api->as_int_u64(vm, out, &ok2);
        if (ok2)
            *(ffi_arg *)ret = (ffi_arg)(uint8_t)u;
        break;
    }
    case K_U16: {
        uint64_t u = api->as_int_u64(vm, out, &ok2);
        if (ok2)
            *(ffi_arg *)ret = (ffi_arg)(uint16_t)u;
        break;
    }
    case K_U32: {
        uint64_t u = api->as_int_u64(vm, out, &ok2);
        if (ok2)
            *(ffi_arg *)ret = (ffi_arg)(uint32_t)u;
        break;
    }
    case K_WCHAR: {
        uint64_t u = api->as_int_u64(vm, out, &ok2);
        if (ok2)
            *(ffi_arg *)ret = (ffi_arg)(sizeof(wchar_t) == 2 ? (uint16_t)u : (uint32_t)u);
        break;
    }
    case K_U64: {
        uint64_t u = api->as_int_u64(vm, out, &ok2);
        if (ok2)
            *(uint64_t *)ret = u;
        break;
    }
    case K_PTR:
    case K_CP:
    case K_WCP: {
        uint64_t u = api->as_int_u64(vm, out, &ok2);
        if (ok2)
            *(uintptr_t *)ret = (uintptr_t)u;
        break;
    }
    default: {
        int64_t x = api->as_int(vm, out, &ok2);
        if (ok2)
            *(ffi_sarg *)ret = (ffi_sarg)x;
        break;
    }
    }
}

// 闭包根表登记：new_int/new_list/list_push/setitem 的 OOM 异常会漏掉刚建的
// CtClo+ffi_closure，放进受保护调用，失败先 ct_clo_free 再重抛。
typedef struct {
    CtClo *c;
    pyl_value callable;
    pyl_value wrapper;
} CloRootReq;
static int clo_root_cb(pyl_vm *vm, void *ud) {
    CloRootReq *r = (CloRootReq *)ud;
    CtClo *c = r->c;
    const pyl_ApiV1 *api = c->api;
    CtState *st = c->st;
    pyl_value clo_roots = st ? st->clo_roots : PYL_NONE;
    uint32_t reuse_slot = 0;
    int has_reuse;
    if (clo_roots == PYL_NONE)
        return 0;
    // 清理该 VM 之前 GC 回收留下的空闲槽位并复用其中之一。注意：这里只清根表条目，
    // 不能把其余空闲槽从 st->clo_free 弹出后丢掉——每轮 GC 释放 N 个闭包就永久损失 N-1 个槽位。
    has_reuse = ct_clo_free_pop(st, &reuse_slot);
    bool reuse_pending = has_reuse != 0;
    auto fail = [&]() -> int {
        if (reuse_pending)
            ct_clo_free_push(st, reuse_slot); // 未安装即归还，避免复用槽泄漏
        if (!api->pending(vm))
            api->raise(vm, "ctypes: closure root registration failed");
        return -1;
    };
    if (api->pending(vm))
        return fail();
    if (has_reuse && st->clo_free_dirty < st->clo_free_n) {
        // 清掉本轮空闲槽在根表里的旧 callable/wrapper。每槽只清一次（水位推进）：
        // 旧实现每次创建闭包都重清整个 clo_free 列表 → 一次 GC 释放 N 个闭包后
        // 连续创建 K 个闭包是 O(N*K) 次 setitem。
        for (uint32_t i = st->clo_free_dirty; i < st->clo_free_n; i++) {
            uint32_t extra = st->clo_free[i];
            int e2 = 0;
            pyl_value nk = api->new_int(vm, (int64_t)extra);
            if (api->pending(vm) || nk == PYL_UNDEF)
                return fail();
            api->setitem(vm, clo_roots, nk, PYL_NONE, &e2);
            if (e2 || api->pending(vm))
                return fail();
        }
        st->clo_free_dirty = st->clo_free_n;
    }
    pyl_value pair = api->new_list(vm);
    if (api->pending(vm) || pair == PYL_UNDEF)
        return fail();
    if (api->list_push(vm, pair, r->callable) != 0 || api->pending(vm))
        return fail();
    if (api->list_push(vm, pair, r->wrapper) != 0 || api->pending(vm))
        return fail();
    // pair → setitem/list_push 之间无 GC 安全点；clo_roots 本身是模块根
    if (has_reuse) {
        int e2 = 0;
        pyl_value k = api->new_int(vm, (int64_t)reuse_slot);
        if (api->pending(vm) || k == PYL_UNDEF)
            return fail();
        api->setitem(vm, clo_roots, k, pair, &e2);
        if (e2 || api->pending(vm))
            return fail();
        c->root_slot = (int32_t)reuse_slot;
        reuse_pending = false;
    } else {
        int64_t sz = api->len(vm, clo_roots, NULL);
        if (api->pending(vm) || sz < 0 || sz > 0x7FFFFFFF)
            return fail();
        if (api->list_push(vm, clo_roots, pair) != 0 || api->pending(vm))
            return fail();
        c->root_slot = (int32_t)sz;
    }
    return 0;
}

// make_closure(rspec:int, argtypes:list, callable, wrapper) → [box, code_addr]
static pyl_value f_make_closure(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 4) {
        api->raise(vm, "make_closure expects (rspec, argtypes, callable, wrapper)");
        return PYL_UNDEF;
    }
    CtState *st = ct_state(api, vm);
    int64_t rspec = ct_arg_int(api, vm, 0, "make_closure");
    if (api->pending(vm))
        return PYL_UNDEF;
    pyl_value at_list = api->arg(vm, 1);
    pyl_value callable = api->arg(vm, 2);
    pyl_value wrapper = api->arg(vm, 3);
    int64_t nt = api->len(vm, at_list, NULL);
    if (nt < 0 || nt > 64) {
        api->raise(vm, "make_closure: bad argtype count");
        return PYL_UNDEF;
    }
    uint32_t n = (uint32_t)nt;

    // 先在栈上解析 argtypes（此间 new_int 可 OOM 长跳，但尚无 C 资源，免费）。
    ffi_type *at[65]; // 解析后再拷进 c->at_owns（cif 生命周期 = 闭包）
    int64_t aspecs[64];
    for (uint32_t i = 0; i < n; i++) {
        int err = 0;
        pyl_value tv = api->getitem(vm, at_list, api->new_int(vm, (int64_t)i), &err);
        if (err) {
            api->raise(vm, "make_closure: argtypes read failed");
            return PYL_UNDEF;
        }
        int ok = 0;
        int64_t k = api->as_int(vm, tv, &ok);
        if (!ok) {
            api->raise(vm, "make_closure: bad argtype");
            return PYL_UNDEF;
        }
        ffi_type *ft = ct_spec_ffi(k);
        if (!ft) {
            api->raise(vm, "make_closure: bad argtype kind %lld", (long long)k);
            return PYL_UNDEF;
        }
        at[i] = ft;
        aspecs[i] = k;
    }
    at[n] = NULL;
    ffi_type *rt = (rspec == K_VOID) ? &ffi_type_void : ct_spec_ffi(rspec);
    if (!rt) {
        api->raise(vm, "make_closure: bad restype");
        return PYL_UNDEF;
    }

    CtClo *c = (CtClo *)calloc(1, sizeof(CtClo));
    if (!c) {
        api->raise(vm, "make_closure: out of memory");
        return PYL_UNDEF;
    }
    c->api = api;
    c->vm = vm;
    c->st = st;
    c->root_slot = -1;
    c->rspec = rspec;
    c->nfixed_specs = (int32_t)n;
    memcpy(c->at_owns, at, ((size_t)n + 1) * sizeof(ffi_type *));
    memcpy(c->aspecs, aspecs, (size_t)n * sizeof(int64_t));
#ifdef _WIN32
    c->owner_tid = GetCurrentThreadId();
#else
    c->owner_tid = pthread_self();
#endif
    if (ffi_prep_cif(&c->cif, FFI_DEFAULT_ABI, n, rt, c->at_owns) != FFI_OK) {
        free(c);
        api->raise(vm, "make_closure: ffi_prep_cif failed");
        return PYL_UNDEF;
    }

    void *code = NULL;
    c->clo = (ffi_closure *)ffi_closure_alloc(sizeof(ffi_closure), &code);
    if (!c->clo || !code) {
        if (c->clo)
            ffi_closure_free(c->clo);
        free(c);
        api->raise(vm, "make_closure: ffi_closure_alloc failed");
        return PYL_UNDEF;
    }
    c->code = code;
    if (ffi_prep_closure_loc(c->clo, &c->cif, ct_clo_bind, c, code) != FFI_OK) {
        ffi_closure_free(c->clo);
        free(c);
        api->raise(vm, "make_closure: ffi_prep_closure_loc failed");
        return PYL_UNDEF;
    }
    {
        CloRootReq r;
        pyl_value e = PYL_NONE;
        r.c = c;
        r.callable = callable;
        r.wrapper = wrapper;
        if (api->pcall_native(vm, clo_root_cb, &r, &e)) {
            ct_clo_free(c);
            api->raise_value(vm, e);
            return PYL_UNDEF; // C 帧正常返回；pending 由 ext 边界重抛
        }
    }
    pyl_value box = ct_new_obj_protected(api, vm, &g_clo_hooks, c, ct_clo_free, c);
    if (api->pending(vm))
        return PYL_UNDEF; // on_fail 已释放 c
    // box → new_list → list_push 之间只有分配、无 GC 安全点
    pyl_value out = api->new_list(vm);
    api->list_push(vm, out, box);
    api->list_push(vm, out, api->new_int_u64(vm, (uint64_t)(uintptr_t)code));
    return out;
}

// long_size → int：本机 C sizeof(long) 真值（LLP64/Win=4，LP64/POSIX=8）——c_long 宽度的平台分派源
static pyl_value f_long_size(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    (void)vm;
    return api->new_int(vm, (long long)sizeof(long));
}

// ---------------- wchar 族 ----
// 平台真值：Win wchar_t=2B(UTF-16 码元)，POSIX=4B(UTF-32)。

// K_WCHAR=13 / K_WCP=14 已并入顶部枚举（勿重复声明）
static int ct_wchar_is_2(void) { return sizeof(wchar_t) == 2; }

// UTF-8 → wchar 缓冲（NUL 终止）。
static int64_t ct_utf8_to_wchar(const char *s, size_t n, wchar_t *out, size_t cap) {
    int64_t cnt = 0;
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        int64_t need;
        if (c < 0x80) {
            cp = c;
            need = 1;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            need = 2;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            need = 3;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            need = 4;
        } else
            return -1;
        if (i + (size_t)need > n)
            return -1;
        for (int64_t k = 1; k < need; k++) {
            unsigned char cc = (unsigned char)s[i + (size_t)k];
            if ((cc & 0xC0) != 0x80)
                return -1;
            cp = (cp << 6) | (cc & 0x3F);
        }
        // 过长编码/超界/代理区拒绝
        if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) || (need == 4 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF))
            return -1;
        i += (size_t)need;
        if (ct_wchar_is_2() && cp > 0xFFFF) {
            if (out) {
                if ((size_t)cnt + 1 >= cap)
                    return -1;
                out[cnt] = (wchar_t)(0xD800 + ((cp - 0x10000) >> 10));
                out[cnt + 1] = (wchar_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
            }
            cnt += 2;
        } else {
            if (out) {
                if ((size_t)cnt >= cap)
                    return -1;
                out[cnt] = (wchar_t)cp;
            }
            cnt++;
        }
    }
    return cnt;
}

// wchar 缓冲 → UTF-8 Str（语言侧字符串恒 UTF-8）。
static char *ct_wchar_to_utf8(const wchar_t *w, int64_t len, size_t *out_n) {
    size_t cap = (size_t)(len * 4 + 1);
    char *buf = (char *)malloc(cap);
    if (!buf)
        return NULL;
    size_t o = 0;
    for (int64_t i = 0; i < len; i++) {
        uint32_t cp = (uint32_t)w[i];
        if (ct_wchar_is_2() && cp >= 0xD800 && cp <= 0xDBFF && i + 1 < len) {
            uint32_t lo = (uint32_t)w[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            }
        }
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            cp = 0xFFFD;
        if (cp < 0x80)
            buf[o++] = (char)cp;
        else if (cp < 0x800) {
            buf[o++] = (char)(0xC0 | (cp >> 6));
            buf[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            buf[o++] = (char)(0xE0 | (cp >> 12));
            buf[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            buf[o++] = (char)(0xF0 | (cp >> 18));
            buf[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            buf[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            buf[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    buf[o] = 0;
    if (out_n)
        *out_n = o;
    return buf;
}

// wchar 串长（NUL 终止扫描，cap 上限防护）
static int64_t ct_wstrlen(const wchar_t *w, int64_t cap) {
    int64_t n = 0;
    while (n < cap && w[n])
        n++;
    return n;
}

static pyl_value f_wchar_size(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    (void)vm;
    return api->new_int(vm, (long long)sizeof(wchar_t));
}

// make_wstr_box(str) → [box, addr]：NUL 终止 wchar 拷贝（c_wchar_p 字段/实例赋值通道）
static pyl_value f_make_wstr_box(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs != 1) {
        api->raise(vm, "make_wstr_box expects (str)");
        return PYL_UNDEF;
    }
    size_t n = 0;
    const char *s = api->str_data(vm, api->arg(vm, 0), &n);
    if (!s) {
        api->raise(vm, "make_wstr_box: expected str");
        return PYL_UNDEF;
    }
    int64_t need = ct_utf8_to_wchar(s, n, NULL, 0);
    if (need < 0) {
        api->raise(vm, "make_wstr_box: invalid UTF-8");
        return PYL_UNDEF;
    }
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!w) {
        api->raise(vm, "make_wstr_box: out of memory");
        return PYL_UNDEF;
    }
    ct_utf8_to_wchar(s, n, w, (size_t)need + 1);
    w[need] = 0;
    CtBuf *b = (CtBuf *)malloc(sizeof(CtBuf));
    if (!b) {
        free(w);
        api->raise(vm, "make_wstr_box: out of memory");
        return PYL_UNDEF;
    }
    b->data = (unsigned char *)w;
    b->size = (uint32_t)(((size_t)need + 1) * sizeof(wchar_t));
    pyl_value box = ct_new_obj_protected(api, vm, &g_buf_hooks, b, ct_buf_free, b);
    if (api->pending(vm))
        return PYL_UNDEF; // on_fail 已释放 b
    // box → new_list → list_push 之间只有分配、无 GC 安全点
    pyl_value out = api->new_list(vm);
    api->list_push(vm, out, box);
    api->list_push(vm, out, api->new_int_u64(vm, (uint64_t)(uintptr_t)w));
    return out;
}

// read_wstr(addr[, max_units]) → str（wstring_at 通道）
static pyl_value f_read_wstr(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    if (nargs < 1 || nargs > 2) {
        api->raise(vm, "read_wstr expects (addr[, max])");
        return PYL_UNDEF;
    }
    int64_t addr = ct_arg_int(api, vm, 0, "read_wstr");
    if (api->pending(vm))
        return PYL_UNDEF;
    int64_t mx = nargs == 2 ? ct_arg_int(api, vm, 1, "read_wstr") : (1 << 20);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (mx < 0 || mx > (1 << 24)) {
        api->raise(vm, "read_wstr: bad max");
        return PYL_UNDEF;
    }
    if (addr == 0) {
        api->raise(vm, "read_wstr: null address");
        return PYL_UNDEF;
    }
    const wchar_t *w = (const wchar_t *)(uintptr_t)addr;
    int64_t len = ct_wstrlen(w, mx);
    size_t un = 0;
    char *u = ct_wchar_to_utf8(w, len, &un);
    if (!u) {
        api->raise(vm, "read_wstr: out of memory");
        return PYL_UNDEF;
    }
    {
        pyl_value out = ct_new_str_protected(api, vm, u, un, free, u);
        if (api->pending(vm))
            return PYL_UNDEF; // on_fail 已释放 u
        free(u);
        return out;
    }
}

// ---------------- 模块入口 ----
extern "C" pyl_value pyl_module__ctypes(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value m = api->new_module(vm, "_ctypes");
    // per-VM 状态：首次导入创建并登记析构；重复导入必须沿用同一根表——旧闭包的 root_slot
    // 是旧表下标，换表会让它们指向新表的无关槽（或越界），free 链也会串槽。
    CtState *st = ct_state(api, vm);
    pyl_value clo_roots;
    if (st && st->clo_roots != PYL_NONE && st->clo_roots != 0) {
        clo_roots = st->clo_roots;
    } else {
        clo_roots = api->new_list(vm);
        if (!st) {
            st = (CtState *)calloc(1, sizeof(CtState));
            if (!st) {
                api->raise(vm, "_ctypes: out of memory");
                return PYL_UNDEF;
            }
            st->api = api;
            st->vm = vm;
            if (api->vm_state_set(vm, &ct_state_key, st, ct_state_free) != 0) {
                free(st);
                api->raise(vm, "_ctypes: cannot register VM state");
                return PYL_UNDEF;
            }
            st->clo_roots = PYL_NONE; // 未初始化变量不得被当成句柄
        }
        st->clo_roots = clo_roots;
        api->handle_retain_slot(vm, &st->clo_roots);
    }
    // 不重置 st->clo_free_n：闭包 root_slot 是同一张 clo_roots 的下标，free 链与表同寿命；
    // 重导入清空计数会把已回收槽位全部变成不可复用的 NONE 项（单调泄漏）。
    // _clo_roots 也不暴露给脚本：持久句柄（handle_retain_slot）已保活，脚本可写会破坏闭包
    // 回调的 callable/wrapper 绑定。
    api->module_set(vm, m, "ffi_version", api->new_function(vm, f_ffi_version, NULL));
    api->module_set(vm, m, "load_library", api->new_function(vm, f_load_library, NULL));
    api->module_set(vm, m, "find_symbol", api->new_function(vm, f_find_symbol, NULL));
    api->module_set(vm, m, "make_buffer", api->new_function(vm, f_make_buffer, NULL));
    api->module_set(vm, m, "make_struct", api->new_function(vm, f_make_struct, NULL));
    api->module_set(vm, m, "getfield", api->new_function(vm, f_getfield, NULL));
    api->module_set(vm, m, "setfield", api->new_function(vm, f_setfield, NULL));
    api->module_set(vm, m, "setfields_many", api->new_function(vm, f_setfields_many, NULL));
    api->module_set(vm, m, "getfields_many", api->new_function(vm, f_getfields_many, NULL));
    api->module_set(vm, m, "read_bytes", api->new_function(vm, f_read_bytes, NULL));
    api->module_set(vm, m, "write_bytes", api->new_function(vm, f_write_bytes, NULL));
    api->module_set(vm, m, "memset_addr", api->new_function(vm, f_memset_addr, NULL));
    api->module_set(vm, m, "memmove_addr", api->new_function(vm, f_memmove_addr, NULL));
    api->module_set(vm, m, "call_function", api->new_function(vm, f_call_function, NULL));
    api->module_set(vm, m, "make_bytes_box", api->new_function(vm, f_make_bytes_box, NULL));
    api->module_set(vm, m, "read_cstr", api->new_function(vm, f_read_cstr, NULL));
    api->module_set(vm, m, "make_closure", api->new_function(vm, f_make_closure, NULL));
    api->module_set(vm, m, "long_size", api->new_function(vm, f_long_size, NULL));
    api->module_set(vm, m, "wchar_size", api->new_function(vm, f_wchar_size, NULL));
    api->module_set(vm, m, "make_wstr_box", api->new_function(vm, f_make_wstr_box, NULL));
    api->module_set(vm, m, "read_wstr", api->new_function(vm, f_read_wstr, NULL));
    return m;
} catch (...) {
    return api->raise(vm, "_ctypes: C++ exception escaped plugin entry");
}

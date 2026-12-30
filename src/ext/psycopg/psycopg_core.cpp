// psycopg_core.cpp — 外置 _psycopg.pil：libpq 原生低层（句柄 + 原语），即上游 psycopg.pq 那一层
// ============================================================================
// 设计见 docs/psycopg驱动设计.md；分工见 psycopg_internal.h。本文件：加载器、模块入口、
// 模块级函数（阻塞/非阻塞连接、conninfo、无连接转义、ping）、抛错与实参辅助。
//
// 运行期动态加载 libpq（Windows: libpq.dll；macOS: libpq.dylib / libpq.5.dylib；其他:
// libpq.so.5 / libpq.so），不 vendor 源码、不链接导入库。缺库时 import _psycopg 仍成功，
// available() 为 0，要用库的函数抛 db.dbapi.OperationalError。
//
// 可选符号按 PQlibVersion() 门控（见 libpq_abi.h 文件头）：缺失只降级对应功能。
// 与上游 ctypes 实现不同，这里不调 PQinitOpenSSL：本进程的 OpenSSL 可能尚未初始化，
// 交给 libpq 按默认方式完整初始化（幂等、引用计数）。
// ============================================================================

#include "psycopg_internal.h"

#include <atomic>
#include <mutex>
#include <stdarg.h>
#include <stdint.h> // SIZE_MAX
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <wchar.h>
#include <windows.h>
typedef HMODULE lib_t;
#else
#include <dlfcn.h>
typedef void *lib_t;
#endif

LibpqApi g_pg;
std::atomic<int> g_pg_ok{0};
int g_pg_version;
char g_pg_err[512];
static lib_t g_lib; // 进程常驻：不卸载（g_pg 的函数指针指向库内）

const char PG_DIAG_CODES[PG_NDIAG] = {LPQ_PG_DIAG_SEVERITY,           LPQ_PG_DIAG_SEVERITY_NONLOCALIZED,
                                      LPQ_PG_DIAG_SQLSTATE,           LPQ_PG_DIAG_MESSAGE_PRIMARY,
                                      LPQ_PG_DIAG_MESSAGE_DETAIL,     LPQ_PG_DIAG_MESSAGE_HINT,
                                      LPQ_PG_DIAG_STATEMENT_POSITION, LPQ_PG_DIAG_INTERNAL_POSITION,
                                      LPQ_PG_DIAG_INTERNAL_QUERY,     LPQ_PG_DIAG_CONTEXT,
                                      LPQ_PG_DIAG_SCHEMA_NAME,        LPQ_PG_DIAG_TABLE_NAME,
                                      LPQ_PG_DIAG_COLUMN_NAME,        LPQ_PG_DIAG_DATATYPE_NAME,
                                      LPQ_PG_DIAG_CONSTRAINT_NAME,    LPQ_PG_DIAG_SOURCE_FILE,
                                      LPQ_PG_DIAG_SOURCE_LINE,        LPQ_PG_DIAG_SOURCE_FUNCTION};

static std::mutex g_lock; // 串行化并发首次加载

// ---------------------------------------------------------------- 加载器

static void *g_sym(const char *name) {
#ifdef _WIN32
    return (void *)GetProcAddress(g_lib, name);
#else
    return dlsym(g_lib, name);
#endif
}

#define SYM(field, name)                                                                                               \
    do {                                                                                                               \
        *(void **)(&g_pg.field) = g_sym(name);                                                                         \
        if (!g_pg.field)                                                                                               \
            missing = name;                                                                                            \
    } while (0)

// 可缺省符号：缺失只降级对应功能（版本门控见 PG_REQUIRE），不影响加载
#define SYMOPT(field, name) (*(void **)(&g_pg.field) = g_sym(name))

// 诊断：最后一次按完整路径加载失败的路径与系统错误码（经 load_error() 可见）
static char g_try_path[1200];
static unsigned long g_try_err;

#ifdef _WIN32
static HMODULE load_under(const wchar_t *dir, const char *name) {
    wchar_t wn[256], full[1300];
    int k = 0;
    const char *s = name;
    while (*s && k < 255)
        wn[k++] = (wchar_t)(unsigned char)*s++;
    wn[k] = 0;
    lstrcpyW(full, dir);
    lstrcatW(full, wn);
    HMODULE h = LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    // 只记第一次（.pil 同目录——部署的主路径）失败的详情
    if (!h && !g_try_path[0]) {
        g_try_err = (unsigned long)GetLastError();
        WideCharToMultiByte(CP_UTF8, 0, full, -1, g_try_path, sizeof g_try_path - 1, NULL, NULL);
    }
    return h;
}
#endif

static lib_t load_one(const char *name) {
#ifdef _WIN32
    // 1) .pil 同目录（部署形态：可执行 + Lib/{_psycopg.pil,libpq.dll}）。ALTERED_SEARCH_PATH 让
    //    libpq 自己的依赖（libintl-8 → libiconv-2、libssl/libcrypto）也从该目录解析
    wchar_t self[1024];
    HMODULE mod = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&load_one, &mod);
    if (mod && GetModuleFileNameW(mod, self, 1024)) {
        wchar_t *slash = wcsrchr(self, L'\\');
        if (slash) {
            slash[1] = 0;
            HMODULE h = load_under(self, name);
            if (h)
                return h;
        }
    }
    // 2) 可执行同目录（可执行 + Lib/ 之外另放 libpq.dll 的形态）
    wchar_t exe[1024];
    if (GetModuleFileNameW(NULL, exe, 1024)) {
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (slash) {
            slash[1] = 0;
            HMODULE h = load_under(exe, name);
            if (h)
                return h;
        }
    }
    // 3) 系统搜索序
    return LoadLibraryA(name);
#else
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}

int pg_api_init(void) {
    static const char *names[] = {
#ifdef _WIN32
        "libpq.dll",
#elif defined(__APPLE__)
        "libpq.dylib",
        "libpq.5.dylib",
#else
        "libpq.so.5",
        "libpq.so",
#endif
    };
    static int g_pg_failed; // 符号缺失属永久失败：缓存避免并发重试反复加载/覆盖句柄
    const char *missing = NULL;
    size_t i;
    std::lock_guard<std::mutex> lock(g_lock); // 各出口自动解锁
    if (g_pg_ok.load(std::memory_order_acquire)) {
        return 1;
    }
    if (g_pg_failed) {
        return 0;
    }
    for (i = 0; i < sizeof names / sizeof names[0]; i++) {
        g_lib = load_one(names[i]);
        if (g_lib)
            break;
    }
    if (!g_lib) {
#ifdef _WIN32
        snprintf(g_pg_err, sizeof g_pg_err, "libpq library not found: %s (system error %lu)",
                 g_try_path[0] ? g_try_path : "not next to the plugin or the executable", g_try_err);
#else
        const char *de = dlerror();
        snprintf(g_pg_err, sizeof g_pg_err, "libpq library not found%s%s", de ? ": " : "", de ? de : "");
#endif
        return 0;
    }
    SYM(connectdb, "PQconnectdb");
    SYM(connect_start, "PQconnectStart");
    SYM(connect_poll, "PQconnectPoll");
    SYM(finish, "PQfinish");
    SYM(conndefaults, "PQconndefaults");
    SYM(conninfo_parse, "PQconninfoParse");
    SYM(conninfo, "PQconninfo");
    SYM(conninfo_free, "PQconninfoFree");
    SYM(reset_start, "PQresetStart");
    SYM(reset_poll, "PQresetPoll");
    SYM(reset, "PQreset");
    SYM(get_cancel, "PQgetCancel");
    SYM(free_cancel, "PQfreeCancel");
    SYM(cancel, "PQcancel");
    SYM(db, "PQdb");
    SYM(user, "PQuser");
    SYM(pass, "PQpass");
    SYM(host, "PQhost");
    SYM(port, "PQport");
    SYM(tty, "PQtty");
    SYM(options, "PQoptions");
    SYM(status, "PQstatus");
    SYM(transaction_status, "PQtransactionStatus");
    SYM(parameter_status, "PQparameterStatus");
    SYM(protocol_version, "PQprotocolVersion");
    SYM(server_version, "PQserverVersion");
    SYM(error_message, "PQerrorMessage");
    SYM(socket, "PQsocket");
    SYM(backend_pid, "PQbackendPID");
    SYM(connection_needs_password, "PQconnectionNeedsPassword");
    SYM(connection_used_password, "PQconnectionUsedPassword");
    SYM(set_notice_receiver, "PQsetNoticeReceiver");
    SYM(exec, "PQexec");
    SYM(exec_params, "PQexecParams");
    SYM(prepare, "PQprepare");
    SYM(exec_prepared, "PQexecPrepared");
    SYM(send_query, "PQsendQuery");
    SYM(send_query_params, "PQsendQueryParams");
    SYM(send_prepare, "PQsendPrepare");
    SYM(send_query_prepared, "PQsendQueryPrepared");
    SYM(set_single_row_mode, "PQsetSingleRowMode");
    SYM(get_result, "PQgetResult");
    SYM(is_busy, "PQisBusy");
    SYM(consume_input, "PQconsumeInput");
    SYM(notifies, "PQnotifies");
    SYM(put_copy_data, "PQputCopyData");
    SYM(put_copy_end, "PQputCopyEnd");
    SYM(get_copy_data, "PQgetCopyData");
    SYM(setnonblocking, "PQsetnonblocking");
    SYM(isnonblocking, "PQisnonblocking");
    SYM(flush, "PQflush");
    SYM(result_status, "PQresultStatus");
    SYM(result_error_message, "PQresultErrorMessage");
    SYM(result_error_field, "PQresultErrorField");
    SYM(ntuples, "PQntuples");
    SYM(nfields, "PQnfields");
    SYM(binary_tuples, "PQbinaryTuples");
    SYM(fname, "PQfname");
    SYM(ftable, "PQftable");
    SYM(ftablecol, "PQftablecol");
    SYM(fformat, "PQfformat");
    SYM(ftype, "PQftype");
    SYM(fsize, "PQfsize");
    SYM(fmod, "PQfmod");
    SYM(cmd_status, "PQcmdStatus");
    SYM(oid_value, "PQoidValue");
    SYM(cmd_tuples, "PQcmdTuples");
    SYM(getvalue, "PQgetvalue");
    SYM(getlength, "PQgetlength");
    SYM(getisnull, "PQgetisnull");
    SYM(nparams, "PQnparams");
    SYM(paramtype, "PQparamtype");
    SYM(describe_prepared, "PQdescribePrepared");
    SYM(describe_portal, "PQdescribePortal");
    SYM(send_describe_prepared, "PQsendDescribePrepared");
    SYM(send_describe_portal, "PQsendDescribePortal");
    SYM(clear, "PQclear");
    SYM(freemem, "PQfreemem");
    SYM(make_empty_result, "PQmakeEmptyPGresult");
    SYM(set_result_attrs, "PQsetResultAttrs");
    SYM(escape_string_conn, "PQescapeStringConn");
    SYM(escape_literal, "PQescapeLiteral");
    SYM(escape_identifier, "PQescapeIdentifier");
    SYM(escape_bytea_conn, "PQescapeByteaConn");
    SYM(unescape_bytea, "PQunescapeBytea");
    SYM(escape_string, "PQescapeString");
    SYM(escape_bytea, "PQescapeBytea");
    SYM(lib_version, "PQlibVersion");
    SYM(ping, "PQping");
    // 可选符号（按 PQlibVersion 门控）
    SYMOPT(encrypt_password_conn, "PQencryptPasswordConn");   /* ≥ 10 */
    SYMOPT(hostaddr, "PQhostaddr");                           /* ≥ 12 */
    SYMOPT(pipeline_status, "PQpipelineStatus");              /* ≥ 14 */
    SYMOPT(enter_pipeline_mode, "PQenterPipelineMode");       /* ≥ 14 */
    SYMOPT(exit_pipeline_mode, "PQexitPipelineMode");         /* ≥ 14 */
    SYMOPT(pipeline_sync, "PQpipelineSync");                  /* ≥ 14 */
    SYMOPT(send_flush_request, "PQsendFlushRequest");         /* ≥ 14 */
    SYMOPT(connection_used_gssapi, "PQconnectionUsedGSSAPI"); /* ≥ 16 */
    SYMOPT(cancel_create, "PQcancelCreate");                  /* ≥ 17 */
    SYMOPT(cancel_start, "PQcancelStart");                    /* ≥ 17 */
    SYMOPT(cancel_blocking, "PQcancelBlocking");              /* ≥ 17 */
    SYMOPT(cancel_poll, "PQcancelPoll");                      /* ≥ 17 */
    SYMOPT(cancel_status, "PQcancelStatus");                  /* ≥ 17 */
    SYMOPT(cancel_socket, "PQcancelSocket");                  /* ≥ 17 */
    SYMOPT(cancel_error_message, "PQcancelErrorMessage");     /* ≥ 17 */
    SYMOPT(cancel_reset, "PQcancelReset");                    /* ≥ 17 */
    SYMOPT(cancel_finish, "PQcancelFinish");                  /* ≥ 17 */
    SYMOPT(close_prepared, "PQclosePrepared");                /* ≥ 17 */
    SYMOPT(close_portal, "PQclosePortal");                    /* ≥ 17 */
    SYMOPT(send_close_prepared, "PQsendClosePrepared");       /* ≥ 17 */
    SYMOPT(send_close_portal, "PQsendClosePortal");           /* ≥ 17 */
    SYMOPT(set_chunked_rows_mode, "PQsetChunkedRowsMode");    /* ≥ 17 */
    SYMOPT(change_password, "PQchangePassword");              /* ≥ 17 */
    SYMOPT(full_protocol_version, "PQfullProtocolVersion");   /* ≥ 18 */
    SYMOPT(ssl_in_use, "PQsslInUse");                         /* ≥ 9.5；缺失视为未加密 */
    if (missing) {
        snprintf(g_pg_err, sizeof g_pg_err, "libpq symbol missing: %s", missing);
        g_pg_failed = 1;
        return 0;
    }
    g_pg_version = g_pg.lib_version();
    g_pg_ok.store(1, std::memory_order_release);
    return 1;
}

void pg_ensure_lib(const pyl_ApiV1 *api, pyl_vm *vm) {
    if (!g_pg_ok.load(std::memory_order_acquire) && !pg_api_init()) {
        char err_copy[sizeof g_pg_err];
        {
            std::lock_guard<std::mutex> lock(g_lock);
            memcpy(err_copy, g_pg_err, sizeof g_pg_err);
        }
        err_copy[sizeof err_copy - 1] = 0;
        pg_raise_db(api, vm, "OperationalError", "%s", err_copy);
        return;
    }
}

// ---------------------------------------------------------------- 抛错

// 把格式串展开进 buf（超长截断）
static void format_into(char *buf, size_t cap, const char *fmt, va_list ap) {
    vsnprintf(buf, cap, fmt, ap);
    buf[cap - 1] = 0;
}

void pg_raise_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    format_into(buf, sizeof buf, fmt, ap);
    va_end(ap);
    api->raise_exception(vm, "builtins", cls, buf);
    return;
}

// 按类名抛 db 异常：驱动脚本层已加载 → 优先抛 psycopg.errors 里的同类（它同时是
// db.dbapi 同类的子类，两种 except 都能接）；未加载（裸用 _psycopg）→ 回落 db.dbapi
static void raise_named(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *msg) {
    int err = 0;
    pyl_value exc = api->new_exception(vm, PG_ERR_MODULE, cls, msg, &err);
    if (api->pending(vm))
        return;
    if (!err) {
        api->raise_value(vm, exc);
        return;
    }
    api->raise_exception(vm, PG_EXC_MODULE, cls, msg);
    return;
}

void pg_raise_db(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    format_into(buf, sizeof buf, fmt, ap);
    va_end(ap);
    raise_named(api, vm, cls, buf);
    return;
}

// PQerrorMessage 的副本：去掉结尾换行，以及开头的严重级别前缀（"ERROR:  " 一类，只认
// ASCII 大写词；本地化消息的原样保留——完整的剥离在脚本层 get_error_message 里做）
void pg_clean_conn_error(const char *em, char *buf, size_t cap) {
    size_t n, start = 0;
    if (cap == 0)
        return;
    if (cap > 4096)
        cap = 4096; // 调用方的缓冲都是几百字节；给定上界也让 gcc 的范围分析成立
    if (!em)
        em = "";
    n = strlen(em);
    if (n >= cap)
        n = cap - 1;
    memcpy(buf, em, n);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0; // libpq 的消息带结尾换行
    {
        size_t w = 0;
        while (start + w < n && ((buf[start + w] >= 'A' && buf[start + w] <= 'Z') || buf[start + w] == '_'))
            w++;
        if (w >= 3 && buf[start + w] == ':') {
            size_t k = start + w + 1;
            while (k < n && (buf[k] == ' ' || buf[k] == '\t'))
                k++;
            start = k;
        }
    }
    if (start)
        memmove(buf, buf + start, n - start + 1);
}

void pg_raise_conn_error(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, const char *what) {
    char msg[384];
    const char *em = conn ? g_pg.error_message(conn) : NULL;
    if (!em || !*em) {
        pg_raise_db(api, vm, "OperationalError", "%s failed", what);
        return;
    }
    pg_clean_conn_error(em, msg, sizeof msg);
    pg_raise_db(api, vm, "OperationalError", "%s failed: %s", what, msg);
    return;
}

void pg_need_version(const pyl_ApiV1 *api, pyl_vm *vm, int ver, const char *what) {
    char buf[160];
    snprintf(buf, sizeof buf, "%s requires libpq >= %d", what, ver / 10000);
    raise_named(api, vm, "NotSupportedError", buf);
    return;
}

// ---------------------------------------------------------------- 受保护调用

void pg_guard(const pyl_ApiV1 *api, pyl_vm *vm, pyl_pcall_native_fn fn, void *ud) {
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, fn, ud, &e)) {
        api->raise_value(vm, e); // v9：只登记 pending（已有 pending 时不覆盖 OOM 异常）
        return;
    }
}

// ---------------------------------------------------------------- 实参辅助

pyl_value pg_arg_or_kw(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *name) {
    pyl_value v = api->arg(vm, i);
    if (v != PYL_UNDEF)
        return v;
    return name ? api->kwarg(vm, name) : PYL_UNDEF;
}

int pg_is_absent(pyl_value v) { return v == PYL_UNDEF || v == PYL_NONE; }

// 值的类型名（v6 type_name：不分配、不执行用户代码；指针只到下次 api 调用）。只用于报错文案
const char *pg_type_name(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    const char *tn = api->type_name ? api->type_name(vm, v) : NULL;
    return tn ? tn : "?";
}

const void *pg_buffer_ptr(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, size_t *out_len) {
    size_t n = 0;
    const void *p = NULL;
    int bad = 0, err = 0, t;
    if (v == PYL_UNDEF) {
        pg_raise_builtin(api, vm, "TypeError", "missing required argument '%s'", argname);
        return NULL;
    }
    t = api->type(vm, v);
    // bytes/bytearray 走 PYL_T_BYTES；memoryview 与其它句柄类走 PYL_T_OTHER，由 bytes_data
    // 探测是否真是缓冲。其余类型直接拒绝——否则空容器（如 []）会被当成"空缓冲"放过
    if (t == PYL_T_STR)
        p = api->str_data(vm, v, &n);
    else if (t == PYL_T_BYTES)
        p = api->bytes_data(vm, v, &n);
    else if (t == PYL_T_OTHER) {
        p = api->bytes_data(vm, v, &n);
        if (!p) {
            // 空缓冲的指针可为 NULL：用 len() 区分"空"与"不是缓冲"
            int64_t len = api->len(vm, v, &err);
            bad = (err || len != 0);
        }
    } else
        bad = 1;
    if (bad) {
        pg_raise_builtin(api, vm, "TypeError", "%s must be bytes, got %s", argname, pg_type_name(api, vm, v));
        return NULL;
    }
    *out_len = p ? n : 0;
    return p;
}

int64_t pg_arg_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, int64_t dflt) {
    int ok = 0;
    int64_t x;
    if (pg_is_absent(v))
        return dflt;
    x = api->as_int(vm, v, &ok);
    if (!ok) {
        pg_raise_builtin(api, vm, "TypeError", "%s must be an integer, got %s", argname, pg_type_name(api, vm, v));
        return -1;
    }
    return x;
}

pylua::MallocPtr<unsigned char[]> pg_bytes_dup(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname,
                                               size_t *out_len) {
    size_t n = 0;
    const void *p = pg_buffer_ptr(api, vm, v, argname, &n);
    if (api->pending(vm))
        return nullptr;
    if (n && memchr(p, 0, n)) { // libpq C 串契约：内嵌 NUL 会静默截断（L11）
        pg_raise_builtin(api, vm, "ValueError", "embedded null character");
        return nullptr;
    }
    pylua::MallocPtr<unsigned char[]> out(static_cast<unsigned char *>(malloc(n + 1)));
    if (!out) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return nullptr;
    }
    if (n)
        memcpy(out.get(), p, n);
    out[n] = 0;
    if (out_len)
        *out_len = n;
    return out;
}

// list/tuple 的第 i 个元素转成 Oid（None → 0）
// 精确根：v 是 seq 的子值，随实参区可达；调用方已校验 seq 为 list/tuple，无脚本重入。
static void oid_at(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value seq, int64_t i, const char *what, lpq_oid *out) {
    int err = 0, ok = 0;
    int64_t x;
    pyl_value v = api->seq_get(vm, seq, i, &err);
    *out = 0;
    if (err || v == PYL_UNDEF) {
        pg_raise_builtin(api, vm, "TypeError", "%s[%lld] is missing", what, (long long)i);
        return;
    }
    if (pg_is_absent(v))
        return;
    x = api->as_int(vm, v, &ok);
    if (!ok || x < 0 || x > 0xFFFFFFFFLL) {
        pg_raise_builtin(api, vm, "TypeError", "%s[%lld] must be an integer or None, got %s", what, (long long)i,
                         pg_type_name(api, vm, v));
        return;
    }
    *out = (lpq_oid)(uint32_t)x;
}

// 参数缓冲（pg_params_fill 专用）：只在出错路径拼 "param_values[i]" 名字。
static const void *param_buffer(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int64_t i, size_t *out_len) {
    size_t n = 0;
    const void *p = NULL;
    int bad = 0, err = 0, t = api->type(vm, v);
    if (t == PYL_T_STR)
        p = api->str_data(vm, v, &n);
    else if (t == PYL_T_BYTES)
        p = api->bytes_data(vm, v, &n);
    else if (t == PYL_T_OTHER) {
        p = api->bytes_data(vm, v, &n);
        if (!p) {
            int64_t len = api->len(vm, v, &err);
            bad = (err || len != 0);
        }
    } else
        bad = 1;
    *out_len = p ? n : 0;
    if (bad) {
        char nm[40];
        snprintf(nm, sizeof nm, "param_values[%lld]", (long long)i);
        pg_raise_builtin(api, vm, "TypeError", "%s must be bytes, got %s", nm, pg_type_name(api, vm, v));
        return NULL;
    }
    return p;
}

void pg_params_fill(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value values_v, pyl_value types_v, pyl_value formats_v,
                    PgParams *p) {
    int64_t n = 0, i;
    int err = 0, t;
    *p = PgParams{}; // 先清空（回收上次内容）：中途出错时已分配的部分随属主释放
    // param_values 缺省或 None → 无参数（同上游 if param_values）
    if (!pg_is_absent(values_v)) {
        t = api->type(vm, values_v);
        if (t != PYL_T_LIST && t != PYL_T_TUPLE) {
            pg_raise_builtin(api, vm, "TypeError", "param_values must be a list or tuple, got %s",
                             pg_type_name(api, vm, values_v));
            return;
        }
        n = api->len(vm, values_v, &err);
        if (err || n < 0 || n > 65535) {
            pg_raise_builtin(api, vm, "ValueError", "invalid number of parameters");
            return;
        }
    }
    p->n = (int)n;
    p->values.reset((char **)calloc((size_t)n + 1, sizeof(char *)));
    p->lengths.reset((int *)calloc((size_t)n + 1, sizeof(int)));
    p->formats.reset((int *)calloc((size_t)n + 1, sizeof(int)));
    p->types.reset((lpq_oid *)calloc((size_t)n + 1, sizeof(lpq_oid)));
    if (!p->values || !p->lengths || !p->formats || !p->types) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return;
    }
    // 单遍：逐参拷进可增长 arena（不再为"先算总长"二次 getitem；元素指针到下次 api
    // 调用即失效，所以拷完立刻取下一个）。values[i] 暂存"偏移+1"，扫完再换成指针。
    {
        size_t cap = 0, used = 0;
        pylua::MallocPtr<char[]> arena; // 参数副本区：填完整体移交 p->arena，中途出错随作用域释放
        bool is_seq = (api->type(vm, values_v) == PYL_T_LIST || api->type(vm, values_v) == PYL_T_TUPLE);
        for (i = 0; i < n; i++) {
            pyl_value v;
            const void *src;
            size_t ln = 0, need;
            if ((i & 1023) == 0)
                api->gc_poll(vm); // values_v 在实参区有根
            v = is_seq ? api->seq_get(vm, values_v, i, &err) : api->getitem(vm, values_v, api->new_int(vm, i), &err);
            if (err || v == PYL_UNDEF) {
                pg_raise_builtin(api, vm, "TypeError", "param_values[%lld] is missing", (long long)i);
                return;
            }
            if (api->type(vm, v) == PYL_T_NONE)
                continue;
            src = param_buffer(api, vm, v, i, &ln);
            if (api->pending(vm))
                return;
            if (ln > (size_t)INT_MAX) { // libpq 的 length 是 int：超出即截断成负数
                char nm[40];
                snprintf(nm, sizeof nm, "param_values[%lld]", (long long)i);
                pg_raise_builtin(api, vm, "ValueError", "%s is too large", nm);
                return;
            }
            need = ln + 1;
            if (need > SIZE_MAX - used) {
                pg_raise_builtin(api, vm, "MemoryError", "parameters too large");
                return;
            }
            if (used + need > cap) {
                size_t ncap = cap ? cap : 256;
                while (ncap < used + need) {
                    if (ncap > SIZE_MAX / 2) {
                        ncap = used + need;
                        break;
                    }
                    ncap *= 2;
                }
                if (!pylua::realloc_owned(arena, ncap)) {
                    pg_raise_builtin(api, vm, "MemoryError", "out of memory");
                    return;
                }
                cap = ncap;
            }
            if (ln)
                memcpy(arena.get() + used, src, ln);
            arena[used + ln] = 0;
            p->values[i] = (char *)(uintptr_t)(used + 1);
            p->lengths[i] = (int)ln;
            used += need;
        }
        char *base = arena.get();
        p->arena = std::move(arena);
        for (i = 0; i < n; i++)
            if (p->values[i])
                p->values[i] = base + ((uintptr_t)p->values[i] - 1);
    }
    if (!pg_is_absent(types_v)) {
        int64_t tn;
        t = api->type(vm, types_v);
        if (t != PYL_T_LIST && t != PYL_T_TUPLE) {
            pg_raise_builtin(api, vm, "TypeError", "param_types must be a list or tuple or None");
            return;
        }
        tn = api->len(vm, types_v, &err);
        if (err || tn != n) {
            pg_raise_builtin(api, vm, "ValueError", "got %lld param_values but %lld param_types", (long long)n,
                             (long long)tn);
            return;
        }
        for (i = 0; i < n; i++) {
            if ((i & 1023) == 0)
                api->gc_poll(vm);
            oid_at(api, vm, types_v, i, "param_types", &p->types[i]);
            if (api->pending(vm))
                return;
        }
    }
    if (!pg_is_absent(formats_v)) {
        int64_t fn_;
        t = api->type(vm, formats_v);
        if (t != PYL_T_LIST && t != PYL_T_TUPLE) {
            pg_raise_builtin(api, vm, "TypeError", "param_formats must be a list or tuple or None, got %s",
                             pg_type_name(api, vm, formats_v));
            return;
        }
        fn_ = api->len(vm, formats_v, &err);
        if (err || fn_ != n) {
            pg_raise_builtin(api, vm, "ValueError", "got %lld param_values but %lld param_formats", (long long)n,
                             (long long)fn_);
            return;
        }
        for (i = 0; i < n; i++) {
            lpq_oid f;
            if ((i & 1023) == 0)
                api->gc_poll(vm);
            oid_at(api, vm, formats_v, i, "param_formats", &f);
            if (api->pending(vm))
                return;
            p->formats[i] = (int)f;
        }
    }
    for (i = 0; i < n; i++) {
        if (p->values[i] && p->formats[i] == 0 && memchr(p->values[i], '\0', (size_t)p->lengths[i]) != nullptr) {
            pg_raise_builtin(api, vm, "ValueError", "text parameter[%lld] must not contain null bytes",
                             (long long)i);
            return;
        }
    }
}

void pg_types_fill(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value types_v, pylua::MallocPtr<lpq_oid[]> &out, int &out_n) {
    int64_t n, i;
    int err = 0, t;
    out.reset();
    out_n = 0;
    if (pg_is_absent(types_v))
        return;
    t = api->type(vm, types_v);
    if (t != PYL_T_LIST && t != PYL_T_TUPLE) {
        pg_raise_builtin(api, vm, "TypeError", "param_types must be a list or tuple or None, got %s",
                         pg_type_name(api, vm, types_v));
        return;
    }
    n = api->len(vm, types_v, &err);
    if (err || n < 0 || n > 65535) {
        pg_raise_builtin(api, vm, "ValueError", "invalid number of parameter types");
        return;
    }
    if (n == 0)
        return;
    out.reset((lpq_oid *)calloc((size_t)n, sizeof(lpq_oid)));
    if (!out) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return;
    }
    out_n = (int)n;
    for (i = 0; i < n; i++) {
        if ((i & 1023) == 0)
            api->gc_poll(vm); // types_v 在实参区有根；out 为 malloc 区
        oid_at(api, vm, types_v, i, "param_types", &out[i]);
        if (api->pending(vm))
            return;
    }
}

// ---------------------------------------------------------------- 缓冲 → bytes

// ---------------------------------------------------------------- conninfo

typedef struct {
    const pyl_ApiV1 *api;
    const lpq_conninfo_option *opts; // 借用：属主在调用方
    pyl_value out;
} ConninfoCtx;

static int conninfo_build_cb(pyl_vm *vm, void *ud) {
    ConninfoCtx *x = (ConninfoCtx *)ud;
    const pyl_ApiV1 *api = x->api;
    const lpq_conninfo_option *o;
    x->out = api->new_list(vm);
    for (o = x->opts; o->keyword; o++) {
        pyl_value items[7];
        items[0] = api->new_bytes(vm, o->keyword, strlen(o->keyword));
        items[1] = o->envvar ? api->new_bytes(vm, o->envvar, strlen(o->envvar)) : PYL_NONE;
        items[2] = o->compiled ? api->new_bytes(vm, o->compiled, strlen(o->compiled)) : PYL_NONE;
        items[3] = o->val ? api->new_bytes(vm, o->val, strlen(o->val)) : PYL_NONE;
        items[4] = o->label ? api->new_bytes(vm, o->label, strlen(o->label)) : PYL_NONE;
        items[5] = o->dispchar ? api->new_bytes(vm, o->dispchar, strlen(o->dispchar)) : PYL_NONE;
        items[6] = api->new_int(vm, o->disp_size);
        api->list_push(vm, x->out, api->new_tuple(vm, items, 7));
    }
    return 0;
}

pyl_value pg_conninfo_list(const pyl_ApiV1 *api, pyl_vm *vm, PgConninfoPtr opts, PgMemPtr<char> errmsg) {
    if (!opts) {
        char msg[320];
        size_t n = 0;
        if (errmsg) {
            n = strlen(errmsg.get());
            if (n >= sizeof msg)
                n = sizeof msg - 1;
            memcpy(msg, errmsg.get(), n);
            msg[n] = 0;
        }
        if (n) {
            pg_raise_db(api, vm, "OperationalError", "%s", msg);
            return PYL_UNDEF;
        }
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    ConninfoCtx x{api, opts.get(), PYL_NONE};
    pg_guard(api, vm, conninfo_build_cb, &x); // opts 在函数出口 PQconninfoFree
    if (api->pending(vm))
        return PYL_UNDEF;
    return x.out;
}

// ---------------------------------------------------------------- 转义

// PQescapeLiteral / PQescapeIdentifier 必须有连接（libpq 用它确定编码）：无连接 → 同上游报
// "xxx failed: no connection provided"
static pyl_value escape_with_conn(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data,
                                  char *(*fn)(lpq_conn *, const char *, size_t), const char *what) {
    const void *from;
    size_t n;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn) {
        pg_raise_db(api, vm, "OperationalError", "%s failed: no connection provided", what);
        return PYL_UNDEF;
    }
    // 入参缓冲直接借用：libpq 调用期间没有任何 VM api 调用（无 GC 安全点），无需 malloc+memcpy
    from = pg_buffer_ptr(api, vm, data, "data", &n);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (from && memchr(from, '\0', n) != nullptr) {
        pg_raise_builtin(api, vm, "ValueError", "%s() data must not contain null bytes", what);
        return PYL_UNDEF;
    }
    PgMemPtr<char> r(fn(conn, (const char *)(from ? from : ""), n)); // libpq 分配：PQfreemem 释放
    if (!r) {
        pg_raise_db(api, vm, "OperationalError", "%s failed", what);
        return PYL_UNDEF;
    }
    size_t len = strlen(r.get());
    return pg_take_buffer(api, vm, std::move(r), len);
}

pyl_value pg_escape_literal(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data) {
    return escape_with_conn(api, vm, conn, data, g_pg.escape_literal, "escape_literal");
}

pyl_value pg_escape_identifier(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data) {
    return escape_with_conn(api, vm, conn, data, g_pg.escape_identifier, "escape_identifier");
}

pyl_value pg_escape_string(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data) {
    const void *from;
    size_t n, out_n;
    int err = 0;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    from = pg_buffer_ptr(api, vm, data, "data", &n);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (from && memchr(from, '\0', n) != nullptr) {
        pg_raise_builtin(api, vm, "ValueError", "escape_string() data must not contain null bytes");
        return PYL_UNDEF;
    }
    if (n > (SIZE_MAX - 1) / 2) {
        pg_raise_builtin(api, vm, "ValueError", "data too large to escape");
        return PYL_UNDEF;
    }
    pylua::MallocPtr<char> to(static_cast<char *>(malloc(2 * n + 1))); // 每个字节最坏转义成两字节
    if (!to) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    if (conn)
        out_n = g_pg.escape_string_conn(conn, to.get(), (const char *)(from ? from : ""), n, &err);
    else
        out_n = g_pg.escape_string(to.get(), (const char *)(from ? from : ""), n);
    if (err) {
        pg_raise_db(api, vm, "OperationalError", "PQescapeStringConn failed");
        return PYL_UNDEF;
    }
    return api->new_bytes(vm, to.get(), out_n); // new_bytes 非抛出：to 在作用域出口释放
}

pyl_value pg_escape_bytea(const pyl_ApiV1 *api, pyl_vm *vm, lpq_conn *conn, pyl_value data) {
    const void *from;
    size_t n, to_len = 0;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    from = pg_buffer_ptr(api, vm, data, "data", &n);
    if (api->pending(vm))
        return PYL_UNDEF;
    PgMemPtr<unsigned char> r(conn ? g_pg.escape_bytea_conn(conn, (const unsigned char *)(from ? from : ""), n, &to_len)
                                   : g_pg.escape_bytea((const unsigned char *)(from ? from : ""), n, &to_len));
    if (!r) {
        pg_raise_builtin(api, vm, "MemoryError", "PQescapeBytea failed");
        return PYL_UNDEF;
    }
    // PQescapeBytea* 的 to_length 含结尾 NUL（上游同此取 len - 1）
    return pg_take_buffer(api, vm, std::move(r), to_len ? to_len - 1 : 0);
}

pyl_value pg_unescape_bytea(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value data) {
    size_t n, out_len = 0;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    // PQunescapeBytea 只收 C 串（无长度参数）：bytes 不带结尾 NUL，必须拷一份
    pylua::MallocPtr<unsigned char[]> from = pg_bytes_dup(api, vm, data, "data", &n);
    if (api->pending(vm))
        return PYL_UNDEF;
    PgMemPtr<unsigned char> r(g_pg.unescape_bytea(from.get(), &out_len));
    if (!r) {
        pg_raise_builtin(api, vm, "MemoryError", "PQunescapeBytea failed");
        return PYL_UNDEF;
    }
    return pg_take_buffer(api, vm, std::move(r), out_len);
}

// ---------------------------------------------------------------- 模块函数

static pyl_value f_available(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    return api->new_int(vm, g_pg_ok.load(std::memory_order_acquire) ? 1 : 0);
}

static pyl_value f_libversion(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    return api->new_int(vm, (int64_t)g_pg_version);
}

static pyl_value f_load_error(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    char err_copy[sizeof g_pg_err];
    {
        std::lock_guard<std::mutex> lock(g_lock);
        memcpy(err_copy, g_pg_err, sizeof g_pg_err);
    }
    err_copy[sizeof err_copy - 1] = 0;
    return api->new_str(vm, err_copy, strlen(err_copy));
}

// connect(conninfo) / connect_start(conninfo)：conninfo 为 bytes/str。连接失败不在此抛：
// 返回 BAD 状态的连接，由上层读 error_message（与上游 pq.PGconn.connect 一致）
static pyl_value f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    pylua::MallocPtr<unsigned char[]> ci = pg_bytes_dup(api, vm, pg_arg_or_kw(api, vm, 0, "conninfo"), "conninfo", NULL);
    if (api->pending(vm))
        return PYL_UNDEF;
    return pg_conn_wrap(api, vm, PgConnPtr(g_pg.connectdb((const char *)ci.get())));
}

static pyl_value f_connect_start(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    pylua::MallocPtr<unsigned char[]> ci = pg_bytes_dup(api, vm, pg_arg_or_kw(api, vm, 0, "conninfo"), "conninfo", NULL);
    if (api->pending(vm))
        return PYL_UNDEF;
    return pg_conn_wrap(api, vm, PgConnPtr(g_pg.connect_start((const char *)ci.get())));
}

static pyl_value f_ping(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    pylua::MallocPtr<unsigned char[]> ci = pg_bytes_dup(api, vm, pg_arg_or_kw(api, vm, 0, "conninfo"), "conninfo", NULL);
    if (api->pending(vm))
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)g_pg.ping((const char *)ci.get()));
}

static pyl_value f_conninfo_get_defaults(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    return pg_conninfo_list(api, vm, PgConninfoPtr(g_pg.conndefaults()), nullptr);
}

static pyl_value f_conninfo_parse(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char *errmsg = NULL; // libpq 出参（PQfreemem 释放）：调用后立即交给属主
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    pg_ensure_lib(api, vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    pylua::MallocPtr<unsigned char[]> ci = pg_bytes_dup(api, vm, pg_arg_or_kw(api, vm, 0, "conninfo"), "conninfo", NULL);
    if (api->pending(vm))
        return PYL_UNDEF;
    lpq_conninfo_option *opts = g_pg.conninfo_parse((const char *)ci.get(), &errmsg);
    return pg_conninfo_list(api, vm, PgConninfoPtr(opts), PgMemPtr<char>(errmsg));
}

// 无连接形态（上游 Escaping(conn=None)）：escape_literal / escape_identifier 抛"未提供连接"，
// escape_string / escape_bytea / unescape_bytea 用不依赖连接的 libpq 函数
#define ESCAPE_FN(fn_name, impl)                                                                                       \
    static pyl_value fn_name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {       \
        PG_UNUSED(ab, nargs, kw);                                                                                      \
        (void)user;                                                                                                    \
        return impl(api, vm, NULL, api->arg(vm, 0));                                                                   \
    }

ESCAPE_FN(f_escape_literal, pg_escape_literal)
ESCAPE_FN(f_escape_identifier, pg_escape_identifier)
ESCAPE_FN(f_escape_string, pg_escape_string)
ESCAPE_FN(f_escape_bytea, pg_escape_bytea)

static pyl_value f_unescape_bytea(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    return pg_unescape_bytea(api, vm, api->arg(vm, 0));
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

// 导出插件类型：宿主按 hooks 指针懒建并缓存 Type。这里建一个默认状态的同类型探针对象取
// __class__（探针随即成为垃圾，由 free 钩子回收）。脚本层据此在类型上挂 classmethod
// （PGconn.connect 等）。
template <class T> static pyl_value type_of(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks *hooks) {
    int err = 0;
    std::unique_ptr<T> probe_owner(new (std::nothrow) T());
    pyl_value probe = PYL_NONE;
    if (!probe_owner) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    if (pylua::new_object_protected(api, vm, hooks, probe_owner, &probe))
        return PYL_UNDEF;
    pyl_value t = api->getattr(vm, probe, "__class__", &err);
    if (api->pending(vm))
        return PYL_UNDEF;
    return err ? PYL_NONE : t;
}

extern "C" pyl_value pyl_module__psycopg(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) try {
    pyl_value m = api->new_module(vm, "_psycopg");
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    // type_of 走 getattr（可执行脚本）→ 模块值是句柄（本身即根）
    pg_api_init();
    api->module_set(vm, m, "available", api->new_function(vm, f_available, NULL));
    api->module_set(vm, m, "libversion", api->new_function(vm, f_libversion, NULL));
    api->module_set(vm, m, "load_error", api->new_function(vm, f_load_error, NULL));
    api->module_set(vm, m, "connect", api->new_function(vm, f_connect, NULL));
    api->module_set(vm, m, "connect_start", api->new_function(vm, f_connect_start, NULL));
    api->module_set(vm, m, "ping", api->new_function(vm, f_ping, NULL));
    api->module_set(vm, m, "conninfo_get_defaults", api->new_function(vm, f_conninfo_get_defaults, NULL));
    api->module_set(vm, m, "conninfo_parse", api->new_function(vm, f_conninfo_parse, NULL));
    api->module_set(vm, m, "escape_literal", api->new_function(vm, f_escape_literal, NULL));
    api->module_set(vm, m, "escape_identifier", api->new_function(vm, f_escape_identifier, NULL));
    api->module_set(vm, m, "escape_string", api->new_function(vm, f_escape_string, NULL));
    api->module_set(vm, m, "escape_bytea", api->new_function(vm, f_escape_bytea, NULL));
    api->module_set(vm, m, "unescape_bytea", api->new_function(vm, f_unescape_bytea, NULL));
    {
        const pyl_obj_hooks *hs[4] = {&PG_CONN_HOOKS, &PG_RES_HOOKS, &PG_CANCEL_HOOKS, &PG_CANCEL_CONN_HOOKS};
        const char *names[4] = {"PGconn", "PGresult", "PGcancel", "PGcancelConn"};
        pyl_value (*const probes[4])(const pyl_ApiV1 *, pyl_vm *, const pyl_obj_hooks *) = {
            type_of<PgConn>, type_of<PgRes>, type_of<PgCancel>, type_of<PgCancelConn>};
        int i;
        for (i = 0; i < 4; i++) {
            pyl_value tv = probes[i](api, vm, hs[i]);
            if (api->pending(vm) || tv == PYL_UNDEF)
                return PYL_UNDEF;
            api->module_set(vm, m, names[i], tv);
            if (api->pending(vm))
                return PYL_UNDEF;
        }
    }
    return m;
} catch (...) {
    return api->raise(vm, "_psycopg: C++ exception escaped plugin entry");
}

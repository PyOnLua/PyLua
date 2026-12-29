// mysqlclient_core.cpp — 外置 _mysqlclient.pil：MySQLdb 原生低层（句柄 + 原语）
// ============================================================================
// 设计见 docs/mysqlclient迁移评估.md。分工：
//   * 本插件只做“句柄 + 原语”：连接/结果句柄、查询、取行、状态与错误码；
//   * MySQLdb 接口形状在 stdlib/db/drivers/mysqlclient/（脚本层）；
//   * 运行期动态加载 MariaDB Connector/C（Windows: libmariadb.dll；macOS:
//     libmariadb.3.dylib；其他: libmariadb.so.3），不 vendor 源码、不链接导入库。
//
// 错误协议（ABI v9+，异常优先、非抛出 raise）：助手登记 pending 后抛 ExtFail，
// 各入口统一捕获并返回 PYL_UNDEF；宿主在 C++ 边界重抛。异常类按 MySQLdb 上游
// `_mysql_Exception` 码表选取，args = (errno, msg)。
//
// 指针纪律（§5.1.1）：所有权一律 RAII 属主（unique_ptr / std::string / std::vector）；
// 裸指针只作非拥有借用（MYSQL* 只在调用期借用；字段指针取到即拷）。
//
// 本文件：加载器、抛错、连接生命周期、模块函数（connect / escape_string 等）。
// 连接对象方法在 mysqlclient_conn.cpp，结果对象在 mysqlclient_result.cpp。
// ============================================================================

#include "mysqlclient_internal.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <wchar.h>
#include <windows.h>
typedef HMODULE lib_t;
#else
#include <dlfcn.h>
typedef void *lib_t;
#endif

MysqlApi g_mcl;
static lib_t g_lib = nullptr; // 进程常驻，有意不卸载
int g_mcl_ok = 0;
char g_mcl_err[256];
static char g_libdir[1024];
static std::mutex g_lock; // 只保护一次性的库加载与符号解析

static void *g_sym(const char *name) {
#ifdef _WIN32
    return (void *)GetProcAddress(g_lib, name);
#else
    return dlsym(g_lib, name);
#endif
}

#define SYM(field, name)                                                                                               \
    do {                                                                                                               \
        *(void **)(&g_mcl.field) = g_sym(name);                                                                        \
        if (!g_mcl.field)                                                                                              \
            missing = name;                                                                                            \
    } while (0)

#define SYMOPT(field, name) (*(void **)(&g_mcl.field) = g_sym(name))

static lib_t load_one(const char *name) {
#ifdef _WIN32
    // 1) .pil 同目录（部署形态：可执行 + Lib/{_mysqlclient.pil,libmariadb.dll}）
    wchar_t self[1024];
    HMODULE mod = NULL;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)&load_one, &mod) &&
        mod && GetModuleFileNameW(mod, self, 1024)) {
        wchar_t *slash = wcsrchr(self, L'\\');
        if (slash) {
            slash[1] = 0;
            wchar_t wn[256], full[1300];
            int k = 0;
            const char *s = name;
            while (*s && k < 255)
                wn[k++] = (wchar_t)(unsigned char)*s++;
            wn[k] = 0;
            lstrcpyW(full, self);
            lstrcatW(full, wn);
            HMODULE h = LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (h)
                return h;
        }
    }
    // 2) 可执行同目录
    wchar_t exe[1024];
    if (GetModuleFileNameW(NULL, exe, 1024)) {
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (slash) {
            slash[1] = 0;
            wchar_t wn[256], full[1300];
            int k = 0;
            const char *s = name;
            while (*s && k < 255)
                wn[k++] = (wchar_t)(unsigned char)*s++;
            wn[k] = 0;
            lstrcpyW(full, exe);
            lstrcatW(full, wn);
            HMODULE h = LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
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

int mcl_api_init(void) {
    static const char *names[] = {
#ifdef _WIN32
        "libmariadb.dll",
#elif defined(__APPLE__)
        "libmariadb.3.dylib", "libmariadb.dylib",
#else
        "libmariadb.so.3", "libmariadb.so",
#endif
    };
    const char *missing = nullptr;
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_mcl_ok || g_lib)
        return g_mcl_ok;
    for (const char *n : names) {
        g_lib = load_one(n);
        if (g_lib)
            break;
    }
    if (!g_lib) {
        snprintf(g_mcl_err, sizeof g_mcl_err, "MariaDB Connector/C library (libmariadb) not found");
        return 0;
    }
    SYM(init, "mysql_init");
    SYM(real_connect, "mysql_real_connect");
    SYM(close, "mysql_close");
    SYM(optionsv, "mysql_optionsv");
    SYM(real_query, "mysql_real_query");
    SYM(send_query, "mysql_send_query");
    SYM(read_query_result, "mysql_read_query_result");
    SYM(store_result, "mysql_store_result");
    SYM(use_result, "mysql_use_result");
    SYM(free_result, "mysql_free_result");
    SYM(fetch_row, "mysql_fetch_row");
    SYM(fetch_lengths, "mysql_fetch_lengths");
    SYM(num_fields, "mysql_num_fields");
    SYM(fetch_fields, "mysql_fetch_fields");
    SYM(num_rows, "mysql_num_rows");
    SYM(data_seek, "mysql_data_seek");
    SYM(field_count, "mysql_field_count");
    SYM(more_results, "mysql_more_results");
    SYM(next_result, "mysql_next_result");
    SYM(affected_rows, "mysql_affected_rows");
    SYM(insert_id, "mysql_insert_id");
    SYM(warning_count, "mysql_warning_count");
    SYM(errcode, "mysql_errno");
    SYM(error, "mysql_error");
    SYM(sqlstate, "mysql_sqlstate");
    SYM(info, "mysql_info");
    SYM(thread_id, "mysql_thread_id");
    SYM(autocommit, "mysql_autocommit");
    SYM(commit, "mysql_commit");
    SYM(rollback, "mysql_rollback");
    SYM(select_db, "mysql_select_db");
    SYM(ping, "mysql_ping");
    SYM(reset_connection, "mysql_reset_connection");
    SYM(change_user, "mysql_change_user");
    SYM(kill, "mysql_kill");
    SYM(dump_debug_info, "mysql_dump_debug_info");
    SYM(set_server_option, "mysql_set_server_option");
    SYM(refresh, "mysql_refresh");
    SYM(stat, "mysql_stat");
    SYM(escape_string, "mysql_escape_string");
    SYM(real_escape_string, "mysql_real_escape_string");
    SYM(set_character_set, "mysql_set_character_set");
    SYM(character_set_name, "mysql_character_set_name");
    SYM(get_character_set_info, "mysql_get_character_set_info");
    SYM(get_client_info, "mysql_get_client_info");
    SYM(get_client_version, "mysql_get_client_version");
    SYM(get_server_info, "mysql_get_server_info");
    SYM(get_server_version, "mysql_get_server_version");
    SYM(get_host_info, "mysql_get_host_info");
    SYM(get_proto_info, "mysql_get_proto_info");
    SYM(get_info, "mariadb_get_info");
    SYM(get_option, "mysql_get_option");
    SYM(get_socket, "mysql_get_socket");
    SYM(debug, "mysql_debug");
    SYMOPT(reconnect, "mariadb_reconnect");
    SYMOPT(server_init, "mysql_server_init");
    SYMOPT(server_end, "mysql_server_end");
    if (missing) {
        snprintf(g_mcl_err, sizeof g_mcl_err, "MariaDB Connector/C symbol missing: %s", missing);
        return 0;
    }
#ifdef _WIN32
    // 认证插件目录默认指向 <DLL 目录>\plugin（存在才用）
    {
        wchar_t w[1024];
        DWORD n = GetModuleFileNameW(g_lib, w, 1024);
        if (n > 0 && n < 1024) {
            wchar_t *slash = wcsrchr(w, L'\\');
            if (slash && (slash - w) <= 1016) {
                DWORD attr;
                lstrcpyW(slash + 1, L"plugin");
                attr = GetFileAttributesW(w);
                if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
                    WideCharToMultiByte(CP_UTF8, 0, w, -1, g_libdir, sizeof g_libdir - 1, NULL, NULL);
            }
        }
    }
#endif
    g_mcl_ok = 1;
    return 1;
}

const char *mcl_lib_dir(void) { return g_libdir[0] ? g_libdir : nullptr; }

// ---------------------------------------------------------------- 抛错

static const char *exc_class_for(unsigned int e) {
    switch (e) {
    case 0:
        return "InterfaceError";
    case MCL_CR_COMMANDS_OUT_OF_SYNC:
    case MCL_ER_DB_CREATE_EXISTS:
    case MCL_ER_SYNTAX_ERROR:
    case MCL_ER_PARSE_ERROR:
    case MCL_ER_NO_SUCH_TABLE:
    case MCL_ER_WRONG_DB_NAME:
    case MCL_ER_WRONG_TABLE_NAME:
    case MCL_ER_FIELD_SPECIFIED_TWICE:
    case MCL_ER_INVALID_GROUP_FUNC_USE:
    case MCL_ER_UNSUPPORTED_EXTENSION:
    case MCL_ER_TABLE_MUST_HAVE_COLUMNS:
    case MCL_ER_CANT_DO_THIS_DURING_AN_TRANSACTION:
        return "ProgrammingError";
    case MCL_WARN_DATA_TRUNCATED:
    case MCL_ER_WARN_NULL_TO_NOTNULL:
    case MCL_ER_WARN_DATA_OUT_OF_RANGE:
    case MCL_ER_NO_DEFAULT:
    case MCL_ER_PRIMARY_CANT_HAVE_NULL:
    case MCL_ER_DATA_TOO_LONG:
    case MCL_ER_DATETIME_FUNCTION_OVERFLOW:
        return "DataError";
    case MCL_ER_DUP_ENTRY:
    case MCL_ER_DUP_UNIQUE:
    case MCL_ER_NO_REFERENCED_ROW:
    case MCL_ER_NO_REFERENCED_ROW_2:
    case MCL_ER_ROW_IS_REFERENCED:
    case MCL_ER_ROW_IS_REFERENCED_2:
    case MCL_ER_CANNOT_ADD_FOREIGN:
    case MCL_ER_NO_DEFAULT_FOR_FIELD:
    case MCL_ER_BAD_NULL_ERROR:
        return "IntegrityError";
    case MCL_ER_WARNING_NOT_COMPLETE_ROLLBACK:
    case MCL_ER_NOT_SUPPORTED_YET:
    case MCL_ER_FEATURE_DISABLED:
    case MCL_ER_UNKNOWN_STORAGE_ENGINE:
        return "NotSupportedError";
    default:
        return e < 1000 ? "InternalError" : "OperationalError";
    }
}

static void raise_formatted(const pyl_ApiV1 *api, pyl_vm *vm, const char *mod, const char *cls, const char *fmt,
                            va_list ap) {
    char buf[512];
    vsnprintf(buf, sizeof buf, fmt, ap);
    api->raise_exception(vm, mod, cls, buf);
}

void mcl_raise_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    raise_formatted(api, vm, "builtins", cls, fmt, ap);
    va_end(ap);
    throw ExtFail{};
}

void mcl_raise_db(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    raise_formatted(api, vm, MCL_EXC_MODULE, cls, fmt, ap);
    va_end(ap);
    throw ExtFail{};
}

void mcl_raise_errno(const pyl_ApiV1 *api, pyl_vm *vm, unsigned int e, const char *msg) {
    const char *cls = exc_class_for(e);
    // 错误文本指向库内部缓冲：构造异常会跑脚本类构造器（可重入），先复制到栈副本
    char msgbuf[512];
    snprintf(msgbuf, sizeof msgbuf, "%s", msg ? msg : "unknown error");
    int err = 0;
    pyl_value exc = api->new_exception(vm, MCL_EXC_MODULE, cls, msgbuf, &err);
    if (!err) {
        int e2 = 0;
        pyl_value ve = api->new_int(vm, (int64_t)e);
        pyl_value vmsg = api->new_str(vm, msgbuf, strlen(msgbuf));
        pyl_value items[2] = {ve, vmsg};
        pyl_value vargs = api->new_tuple(vm, items, 2);
        api->setattr(vm, exc, "args", vargs, &e2);
        api->raise_value(vm, exc);
        throw ExtFail{};
    }
    api->raise_exception(vm, MCL_EXC_MODULE, cls, msgbuf);
    throw ExtFail{};
}

void mcl_capture_err(madb_mysql *db, unsigned int *e, char *msg, size_t msgcap) {
    const char *em;
    *e = g_mcl.errcode(db);
    em = g_mcl.error(db);
    snprintf(msg, msgcap, "%s", (em && *em) ? em : "unknown error");
}

void mcl_raise_err(const pyl_ApiV1 *api, pyl_vm *vm, madb_mysql *db) {
    unsigned int e = 0;
    char msg[512];
    mcl_capture_err(db, &e, msg, sizeof msg);
    mcl_raise_errno(api, vm, e, msg);
}

void mcl_raise_closed(const pyl_ApiV1 *api, pyl_vm *vm) {
    mcl_raise_errno(api, vm, MCL_CR_SERVER_GONE_ERROR, "MySQL server has gone away");
}

bool mcl_require_open(const pyl_ApiV1 *api, pyl_vm *vm, MclConn *c) {
    if (!c || c->closed || !c->db) {
        mcl_raise_closed(api, vm);
    }
    return true;
}

// ---------------------------------------------------------------- 实参辅助

void mcl_arg_str(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, std::string &out, const char *argname,
                 bool allow_none) {
    if (v == PYL_UNDEF || v == PYL_NONE) {
        if (allow_none) {
            out.clear();
            return;
        }
        mcl_raise_builtin(api, vm, "TypeError", "%s expected str, not None", argname);
    }
    if (api->type(vm, v) != PYL_T_STR)
        mcl_raise_builtin(api, vm, "TypeError", "%s expected str, not %s", argname, api->type_name(vm, v));
    size_t n = 0;
    const char *s = api->str_data(vm, v, &n);
    if (s && memchr(s, '\0', n) != nullptr)
        mcl_raise_builtin(api, vm, "ValueError", "%s must not contain null bytes", argname);
    out.assign(s ? s : "", n); // 指针只到下次 API 调用；立即拷贝
}

void mcl_arg_bytes(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, std::string &out, const char *argname,
                   bool allow_none) {
    if (v == PYL_UNDEF || v == PYL_NONE) {
        if (allow_none) {
            out.clear();
            return;
        }
        mcl_raise_builtin(api, vm, "TypeError", "%s expected str or bytes, not None", argname);
    }
    int t = api->type(vm, v);
    size_t n = 0;
    if (t == PYL_T_STR) {
        const char *s = api->str_data(vm, v, &n);
        if (!s && n > 0)
            mcl_raise_builtin(api, vm, "TypeError", "%s buffer unavailable", argname);
        out.assign(s ? s : "", n);
        return;
    }
    if (t == PYL_T_BYTES) { // bytes / bytearray / memoryview
        const void *p = api->bytes_data(vm, v, &n);
        if (!p && n > 0)
            mcl_raise_builtin(api, vm, "TypeError", "%s buffer unavailable", argname);
        out.assign(p ? (const char *)p : "", n);
        return;
    }
    mcl_raise_builtin(api, vm, "TypeError", "%s expected str or bytes, not %s", argname, api->type_name(vm, v));
}

int64_t mcl_arg_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname, int64_t dflt) {
    int ok = 0;
    int64_t n;
    if (v == PYL_UNDEF)
        return dflt;
    if (v == PYL_TRUE)
        return 1;
    if (v == PYL_FALSE)
        return 0;
    n = api->as_int(vm, v, &ok);
    if (!ok)
        mcl_raise_builtin(api, vm, "TypeError", "%s must be an integer, not %s", argname, api->type_name(vm, v));
    return n;
}

// escape_string：db 非空时用连接字符集（real_escape_string），否则用无连接版（mysql_escape_string）
pyl_value mcl_escape_bytes(const pyl_ApiV1 *api, pyl_vm *vm, madb_mysql *db, const std::string &in) {
    if (in.size() > (size_t)(INT_MAX / 2))
        mcl_raise_db(api, vm, "DataError", "escape_string() input too large");
    std::vector<char> buf(in.size() * 2 + 1); // 库约定：至少 2*len+1
    unsigned long len;
    if (db)
        len = g_mcl.real_escape_string(db, buf.data(), in.data(), (unsigned long)in.size());
    else
        len = g_mcl.escape_string(buf.data(), in.data(), (unsigned long)in.size());
    if (len == (unsigned long)-1) {
        if (db)
            mcl_raise_err(api, vm, db);
        mcl_raise_errno(api, vm, MCL_CR_CONNECTION_ERROR, "escape_string() failed");
    }
    return api->new_bytes(vm, buf.data(), (size_t)len);
}

// ---------------------------------------------------------------- 连接生命周期

MclConn *mcl_conn_new(MclMysqlPtr db) {
    MclConn *c = new (std::nothrow) MclConn();
    if (c)
        c->db = std::move(db);
    return c;
}

void mcl_conn_ref(MclConn *c) { c->refs++; }

void mcl_link_res(MclConn *c, MclResult *r) {
    r->prev = nullptr;
    r->next = c->res_head;
    if (c->res_head)
        c->res_head->prev = r;
    c->res_head = r;
    r->linked = 1;
}

void mcl_unlink_res(MclResult *r) {
    MclConn *c = r->conn;
    if (r->prev)
        r->prev->next = r->next;
    else if (c && c->res_head == r)
        c->res_head = r->next;
    if (r->next)
        r->next->prev = r->prev;
    r->prev = r->next = nullptr;
    r->linked = 0;
}

// 非缓冲结果先读尽（库在 free_result 里也会跳读，这里显式收口，避免错误区被改写）
void mcl_result_release(MclResult *r) {
    if (!r || !r->res)
        return;
    if (r->unbuffered && !r->eof) {
        while (g_mcl.fetch_row(r->res.get())) {
        }
        r->eof = 1;
    }
    r->res.reset();
    r->eof = 1;
}

void mcl_conn_close(MclConn *c) {
    if (!c || c->closed)
        return;
    c->closed = 1;
    for (MclResult *r = c->res_head; r; r = r->next)
        mcl_result_release(r);
    c->db.reset(); // mysql_close
}

void mcl_conn_unref(MclConn *c) {
    if (!c)
        return;
    if (--c->refs == 0) {
        mcl_conn_close(c);
        delete c;
    }
}

MclConn::~MclConn() {
    if (!closed)
        mcl_conn_close(this);
}

MclResult::~MclResult() {
    if (conn) {
        if (!conn->closed)
            mcl_result_release(this);
        if (linked)
            mcl_unlink_res(this);
        mcl_conn_unref(conn);
    }
}

// ---------------------------------------------------------------- 连接参数

typedef enum {
    CO_ARG,
    CO_PORT,
    CO_FLAG,
    CO_AUTOCOMMIT,
    CO_UINT,
    CO_BOOL,
    CO_SIZE,
    CO_STR,
    CO_COMPRESS,
    CO_NAMED_PIPE
} co_kind;

typedef struct {
    const char *name;
    unsigned char kind;
    unsigned char idx;
    int opt;
} ConnOpt;

static const ConnOpt kConnOpts[] = {
    {"host", CO_ARG, 0, 0},
    {"user", CO_ARG, 1, 0},
    {"password", CO_ARG, 2, 0},
    {"db", CO_ARG, 3, 0},
    {"unix_socket", CO_ARG, 4, 0},
    {"port", CO_PORT, 0, 0},
    {"client_flag", CO_FLAG, 0, 0},
    {"autocommit", CO_AUTOCOMMIT, 0, 0},
    {"connect_timeout", CO_UINT, 0, MADB_OPT_CONNECT_TIMEOUT},
    {"read_timeout", CO_UINT, 0, MADB_OPT_READ_TIMEOUT},
    {"write_timeout", CO_UINT, 0, MADB_OPT_WRITE_TIMEOUT},
    {"protocol", CO_UINT, 0, MADB_OPT_PROTOCOL},
    {"local_infile", CO_UINT, 0, MADB_OPT_LOCAL_INFILE},
    {"reconnect", CO_BOOL, 0, MADB_OPT_RECONNECT},
    {"ssl", CO_BOOL, 0, MADB_OPT_SSL_ENFORCE},
    {"ssl_verify_cert", CO_BOOL, 0, MADB_OPT_SSL_VERIFY_SERVER_CERT},
    {"read_only", CO_BOOL, 0, MADB_OPT_CONNECTION_READ_ONLY},
    {"max_allowed_packet", CO_SIZE, 0, MADB_OPT_MAX_ALLOWED_PACKET},
    {"compress", CO_COMPRESS, 0, MADB_OPT_COMPRESS},
    {"named_pipe", CO_NAMED_PIPE, 0, MCL_OPT_NAMED_PIPE},
    {"init_command", CO_STR, 0, MADB_INIT_COMMAND},
    {"default_file", CO_STR, 0, MADB_READ_DEFAULT_FILE},
    {"default_group", CO_STR, 0, MADB_READ_DEFAULT_GROUP},
    {"charset", CO_STR, 0, MADB_SET_CHARSET_NAME},
    {"auth_plugin", CO_STR, 0, MADB_DEFAULT_AUTH},
    {"server_public_key", CO_STR, 0, MADB_SERVER_PUBLIC_KEY},
    {"ssl_key", CO_STR, 0, MADB_OPT_SSL_KEY},
    {"ssl_cert", CO_STR, 0, MADB_OPT_SSL_CERT},
    {"ssl_ca", CO_STR, 0, MADB_OPT_SSL_CA},
    {"ssl_capath", CO_STR, 0, MADB_OPT_SSL_CAPATH},
    {"ssl_cipher", CO_STR, 0, MADB_OPT_SSL_CIPHER},
    {"ssl_crl", CO_STR, 0, MADB_OPT_SSL_CRL},
    {"ssl_crlpath", CO_STR, 0, MADB_OPT_SSL_CRLPATH},
    {"tls_version", CO_STR, 0, MADB_OPT_TLS_VERSION},
    {"plugin_dir", CO_STR, 0, MADB_PLUGIN_DIR},
    {nullptr, 0, 0, 0}};

static pyl_value list_at(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value list, int64_t i) {
    int err = 0;
    pyl_value v;
    if (list == PYL_UNDEF)
        return PYL_UNDEF;
    v = api->getitem(vm, list, api->new_int(vm, i), &err);
    return err ? PYL_UNDEF : v;
}

static bool strdup_arg(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, pylua::MallocPtr<char[]> &out, int *ok) {
    size_t n = 0;
    const char *s;
    *ok = 0;
    if (api->type(vm, v) != PYL_T_STR)
        return false;
    s = api->str_data(vm, v, &n);
    if (s && memchr(s, '\0', n) != nullptr)
        return false;
    out.reset((char *)malloc(n + 1));
    if (!out)
        return false;
    memcpy(out.get(), s ? s : "", n);
    out.get()[n] = 0;
    *ok = 1;
    return true;
}

static pyl_value f_available(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_int(vm, g_mcl_ok ? 1 : 0);
}

static pyl_value f_load_error(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    const char *e = g_mcl_ok ? "" : g_mcl_err;
    return api->new_str(vm, e, strlen(e));
}

static pyl_value f_client_info(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    const char *v = g_mcl_ok ? g_mcl.get_client_info() : "";
    return api->new_str(vm, v ? v : "", strlen(v ? v : ""));
}

static pyl_value f_library_init(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    if (g_mcl_ok && g_mcl.server_init)
        g_mcl.server_init(0, nullptr, nullptr);
    return api->new_int(vm, g_mcl_ok ? 0 : 1);
}

static pyl_value f_debug(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        std::string s;
        if (nargs >= 1)
            mcl_arg_str(api, vm, api->arg(vm, 0), s, "debug() argument 1", false);
        if (g_mcl_ok && g_mcl.debug)
            g_mcl.debug(s.c_str());
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_mysqlclient: out of memory");
    } catch (...) {
        return api->raise(vm, "_mysqlclient: unexpected C++ exception");
    }
}

static pyl_value f_escape_string(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        std::string in;
        if (nargs < 1)
            mcl_raise_builtin(api, vm, "TypeError", "escape_string() takes exactly one argument (0 given)");
        mcl_arg_bytes(api, vm, api->arg(vm, 0), in, "escape_string() argument 1", false);
        if (!g_mcl_ok) {
            mcl_raise_errno(api, vm, MCL_CR_CONNECTION_ERROR, g_mcl_err);
        }
        return mcl_escape_bytes(api, vm, nullptr, in);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_mysqlclient: out of memory");
    } catch (...) {
        return api->raise(vm, "_mysqlclient: unexpected C++ exception");
    }
}

static pyl_value f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
    pyl_value opts;
    int err = 0, have_auto = 0, autocommit = 0, charset_given = 0, plugdir_given = 0;
    unsigned int port = 0;
    unsigned long flag = 0;
    MclMysqlPtr mysql;
    pylua::MallocPtr<char[]> carg[5];
    std::vector<pylua::MallocPtr<char[]>> sopts;
    char nbuf[48], ebuf[160];
    if (!g_mcl_ok)
        mcl_raise_errno(api, vm, MCL_CR_CONNECTION_ERROR, g_mcl_err);
    if (nargs < 1 || api->type(vm, api->arg(vm, 0)) != PYL_T_LIST)
        mcl_raise_builtin(api, vm, "TypeError", "connect(opts) expects a list of [name, value]");
    opts = api->arg(vm, 0);
    int64_t n = api->len(vm, opts, &err);
    if (err)
        mcl_raise_builtin(api, vm, "TypeError", "connect(opts) expects a list of [name, value]");
    mysql.reset(g_mcl.init(nullptr));
    if (!mysql)
        mcl_raise_builtin(api, vm, "MemoryError", "out of memory");
    ebuf[0] = 0;
    for (int64_t i = 0; i < n && !ebuf[0]; i++) {
        pyl_value pair = list_at(api, vm, opts, i);
        pyl_value namev = list_at(api, vm, pair, 0);
        pyl_value val = list_at(api, vm, pair, 1);
        const ConnOpt *o = nullptr;
        size_t k, nl = 0;
        const char *ns = nullptr;
        int ok = 0, t;
        if (namev == PYL_UNDEF || val == PYL_UNDEF || api->type(vm, namev) != PYL_T_STR) {
            snprintf(ebuf, sizeof ebuf, "connect(): bad option entry at index %lld", (long long)i);
            break;
        }
        ns = api->str_data(vm, namev, &nl);
        if (!ns || nl >= sizeof nbuf) {
            snprintf(ebuf, sizeof ebuf, "connect(): unknown connection option at index %lld", (long long)i);
            break;
        }
        memcpy(nbuf, ns, nl);
        nbuf[nl] = 0;
        for (k = 0; kConnOpts[k].name; k++)
            if (!strcmp(kConnOpts[k].name, nbuf)) {
                o = &kConnOpts[k];
                break;
            }
        if (!o) {
            snprintf(ebuf, sizeof ebuf, "connect(): unknown connection option '%s'", nbuf);
            break;
        }
        t = api->type(vm, val);
        switch (o->kind) {
        case CO_ARG:
            if (t == PYL_T_NONE)
                break;
            if (!strdup_arg(api, vm, val, carg[o->idx], &ok))
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be a string", nbuf);
            break;
        case CO_PORT: {
            int64_t v = api->as_int(vm, val, &ok);
            if (!ok || v < 0 || v > 65535)
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be an integer between 0 and 65535", nbuf);
            else
                port = (unsigned int)v;
            break;
        }
        case CO_FLAG: {
            uint64_t v = api->as_int_u64(vm, val, &ok);
            if (!ok)
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be an integer", nbuf);
            else
                flag |= (unsigned long)v;
            break;
        }
        case CO_AUTOCOMMIT: {
            int tr;
            if (t != PYL_T_BOOL && t != PYL_T_INT) {
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be an integer/bool", nbuf);
                break;
            }
            err = 0;
            tr = api->truth(vm, val, &err);
            if (err) {
                if (!api->pending(vm))
                    api->raise(vm, "_mysqlclient: invalid boolean argument");
                return PYL_UNDEF;
            }
            autocommit = tr ? 1 : 0;
            have_auto = 1;
            break;
        }
        case CO_UINT:
        case CO_BOOL:
        case CO_SIZE: {
            int64_t v = api->as_int(vm, val, &ok);
            if (!ok) {
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be an integer", nbuf);
                break;
            }
            if (o->kind == CO_UINT) {
                if (v < 0 || (uint64_t)v > UINT_MAX) {
                    snprintf(ebuf, sizeof ebuf, "connect(): '%s' out of range", nbuf);
                    break;
                }
                unsigned int u = (unsigned int)v;
                if (g_mcl.optionsv(mysql.get(), o->opt, &u) != 0)
                    snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            } else if (o->kind == CO_SIZE) {
                if (v < 0 || (uint64_t)v > ULONG_MAX) {
                    snprintf(ebuf, sizeof ebuf, "connect(): '%s' out of range", nbuf);
                    break;
                }
                unsigned long ul = (unsigned long)v;
                if (g_mcl.optionsv(mysql.get(), o->opt, &ul) != 0)
                    snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            } else {
                madb_bool b = v ? 1 : 0;
                if (g_mcl.optionsv(mysql.get(), o->opt, &b) != 0)
                    snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            }
            break;
        }
        case CO_STR: {
            pylua::MallocPtr<char[]> s;
            if (t == PYL_T_NONE)
                break;
            if (!strdup_arg(api, vm, val, s, &ok)) {
                snprintf(ebuf, sizeof ebuf,
                         (t == PYL_T_STR) ? "connect(): '%s' contains embedded null character"
                                          : "connect(): '%s' must be a string",
                         nbuf);
                break;
            }
            if (sopts.size() >= 32) {
                snprintf(ebuf, sizeof ebuf, "connect(): too many string options (max 32)");
                break;
            }
            const char *sp = s.get();
            sopts.push_back(std::move(s));
            if (!strcmp(nbuf, "charset"))
                charset_given = 1;
            else if (!strcmp(nbuf, "plugin_dir"))
                plugdir_given = 1;
            if (g_mcl.optionsv(mysql.get(), o->opt, sp) != 0)
                snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            break;
        }
        case CO_COMPRESS:
        case CO_NAMED_PIPE: {
            int tr;
            if (t != PYL_T_BOOL && t != PYL_T_INT) {
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be an integer/bool", nbuf);
                break;
            }
            err = 0;
            tr = api->truth(vm, val, &err);
            if (err) {
                if (!api->pending(vm))
                    api->raise(vm, "_mysqlclient: invalid boolean argument");
                return PYL_UNDEF;
            }
            if (tr && g_mcl.optionsv(mysql.get(), o->opt, NULL) != 0)
                snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            break;
        }
        }
    }
    if (ebuf[0]) {
        mysql.reset();
        mcl_raise_db(api, vm, "ProgrammingError", "%s", ebuf);
    }
    // 不默认开启多语句、不强制 charset（与 upstream 一致）；plugin_dir 默认指向 DLL 目录
    if (!plugdir_given && mcl_lib_dir())
        g_mcl.optionsv(mysql.get(), MADB_PLUGIN_DIR, mcl_lib_dir());
    if (!g_mcl.real_connect(mysql.get(), carg[0].get(), carg[1].get(), carg[2].get(), carg[3].get(), port,
                            carg[4].get(), flag) ||
        (have_auto && g_mcl.autocommit(mysql.get(), (madb_bool)(autocommit ? 1 : 0)))) {
        unsigned int e = 0;
        char msg[512];
        mcl_capture_err(mysql.get(), &e, msg, sizeof msg);
        mysql.reset();
        mcl_raise_errno(api, vm, e, msg);
    }
    MclConn *c = mcl_conn_new(std::move(mysql));
    if (!c)
        mcl_raise_builtin(api, vm, "MemoryError", "out of memory");
    std::unique_ptr<MclConn, void (*)(MclConn *)> owner(c, [](MclConn *p) { mcl_conn_unref(p); });
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &MCL_CONN_HOOKS, owner, &box))
        return PYL_UNDEF;
    return box;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_mysqlclient: out of memory");
    } catch (...) {
        return api->raise(vm, "_mysqlclient: unexpected C++ exception");
    }
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__mysqlclient(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                             void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    mcl_api_init();
    if (g_mcl_ok && g_mcl.server_init)
        g_mcl.server_init(0, nullptr, nullptr);
    pyl_value m = api->new_module(vm, "_mysqlclient");
    api->module_set(vm, m, "available", api->new_function(vm, f_available, nullptr));
    api->module_set(vm, m, "load_error", api->new_function(vm, f_load_error, nullptr));
    api->module_set(vm, m, "client_info", api->new_function(vm, f_client_info, nullptr));
    api->module_set(vm, m, "library_init", api->new_function(vm, f_library_init, nullptr));
    api->module_set(vm, m, "debug", api->new_function(vm, f_debug, nullptr));
    api->module_set(vm, m, "escape_string", api->new_function(vm, f_escape_string, nullptr));
    api->module_set(vm, m, "connect", api->new_function(vm, f_connect, nullptr));
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_mysqlclient: out of memory");
} catch (...) {
    return api->raise(vm, "_mysqlclient: unexpected C++ exception");
}

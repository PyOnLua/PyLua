// mariadb_core.cpp — 外置 _mariadb.pil：MariaDB 原生低层（句柄 + 原语）
// ============================================================================
// 设计见 docs/MariaDB驱动设计.md。分工：
//   * 本插件只做"句柄 + 原语"：连接/结果/语句句柄、查询、取行、状态与错误码；
//   * DB-API 异常层级在 stdlib/db/dbapi/__init__.pyl，mariadb 接口形状在
//     stdlib/db/drivers/mariadb/（Connection/Cursor/ConnectionPool）；
//   * 运行期动态加载 MariaDB Connector/C（Windows: libmariadb.dll；macOS:
//     libmariadb.3.dylib；其他: libmariadb.so.3），不 vendor 源码、不链接导入库。
//
// 错误协议（ABI v5，异常优先）：可失败方法直接抛 db.dbapi 已定义的异常实例——
// 类按上游码表选择，实例带 errno/sqlstate/msg 与 (errno, msg) 形态的 args。
// 值语义保持原样：fetch_row 无行 → None，"没有数据"不进异常通道。
//
// 生命周期：结果/语句对象共享 MadbConn 引用计数。连接 close 时先让全部结果/语句
// 失效并释放底层句柄再关 MYSQL（mysql_close 会让语句句柄悬垂）。同一连接发新命令
// 前先 madb_conn_clear_pending：库要求别的结果集必须读尽/释放，否则报
// CR_COMMANDS_OUT_OF_SYNC。free 钩子内不触碰任何 VM API。
//
// 本文件：加载器、per-VM 状态、抛错、连接生命周期、模块函数（connect/set_types）。
// 连接对象方法在 mariadb_conn.cpp，结果对象在 mariadb_result.cpp，预编译语句在
// mariadb_stmt.cpp，取值/组行在 mariadb_conv.cpp。
// ============================================================================

#include "mariadb_internal.h"

#include <limits.h>
#include <memory>
#include <mutex>
#include <new>
#include <stdarg.h>
#include <stdint.h>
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

MariadbApi g_ma;
static lib_t g_lib; // 库句柄：进程常驻，有意不卸载（符号表 g_ma 全程引用其代码）
int g_ma_ok;
char g_ma_err[256];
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
        *(void **)(&g_ma.field) = g_sym(name);                                                                         \
        if (!g_ma.field)                                                                                               \
            missing = name;                                                                                            \
    } while (0)

// 可缺省符号：缺失只降级对应功能（extended metadata），不影响加载
#define SYMOPT(field, name) (*(void **)(&g_ma.field) = g_sym(name))

static lib_t load_one(const char *name) {
#ifdef _WIN32
    // 1) .pil 同目录（部署形态：可执行 + Lib/{_mariadb.pil,libmariadb.dll}）
    wchar_t self[1024];
    HMODULE mod = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)&load_one, &mod);
    if (mod && GetModuleFileNameW(mod, self, 1024)) {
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
    // 2) 可执行同目录（可执行 + Lib/ 之外另放 libmariadb.dll 的形态）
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

int madb_api_init(void) {
    static const char *names[] = {
#ifdef _WIN32
        "libmariadb.dll",
#elif defined(__APPLE__)
        "libmariadb.3.dylib",
        "libmariadb.dylib",
#else
        "libmariadb.so.3",
        "libmariadb.so",
#endif
    };
    const char *missing = NULL;
    size_t i;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_ma_ok || g_lib)
        return g_ma_ok;
    for (i = 0; i < sizeof names / sizeof names[0]; i++) {
        g_lib = load_one(names[i]);
        if (g_lib)
            break;
    }
    if (!g_lib) {
        snprintf(g_ma_err, sizeof g_ma_err, "MariaDB Connector/C library (libmariadb) not found");
        return 0;
    }
    SYM(init, "mysql_init");
    SYM(real_connect, "mysql_real_connect");
    SYM(close, "mysql_close");
    SYM(optionsv, "mysql_optionsv");
    SYM(real_query, "mysql_real_query");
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
    SYM(reconnect, "mariadb_reconnect");
    SYM(kill, "mysql_kill");
    SYM(dump_debug_info, "mysql_dump_debug_info");
    SYM(real_escape_string, "mysql_real_escape_string");
    SYM(set_character_set, "mysql_set_character_set");
    SYM(character_set_name, "mysql_character_set_name");
    SYM(get_character_set_info, "mysql_get_character_set_info");
    SYM(get_client_info, "mysql_get_client_info");
    SYM(get_server_info, "mysql_get_server_info");
    SYM(get_server_version, "mysql_get_server_version");
    SYM(get_server_name, "mysql_get_server_name");
    SYM(mariadb_connection, "mariadb_connection");
    SYM(get_ssl_cipher, "mysql_get_ssl_cipher");
    SYM(get_info, "mariadb_get_info");
    SYM(get_option, "mysql_get_option");
    SYMOPT(get_socket, "mysql_get_socket"); /* Connection.socket 用；旧库缺它不影响加载 */
    SYM(stmt_init, "mysql_stmt_init");
    SYM(stmt_prepare, "mysql_stmt_prepare");
    SYM(stmt_execute, "mysql_stmt_execute");
    SYM(stmt_fetch, "mysql_stmt_fetch");
    SYM(stmt_fetch_column, "mysql_stmt_fetch_column");
    SYM(stmt_store_result, "mysql_stmt_store_result");
    SYM(stmt_param_count, "mysql_stmt_param_count");
    SYM(stmt_attr_set, "mysql_stmt_attr_set");
    SYM(stmt_bind_param, "mysql_stmt_bind_param");
    SYM(stmt_bind_result, "mysql_stmt_bind_result");
    SYM(stmt_close, "mysql_stmt_close");
    SYM(stmt_reset, "mysql_stmt_reset");
    SYM(stmt_free_result, "mysql_stmt_free_result");
    SYM(stmt_errno, "mysql_stmt_errno");
    SYM(stmt_error, "mysql_stmt_error");
    SYM(stmt_sqlstate, "mysql_stmt_sqlstate");
    SYM(stmt_data_seek, "mysql_stmt_data_seek");
    SYM(stmt_num_rows, "mysql_stmt_num_rows");
    SYM(stmt_affected_rows, "mysql_stmt_affected_rows");
    SYM(stmt_insert_id, "mysql_stmt_insert_id");
    SYM(stmt_field_count, "mysql_stmt_field_count");
    SYM(stmt_next_result, "mysql_stmt_next_result");
    SYM(stmt_more_results, "mysql_stmt_more_results");
    SYM(stmt_fetch_fields, "mariadb_stmt_fetch_fields");
    SYMOPT(field_attr, "mariadb_field_attr");
    if (missing) {
        snprintf(g_ma_err, sizeof g_ma_err, "MariaDB Connector/C symbol missing: %s", missing);
        return 0;
    }
#ifdef _WIN32
    // 认证插件目录：连接时默认把 plugin_dir 指向 <DLL 目录>\plugin（存在才用）。
    // 传给库的路径用 UTF-8（库自己按 UTF-8 解读选项串）。
    {
        wchar_t w[1024];
        DWORD n = GetModuleFileNameW(g_lib, w, 1024);
        if (n > 0 && n < 1024) {
            wchar_t *slash = wcsrchr(w, L'\\');
            // 目录名后必须留得下 L"plugin"（6 字符 + NUL）：路径极长时直接放弃默认值，
            // 不得越界写 w（旧代码无条件 lstrcpyW，目录贴尾时栈溢出）。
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
    g_ma_ok = 1;
    return 1;
}

const char *madb_lib_dir(void) { return g_libdir[0] ? g_libdir : NULL; }

// ---------------------------------------------------------------- per-VM 状态
// 持本插件模块的初始化状态。v7 不再缓存裸模块值（sys.modules 可能被脚本移除，
// 裸 pyl_value 会悬垂）：取值一律按 sys.modules["_mariadb"] 现查。
// 状态只由所属 VM 线程访问，无需锁；析构在 VM 的 GC 对象全清之后。
// cls[]：set_types 挂的四个构造类的持久句柄缓存（0=_t_date,1=_t_datetime,
// 2=_t_timedelta,3=_t_decimal）。逐单元格 find_global（sys.modules + 模块字典）是
// 日期/Decimal 列的主要开销；缓存用持久句柄（跨 GC 有效），set_types 重挂时整体失效。
// state[idx]：0=未查/已失效，1=命中（cls 有效），2=确认缺失（负缓存）。
#define MADB_NCLS 4
typedef struct MadbState {
    const pyl_ApiV1 *api = nullptr;
    pyl_vm *vm = nullptr;
    int inited = 0;
    pyl_value cls[MADB_NCLS] = {PYL_NONE, PYL_NONE, PYL_NONE, PYL_NONE};
    uint8_t cls_state[MADB_NCLS] = {};
    ~MadbState() {
        if (api && vm) {
            for (int i = 0; i < MADB_NCLS; i++) {
                if (cls_state[i] == 1 && cls[i] != PYL_NONE)
                    api->handle_release(vm, cls[i]);
                cls[i] = PYL_NONE;
                cls_state[i] = 0;
            }
        }
    }
} MadbState;

static const char madb_state_key = 0; // 状态槽 key（地址身份）

static MadbState *madb_state(const pyl_ApiV1 *api, pyl_vm *vm) {
    return (MadbState *)api->vm_state_get(vm, &madb_state_key);
}

static void madb_state_free(void *p) { delete static_cast<MadbState *>(p); }

static int madb_cls_index(const char *attr) {
    if (!strcmp(attr, "_t_date"))
        return 0;
    if (!strcmp(attr, "_t_datetime"))
        return 1;
    if (!strcmp(attr, "_t_timedelta"))
        return 2;
    if (!strcmp(attr, "_t_decimal"))
        return 3;
    return -1;
}

// 现查本插件模块值：sys.modules["_mariadb"]（模块值由 sys.modules 保根）
pyl_value madb_module(const pyl_ApiV1 *api, pyl_vm *vm) {
    int err = 0;
    pyl_value mods = api->find_global(vm, "sys", "modules", &err);
    if (err)
        return PYL_NONE;
    if (api->type(vm, mods) == PYL_T_DICT) {
        int found = 0;
        pyl_value m = api->dict_get_cstr(vm, mods, "_mariadb", &found, &err);
        return (err || !found) ? PYL_NONE : m;
    }
    pyl_value key = api->new_str(vm, "_mariadb", 8);
    pyl_value m = api->getitem(vm, mods, key, &err);
    return err ? PYL_NONE : m;
}

// set_types 重挂构造类：旧缓存句柄释放并整体失效
static void madb_cls_cache_clear(const pyl_ApiV1 *api, pyl_vm *vm) {
    MadbState *st = madb_state(api, vm);
    int i;
    if (!st)
        return;
    for (i = 0; i < MADB_NCLS; i++) {
        if (st->cls_state[i] == 1 && st->cls[i] != PYL_NONE)
            api->handle_release(vm, st->cls[i]);
        st->cls[i] = PYL_NONE;
        st->cls_state[i] = 0;
    }
}

pyl_value madb_type_cls(const pyl_ApiV1 *api, pyl_vm *vm, const char *attr) {
    MadbState *st = madb_state(api, vm);
    int idx = madb_cls_index(attr);
    int err = 0;
    pyl_value v;
    if (st && idx >= 0) {
        if (st->cls_state[idx] == 1)
            return st->cls[idx];
        if (st->cls_state[idx] == 2)
            return PYL_NONE;
    }
    v = api->find_global(vm, "_mariadb", attr, &err);
    if (err || v == PYL_NONE) {
        if (st && idx >= 0)
            st->cls_state[idx] = 2; // 负缓存：无构造类时逐格重查 sys.modules 很贵
        return PYL_NONE;
    }
    if (st && idx >= 0) {
        pyl_value hv = api->handle_retain(vm, v); // 临时句柄 → 持久句柄（跨调用有效）
        if (api->pending(vm) || hv == PYL_UNDEF)
            return PYL_UNDEF;
        st->cls[idx] = hv;
        st->cls_state[idx] = 1;
        return st->cls[idx];
    }
    return v;
}

// ---------------------------------------------------------------- 抛错

static int in_set(unsigned int e, const unsigned int *set) {
    for (; *set; set++)
        if (*set == e)
            return 1;
    return 0;
}

// 上游 get_exception_type 的码表：连接类客户端错误 → InterfaceError；指定服务器
// 错误 → Data/Programming/IntegrityError；其余 >= 1000 → OperationalError（客户端错误码
// 也是 2000 起，连接失败等落在这一支），否则 InternalError。
static const char *exc_class_for(unsigned int e) {
    static const unsigned int interface_err[] = {MADB_CR_SERVER_LOST,          MADB_CR_SERVER_GONE_ERROR,
                                                 MADB_CR_SERVER_HANDSHAKE_ERR, MADB_CR_IPSOCK_ERROR,
                                                 MADB_CR_COMMANDS_OUT_OF_SYNC, 0};
    static const unsigned int data_err[] = {1406, 1441, 1230, 1171, 1264, 1265, 0};
    static const unsigned int programming_err[] = {1065, 1179, 1007, 1110, 1111, 1082, 1741, 1146, 1449,
                                                   1064, 1149, 1113, 1112, 1102, 1103, 1049, 1054, 0};
    static const unsigned int integrity_err[] = {1215, 1062, 1169, 1364, 1216, 1452, 1217, 1451,
                                                 1400, 1401, 1048, 1690, 4025, 1826, 0};
    if (e == 0 || in_set(e, interface_err))
        return "InterfaceError";
    if (in_set(e, data_err))
        return "DataError";
    if (in_set(e, programming_err))
        return "ProgrammingError";
    if (in_set(e, integrity_err))
        return "IntegrityError";
    return e >= 1000 ? "OperationalError" : "InternalError";
}

static void raise_formatted(const pyl_ApiV1 *api, pyl_vm *vm, const char *mod, const char *cls, const char *fmt,
                            va_list ap) {
    char buf[512];
    vsnprintf(buf, sizeof buf, fmt, ap);
    api->raise_exception(vm, mod, cls, buf);
    return;
}

void madb_raise_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    raise_formatted(api, vm, "builtins", cls, fmt, ap);
    va_end(ap);
}

void madb_raise_db(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    raise_formatted(api, vm, MADB_EXC_MODULE, cls, fmt, ap);
    va_end(ap);
}

// 抛 (errno, sqlstate, msg)：实例属性 errno/sqlstate/msg + args=(errno, msg)
// （BaseException 对双参的 str 输出 "(errno, 'msg')"，与上游 str(e) 同形）。
void madb_raise_errno(const pyl_ApiV1 *api, pyl_vm *vm, unsigned int e, const char *ss, const char *msg) {
    const char *cls = exc_class_for(e);
    // 错误文本/状态指向库内部缓冲，new_exception 会调用脚本异常类构造器（可重入 close）：
    // 进入任何脚本回调前先复制，后续只读栈副本。
    char msgbuf[512], ssbuf[16];
    snprintf(msgbuf, sizeof msgbuf, "%s", msg ? msg : "unknown error");
    snprintf(ssbuf, sizeof ssbuf, "%s", ss ? ss : "HY000");
    const char *msg0 = msgbuf;
    const char *ss0 = ssbuf;
    int err = 0;
    pyl_value exc = api->new_exception(vm, MADB_EXC_MODULE, cls, msg0, &err);
    if (!err) {
        int e2 = 0;
        // 异常实例与属性值在 setattr 序列期间只存在于 C 局部：句柄本身是根，无需额外保活
        pyl_value ve = api->new_int(vm, (int64_t)e);
        pyl_value vmsg = api->new_str(vm, msg0, strlen(msg0));
        pyl_value vss = api->new_str(vm, ss0, strlen(ss0));
        pyl_value items[2];
        pyl_value vargs;
        items[0] = ve;
        items[1] = vmsg;
        vargs = api->new_tuple(vm, items, 2);
        api->setattr(vm, exc, "errno", ve, &e2);
        api->setattr(vm, exc, "sqlstate", vss, &e2);
        api->setattr(vm, exc, "msg", vmsg, &e2);
        api->setattr(vm, exc, "args", vargs, &e2);
        api->raise_value(vm, exc);
        return;
    }
    api->raise_exception(vm, MADB_EXC_MODULE, cls, msg0);
    return;
}

void madb_raise_err(const pyl_ApiV1 *api, pyl_vm *vm, const madb_mysql *mysql, const madb_stmt *stmt) {
    unsigned int e = 0;
    const char *msg = NULL, *ss = NULL;
    char nbuf[64];
    if (stmt) {
        e = g_ma.stmt_errno((madb_stmt *)stmt);
        msg = g_ma.stmt_error((madb_stmt *)stmt);
        ss = g_ma.stmt_sqlstate((madb_stmt *)stmt);
    } else if (mysql) {
        e = g_ma.errcode((madb_mysql *)mysql);
        msg = g_ma.error((madb_mysql *)mysql);
        ss = g_ma.sqlstate((madb_mysql *)mysql);
    }
    if (!msg || !*msg) {
        snprintf(nbuf, sizeof nbuf, "unknown error %u", e);
        msg = nbuf;
    }
    if (!ss || !*ss)
        ss = "HY000";
    madb_raise_errno(api, vm, e, ss, msg);
    return;
}

void madb_check_conn(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c) {
    if (!c || c->closed) {
        madb_raise_db(api, vm, "ProgrammingError", "Invalid connection or not connected");
        return;
    }
}

// ---------------------------------------------------------------- 受保护调用

void madb_guard(const pyl_ApiV1 *api, pyl_vm *vm, pyl_pcall_native_fn fn, void *ud) {
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, fn, ud, &e))
        api->raise_value(vm, e);
}

// str_data 指针仅到下次 api 调用有效：取副本（*len_out 收原始长度）
pylua::MallocPtr<char[]> madb_arg_strdup_len(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname,
                                             size_t *len_out) {
    size_t n = 0;
    const char *s;
    if (v == PYL_UNDEF || api->type(vm, v) != PYL_T_STR) {
        madb_raise_builtin(api, vm, "TypeError", "%s must be str", argname);
        return nullptr;
    }
    s = api->str_data(vm, v, &n);
    if (s && memchr(s, '\0', n) != nullptr) {
        madb_raise_builtin(api, vm, "ValueError", "%s must not contain null bytes", argname);
        return nullptr;
    }
    pylua::MallocPtr<char[]> out((char *)malloc(n + 1));
    if (!out) {
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return nullptr;
    }
    memcpy(out.get(), s ? s : "", n);
    out[n] = 0;
    if (len_out)
        *len_out = n;
    return out;
}
pylua::MallocPtr<char[]> madb_arg_strdup(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *argname) {
    return madb_arg_strdup_len(api, vm, v, argname, NULL);
}

// ---------------------------------------------------------------- 连接生命周期

MadbConnOwner madb_conn_new(MadbMysqlPtr db) {
    MadbConnOwner c(new (std::nothrow) MadbConn());
    if (c) {
        c->db = std::move(db);
        c->refs = 1;
    }
    return c;
}

void madb_conn_ref(MadbConn *c) { c->refs++; }

void madb_link_res(MadbConn *c, MadbRes *r) {
    r->prev = NULL;
    r->next = c->res;
    if (c->res)
        c->res->prev = r;
    c->res = r;
}

void madb_unlink_res(MadbRes *r) {
    MadbConn *c = r->conn;
    if (r->prev)
        r->prev->next = r->next;
    else if (c)
        c->res = r->next;
    if (r->next)
        r->next->prev = r->prev;
    r->next = r->prev = NULL;
}

void madb_link_stmt(MadbConn *c, MadbStmt *s) {
    s->prev = NULL;
    s->next = c->stmt;
    if (c->stmt)
        c->stmt->prev = s;
    c->stmt = s;
}

void madb_unlink_stmt(MadbStmt *s) {
    MadbConn *c = s->conn;
    if (s->prev)
        s->prev->next = s->next;
    else if (c)
        c->stmt = s->next;
    if (s->next)
        s->next->prev = s->prev;
    s->next = s->prev = NULL;
}

// 释放文本结果的底层句柄。非缓冲结果必须先读尽：否则库在 free_result 里自行跳读
// 剩余行（网络 I/O）。调用后连接错误码可能被清掉，调用方需要时先抓取。
void madb_res_release(MadbRes *r) {
    if (!r->res)
        return;
    if (r->unbuffered && !r->eof) {
        while (g_ma.fetch_row(r->res.get())) {
        }
        r->eof = 1;
    }
    r->res.reset(); // 属主析构 = mysql_free_result
    r->gen++;
}

// 丢弃一条查询的后续结果集（多语句/存储过程），让连接回到可发命令状态。
// 后续语句出错时 next_result 返回 1：此时服务端已停止执行余下语句，直接跳出。
void madb_conn_drain_more(MadbConn *c) {
    while (g_ma.more_results(c->db.get())) {
        if (g_ma.next_result(c->db.get()) != 0)
            break; // -1 无更多 / 1 出错
        if (g_ma.field_count(c->db.get()) == 0)
            continue;
        MadbResPtr res(g_ma.use_result(c->db.get())); // 不缓冲：让库跳读剩余行包；出作用域即释放
    }
}

void madb_conn_close(MadbConn *c) {
    MadbRes *r;
    MadbStmt *s;
    if (!c || c->closed)
        return;
    c->closed = 1;
    // mysql_close 会让语句句柄悬垂：先把本连接的结果/语句标为失效并释放。
    // 语句的结果分两遍释放：库只允许在"别的语句无待决结果"时 free_result，所以先放
    // 尚未读完的，再放其余的。
    for (r = c->res; r; r = r->next)
        madb_res_release(r);
    for (s = c->stmt; s; s = s->next) {
        if (s->stmt && s->has_result && !s->eof) {
            g_ma.stmt_free_result(s->stmt.get());
            s->has_result = 0;
        }
    }
    for (s = c->stmt; s; s = s->next) {
        if (!s->stmt)
            continue;
        if (s->has_result)
            g_ma.stmt_free_result(s->stmt.get());
        s->stmt.reset(); // 属主析构 = mysql_stmt_close（只此一次）
        madb_stmt_invalidate(s);
    }
    c->db.reset(); // 属主析构 = mysql_close（全部语句句柄已先关闭）
}

void madb_conn_unref(MadbConn *c) {
    if (!c)
        return;
    if (--c->refs == 0) {
        madb_conn_close(c);
        delete c;
    }
}

// 同连接发新命令前清掉待决结果。库的状态机要求：非缓冲文本结果必须读尽，
// 其它语句停在任何"待 use/store"状态时，新命令一律 CR_COMMANDS_OUT_OF_SYNC。
// 只读游标语句不占连接（madb_have_pending_results 豁免），直接 free_result 即可。
void madb_conn_clear_pending(MadbConn *c) {
    MadbRes *r;
    MadbStmt *s;
    if (!c || c->closed || !c->db)
        return;
    // 取行构造期（脚本 Decimal/日期构造器重入）不得释放正在使用的行缓冲：
    // 这里静默跳过，重入的命令随后由库报 CR_COMMANDS_OUT_OF_SYNC（干净错误，非 UAF）。
    if (c->in_fetch)
        return;
    for (r = c->res; r; r = r->next) {
        if (!r->res)
            continue;
        madb_res_release(r);
        madb_conn_drain_more(c);
    }
    for (s = c->stmt; s; s = s->next) {
        if (!s->stmt || !s->has_result)
            continue;
        if (!s->cursor) {
            // 非缓冲：读到结尾；多结果集逐个读尽
            for (;;) {
                if (!s->stored && !s->eof) {
                    int rc;
                    // 哑绑定下超长列会报 DATA_TRUNCATED——行本身已消费，必须继续读，
                    // 否则残留行包让连接协议失步（后续命令一律 CR_COMMANDS_OUT_OF_SYNC）。
                    while ((rc = g_ma.stmt_fetch(s->stmt.get())) == 0 || rc == MADB_STMT_DATA_TRUNCATED) {
                    }
                    s->eof = 1;
                }
                if (!g_ma.stmt_more_results(s->stmt.get()))
                    break;
                if (g_ma.stmt_next_result(s->stmt.get()) != 0)
                    break;
                s->stored = 0;
                s->eof = !(g_ma.stmt_field_count(s->stmt.get()) > 0);
            }
        }
        g_ma.stmt_free_result(s->stmt.get());
        s->has_result = 0;
        s->stored = 0;
        s->eof = 1;
        s->gen++; // 状态已变：fetch 循环跨 gc_poll 的代际校验须失效（M21）
    }
}

// ---------------------------------------------------------------- 模块函数

#define MADB_UNUSED(ab, nargs, kw)                                                                                     \
    (void)(ab);                                                                                                        \
    (void)(nargs);                                                                                                     \
    (void)(kw)

static pyl_value f_available(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MADB_UNUSED(ab, nargs, kw);
    (void)user;
    return api->new_int(vm, g_ma_ok ? 1 : 0);
}

static pyl_value f_libversion(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const char *v = g_ma_ok ? g_ma.get_client_info() : "";
    MADB_UNUSED(ab, nargs, kw);
    (void)user;
    return api->new_str(vm, v ? v : "", strlen(v ? v : ""));
}

static pyl_value f_load_error(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const char *e = g_ma_ok ? "" : g_ma_err;
    MADB_UNUSED(ab, nargs, kw);
    (void)user;
    return api->new_str(vm, e, strlen(e));
}

// set_types(date, datetime, timedelta, Decimal)：脚本前端回挂四个构造类
static pyl_value f_set_types(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    static const char *const names[4] = {"_t_date", "_t_datetime", "_t_timedelta", "_t_decimal"};
    pyl_value m;
    int i;
    MADB_UNUSED(ab, nargs, kw);
    (void)user;
    if (nargs < 4) {
        api->raise(vm, "_mariadb: set_types(date, datetime, timedelta, Decimal)");
        return PYL_UNDEF;
    }
    madb_cls_cache_clear(api, vm); // 重挂构造类：旧缓存句柄释放（逐格 find_global 已不必要）
    m = madb_module(api, vm);
    for (i = 0; i < 4; i++)
        api->module_set(vm, m, names[i], api->arg(vm, i));
    return PYL_NONE;
}

// 连接参数：脚本层把关键字归一为 [[名称, 值], ...]（原生层无法枚举关键字参数），
// 值只含 str/int/bool/None。
typedef enum {
    CO_ARG, // mysql_real_connect 的实参（idx 见表）
    CO_PORT,
    CO_FLAG,
    CO_AUTOCOMMIT,
    CO_UINT,    // mysql_optionsv 收 unsigned int*
    CO_BOOL,    // 收 my_bool*
    CO_SIZE,    // 收 size_t*
    CO_STR,     // 收 char*
    CO_COMPRESS // 开关：无实参
} co_kind;

typedef struct {
    const char *name;
    unsigned char kind;
    unsigned char idx;
    int opt; // enum mysql_option
} ConnOpt;

static const ConnOpt kConnOpts[] = {{"host", CO_ARG, 0, 0},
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
                                    {"init_command", CO_STR, 0, MADB_INIT_COMMAND},
                                    {"default_file", CO_STR, 0, MADB_READ_DEFAULT_FILE},
                                    {"default_group", CO_STR, 0, MADB_READ_DEFAULT_GROUP},
                                    {"plugin_dir", CO_STR, 0, MADB_PLUGIN_DIR},
                                    {"default_auth", CO_STR, 0, MADB_DEFAULT_AUTH},
                                    {"server_public_key", CO_STR, 0, MADB_SERVER_PUBLIC_KEY},
                                    {"ssl_key", CO_STR, 0, MADB_OPT_SSL_KEY},
                                    {"ssl_cert", CO_STR, 0, MADB_OPT_SSL_CERT},
                                    {"ssl_ca", CO_STR, 0, MADB_OPT_SSL_CA},
                                    {"ssl_capath", CO_STR, 0, MADB_OPT_SSL_CAPATH},
                                    {"ssl_cipher", CO_STR, 0, MADB_OPT_SSL_CIPHER},
                                    {"ssl_crl", CO_STR, 0, MADB_OPT_SSL_CRL},
                                    {"ssl_crlpath", CO_STR, 0, MADB_OPT_SSL_CRLPATH},
                                    {"tls_version", CO_STR, 0, MADB_OPT_TLS_VERSION},
                                    {"tls_fp", CO_STR, 0, MADB_OPT_TLS_PEER_FP},
                                    {"tls_fp_list", CO_STR, 0, MADB_OPT_TLS_PEER_FP_LIST},
                                    {"charset", CO_STR, 0, MADB_SET_CHARSET_NAME},
                                    {NULL, 0, 0, 0}};

// 不抛错的取值：连接循环里任何抛错（异常）都会跳过 mysql_close，
// 所以循环内一律用返回值报错、出循环后统一释放再抛。
// 精确根：返回值是 opts/pair 的子值，随实参区可达；连接选项只允许 list，无脚本重入。
static pyl_value list_at(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value list, int64_t i) {
    int err = 0;
    pyl_value v;
    if (list == PYL_UNDEF)
        return PYL_UNDEF; // 上一层已失败：不得再对哨兵取下标
    v = api->seq_get(vm, list, i, &err);
    return err ? PYL_UNDEF : v;
}

static pylua::MallocPtr<char[]> strdup_arg(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, int *ok) {
    size_t n = 0;
    const char *s;
    *ok = 0;
    if (api->type(vm, v) != PYL_T_STR)
        return nullptr;
    s = api->str_data(vm, v, &n);
    if (s && memchr(s, '\0', n) != nullptr)
        return nullptr;
    pylua::MallocPtr<char[]> out((char *)malloc(n + 1));
    if (!out)
        return nullptr;
    memcpy(out.get(), s ? s : "", n);
    out[n] = 0;
    *ok = 1;
    return out;
}

// 连接阶段失败：抓取错误 → 关句柄 → 抛（登记异常会跑脚本异常类构造器，句柄必须先释放）
static void connect_fail(const pyl_ApiV1 *api, pyl_vm *vm, MadbMysqlPtr &mysql) {
    madb_mysql *h = mysql.get(); // 借用：只用于读取错误区
    unsigned int e = g_ma.errcode(h);
    const char *em = g_ma.error(h), *ss = g_ma.sqlstate(h);
    char msg[512], sbuf[16];
    snprintf(msg, sizeof msg, "%s", (em && *em) ? em : "unknown error");
    snprintf(sbuf, sizeof sbuf, "%s", (ss && *ss) ? ss : "HY000");
    mysql.reset();
    madb_raise_errno(api, vm, e, sbuf, msg);
    return;
}

static pyl_value f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    pyl_value opts;
    int64_t n = 0, i;
    int err = 0, have_auto = 0, autocommit = 0, charset_given = 0, plugdir_given = 0;
    unsigned int port = 0;
    unsigned long flag = MADB_CLIENT_MULTI_RESULTS; // CALL 的多结果集需要 MULTI_RESULTS
    // 连接句柄 / 实参副本 / 选项串副本都是属主：任一失败出口自动释放；连接成功后句柄移交 MadbConn
    MadbMysqlPtr mysql;
    MadbConnOwner c;
    pylua::MallocPtr<char[]> carg[5];
    pylua::MallocPtr<char[]> sopts[32]; // 选项串副本：保持到连接完成（库是否拷贝各选项不一）
    int nsopts = 0;
    char nbuf[48], ebuf[128];
    MADB_UNUSED(ab, nargs, kw);
    (void)user;
    if (!g_ma_ok) {
        madb_raise_db(api, vm, "InterfaceError", "%s", g_ma_err);
        return PYL_UNDEF;
    }
    if (nargs < 1 || api->type(vm, api->arg(vm, 0)) != PYL_T_LIST) {
        madb_raise_builtin(api, vm, "TypeError", "connect(opts) expects a list of [name, value]");
        return PYL_UNDEF;
    }
    opts = api->arg(vm, 0);
    n = api->len(vm, opts, &err);
    if (err) {
        madb_raise_builtin(api, vm, "TypeError", "connect(opts) expects a list of [name, value]");
        return PYL_UNDEF;
    }
    mysql.reset(g_ma.init(NULL));
    if (!mysql) {
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    ebuf[0] = 0;
    for (i = 0; i < n && !ebuf[0]; i++) {
        pyl_value pair = list_at(api, vm, opts, i);
        pyl_value namev = list_at(api, vm, pair, 0);
        pyl_value val = list_at(api, vm, pair, 1);
        const ConnOpt *o = NULL;
        size_t k, nl = 0;
        const char *ns = NULL;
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
            carg[o->idx] = strdup_arg(api, vm, val, &ok); // 换持：旧副本随属主释放
            if (!ok)
                snprintf(ebuf, sizeof ebuf,
                         (t == PYL_T_STR) ? "connect(): '%s' contains embedded null character"
                                          : "connect(): '%s' must be a string",
                         nbuf);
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
            if (t != PYL_T_BOOL && t != PYL_T_INT) { // 不跑 __bool__：脚本重入会在本函数内异常
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be an integer/bool", nbuf);
                break;
            }
            err = 0;
            tr = api->truth(vm, val, &err);
            if (err) {
                if (!api->pending(vm))
                    api->raise(vm, "_mariadb: invalid boolean argument");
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
                if (v < 0 || (uint64_t)v > 0xFFFFFFFFull) { // 负值/超界不得静默回绕
                    snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be between 0 and 4294967295", nbuf);
                    break;
                }
                unsigned int u = (unsigned int)v;
                if (g_ma.optionsv(mysql.get(), o->opt, &u) != 0)
                    snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            } else if (o->kind == CO_SIZE) {
                // 库按 unsigned long* 读该选项（Win64 上 32 位）：不得传 size_t*（64 位）
                if (v < 0 || (uint64_t)v > (uint64_t)~(unsigned long)0) {
                    snprintf(ebuf, sizeof ebuf, "connect(): '%s' is out of range", nbuf);
                    break;
                }
                unsigned long ul = (unsigned long)v;
                if (g_ma.optionsv(mysql.get(), o->opt, &ul) != 0)
                    snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            } else {
                madb_bool b = v ? 1 : 0;
                if (g_ma.optionsv(mysql.get(), o->opt, &b) != 0)
                    snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            }
            break;
        }
        case CO_STR: {
            if (t == PYL_T_NONE)
                break;
            pylua::MallocPtr<char[]> s = strdup_arg(api, vm, val, &ok);
            if (!ok) {
                snprintf(ebuf, sizeof ebuf,
                         (t == PYL_T_STR) ? "connect(): '%s' contains embedded null character"
                                          : "connect(): '%s' must be a string",
                         nbuf);
                break;
            }
            if (nsopts >= (int)(sizeof sopts / sizeof sopts[0])) {
                // 超限必须在这里收口：s 不入库，随作用域释放（不得把已释放内存交给 optionsv）
                snprintf(ebuf, sizeof ebuf, "connect(): too many string options (max %d)",
                         (int)(sizeof sopts / sizeof sopts[0]));
                break;
            }
            const char *sp = s.get(); // 库是否拷贝选项串不一：副本在 sopts 里活到连接完成
            sopts[nsopts++] = std::move(s);
            if (!strcmp(nbuf, "charset"))
                charset_given = 1;
            else if (!strcmp(nbuf, "plugin_dir"))
                plugdir_given = 1;
            if (g_ma.optionsv(mysql.get(), o->opt, sp) != 0)
                snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            break;
        }
        case CO_COMPRESS: {
            int tr;
            if (t != PYL_T_BOOL && t != PYL_T_INT) {
                snprintf(ebuf, sizeof ebuf, "connect(): '%s' must be an integer/bool", nbuf);
                break;
            }
            err = 0;
            tr = api->truth(vm, val, &err);
            if (err) {
                if (!api->pending(vm))
                    api->raise(vm, "_mariadb: invalid boolean argument");
                return PYL_UNDEF;
            }
            if (tr && g_ma.optionsv(mysql.get(), MADB_OPT_COMPRESS, NULL) != 0)
                snprintf(ebuf, sizeof ebuf, "connect(): failed to set option '%s'", nbuf);
            break;
        }
        }
    }
    if (ebuf[0]) {
        mysql.reset();
        madb_raise_db(api, vm, "ProgrammingError", "%s", ebuf);
        return PYL_UNDEF;
    }
    // 默认：utf8mb4 + <DLL 目录>\plugin（存在时）。多语句不默认开启（安全面：注入放大，
    // 且与 CPython mysqlclient 默认一致）——需要时由 client_flag OR CLIENT_MULTI_STATEMENTS。
    if (!charset_given)
        g_ma.optionsv(mysql.get(), MADB_SET_CHARSET_NAME, "utf8mb4");
    if (!plugdir_given && madb_lib_dir())
        g_ma.optionsv(mysql.get(), MADB_PLUGIN_DIR, madb_lib_dir());
    if (!g_ma.real_connect(mysql.get(), carg[0].get(), carg[1].get(), carg[2].get(), carg[3].get(), port, carg[4].get(),
                           flag) ||
        (have_auto && g_ma.autocommit(mysql.get(), (madb_bool)(autocommit ? 1 : 0)))) {
        connect_fail(api, vm, mysql);
        return PYL_UNDEF;
    }
    c = madb_conn_new(std::move(mysql)); // 连接成功：句柄所有权移交连接对象
    if (!c) {
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &MADB_CONN_HOOKS, c, &box))
        return PYL_UNDEF; // 失败：c 析构 = 引用归零 → 关闭连接并释放
    return box;
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__mariadb(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) try {
    pyl_value m = api->new_module(vm, "_mariadb");
    MadbState *st;
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    madb_api_init();
    // per-VM 状态：首次导入创建并登记析构；重复导入复用同一状态（同 ctypes）
    st = madb_state(api, vm);
    if (!st) {
        // st_owner 持有状态直到登记成功（失败出口自动析构）；登记后归 VM（析构回调 madb_state_free）
        std::unique_ptr<MadbState> st_owner(new (std::nothrow) MadbState());
        if (!st_owner) {
            api->raise(vm, "_mariadb: out of memory");
            return PYL_UNDEF;
        }
        st_owner->api = api;
        st_owner->vm = vm;
        if (api->vm_state_set(vm, &madb_state_key, st_owner.get(), madb_state_free) != 0) {
            api->raise(vm, "_mariadb: cannot register VM state");
            return PYL_UNDEF;
        }
        st = st_owner.release();
    }
    st->inited = 1;
    // 重复 import：旧类型缓存是持久句柄，必须先 release 再整体失效（否则每次重导漏 4 个根）。
    madb_cls_cache_clear(api, vm);
    api->module_set(vm, m, "available", api->new_function(vm, f_available, NULL));
    api->module_set(vm, m, "libversion", api->new_function(vm, f_libversion, NULL));
    api->module_set(vm, m, "load_error", api->new_function(vm, f_load_error, NULL));
    api->module_set(vm, m, "set_types", api->new_function(vm, f_set_types, NULL));
    api->module_set(vm, m, "connect", api->new_function(vm, f_connect, NULL));
    return m;
} catch (...) {
    return api->raise(vm, "_mariadb: C++ exception escaped plugin entry");
}

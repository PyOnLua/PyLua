// sqlite_core.cpp — 外置 _sqlite3.pil：SQLite 原生低层（DB-API 轮 2026-12-04）
// ============================================================================
// 设计见 docs/DB-API设计.md §5。分工：
//   * 本插件只做"句柄 + 原语"：连接/语句句柄、bind/step/column、错误码；
//   * DB-API 异常层级与公共层在 stdlib/db/dbapi/__init__.pyl，
//     Connection/Cursor/Row 形状在 stdlib/db/drivers/sqlite3.pyl；
//   * 运行期动态加载系统 SQLite（Windows: .pil/exe 同目录 sqlite3.dll →
//     System32\winsqlite3.dll；POSIX: libsqlite3.so.0 → .so → .dylib），
//     不 vendor SQLite 源码、不链接导入库。
//
// 错误协议（ABI v5，异常优先）：可失败方法直接抛 db.dbapi 已定义的异常实例
// （raise_exception("db.dbapi", cls, msg)）；裸 import _sqlite3（未加载公共层）时
// 查找失败回落 RuntimeError。值语义保持原样：fetchone 无行 → None，
// fetchmany 空 → []，"没有数据" 不进异常通道。
//
// 生命周期：Conn（连接状态 + sqlite3 句柄属主）由 Connection 插件对象与各游标以 shared_ptr
// 共享所有权；连接 free 只释放共享引用（最后一个引用归零时 close_v2：deferred 关闭，SQLite
// 负责后续回滚）；游标 free 只 finalize 语句再释放共享引用。free 钩子内不触碰任何 VM API。
// ============================================================================

#include "host/pylua_ext.hpp"

#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <mutex>
#include <string.h>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <wchar.h>
#include <windows.h>
typedef HMODULE lib_t;
#else
#include <dlfcn.h>
typedef void *lib_t;
#endif

using pylua::MallocPtr;

// ---------------------------------------------------------------- SQLite 最小函数表
// 不包含 sqlite3.h：仅按 C ABI 声明用到的符号（与 ssl_core.cpp 同法）。
typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
typedef struct sqlite3_context sqlite3_context;
typedef struct sqlite3_value sqlite3_value;
typedef void (*sql_destructor)(void *);

#define SQL_OK 0
#define SQL_ROW 100
#define SQL_DONE 101

// sqlite3_create_function flags / value types（sqlite3.h 固定值）
#define SQLITE_UTF8 1
#define SQLITE_DETERMINISTIC 0x800
#define SQLV_NULL 5
#define SQLV_INTEGER 1
#define SQLV_FLOAT 2
#define SQLV_TEXT 3
#define SQLV_BLOB 4

#define SQLITE_INTERNAL 2
#define SQLITE_PERM 3
#define SQLITE_ABORT 4
#define SQLITE_BUSY 5
#define SQLITE_LOCKED 6
#define SQLITE_NOMEM 7
#define SQLITE_READONLY 8
#define SQLITE_INTERRUPT 9
#define SQLITE_IOERR 10
#define SQLITE_CORRUPT 11
#define SQLITE_NOTFOUND 12
#define SQLITE_FULL 13
#define SQLITE_CANTOPEN 14
#define SQLITE_PROTOCOL 15
#define SQLITE_EMPTY 16
#define SQLITE_SCHEMA 17
#define SQLITE_TOOBIG 18
#define SQLITE_CONSTRAINT 19
#define SQLITE_MISMATCH 20
#define SQLITE_MISUSE 21
#define SQLITE_NOLFS 22
#define SQLITE_AUTH 23
#define SQLITE_FORMAT 24
#define SQLITE_RANGE 25
#define SQLITE_NOTADB 26

#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_OPEN_CREATE 0x00000004
#define SQLITE_OPEN_URI 0x00000040

#define SQL_TRANSIENT ((sql_destructor)(intptr_t)-1)

typedef struct SqliteApi {
    int (*open_v2)(const char *, sqlite3 **, int, const char *);
    int (*close_v2)(sqlite3 *);
    int (*prepare_v2)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
    int (*step)(sqlite3_stmt *);
    int (*finalize)(sqlite3_stmt *);
    int (*reset)(sqlite3_stmt *);
    int (*clear_bindings)(sqlite3_stmt *);
    int (*bind_parameter_count)(sqlite3_stmt *);
    const char *(*bind_parameter_name)(sqlite3_stmt *, int);
    int (*bind_null)(sqlite3_stmt *, int);
    int (*bind_int64)(sqlite3_stmt *, int, long long);
    int (*bind_double)(sqlite3_stmt *, int, double);
    int (*bind_text)(sqlite3_stmt *, int, const char *, int, sql_destructor);
    int (*bind_blob)(sqlite3_stmt *, int, const void *, int, sql_destructor);
    int (*column_count)(sqlite3_stmt *);
    const char *(*column_name)(sqlite3_stmt *, int);
    int (*column_type)(sqlite3_stmt *, int);
    long long (*column_int64)(sqlite3_stmt *, int);
    double (*column_double)(sqlite3_stmt *, int);
    const unsigned char *(*column_text)(sqlite3_stmt *, int);
    const void *(*column_blob)(sqlite3_stmt *, int);
    int (*column_bytes)(sqlite3_stmt *, int);
    int (*errcode)(sqlite3 *);
    int (*extended_errcode)(sqlite3 *);
    const char *(*errmsg)(sqlite3 *);
    const char *(*errstr)(int);
    int (*changes)(sqlite3 *);
    long long (*last_insert_rowid)(sqlite3 *);
    int (*get_autocommit)(sqlite3 *);
    int (*total_changes)(sqlite3 *);
    int (*busy_timeout)(sqlite3 *, int);
    int (*stmt_readonly)(sqlite3_stmt *);
    const char *(*libversion)(void);
    // v2：UDF / 转换器
    const char *(*column_decltype)(sqlite3_stmt *, int);
    int (*create_function_v2)(sqlite3 *, const char *, int, int, void *,
                              void (*)(sqlite3_context *, int, sqlite3_value **),
                              void (*)(sqlite3_context *, int, sqlite3_value **), void (*)(sqlite3_context *),
                              void (*)(void *));
    void *(*user_data)(sqlite3_context *);
    int (*value_type)(sqlite3_value *);
    long long (*value_int64)(sqlite3_value *);
    double (*value_double)(sqlite3_value *);
    const unsigned char *(*value_text)(sqlite3_value *);
    const void *(*value_blob)(sqlite3_value *);
    int (*value_bytes)(sqlite3_value *);
    void (*result_null)(sqlite3_context *);
    void (*result_int64)(sqlite3_context *, long long);
    void (*result_double)(sqlite3_context *, double);
    void (*result_text)(sqlite3_context *, const char *, int, sql_destructor);
    void (*result_blob)(sqlite3_context *, const void *, int, sql_destructor);
    void (*result_error)(sqlite3_context *, const char *, int);
} SqliteApi;

static SqliteApi g;
static lib_t g_lib; // 进程常驻：不卸载（g 的函数指针指向库内）
static int g_ok;
static char g_err[256];

static std::mutex g_lock; // 串行化并发首次加载

static void *g_sym(const char *name) {
#ifdef _WIN32
    return (void *)GetProcAddress(g_lib, name);
#else
    return dlsym(g_lib, name);
#endif
}

#define SYM(field, name)                                                                                               \
    do {                                                                                                               \
        *(void **)(&g.field) = g_sym(name);                                                                            \
        if (!g.field)                                                                                                  \
            missing = name;                                                                                            \
    } while (0)

static lib_t load_one(const char *name) {
#ifdef _WIN32
    // 1) .pil 同目录（部署形态：可执行 + Lib/{_sqlite3.pil,sqlite3.dll}）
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
    // 2) 可执行同目录（可执行 + Lib/ 之外另放 sqlite3.dll 的形态）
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
    // 3) 系统搜索序（winsqlite3.dll 在 System32）
    return LoadLibraryA(name);
#else
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}

static void api_init(void) {
    static const char *names[] = {
#ifdef _WIN32
        "sqlite3.dll",
        "winsqlite3.dll",
#elif defined(__APPLE__)
        "libsqlite3.dylib",
        "libsqlite3.0.dylib",
#else
        "libsqlite3.so.0",
        "libsqlite3.so",
#endif
    };
    const char *missing = NULL;
    size_t i;
    std::lock_guard<std::mutex> lock(g_lock); // 各出口自动解锁
    if (g_ok || g_lib) {
        return;
    }
    for (i = 0; i < sizeof names / sizeof names[0]; i++) {
        g_lib = load_one(names[i]);
        if (g_lib)
            break;
    }
    if (!g_lib) {
        snprintf(g_err, sizeof g_err, "SQLite library not found");
        return;
    }
    SYM(open_v2, "sqlite3_open_v2");
    SYM(close_v2, "sqlite3_close_v2");
    SYM(prepare_v2, "sqlite3_prepare_v2");
    SYM(step, "sqlite3_step");
    SYM(finalize, "sqlite3_finalize");
    SYM(reset, "sqlite3_reset");
    SYM(clear_bindings, "sqlite3_clear_bindings");
    SYM(bind_parameter_count, "sqlite3_bind_parameter_count");
    SYM(bind_parameter_name, "sqlite3_bind_parameter_name");
    SYM(bind_null, "sqlite3_bind_null");
    SYM(bind_int64, "sqlite3_bind_int64");
    SYM(bind_double, "sqlite3_bind_double");
    SYM(bind_text, "sqlite3_bind_text");
    SYM(bind_blob, "sqlite3_bind_blob");
    SYM(column_count, "sqlite3_column_count");
    SYM(column_name, "sqlite3_column_name");
    SYM(column_type, "sqlite3_column_type");
    SYM(column_int64, "sqlite3_column_int64");
    SYM(column_double, "sqlite3_column_double");
    SYM(column_text, "sqlite3_column_text");
    SYM(column_blob, "sqlite3_column_blob");
    SYM(column_bytes, "sqlite3_column_bytes");
    SYM(errcode, "sqlite3_errcode");
    SYM(extended_errcode, "sqlite3_extended_errcode");
    SYM(errmsg, "sqlite3_errmsg");
    SYM(errstr, "sqlite3_errstr");
    SYM(changes, "sqlite3_changes");
    SYM(last_insert_rowid, "sqlite3_last_insert_rowid");
    SYM(get_autocommit, "sqlite3_get_autocommit");
    SYM(total_changes, "sqlite3_total_changes");
    SYM(busy_timeout, "sqlite3_busy_timeout");
    SYM(stmt_readonly, "sqlite3_stmt_readonly");
    SYM(libversion, "sqlite3_libversion");
    SYM(column_decltype, "sqlite3_column_decltype");
    SYM(create_function_v2, "sqlite3_create_function_v2");
    SYM(user_data, "sqlite3_user_data");
    SYM(value_type, "sqlite3_value_type");
    SYM(value_int64, "sqlite3_value_int64");
    SYM(value_double, "sqlite3_value_double");
    SYM(value_text, "sqlite3_value_text");
    SYM(value_blob, "sqlite3_value_blob");
    SYM(value_bytes, "sqlite3_value_bytes");
    SYM(result_null, "sqlite3_result_null");
    SYM(result_int64, "sqlite3_result_int64");
    SYM(result_double, "sqlite3_result_double");
    SYM(result_text, "sqlite3_result_text");
    SYM(result_blob, "sqlite3_result_blob");
    SYM(result_error, "sqlite3_result_error");
    if (missing && !missing[0])
        missing = NULL;
    if (missing) {
        snprintf(g_err, sizeof g_err, "SQLite symbol missing: %s", missing);
        return;
    }
    g_ok = 1;
}

// ---------------------------------------------------------------- 错误映射（设计 §7）

static const char *exc_class_for(int primary) {
    switch (primary) {
    case SQLITE_INTERNAL:
    case SQLITE_NOTFOUND:
        return "InternalError";
    case SQLITE_NOMEM:
        return "MemoryError";
    case SQLITE_CORRUPT:
        return "DatabaseError";
    case SQLITE_TOOBIG:
        return "DataError";
    case SQLITE_CONSTRAINT:
    case SQLITE_MISMATCH:
        return "IntegrityError";
    case SQLITE_MISUSE:
    case SQLITE_RANGE:
        return "InterfaceError";
    default:
        return "OperationalError";
    }
}

// 抛错助手（v9 非抛出）：只登记 pending 并返回，调用点必须立即 return。
static void raise_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *msg) {
    api->raise_exception(vm, "builtins", cls, msg);
}

static void raise_cls(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *msg) {
    // 异常类定义在 db.dbapi（顶层 sqlite3/dbapi 只是转发 shim）。驱动一定先导入
    // db.dbapi，因此这里按公共层模块名抛错；裸 import _sqlite3 时查找失败回落
    // RuntimeError（内部件，业务代码应 import sqlite3）。
    api->raise_exception(vm, "db.dbapi", cls, msg);
}

static void raise_fmt(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    api->raise_exception(vm, "db.dbapi", cls, buf);
}

static void raise_prog(const pyl_ApiV1 *api, pyl_vm *vm, const char *msg) {
    raise_cls(api, vm, "ProgrammingError", msg);
}

// 主码 / 常用扩展码 → sqlite_errorname（与 CPython 同名）
static const char *errorname_of(int ext) {
    static const char *prim[] = {
        "SQLITE_OK",       "SQLITE_ERROR",      "SQLITE_INTERNAL", "SQLITE_PERM",      "SQLITE_ABORT", "SQLITE_BUSY",
        "SQLITE_LOCKED",   "SQLITE_NOMEM",      "SQLITE_READONLY", "SQLITE_INTERRUPT", "SQLITE_IOERR", "SQLITE_CORRUPT",
        "SQLITE_NOTFOUND", "SQLITE_FULL",       "SQLITE_CANTOPEN", "SQLITE_PROTOCOL",  "SQLITE_EMPTY", "SQLITE_SCHEMA",
        "SQLITE_TOOBIG",   "SQLITE_CONSTRAINT", "SQLITE_MISMATCH", "SQLITE_MISUSE",    "SQLITE_NOLFS", "SQLITE_AUTH",
        "SQLITE_FORMAT",   "SQLITE_RANGE",      "SQLITE_NOTADB"};
    static const struct {
        int code;
        const char *name;
    } sub[] = {
        {275, "SQLITE_CONSTRAINT_CHECK"},      {531, "SQLITE_CONSTRAINT_COMMITHOOK"},
        {787, "SQLITE_CONSTRAINT_FOREIGNKEY"}, {1043, "SQLITE_CONSTRAINT_FUNCTION"},
        {1299, "SQLITE_CONSTRAINT_NOTNULL"},   {1555, "SQLITE_CONSTRAINT_PRIMARYKEY"},
        {1811, "SQLITE_CONSTRAINT_TRIGGER"},   {2067, "SQLITE_CONSTRAINT_UNIQUE"},
        {2323, "SQLITE_CONSTRAINT_VTAB"},      {2579, "SQLITE_CONSTRAINT_ROWID"},
        {2835, "SQLITE_CONSTRAINT_PINNED"},    {3091, "SQLITE_CONSTRAINT_DATATYPE"},
    };
    size_t i;
    for (i = 0; i < sizeof sub / sizeof sub[0]; i++)
        if (sub[i].code == ext)
            return sub[i].name;
    if (ext >= 0 && ext < (int)(sizeof prim / sizeof prim[0]))
        return prim[ext];
    return "SQLITE_UNKNOWN_ERROR";
}

// ---------------------------------------------------------------- 对象

// sqlite3 连接句柄属主（RAII）：close() 即 close_v2（deferred 关闭：未 finalize 的语句仍
// 有效，最后一条 finalize 后真正释放）并置空——close_v2 后连接句柄不可再用（防
// total_changes/lastrowid 等 UAF）。析构时未关闭则补关；重复 close 为空操作。
class SqliteDb {
public:
    SqliteDb() = default;
    ~SqliteDb() { close(); }
    SqliteDb(const SqliteDb &) = delete;
    SqliteDb &operator=(const SqliteDb &) = delete;
    // 接管 open_v2 的产物（之前若持有句柄先关闭）。
    void adopt(sqlite3 *h) noexcept {
        close();
        h_ = h;
    }
    void close() noexcept {
        if (h_) {
            if (g.close_v2)
                g.close_v2(h_);
            h_ = nullptr;
        }
    }
    sqlite3 *get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }
    // 交出句柄（不再负责关闭）：移交给另一个属主时使用。
    sqlite3 *release() noexcept {
        sqlite3 *h = h_;
        h_ = nullptr;
        return h;
    }

private:
    sqlite3 *h_ = nullptr;
};

struct Conn;
static void conn_stmt_cache_clear(Conn &c);

// 连接状态：由 Connection 插件对象（ConnObj）与各游标以 shared_ptr 共享所有权；最后一个
// 引用归零时 ~Conn 补关连接（xDestroy 在 free 钩子阶段释放 UDF 持久句柄所有权）。
struct Conn {
    SqliteDb db;    // 连接句柄属主
    int closed = 0;
    int last_ext = 0;
    int active = 0; // 进行中的原生操作数：期间不得 close/create_function 破坏连接
    // 预编译语句缓存（2026-12-25 性能轮）：同 SQL 复用 sqlite3_stmt，上限 128 条
    std::unordered_map<std::string, std::vector<sqlite3_stmt *>> stmt_cache;
    size_t stmt_cache_n = 0;
    // 最近一次归还的语句（单槽热缓存）：连续同 SQL 执行免 std::string 分配/map 查找
    std::string last_sql;
    sqlite3_stmt *last_stmt = nullptr;
    ~Conn() { conn_stmt_cache_clear(*this); }
};

// Connection 插件对象（hooks 的 self）：对 Conn 的一个共享引用。
struct ConnObj {
    std::shared_ptr<Conn> conn;
};

// sqlite3 语句属主（RAII）：reset()/析构即 finalize。
class SqlStmt {
public:
    SqlStmt() = default;
    ~SqlStmt() { reset(); }
    SqlStmt(const SqlStmt &) = delete;
    SqlStmt &operator=(const SqlStmt &) = delete;
    // 换持：先 finalize 旧语句再接管 st（st 为空 = 只收掉）。
    void reset(sqlite3_stmt *st = nullptr) noexcept {
        if (h_)
            g.finalize(h_);
        h_ = st;
    }
    sqlite3_stmt *get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }
    // 交出语句（不再负责 finalize）：安装到游标的 SqlStmt 时使用。
    sqlite3_stmt *release() noexcept {
        sqlite3_stmt *st = h_;
        h_ = nullptr;
        return st;
    }

private:
    sqlite3_stmt *h_ = nullptr;
};

struct Cur {
    std::shared_ptr<Conn> conn; // 共享连接：声明在 st 之前 → 析构时先 finalize 语句、再释放连接引用
    SqlStmt st;                 // 当前语句属主
    std::string cur_sql;        // 当前语句 SQL（归还缓存时的 key）
    int closed = 0;
    int done = 0;
    int row_ready = 0; // 语句已 step 到 SQLITE_ROW，当前列数据是尚未构造的下一行
    int is_dml = 0;
    int ncols = 0;
    int busy = 0;    // 本游标原生操作重入计数（execute/fetch/reset/close 互斥）
    uint64_t st_gen = 0; // st 每次安装/收掉递增：跨脚本回调识别 ABA/替换
};

static void conn_stmt_cache_clear(Conn &c) {
    if (c.last_stmt) {
        if (g.finalize)
            g.finalize(c.last_stmt);
        c.last_stmt = nullptr;
    }
    c.last_sql.clear();
    for (auto &kv : c.stmt_cache)
        for (sqlite3_stmt *st : kv.second)
            g.finalize(st);
    c.stmt_cache.clear();
    c.stmt_cache_n = 0;
}

static sqlite3_stmt *conn_stmt_cache_take(Conn &c, const std::string &sql) {
    auto it = c.stmt_cache.find(sql);
    if (it == c.stmt_cache.end() || it->second.empty())
        return nullptr;
    sqlite3_stmt *st = it->second.back();
    it->second.pop_back();
    if (it->second.empty())
        c.stmt_cache.erase(it);
    if (c.stmt_cache_n)
        c.stmt_cache_n--;
    return st;
}

// 操作级忙守卫：只保护“会执行脚本或推进原生状态”的窗口；不是线程锁。
// 同一游标重入直接拒绝，另一游标/连接上的正常操作仍可继续（连接 close 由 active 拦截）。
struct CurBusyGuard {
    Cur &cu;
    explicit CurBusyGuard(Cur &c) : cu(c) { cu.busy++; }
    ~CurBusyGuard() {
        if (cu.busy)
            cu.busy--;
    }
    CurBusyGuard(const CurBusyGuard &) = delete;
    CurBusyGuard &operator=(const CurBusyGuard &) = delete;
};
struct ConnActiveGuard {
    Conn &c;
    explicit ConnActiveGuard(Conn &conn) : c(conn) { c.active++; }
    ~ConnActiveGuard() {
        if (c.active)
            c.active--;
    }
    ConnActiveGuard(const ConnActiveGuard &) = delete;
    ConnActiveGuard &operator=(const ConnActiveGuard &) = delete;
};

static void cur_set_stmt(Cur &cu, sqlite3_stmt *st) {
    cu.st.reset(st);
    cu.row_ready = 0;
    cu.st_gen++;
}
static void cur_finalize_stmt(Cur &cu) {
    sqlite3_stmt *st = cu.st.release();
    if (st) {
        if (cu.conn && !cu.conn->closed && !cu.cur_sql.empty()) {
            if (g.reset)
                g.reset(st);
            if (g.clear_bindings)
                g.clear_bindings(st);
            Conn *cn = cu.conn.get();
            if (cn->last_stmt) { // 换出旧热缓存语句到通用 map
                if (cn->stmt_cache_n < 128) {
                    try {
                        cn->stmt_cache[cn->last_sql].push_back(cn->last_stmt);
                        cn->stmt_cache_n++;
                        cn->last_stmt = nullptr;
                        cn->last_sql.clear();
                    } catch (const std::bad_alloc &) {
                        if (g.finalize)
                            g.finalize(cn->last_stmt);
                        cn->last_stmt = nullptr;
                        cn->last_sql.clear();
                    }
                } else {
                    if (g.finalize)
                        g.finalize(cn->last_stmt);
                    cn->last_stmt = nullptr;
                    cn->last_sql.clear();
                }
            }
            if (!cn->last_stmt) {
                cn->last_stmt = st;
                cn->last_sql.swap(cu.cur_sql);
                st = nullptr;
            }
        }
        if (st && g.finalize)
            g.finalize(st);
    }
    cu.cur_sql.clear();
    cu.row_ready = 0;
    cu.st_gen++;
}
// 回调/safepoint 后状态校验：closed、连接、语句身份与代际都必须未变。
// st0 是入口保存的语句句柄（C 库句柄，只作身份比较、不解引用：重入 finalize 后可能悬垂，
// 所以必须连同 st_gen 一起比对）。
static int cur_state_same(const Cur &cu, sqlite3_stmt *st0, uint64_t gen0) {
    return !cu.closed && cu.conn && !cu.conn->closed && cu.st.get() == st0 && cu.st_gen == gen0;
}

static void conn_do_close(Conn &c) {
    c.closed = 1;
    conn_stmt_cache_clear(c); // 先释放缓存语句，close_v2 才能真正关闭
    c.db.close();
}

// c 可空：未附着连接（或连接已关）时仅按返回码报错。
static void raise_sqlite(const pyl_ApiV1 *api, pyl_vm *vm, Conn *c, int rc) {
    const char *msg = NULL;
    int primary = rc & 0xff;
    int ext = rc;
    if (c && c->db) {
        ext = g.extended_errcode ? g.extended_errcode(c->db.get()) : g.errcode(c->db.get());
        if (ext)
            primary = ext & 0xff;
        c->last_ext = ext;
        msg = g.errmsg(c->db.get());
    }
    if (!msg)
        msg = g.errstr ? g.errstr(rc) : NULL;
    if (!msg)
        msg = "unknown SQLite error";
    {
        // CPython 同：异常实例带 sqlite_errorcode（扩展码）/ sqlite_errorname。
        // MemoryError 是内建类（db.dbapi 不导出），其余走 db.dbapi（异常类定义处）。
        const char *cls = exc_class_for(primary);
        const char *mod = strcmp(cls, "MemoryError") == 0 ? "builtins" : "db.dbapi";
        int err = 0;
        pyl_value exc = api->new_exception(vm, mod, cls, msg, &err);
        if (!err) {
            const char *name = errorname_of(ext);
            // setattr 走通用属性写（异常实例）；exc 是句柄（本身即根）
            int e2 = 0;
            api->setattr(vm, exc, "sqlite_errorcode", api->new_int(vm, ext), &e2);
            api->setattr(vm, exc, "sqlite_errorname", api->new_str(vm, name, strlen(name)), &e2);
            api->raise_value(vm, exc);
            return;
        }
        api->raise_exception(vm, mod, cls, msg);
    }
}

// ---------------------------------------------------------------- 参数与值

static int cur_check_open(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu) {
    if (cu.closed) {
        raise_prog(api, vm, "Cannot operate on a closed cursor.");
        return 0;
    }
    if (!cu.conn || cu.conn->closed) {
        raise_prog(api, vm, "Cannot operate on a closed database.");
        return 0;
    }
    return 1;
}
// 只对会推进/替换/收掉语句的操作拒绝重入；description/rowcount 等纯读不走这里。
static int cur_check_idle(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu, const char *who) {
    if (cu.busy) {
        raise_fmt(api, vm, "ProgrammingError", "Recursive use of cursors not allowed (%s).", who);
        return 0;
    }
    return 1;
}
static int conn_check_idle(const pyl_ApiV1 *api, pyl_vm *vm, Conn &c, const char *who) {
    if (c.active) {
        raise_fmt(api, vm, "ProgrammingError", "Cannot %s while the connection is in use.", who);
        return 0;
    }
    return 1;
}

// 值的类型名（CPython 3.15.2 绑定错误文案同文："type 'list' is not supported"）。
// 引擎不向插件暴露内建值的 __class__，按 typeof 标签映射；脚本实例/插件对象
// 退化为 "object"（已知偏差，docs/已知问题.md）。
static const char *value_type_name(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    switch (api->type(vm, v)) {
    case PYL_T_NONE:
        return "NoneType";
    case PYL_T_BOOL:
        return "bool";
    case PYL_T_INT:
        return "int";
    case PYL_T_FLOAT:
        return "float";
    case PYL_T_STR:
        return "str";
    case PYL_T_BYTES:
        return "bytes";
    case PYL_T_LIST:
        return "list";
    case PYL_T_DICT:
        return "dict";
    case PYL_T_TUPLE:
        return "tuple";
    case PYL_T_SET:
        return "set";
    case PYL_T_RANGE:
        return "range";
    case PYL_T_FUNCTION:
        return "function";
    case PYL_T_MODULE:
        return "module";
    case PYL_T_TYPE:
        return "type";
    default:
        return "object";
    }
}

// 绑定失败收口：raise_* 会抛异常，语句必须先收掉——否则 cu.st.get() 带着部分绑定
// 留在游标上，后续 fetch 会以 NULL 参数真正执行（CPython 绑定失败不留可执行语句）。
static void bind_abort(Cur &cu) {
    if (cu.st)
        cur_finalize_stmt(cu);
    cu.done = 1;
}

// 绑定值：None/bool/int/float/str/bytes（脚本已把 bytearray/memoryview 归一到 bytes）。
// 0 = 成功，-1 = 已登记 pending（调用方必须立即 return）。
static int bind_value(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu, int idx, pyl_value v) {
    int t = api->type(vm, v);
    int rc = SQL_OK;
    switch (t) {
    case PYL_T_NONE:
        rc = g.bind_null(cu.st.get(), idx);
        break;
    case PYL_T_BOOL: {
        int ok = 0;
        int64_t x = api->as_int(vm, v, &ok);
        rc = g.bind_int64(cu.st.get(), idx, ok && x != 0 ? 1 : 0);
        break;
    }
    case PYL_T_INT: {
        int ok = 0;
        int64_t x = api->as_int(vm, v, &ok);
        if (!ok) {
            bind_abort(cu);
            raise_builtin(api, vm, "OverflowError", "Python int too large to convert to SQLite INTEGER");
            return -1;
        }
        rc = g.bind_int64(cu.st.get(), idx, (long long)x);
        break;
    }
    case PYL_T_FLOAT: {
        int ok = 0;
        double d = api->as_float(vm, v, &ok);
        if (!ok) {
            bind_abort(cu);
            raise_cls(api, vm, "DataError", "could not convert parameter to float");
            return -1;
        }
        rc = g.bind_double(cu.st.get(), idx, d);
        break;
    }
    case PYL_T_STR: {
        size_t n = 0;
        const char *s = api->str_data(vm, v, &n);
        if (n > (size_t)INT_MAX) {
            bind_abort(cu);
            raise_cls(api, vm, "DataError", "string larger than 2GB");
            return -1;
        }
        rc = g.bind_text(cu.st.get(), idx, s ? s : "", (int)n, SQL_TRANSIENT);
        break;
    }
    case PYL_T_BYTES: {
        size_t n = 0;
        const void *p = api->bytes_data(vm, v, &n);
        if (n > (size_t)INT_MAX) {
            bind_abort(cu);
            raise_cls(api, vm, "DataError", "blob larger than 2GB");
            return -1;
        }
        // 空 bytes/bytearray 的 data 指针可为 NULL：SQLite 把 NULL 缓冲当 SQL NULL，
        // 必须给非空指针才绑成零长度 BLOB（CPython 同语义）。
        rc = g.bind_blob(cu.st.get(), idx, p ? p : "", (int)n, SQL_TRANSIENT);
        break;
    }
    default:
        bind_abort(cu);
        raise_fmt(api, vm, "ProgrammingError", "Error binding parameter %d: type '%s' is not supported", idx,
                  value_type_name(api, vm, v));
        return -1;
    }
    if (rc != SQL_OK) {
        bind_abort(cu);
        raise_sqlite(api, vm, cu.conn.get(), rc);
        return -1;
    }
    return 0;
}

// dict 参数：按绑定参数名查找（仅去 : @ $ 前缀；?NNN 保留 ? 前缀，CPython 同）
static int bind_named(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu, pyl_value params, int nbind) {
    int i;
    sqlite3_stmt *st0 = cu.st.get(); // 全程目标语句：gc_poll/getitem 重入不得换语句
    uint64_t gen0 = cu.st_gen;
    for (i = 1; i <= nbind; i++) {
        const char *pname;
        const char *key;
        size_t klen;
        uint32_t tmark = api->temp_mark(vm); // 本参的临时句柄（kv/val）绑定后即释放
        char stackbuf[256];
        // 超长参数名走堆（MallocPtr 持有：本轮迭代的每个出口都释放，不再逐条手写 free）。
        // pnamebuf 指向 stmt 内存的副本：重入 finalize 后 pname 悬垂，错误文案与绑定键都用副本。
        MallocPtr<char> heapbuf;
        char *pnamebuf = stackbuf; // 指向副本（栈缓冲或本轮堆缓冲）：错误文案用完整参数名
        pyl_value kv, val;
        int err = 0;
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return -1;
        }
        pname = g.bind_parameter_name(cu.st.get(), i);
        if (!pname) {
            bind_abort(cu);
            raise_fmt(api, vm, "ProgrammingError",
                      "Binding %d has no name, but you supplied a dictionary (which has only names).", i);
            return -1;
        }
        {
            size_t plen = strlen(pname);
            if (plen >= sizeof stackbuf) {
                heapbuf.reset(static_cast<char *>(malloc(plen + 1)));
                if (!heapbuf) {
                    bind_abort(cu);
                    raise_builtin(api, vm, "MemoryError", "out of memory");
                    return -1;
                }
                pnamebuf = heapbuf.get();
            }
            memcpy(pnamebuf, pname, plen);
            pnamebuf[plen] = 0;
            key = pnamebuf;
        }
        if (*key == ':' || *key == '@' || *key == '$')
            key++;
        klen = strlen(key);
        if ((i & 1023) == 0) {
            api->gc_poll(vm); // params 在实参区有根；kv 是句柄（本身即根）
            if (!cur_state_same(cu, st0, gen0)) {
                raise_prog(api, vm, "Cannot operate on a closed cursor.");
                return -1;
            }
        }
        if (api->type(vm, params) == PYL_T_DICT) {
            int found = 0;
            val = api->dict_get_cstr(vm, params, key, &found, &err);
            if (!err && !found)
                err = 1;
        } else {
            kv = api->new_str(vm, key, klen);
            if (api->pending(vm)) {
                bind_abort(cu);
                return -1;
            }
            val = api->getitem(vm, params, kv, &err);
        }
        if (err) {
            // 先格式化进栈副本再收语句（finalize 后 pname 失效）
            char m2[512];
            snprintf(m2, sizeof m2, "You did not supply a value for binding parameter %s.", pnamebuf);
            bind_abort(cu);
            raise_cls(api, vm, "ProgrammingError", m2);
            return -1;
        }
        if (!cur_state_same(cu, st0, gen0)) {
            // 重入 getitem 期间 close()/execute() 已收掉或换掉语句：不能再向旧句柄绑定
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return -1;
        }
        if (bind_value(api, vm, cu, i, val) < 0)
            return -1;
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return -1;
        }
        api->temp_release(vm, tmark);
    }
    return 0;
}

static int bind_positional(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu, pyl_value params, int nbind) {
    int err = 0;
    sqlite3_stmt *st0 = cu.st.get();
    uint64_t gen0 = cu.st_gen;
    int64_t n = api->len(vm, params, &err);
    int i;
    if (err) {
        bind_abort(cu);
        raise_prog(api, vm, "parameters are of unsupported type");
        return -1;
    }
    if (!cur_state_same(cu, st0, gen0)) {
        raise_prog(api, vm, "Cannot operate on a closed cursor.");
        return -1;
    }
    if (n != nbind) {
        bind_abort(cu);
        raise_fmt(api, vm, "ProgrammingError",
                  "Incorrect number of bindings supplied. The current statement uses %d, "
                  "and there are %lld supplied.",
                  nbind, (long long)n);
        return -1;
    }
    bool is_seq = (api->type(vm, params) == PYL_T_LIST || api->type(vm, params) == PYL_T_TUPLE);
    for (i = 0; i < nbind; i++) {
        uint32_t tmark = api->temp_mark(vm); // 本参的 key/v 句柄绑定后释放
        pyl_value v;
        if ((i & 1023) == 0) {
            api->gc_poll(vm); // getitem 造保护 thunk；params 在实参区有根
            if (!cur_state_same(cu, st0, gen0)) {
                raise_prog(api, vm, "Cannot operate on a closed cursor.");
                return -1;
            }
        }
        if (is_seq) {
            v = api->seq_get(vm, params, i, &err);
        } else {
            pyl_value key = api->new_int(vm, i);
            v = api->getitem(vm, params, key, &err);
        }
        if (err) {
            bind_abort(cu);
            raise_prog(api, vm, "parameters are of unsupported type");
            return -1;
        }
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return -1;
        }
        if (bind_value(api, vm, cu, i + 1, v) < 0)
            return -1;
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return -1;
        }
        api->temp_release(vm, tmark);
    }
    return 0;
}

// 参数形状分发：dict → 命名；list/tuple → 位置；None/未给 → 仅当语句无参数时合法
static int bind_all(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu, pyl_value params) {
    int nbind = g.bind_parameter_count(cu.st.get());
    int t = params == PYL_UNDEF ? PYL_T_NONE : api->type(vm, params);
    if (t == PYL_T_NONE) {
        if (nbind > 0) {
            bind_abort(cu);
            raise_prog(api, vm, "parameters are of unsupported type");
            return -1;
        }
        return 0;
    }
    if (t == PYL_T_DICT) {
        return bind_named(api, vm, cu, params, nbind);
    }
    if (t == PYL_T_LIST || t == PYL_T_TUPLE) {
        return bind_positional(api, vm, cu, params, nbind);
    }
    bind_abort(cu);
    raise_prog(api, vm, "parameters are of unsupported type");
    return -1;
}

// ---------------------------------------------------------------- SQL 文本工具

// 按显式长度扫描（SQL 文本可含嵌入 NUL；str_data 不保证 NUL 结尾；M20）
static const char *sql_find2(const char *s, size_t n, const char *pat) {
    if (n < 2)
        return NULL;
    for (size_t i = 0; i + 2 <= n; i++)
        if (s[i] == pat[0] && s[i + 1] == pat[1])
            return s + i;
    return NULL;
}
static int tail_has_sql(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            i++;
            continue;
        }
        if (c == '-' && i + 1 < n && s[i + 1] == '-') {
            const char *nl = (const char *)memchr(s + i + 2, '\n', n - (i + 2));
            if (!nl)
                return 0;
            i = (size_t)(nl - s) + 1;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            const char *end = sql_find2(s + i + 2, n - (i + 2), "*/");
            if (!end)
                return 0;
            i = (size_t)(end - s) + 2;
            continue;
        }
        return 1;
    }
    return 0;
}

static int is_alpha_(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

static int is_alnum_(unsigned char c) { return is_alpha_(c) || (c >= '0' && c <= '9'); }

static int kw_at_n(const char *s, size_t n, const char *kw) {
    size_t i;
    for (i = 0; kw[i]; i++) {
        if (i >= n)
            return 0;
        unsigned char a = (unsigned char)s[i];
        unsigned char b = (unsigned char)kw[i];
        if (a >= 'A' && a <= 'Z')
            a = (unsigned char)(a + 32);
        if (a != b)
            return 0;
    }
    return i >= n || !is_alnum_((unsigned char)s[i]);
}

// 设计 §5.4：按 CPython 3.15.2 同款判定（Modules/_sqlite/statement.c 的 lstrip_sql +
// 首关键字 INSERT/UPDATE/DELETE/REPLACE）。注意基线不用 stmt_readonly：WITH…INSERT
// 在 CPython 里也是 rowcount=-1 且不开隐式事务（3.15.2 实测）。
static int sql_is_dml(const char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            i++;
            continue;
        }
        if (c == '-' && i + 1 < n && s[i + 1] == '-') {
            const char *nl = (const char *)memchr(s + i + 2, '\n', n - (i + 2));
            if (!nl)
                return 0;
            i = (size_t)(nl - s) + 1;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            const char *end = sql_find2(s + i + 2, n - (i + 2), "*/");
            if (!end)
                return 0;
            i = (size_t)(end - s) + 2;
            continue;
        }
        if (c == '(')
            return 0; // 极少数以括号开头的语句：不判 DML
        break;
    }
    if (i >= n)
        return 0;
    return kw_at_n(s + i, n - i, "insert") || kw_at_n(s + i, n - i, "update") || kw_at_n(s + i, n - i, "delete") ||
           kw_at_n(s + i, n - i, "replace");
}

// 执行一条（或多条）完整 SQL：BEGIN/COMMIT/ROLLBACK/DDL/executescript 用
static int exec_sql(sqlite3 *db, const char *sql, int nbytes) {
    const char *cur = sql;
    int remain = nbytes;
    int rc = SQL_OK;
    while (remain > 0) {
        SqlStmt st; // 本条语句属主：所有出口 finalize
        sqlite3_stmt *stp = NULL;
        const char *tail = NULL;
        rc = g.prepare_v2(db, cur, remain, &stp, &tail);
        st.reset(stp);
        if (rc != SQL_OK)
            return rc; // 失败的 prepare 可能留下半成品语句：st 析构时 finalize
        if (st) {
            // 多行语句须消费到 DONE，不能只 step 一次（M20）
            do {
                rc = g.step(st.get());
            } while (rc == SQL_ROW);
            if (rc == SQL_DONE)
                rc = SQL_OK;
            st.reset();
            if (rc != SQL_OK)
                return rc;
        }
        if (!tail)
            break;
        if (tail <= cur)
            break; // 未前进（嵌入 NUL 等：prepare 只消费到 NUL）：不得原地打转
        remain -= (int)(tail - cur);
        cur = tail;
        if (!remain)
            break;
    }
    return rc;
}

// ---------------------------------------------------------------- 行值

static pyl_value make_row(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu) {
    int n = cu.ncols;
    int i;
    pyl_value row = api->new_list_n(vm, (size_t)n);
    // 精确根：new_str/new_bytes 只分配、list_push 只扩容，均不产 safepoint；
    // 列值一建出即入 row，row 无需逐列挂根。
    for (i = 0; i < n; i++) {
        pyl_value v;
        switch (g.column_type(cu.st.get(), i)) {
        case 1: // SQLITE_INTEGER
            v = api->new_int(vm, (int64_t)g.column_int64(cu.st.get(), i));
            break;
        case 2: // SQLITE_FLOAT
            v = api->new_float(g.column_double(cu.st.get(), i));
            break;
        case 3: { // SQLITE_TEXT：先 text() 再 bytes()（转换后再取字节长）
            const unsigned char *p = g.column_text(cu.st.get(), i);
            int nb = g.column_bytes(cu.st.get(), i);
            if (!p && nb > 0) {
                raise_builtin(api, vm, "MemoryError", "out of memory");
                return PYL_UNDEF;
            }
            v = api->new_str(vm, (const char *)(p ? p : (const unsigned char *)""), (size_t)nb);
            break;
        }
        case 4: { // SQLITE_BLOB：先 blob() 再 bytes()；空 blob 的 p 可能为 NULL 但 nb==0
            const void *p = g.column_blob(cu.st.get(), i);
            int nb = g.column_bytes(cu.st.get(), i);
            if (!p && nb > 0) {
                raise_builtin(api, vm, "MemoryError", "out of memory");
                return PYL_UNDEF;
            }
            v = api->new_bytes(vm, p ? p : "", (size_t)nb);
            break;
        }
        default: // SQLITE_NULL
            v = PYL_NONE;
            break;
        }
        if (api->pending(vm) || v == PYL_UNDEF)
            return PYL_UNDEF;
        if (api->list_push(vm, row, v) != 0 || api->pending(vm))
            return PYL_UNDEF;
    }
    return row;
}

// 取一行：1 = 有行，0 = 耗尽，-1 = step 失败（*err_rc 为 SQLite 返回码）。
// 失败不在此抛错：由取行调用方统一 raise_sqlite
// （errmsg 在释放前后一致——中间不调 SQLite）。
static int step_into_row(const pyl_ApiV1 *api, pyl_vm *vm, Cur &cu, pyl_value *out, int *err_rc) {
    int rc;
    sqlite3_stmt *st0 = cu.st.get();
    uint64_t gen0 = cu.st_gen;
    if (cu.done || !st0) {
        *out = PYL_NONE;
        return 0;
    }
    if (!cu.row_ready) {
        rc = g.step(cu.st.get());
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return -2;
        }
        if (rc == SQL_ROW) {
            cu.row_ready = 1;
        } else if (rc == SQL_DONE) {
            cu.done = 1;
            if (g.reset) {
                int rrc = g.reset(cu.st.get());
                if (rrc != SQL_OK) {
                    *err_rc = rrc;
                    return -1;
                }
            }
            *out = PYL_NONE;
            return 0;
        } else {
            *err_rc = rc;
            return -1;
        }
    }
    // 当前语句停在未读行上：先构造行，再预推进到下一行（CPython 同）。末行取走后
    // 立即 step 到 DONE 并 reset，避免写语句（INSERT ... RETURNING / PRAGMA 等）
    // 停在 ROW 态导致后续 commit 报 "SQL statements in progress"。
    *out = make_row(api, vm, cu);
    if (api->pending(vm) || *out == PYL_UNDEF)
        return -2;
    rc = g.step(cu.st.get());
    if (!cur_state_same(cu, st0, gen0)) {
        raise_prog(api, vm, "Cannot operate on a closed cursor.");
        return -2;
    }
    if (rc == SQL_ROW) {
        cu.row_ready = 1;
    } else if (rc == SQL_DONE) {
        cu.row_ready = 0;
        cu.done = 1;
        if (g.reset) {
            int rrc = g.reset(cu.st.get());
            if (rrc != SQL_OK) {
                *err_rc = rrc;
                return -1;
            }
        }
    } else {
        cu.row_ready = 0;
        cu.done = 1;
        *err_rc = rc;
        return -1;
    }
    return 1;
}

// ---------------------------------------------------------------- 游标方法

static pyl_value cur_execute(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    pyl_value params, begin_mode, dml_only;
    const char *sql = NULL;
    size_t sqllen = 0;
    const char *tail = NULL;
    int64_t dml = 1;
    int rc;
    (void)ab;
    (void)kw;
    if (!cur_check_open(api, vm, cu))
        return PYL_UNDEF;
    if (!cur_check_idle(api, vm, cu, "execute"))
        return PYL_UNDEF;
    CurBusyGuard busy(cu);
    ConnActiveGuard active(*cu.conn);
    if (nargs < 1) {
        api->raise(vm, "_sqlite3: execute(sql, params, begin_mode, dml_only)");
        return PYL_UNDEF;
    }
    if (api->type(vm, api->arg(vm, 0)) != PYL_T_STR) {
        raise_prog(api, vm, "execute() argument 1 must be str");
        return PYL_UNDEF;
    }
    params = nargs >= 2 ? api->arg(vm, 1) : PYL_UNDEF;
    begin_mode = nargs >= 3 ? api->arg(vm, 2) : PYL_NONE;
    dml_only = nargs >= 4 ? api->arg(vm, 3) : PYL_NONE;
    if (dml_only != PYL_NONE) {
        int ok = 0;
        int64_t x = api->as_int(vm, dml_only, &ok);
        dml = ok ? x : 1;
    }
    sql = api->str_data(vm, api->arg(vm, 0), &sqllen); // 最后取：后续立即 prepare
    if (!sql) {
        raise_prog(api, vm, "execute() argument 1 must be str");
        return PYL_UNDEF;
    }
    if (sqllen > (size_t)INT_MAX) {
        raise_prog(api, vm, "SQL statement too large");
        return PYL_UNDEF;
    }

    // 旧语句 finalize（归还连接连接级缓存）；结果集不再可读（CPython 同）
    if (cu.st)
        cur_finalize_stmt(cu);
    cu.done = 0;
    cu.row_ready = 0;
    cu.is_dml = 0;
    cu.ncols = 0;

    SqlStmt st;
    sqlite3_stmt *stp = nullptr;
    bool took_last = false;
    Conn *cn = cu.conn.get();
    if (cn->last_stmt && cn->last_sql.size() == sqllen &&
        (sqllen == 0 || memcmp(cn->last_sql.data(), sql, sqllen) == 0)) {
        stp = cn->last_stmt;
        cn->last_stmt = nullptr;
        cn->last_sql.swap(cu.cur_sql); // 缓冲区乒乓复用，免分配
        took_last = true;
    }
    std::string sqlkey;
    if (!took_last) {
        try {
            sqlkey.assign(sql, sqllen);
        } catch (const std::bad_alloc &) {
            api->raise(vm, "_sqlite3: out of memory");
            return PYL_UNDEF;
        }
        stp = conn_stmt_cache_take(*cu.conn, sqlkey);
    }
    if (!stp) {
        rc = g.prepare_v2(cu.conn->db.get(), sql, (int)sqllen, &stp, &tail);
        st.reset(stp);
        if (rc != SQL_OK) {
            st.reset(); // 失败的 prepare 可能留下半成品语句：先收掉再报错
            raise_sqlite(api, vm, cu.conn.get(), rc);
            return PYL_UNDEF;
        }
        if (tail && tail < sql + sqllen && tail_has_sql(tail, (size_t)(sql + sqllen - tail))) {
            st.reset();
            raise_prog(api, vm, "You can only execute one statement at a time.");
            return PYL_UNDEF;
        }
    }
    if (!stp) { // 空 SQL / 纯注释：无操作（description None / rowcount -1）
        st.reset();
        pyl_value items[2];
        items[0] = api->new_int(vm, 0);
        items[1] = api->new_int(vm, 0);
        return api->new_tuple(vm, items, 2);
    }
    cur_set_stmt(cu, stp);
    st.release();
    if (!took_last) {
        try {
            cu.cur_sql = std::move(sqlkey);
        } catch (const std::bad_alloc &) {
            cur_finalize_stmt(cu);
            api->raise(vm, "_sqlite3: out of memory");
            return PYL_UNDEF;
        }
    }
    sqlite3_stmt *st0 = cu.st.get();
    uint64_t gen0 = cu.st_gen;
    cu.is_dml = sql_is_dml(sql, sqllen);
    cu.ncols = g.column_count(st0);

    if (bind_all(api, vm, cu, params) < 0)
        return PYL_UNDEF;
    if (!cur_state_same(cu, st0, gen0)) {
        raise_prog(api, vm, "Cannot operate on a closed cursor.");
        return PYL_UNDEF;
    }

    // 事务起点：脚本按 legacy/PEP249 语义决定是否传 BEGIN（§5.4）
    if (begin_mode != PYL_NONE && api->type(vm, begin_mode) == PYL_T_STR) {
        size_t blen = 0;
        const char *bsql = api->str_data(vm, begin_mode, &blen);
        if (blen > (size_t)INT_MAX) {
            if (cur_state_same(cu, st0, gen0))
                cur_finalize_stmt(cu);
            raise_prog(api, vm, "begin_mode too long");
            return PYL_UNDEF;
        }
        if (bsql && blen > 0 && g.get_autocommit(cu.conn->db.get()) && (!dml || cu.is_dml)) {
            rc = exec_sql(cu.conn->db.get(), bsql, (int)blen);
            if (rc != SQL_OK) {
                if (cur_state_same(cu, st0, gen0))
                    cur_finalize_stmt(cu); // 清掉已挂目标语句（M20）
                raise_sqlite(api, vm, cu.conn.get(), rc);
                return PYL_UNDEF;
            }
            if (!cur_state_same(cu, st0, gen0)) {
                raise_prog(api, vm, "Cannot operate on a closed cursor.");
                return PYL_UNDEF;
            }
        }
    }

    // 无结果列的语句（DDL/DML）：execute 即执行到 DONE（CPython 同）；有列则留待 fetch
    if (cu.ncols == 0) {
        rc = g.step(cu.st.get());
        cu.done = 1;
        if (rc != SQL_DONE && rc != SQL_ROW) {
            if (api->pending(vm))
                return PYL_UNDEF;
            raise_sqlite(api, vm, cu.conn.get(), rc);
            return PYL_UNDEF;
        }
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return PYL_UNDEF;
        }
    }

    {
        pyl_value items[2];
        items[0] = api->new_int(vm, cu.is_dml ? 1 : 0);
        items[1] = api->new_int(vm, cu.ncols);
        return api->new_tuple(vm, items, 2);
    }
}

static pyl_value cur_executemany(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    pyl_value begin_mode, seq;
    const char *sql = NULL;
    size_t sqllen = 0;
    const char *tail = NULL;
    int64_t total = 0;
    int64_t i, count;
    int err = 0, rc;
    (void)ab;
    (void)kw;
    if (!cur_check_open(api, vm, cu))
        return PYL_UNDEF;
    if (!cur_check_idle(api, vm, cu, "executemany"))
        return PYL_UNDEF;
    CurBusyGuard busy(cu);
    ConnActiveGuard active(*cu.conn);
    if (nargs < 2) {
        api->raise(vm, "_sqlite3: executemany(sql, seq, begin_mode)");
        return PYL_UNDEF;
    }
    if (api->type(vm, api->arg(vm, 0)) != PYL_T_STR) {
        raise_prog(api, vm, "executemany() argument 1 must be str");
        return PYL_UNDEF;
    }
    seq = api->arg(vm, 1);
    begin_mode = nargs >= 3 ? api->arg(vm, 2) : PYL_NONE;
    if (api->type(vm, seq) != PYL_T_LIST && api->type(vm, seq) != PYL_T_TUPLE) {
        raise_prog(api, vm, "executemany() argument 2 must be a sequence");
        return PYL_UNDEF;
    }
    count = api->len(vm, seq, &err);
    if (err) {
        raise_prog(api, vm, "executemany() argument 2 must be a sequence");
        return PYL_UNDEF;
    }

    sql = api->str_data(vm, api->arg(vm, 0), &sqllen);
    if (!sql) {
        raise_prog(api, vm, "executemany() argument 1 must be str");
        return PYL_UNDEF;
    }
    if (sqllen > (size_t)INT_MAX) {
        raise_prog(api, vm, "SQL statement too large");
        return PYL_UNDEF;
    }

    if (cu.st)
        cur_finalize_stmt(cu);
    cu.done = 0;
    cu.row_ready = 0;
    cu.is_dml = 0;
    cu.ncols = 0;

    // 新语句由 st 持有至安装到游标（cur_set_stmt）；此前的每个出口都 finalize。
    SqlStmt st;
    sqlite3_stmt *stp = NULL;
    rc = g.prepare_v2(cu.conn->db.get(), sql, (int)sqllen, &stp, &tail);
    st.reset(stp);
    if (rc != SQL_OK) {
        st.reset();
        raise_sqlite(api, vm, cu.conn.get(), rc);
        return PYL_UNDEF;
    }
    if (tail && tail < sql + sqllen && tail_has_sql(tail, (size_t)(sql + sqllen - tail))) {
        st.reset();
        raise_prog(api, vm, "You can only execute one statement at a time.");
        return PYL_UNDEF;
    }
    if (!st)
        return api->new_int(vm, 0);
    cur_set_stmt(cu, st.release());
    try {
        cu.cur_sql.assign(sql, sqllen);
    } catch (const std::bad_alloc &) {
        cur_finalize_stmt(cu);
        api->raise(vm, "_sqlite3: out of memory");
        return PYL_UNDEF;
    }
    cu.is_dml = sql_is_dml(sql, sqllen);
    cu.ncols = g.column_count(cu.st.get());
    if (!cu.is_dml || cu.ncols > 0) {
        cur_finalize_stmt(cu);
        cu.ncols = 0;
        raise_prog(api, vm, "executemany() can only execute DML statements.");
        return PYL_UNDEF;
    }

    // BEGIN 一次（§4.3：executemany 只允许 DML）
    if (begin_mode != PYL_NONE && api->type(vm, begin_mode) == PYL_T_STR) {
        size_t blen = 0;
        const char *bsql = api->str_data(vm, begin_mode, &blen);
        if (blen > (size_t)INT_MAX) {
            cur_finalize_stmt(cu);
            raise_prog(api, vm, "begin_mode too long");
            return PYL_UNDEF;
        }
        if (bsql && blen > 0 && g.get_autocommit(cu.conn->db.get())) {
            rc = exec_sql(cu.conn->db.get(), bsql, (int)blen);
            if (rc != SQL_OK) {
                cur_finalize_stmt(cu); // 清掉已挂目标语句（M20）
                raise_sqlite(api, vm, cu.conn.get(), rc);
                return PYL_UNDEF;
            }
        }
    }

    sqlite3_stmt *st0 = cu.st.get(); // 全程绑定的目标语句（重入 close/execute 后不得再碰）
    uint64_t gen0 = cu.st_gen;
    bool is_seq = (api->type(vm, seq) == PYL_T_LIST || api->type(vm, seq) == PYL_T_TUPLE);
    uint32_t mk = api->temp_mark(vm); // 每轮参数项的临时句柄在水位后，逐轮释放
    for (i = 0; i < count; i++) {
        pyl_value item;
        int rrc;
        if ((i & 1023) == 0)
            api->gc_poll(vm); // seq 在实参区有根；item 是 seq 的子值
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor.");
            return PYL_UNDEF;
        }
        if (is_seq) {
            item = api->seq_get(vm, seq, i, &err);
        } else {
            pyl_value key = api->new_int(vm, i);
            item = api->getitem(vm, seq, key, &err);
        }
        if (err) {
            raise_prog(api, vm, "executemany() argument 2 must be a sequence");
            return PYL_UNDEF;
        }
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor."); // getitem 重入已收语句
            return PYL_UNDEF;
        }
        rrc = g.reset(cu.st.get());
        if (rrc != SQL_OK && rrc != SQL_ROW && rrc != SQL_DONE) {
            raise_sqlite(api, vm, cu.conn.get(), rrc);
            return PYL_UNDEF;
        }
        g.clear_bindings(cu.st.get());
        if (bind_all(api, vm, cu, item) < 0)
            return PYL_UNDEF;
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor."); // 绑定期重入已收语句
            return PYL_UNDEF;
        }
        rc = g.step(cu.st.get());
        if (!cur_state_same(cu, st0, gen0)) {
            raise_prog(api, vm, "Cannot operate on a closed cursor."); // UDF 重入已收语句
            return PYL_UNDEF;
        }
        if (rc != SQL_DONE) {
            if (rc == SQL_ROW) {
                cur_finalize_stmt(cu);
                raise_prog(api, vm, "executemany() can only execute DML statements.");
                return PYL_UNDEF;
            } else {
                if (api->pending(vm))
                    return PYL_UNDEF;
                raise_sqlite(api, vm, cu.conn.get(), rc);
                return PYL_UNDEF;
            }
        }
        if (!cu.conn || !cu.conn->db) {
            raise_prog(api, vm, "Cannot operate on a closed database.");
            return PYL_UNDEF;
        }
        {
            int changed = g.changes(cu.conn->db.get());
            total += changed > 0 ? changed : 0;
        }
        api->temp_release(vm, mk); // key/item 已用完
    }
    cu.done = 1;
    if (!cur_state_same(cu, st0, gen0)) {
        raise_prog(api, vm, "Cannot operate on a closed cursor.");
        return PYL_UNDEF;
    }
    g.reset(cu.st.get());
    return api->new_int(vm, total);
}

static pyl_value cur_fetchone(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    pyl_value out = PYL_NONE;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!cur_check_open(api, vm, cu))
        return PYL_UNDEF;
    if (!cur_check_idle(api, vm, cu, "fetchone"))
        return PYL_UNDEF;
    CurBusyGuard busy(cu);
    ConnActiveGuard active(*cu.conn);
    if (!cu.st)
        return PYL_NONE;
    {
        int err_rc = 0;
        int r = step_into_row(api, vm, cu, &out, &err_rc);
        if (r < 0) {
            if (r == -2 || api->pending(vm))
                return PYL_UNDEF;
            raise_sqlite(api, vm, cu.conn.get(), err_rc);
            return PYL_UNDEF;
        }
    }
    return out;
}

static pyl_value cur_fetchmany(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    int64_t n = 1, i;
    pyl_value rows;
    int ok = 0;
    (void)ab;
    (void)kw;
    if (!cur_check_open(api, vm, cu))
        return PYL_UNDEF;
    if (!cur_check_idle(api, vm, cu, "fetchmany"))
        return PYL_UNDEF;
    CurBusyGuard busy(cu);
    ConnActiveGuard active(*cu.conn);
    if (nargs >= 1)
        n = api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok || n < 0)
        n = 1;
    rows = api->new_list_n(vm, cu.st ? (size_t)(n < 4096 ? n : 4096) : 0);
    if (cu.st) {
        // 批量取行：每行结束释放该行 new_* 产生的临时句柄（row 已入 rows，rows 句柄在
        // 水位之前），否则整个 fetchall 的 O(行×列) 句柄/根一直累积到返回。
        sqlite3_stmt *st0 = cu.st.get();
        uint64_t gen0 = cu.st_gen;
        uint32_t mk = api->temp_mark(vm);
        int64_t nrow = 0;
        for (i = 0; i < n; i++) {
            pyl_value row = PYL_NONE;
            int err_rc = 0;
            int r;
            if (!cur_state_same(cu, st0, gen0)) {
                raise_prog(api, vm, "Cannot operate on a closed cursor.");
                return PYL_UNDEF;
            }
            r = step_into_row(api, vm, cu, &row, &err_rc);
            if (r < 0) {
                if (r == -2 || api->pending(vm))
                    return PYL_UNDEF;
                raise_sqlite(api, vm, cu.conn.get(), err_rc);
                return PYL_UNDEF;
            }
            if (r == 0)
                break;
            if (api->list_push(vm, rows, row) != 0)
                return PYL_UNDEF;
            api->temp_release(vm, mk);
            if ((++nrow & 1023) == 0) {
                api->gc_poll(vm);
                if (!cur_state_same(cu, st0, gen0)) {
                    raise_prog(api, vm, "Cannot operate on a closed cursor.");
                    return PYL_UNDEF;
                }
            }
        }
    }
    return rows;
}

static pyl_value cur_fetchall(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    pyl_value rows;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!cur_check_open(api, vm, cu))
        return PYL_UNDEF;
    if (!cur_check_idle(api, vm, cu, "fetchall"))
        return PYL_UNDEF;
    CurBusyGuard busy(cu);
    ConnActiveGuard active(*cu.conn);
    rows = api->new_list(vm);
    if (cu.st) {
        sqlite3_stmt *st0 = cu.st.get();
        uint64_t gen0 = cu.st_gen;
        uint32_t mk = api->temp_mark(vm);
        int64_t nrow = 0;
        while (cu.st) {
            pyl_value row = PYL_NONE;
            int err_rc = 0;
            int r;
            if (!cur_state_same(cu, st0, gen0)) {
                raise_prog(api, vm, "Cannot operate on a closed cursor.");
                return PYL_UNDEF;
            }
            r = step_into_row(api, vm, cu, &row, &err_rc);
            if (r < 0) {
                if (r == -2 || api->pending(vm))
                    return PYL_UNDEF;
                raise_sqlite(api, vm, cu.conn.get(), err_rc);
                return PYL_UNDEF;
            }
            if (r == 0)
                break;
            if (api->list_push(vm, rows, row) != 0)
                return PYL_UNDEF;
            api->temp_release(vm, mk);
            if ((++nrow & 1023) == 0) {
                api->gc_poll(vm);
                if (!cur_state_same(cu, st0, gen0)) {
                    raise_prog(api, vm, "Cannot operate on a closed cursor.");
                    return PYL_UNDEF;
                }
            }
        }
    }
    return rows;
}

static pyl_value cur_description(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    pyl_value names;
    int i;
    (void)ab;
    (void)nargs;
    (void)kw;
    names = api->new_list_n(vm, cu.st ? (size_t)cu.ncols : 0);
    if (!cu.st)
        return names;
    for (i = 0; i < cu.ncols; i++) {
        const char *n = g.column_name(cu.st.get(), i);
        api->list_push(vm, names, api->new_str(vm, n ? n : "", n ? strlen(n) : 0));
    }
    return names;
}

static pyl_value cur_decltypes(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    pyl_value out = api->new_list_n(vm, cu.st ? (size_t)cu.ncols : 0);
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!cu.st)
        return out;
    for (int i = 0; i < cu.ncols; i++) {
        const char *d = g.column_decltype(cu.st.get(), i);
        api->list_push(vm, out, d ? api->new_str(vm, d, strlen(d)) : PYL_NONE);
    }
    return out;
}

static pyl_value cur_rowcount(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!cu.conn || !cu.conn->db || !cu.st.get() || !cu.is_dml)
        return api->new_int(vm, -1);
    return api->new_int(vm, g.changes(cu.conn->db.get()));
}

static pyl_value cur_lastrowid(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!cu.conn || !cu.conn->db)
        return api->new_int(vm, 0);
    return api->new_int(vm, (int64_t)g.last_insert_rowid(cu.conn->db.get()));
}

static pyl_value cur_errorcode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    (void)ab;
    (void)nargs;
    (void)kw;
    return api->new_int(vm, cu.conn ? cu.conn->last_ext : 0);
}

static pyl_value cur_reset(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!cur_check_open(api, vm, cu))
        return PYL_UNDEF;
    if (!cur_check_idle(api, vm, cu, "reset"))
        return PYL_UNDEF;
    CurBusyGuard busy(cu);
    ConnActiveGuard active(*cu.conn);
    if (cu.st) {
        g.reset(cu.st.get());
        g.clear_bindings(cu.st.get());
    }
    cu.done = 0;
    cu.row_ready = 0;
    return PYL_NONE;
}

static pyl_value cur_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Cur &cu = *static_cast<Cur *>(user);
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!cu.closed) {
        if (!cur_check_idle(api, vm, cu, "close"))
            return PYL_UNDEF;
        if (cu.st)
            cur_finalize_stmt(cu);
        cu.closed = 1;
    }
    return PYL_NONE;
}

static pyl_value cur_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (!strcmp(name, "execute"))
        return api->new_function(vm, cur_execute, self);
    if (!strcmp(name, "executemany"))
        return api->new_function(vm, cur_executemany, self);
    if (!strcmp(name, "fetchone"))
        return api->new_function(vm, cur_fetchone, self);
    if (!strcmp(name, "fetchmany"))
        return api->new_function(vm, cur_fetchmany, self);
    if (!strcmp(name, "fetchall"))
        return api->new_function(vm, cur_fetchall, self);
    if (!strcmp(name, "description"))
        return api->new_function(vm, cur_description, self);
    if (!strcmp(name, "decltypes"))
        return api->new_function(vm, cur_decltypes, self);
    if (!strcmp(name, "rowcount"))
        return api->new_function(vm, cur_rowcount, self);
    if (!strcmp(name, "lastrowid"))
        return api->new_function(vm, cur_lastrowid, self);
    if (!strcmp(name, "errorcode"))
        return api->new_function(vm, cur_errorcode, self);
    if (!strcmp(name, "reset"))
        return api->new_function(vm, cur_reset, self);
    if (!strcmp(name, "close"))
        return api->new_function(vm, cur_close, self);
    *err = 1;
    return PYL_NONE;
}

// GC 回收钩子：~Cur 先 finalize 当前语句、再释放对连接的共享引用（最后一个引用归零时由
// ~Conn 补关连接）；只释放 C 资源，不触 VM/api。
static void cur_free(void *self) { delete static_cast<Cur *>(self); }

static const pyl_obj_hooks CUR_HOOKS = {sizeof(pyl_obj_hooks), "sqlite3.Cursor", cur_getattr, NULL, cur_free};

// ---------------------------------------------------------------- 连接方法

static pyl_value conn_cursor(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    ConnObj &co = *static_cast<ConnObj *>(user);
    (void)ab;
    (void)nargs;
    (void)kw;
    if (co.conn->closed) {
        raise_prog(api, vm, "Cannot operate on a closed database.");
        return PYL_UNDEF;
    }
    // 游标对象 OOM 走非抛出路径（本模块错误协议：pending + 返回哨兵）。
    std::unique_ptr<Cur> cu(new (std::nothrow) Cur());
    if (!cu) {
        raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    cu->conn = co.conn; // 取得连接的共享引用：建盒失败时随 cu 析构自动归还
    pyl_value box;
    return pylua::new_object_protected(api, vm, &CUR_HOOKS, cu, &box) ? PYL_UNDEF : box;
}

static pyl_value conn_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (c.closed)
        return PYL_NONE;
    if (!conn_check_idle(api, vm, c, "close the connection"))
        return PYL_UNDEF;
    conn_do_close(c);
    return PYL_NONE;
}

static pyl_value conn_exec(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    const char *sql;
    size_t n = 0;
    int rc;
    (void)ab;
    (void)kw;
    if (c.closed) {
        raise_prog(api, vm, "Cannot operate on a closed database.");
        return PYL_UNDEF;
    }
    ConnActiveGuard active(c);
    if (nargs < 1 || api->type(vm, api->arg(vm, 0)) != PYL_T_STR) {
        api->raise(vm, "_sqlite3: exec(sql)");
        return PYL_UNDEF;
    }
    sql = api->str_data(vm, api->arg(vm, 0), &n);
    if (!sql) {
        api->raise(vm, "_sqlite3: exec(sql)");
        return PYL_UNDEF;
    }
    if (n > (size_t)INT_MAX) {
        raise_prog(api, vm, "SQL statement too large");
        return PYL_UNDEF;
    }
    rc = exec_sql(c.db.get(), sql, (int)n);
    if (!c.db || c.closed) {
        raise_prog(api, vm, "Cannot operate on a closed database.");
        return PYL_UNDEF;
    }
    if (rc != SQL_OK) {
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_sqlite(api, vm, &c, rc);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_autocommit(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!c.db || c.closed)
        return api->new_int(vm, 1);
    return api->new_int(vm, g.get_autocommit(c.db.get()) ? 1 : 0);
}

static pyl_value conn_total_changes(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!c.db)
        return api->new_int(vm, 0);
    return api->new_int(vm, (int64_t)g.total_changes(c.db.get()));
}

static pyl_value conn_last_rowid(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (!c.db)
        return api->new_int(vm, 0);
    return api->new_int(vm, (int64_t)g.last_insert_rowid(c.db.get()));
}

static pyl_value conn_errorcode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    (void)ab;
    (void)nargs;
    (void)kw;
    return api->new_int(vm, c.last_ext);
}

static pyl_value conn_errorname(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    const char *name = errorname_of(c.last_ext);
    (void)ab;
    (void)nargs;
    (void)kw;
    return api->new_str(vm, name, strlen(name));
}

// ---------------------------------------------------------------- UDF（create_function）
// 回调把脚本函数持久句柄化（handle_retain）；xDestroy 释放该持久所有权。
// handle_release 只改句柄表元数据（不分配、不调 GC），按 ABI 例外允许在对象 free 钩子调用。
// Udf 建出后移交 SQLite（create_function_v2 的 pUserData），由 xDestroy=udf_destroy 释放。
struct Udf {
    pyl_vm *vm = nullptr;
    const pyl_ApiV1 *api = nullptr;
    pyl_value fn = PYL_UNDEF;
};

static int udf_arg_to_value(const pyl_ApiV1 *api, pyl_vm *vm, sqlite3_value *v, pyl_value *out) {
    switch (g.value_type(v)) {
    case SQLV_INTEGER:
        *out = api->new_int(vm, (int64_t)g.value_int64(v));
        return 0;
    case SQLV_FLOAT:
        *out = api->new_float(g.value_double(v));
        return 0;
    case SQLV_TEXT: {
        const unsigned char *p = g.value_text(v);
        int n = g.value_bytes(v);
        if (n < 0)
            n = 0;
        if (!p && n > 0) { // 不得以空串字面量配非零长度越界读（M20）
            raise_builtin(api, vm, "MemoryError", "out of memory");
            return -1;
        }
        *out = api->new_str(vm, p ? (const char *)p : "", (size_t)n);
        return 0;
    }
    case SQLV_BLOB: {
        const void *p = g.value_blob(v);
        int n = g.value_bytes(v);
        if (n < 0)
            n = 0;
        if (!p && n > 0) {
            raise_builtin(api, vm, "MemoryError", "out of memory");
            return -1;
        }
        *out = api->new_bytes(vm, p ? p : "", (size_t)n);
        return 0;
    }
    case SQLV_NULL:
    default:
        *out = PYL_NONE;
        return 0;
    }
}

static void udf_result_from(const pyl_ApiV1 *api, pyl_vm *vm, sqlite3_context *ctx, pyl_value r) {
    int t = api->type(vm, r);
    switch (t) {
    case PYL_T_NONE:
        g.result_null(ctx);
        return;
    case PYL_T_BOOL:
    case PYL_T_INT: {
        int ok = 0;
        int64_t iv = api->as_int(vm, r, &ok);
        if (ok)
            g.result_int64(ctx, (long long)iv);
        else
            g.result_error(ctx, "user-defined function returned unsupported value", -1);
        return;
    }
    case PYL_T_FLOAT: {
        int ok = 0;
        double dv = api->as_float(vm, r, &ok);
        if (ok)
            g.result_double(ctx, dv);
        else
            g.result_error(ctx, "user-defined function returned unsupported value", -1);
        return;
    }
    case PYL_T_STR: {
        size_t n = 0;
        const char *p = api->str_data(vm, r, &n);
        if (n > (size_t)INT_MAX) {
            g.result_error(ctx, "string larger than 2GB", -1);
            return;
        }
        g.result_text(ctx, p ? p : "", (int)n, SQL_TRANSIENT);
        return;
    }
    case PYL_T_BYTES: {
        size_t n = 0;
        const void *p = api->bytes_data(vm, r, &n);
        if (n > (size_t)INT_MAX) {
            g.result_error(ctx, "blob larger than 2GB", -1);
            return;
        }
        // 空 bytes/bytearray 指针可为 NULL：SQLite 把 NULL 当 SQL NULL，必须给非空缓冲。
        g.result_blob(ctx, p ? p : "", (int)n, SQL_TRANSIENT);
        return;
    }
    default:
        g.result_error(ctx, "user-defined function returned unsupported value", -1);
        return;
    }
}

static void udf_call(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
    // user_data 是 SQLite 交回的 pUserData（可空观察指针）：登记存续期间 SQLite 保活
    const Udf *u = static_cast<const Udf *>(g.user_data(ctx));
    if (!u || !u->vm || u->fn == PYL_UNDEF) {
        g.result_error(ctx, "user-defined function unavailable", -1);
        return;
    }
    const pyl_ApiV1 *api = u->api;
    pyl_vm *vm = u->vm;
    uint32_t mk = api->temp_mark(vm);
    pyl_value small[16];
    // 超过 16 个实参走堆（MallocPtr 持有：回调的每个出口都释放）。
    MallocPtr<pyl_value[]> heap_args;
    pyl_value *args = small;
    if (argc > (int)(sizeof(small) / sizeof(small[0]))) {
        heap_args.reset(static_cast<pyl_value *>(malloc(sizeof(pyl_value) * (size_t)argc)));
        if (!heap_args) {
            api->temp_release(vm, mk);
            g.result_error(ctx, "out of memory", -1);
            return;
        }
        args = heap_args.get();
    }
    for (int i = 0; i < argc; i++) {
        if (udf_arg_to_value(api, vm, argv[i], &args[i]) < 0 || api->pending(vm)) {
            api->temp_release(vm, mk);
            g.result_error(ctx, "out of memory", -1);
            return;
        }
    }
    int err = 0;
    pyl_value r = api->pcall(vm, u->fn, args, argc, &err);
    if (api->pending(vm)) {
        api->temp_release(vm, mk);
        g.result_error(ctx, "user-defined function failed", -1);
        return;
    }
    if (!err)
        udf_result_from(api, vm, ctx, r);
    else
        g.result_error(ctx, "user-defined function raised exception", -1);
    api->temp_release(vm, mk);
}

// SQLite 的 xDestroy（登记被替换 / 连接关闭时调用）：归还脚本函数的持久句柄所有权并释放 Udf。
static void udf_destroy(void *p) {
    Udf *u = static_cast<Udf *>(p); // 可空：SQLite 契约允许 pUserData 为空
    if (!u)
        return;
    if (u->api && u->fn != PYL_UNDEF)
        u->api->handle_release(u->vm, u->fn);
    delete u;
}

static pyl_value conn_create_function(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                      void *user) {
    Conn &c = *static_cast<ConnObj *>(user)->conn;
    (void)ab;
    (void)kw;
    if (!c.db || c.closed) {
        raise_cls(api, vm, "ProgrammingError", "Cannot operate on a closed database.");
        return PYL_UNDEF;
    }
    if (!conn_check_idle(api, vm, c, "create_function"))
        return PYL_UNDEF;
    ConnActiveGuard active(c);
    if (nargs < 3 || nargs > 4) {
        api->raise_exception(vm, "builtins", "TypeError", "create_function() takes 3 or 4 arguments");
        return PYL_UNDEF;
    }
    pyl_value namev = api->arg(vm, 0);
    if (api->type(vm, namev) != PYL_T_STR) {
        api->raise_exception(vm, "builtins", "TypeError", "function name must be a string");
        return PYL_UNDEF;
    }
    size_t nlen = 0;
    const char *nsrc = api->str_data(vm, namev, &nlen);
    if (!nsrc || nlen > 255) {
        api->raise_exception(vm, "builtins", "ValueError", "function name is too long");
        return PYL_UNDEF;
    }
    char name[256];
    memcpy(name, nsrc, nlen);
    name[nlen] = 0;
    int ok = 0;
    int64_t na = api->as_int(vm, api->arg(vm, 1), &ok);
    if (!ok || na < -1 || na > 127) {
        api->raise_exception(vm, "builtins", "ValueError", "the number of arguments must be between -1 and 127");
        return PYL_UNDEF;
    }
    pyl_value fnv = api->arg(vm, 2);
    int det = 0;
    if (nargs == 4) {
        int terr = 0;
        det = api->truth(vm, api->arg(vm, 3), &terr) ? 1 : 0;
        if (terr) {
            if (!api->pending(vm))
                api->raise(vm, "_sqlite3: invalid boolean argument");
            return PYL_UNDEF;
        }
        if (!c.db || c.closed) {
            raise_cls(api, vm, "ProgrammingError", "Cannot operate on a closed database.");
            return PYL_UNDEF;
        }
    }
    if (api->type(vm, fnv) == PYL_T_NONE) {
        // CPython sqlite3：func=None 删除已注册 UDF（SQLite 会调用旧 xDestroy 释放句柄）
        int rc = g.create_function_v2(c.db.get(), name, (int)na, SQLITE_UTF8 | (det ? SQLITE_DETERMINISTIC : 0), NULL, NULL,
                                      NULL, NULL, NULL);
        if (rc != SQL_OK) {
            raise_sqlite(api, vm, &c, rc);
            return PYL_UNDEF;
        }
        return PYL_NONE;
    }
    {
        int ft = api->type(vm, fnv);
        if (ft == PYL_T_BOOL || ft == PYL_T_INT || ft == PYL_T_FLOAT || ft == PYL_T_STR || ft == PYL_T_BYTES ||
            ft == PYL_T_LIST || ft == PYL_T_DICT || ft == PYL_T_TUPLE || ft == PYL_T_SET || ft == PYL_T_RANGE ||
            ft == PYL_T_MODULE) {
            api->raise_exception(vm, "builtins", "TypeError", "func must be callable");
            return PYL_UNDEF;
        }
    }
    std::unique_ptr<Udf> u(new (std::nothrow) Udf()); // 非抛出路径（本模块错误协议）
    if (!u) {
        api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    u->vm = vm;
    u->api = api;
    u->fn = api->handle_retain(vm, fnv);
    if (api->pending(vm) || u->fn == PYL_UNDEF) {
        return PYL_UNDEF; // 句柄未取得：u 随属主析构释放，无需归还
    }
    // 所有权移交 SQLite：成功与失败都由 SQLite 调 xDestroy=udf_destroy 释放 u 及其持有的句柄。
    Udf *ud = u.release();
    int rc = g.create_function_v2(c.db.get(), name, (int)na, SQLITE_UTF8 | (det ? SQLITE_DETERMINISTIC : 0), ud,
                                  udf_call, NULL, NULL, udf_destroy);
    if (rc != SQL_OK) {
        // SQLite 契约：create_function_v2 失败也会调用 xDestroy(pUserData)。此时 u（及其中
        // 已 retain 的脚本句柄）已被 udf_destroy 释放，插件再 release/free 会 UAF/double-free。
        raise_sqlite(api, vm, &c, rc);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (!strcmp(name, "cursor"))
        return api->new_function(vm, conn_cursor, self);
    if (!strcmp(name, "close"))
        return api->new_function(vm, conn_close, self);
    if (!strcmp(name, "exec"))
        return api->new_function(vm, conn_exec, self);
    if (!strcmp(name, "create_function"))
        return api->new_function(vm, conn_create_function, self);
    if (!strcmp(name, "autocommit"))
        return api->new_function(vm, conn_autocommit, self);
    if (!strcmp(name, "total_changes"))
        return api->new_function(vm, conn_total_changes, self);
    if (!strcmp(name, "last_insert_rowid"))
        return api->new_function(vm, conn_last_rowid, self);
    if (!strcmp(name, "errorcode"))
        return api->new_function(vm, conn_errorcode, self);
    if (!strcmp(name, "errorname"))
        return api->new_function(vm, conn_errorname, self);
    *err = 1;
    return PYL_NONE;
}

// GC 回收钩子：释放 Connection 对连接的共享引用——仍有活跃 Cursor 时不关闭 sqlite3*，
// 最后一个引用归零时由 ~Conn 关闭（xDestroy 在 free 钩子阶段释放 UDF 持久句柄所有权）。
static void conn_free(void *self) { delete static_cast<ConnObj *>(self); }

static const pyl_obj_hooks CONN_HOOKS = {sizeof(pyl_obj_hooks), "sqlite3.Connection", conn_getattr, NULL, conn_free};

// ---------------------------------------------------------------- 模块函数

static pyl_value f_available(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_int(vm, g_ok ? 1 : 0);
}

static pyl_value f_libversion(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const char *v = g_ok && g.libversion ? g.libversion() : "";
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_str(vm, v, strlen(v));
}

static pyl_value f_load_error(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const char *e = g_ok ? "" : g_err;
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    return api->new_str(vm, e, strlen(e));
}

static pyl_value f_connect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    const char *path;
    size_t plen = 0;
    double timeout = 5.0;
    int64_t uri = 0;
    sqlite3 *dbh = NULL;
    SqliteDb db; // 连接句柄属主：建盒成功时移交 Conn；其余出口（含 open 失败）自动 close_v2
    int rc, ok = 0;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    (void)ab;
    (void)kw;
    (void)user;
    api_init();
    if (!g_ok) {
        raise_cls(api, vm, "InterfaceError", g_err[0] ? g_err : "SQLite library not available");
        return PYL_UNDEF;
    }
    if (nargs < 1 || api->type(vm, api->arg(vm, 0)) != PYL_T_STR) {
        api->raise(vm, "_sqlite3: connect(path, timeout, uri)");
        return PYL_UNDEF;
    }
    if (nargs >= 2)
        timeout = api->as_float(vm, api->arg(vm, 1), &ok);
    if (nargs >= 3) {
        int ok2 = 0;
        uri = api->as_int(vm, api->arg(vm, 2), &ok2);
        if (ok2 && uri)
            flags |= SQLITE_OPEN_URI;
    }
    path = api->str_data(vm, api->arg(vm, 0), &plen);
    if (!path) {
        api->raise(vm, "_sqlite3: connect(path, timeout, uri)");
        return PYL_UNDEF;
    }
    if (strlen(path) != plen) { // open_v2 只认 C 串：嵌入 NUL 会静默改路径（CPython 报 ValueError）
        raise_builtin(api, vm, "ValueError", "embedded null character");
        return PYL_UNDEF;
    }
    rc = g.open_v2(path, &dbh, flags, NULL);
    db.adopt(dbh);
    if (rc != SQL_OK) {
        char msgbuf[512];
        const char *msg = db ? g.errmsg(db.get()) : NULL;
        if (!msg)
            msg = g.errstr ? g.errstr(rc) : "unable to open database file";
        // sqlite3_errmsg 指向连接内部内存：close_v2 后即失效，必须先拷出。
        {
            size_t n = strlen(msg);
            if (n >= sizeof msgbuf)
                n = sizeof msgbuf - 1;
            memcpy(msgbuf, msg, n);
            msgbuf[n] = 0;
            msg = msgbuf;
        }
        db.close();
        raise_cls(api, vm, exc_class_for(rc & 0xff), msg);
        return PYL_UNDEF;
    }
    {
        int ms = 0;
        if (timeout > 0) {
            double t = timeout * 1000.0;
            ms = t > 2147483647.0 ? 2147483647 : (int)t;
        }
        if (ms > 0)
            g.busy_timeout(db.get(), ms);
    }
    // 连接对象 OOM 走非抛出路径（本模块错误协议）：任一步失败，已打开的句柄随属主析构关闭。
    std::shared_ptr<Conn> c(pylua::share_nothrow(new (std::nothrow) Conn()));
    if (!c) {
        raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    c->db.adopt(db.release()); // 句柄移交 Conn
    std::unique_ptr<ConnObj> co(new (std::nothrow) ConnObj()); // Connection 插件对象 = 对 Conn 的共享引用
    if (!co) {
        raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF; // c 归零：~Conn 关闭连接
    }
    co->conn = std::move(c);
    pyl_value box;
    return pylua::new_object_protected(api, vm, &CONN_HOOKS, co, &box) ? PYL_UNDEF : box;
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__sqlite3(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) try {
    pyl_value m = api->new_module(vm, "_sqlite3");
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    api_init();
    api->module_set(vm, m, "available", api->new_function(vm, f_available, NULL));
    api->module_set(vm, m, "libversion", api->new_function(vm, f_libversion, NULL));
    api->module_set(vm, m, "load_error", api->new_function(vm, f_load_error, NULL));
    api->module_set(vm, m, "connect", api->new_function(vm, f_connect, NULL));
    return m;
} catch (...) {
    return api->raise(vm, "_sqlite3: C++ exception escaped plugin entry");
}

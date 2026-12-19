// mariadb_conn.cpp — 外置 _mariadb.pil：连接对象的方法与只读属性（类型名 mariadb.connection）
// ============================================================================
// 对象由 mariadb_core.cpp 的 connect 创建。可失败方法抛 db.dbapi 异常；只读属性由
// getattr 直接返回值（脚本层 Connection 再把它们包成同名 property）。
// 库的"字符串有效期"约定：错误文本、服务器版本号、用户名等指向连接内部缓冲，只到
// 下一次库调用前有效——返回脚本前一律 new_str 拷贝。
// 会话级操作（reset / change_user / reconnect）会让全部预编译语句失效：库里这些
// 操作直接把 MYSQL_STMT 标成关闭，之后旧语句对象一律报错（上游同）。
// ============================================================================

#include "mariadb_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MADB_UNUSED(ab, nargs, kw)                                                                                     \
    (void)(ab);                                                                                                        \
    (void)(nargs);                                                                                                     \
    (void)(kw)

static pyl_value cstr_value(const pyl_ApiV1 *api, pyl_vm *vm, const char *s) {
    return s ? api->new_str(vm, s, strlen(s)) : PYL_NONE;
}

// 把本连接全部预编译语句标为失效（底层 MYSQL_STMT 仍由语句对象自己释放）
static void conn_invalidate_stmts(MadbConn *c) {
    MadbStmt *s;
    for (s = c->stmt; s; s = s->next) {
        madb_stmt_invalidate(s);
        s->has_result = 0;
        s->eof = 1;
    }
}

// 连接级破坏性入口的忙校验：行构造/执行/取行期间禁止 close/reset/reconnect 等。
static int conn_check_idle(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c, const char *who) {
    if (c->in_fetch || c->active) {
        madb_raise_db(api, vm, "ProgrammingError", "%s is not allowed during an active connection operation", who);
        return 0;
    }
    return 1;
}

// ---- 方法 ----

static pyl_value conn_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    MADB_UNUSED(ab, nargs, kw);
    if (!conn_check_idle(api, vm, c, "close()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    madb_conn_close(c);
    return PYL_NONE;
}

static pyl_value conn_ping(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    MADB_UNUSED(ab, nargs, kw);
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "ping()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    if (g_ma.ping(c->db)) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

// reconnect()：库要求 MYSQL_OPT_RECONNECT 打开才肯重连；这里只为这一次打开
static pyl_value conn_reconnect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    madb_bool one = 1, old = 0;
    MADB_UNUSED(ab, nargs, kw);
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "reconnect()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    madb_conn_clear_pending(c); // 未读尽的结果集必须先释放，库才允许 reconnect
    g_ma.get_option(c->db, MADB_OPT_RECONNECT, &old);
    g_ma.optionsv(c->db, MADB_OPT_RECONNECT, &one);
    if (g_ma.reconnect(c->db)) {
        madb_bool keep = old;
        g_ma.optionsv(c->db, MADB_OPT_RECONNECT, &keep);
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    g_ma.optionsv(c->db, MADB_OPT_RECONNECT, &old);
    conn_invalidate_stmts(c); // 库把全部语句重置为未预编译状态
    return PYL_NONE;
}

static pyl_value conn_reset(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    MADB_UNUSED(ab, nargs, kw);
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "reset()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    madb_conn_clear_pending(c);
    if (g_ma.reset_connection(c->db)) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    conn_invalidate_stmts(c);
    return PYL_NONE;
}

// change_user(user, password=None, database=None)：三个实参的副本同样放进受保护调用
typedef struct {
    const pyl_ApiV1 *api;
    pyl_vm *vm;
    MadbConn *c;
    pyl_value vuser, vpass, vdb;
    char *user;
    char *password;
    char *db;
} ChangeUserArgs;

static void change_user_cleanup(void *ud) {
    ChangeUserArgs *a = (ChangeUserArgs *)ud;
    free(a->user);
    free(a->password);
    free(a->db);
    a->user = a->password = a->db = NULL;
}

static int change_user_cb(pyl_vm *vm, void *ud) {
    ChangeUserArgs *x = (ChangeUserArgs *)ud;
    (void)vm;
    // str_data 指针仅到下次 api 调用有效：逐个取副本
    x->user = madb_arg_strdup(x->api, x->vm, x->vuser, "change_user() argument 1 (user)");
    if (x->api->pending(x->vm))
        return -1;
    if (x->api->type(x->vm, x->vpass) == PYL_T_STR) {
        x->password = madb_arg_strdup(x->api, x->vm, x->vpass, "change_user() argument 2 (password)");
        if (x->api->pending(x->vm))
            return -1;
    }
    if (x->api->type(x->vm, x->vdb) == PYL_T_STR) {
        x->db = madb_arg_strdup(x->api, x->vm, x->vdb, "change_user() argument 3 (database)");
        if (x->api->pending(x->vm))
            return -1;
    }
    madb_conn_clear_pending(x->c);
    if (g_ma.change_user(x->c->db, x->user, x->password, x->db)) {
        madb_raise_err(x->api, x->vm, x->c->db, NULL);
        return -1;
    }
    return 0;
}

static pyl_value conn_change_user(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    ChangeUserArgs x;
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "change_user()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    memset(&x, 0, sizeof x);
    x.api = api;
    x.vm = vm;
    x.c = c;
    x.vuser = nargs >= 1 ? api->arg(vm, 0) : PYL_NONE;
    x.vpass = nargs >= 2 ? api->arg(vm, 1) : PYL_NONE;
    x.vdb = nargs >= 3 ? api->arg(vm, 2) : PYL_NONE;
    madb_guard(api, vm, change_user_cb, &x, change_user_cleanup);
    if (api->pending(vm))
        return PYL_UNDEF;
    change_user_cleanup(&x); // 成功路径同样释放（guard 只在抛错落点清）
    conn_invalidate_stmts(c);
    return PYL_NONE;
}

static pyl_value conn_kill(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    int ok = 0;
    int64_t id = 0;
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "kill()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    if (nargs >= 1)
        id = api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok || id < 0 || id > 0xFFFFFFFFLL) {
        madb_raise_builtin(api, vm, "TypeError", "kill() argument must be an integer");
        return PYL_UNDEF;
    }
    madb_conn_clear_pending(c);
    if (g_ma.kill(c->db, (unsigned long)id)) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_dump_debug_info(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                      void *user) {
    MadbConn *c = (MadbConn *)user;
    MADB_UNUSED(ab, nargs, kw);
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "dump_debug_info()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    madb_conn_clear_pending(c);
    if (g_ma.dump_debug_info(c->db)) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

// 转义结果构造：new_str/new_bytes 的 OOM 异常不能漏掉转义缓冲
typedef struct {
    const pyl_ApiV1 *api;
    const char *p;
    size_t n;
    int as_str;
    pyl_value out;
} EscResReq;
static int esc_res_cb(pyl_vm *vm, void *ud) {
    EscResReq *r = (EscResReq *)ud;
    r->out = r->as_str ? r->api->new_str(vm, r->p, r->n) : r->api->new_bytes(vm, r->p, r->n);
    return 0;
}

// escape_string(s)：按连接字符集与 sql_mode 转义；str 进 str 出、bytes 进 bytes 出
static pyl_value conn_escape_string(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    pyl_value v;
    size_t n = 0;
    const void *p;
    char *buf;
    unsigned long len;
    int t;
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    v = nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF;
    t = api->type(vm, v);
    if (t != PYL_T_STR && t != PYL_T_BYTES) {
        madb_raise_builtin(api, vm, "TypeError", "escape_string() argument must be str or bytes");
        return PYL_UNDEF;
    }
    p = t == PYL_T_STR ? (const void *)api->str_data(vm, v, &n) : api->bytes_data(vm, v, &n);
    if (n > (size_t)(INT_MAX / 2)) {
        madb_raise_db(api, vm, "DataError", "string too large to escape");
        return PYL_UNDEF;
    }
    buf = (char *)malloc(2 * n + 1); // 库约定：目标缓冲至少 2*length+1
    if (!buf) {
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    len = g_ma.real_escape_string(c->db, buf, (const char *)(p ? p : ""), (unsigned long)n);
    if (len == (unsigned long)-1) { // 出错（连接错误区有原因）：不得把 -1 当长度构造对象
        char msg[512], ss[16];
        unsigned int e = g_ma.errcode(c->db);
        const char *em = g_ma.error(c->db), *es = g_ma.sqlstate(c->db);
        snprintf(msg, sizeof msg, "%s", (em && *em) ? em : "unknown error");
        snprintf(ss, sizeof ss, "%s", (es && *es) ? es : "HY000");
        free(buf);
        madb_raise_errno(api, vm, e, ss, msg);
        return PYL_UNDEF;
    }
    {
        EscResReq q;
        pyl_value e = PYL_NONE;
        q.api = api;
        q.p = buf;
        q.n = (size_t)len;
        q.as_str = (t == PYL_T_STR);
        q.out = PYL_NONE;
        if (api->pcall_native(vm, esc_res_cb, &q, &e)) {
            free(buf);
            api->raise_value(vm, e);
            return PYL_UNDEF;
        }
        free(buf);
        return q.out;
    }
}

// ---- query / prepare ----
// SQL 文本是堆副本，建对象可能抛错（异常）：放进受保护调用，失败先释放再重抛

typedef struct {
    const pyl_ApiV1 *api;
    pyl_vm *vm;
    MadbConn *c;
    char *sql;
    size_t sqllen; // 原始长度：strlen 会截断嵌入 NUL
    int flag;
    int is_prepare;
    pyl_value out;
} SqlCtx;

static void sql_cleanup(void *ud) {
    SqlCtx *x = (SqlCtx *)ud;
    free(x->sql);
    x->sql = NULL;
}

static int sql_cb(pyl_vm *vm, void *ud) {
    SqlCtx *x = (SqlCtx *)ud;
    (void)vm;
    if (x->is_prepare)
        x->out = madb_stmt_new(x->api, x->vm, x->c, x->sql, (unsigned long)x->sqllen, x->flag);
    else
        x->out = madb_res_new(x->api, x->vm, x->c, x->sql, (unsigned long)x->sqllen, x->flag);
    return 0;
}

static SqlCtx sql_ctx(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c, int nargs, int is_prepare) {
    SqlCtx x;
    int ok = 0;
    memset(&x, 0, sizeof x);
    x.api = api;
    x.vm = vm;
    x.c = c;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return (SqlCtx){0};
    {
        const char *argn = is_prepare ? "prepare() argument 1" : "query() argument 1";
        pyl_value v = api->arg(vm, 0);
        int t = api->type(vm, v);
        if (t != PYL_T_STR && t != PYL_T_BYTES) {
            madb_raise_builtin(api, vm, "TypeError", "%s must be str or bytes", argn);
            return (SqlCtx){0};
        }
        size_t n = 0;
        const void *s =
            t == PYL_T_STR ? (const void *)api->str_data(vm, v, &n) : (const void *)api->bytes_data(vm, v, &n);
        x.sql = (char *)malloc(n + 1);
        if (!x.sql) {
            madb_raise_builtin(api, vm, "MemoryError", "out of memory");
            return (SqlCtx){0};
        }
        memcpy(x.sql, s ? s : "", n);
        x.sql[n] = 0;
        x.sqllen = n;
    }
    if (api->pending(vm)) {
        free(x.sql); // 错误路径不得泄漏已分配 SQL 缓冲（M21）
        return (SqlCtx){0};
    }
    if (nargs >= 2) {
        int64_t v = api->as_int(vm, api->arg(vm, 1), &ok);
        x.flag = ok ? (v != 0) : (api->truth(vm, api->arg(vm, 1), &ok) ? 1 : 0);
    }
    x.is_prepare = is_prepare;
    return x;
}

// query(sql, buffered) → 结果对象；prepare(sql, cursor) → 语句对象
static pyl_value conn_query(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    if (!conn_check_idle(api, vm, c, "query()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    SqlCtx x = sql_ctx(api, vm, c, nargs, 0);
    if (api->pending(vm)) {
        sql_cleanup(&x);
        return PYL_UNDEF;
    }
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_guard(api, vm, sql_cb, &x, sql_cleanup);
    if (api->pending(vm)) {
        sql_cleanup(&x);
        return PYL_UNDEF;
    }
    sql_cleanup(&x); // 成功路径同样释放（guard 只在抛错落点清）
    return x.out;
}

static pyl_value conn_prepare(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    if (!conn_check_idle(api, vm, c, "prepare()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    SqlCtx x = sql_ctx(api, vm, c, nargs, 1);
    if (api->pending(vm)) {
        sql_cleanup(&x);
        return PYL_UNDEF;
    }
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_guard(api, vm, sql_cb, &x, sql_cleanup);
    if (api->pending(vm)) {
        sql_cleanup(&x);
        return PYL_UNDEF;
    }
    sql_cleanup(&x); // 成功路径同样释放（guard 只在抛错落点清）
    return x.out;
}

// ---- 事务与会话 ----

static pyl_value conn_commit(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    MADB_UNUSED(ab, nargs, kw);
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "commit()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    madb_conn_clear_pending(c);
    if (g_ma.commit(c->db)) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_rollback(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    MADB_UNUSED(ab, nargs, kw);
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "rollback()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    madb_conn_clear_pending(c);
    if (g_ma.rollback(c->db)) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

// select_db(db) / set_character_set(name)：会话命令，连接须无待决结果
static pyl_value conn_select_db(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    char *db;
    int rc;
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "select_db()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    db = madb_arg_strdup(api, vm, api->arg(vm, 0), "select_db() argument 1");
    if (api->pending(vm))
        return PYL_UNDEF;
    madb_conn_clear_pending(c);
    rc = g_ma.select_db(c->db, db);
    free(db);
    db = nullptr;
    if (rc) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_set_character_set(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) {
    MadbConn *c = (MadbConn *)user;
    char *cs;
    int rc;
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "set_character_set()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    cs = madb_arg_strdup(api, vm, api->arg(vm, 0), "set_character_set() argument 1");
    if (api->pending(vm))
        return PYL_UNDEF;
    madb_conn_clear_pending(c);
    rc = g_ma.set_character_set(c->db, cs);
    free(cs);
    if (rc) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_set_autocommit(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbConn *c = (MadbConn *)user;
    int err = 0;
    madb_bool on;
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "set_autocommit()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    madb_conn_clear_pending(c);
    on = api->truth(vm, api->arg(vm, 0), &err) ? 1 : 0;
    madb_check_conn(api, vm, c); // truth 可跑 __bool__：期间 close() 会把 db 置空
    if (api->pending(vm))
        return PYL_UNDEF;
    if (g_ma.autocommit(c->db, on)) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_set_auto_reconnect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) {
    MadbConn *c = (MadbConn *)user;
    int err = 0;
    madb_bool on;
    (void)ab;
    (void)nargs;
    (void)kw;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_check_idle(api, vm, c, "set_auto_reconnect()"))
        return PYL_UNDEF;
    MadbActiveGuard active(c);
    on = api->truth(vm, api->arg(vm, 0), &err) ? 1 : 0;
    madb_check_conn(api, vm, c); // truth 可跑 __bool__：期间 close() 会被 active 拒绝
    if (api->pending(vm))
        return PYL_UNDEF;
    g_ma.optionsv(c->db, MADB_OPT_RECONNECT, &on);
    return PYL_NONE;
}

// ---- 只读属性 ----
// 连接已关（db == NULL）时给中性值：0 / 空串 / False / None，不调用库函数。

// mariadb_get_info 取 unsigned int / unsigned long / char*（失败给 0 / NULL）
static unsigned int conn_info_uint(MadbConn *c, int what) {
    unsigned int v = 0;
    if (c->db)
        g_ma.get_info(c->db, what, &v);
    return v;
}

static unsigned long long conn_info_u64(MadbConn *c, int what) {
    unsigned long long v = 0;
    if (c->db)
        g_ma.get_info(c->db, what, &v);
    return v;
}

static const char *conn_info_str(MadbConn *c, int what) {
    const char *v = NULL;
    if (c->db && g_ma.get_info(c->db, what, &v) != 0)
        return NULL;
    return v;
}

// 数值版本号（如 100512 = 10.5.12）→ (10, 5, 12)
static pyl_value conn_server_version_info(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c) {
    unsigned long v = c->db ? g_ma.get_server_version(c->db) : 0;
    pyl_value it[3];
    it[0] = api->new_int(vm, (int64_t)(v / 10000));
    it[1] = api->new_int(vm, (int64_t)((v % 10000) / 100));
    it[2] = api->new_int(vm, (int64_t)(v % 100));
    return api->new_tuple(vm, it, 3);
}

static pyl_value conn_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    MadbConn *c = (MadbConn *)self;
    madb_mysql *db = c->db;
#define CONN_METHOD(n, fn)                                                                                             \
    do {                                                                                                               \
        if (!strcmp(name, n))                                                                                          \
            return api->new_function(vm, fn, self);                                                                    \
    } while (0)
    CONN_METHOD("close", conn_close);
    CONN_METHOD("ping", conn_ping);
    CONN_METHOD("reconnect", conn_reconnect);
    CONN_METHOD("reset", conn_reset);
    CONN_METHOD("change_user", conn_change_user);
    CONN_METHOD("kill", conn_kill);
    CONN_METHOD("dump_debug_info", conn_dump_debug_info);
    CONN_METHOD("escape_string", conn_escape_string);
    CONN_METHOD("query", conn_query);
    CONN_METHOD("prepare", conn_prepare);
    CONN_METHOD("commit", conn_commit);
    CONN_METHOD("rollback", conn_rollback);
    CONN_METHOD("select_db", conn_select_db);
    CONN_METHOD("set_character_set", conn_set_character_set);
    CONN_METHOD("set_autocommit", conn_set_autocommit);
    CONN_METHOD("set_auto_reconnect", conn_set_auto_reconnect);
#undef CONN_METHOD

    if (!strcmp(name, "closed"))
        return c->closed ? PYL_TRUE : PYL_FALSE;
    if (!strcmp(name, "affected_rows"))
        return api->new_int(vm, db ? (int64_t)g_ma.affected_rows(db) : 0);
    if (!strcmp(name, "insert_id"))
        return api->new_int_u64(vm, db ? g_ma.insert_id(db) : 0);
    if (!strcmp(name, "warning_count"))
        return api->new_int(vm, db ? g_ma.warning_count(db) : 0);
    if (!strcmp(name, "field_count"))
        return api->new_int(vm, db ? g_ma.field_count(db) : 0);
    if (!strcmp(name, "server_status"))
        return api->new_int(vm, conn_info_uint(c, MADB_INFO_SERVER_STATUS));
    if (!strcmp(name, "errno"))
        return api->new_int(vm, db ? g_ma.errcode(db) : 0);
    if (!strcmp(name, "error"))
        return cstr_value(api, vm, db ? g_ma.error(db) : "");
    if (!strcmp(name, "sqlstate"))
        return cstr_value(api, vm, db ? g_ma.sqlstate(db) : "");
    if (!strcmp(name, "info")) {
        const char *info = db ? g_ma.info(db) : NULL;
        return (info && *info) ? api->new_str(vm, info, strlen(info)) : PYL_NONE;
    }
    if (!strcmp(name, "more_results"))
        return (db && g_ma.more_results(db)) ? PYL_TRUE : PYL_FALSE;
    if (!strcmp(name, "thread_id"))
        return api->new_int(vm, db ? (int64_t)g_ma.thread_id(db) : 0);
    if (!strcmp(name, "fileno")) {
        // 底层 socket（Win64 上是句柄值）：脚本层用它构造 socket 对象
        if (!db) {
            madb_raise_db(api, vm, "ProgrammingError", "Connection not open");
            return PYL_UNDEF;
        }
        if (!g_ma.get_socket) {
            madb_raise_db(api, vm, "NotSupportedError", "mysql_get_socket not available");
            return PYL_UNDEF;
        }
        return api->new_int_u64(vm, (uint64_t)g_ma.get_socket(db));
    }
    if (!strcmp(name, "server_version_info"))
        return conn_server_version_info(api, vm, c);
    if (!strcmp(name, "server_version"))
        return api->new_int(vm, db ? (int64_t)g_ma.get_server_version(db) : 0);
    if (!strcmp(name, "server_info"))
        return cstr_value(api, vm, db ? g_ma.get_server_info(db) : NULL);
    if (!strcmp(name, "server_name"))
        return cstr_value(api, vm, db ? g_ma.get_server_name(db) : NULL);
    if (!strcmp(name, "server_mariadb"))
        return (db && g_ma.mariadb_connection(db)) ? PYL_TRUE : PYL_FALSE;
    if (!strcmp(name, "client_capabilities"))
        return api->new_int_u64(vm, (uint64_t)conn_info_u64(c, MADB_INFO_CLIENT_CAPABILITIES));
    if (!strcmp(name, "server_capabilities"))
        return api->new_int_u64(vm, (uint64_t)conn_info_u64(c, MADB_INFO_SERVER_CAPABILITIES));
    if (!strcmp(name, "extended_server_capabilities"))
        return api->new_int_u64(vm, (uint64_t)conn_info_u64(c, MADB_INFO_EXTENDED_SERVER_CAPABILITIES));
    if (!strcmp(name, "ssl_cipher"))
        return cstr_value(api, vm, db ? g_ma.get_ssl_cipher(db) : NULL);
    if (!strcmp(name, "tls_version"))
        return cstr_value(api, vm, conn_info_str(c, MADB_INFO_TLS_VERSION));
    if (!strcmp(name, "user"))
        return cstr_value(api, vm, conn_info_str(c, MADB_INFO_USER));
    if (!strcmp(name, "schema"))
        return cstr_value(api, vm, conn_info_str(c, MADB_INFO_SCHEMA));
    if (!strcmp(name, "host"))
        return cstr_value(api, vm, conn_info_str(c, MADB_INFO_HOST));
    if (!strcmp(name, "unix_socket"))
        return cstr_value(api, vm, conn_info_str(c, MADB_INFO_UNIX_SOCKET));
    if (!strcmp(name, "port"))
        return api->new_int(vm, conn_info_uint(c, MADB_INFO_PORT));
    if (!strcmp(name, "character_set"))
        return cstr_value(api, vm, db ? g_ma.character_set_name(db) : NULL);
    if (!strcmp(name, "collation")) {
        madb_charset_info cs;
        memset(&cs, 0, sizeof cs);
        if (db)
            g_ma.get_character_set_info(db, &cs);
        return cstr_value(api, vm, cs.name);
    }
    if (!strcmp(name, "autocommit"))
        return (conn_info_uint(c, MADB_INFO_SERVER_STATUS) & MADB_SERVER_AUTOCOMMIT) ? PYL_TRUE : PYL_FALSE;
    if (!strcmp(name, "auto_reconnect")) {
        madb_bool on = 0;
        if (db)
            g_ma.get_option(db, MADB_OPT_RECONNECT, &on);
        return on ? PYL_TRUE : PYL_FALSE;
    }
    *err = 1;
    return PYL_NONE;
}

static void conn_free(void *self) {
    // free 钩子不碰 VM：只做"引用归零时关闭"（显式 close 已先行关闭则此处为空操作）
    madb_conn_unref((MadbConn *)self);
}

const pyl_obj_hooks MADB_CONN_HOOKS = {sizeof(pyl_obj_hooks), "mariadb.connection", conn_getattr, NULL, conn_free};

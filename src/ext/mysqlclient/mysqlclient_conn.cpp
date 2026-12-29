// mysqlclient_conn.cpp — 外置 _mysqlclient.pil：连接对象的方法与只读属性
// ============================================================================
// 对象由 mysqlclient_core.cpp 的 connect 创建（类型名 _mysqlclient.connection）。
// 方法/属性与 MySQLdb 上游 `_mysql.connection` 对齐；错误按 MySQLdb 码表抛
// （args=(errno,msg)）。字符串来自库内部缓冲时先拷贝再返回。
// 指针纪律：MYSQL* 只在调用期借用（c->db.get()）；不保存裸拥有指针。
// ============================================================================

#include "mysqlclient_internal.h"

#include <cstdio>
#include <cstring>

#define MCL_UNUSED(ab, nargs, kw)                                                                                      \
    (void)(ab);                                                                                                        \
    (void)(nargs);                                                                                                     \
    (void)(kw)

#define MCL_METHOD(name)                                                                                               \
    static pyl_value name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user)
#define MCL_TRY try {
#define MCL_CATCH                                                                                                      \
    }                                                                                                                  \
    catch (const ExtFail &) {                                                                                          \
        return PYL_UNDEF;                                                                                              \
    }                                                                                                                  \
    catch (const std::bad_alloc &) {                                                                                   \
        return api->raise(vm, "_mysqlclient: out of memory");                                                          \
    }                                                                                                                  \
    catch (...) {                                                                                                      \
        return api->raise(vm, "_mysqlclient: unexpected C++ exception");                                               \
    }

static pyl_value cstr_value(const pyl_ApiV1 *api, pyl_vm *vm, const char *s) {
    return s ? api->new_str(vm, s, strlen(s)) : PYL_NONE;
}

static unsigned int conn_info_uint(MclConn *c, int what) {
    unsigned int v = 0;
    if (c && c->db)
        g_mcl.get_info(c->db.get(), what, &v);
    return v;
}

static unsigned long conn_info_ulong(MclConn *c, int what) {
    unsigned long v = 0;
    if (c && c->db)
        g_mcl.get_info(c->db.get(), what, &v);
    return v;
}

// ---- 生命周期 / 查询 ----

struct MclActiveGuard {
    MclConn *c;
    explicit MclActiveGuard(MclConn *c_) : c(c_) { c->active++; }
    ~MclActiveGuard() { c->active--; }
};

static void mcl_require_idle(const pyl_ApiV1 *api, pyl_vm *vm, MclConn *c) {
    if (c->active || c->in_fetch)
        mcl_raise_db(api, vm, "ProgrammingError", "Cannot execute operation while another operation is in progress");
}

MCL_METHOD(conn_close) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (c->active || c->in_fetch)
        mcl_raise_db(api, vm, "ProgrammingError", "Cannot close connection while operation is in progress");
    mcl_conn_close(c);
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_query) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    std::string sql;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    mcl_require_idle(api, vm, c);
    MclActiveGuard guard(c);
    mcl_arg_bytes(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, sql, "query() argument 1", false);
    if (g_mcl.real_query(c->db.get(), sql.data(), (unsigned long)sql.size())) {
        mcl_raise_err(api, vm, c->db.get());
    }
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_send_query) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    std::string sql;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    mcl_require_idle(api, vm, c);
    MclActiveGuard guard(c);
    mcl_arg_bytes(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, sql, "send_query() argument 1", false);
    if (g_mcl.send_query(c->db.get(), sql.data(), (unsigned long)sql.size())) {
        mcl_raise_err(api, vm, c->db.get());
    }
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_read_query_result) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    (void)ab;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    mcl_require_idle(api, vm, c);
    MclActiveGuard guard(c);
    if (g_mcl.read_query_result(c->db.get())) {
        mcl_raise_err(api, vm, c->db.get());
    }
    return PYL_NONE;
    MCL_CATCH
}

static pyl_value conn_take_result(const pyl_ApiV1 *api, pyl_vm *vm, MclConn *c, int unbuffered) {
    mcl_require_open(api, vm, c);
    mcl_require_idle(api, vm, c);
    MclActiveGuard guard(c);
    MclResPtr r(unbuffered ? g_mcl.use_result(c->db.get()) : g_mcl.store_result(c->db.get()));
    if (!r) {
        if (g_mcl.errcode(c->db.get()))
            mcl_raise_err(api, vm, c->db.get());
        return PYL_NONE; // 非结果集语句：无结果集且无错误
    }
    return mcl_make_result(api, vm, c, std::move(r), unbuffered);
}

MCL_METHOD(conn_store_result) {
    MCL_TRY
    MCL_UNUSED(ab, nargs, kw);
    return conn_take_result(api, vm, (MclConn *)user, 0);
    MCL_CATCH
}

MCL_METHOD(conn_use_result) {
    MCL_TRY
    MCL_UNUSED(ab, nargs, kw);
    return conn_take_result(api, vm, (MclConn *)user, 1);
    MCL_CATCH
}

MCL_METHOD(conn_discard_result) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    mcl_require_idle(api, vm, c);
    MclActiveGuard guard(c);
    {
        MclResPtr r(g_mcl.use_result(c->db.get()));
        if (r) {
            while (g_mcl.fetch_row(r.get())) {
            }
        }
        unsigned int e = 0;
        char msg[512];
        mcl_capture_err(c->db.get(), &e, msg, sizeof msg);
        if (e)
            mcl_raise_errno(api, vm, e, msg);
    }
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_next_result) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    int r;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    mcl_require_idle(api, vm, c);
    MclActiveGuard guard(c);
    r = g_mcl.next_result(c->db.get());
    if (r > 0)
        mcl_raise_err(api, vm, c->db.get());
    return api->new_int(vm, r);
    MCL_CATCH
}

MCL_METHOD(conn_more_results) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return g_mcl.more_results(c->db.get()) ? PYL_TRUE : PYL_FALSE;
    MCL_CATCH
}

// ---- 状态与信息 ----

MCL_METHOD(conn_affected_rows) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    madb_u64 a;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    a = g_mcl.affected_rows(c->db.get());
    if (a == (madb_u64)-1)
        return api->new_int(vm, -1);
    return api->new_int_u64(vm, (uint64_t)a);
    MCL_CATCH
}

MCL_METHOD(conn_insert_id) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return api->new_int_u64(vm, (uint64_t)g_mcl.insert_id(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_warning_count) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return api->new_int(vm, (int64_t)g_mcl.warning_count(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_field_count) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return api->new_int(vm, (int64_t)g_mcl.field_count(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_errno) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return api->new_int(vm, (int64_t)g_mcl.errcode(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_error) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return cstr_value(api, vm, g_mcl.error(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_sqlstate) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return cstr_value(api, vm, g_mcl.sqlstate(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_info) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    const char *s;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    s = g_mcl.info(c->db.get());
    return s ? api->new_str(vm, s, strlen(s)) : PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_thread_id) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return api->new_int(vm, (int64_t)g_mcl.thread_id(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_get_server_info) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return cstr_value(api, vm, g_mcl.get_server_info(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_get_host_info) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return cstr_value(api, vm, g_mcl.get_host_info(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_get_proto_info) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return api->new_int(vm, (int64_t)g_mcl.get_proto_info(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_character_set_name) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return cstr_value(api, vm, g_mcl.character_set_name(c->db.get()));
    MCL_CATCH
}

MCL_METHOD(conn_set_character_set) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    std::string cs;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    mcl_arg_str(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, cs, "set_character_set() argument 1", false);
    if (g_mcl.set_character_set(c->db.get(), cs.c_str()))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_get_character_set_info) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    madb_charset_info cs;
    pyl_value d;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    memset(&cs, 0, sizeof cs);
    g_mcl.get_character_set_info(c->db.get(), &cs);
    d = api->new_dict(vm);
    if (cs.csname)
        api->dict_set(vm, d, api->new_str(vm, "name", 4), api->new_str(vm, cs.csname, strlen(cs.csname)));
    if (cs.name)
        api->dict_set(vm, d, api->new_str(vm, "collation", 9), api->new_str(vm, cs.name, strlen(cs.name)));
    if (cs.comment)
        api->dict_set(vm, d, api->new_str(vm, "comment", 7), api->new_str(vm, cs.comment, strlen(cs.comment)));
    if (cs.dir)
        api->dict_set(vm, d, api->new_str(vm, "dir", 3), api->new_str(vm, cs.dir, strlen(cs.dir)));
    api->dict_set(vm, d, api->new_str(vm, "mbminlen", 8), api->new_int(vm, (int64_t)cs.mbminlen));
    api->dict_set(vm, d, api->new_str(vm, "mbmaxlen", 8), api->new_int(vm, (int64_t)cs.mbmaxlen));
    return d;
    MCL_CATCH
}

// ---- 会话命令 ----

MCL_METHOD(conn_select_db) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    std::string db;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    mcl_arg_str(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, db, "select_db() argument 1", false);
    if (g_mcl.select_db(c->db.get(), db.c_str()))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_change_user) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    std::string user_s, pass_s, db_s;
    int have_pass = 0, have_db = 0;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    mcl_arg_str(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, user_s, "change_user() argument 1 (user)", false);
    if (nargs >= 2 && api->arg(vm, 1) != PYL_NONE) {
        mcl_arg_str(api, vm, api->arg(vm, 1), pass_s, "change_user() argument 2 (password)", false);
        have_pass = 1;
    }
    if (nargs >= 3 && api->arg(vm, 2) != PYL_NONE) {
        mcl_arg_str(api, vm, api->arg(vm, 2), db_s, "change_user() argument 3 (database)", false);
        have_db = 1;
    }
    if (g_mcl.change_user(c->db.get(), user_s.c_str(), have_pass ? pass_s.c_str() : nullptr,
                          have_db ? db_s.c_str() : nullptr))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_ping) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    MclActiveGuard ag(c);
    if (nargs >= 1 && api->arg(vm, 0) != PYL_UNDEF) {
        int terr = 0;
        int recon = api->truth(vm, api->arg(vm, 0), &terr) ? 1 : 0;
        if (terr) {
            if (!api->pending(vm))
                api->raise(vm, "_mysqlclient: invalid boolean argument");
            return PYL_UNDEF;
        }
        mcl_require_open(api, vm, c);
        if (recon != c->reconnect) {
            madb_bool b = (madb_bool)recon;
            g_mcl.optionsv(c->db.get(), MADB_OPT_RECONNECT, &b);
            c->reconnect = recon;
        }
    }
    if (g_mcl.ping(c->db.get()))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_kill) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    int64_t pid;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    pid = mcl_arg_int(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, "kill() argument 1", -1);
    if (pid < 0)
        mcl_raise_builtin(api, vm, "TypeError", "kill() argument must be a non-negative integer");
    if (g_mcl.kill(c->db.get(), (unsigned long)pid))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_shutdown) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    if (g_mcl.real_query(c->db.get(), "SHUTDOWN", 8))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_stat) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    char *s;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    s = g_mcl.stat(c->db.get());
    if (!s)
        mcl_raise_err(api, vm, c->db.get());
    return api->new_str(vm, s, strlen(s));
    MCL_CATCH
}

MCL_METHOD(conn_dump_debug_info) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    if (g_mcl.dump_debug_info(c->db.get()))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_set_server_option) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    int64_t opt;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    opt = mcl_arg_int(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, "set_server_option() argument 1", 0);
    if (g_mcl.set_server_option(c->db.get(), (int)opt))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_commit) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    if (g_mcl.commit(c->db.get()))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_rollback) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    if (g_mcl.rollback(c->db.get()))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_autocommit) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    int64_t flag = 0;
    (void)ab;
    (void)kw;
    mcl_require_open(api, vm, c);
    if (nargs >= 1) {
        int t = api->type(vm, api->arg(vm, 0));
        if (t == PYL_T_BOOL)
            flag = api->arg(vm, 0) == PYL_TRUE ? 1 : 0;
        else
            flag = mcl_arg_int(api, vm, api->arg(vm, 0), "autocommit() argument 1", 0);
    }
    if (g_mcl.autocommit(c->db.get(), (madb_bool)(flag ? 1 : 0)))
        mcl_raise_err(api, vm, c->db.get());
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(conn_get_autocommit) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    return (conn_info_uint(c, MADB_INFO_SERVER_STATUS) & MADB_SERVER_AUTOCOMMIT) ? PYL_TRUE : PYL_FALSE;
    MCL_CATCH
}

MCL_METHOD(conn_escape_string) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    std::string in;
    (void)ab;
    (void)kw;
    mcl_arg_bytes(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, in, "escape_string() argument 1", false);
    return mcl_escape_bytes(api, vm, c->closed ? nullptr : c->db.get(), in);
    MCL_CATCH
}

MCL_METHOD(conn_fileno) {
    MCL_TRY
    MclConn *c = (MclConn *)user;
    MCL_UNUSED(ab, nargs, kw);
    mcl_require_open(api, vm, c);
    if (!g_mcl.get_socket)
        mcl_raise_db(api, vm, "NotSupportedError", "mysql_get_socket not available");
    return api->new_int_u64(vm, (uint64_t)g_mcl.get_socket(c->db.get()));
    MCL_CATCH
}

// ---- 只读属性 ----

static pyl_value conn_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    MclConn *c = (MclConn *)self;
#define MCL_M(n, fn)                                                                                                   \
    do {                                                                                                               \
        if (!strcmp(name, n))                                                                                          \
            return api->new_function(vm, fn, self);                                                                    \
    } while (0)
    MCL_M("close", conn_close);
    MCL_M("query", conn_query);
    MCL_M("send_query", conn_send_query);
    MCL_M("read_query_result", conn_read_query_result);
    MCL_M("store_result", conn_store_result);
    MCL_M("use_result", conn_use_result);
    MCL_M("discard_result", conn_discard_result);
    MCL_M("next_result", conn_next_result);
    MCL_M("more_results", conn_more_results);
    MCL_M("affected_rows", conn_affected_rows);
    MCL_M("insert_id", conn_insert_id);
    MCL_M("warning_count", conn_warning_count);
    MCL_M("field_count", conn_field_count);
    MCL_M("errno", conn_errno);
    MCL_M("error", conn_error);
    MCL_M("sqlstate", conn_sqlstate);
    MCL_M("info", conn_info);
    MCL_M("thread_id", conn_thread_id);
    MCL_M("get_server_info", conn_get_server_info);
    MCL_M("get_host_info", conn_get_host_info);
    MCL_M("get_proto_info", conn_get_proto_info);
    MCL_M("character_set_name", conn_character_set_name);
    MCL_M("set_character_set", conn_set_character_set);
    MCL_M("get_character_set_info", conn_get_character_set_info);
    MCL_M("select_db", conn_select_db);
    MCL_M("change_user", conn_change_user);
    MCL_M("ping", conn_ping);
    MCL_M("kill", conn_kill);
    MCL_M("shutdown", conn_shutdown);
    MCL_M("stat", conn_stat);
    MCL_M("dump_debug_info", conn_dump_debug_info);
    MCL_M("set_server_option", conn_set_server_option);
    MCL_M("commit", conn_commit);
    MCL_M("rollback", conn_rollback);
    MCL_M("autocommit", conn_autocommit);
    MCL_M("get_autocommit", conn_get_autocommit);
    MCL_M("escape_string", conn_escape_string);
    MCL_M("fileno", conn_fileno);
#undef MCL_M
    if (!strcmp(name, "open"))
        return c->closed ? PYL_FALSE : PYL_TRUE;
    if (!strcmp(name, "closed"))
        return c->closed ? PYL_TRUE : PYL_FALSE;
    if (!strcmp(name, "server_capabilities"))
        return api->new_int_u64(vm, (uint64_t)conn_info_ulong(c, MADB_INFO_SERVER_CAPABILITIES));
    if (!strcmp(name, "client_flag"))
        return api->new_int_u64(vm, (uint64_t)conn_info_ulong(c, MADB_INFO_CLIENT_CAPABILITIES));
    if (!strcmp(name, "port")) {
        unsigned int p = conn_info_uint(c, MADB_INFO_PORT);
        return api->new_int(vm, (int64_t)p);
    }
    *err = 1;
    return PYL_NONE;
}

static void conn_free(void *self) { mcl_conn_unref((MclConn *)self); }

const pyl_obj_hooks MCL_CONN_HOOKS = {sizeof(pyl_obj_hooks), "_mysqlclient.connection", conn_getattr,
                                      nullptr,          conn_free};

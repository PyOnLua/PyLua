// mariadb_result.cpp — 外置 _mariadb.pil：文本协议结果对象（类型名 mariadb.result）
// ============================================================================
// 一次 mysql_real_query 的产物：列元数据副本、语句状态快照（影响行数/最后自增值/
// 告警数/服务器状态——连接上的原值只到下一条语句前有效）与取行游标。
// 缓冲（mysql_store_result）与非缓冲（mysql_use_result）两种取法对外行为一致：读到
// 结尾即释放底层结果集。行数请 fetch_rows 取全后 len()（脚本层的缓冲游标与
// scroll 也建立在取全的行列表上）。多语句/存储过程的后续结果集经 next_result 逐个取。
// 哑语义：没有待取的行（非结果集语句、已读完、已关闭、连接已关）时 fetch_row → None。
// free 钩子只释放 C 资源、不触碰 VM；非缓冲结果被回收时库会跳读剩余行包。
// ============================================================================

#include "mariadb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MADB_UNUSED(ab, nargs, kw)                                                                                     \
    (void)(ab);                                                                                                        \
    (void)(nargs);                                                                                                     \
    (void)(kw)

static void res_free(void *self);

typedef struct {
    madb_row row;
    const unsigned long *lengths;
} TextCtx;

static pyl_value text_col(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, unsigned int i, void *ud) {
    TextCtx *t = (TextCtx *)ud;
    return t->row[i] ? madb_value_text(api, vm, f, t->row[i], t->lengths[i]) : PYL_NONE;
}

// 连接上"刚执行完一条语句"的状态快照
static void snapshot_conn(MadbRes *r) {
    unsigned int status = 0;
    const char *info;
    r->affected = g_ma.affected_rows(r->conn->db.get());
    r->insert_id = g_ma.insert_id(r->conn->db.get());
    r->warnings = g_ma.warning_count(r->conn->db.get());
    if (g_ma.get_info(r->conn->db.get(), MADB_INFO_SERVER_STATUS, &status) == 0)
        r->server_status = status;
    r->info.reset();
    info = g_ma.info(r->conn->db.get());
    if (info && *info)
        r->info.reset(strdup(info));
}

// 抓取连接错误（抛错前先拷出来：后续的释放调用可能改写连接错误区）
static void capture_err(madb_mysql *db, unsigned int *e, char *msg, size_t msgcap, char *ss, size_t sscap) {
    const char *em, *es;
    *e = g_ma.errcode(db);
    em = g_ma.error(db);
    es = g_ma.sqlstate(db);
    snprintf(msg, msgcap, "%s", (em && *em) ? em : "unknown error");
    snprintf(ss, sscap, "%s", (es && *es) ? es : "HY000");
}

// 取出当前结果集并拷贝列元数据。失败（取结果或拷贝出错）返回 0 并不留底层句柄。
static int res_load_fields(MadbRes *r) {
    unsigned int nf = g_ma.field_count(r->conn->db.get());
    r->gen++;
    madb_field *f;
    r->fields.reset();
    r->nfields = 0;
    r->eof = 0;
    r->res.reset(); // 调用点保证此时无待决结果（新建对象，或 next_result 已 release）
    if (!nf)
        return 1;
    r->res.reset(r->unbuffered ? g_ma.use_result(r->conn->db.get()) : g_ma.store_result(r->conn->db.get()));
    if (!r->res)
        return 0;
    f = g_ma.fetch_fields(r->res.get());
    r->nfields = g_ma.num_fields(r->res.get());
    r->fields.reset(madb_fields_copy(f, r->nfields));
    if (!r->fields) {
        madb_res_release(r);
        r->nfields = 0;
        return 0;
    }
    return 1;
}

// 丢弃连接上当前这一个结果集（不缓冲：让库跳读剩余行包）
static void discard_current(MadbConn *c) {
    if (g_ma.field_count(c->db.get())) {
        MadbResPtr x(g_ma.use_result(c->db.get())); // 出作用域即 mysql_free_result
    }
}

// 结果对象的析构 = 整体回退：连接未关时先释放底层结果（连接 close 已代为释放；mysql_close 之后
// 句柄悬垂，不得再碰），再摘链、归还连接引用；fields/info 随成员属主释放。
MadbRes::~MadbRes() {
    if (!conn->closed)
        madb_res_release(this);
    if (linked)
        madb_unlink_res(this);
    madb_conn_unref(conn);
}

pyl_value madb_res_new(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c, const char *sql, unsigned long len,
                       int buffered) {
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    madb_conn_clear_pending(c);
    if (g_ma.real_query(c->db.get(), sql, len)) {
        madb_raise_err(api, vm, c->db.get(), NULL);
        return PYL_UNDEF;
    }
    // r 由属主持有：建对象失败的出口即 ~MadbRes（原先手工回退序列的 RAII 版）
    std::unique_ptr<MadbRes> r(new (std::nothrow) MadbRes());
    if (!r) {
        discard_current(c);
        madb_conn_drain_more(c);
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    r->conn = c;
    r->unbuffered = !buffered;
    madb_link_res(c, r.get());
    r->linked = 1;
    madb_conn_ref(c);
    snapshot_conn(r.get());
    if (!res_load_fields(r.get())) {
        // 先抓错误：下面的 free_result/drain 会改写连接错误区，事后再读只剩
        // "unknown error"/0（真实错误被覆盖成 MemoryError）。
        unsigned int e;
        char msg[512], ss[16];
        capture_err(c->db.get(), &e, msg, sizeof msg, ss, sizeof ss);
        madb_conn_drain_more(r->conn); // 连接侧清理；释放/摘链/归还引用由 r 析构完成
        if (e) {
            madb_raise_errno(api, vm, e, ss, msg);
            return PYL_UNDEF;
        }
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &MADB_RES_HOOKS, r, &box))
        return PYL_UNDEF; // 失败：r 析构完成回退
    return box;
}

// ---- 取行 ----

// 取一行：行 / None（没有待取的行）。命名元组构造失败返回 PYL_UNDEF、*perr 为异常
static pyl_value res_fetch_one(const pyl_ApiV1 *api, pyl_vm *vm, MadbRes *r, int rowtype, pyl_value named_cls,
                               pyl_value *perr) {
    madb_row row;
    TextCtx ctx;
    pyl_value out;
    *perr = PYL_NONE;
    if (r->conn->in_fetch || r->conn->active) { // 行构造器重入 fetch_row：库行缓冲只到下一条 fetch 有效（会 UAF）
        madb_raise_db(api, vm, "ProgrammingError", "fetch_row() is not allowed during an active connection operation");
        return PYL_UNDEF;
    }
    MadbActiveGuard active(*r->conn);
    if (!r->res)
        return PYL_NONE;
    row = g_ma.fetch_row(r->res.get());
    if (!row) {
        unsigned int e;
        char msg[512], ss[16];
        capture_err(r->conn->db.get(), &e, msg, sizeof msg, ss, sizeof ss);
        madb_res_release(r);
        r->eof = 1;
        if (e) {
            madb_raise_errno(api, vm, e, ss, msg);
            return PYL_UNDEF;
        }
        return PYL_NONE;
    }
    ctx.row = row;
    ctx.lengths = g_ma.fetch_lengths(r->res.get());
    if (!ctx.lengths) {
        madb_raise_db(api, vm, "OperationalError", "mysql_fetch_lengths failed");
        return PYL_UNDEF;
    }
    // 行构造期脚本构造器（Decimal/日期类）可重入：守卫期间借 clear_pending/close 保护行缓冲
    r->conn->in_fetch++;
    out = madb_build_row(api, vm, r->fields.get(), r->nfields, text_col, &ctx, rowtype, named_cls, perr);
    r->conn->in_fetch--;
    return out;
}

// fetch_row(rowtype, named_cls)
static pyl_value res_fetch_row(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbRes *r = (MadbRes *)user;
    pyl_value err = PYL_NONE, out;
    MADB_UNUSED(ab, nargs, kw);
    out = res_fetch_one(api, vm, r, madb_rowtype_arg(api, vm, nargs, 0), nargs >= 2 ? api->arg(vm, 1) : PYL_NONE, &err);
    if (out == PYL_UNDEF) {
        // 直接 raise 的分支已登记 pending；此时 err 仍是 NONE，不能再 raise_value(None) 覆盖真实错误。
        if (!api->pending(vm)) {
            if (err != PYL_NONE)
                api->raise_value(vm, err);
            else
                madb_raise_db(api, vm, "OperationalError", "fetch_row failed");
        }
        return PYL_UNDEF;
    }
    return out;
}

// fetch_rows(n, rowtype, named_cls)：n <= 0 取全部
static pyl_value res_fetch_rows(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbRes *r = (MadbRes *)user;
    int ok = 0;
    int64_t n = -1;
    int rowtype;
    pyl_value named_cls, list, err = PYL_NONE;
    (void)ab;
    (void)kw;
    if (nargs >= 1)
        n = api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok)
        n = -1;
    rowtype = madb_rowtype_arg(api, vm, nargs, 1);
    named_cls = nargs >= 3 ? api->arg(vm, 2) : PYL_NONE;
    list = (n > 0) ? api->new_list_n(vm, (size_t)(n < 4096 ? n : 4096)) : api->new_list(vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    uint32_t mk = api->temp_mark(vm); // 每行结束释放该行的临时句柄（list 在水位之前）
    int64_t nrow = 0;
    uint64_t gen0 = r->gen;
    while (n < 0 || n > 0) {
        pyl_value row = res_fetch_one(api, vm, r, rowtype, named_cls, &err);
        if (row == PYL_NONE)
            break;
        if (row == PYL_UNDEF) {
            if (!api->pending(vm)) {
                if (err != PYL_NONE)
                    api->raise_value(vm, err);
                else
                    madb_raise_db(api, vm, "OperationalError", "fetch_rows failed");
            }
            return PYL_UNDEF;
        }
        // list_push 只扩容不产 safepoint；row 从返回到入表之间没有 GC 点，无需逐行挂根。
        if (api->list_push(vm, list, row) != 0)
            return PYL_UNDEF;
        api->temp_release(vm, mk);
        if ((++nrow & 1023) == 0) {
            api->gc_poll(vm);
            if (r->gen != gen0 || !r->res || !r->conn || r->conn->closed) {
                madb_raise_db(api, vm, "ProgrammingError", "result changed during fetch_rows()");
                return PYL_UNDEF;
            }
        }
        if (n > 0)
            n--;
    }
    return list;
}

// ---- 状态与元数据 ----

#define RES_GETTER(fn, body)                                                                                           \
    static pyl_value fn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {            \
        MadbRes *r = (MadbRes *)user;                                                                                  \
        (void)api;                                                                                                     \
        (void)vm;                                                                                                      \
        (void)ab;                                                                                                      \
        (void)nargs;                                                                                                   \
        (void)kw;                                                                                                      \
        body;                                                                                                          \
    }

RES_GETTER(res_field_count, return api->new_int(vm, r->nfields))
// 影响行数按有符号返回：无影响行数的语句（如 SELECT）库给 (unsigned long long)-1 → -1
RES_GETTER(res_affected_rows, return api->new_int(vm, (int64_t)r->affected))
RES_GETTER(res_insert_id, return api->new_int_u64(vm, r->insert_id))
RES_GETTER(res_warning_count, return api->new_int(vm, r->warnings))
RES_GETTER(res_server_status, return api->new_int(vm, r->server_status))
RES_GETTER(res_info, return r->info ? api->new_str(vm, r->info.get(), strlen(r->info.get())) : PYL_NONE)
RES_GETTER(res_description, return madb_description(api, vm, r->fields.get(), r->nfields, madb_mbmaxlen(r->conn)))
RES_GETTER(res_metadata, return madb_metadata(api, vm, r->fields.get(), r->nfields))
RES_GETTER(res_more_results,
           return (r->conn->db && !r->conn->closed && g_ma.more_results(r->conn->db.get())) ? PYL_TRUE : PYL_FALSE)

// next_result() → True 取到下一个结果集 / False 没有更多。连接上的告警数等随之刷新。
static pyl_value res_next_result(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbRes *r = (MadbRes *)user;
    int rc;
    MADB_UNUSED(ab, nargs, kw);
    if (!r->conn->db || r->conn->closed) {
        madb_raise_db(api, vm, "ProgrammingError", "Connection not open");
        return PYL_UNDEF;
    }
    if (r->conn->in_fetch || r->conn->active) {
        madb_raise_db(api, vm, "ProgrammingError",
                      "next_result() is not allowed during an active connection operation");
        return PYL_UNDEF;
    }
    MadbActiveGuard active(*r->conn);
    if (!g_ma.more_results(r->conn->db.get()))
        return PYL_FALSE;
    madb_res_release(r); // 上一个结果集（非缓冲的先读尽，连接才回到可收包状态）
    rc = g_ma.next_result(r->conn->db.get());
    if (rc == -1)
        return PYL_FALSE;
    if (rc != 0) {
        madb_raise_err(api, vm, r->conn->db.get(), NULL);
        return PYL_UNDEF;
    }
    snapshot_conn(r);
    if (!res_load_fields(r)) {
        // 先抓错误：res_load_fields 内部的 release 可能改写连接错误区
        unsigned int e;
        char msg[512], ss[16];
        capture_err(r->conn->db.get(), &e, msg, sizeof msg, ss, sizeof ss);
        if (e) {
            madb_raise_errno(api, vm, e, ss, msg);
            return PYL_UNDEF;
        }
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    return PYL_TRUE;
}

// close()：释放当前结果集，并丢弃同一批语句的后续结果集（连接回到可发命令状态）
static pyl_value res_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbRes *r = (MadbRes *)user;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (r->conn->in_fetch || r->conn->active) {
        madb_raise_db(api, vm, "ProgrammingError", "result cannot be closed during an active connection operation");
        return PYL_UNDEF;
    }
    MadbActiveGuard active(*r->conn);
    if (r->conn->db && !r->conn->closed) {
        madb_res_release(r);
        madb_conn_drain_more(r->conn);
    }
    return PYL_NONE;
}

// GC free 钩子：不触碰 VM，全部回收在 ~MadbRes
static void res_free(void *self) { delete static_cast<MadbRes *>(self); }

static pyl_value res_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (!strcmp(name, "fetch_row"))
        return api->new_function(vm, res_fetch_row, self);
    if (!strcmp(name, "fetch_rows"))
        return api->new_function(vm, res_fetch_rows, self);
    if (!strcmp(name, "field_count"))
        return api->new_function(vm, res_field_count, self);
    if (!strcmp(name, "affected_rows"))
        return api->new_function(vm, res_affected_rows, self);
    if (!strcmp(name, "insert_id"))
        return api->new_function(vm, res_insert_id, self);
    if (!strcmp(name, "warning_count"))
        return api->new_function(vm, res_warning_count, self);
    if (!strcmp(name, "server_status"))
        return api->new_function(vm, res_server_status, self);
    if (!strcmp(name, "info"))
        return api->new_function(vm, res_info, self);
    if (!strcmp(name, "description"))
        return api->new_function(vm, res_description, self);
    if (!strcmp(name, "metadata"))
        return api->new_function(vm, res_metadata, self);
    if (!strcmp(name, "more_results"))
        return api->new_function(vm, res_more_results, self);
    if (!strcmp(name, "next_result"))
        return api->new_function(vm, res_next_result, self);
    if (!strcmp(name, "close"))
        return api->new_function(vm, res_close, self);
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks MADB_RES_HOOKS = {sizeof(pyl_obj_hooks), "mariadb.result", res_getattr, NULL, res_free};

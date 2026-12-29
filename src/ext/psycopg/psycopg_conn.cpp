// psycopg_conn.cpp — 外置 _psycopg.pil：PGconn 对象（libpq 连接句柄）
// ============================================================================
// 设计见 docs/psycopg驱动设计.md；分工见 psycopg_internal.h。契约对照上游 pq.abc.PGconn。
//
// 值语义：文本一律 bytes（解码在上层做）；"没有数据"返回 None；整数即 libpq 的 int。
// 已 finish() 的连接：只读事实照常返回，取上游 FinishedPGconn 的那组值（status → BAD、
// transaction_status → UNKNOWN、error_message → b"" ……）；操作类方法抛 OperationalError
// ("the connection is closed")；finish() 本身为空操作。
//
// 通知/警告（NOTICE、WARNING 等）：libpq 的回调里只把消息与 18 个诊断字段拷进连接的 C 队列；
// 处理器 notice_handler 在 libpq 调用返回后由本层调用，处理器异常吞掉（同上游）。对脚本可见
// 的顺序因此与上游一致：处理器先于本次调用的返回值。
//
// 留给脚本层的（在插件类型上覆盖/补充）：connect/connect_start/ping（classmethod）、
// get_error_message、_encoding、trace 族；get_copy_data 的 bytes 与 take_notify 的三元组由
// 脚本层分别包成 memoryview 与 PGnotify 命名元组。
// ============================================================================

#include "psycopg_internal.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG_CLOSED_MSG "the connection is closed"

// ---------------------------------------------------------------- 通知队列

// C 串副本（malloc，属主）；s 为 NULL 或 OOM → 空属主
static pylua::MallocPtr<char> dup_cstr(const char *s) {
    if (!s)
        return nullptr;
    size_t n = strlen(s);
    pylua::MallocPtr<char> out(static_cast<char *>(malloc(n + 1)));
    if (out)
        memcpy(out.get(), s, n + 1);
    return out;
}

// PQsetNoticeReceiver 的回调：libpq 调用（PQexec / PQconsumeInput / PQgetResult …）处理输入时
// 被调。此处不得触碰 VM，res 只在回调期间有效 → 只做拷贝入队
static void notice_receiver(void *arg, const lpq_result *res) {
    PgConn *c = (PgConn *)arg; // 借用：libpq 回调实参（连接拆除后不会再回调）
    int i;
    // 没有处理器时丢弃（同上游）；连接已拆除时 arg 不会被再次回调，此处只是保险
    if (!c || !c->conn)
        return;
    if (c->notice_handler == PYL_NONE || c->notice_handler == PYL_UNDEF)
        return;
    PgNoticeOwner n(new (std::nothrow) PgNotice());
    if (!n)
        return; // OOM：丢这一条（回调里不能抛）
    n->status = g_pg.result_status(res);
    n->message = dup_cstr(g_pg.result_error_message(res));
    for (i = 0; i < PG_NDIAG; i++)
        n->fields[i] = dup_cstr(g_pg.result_error_field(res, PG_DIAG_CODES[i]));
    PgNotice *raw = n.get(); // 入队后只经裸指针维护尾引用
    if (c->notice_tail)
        c->notice_tail->next = std::move(n);
    else
        c->notice_head = std::move(n);
    c->notice_tail = raw;
    c->notice_count++;
    while (c->notice_count > PG_NOTICE_MAX) { // 保险丝：处理器来不及消费时丢最旧
        PgNotice *old = c->notice_head.get();
        c->notice_head = std::move(old->next); // 最旧一条出队即析构
        c->notice_count--;
    }
    if (!c->notice_head)
        c->notice_tail = nullptr;
}

static void drop_notices(PgConn &c) {
    while (c.notice_head)
        c.notice_head = std::move(c.notice_head->next); // 逐条出队、析构
    c.notice_tail = nullptr;
    c.notice_count = 0;
}

// libpq 调用返回后投递队列里的通知。处理器可以先于本次调用的返回值看到通知。
// 装盒失败（OOM）按"丢弃本条通知"处理（同处理器异常吞掉）：本函数不向外抛 C++ 异常
static void deliver_notices(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c) {
    while (c.notice_head && c.notice_handler != PYL_NONE && c.notice_handler != PYL_UNDEF) {
        PgNoticeOwner n = std::move(c.notice_head); // 脱钩：此后 n 归本次投递所有
        c.notice_head = std::move(n->next);
        c.notice_count--;
        if (!c.notice_head)
            c.notice_tail = nullptr;
        pyl_value args[1];
        int err = 0;
        args[0] = pg_notice_wrap(api, vm, std::move(n)); // 失败：记录已释放、pending 已登记
        if (api->pending(vm))
            break;
        // pcall 入口把 args 压栈成根——处理器执行期间无需额外 pin
        api->pcall(vm, c.notice_handler, args, 1, &err); // 处理器异常吞掉（同上游）
    }
}

// ---------------------------------------------------------------- 盒的建立与释放

// GC 回收钩子：只释放 C 资源，不碰 VM（成员属主析构：PQfinish 断开连接、通知队列整体释放）
static void conn_free(void *self) {
    PgConn *c = (PgConn *)self;
    if (!c)
        return;
    if (c->api) {
        c->api->handle_release(c->vm, c->notice_handler);
        c->api->handle_release(c->vm, c->notify_handler);
    }
    delete c;
}

pyl_value pg_conn_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgConnPtr conn) {
    if (!conn) {
        pg_raise_builtin(api, vm, "MemoryError", "couldn't allocate PGconn");
        return PYL_UNDEF;
    }
    std::unique_ptr<PgConn> c(new (std::nothrow) PgConn()); // 脚本值槽位默认即 None（mark 钩子会枚举）
    if (!c) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory"); // conn 在此析构：PQfinish
        return PYL_UNDEF;
    }
    c->api = api;
    c->vm = vm;
    // 通知接收器的回调实参是盒内 PgConn（堆对象，建盒交接后地址不变）
    g_pg.set_notice_receiver(conn.get(), notice_receiver, c.get());
    c->conn = std::move(conn);
    pyl_value box = PYL_NONE;
    return pylua::new_object_protected(api, vm, &PG_CONN_HOOKS, c, &box) ? PYL_UNDEF : box;
}

// GC 遍历期：只枚举 self 持有的脚本值（禁止分配/VM api）
static void conn_mark(pyl_vm *vm, void *self, pyl_mark_fn cb, void *ud) {
    PgConn *c = (PgConn *)self;
    (void)vm;
    if (!c)
        return;
    if (c->notice_handler != PYL_NONE && c->notice_handler != PYL_UNDEF)
        cb(ud, c->notice_handler);
    if (c->notify_handler != PYL_NONE && c->notify_handler != PYL_UNDEF)
        cb(ud, c->notify_handler);
}

// 搬迁 GC：暴露字段地址，GC 可就地改写（优先于只读 mark）
static void conn_mark_slots(pyl_vm *vm, void *self, pyl_mark_slots_fn cb, void *ud) {
    PgConn *c = (PgConn *)self;
    (void)vm;
    if (!c)
        return;
    cb(ud, &c->notice_handler);
    cb(ud, &c->notify_handler);
}

// ---------------------------------------------------------------- 取值辅助

// 已 finish → OperationalError；登记 pending 并返回 NULL——调用点必须 `if (!c) return ...;`
static PgConn *conn_live(const pyl_ApiV1 *api, pyl_vm *vm, void *self) {
    PgConn *c = (PgConn *)self;
    if (!c || !c->conn) {
        pg_raise_db(api, vm, "OperationalError", PG_CLOSED_MSG);
        return NULL;
    }
    return c;
}

// bytes/str 实参 → C 串副本（属主）；缺省/None/其它类型 → TypeError
static pylua::MallocPtr<unsigned char[]> arg_cstr(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *argname) {
    return pg_bytes_dup(api, vm, pg_arg_or_kw(api, vm, i, argname), argname, NULL);
}

// 只带连接错误消息本身（去掉 "xxx failed:" 前缀的场合）
static void raise_conn_message(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c) {
    char msg[384];
    pg_clean_conn_error(g_pg.error_message(c.conn.get()), msg, sizeof msg);
    pg_raise_db(api, vm, "OperationalError", "%s", msg);
    return;
}

// ---------------------------------------------------------------- 查询调用

// 一次调用的实参副本（C 串、参数编组、类型数组）：全是属主，转换中途出错随 q 析构回收
struct QueryCtx {
    const pyl_ApiV1 *api = nullptr;
    int prepared = 0; // fill_params_cb：1 = 实参是预编译名且没有 param_types
    int rfmt = 0;     // result_format
    pylua::MallocPtr<unsigned char[]> s[3]; // C 串副本
    PgParams p;
    pylua::MallocPtr<lpq_oid[]> types;
    int ntypes = 0;
};

// 形参布局（prepared 为 1 时没有 param_types）：
//   exec_params(command, param_values, param_types=None, param_formats=None, result_format=0)
//   exec_prepared(name, param_values, param_formats=None, result_format=0)
static int fill_params_cb(pyl_vm *vm, void *ud) {
    QueryCtx *q = (QueryCtx *)ud;
    const pyl_ApiV1 *api = q->api;
    int prepared = q->prepared;
    q->s[0] = arg_cstr(api, vm, 0, prepared ? "name" : "command");
    if (api->pending(vm))
        return -1;
    q->rfmt = (int)pg_arg_int(api, vm, pg_arg_or_kw(api, vm, prepared ? 3 : 4, "result_format"), "result_format", 0);
    if (api->pending(vm))
        return -1;
    pg_params_fill(api, vm, pg_arg_or_kw(api, vm, 1, "param_values"),
                   prepared ? PYL_NONE : pg_arg_or_kw(api, vm, 2, "param_types"),
                   pg_arg_or_kw(api, vm, prepared ? 2 : 3, "param_formats"), &q->p);
    if (api->pending(vm))
        return -1;
    return 0;
}

// prepare(name, command, param_types=None) / send_prepare(同名)
static int fill_prepare_cb(pyl_vm *vm, void *ud) {
    QueryCtx *q = (QueryCtx *)ud;
    const pyl_ApiV1 *api = q->api;
    q->s[0] = arg_cstr(api, vm, 0, "name");
    if (api->pending(vm))
        return -1;
    q->s[1] = arg_cstr(api, vm, 1, "command");
    if (api->pending(vm))
        return -1;
    pg_types_fill(api, vm, pg_arg_or_kw(api, vm, 2, "param_types"), q->types, q->ntypes);
    if (api->pending(vm))
        return -1;
    return 0;
}

// encrypt_password(passwd, user, algorithm=None)
static int fill_encrypt_cb(pyl_vm *vm, void *ud) {
    QueryCtx *q = (QueryCtx *)ud;
    const pyl_ApiV1 *api = q->api;
    pyl_value algo = pg_arg_or_kw(api, vm, 2, "algorithm");
    q->s[0] = arg_cstr(api, vm, 0, "passwd");
    if (api->pending(vm))
        return -1;
    q->s[1] = arg_cstr(api, vm, 1, "user");
    if (api->pending(vm))
        return -1;
    q->s[2] = pg_is_absent(algo) ? nullptr : pg_bytes_dup(api, vm, algo, "algorithm", NULL);
    return 0;
}

// change_password(user, passwd)
static int fill_change_pw_cb(pyl_vm *vm, void *ud) {
    QueryCtx *q = (QueryCtx *)ud;
    const pyl_ApiV1 *api = q->api;
    q->s[0] = arg_cstr(api, vm, 0, "user");
    if (api->pending(vm))
        return -1;
    q->s[1] = arg_cstr(api, vm, 1, "passwd");
    if (api->pending(vm))
        return -1;
    return 0;
}

// 同步调用：返回 libpq 结果（属主，调用方接管）；send 调用只置 ok、返回空。失败 → ok = 0
static PgResPtr call_simple(PgConn &c, const char *cmd, int send, int &ok) {
    PgResPtr r;
    ok = send ? g_pg.send_query(c.conn.get(), cmd) : 1;
    if (!send)
        r.reset(g_pg.exec(c.conn.get(), cmd));
    return r;
}

// 捕获连接错误消息：deliver_notices 会跑脚本，处理器重入可发新命令覆盖连接错误区，
// 失败路径必须先抓消息再投递通知（2026-12-09 审核 P2）。
static void capture_conn_error(PgConn &c, char *buf, size_t cap) {
    const char *em = c.conn ? g_pg.error_message(c.conn.get()) : NULL;
    pg_clean_conn_error(em, buf, cap);
}
static void raise_conn_error_captured(const pyl_ApiV1 *api, pyl_vm *vm, const char *what, const char *msg) {
    if (!msg[0]) {
        pg_raise_db(api, vm, "OperationalError", "%s failed", what);
        return;
    }
    pg_raise_db(api, vm, "OperationalError", "%s failed: %s", what, msg);
    return;
}

// 同步调用：返回包好的 PGresult；send 调用：返回 None。失败 → OperationalError
static pyl_value finish_query(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c, PgResPtr r, int ok, int send,
                              const char *what) {
    if (!ok || (!send && !r)) {
        char emsg[384];
        capture_conn_error(c, emsg, sizeof emsg);
        deliver_notices(api, vm, c);
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_conn_error_captured(api, vm, what, emsg);
        return PYL_UNDEF;
    }
    // 先投递通知（可跑脚本、可 GC），再包 PGresult 盒：盒从创建到返回之间无 GC 点
    deliver_notices(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return send ? PYL_NONE : pg_result_wrap(api, vm, std::move(r));
}

// exec_(command) / send_query(command)
static pyl_value run_simple(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c, int send) {
    pylua::MallocPtr<unsigned char[]> cmd = arg_cstr(api, vm, 0, "command");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, &c))
        return PYL_UNDEF;
    int ok = 1;
    PgResPtr r = call_simple(c, (const char *)cmd.get(), send, ok);
    return finish_query(api, vm, c, std::move(r), ok, send, send ? "sending query" : "executing query");
}

// exec_params / send_query_params / exec_prepared / send_query_prepared
static pyl_value run_params(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c, int prepared, int send) {
    QueryCtx q;
    int ok = 1;
    const char *what;
    q.api = api;
    q.prepared = prepared;
    pg_guard(api, vm, fill_params_cb, &q);
    if (api->pending(vm))
        return PYL_UNDEF;
    // 参数转换回调可重入 close()：libpq 调用前重验连接仍有效。
    if (!conn_live(api, vm, &c))
        return PYL_UNDEF;
    lpq_conn *conn = c.conn.get();
    const char *cmd = (const char *)q.s[0].get();
    PgResPtr r;
    if (send) {
        ok = prepared ? g_pg.send_query_prepared(conn, cmd, q.p.n, (const char *const *)q.p.values.get(),
                                                 q.p.lengths.get(), q.p.formats.get(), q.rfmt)
                      : g_pg.send_query_params(conn, cmd, q.p.n, q.p.types.get(), (const char *const *)q.p.values.get(),
                                               q.p.lengths.get(), q.p.formats.get(), q.rfmt);
        what = prepared ? "sending prepared query" : "sending query and params";
    } else {
        r.reset(prepared ? g_pg.exec_prepared(conn, cmd, q.p.n, (const char *const *)q.p.values.get(),
                                              q.p.lengths.get(), q.p.formats.get(), q.rfmt)
                         : g_pg.exec_params(conn, cmd, q.p.n, q.p.types.get(), (const char *const *)q.p.values.get(),
                                            q.p.lengths.get(), q.p.formats.get(), q.rfmt));
        what = prepared ? "executing prepared query" : "executing query";
    }
    return finish_query(api, vm, c, std::move(r), ok, send, what);
}

// prepare / send_prepare
static pyl_value run_prepare(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c, int send) {
    QueryCtx q;
    int ok = 1;
    q.api = api;
    pg_guard(api, vm, fill_prepare_cb, &q);
    if (api->pending(vm))
        return PYL_UNDEF;
    // 参数转换回调（含 gc_poll）可重入 close()/终结器：libpq 调用前重验连接仍有效。
    if (!conn_live(api, vm, &c))
        return PYL_UNDEF;
    lpq_conn *conn = c.conn.get();
    const char *name = (const char *)q.s[0].get();
    const char *query = (const char *)q.s[1].get();
    PgResPtr r;
    if (send)
        ok = g_pg.send_prepare(conn, name, query, q.ntypes, q.types.get());
    else
        r.reset(g_pg.prepare(conn, name, query, q.ntypes, q.types.get()));
    return finish_query(api, vm, c, std::move(r), ok, send, send ? "sending query and params" : "preparing query");
}

// describe/close 的同步与 send 版：实参只有一个名字
typedef lpq_result *(*named_res_fn)(lpq_conn *, const char *);
typedef int (*named_int_fn)(lpq_conn *, const char *);

static pyl_value run_named_result(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c, named_res_fn fn, const char *what) {
    pylua::MallocPtr<unsigned char[]> name = arg_cstr(api, vm, 0, "name");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, &c))
        return PYL_UNDEF;
    return finish_query(api, vm, c, PgResPtr(fn(c.conn.get(), (const char *)name.get())), 1, 0, what);
}

static pyl_value run_named_send(const pyl_ApiV1 *api, pyl_vm *vm, PgConn &c, named_int_fn fn, const char *what) {
    pylua::MallocPtr<unsigned char[]> name = arg_cstr(api, vm, 0, "name");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, &c))
        return PYL_UNDEF;
    int ok = fn(c.conn.get(), (const char *)name.get());
    return finish_query(api, vm, c, nullptr, ok, 1, what);
}

// ---------------------------------------------------------------- 方法：连接与状态

static pyl_value conn_connect_poll(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int r;
    PG_UNUSED(ab, nargs, kw);
    r = g_pg.connect_poll(c->conn.get());
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)r);
}

static pyl_value conn_finish(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = (PgConn *)user;
    PG_UNUSED(ab, nargs, kw);
    if (c && c->conn) {
        c->conn.reset(); // PQfinish：引用归零即断开
        drop_notices(*c);
        // 回调槽是持久句柄（ABI 根）：显式 finish 后必须释放，否则 处理器↔连接 的
        // 根循环让两者都不可回收（conn_free 永远等不到）。
        if (c->api) {
            c->api->handle_release(c->vm, c->notice_handler);
            c->api->handle_release(c->vm, c->notify_handler);
        }
        c->notice_handler = PYL_NONE;
        c->notify_handler = PYL_NONE;
    }
    return PYL_NONE;
}

// 已 finish → 空列表（同上游 FinishedPGconn.info）
static pyl_value conn_info(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = (PgConn *)user;
    PG_UNUSED(ab, nargs, kw);
    if (!c || !c->conn)
        return api->new_list(vm);
    PgConninfoPtr opts(g_pg.conninfo(c->conn.get()));
    if (!opts) {
        pg_raise_builtin(api, vm, "MemoryError", "couldn't allocate connection info");
        return PYL_UNDEF;
    }
    return pg_conninfo_list(api, vm, std::move(opts), nullptr);
}

static pyl_value conn_reset(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    g_pg.reset(c->conn.get());
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return PYL_NONE;
}

static pyl_value conn_reset_start(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    if (!g_pg.reset_start(c->conn.get())) {
        pg_raise_db(api, vm, "OperationalError", "couldn't reset connection");
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_reset_poll(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int r;
    PG_UNUSED(ab, nargs, kw);
    r = g_pg.reset_poll(c->conn.get());
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)r);
}

static pyl_value conn_parameter_status(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                       void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    pylua::MallocPtr<unsigned char[]> name = arg_cstr(api, vm, 0, "name");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, c))
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    return pg_cstr_bytes(api, vm, g_pg.parameter_status(c->conn.get(), (const char *)name.get()));
}

// ---------------------------------------------------------------- 方法：查询

static pyl_value conn_exec_(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_simple(api, vm, *c, 0);
}

static pyl_value conn_send_query(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_simple(api, vm, *c, 1);
}

static pyl_value conn_exec_params(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_params(api, vm, *c, 0, 0);
}

static pyl_value conn_send_query_params(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_params(api, vm, *c, 0, 1);
}

static pyl_value conn_prepare(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_prepare(api, vm, *c, 0);
}

static pyl_value conn_send_prepare(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_prepare(api, vm, *c, 1);
}

static pyl_value conn_exec_prepared(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_params(api, vm, *c, 1, 0);
}

static pyl_value conn_send_query_prepared(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                          void *user) {
    PG_UNUSED(ab, nargs, kw);
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    return run_params(api, vm, *c, 1, 1);
}

// describe_prepared / describe_portal / close_prepared / close_portal
#define CONN_NAMED_RESULT(fn_name, ver, field, what)                                                                   \
    static pyl_value fn_name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {       \
        PgConn *c = conn_live(api, vm, user);                                                                          \
        if (!c)                                                                                                        \
            return PYL_UNDEF;                                                                                          \
        PG_UNUSED(ab, nargs, kw);                                                                                      \
        PG_REQUIRE(field, ver, what);                                                                                  \
        return run_named_result(api, vm, *c, g_pg.field, what);                                                         \
    }

#define CONN_NAMED_SEND(fn_name, ver, field, what)                                                                     \
    static pyl_value fn_name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {       \
        PgConn *c = conn_live(api, vm, user);                                                                          \
        if (!c)                                                                                                        \
            return PYL_UNDEF;                                                                                          \
        PG_UNUSED(ab, nargs, kw);                                                                                      \
        PG_REQUIRE(field, ver, what);                                                                                  \
        return run_named_send(api, vm, *c, g_pg.field, what);                                                           \
    }

// what 是动作名（"executing query"）：pg_raise_conn_error 补成 "executing query failed: <消息>"
CONN_NAMED_RESULT(conn_describe_prepared, 0, describe_prepared, "describe prepared")
CONN_NAMED_RESULT(conn_describe_portal, 0, describe_portal, "describe portal")
CONN_NAMED_RESULT(conn_close_prepared, 170000, close_prepared, "close prepared")
CONN_NAMED_RESULT(conn_close_portal, 170000, close_portal, "close portal")
CONN_NAMED_SEND(conn_send_describe_prepared, 0, send_describe_prepared, "sending describe prepared")
CONN_NAMED_SEND(conn_send_describe_portal, 0, send_describe_portal, "sending describe portal")
CONN_NAMED_SEND(conn_send_close_prepared, 170000, send_close_prepared, "sending close prepared")
CONN_NAMED_SEND(conn_send_close_portal, 170000, send_close_portal, "sending close portal")

static pyl_value conn_get_result(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PgResPtr r(g_pg.get_result(c->conn.get()));
    if (!r) {
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        return PYL_NONE;
    }
    {
        // 同 finish_query：先投递通知（可 GC），再包盒
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        return pg_result_wrap(api, vm, std::move(r));
    }
}

static pyl_value conn_consume_input(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int ok;
    char emsg[384];
    PG_UNUSED(ab, nargs, kw);
    ok = g_pg.consume_input(c->conn.get());
    if (ok != 1)
        capture_conn_error(*c, emsg, sizeof emsg);
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (ok != 1) {
        raise_conn_error_captured(api, vm, "consuming input", emsg);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_is_busy(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int r;
    PG_UNUSED(ab, nargs, kw);
    r = g_pg.is_busy(c->conn.get()); // 内部会消费输入，可能产生通知
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)r);
}

static pyl_value conn_flush(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int rv;
    PG_UNUSED(ab, nargs, kw);
    rv = g_pg.flush(c->conn.get());
    if (rv < 0) {
        pg_raise_conn_error(api, vm, c->conn.get(), "flushing");
        return PYL_UNDEF;
    }
    return api->new_int(vm, (int64_t)rv);
}

static pyl_value conn_set_single_row_mode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                          void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    if (!g_pg.set_single_row_mode(c->conn.get())) {
        pg_raise_db(api, vm, "OperationalError", "setting single row mode failed");
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_set_chunked_rows_mode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                            void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int64_t size = pg_req_int(api, vm, 0, "size");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, c))
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(set_chunked_rows_mode, 170000, "PQsetChunkedRowsMode");
    if (!g_pg.set_chunked_rows_mode(c->conn.get(), (int)size)) {
        pg_raise_db(api, vm, "OperationalError", "setting chunked rows mode failed");
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

// ---------------------------------------------------------------- 方法：取消

static pyl_value conn_cancel_conn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(cancel_create, 170000, "PQcancelCreate");
    PgCancelConnPtr cc(g_pg.cancel_create(c->conn.get()));
    if (!cc) {
        pg_raise_db(api, vm, "OperationalError", "couldn't create cancelConn object");
        return PYL_UNDEF;
    }
    return pg_cancel_conn_wrap(api, vm, std::move(cc));
}

static pyl_value conn_get_cancel(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PgCancelPtr cancel(g_pg.get_cancel(c->conn.get()));
    if (!cancel) {
        pg_raise_db(api, vm, "OperationalError", "couldn't create cancel object");
        return PYL_UNDEF;
    }
    return pg_cancel_wrap(api, vm, std::move(cancel));
}

// ---------------------------------------------------------------- 方法：通知与 COPY

// 取一条 NOTIFY：(relname bytes, be_pid int, extra bytes) 或 None。脚本层包成 PGnotify
static pyl_value conn_take_notify(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PgMemPtr<lpq_notify> n(g_pg.notifies(c->conn.get())); // libpq 分配：PQfreemem 释放
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!n)
        return PYL_NONE;
    {
        // 建值期间的 new_bytes/new_tuple 非抛出（OOM 只登记 pending）；n 在作用域出口释放
        pyl_value items[3];
        items[0] = pg_cstr_bytes(api, vm, n->relname);
        items[1] = api->new_int(vm, (int64_t)n->be_pid);
        items[2] = pg_cstr_bytes(api, vm, n->extra);
        return api->new_tuple(vm, items, 3);
    }
}

static pyl_value conn_put_copy_data(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    size_t n = 0;
    const void *p;
    int rv;
    static const char empty[1] = {0};
    PG_UNUSED(ab, nargs, kw);
    p = pg_buffer_ptr(api, vm, pg_arg_or_kw(api, vm, 0, "buffer"), "buffer", &n);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (n > (size_t)INT_MAX) {
        pg_raise_builtin(api, vm, "ValueError", "buffer too large");
        return PYL_UNDEF;
    }
    if (!conn_live(api, vm, c))
        return PYL_UNDEF;
    rv = g_pg.put_copy_data(c->conn.get(), p ? (const char *)p : empty, (int)n);
    if (rv < 0) {
        char emsg[384];
        capture_conn_error(*c, emsg, sizeof emsg);
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_conn_error_captured(api, vm, "sending copy data", emsg);
        return PYL_UNDEF;
    }
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)rv);
}

static pyl_value conn_put_copy_end(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    pyl_value err_v = pg_arg_or_kw(api, vm, 0, "error");
    pylua::MallocPtr<unsigned char[]> err; // 缺省/None → 空（服务端正常结束）
    int rv;
    PG_UNUSED(ab, nargs, kw);
    if (!pg_is_absent(err_v)) {
        err = pg_bytes_dup(api, vm, err_v, "error", NULL);
        if (api->pending(vm))
            return PYL_UNDEF;
    }
    if (!conn_live(api, vm, c))
        return PYL_UNDEF;
    rv = g_pg.put_copy_end(c->conn.get(), (const char *)err.get());
    if (rv < 0) {
        char emsg[384];
        capture_conn_error(*c, emsg, sizeof emsg);
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_conn_error_captured(api, vm, "sending copy end", emsg);
        return PYL_UNDEF;
    }
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)rv);
}

// → (nbytes, data)：nbytes 为 -1 表示 COPY 结束（data 为 b""）。脚本层把 data 包成 memoryview
static pyl_value conn_get_copy_data(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    char *buffer = NULL; // libpq 出参：nbytes > 0 时归调用方（PQfreemem 释放），调用后立即交给属主
    pyl_value items[2];
    int nbytes;
    int async_;
    PG_UNUSED(ab, nargs, kw);
    async_ = (int)pg_arg_int(api, vm, pg_arg_or_kw(api, vm, 0, "async_"), "async_", 0);
    if (api->pending(vm))
        return PYL_UNDEF;
    nbytes = g_pg.get_copy_data(c->conn.get(), &buffer, async_);
    PgMemPtr<char> buf_owner(buffer);
    if (nbytes == -2) {
        char emsg[384];
        capture_conn_error(*c, emsg, sizeof emsg);
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_conn_error_captured(api, vm, "receiving copy data", emsg);
        return PYL_UNDEF;
    }
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    items[0] = api->new_int(vm, (int64_t)nbytes);
    items[1] = (nbytes > 0 && buffer) ? api->new_bytes(vm, buffer, (size_t)nbytes) : api->new_bytes(vm, "", 0);
    return api->new_tuple(vm, items, 2);
}

// ---------------------------------------------------------------- 方法：pipeline、口令、杂项

// 上游四个 pipeline 入口都是"失败即抛、成功返回 None"
static pyl_value conn_enter_pipeline_mode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                          void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(enter_pipeline_mode, 140000, "PQenterPipelineMode");
    if (g_pg.enter_pipeline_mode(c->conn.get()) != 1) {
        pg_raise_db(api, vm, "OperationalError", "failed to enter pipeline mode");
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_exit_pipeline_mode(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(exit_pipeline_mode, 140000, "PQexitPipelineMode");
    if (g_pg.exit_pipeline_mode(c->conn.get()) != 1) {
        raise_conn_message(api, vm, *c);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_pipeline_sync(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int rv;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(pipeline_sync, 140000, "PQpipelineSync");
    rv = g_pg.pipeline_sync(c->conn.get());
    if (rv == 0) {
        pg_raise_db(api, vm, "OperationalError", "connection not in pipeline mode");
        return PYL_UNDEF;
    }
    if (rv != 1) {
        pg_raise_db(api, vm, "OperationalError", "failed to sync pipeline");
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value conn_send_flush_request(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                         void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int rv;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(send_flush_request, 140000, "PQsendFlushRequest");
    rv = g_pg.send_flush_request(c->conn.get());
    if (rv == 0) {
        char emsg[384];
        capture_conn_error(*c, emsg, sizeof emsg);
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_conn_error_captured(api, vm, "flush request", emsg);
        return PYL_UNDEF;
    }
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return PYL_NONE;
}

static pyl_value conn_encrypt_password(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                       void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    QueryCtx q;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(encrypt_password_conn, 100000, "PQencryptPasswordConn");
    q.api = api;
    pg_guard(api, vm, fill_encrypt_cb, &q);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, c))
        return PYL_UNDEF;
    PgMemPtr<char> out(g_pg.encrypt_password_conn(c->conn.get(), (const char *)q.s[0].get(),
                                                  (const char *)q.s[1].get(), (const char *)q.s[2].get()));
    if (!out) {
        char emsg[384];
        capture_conn_error(*c, emsg, sizeof emsg);
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_conn_error_captured(api, vm, "password encryption", emsg);
        return PYL_UNDEF;
    }
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    size_t len = strlen(out.get());
    return pg_take_buffer(api, vm, std::move(out), len);
}

// 上游不 PQclear 这里得到的 PGresult（泄漏）；本层用完即清
static pyl_value conn_change_password(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                      void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    QueryCtx q;
    PG_UNUSED(ab, nargs, kw);
    PG_REQUIRE(change_password, 170000, "PQchangePassword");
    q.api = api;
    pg_guard(api, vm, fill_change_pw_cb, &q);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, c))
        return PYL_UNDEF;
    PgResPtr r(g_pg.change_password(c->conn.get(), (const char *)q.s[0].get(), (const char *)q.s[1].get()));
    int ok = r && g_pg.result_status(r.get()) == LPQ_PGRES_COMMAND_OK;
    r.reset(); // 用完即清
    if (!ok) {
        char emsg[384];
        capture_conn_error(*c, emsg, sizeof emsg);
        deliver_notices(api, vm, *c);
        if (api->pending(vm))
            return PYL_UNDEF;
        raise_conn_error_captured(api, vm, "change password command", emsg);
        return PYL_UNDEF;
    }
    deliver_notices(api, vm, *c);
    if (api->pending(vm))
        return PYL_UNDEF;
    return PYL_NONE;
}

static pyl_value conn_make_empty_result(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                        void *user) {
    PgConn *c = conn_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int64_t status = pg_req_int(api, vm, 0, "exec_status");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!conn_live(api, vm, c))
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    PgResPtr r(g_pg.make_empty_result(c->conn.get(), (lpq_exec_status)status));
    if (!r) {
        pg_raise_builtin(api, vm, "MemoryError", "couldn't allocate empty PGresult");
        return PYL_UNDEF;
    }
    return pg_result_wrap(api, vm, std::move(r));
}

// ---------------------------------------------------------------- 方法：转义（带连接）

#define CONN_ESCAPE(fn_name, impl)                                                                                     \
    static pyl_value fn_name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {       \
        PgConn *c = conn_live(api, vm, user);                                                                          \
        if (!c)                                                                                                        \
            return PYL_UNDEF;                                                                                          \
        PG_UNUSED(ab, nargs, kw);                                                                                      \
        return impl(api, vm, c->conn.get(), pg_arg_or_kw(api, vm, 0, "data"));                                         \
    }

CONN_ESCAPE(conn_escape_literal, pg_escape_literal)
CONN_ESCAPE(conn_escape_identifier, pg_escape_identifier)
CONN_ESCAPE(conn_escape_string, pg_escape_string)
CONN_ESCAPE(conn_escape_bytea, pg_escape_bytea)

// 上游 Escaping.unescape_bytea：传了连接则连接必须有效，但转义本身不用连接
static pyl_value conn_unescape_bytea(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    conn_live(api, vm, user);
    if (api->pending(vm))
        return PYL_UNDEF;
    return pg_unescape_bytea(api, vm, pg_arg_or_kw(api, vm, 0, "data"));
}

static pyl_value conn_not_supported(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    (void)user;
    pg_raise_db(api, vm, "NotSupportedError", "libpq tracing is not supported by this driver");
    return PYL_UNDEF;
}

// ---------------------------------------------------------------- 属性写入

// 返回 0 = 已处理；其它 = AttributeError
static int conn_setattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, pyl_value v) {
    PgConn *c = (PgConn *)self;
    if (!c)
        return 1;
    if (!strcmp(name, "notice_handler") || !strcmp(name, "notify_handler")) {
        pyl_value *slot = strcmp(name, "notice_handler") == 0 ? &c->notice_handler : &c->notify_handler;
        // 交接值是临时句柄：先就地升级为持久句柄（OOM 时 *slot 仍是旧值，不会半替换），
        // 再替换并释放旧槽。旧顺序（先 release 再 retain）在 retain 抛 OOM 时会丢句柄。
        pyl_value nh = pg_is_absent(v) ? PYL_NONE : v;
        int hr = api->handle_retain_slot(vm, &nh); // 非句柄/已是持久句柄时原样返回
        if (hr < 0 || api->pending(vm))
            return -1;
        api->handle_release(vm, *slot);
        *slot = nh;
        return 0;
    }
    if (!strcmp(name, "nonblocking")) {
        int64_t arg;
        conn_live(api, vm, c);
        if (api->pending(vm))
            return -1;
        arg = pg_arg_int(api, vm, v, "nonblocking", 0);
        if (api->pending(vm))
            return -1;
        if (g_pg.setnonblocking(c->conn.get(), arg ? 1 : 0) < 0) {
            pg_raise_conn_error(api, vm, c->conn.get(), "setting nonblocking");
            return -1;
        }
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------- 属性读取与分发

// ConnStatus 名（与 pq.ConnStatus 同序）
static const char *const CONN_STATUS_NAMES[] = {
    "OK",           "BAD",           "STARTED",   "MADE",           "AWAITING_RESPONSE", "AUTH_OK",
    "SETENV",       "SSL_STARTUP",   "NEEDED",    "CHECK_WRITABLE", "CONSUME",           "GSS_STARTUP",
    "CHECK_TARGET", "CHECK_STANDBY", "ALLOCATED", "AUTHENTICATING"};

static pyl_value conn_repr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    char buf[160], tmp[48];
    const char *label;
    PgConn *c = (PgConn *)self;
    int st = 0;
    (void)err;
    if (!c || !c->conn) {
        label = "BAD";
    } else {
        st = (int)g_pg.status(c->conn.get());
        if (st >= 0 && st < (int)(sizeof CONN_STATUS_NAMES / sizeof CONN_STATUS_NAMES[0]))
            label = CONN_STATUS_NAMES[st];
        else {
            snprintf(tmp, sizeof tmp, "status=%d (unknown)", st);
            label = tmp;
        }
    }
    snprintf(buf, sizeof buf, "<%sPGconn [%s] at 0x%llx>", PG_TYPE_PREFIX, label,
             (unsigned long long)(uintptr_t)(void *)c);
    return api->new_str(vm, buf, strlen(buf));
}

static pyl_value conn_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    PgConn *c = (PgConn *)self;
    int live = c && c->conn;
    lpq_conn *conn = live ? c->conn.get() : NULL; // 借用：已 finish 时为 NULL（只读事实按 FinishedPGconn 取值）
    size_t nlen = strlen(name); // 长度预过滤：75 项线性 strcmp 先比长度
#define CONN_METHOD(n, fn)                                                                                             \
    do {                                                                                                               \
        if ((nlen == sizeof(n) - 1 && !memcmp(name, n, sizeof(n) - 1)))                                                \
            return api->new_function(vm, fn, self);                                                                    \
    } while (0)
#define CONN_BYTES(n, libfn)                                                                                           \
    do {                                                                                                               \
        if ((nlen == sizeof(n) - 1 && !memcmp(name, n, sizeof(n) - 1)))                                                \
            return live ? pg_cstr_bytes(api, vm, g_pg.libfn(conn)) : api->new_bytes(vm, "", 0);                        \
    } while (0)

    CONN_METHOD("connect_poll", conn_connect_poll);
    CONN_METHOD("finish", conn_finish);
    CONN_METHOD("info", conn_info);
    CONN_METHOD("info_raw", conn_info); // 脚本层把 info 包成属性（上游 pq.PGconn.info 是属性）
    CONN_METHOD("reset", conn_reset);
    CONN_METHOD("reset_start", conn_reset_start);
    CONN_METHOD("reset_poll", conn_reset_poll);
    CONN_METHOD("parameter_status", conn_parameter_status);
    CONN_METHOD("exec_", conn_exec_);
    CONN_METHOD("send_query", conn_send_query);
    CONN_METHOD("exec_params", conn_exec_params);
    CONN_METHOD("send_query_params", conn_send_query_params);
    CONN_METHOD("send_prepare", conn_send_prepare);
    CONN_METHOD("send_query_prepared", conn_send_query_prepared);
    CONN_METHOD("prepare", conn_prepare);
    CONN_METHOD("exec_prepared", conn_exec_prepared);
    CONN_METHOD("describe_prepared", conn_describe_prepared);
    CONN_METHOD("send_describe_prepared", conn_send_describe_prepared);
    CONN_METHOD("describe_portal", conn_describe_portal);
    CONN_METHOD("send_describe_portal", conn_send_describe_portal);
    CONN_METHOD("close_prepared", conn_close_prepared);
    CONN_METHOD("send_close_prepared", conn_send_close_prepared);
    CONN_METHOD("close_portal", conn_close_portal);
    CONN_METHOD("send_close_portal", conn_send_close_portal);
    CONN_METHOD("get_result", conn_get_result);
    CONN_METHOD("consume_input", conn_consume_input);
    CONN_METHOD("is_busy", conn_is_busy);
    CONN_METHOD("flush", conn_flush);
    CONN_METHOD("set_single_row_mode", conn_set_single_row_mode);
    CONN_METHOD("set_chunked_rows_mode", conn_set_chunked_rows_mode);
    CONN_METHOD("cancel_conn", conn_cancel_conn);
    CONN_METHOD("get_cancel", conn_get_cancel);
    CONN_METHOD("take_notify", conn_take_notify);
    CONN_METHOD("notifies", conn_take_notify); // 脚本层覆盖为返回 PGnotify 命名元组
    CONN_METHOD("put_copy_data", conn_put_copy_data);
    CONN_METHOD("put_copy_end", conn_put_copy_end);
    CONN_METHOD("get_copy_data", conn_get_copy_data); // 脚本层覆盖为 memoryview
    CONN_METHOD("get_copy_data_raw", conn_get_copy_data); // 脚本层覆盖后经此名调原生实现
    CONN_METHOD("trace", conn_not_supported);
    CONN_METHOD("set_trace_flags", conn_not_supported);
    CONN_METHOD("untrace", conn_not_supported);
    CONN_METHOD("encrypt_password", conn_encrypt_password);
    CONN_METHOD("change_password", conn_change_password);
    CONN_METHOD("make_empty_result", conn_make_empty_result);
    CONN_METHOD("enter_pipeline_mode", conn_enter_pipeline_mode);
    CONN_METHOD("exit_pipeline_mode", conn_exit_pipeline_mode);
    CONN_METHOD("pipeline_sync", conn_pipeline_sync);
    CONN_METHOD("send_flush_request", conn_send_flush_request);
    CONN_METHOD("escape_literal", conn_escape_literal);
    CONN_METHOD("escape_identifier", conn_escape_identifier);
    CONN_METHOD("escape_string", conn_escape_string);
    CONN_METHOD("escape_bytea", conn_escape_bytea);
    CONN_METHOD("unescape_bytea", conn_unescape_bytea);

    // ---- 只读事实：已 finish 时取 FinishedPGconn 的值 ----
    if ((nlen == sizeof("status") - 1 && !memcmp(name, "status", sizeof("status") - 1)))
        return api->new_int(vm, live ? (int64_t)g_pg.status(conn) : (int64_t)LPQ_CONNECTION_BAD);
    if ((nlen == sizeof("transaction_status") - 1 &&
         !memcmp(name, "transaction_status", sizeof("transaction_status") - 1)))
        return api->new_int(vm, live ? (int64_t)g_pg.transaction_status(conn) : (int64_t)LPQ_PQTRANS_UNKNOWN);
    if ((nlen == sizeof("pipeline_status") - 1 && !memcmp(name, "pipeline_status", sizeof("pipeline_status") - 1)))
        return api->new_int(vm, (live && g_pg.pipeline_status) ? (int64_t)g_pg.pipeline_status(conn)
                                                               : (int64_t)LPQ_PQ_PIPELINE_OFF);
    if ((nlen == sizeof("error_message") - 1 && !memcmp(name, "error_message", sizeof("error_message") - 1)))
        return live ? pg_cstr_bytes(api, vm, g_pg.error_message(conn)) : api->new_bytes(vm, "", 0);
    if ((nlen == sizeof("protocol_version") - 1 && !memcmp(name, "protocol_version", sizeof("protocol_version") - 1)))
        return api->new_int(vm, live ? (int64_t)g_pg.protocol_version(conn) : 0);
    if ((nlen == sizeof("server_version") - 1 && !memcmp(name, "server_version", sizeof("server_version") - 1)))
        return api->new_int(vm, live ? (int64_t)g_pg.server_version(conn) : 0);
    if ((nlen == sizeof("full_protocol_version") - 1 &&
         !memcmp(name, "full_protocol_version", sizeof("full_protocol_version") - 1))) {
        if (!live)
            return api->new_int(vm, 0);
        PG_REQUIRE(full_protocol_version, 180000, "PQfullProtocolVersion");
        return api->new_int(vm, (int64_t)g_pg.full_protocol_version(conn));
    }
    if ((nlen == sizeof("backend_pid") - 1 && !memcmp(name, "backend_pid", sizeof("backend_pid") - 1)))
        return api->new_int(vm, live ? (int64_t)g_pg.backend_pid(conn) : 0);
    if ((nlen == sizeof("socket") - 1 && !memcmp(name, "socket", sizeof("socket") - 1))) {
        int rv;
        conn_live(api, vm, c);
        if (api->pending(vm))
            return PYL_UNDEF;
        rv = g_pg.socket(conn);
        if (rv == -1) {
            pg_raise_db(api, vm, "OperationalError", "the connection is lost");
            return PYL_UNDEF;
        }
        return api->new_int(vm, (int64_t)rv);
    }
    if ((nlen == sizeof("needs_password") - 1 && !memcmp(name, "needs_password", sizeof("needs_password") - 1)))
        return (live && g_pg.connection_needs_password(conn)) ? PYL_TRUE : PYL_FALSE;
    if ((nlen == sizeof("used_password") - 1 && !memcmp(name, "used_password", sizeof("used_password") - 1)))
        return (live && g_pg.connection_used_password(conn)) ? PYL_TRUE : PYL_FALSE;
    if ((nlen == sizeof("used_gssapi") - 1 && !memcmp(name, "used_gssapi", sizeof("used_gssapi") - 1))) {
        if (!live)
            return PYL_FALSE;
        PG_REQUIRE(connection_used_gssapi, 160000, "PQconnectionUsedGSSAPI");
        return g_pg.connection_used_gssapi(conn) ? PYL_TRUE : PYL_FALSE;
    }
    if ((nlen == sizeof("ssl_in_use") - 1 && !memcmp(name, "ssl_in_use", sizeof("ssl_in_use") - 1)))
        return (live && g_pg.ssl_in_use && g_pg.ssl_in_use(conn)) ? PYL_TRUE : PYL_FALSE;
    if ((nlen == sizeof("nonblocking") - 1 && !memcmp(name, "nonblocking", sizeof("nonblocking") - 1)))
        return api->new_int(vm, live ? (int64_t)g_pg.isnonblocking(conn) : 0);
    if ((nlen == sizeof("notice_handler") - 1 && !memcmp(name, "notice_handler", sizeof("notice_handler") - 1)))
        return c ? c->notice_handler : PYL_NONE;
    if ((nlen == sizeof("notify_handler") - 1 && !memcmp(name, "notify_handler", sizeof("notify_handler") - 1)))
        return c ? c->notify_handler : PYL_NONE;
    if ((nlen == sizeof("pgconn_ptr") - 1 && !memcmp(name, "pgconn_ptr", sizeof("pgconn_ptr") - 1)))
        return live ? api->new_int_u64(vm, (uint64_t)(uintptr_t)conn) : PYL_NONE;

    CONN_BYTES("db", db);
    CONN_BYTES("user", user);
    CONN_BYTES("password", pass);
    CONN_BYTES("host", host);
    CONN_BYTES("port", port);
    CONN_BYTES("tty", tty);
    CONN_BYTES("options", options);
    if ((nlen == sizeof("hostaddr") - 1 && !memcmp(name, "hostaddr", sizeof("hostaddr") - 1))) {
        if (!live)
            return api->new_bytes(vm, "", 0);
        PG_REQUIRE(hostaddr, 120000, "PQhostaddr");
        return pg_cstr_bytes(api, vm, g_pg.hostaddr(conn));
    }
#undef CONN_METHOD
#undef CONN_BYTES
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks PG_CONN_HOOKS = {sizeof(pyl_obj_hooks),
                                     PG_TYPE_PREFIX "PGconn",
                                     conn_getattr,
                                     conn_setattr,
                                     conn_free,
                                     0,
                                     0,
                                     conn_mark, // self 持有 notice_handler / notify_handler
                                     NULL,
                                     NULL,
                                     NULL,
                                     NULL,
                                     NULL,
                                     NULL,
                                     conn_repr,
                                     conn_mark_slots};

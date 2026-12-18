// psycopg_cancel.cpp — 外置 _psycopg.pil：PGcancel（阻塞取消令牌）与 PGcancelConn（非阻塞取消连接）
// ============================================================================
// 设计见 docs/psycopg驱动设计.md；分工见 psycopg_internal.h。契约对照上游 pq.abc.PGcancel /
// PGcancelConn。PGcancelConn 整族是 libpq ≥ 17 的可选符号：版本不足时 PGconn.cancel_conn()
// 抛 NotSupportedError，本文件的对象只在符号齐全时才会被建出来。
//
// 已释放/已 finish 的对象：只读事实照常返回（PGcancelConn.status → BAD、error_message → b""），
// 其余操作抛 OperationalError（同上游 FinishedPGconn 的口径）。
// ============================================================================

#include "psycopg_internal.h"

#include <stdlib.h>
#include <string.h>

#define CC_CLOSED_MSG "the cancel connection is closed"

// ---------------------------------------------------------------- PGcancel

// GC 回收钩子：兼容 self == NULL（type_of 的探针）
static void cancel_free(void *self) {
    PgCancel *c = (PgCancel *)self;
    if (!c)
        return;
    if (c->cancel)
        g_pg.free_cancel(c->cancel);
    free(c);
}

pyl_value pg_cancel_wrap(const pyl_ApiV1 *api, pyl_vm *vm, lpq_cancel *cancel) {
    PgCancel *c = (PgCancel *)calloc(1, sizeof *c);
    if (!c) {
        g_pg.free_cancel(cancel);
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    c->cancel = cancel;
    return pg_new_object(api, vm, &PG_CANCEL_HOOKS, c, cancel_free);
}

static pyl_value cancel_free_method(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgCancel *c = (PgCancel *)user;
    PG_UNUSED(ab, nargs, kw);
    if (c && c->cancel) {
        g_pg.free_cancel(c->cancel);
        c->cancel = NULL;
    }
    return PYL_NONE;
}

static pyl_value cancel_cancel(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    char buf[256];
    PgCancel *c = (PgCancel *)user;
    PG_UNUSED(ab, nargs, kw);
    buf[0] = 0;
    if (!c || !c->cancel) {
        pg_raise_db(api, vm, "OperationalError", "cancel failed: cancel pointer is NULL");
        return PYL_UNDEF;
    }
    if (!g_pg.cancel(c->cancel, buf, (int)sizeof buf)) {
        pg_raise_db(api, vm, "OperationalError", "cancel failed: %s", buf);
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value cancel_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (!strcmp(name, "free"))
        return api->new_function(vm, cancel_free_method, self);
    if (!strcmp(name, "cancel"))
        return api->new_function(vm, cancel_cancel, self);
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks PG_CANCEL_HOOKS = {sizeof(pyl_obj_hooks),
                                       PG_TYPE_PREFIX "PGcancel",
                                       cancel_getattr,
                                       NULL, // 只读
                                       cancel_free,
                                       0,
                                       0,
                                       NULL,
                                       NULL,
                                       NULL,
                                       NULL,
                                       NULL,
                                       NULL,
                                       NULL,
                                       NULL};

// ---------------------------------------------------------------- PGcancelConn

static void cc_free(void *self) {
    PgCancelConn *c = (PgCancelConn *)self;
    if (!c)
        return;
    if (c->cc)
        g_pg.cancel_finish(c->cc);
    free(c);
}

pyl_value pg_cancel_conn_wrap(const pyl_ApiV1 *api, pyl_vm *vm, lpq_cancel_conn *cc) {
    PgCancelConn *c = (PgCancelConn *)calloc(1, sizeof *c);
    if (!c) {
        g_pg.cancel_finish(cc);
        pg_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    c->cc = cc;
    return pg_new_object(api, vm, &PG_CANCEL_CONN_HOOKS, c, cc_free);
}

// 已 finish → OperationalError
static PgCancelConn *cc_live(const pyl_ApiV1 *api, pyl_vm *vm, void *self) {
    PgCancelConn *c = (PgCancelConn *)self;
    if (!c || !c->cc) {
        pg_raise_db(api, vm, "OperationalError", CC_CLOSED_MSG);
        return NULL;
    }
    return c;
}

// PQcancelErrorMessage 的副本（去掉 libpq 消息的结尾换行）
static const char *cc_error(PgCancelConn *c, char *buf, size_t cap) {
    const char *em = g_pg.cancel_error_message(c->cc);
    size_t n;
    if (!em)
        em = "";
    n = strlen(em);
    if (n >= cap)
        n = cap - 1;
    memcpy(buf, em, n);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0;
    return buf;
}

// start / blocking 失败同报 "couldn't start cancellation"（同上游）
static pyl_value cc_start_common(const pyl_ApiV1 *api, pyl_vm *vm, void *user, int blocking) {
    char msg[384];
    PgCancelConn *c = cc_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int ok = blocking ? g_pg.cancel_blocking(c->cc) : g_pg.cancel_start(c->cc);
    if (!ok) {
        pg_raise_db(api, vm, "OperationalError", "couldn't start cancellation: %s", cc_error(c, msg, sizeof msg));
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

static pyl_value cc_start(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    return cc_start_common(api, vm, user, 0);
}

static pyl_value cc_blocking(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PG_UNUSED(ab, nargs, kw);
    return cc_start_common(api, vm, user, 1);
}

static pyl_value cc_poll(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgCancelConn *c = cc_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    return api->new_int(vm, (int64_t)g_pg.cancel_poll(c->cc));
}

static pyl_value cc_socket(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgCancelConn *c = cc_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    int rv;
    PG_UNUSED(ab, nargs, kw);
    rv = g_pg.cancel_socket(c->cc);
    if (rv == -1) {
        pg_raise_db(api, vm, "OperationalError", "cancel connection not opened");
        return PYL_UNDEF;
    }
    return api->new_int(vm, (int64_t)rv);
}

static pyl_value cc_reset(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgCancelConn *c = cc_live(api, vm, user);
    if (!c)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    g_pg.cancel_reset(c->cc);
    return PYL_NONE;
}

static pyl_value cc_finish(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgCancelConn *c = (PgCancelConn *)user;
    PG_UNUSED(ab, nargs, kw);
    if (c && c->cc) {
        g_pg.cancel_finish(c->cc);
        c->cc = NULL;
    }
    return PYL_NONE;
}

static pyl_value cc_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    PgCancelConn *c = (PgCancelConn *)self;
#define CC_METHOD(n, fn)                                                                                               \
    do {                                                                                                               \
        if (!strcmp(name, n))                                                                                          \
            return api->new_function(vm, fn, self);                                                                    \
    } while (0)
    CC_METHOD("start", cc_start);
    CC_METHOD("blocking", cc_blocking);
    CC_METHOD("poll", cc_poll);
    CC_METHOD("reset", cc_reset);
    CC_METHOD("finish", cc_finish);
#undef CC_METHOD
    // 只读事实：已 finish 也照常返回（同上游把 NULL 交给 libpq 的结果）
    if (!strcmp(name, "status"))
        return api->new_int(vm, (c && c->cc) ? (int64_t)g_pg.cancel_status(c->cc) : (int64_t)LPQ_CONNECTION_BAD);
    if (!strcmp(name, "socket"))
        return cc_socket(api, vm, 0, 0, NULL, self);
    if (!strcmp(name, "error_message"))
        return (c && c->cc) ? pg_cstr_bytes(api, vm, g_pg.cancel_error_message(c->cc)) : api->new_bytes(vm, "", 0);
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks PG_CANCEL_CONN_HOOKS = {sizeof(pyl_obj_hooks),
                                            PG_TYPE_PREFIX "PGcancelConn",
                                            cc_getattr,
                                            NULL, // 只读
                                            cc_free,
                                            0,
                                            0,
                                            NULL,
                                            NULL,
                                            NULL,
                                            NULL,
                                            NULL,
                                            NULL,
                                            NULL,
                                            NULL};

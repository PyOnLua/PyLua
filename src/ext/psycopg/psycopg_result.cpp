// psycopg_result.cpp — 外置 _psycopg.pil：PGresult 对象（libpq 结果句柄，兼作通知快照）
// ============================================================================
// 设计见 docs/psycopg驱动设计.md；分工见 psycopg_internal.h。契约对照上游 pq.abc.PGresult：
// 文本/值一律 bytes 或 None，整数即 libpq 的 int，Oid 以 int 返回。
//
// 与上游的差异：
//   - clear() 之后再访问 → ProgrammingError（上游 ctypes 把 NULL 交给 libpq，得到空值/0）
//   - 列号/行号/参数号越界 → ValueError（上游得到 None、0，或读到相邻内存）
//   - 通知快照形态可长期持有（上游交给 notice_handler 的 PGresult 回调返回即失效）
// ============================================================================

#include "psycopg_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG_CLEARED_MSG "the result has been cleared"

// ExecStatus 名（与 pq.ExecStatus 同序）
static const char *const EXEC_STATUS_NAMES[] = {
    "EMPTY_QUERY", "COMMAND_OK", "TUPLES_OK",    "COPY_OUT",      "COPY_IN",          "BAD_RESPONSE", "NONFATAL_ERROR",
    "FATAL_ERROR", "COPY_BOTH",  "SINGLE_TUPLE", "PIPELINE_SYNC", "PIPELINE_ABORTED", "TUPLES_CHUNK"};

// ---------------------------------------------------------------- 通知记录

// 析构随成员属主释放消息/字段副本，并沿 next 释放后续节点（next 的删除器需要类型完整，故定义在此）
PgNotice::~PgNotice() = default;

// ---------------------------------------------------------------- 盒的建立与释放

// GC 回收钩子：只释放 C 资源（成员属主析构：PQclear 结果、释放通知记录）
static void res_free(void *self) {
    delete static_cast<PgRes *>(self);
}

pyl_value pg_result_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgResPtr res) {
    if (!res)
        return PYL_NONE;
    std::unique_ptr<PgRes> r(new (std::nothrow) PgRes());
    if (!r) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory"); // res 在此析构：PQclear
        return PYL_UNDEF;
    }
    r->res = std::move(res);
    pyl_value box = PYL_NONE;
    return pylua::new_object_protected(api, vm, &PG_RES_HOOKS, r, &box) ? PYL_UNDEF : box;
}

pyl_value pg_notice_wrap(const pyl_ApiV1 *api, pyl_vm *vm, PgNoticeOwner n) {
    std::unique_ptr<PgRes> r(new (std::nothrow) PgRes());
    if (!r) {
        pg_raise_builtin(api, vm, "MemoryError", "out of memory"); // n 在此析构：记录随之释放
        return PYL_UNDEF;
    }
    r->notice = std::move(n);
    pyl_value box = PYL_NONE;
    return pylua::new_object_protected(api, vm, &PG_RES_HOOKS, r, &box) ? PYL_UNDEF : box;
}

// ---------------------------------------------------------------- 取值辅助

// 已 clear → ProgrammingError
static PgRes *res_live(const pyl_ApiV1 *api, pyl_vm *vm, void *self) {
    PgRes *r = (PgRes *)self;
    if (!r || (!r->res && !r->notice)) {
        pg_raise_db(api, vm, "ProgrammingError", PG_CLEARED_MSG);
        return NULL;
    }
    return r;
}

// 通知快照按"0 行 0 列 0 参数"计
static int res_col_count(const PgRes *r) { return r->res ? g_pg.nfields(r->res.get()) : 0; }
static int res_row_count(const PgRes *r) { return r->res ? g_pg.ntuples(r->res.get()) : 0; }

// 下标实参：越界 → ValueError
static int res_arg_index(const pyl_ApiV1 *api, pyl_vm *vm, int i, const char *argname, int count) {
    int64_t x = pg_req_int(api, vm, i, argname);
    if (api->pending(vm))
        return -1;
    if (x < 0 || x >= count) {
        pg_raise_builtin(api, vm, "ValueError", "%s %lld out of range (result has %d)", argname, (long long)x, count);
        return -1;
    }
    return (int)x;
}

// 描述项第 k 项 → 整数（越界截断成 int，同 ctypes 的 c_int）
static int desc_int(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value d, int idx, int k) {
    int err = 0;
    int ok = 0;
    int64_t x;
    pyl_value v = (api->type(vm, d) == PYL_T_LIST || api->type(vm, d) == PYL_T_TUPLE)
                      ? api->seq_get(vm, d, k, &err)
                      : api->getitem(vm, d, api->new_int(vm, k), &err);
    if (api->pending(vm))
        return -1;
    if (err || v == PYL_UNDEF) {
        pg_raise_builtin(api, vm, "TypeError", "descriptions[%d][%d] is missing", idx, k);
        return -1;
    }
    x = api->as_int(vm, v, &ok);
    if (!ok) {
        pg_raise_builtin(api, vm, "TypeError", "descriptions[%d][%d] must be an integer, got %s", idx, k,
                         pg_type_name(api, vm, v));
        return -1;
    }
    return (int)x;
}

// set_attributes：转换描述项期间要跨 api 调用持有描述项，整段放进受保护调用。
// 描述项数组与名字副本都是属主（随 x 析构），只需存活到 PQsetResultAttrs 返回
struct SetAttrsCtx {
    const pyl_ApiV1 *api = nullptr;
    pyl_value descs = PYL_UNDEF;
    int n = 0;
    pylua::MallocPtr<lpq_res_att_desc[]> atts;
    std::unique_ptr<pylua::MallocPtr<unsigned char[]>[]> names;
};

static int setattrs_fill_cb(pyl_vm *vm, void *ud) {
    SetAttrsCtx *x = (SetAttrsCtx *)ud;
    const pyl_ApiV1 *api = x->api;
    int i;
    bool descs_seq = (api->type(vm, x->descs) == PYL_T_LIST || api->type(vm, x->descs) == PYL_T_TUPLE);
    for (i = 0; i < x->n; i++) {
        pyl_value d;
        int64_t len;
        int err = 0;
        if ((i & 255) == 0)
            api->gc_poll(vm); // x->descs 在实参区有根；当前项是句柄（本身即根）
        d = descs_seq ? api->seq_get(vm, x->descs, i, &err) : api->getitem(vm, x->descs, api->new_int(vm, i), &err);
        if (api->pending(vm))
            return -1;
        if (err || d == PYL_UNDEF) {
            pg_raise_builtin(api, vm, "TypeError", "descriptions[%d] must be a sequence of 7 items", i);
            return -1;
        }
        len = api->len(vm, d, &err);
        if (api->pending(vm))
            return -1;
        if (err || len != 7) {
            pg_raise_builtin(api, vm, "TypeError", "descriptions[%d] must be a sequence of 7 items", i);
            return -1;
        }
        {
            pyl_value nv = (api->type(vm, d) == PYL_T_LIST || api->type(vm, d) == PYL_T_TUPLE)
                               ? api->seq_get(vm, d, 0, &err)
                               : api->getitem(vm, d, api->new_int(vm, 0), &err);
            if (api->pending(vm))
                return -1;
            if (err || nv == PYL_UNDEF) {
                pg_raise_builtin(api, vm, "TypeError", "descriptions[%d] name is missing", i);
                return -1;
            }
            x->names[i] = pg_bytes_dup(api, vm, nv, "name", NULL);
            if (api->pending(vm) || !x->names[i])
                return -1;
        }
        x->atts[i].name = (char *)x->names[i].get();
        x->atts[i].tableid = (lpq_oid)desc_int(api, vm, d, i, 1);
        if (api->pending(vm))
            return -1;
        x->atts[i].columnid = desc_int(api, vm, d, i, 2);
        if (api->pending(vm))
            return -1;
        x->atts[i].format = desc_int(api, vm, d, i, 3);
        if (api->pending(vm))
            return -1;
        x->atts[i].typid = (lpq_oid)desc_int(api, vm, d, i, 4);
        if (api->pending(vm))
            return -1;
        x->atts[i].typlen = desc_int(api, vm, d, i, 5);
        if (api->pending(vm))
            return -1;
        x->atts[i].atttypmod = desc_int(api, vm, d, i, 6);
        if (api->pending(vm))
            return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- 方法

static pyl_value res_clear(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = (PgRes *)user;
    PG_UNUSED(ab, nargs, kw);
    if (r) {
        r->res.reset();
        r->notice.reset();
    }
    return PYL_NONE;
}

static pyl_value res_error_field(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    int code = (int)pg_req_int(api, vm, 0, "fieldcode");
    if (api->pending(vm))
        return PYL_UNDEF;
    int i;
    PG_UNUSED(ab, nargs, kw);
    if (r->notice) {
        for (i = 0; i < PG_NDIAG; i++)
            if (PG_DIAG_CODES[i] == code)
                return pg_cstr_bytes(api, vm, r->notice->fields[i].get());
        return PYL_NONE;
    }
    return pg_cstr_bytes(api, vm, g_pg.result_error_field(r->res.get(), code));
}

static pyl_value res_get_value(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    int row, col, len;
    PG_UNUSED(ab, nargs, kw);
    row = res_arg_index(api, vm, 0, "row_number", res_row_count(r));
    if (api->pending(vm))
        return PYL_UNDEF;
    col = res_arg_index(api, vm, 1, "column_number", res_col_count(r));
    if (api->pending(vm))
        return PYL_UNDEF;
    // 同上游：长度非 0 → 取值；否则按 isnull 区分 None 与 b""
    len = g_pg.getlength(r->res.get(), row, col);
    if (len)
        return api->new_bytes(vm, g_pg.getvalue(r->res.get(), row, col), (size_t)len);
    return g_pg.getisnull(r->res.get(), row, col) ? PYL_NONE : api->new_bytes(vm, "", 0);
}

// 一行全部列值 —— 一次跨边界返回 [bytes|None, ...]（脚本层逐格 get_value 的替代）。
static pyl_value res_get_row(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    pyl_value out;
    int row, col, nf;
    PG_UNUSED(ab, nargs, kw);
    row = res_arg_index(api, vm, 0, "row_number", res_row_count(r));
    if (api->pending(vm))
        return PYL_UNDEF;
    nf = res_col_count(r);
    out = api->new_list_n(vm, (size_t)nf);
    for (col = 0; col < nf; col++) {
        int len = g_pg.getlength(r->res.get(), row, col);
        if (len)
            api->list_push(vm, out, api->new_bytes(vm, g_pg.getvalue(r->res.get(), row, col), (size_t)len));
        else
            api->list_push(vm, out, g_pg.getisnull(r->res.get(), row, col) ? PYL_NONE : api->new_bytes(vm, "", 0));
    }
    return out;
}

// 批量取行：get_rows(row_number, count) → [[...], ...]；count<0 或越界取到末尾。
static pyl_value res_get_rows(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    pyl_value out, rowv;
    int nr, nf, row, col;
    int64_t start, want = -1;
    PG_UNUSED(ab, nargs, kw);
    nr = res_row_count(r);
    start = pg_req_int(api, vm, 0, "row_number");
    if (api->pending(vm))
        return PYL_UNDEF;
    if (start < 0 || start > nr) {
        pg_raise_builtin(api, vm, "ValueError", "row_number %lld out of range (result has %d)", (long long)start, nr);
        return PYL_UNDEF;
    }
    {
        pyl_value cv = pg_arg_or_kw(api, vm, 1, "count");
        if (cv != PYL_UNDEF) {
            want = pg_is_absent(cv) ? -1 : pg_arg_int(api, vm, cv, "count", 0);
            if (api->pending(vm))
                return PYL_UNDEF;
        }
    }
    if (want < 0 || want > (int64_t)nr - start)
        want = (int64_t)nr - start;
    nf = res_col_count(r);
    out = api->new_list_n(vm, (size_t)(want < 4096 ? want : 4096));
    if (api->pending(vm))
        return PYL_UNDEF;
    uint32_t mk = api->temp_mark(vm); // 逐行释放临时句柄（out 在水位之前）
    int64_t nrow = 0;
    for (row = (int)start; row < (int)start + (int)want; row++) {
        if (!r->res) { // 上一轮 gc_poll 的 finalizer 可能已 clear()
            pg_raise_db(api, vm, "ProgrammingError", PG_CLEARED_MSG);
            return PYL_UNDEF;
        }
        rowv = api->new_list_n(vm, (size_t)nf);
        if (api->pending(vm))
            return PYL_UNDEF;
        for (col = 0; col < nf; col++) {
            int len = g_pg.getlength(r->res.get(), row, col);
            pyl_value cell;
            if (len)
                cell = api->new_bytes(vm, g_pg.getvalue(r->res.get(), row, col), (size_t)len);
            else
                cell = g_pg.getisnull(r->res.get(), row, col) ? PYL_NONE : api->new_bytes(vm, "", 0);
            if (api->pending(vm) || api->list_push(vm, rowv, cell) != 0)
                return PYL_UNDEF;
        }
        if (api->list_push(vm, out, rowv) != 0)
            return PYL_UNDEF;
        api->temp_release(vm, mk);
        if ((++nrow & 1023) == 0) {
            api->gc_poll(vm);
            if (api->pending(vm))
                return PYL_UNDEF;
        }
    }
    api->temp_release(vm, mk);
    return out;
}

static pyl_value res_set_attributes(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    pyl_value descs = pg_arg_or_kw(api, vm, 0, "descriptions");
    SetAttrsCtx x;
    int64_t n;
    int err = 0, rc;
    PG_UNUSED(ab, nargs, kw);
    if (r->notice) {
        pg_raise_db(api, vm, "ProgrammingError", "cannot set attributes on a notice");
        return PYL_UNDEF;
    }
    n = api->len(vm, descs, &err);
    if (descs == PYL_UNDEF || err || n < 0 || n > 65535) {
        pg_raise_builtin(api, vm, "TypeError", "descriptions must be a sequence");
        return PYL_UNDEF;
    }
    x.api = api;
    x.descs = descs;
    x.n = (int)n;
    if (n > 0) {
        x.atts.reset((lpq_res_att_desc *)calloc((size_t)n, sizeof(lpq_res_att_desc)));
        x.names.reset(new (std::nothrow) pylua::MallocPtr<unsigned char[]>[(size_t)n]());
        if (!x.atts || !x.names) {
            pg_raise_builtin(api, vm, "MemoryError", "out of memory");
            return PYL_UNDEF;
        }
    }
    pg_guard(api, vm, setattrs_fill_cb, &x);
    if (api->pending(vm))
        return PYL_UNDEF;
    // 填充期 gc_poll 可跑 finalizer：重入 clear() 会把 r->res 置空
    if (!r->res || r->notice) {
        pg_raise_db(api, vm, "ProgrammingError", PG_CLEARED_MSG);
        return PYL_UNDEF;
    }
    rc = g_pg.set_result_attrs(r->res.get(), x.n, x.atts.get());
    if (rc == 0) {
        pg_raise_db(api, vm, "OperationalError", "PQsetResultAttrs failed");
        return PYL_UNDEF;
    }
    return PYL_NONE;
}

// 上游 int(rv) if rv else None：空串 → None；非数字 → ValueError
static pyl_value res_command_tuples(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    const char *rv;
    char *end;
    long long v;
    PG_UNUSED(ab, nargs, kw);
    rv = r->res ? g_pg.cmd_tuples(r->res.get()) : NULL;
    if (!rv || !*rv)
        return PYL_NONE;
    v = strtoll(rv, &end, 10);
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')
        end++;
    if (*end) {
        pg_raise_builtin(api, vm, "ValueError", "invalid literal for int() with base 10: b'%s'", rv);
        return PYL_UNDEF;
    }
    return api->new_int(vm, (int64_t)v);
}

static pyl_value res_param_type(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    int num;
    PG_UNUSED(ab, nargs, kw);
    num = res_arg_index(api, vm, 0, "param_number", r->res ? g_pg.nparams(r->res.get()) : 0);
    if (api->pending(vm))
        return PYL_UNDEF;
    return api->new_int(vm, (int64_t)g_pg.paramtype(r->res.get(), num));
}

// ---------------------------------------------------------------- 属性

#define RES_INT_PROP(fn_name, expr_res, expr_notice)                                                                   \
    static pyl_value fn_name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {       \
        PgRes *r = res_live(api, vm, user);                                                                            \
        if (!r)                                                                                                        \
            return PYL_UNDEF;                                                                                          \
        PG_UNUSED(ab, nargs, kw);                                                                                      \
        return api->new_int(vm, (int64_t)(r->res ? (expr_res) : (expr_notice)));                                       \
    }

RES_INT_PROP(res_status, g_pg.result_status(r->res.get()), r->notice->status)
RES_INT_PROP(res_ntuples, g_pg.ntuples(r->res.get()), 0)
RES_INT_PROP(res_nfields, g_pg.nfields(r->res.get()), 0)
RES_INT_PROP(res_binary_tuples, g_pg.binary_tuples(r->res.get()), 0)
RES_INT_PROP(res_nparams, g_pg.nparams(r->res.get()), 0)
RES_INT_PROP(res_oid_value, g_pg.oid_value(r->res.get()), 0)

static pyl_value res_error_message(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    if (r->notice)
        return pg_cstr_bytes(api, vm, r->notice->message.get());
    return pg_cstr_bytes(api, vm, g_pg.result_error_message(r->res.get()));
}

static pyl_value res_command_status(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = res_live(api, vm, user);
    if (!r)
        return PYL_UNDEF;
    PG_UNUSED(ab, nargs, kw);
    return r->res ? pg_cstr_bytes(api, vm, g_pg.cmd_status(r->res.get())) : PYL_NONE;
}

// 底层 PGresult 的地址（已 clear → None）；仅供调试/身份比较
static pyl_value res_pgresult_ptr(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    PgRes *r = (PgRes *)user;
    PG_UNUSED(ab, nargs, kw);
    return (r && r->res.get()) ? api->new_int_u64(vm, (uint64_t)(uintptr_t)r->res.get()) : PYL_NONE;
}

// ---------------------------------------------------------------- 列 / 行列方法

// (column_number) → body 可用 col；快照按 0 列计，任何列号都越界
#define RES_COL_METHOD(fn_name, body)                                                                                  \
    static pyl_value fn_name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {       \
        PgRes *r = res_live(api, vm, user);                                                                            \
        if (!r)                                                                                                        \
            return PYL_UNDEF;                                                                                          \
        int col;                                                                                                       \
        PG_UNUSED(ab, nargs, kw);                                                                                      \
        col = res_arg_index(api, vm, 0, "column_number", res_col_count(r));                                            \
        if (api->pending(vm))                                                                                          \
            return PYL_UNDEF;                                                                                          \
        body;                                                                                                          \
    }

#define RES_ROWCOL_METHOD(fn_name, body)                                                                               \
    static pyl_value fn_name(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {       \
        PgRes *r = res_live(api, vm, user);                                                                            \
        if (!r)                                                                                                        \
            return PYL_UNDEF;                                                                                          \
        int row, col;                                                                                                  \
        PG_UNUSED(ab, nargs, kw);                                                                                      \
        row = res_arg_index(api, vm, 0, "row_number", res_row_count(r));                                               \
        if (api->pending(vm))                                                                                          \
            return PYL_UNDEF;                                                                                          \
        col = res_arg_index(api, vm, 1, "column_number", res_col_count(r));                                            \
        if (api->pending(vm))                                                                                          \
            return PYL_UNDEF;                                                                                          \
        body;                                                                                                          \
    }

RES_COL_METHOD(res_fname, return pg_cstr_bytes(api, vm, g_pg.fname(r->res.get(), col));)
RES_COL_METHOD(res_ftable, return api->new_int(vm, (int64_t)g_pg.ftable(r->res.get(), col));)
RES_COL_METHOD(res_ftablecol, return api->new_int(vm, (int64_t)g_pg.ftablecol(r->res.get(), col));)
RES_COL_METHOD(res_fformat, return api->new_int(vm, (int64_t)g_pg.fformat(r->res.get(), col));)
RES_COL_METHOD(res_ftype, return api->new_int(vm, (int64_t)g_pg.ftype(r->res.get(), col));)
RES_COL_METHOD(res_fsize, return api->new_int(vm, (int64_t)g_pg.fsize(r->res.get(), col));)
RES_COL_METHOD(res_fmod, return api->new_int(vm, (int64_t)g_pg.fmod(r->res.get(), col));)
RES_ROWCOL_METHOD(res_get_length, return api->new_int(vm, (int64_t)g_pg.getlength(r->res.get(), row, col));)
RES_ROWCOL_METHOD(res_get_is_null, return api->new_int(vm, (int64_t)g_pg.getisnull(r->res.get(), row, col));)

// ---------------------------------------------------------------- 分发

static pyl_value res_repr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    char buf[160], tmp[48];
    const char *label;
    PgRes *r = (PgRes *)self;
    int st = 0;
    (void)err;
    if (!r || (!r->res && !r->notice)) {
        label = "cleared";
    } else {
        st = r->notice ? r->notice->status : (int)g_pg.result_status(r->res.get());
        if (st >= 0 && st < (int)(sizeof EXEC_STATUS_NAMES / sizeof EXEC_STATUS_NAMES[0]))
            label = EXEC_STATUS_NAMES[st];
        else {
            snprintf(tmp, sizeof tmp, "status=%d (unknown)", st);
            label = tmp;
        }
    }
    snprintf(buf, sizeof buf, "<%sPGresult [%s] at 0x%llx>", PG_TYPE_PREFIX, label,
             (unsigned long long)(uintptr_t)(void *)r);
    return api->new_str(vm, buf, strlen(buf));
}

static pyl_value res_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
#define RES_METHOD(n, fn)                                                                                              \
    do {                                                                                                               \
        if (!strcmp(name, n))                                                                                          \
            return api->new_function(vm, fn, self);                                                                    \
    } while (0)
#define RES_PROP(n, fn)                                                                                                \
    do {                                                                                                               \
        if (!strcmp(name, n))                                                                                          \
            return fn(api, vm, 0, 0, NULL, self);                                                                      \
    } while (0)
    RES_METHOD("clear", res_clear);
    RES_METHOD("error_field", res_error_field);
    RES_METHOD("get_value", res_get_value);
    RES_METHOD("get_row", res_get_row);
    RES_METHOD("get_rows", res_get_rows);
    RES_METHOD("set_attributes", res_set_attributes);
    RES_METHOD("fname", res_fname);
    RES_METHOD("ftable", res_ftable);
    RES_METHOD("ftablecol", res_ftablecol);
    RES_METHOD("fformat", res_fformat);
    RES_METHOD("ftype", res_ftype);
    RES_METHOD("fsize", res_fsize);
    RES_METHOD("fmod", res_fmod);
    RES_METHOD("get_length", res_get_length);
    RES_METHOD("get_is_null", res_get_is_null);
    RES_METHOD("param_type", res_param_type);
    RES_PROP("status", res_status);
    RES_PROP("error_message", res_error_message);
    RES_PROP("ntuples", res_ntuples);
    RES_PROP("nfields", res_nfields);
    RES_PROP("binary_tuples", res_binary_tuples);
    RES_PROP("command_status", res_command_status);
    RES_PROP("command_tuples", res_command_tuples);
    RES_PROP("oid_value", res_oid_value);
    RES_PROP("nparams", res_nparams);
    RES_PROP("pgresult_ptr", res_pgresult_ptr);
#undef RES_METHOD
#undef RES_PROP
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks PG_RES_HOOKS = {sizeof(pyl_obj_hooks),
                                    PG_TYPE_PREFIX "PGresult",
                                    res_getattr,
                                    NULL, // 只读
                                    res_free,
                                    0,
                                    0,
                                    NULL, // mark：self 不持脚本值
                                    NULL,
                                    NULL,
                                    NULL,
                                    NULL,
                                    NULL,
                                    NULL,
                                    res_repr};

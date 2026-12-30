// mysqlclient_result.cpp — 外置 _mysqlclient.pil：文本协议结果对象
// ============================================================================
// 一次查询的结果集（mysql_store_result / mysql_use_result 的产物）。原生层只提供
// 原始元数据与原始行（bytes/None）；类型转换、行形状（tuple/dict）与 describe 7 元组
// 全部在脚本层完成（见 stdlib/db/drivers/mysqlclient/_mysql.pyl）。
// 缓冲/非缓冲结果读尽即释放底层句柄；free 钩子只释放 C 资源、不触碰 VM。
// ============================================================================

#include "mysqlclient_internal.h"

#include <climits>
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

static void res_free(void *self) { delete (MclResult *)self; }

void mcl_copy_fields(const madb_field *src, unsigned int n, std::vector<MclField> &out) {
    out.clear();
    out.reserve(n);
    for (unsigned int i = 0; i < n; i++) {
        MclField f;
        const madb_field &s = src[i];
        if (s.name)
            f.name.assign(s.name, s.name_length ? s.name_length : strlen(s.name));
        if (s.table)
            f.table.assign(s.table, s.table_length ? s.table_length : strlen(s.table));
        f.type = (unsigned int)s.type;
        f.flags = s.flags;
        f.charsetnr = s.charsetnr;
        f.length = s.length;
        f.max_length = s.max_length;
        f.decimals = s.decimals;
        out.push_back(std::move(f));
    }
}

pyl_value mcl_make_result(const pyl_ApiV1 *api, pyl_vm *vm, MclConn *c, MclResPtr res, int unbuffered) {
    std::unique_ptr<MclResult> r(new (std::nothrow) MclResult());
    if (!r) {
        mcl_raise_builtin(api, vm, "MemoryError", "out of memory");
    }
    r->conn = c;
    mcl_conn_ref(c);
    r->unbuffered = unbuffered;
    madb_res *h = res.get(); // 借用：只用于读取字段元数据
    r->nfields = g_mcl.num_fields(h);
    const madb_field *f = g_mcl.fetch_fields(h);
    if (f && r->nfields)
        mcl_copy_fields(f, r->nfields, r->fields);
    r->has_next = g_mcl.more_results(c->db.get()) ? 1 : 0;
    r->res = std::move(res);
    mcl_link_res(c, r.get());
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &MCL_RES_HOOKS, r, &box))
        return PYL_UNDEF; // 失败：r 析构 → 释放结果/摘链/归还连接引用
    return box;
}

// ---- 取行 ----

// fetch_raw(maxrows=1)：返回原始行列表（每行是 bytes/None 元组）。maxrows=0 取全部。
MCL_METHOD(res_fetch_raw) {
    MCL_TRY
    MclResult *r = (MclResult *)user;
    int64_t maxrows = 1;
    pyl_value list;
    (void)ab;
    (void)kw;
    if (r->conn->in_fetch || r->conn->active) {
        mcl_raise_db(api, vm, "ProgrammingError", "fetch_raw() is not allowed during an active connection operation");
    }
    r->conn->in_fetch++;
    struct FetchGuard {
        MclConn *c = nullptr;
        ~FetchGuard() { c->in_fetch--; }
    } guard{r->conn};
    if (nargs >= 1)
        maxrows = mcl_arg_int(api, vm, api->arg(vm, 0), "fetch_raw() argument 1", 1);
    if (!r->res)
        return api->new_list_n(vm, 0);
    if (maxrows == 0) {
        madb_u64 nr = g_mcl.num_rows(r->res.get());
        maxrows = r->unbuffered ? (int64_t)INT_MAX : (nr == (madb_u64)-1 ? 0 : (int64_t)nr);
    }
    if (maxrows < 0)
        maxrows = 0;
    list = api->new_list_n(vm, (size_t)(maxrows < 4096 ? maxrows : 4096));
    if (api->pending(vm))
        return PYL_UNDEF;
    uint32_t mk = api->temp_mark(vm); // 每行结束释放该行的临时句柄（list 在水位之前）
    std::vector<pyl_value> items(r->nfields);
    int64_t count = 0;
    while (count < maxrows) {
        madb_row row = g_mcl.fetch_row(r->res.get());
        if (!row) {
            unsigned int e = 0;
            char msg[512];
            if (!r->conn->closed && r->conn->db)
                mcl_capture_err(r->conn->db.get(), &e, msg, sizeof msg);
            mcl_result_release(r);
            if (e)
                mcl_raise_errno(api, vm, e, msg);
            break;
        }
        unsigned long *lens = g_mcl.fetch_lengths(r->res.get());
        if (!lens)
            mcl_raise_db(api, vm, "OperationalError", "mysql_fetch_lengths failed");
        for (unsigned int i = 0; i < r->nfields; i++) {
            items[i] = row[i] ? api->new_bytes(vm, row[i], (size_t)lens[i]) : PYL_NONE;
            if (api->pending(vm))
                return PYL_UNDEF;
        }
        pyl_value t = api->new_tuple(vm, items.data(), r->nfields);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (api->list_push(vm, list, t) != 0)
            return PYL_UNDEF;
        api->temp_release(vm, mk);
        count++;
        if ((count & 1023) == 0) {
            api->gc_poll(vm);
            if (!r->res || r->conn->closed) {
                mcl_raise_db(api, vm, "ProgrammingError", "result changed during fetch_raw()");
            }
        }
    }
    return list;
    MCL_CATCH
}

// fields()：每列 (name_bytes, table_bytes, type, flags, charsetnr, length, max_length, decimals)
MCL_METHOD(res_fields) {
    MCL_TRY
    MclResult *r = (MclResult *)user;
    pyl_value list;
    (void)ab;
    MCL_UNUSED(ab, nargs, kw);
    list = api->new_list_n(vm, (size_t)r->nfields);
    uint32_t mk = api->temp_mark(vm);
    for (unsigned int i = 0; i < r->nfields; i++) {
        const MclField &f = r->fields[i];
        pyl_value items[8];
        items[0] = api->new_bytes(vm, f.name.data(), f.name.size());
        items[1] = api->new_bytes(vm, f.table.data(), f.table.size());
        items[2] = api->new_int(vm, (int64_t)f.type);
        items[3] = api->new_int(vm, (int64_t)f.flags);
        items[4] = api->new_int(vm, (int64_t)f.charsetnr);
        items[5] = api->new_int(vm, (int64_t)f.length);
        items[6] = api->new_int(vm, (int64_t)f.max_length);
        items[7] = api->new_int(vm, (int64_t)f.decimals);
        pyl_value t = api->new_tuple(vm, items, 8);
        if (api->pending(vm))
            return PYL_UNDEF;
        if (api->list_push(vm, list, t) != 0)
            return PYL_UNDEF;
        api->temp_release(vm, mk);
    }
    return list;
    MCL_CATCH
}

MCL_METHOD(res_num_fields) {
    MCL_TRY
    MclResult *r = (MclResult *)user;
    MCL_UNUSED(ab, nargs, kw);
    return api->new_int(vm, (int64_t)r->nfields);
    MCL_CATCH
}

MCL_METHOD(res_num_rows) {
    MCL_TRY
    MclResult *r = (MclResult *)user;
    MCL_UNUSED(ab, nargs, kw);
    if (!r->res)
        return api->new_int(vm, 0);
    return api->new_int_u64(vm, (uint64_t)g_mcl.num_rows(r->res.get()));
    MCL_CATCH
}

MCL_METHOD(res_data_seek) {
    MCL_TRY
    MclResult *r = (MclResult *)user;
    int64_t n;
    (void)ab;
    (void)kw;
    if (r->conn->in_fetch || r->conn->active)
        mcl_raise_db(api, vm, "ProgrammingError", "data_seek() is not allowed during an active connection operation");
    if (r->unbuffered)
        mcl_raise_db(api, vm, "ProgrammingError", "data_seek() is not supported on unbuffered results");
    n = mcl_arg_int(api, vm, nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF, "data_seek() argument 1", 0);
    if (r->res && n >= 0)
        g_mcl.data_seek(r->res.get(), (madb_u64)n);
    return PYL_NONE;
    MCL_CATCH
}

MCL_METHOD(res_discard) {
    MCL_TRY
    MclResult *r = (MclResult *)user;
    MCL_UNUSED(ab, nargs, kw);
    if (r->conn->in_fetch || r->conn->active)
        mcl_raise_db(api, vm, "ProgrammingError", "discard() is not allowed during an active connection operation");
    if (r->res) {
        r->conn->in_fetch++;
        struct FetchGuard {
            MclConn *c = nullptr;
            ~FetchGuard() { c->in_fetch--; }
        } guard{r->conn};
        while (g_mcl.fetch_row(r->res.get())) {
        }
        unsigned int e = 0;
        char msg[512];
        if (!r->conn->closed && r->conn->db)
            mcl_capture_err(r->conn->db.get(), &e, msg, sizeof msg);
        mcl_result_release(r);
        if (e)
            mcl_raise_errno(api, vm, e, msg);
    }
    return PYL_NONE;
    MCL_CATCH
}

static pyl_value res_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    MclResult *r = (MclResult *)self;
#define MCL_M(n, fn)                                                                                                   \
    do {                                                                                                               \
        if (!strcmp(name, n))                                                                                          \
            return api->new_function(vm, fn, self);                                                                    \
    } while (0)
    MCL_M("fetch_raw", res_fetch_raw);
    MCL_M("fields", res_fields);
    MCL_M("num_fields", res_num_fields);
    MCL_M("num_rows", res_num_rows);
    MCL_M("data_seek", res_data_seek);
    MCL_M("discard", res_discard);
#undef MCL_M
    if (!strcmp(name, "has_next"))
        return r->has_next ? PYL_TRUE : PYL_FALSE;
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks MCL_RES_HOOKS = {sizeof(pyl_obj_hooks), "_mysqlclient.result", res_getattr, nullptr, res_free};

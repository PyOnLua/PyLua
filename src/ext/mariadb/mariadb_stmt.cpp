// mariadb_stmt.cpp — 外置 _mariadb.pil：二进制协议预编译语句对象（类型名 mariadb.stmt）
// ============================================================================
// 对应上游 Cursor(prepared=True) 背后的 MYSQL_STMT：prepare 一次、execute 多次。
// 参数：每次 execute 都重新 mysql_stmt_bind_param（库在调用时拷贝 MYSQL_BIND 数组，
// 缓冲须活到 execute 之后，所以缓冲放在 MadbStmt 里复用）。length 指针留空时库直接
// 取 buffer_length，字符串参数因此不需要单独的长度数组。
// 结果：用"哑绑定"（MADB_BIND_DUMMY）让库每行只记 NULL 位与长度，不往缓冲拷贝；
// 取值时逐列 mysql_stmt_fetch_column——按真实长度给缓冲，不存在截断分支。每次
// execute / next_result 之后列数与元数据都可能变，必须重新绑定结果。
// 生命周期：连接 close/reconnect/reset/change_user 会使语句失效（dead），之后一律
// ProgrammingError；底层 MYSQL_STMT 仍由本对象负责释放。
// ============================================================================

#include "mariadb_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MADB_UNUSED(ab, nargs, kw)                                                                                     \
    (void)(ab);                                                                                                        \
    (void)(nargs);                                                                                                     \
    (void)(kw)

static void stmt_free(void *self);
static void stmt_load_result(const pyl_ApiV1 *api, pyl_vm *vm, MadbStmt *s);

void madb_stmt_invalidate(MadbStmt *s) {
    s->dead = 1;
    s->gen++;
}

static void stmt_check(const pyl_ApiV1 *api, pyl_vm *vm, MadbStmt *s) {
    if (s->dead || !s->stmt) {
        madb_raise_db(api, vm, "ProgrammingError", "Prepared statement is closed");
        return;
    }
}

// 执行后的状态快照：影响行数/自增 id 取自语句，告警数与服务器状态在连接上
// （Connector/C 没有 mysql_stmt_warning_count；连接上的值只到下一条语句前有效）
static void snapshot_stmt(MadbStmt *s) {
    unsigned int status = 0;
    s->affected = g_ma.stmt_affected_rows(s->stmt);
    s->insert_id = g_ma.stmt_insert_id(s->stmt);
    s->warnings = g_ma.warning_count(s->conn->db);
    if (g_ma.get_info(s->conn->db, MADB_INFO_SERVER_STATUS, &status) == 0)
        s->server_status = status;
}

// 释放当前结果（让语句回到可再次 execute 的状态）
static void stmt_release_result(MadbStmt *s) {
    if (!s->stmt || !s->has_result)
        return;
    g_ma.stmt_free_result(s->stmt);
    s->has_result = 0;
    s->stored = 0;
    s->eof = 1;
    s->gen++;
}

// 结果哑绑定：按当前列数重建数组（列数变化时），每列只挂 is_null/length
static int stmt_bind_results(MadbStmt *s) {
    unsigned int n = s->nfields, i;
    if (n != s->nbind) {
        madb_bind *nb = (madb_bind *)calloc(n, sizeof(madb_bind));
        unsigned long *nl = (unsigned long *)calloc(n, sizeof(unsigned long));
        madb_bool *nn = (madb_bool *)calloc(n, sizeof(madb_bool));
        if (!nb || !nl || !nn) {
            free(nb);
            free(nl);
            free(nn);
            return 0;
        }
        free(s->rbind);
        free(s->rlen);
        free(s->rnull);
        s->rbind = nb;
        s->rlen = nl;
        s->rnull = nn;
        s->nbind = n;
    } else {
        memset(s->rbind, 0, (size_t)n * sizeof(madb_bind));
    }
    for (i = 0; i < n; i++) {
        s->rbind[i].flags = MADB_BIND_DUMMY;
        s->rbind[i].is_null = &s->rnull[i];
        s->rbind[i].length = &s->rlen[i];
    }
    return 1;
}

// ---- 参数绑定 ----

// 确保第 i 个字符串参数的缓冲至少 cap 字节
static int ensure_pbuf(MadbStmt *s, unsigned int i, size_t cap) {
    char *p;
    if ((size_t)s->pcap[i] >= cap)
        return 1;
    p = (char *)realloc(s->pval[i].s, cap ? cap : 1);
    if (!p)
        return 0;
    s->pval[i].s = p;
    s->pcap[i] = (unsigned long)cap;
    return 1;
}

// 绑定第 i 个参数。实参形状（脚本层已归一）：None/bool/int/float/str/bytes，或带
// 标签的元组 ("date", y, m, d) / ("datetime", y, m, d, H, M, S, us) /
// ("time", neg, hours, minutes, seconds, us)——ABI 的 type() 把日期时间与 Decimal
// 实例都报成 OTHER，所以由脚本层拆成整数分量。
static void bind_param(const pyl_ApiV1 *api, pyl_vm *vm, MadbStmt *s, unsigned int i, pyl_value v) {
    madb_bind *b = &s->pbind[i];
    MadbStmt::MadbPVal *pv = &s->pval[i];
    int t = api->type(vm, v);
    int ok = 0;
    memset(b, 0, sizeof *b);
    switch (t) {
    case PYL_T_NONE:
        b->buffer_type = MADB_TYPE_NULL;
        return;
    case PYL_T_BOOL:
    case PYL_T_INT: {
        int64_t x = api->as_int(vm, v, &ok);
        if (!ok) {
            // 超出有符号 64 位的大整数：只要在 u64 域内仍可按无符号发送
            uint64_t u = api->as_int_u64(vm, v, &ok);
            if (!ok) {
                madb_raise_builtin(api, vm, "OverflowError", "Python int too large to convert to a MariaDB integer");
                return;
            }
            pv->i = (int64_t)u;
            b->is_unsigned = 1;
        } else {
            pv->i = x;
            b->is_unsigned = x >= 0; // 非负按无符号发送：0..2^63-1 的编码不变
        }
        b->buffer_type = MADB_TYPE_LONGLONG;
        b->buffer = &pv->i;
        return;
    }
    case PYL_T_FLOAT:
        pv->d = api->as_float(vm, v, &ok);
        if (!ok) {
            madb_raise_db(api, vm, "DataError", "could not convert parameter to float");
            return;
        }
        b->buffer_type = MADB_TYPE_DOUBLE;
        b->buffer = &pv->d;
        return;
    case PYL_T_STR:
    case PYL_T_BYTES: {
        size_t n = 0;
        const void *p = t == PYL_T_STR ? (const void *)api->str_data(vm, v, &n) : api->bytes_data(vm, v, &n);
        if (n > 0xFFFFFFFFull) {
            madb_raise_db(api, vm, "DataError", "parameter larger than 4GB");
            return;
        }
        if (!ensure_pbuf(s, i, n + 1)) {
            madb_raise_builtin(api, vm, "MemoryError", "out of memory");
            return;
        }
        memcpy(pv->s, p ? p : "", n);
        b->buffer_type = t == PYL_T_STR ? MADB_TYPE_STRING : MADB_TYPE_BLOB;
        b->buffer = pv->s;
        b->buffer_length = (unsigned long)n;
        return;
    }
    case PYL_T_TUPLE: {
        char tag[16];
        size_t tn = 0;
        int err = 0, k, ncomp, type;
        int64_t a[8];
        pyl_value tagv = api->getitem(vm, v, api->new_int(vm, 0), &err);
        const char *ts;
        madb_time tm;
        if (err || api->type(vm, tagv) != PYL_T_STR)
            goto bad;
        ts = api->str_data(vm, tagv, &tn);
        if (!ts || !tn || tn >= sizeof tag)
            goto bad;
        memcpy(tag, ts, tn);
        tag[tn] = 0;
        if (!strcmp(tag, "date")) {
            type = MADB_TYPE_DATE;
            ncomp = 3;
        } else if (!strcmp(tag, "datetime")) {
            type = MADB_TYPE_DATETIME;
            ncomp = 7;
        } else if (!strcmp(tag, "time")) {
            type = MADB_TYPE_TIME;
            ncomp = 5;
        } else {
            goto bad;
        }
        memset(&tm, 0, sizeof tm);
        for (k = 0; k < ncomp; k++) {
            pyl_value c = api->getitem(vm, v, api->new_int(vm, k + 1), &err);
            int okc = 0;
            if (err)
                goto bad;
            a[k] = api->as_int(vm, c, &okc);
            if (!okc)
                goto bad;
        }
        if (type == MADB_TYPE_DATE) {
            tm.year = (unsigned int)a[0];
            tm.month = (unsigned int)a[1];
            tm.day = (unsigned int)a[2];
            tm.time_type = 0;
        } else if (type == MADB_TYPE_DATETIME) {
            tm.year = (unsigned int)a[0];
            tm.month = (unsigned int)a[1];
            tm.day = (unsigned int)a[2];
            tm.hour = (unsigned int)a[3];
            tm.minute = (unsigned int)a[4];
            tm.second = (unsigned int)a[5];
            tm.second_part = (unsigned long)a[6];
            tm.time_type = 1;
        } else {
            tm.neg = a[0] ? 1 : 0;
            tm.hour = (unsigned int)a[1];
            tm.minute = (unsigned int)a[2];
            tm.second = (unsigned int)a[3];
            tm.second_part = (unsigned long)a[4];
            tm.time_type = 2;
        }
        pv->t = tm;
        b->buffer_type = type;
        b->buffer = &pv->t;
        return;
    bad:
        madb_raise_builtin(api, vm, "TypeError", "mariadb: malformed temporal parameter at index %u", i);
        return;
        return;
    }
    default:
        madb_raise_builtin(api, vm, "TypeError", "mariadb: unsupported parameter type at index %u", i);
        return;
    }
}

// ---- 生命周期 ----

// 预编译失败：先抓错误再关句柄（错误是 C++ 异常，MYSQL_STMT 必须先释放）
static void stmt_fail_prepare(const pyl_ApiV1 *api, pyl_vm *vm, madb_stmt *st) {
    unsigned int e = g_ma.stmt_errno(st);
    const char *em = g_ma.stmt_error(st), *es = g_ma.stmt_sqlstate(st);
    char msg[512], ss[16];
    snprintf(msg, sizeof msg, "%s", (em && *em) ? em : "unknown error");
    snprintf(ss, sizeof ss, "%s", (es && *es) ? es : "HY000");
    g_ma.stmt_close(st);
    madb_raise_errno(api, vm, e, ss, msg);
    return;
}

// 关底层语句。库规定"别的语句无待决结果"时才允许 free_result / stmt_close：本语句
// 的待决结果先释放；仍失败（别的语句占着连接）就把整条连接的待决结果清掉。
// 🔴mysql_stmt_close 即使返回非零也已释放句柄（Connector/C 契约）：只调一次，
// 二次调用必是 double-free/UAF。
static void stmt_close_lib(MadbStmt *s) {
    if (!s->stmt)
        return;
    s->gen++;
    if (!s->conn->closed && s->conn->db) {
        if (s->has_result && g_ma.stmt_free_result(s->stmt) != 0)
            madb_conn_clear_pending(s->conn); // 别的语句占着连接：清掉再关（close 本身只一次）
        g_ma.stmt_close(s->stmt);
    } else {
        g_ma.stmt_close(s->stmt); // 连接已关：库已让语句失效，这里只负责释放内存
    }
    s->stmt = NULL;
    s->has_result = 0;
}

// 释放全部 C 资源（不碰连接链表与引用计数）
static void stmt_free_resources(MadbStmt *s) {
    unsigned int i;
    if (s->stmt)
        g_ma.stmt_close(s->stmt);
    madb_fields_free(s->fields);
    free(s->rbind);
    free(s->rlen);
    free(s->rnull);
    if (s->pval) // calloc 部分成功（pval 为 NULL）时也要能走到这里
        for (i = 0; i < s->nparams; i++)
            free(s->pval[i].s);
    free(s->pbind);
    free(s->pval);
    free(s->pcap);
    free(s->cbuf);
}

static void stmt_free(void *self) {
    MadbStmt *s = (MadbStmt *)self;
    stmt_close_lib(s);
    madb_unlink_stmt(s);
    madb_conn_unref(s->conn);
    stmt_free_resources(s);
    free(s);
}

pyl_value madb_stmt_new(const pyl_ApiV1 *api, pyl_vm *vm, MadbConn *c, const char *sql, unsigned long len, int cursor) {
    madb_stmt *st;
    MadbStmt *s;
    unsigned long np;
    madb_check_conn(api, vm, c);
    if (api->pending(vm))
        return PYL_UNDEF;
    madb_conn_clear_pending(c);
    st = g_ma.stmt_init(c->db);
    if (!st) {
        madb_raise_err(api, vm, c->db, NULL);
        return PYL_UNDEF;
    }
    if (cursor) {
        unsigned long ct = MADB_CURSOR_TYPE_READ_ONLY;
        g_ma.stmt_attr_set(st, MADB_STMT_ATTR_CURSOR_TYPE, &ct);
    }
    if (g_ma.stmt_prepare(st, sql, len)) {
        stmt_fail_prepare(api, vm, st);
        return PYL_UNDEF;
    }
    s = (MadbStmt *)calloc(1, sizeof *s);
    if (!s) {
        g_ma.stmt_close(st);
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return PYL_UNDEF;
    }
    s->conn = c;
    s->stmt = st;
    s->cursor = cursor ? 1 : 0;
    madb_link_stmt(c, s);
    madb_conn_ref(c);
    np = g_ma.stmt_param_count(st);
    if (np) {
        s->nparams = (unsigned int)np;
        s->pbind = (madb_bind *)calloc(np, sizeof(madb_bind));
        s->pval = (MadbStmt::MadbPVal *)calloc(np, sizeof(MadbStmt::MadbPVal));
        s->pcap = (unsigned long *)calloc(np, sizeof(unsigned long));
        if (!s->pbind || !s->pval || !s->pcap) {
            stmt_close_lib(s);
            madb_unlink_stmt(s);
            madb_conn_unref(c);
            stmt_free_resources(s);
            free(s);
            madb_raise_builtin(api, vm, "MemoryError", "out of memory");
            return PYL_UNDEF;
        }
    }
    return madb_new_object(api, vm, &MADB_STMT_HOOKS, s, stmt_free);
}

// execute(params)：params 是脚本层归一后的参数序列；无参数语句可省略或传 None
static pyl_value stmt_execute(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbStmt *s = (MadbStmt *)user;
    pyl_value params;
    int64_t n = 0;
    int err = 0, i, t;
    (void)ab;
    (void)kw;
    stmt_check(api, vm, s);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (s->busy || s->conn->in_fetch || s->conn->active) {
        madb_raise_db(api, vm, "ProgrammingError", "Recursive use of prepared statement is not allowed");
        return PYL_UNDEF;
    }
    MadbStmtBusyGuard busy(s);
    MadbActiveGuard active(s->conn);
    // 同连接不得有待决结果（含本语句上一次的结果），否则库直接报 CR_COMMANDS_OUT_OF_SYNC
    madb_conn_clear_pending(s->conn);
    params = nargs >= 1 ? api->arg(vm, 0) : PYL_NONE;
    t = params == PYL_NONE ? PYL_T_NONE : api->type(vm, params);
    if (t == PYL_T_NONE) {
        if (s->nparams) {
            madb_raise_db(api, vm, "ProgrammingError", "Incorrect number of parameters: expected %u, got 0",
                          s->nparams);
            return PYL_UNDEF;
        }
    } else if (t == PYL_T_LIST || t == PYL_T_TUPLE) {
        n = api->len(vm, params, &err);
        if (err || n != (int64_t)s->nparams) {
            madb_raise_db(api, vm, "ProgrammingError", "Incorrect number of parameters: expected %u, got %lld",
                          s->nparams, err ? -1LL : (long long)n);
            return PYL_UNDEF;
        }
        uint32_t mk = api->temp_mark(vm); // 每参的临时句柄在缓冲拷贝后即可释放
        for (i = 0; i < n; i++) {
            pyl_value v;
            if ((i & 1023) == 0)
                api->gc_poll(vm); // getitem 造保护 thunk；params 在实参区有根
            if (s->dead || !s->stmt || s->conn->closed || !s->conn->db) {
                madb_raise_db(api, vm, "ProgrammingError", "Prepared statement is closed");
                return PYL_UNDEF;
            }
            v = api->getitem(vm, params, api->new_int(vm, i), &err);
            if (err) {
                madb_raise_builtin(api, vm, "TypeError", "mariadb: cannot read parameter %d", i);
                return PYL_UNDEF;
            }
            if (s->dead || !s->stmt || s->conn->closed || !s->conn->db) {
                madb_raise_db(api, vm, "ProgrammingError", "Prepared statement is closed");
                return PYL_UNDEF;
            }
            bind_param(api, vm, s, (unsigned int)i, v);
            if (api->pending(vm))
                return PYL_UNDEF;
            if (s->dead || !s->stmt || s->conn->closed || !s->conn->db) {
                madb_raise_db(api, vm, "ProgrammingError", "Prepared statement is closed");
                return PYL_UNDEF;
            }
            api->temp_release(vm, mk);
        }
        if (s->dead || !s->stmt || s->conn->closed || !s->conn->db) {
            madb_raise_db(api, vm, "ProgrammingError", "Prepared statement is closed");
            return PYL_UNDEF;
        }
        if (g_ma.stmt_bind_param(s->stmt, s->pbind)) {
            madb_raise_err(api, vm, NULL, s->stmt);
            return PYL_UNDEF;
        }
    } else {
        madb_raise_builtin(api, vm, "TypeError", "mariadb: parameters must be a sequence");
        return PYL_UNDEF;
    }
    if (g_ma.stmt_execute(s->stmt)) {
        madb_raise_err(api, vm, NULL, s->stmt);
        return PYL_UNDEF;
    }
    s->executed = 1;
    snapshot_stmt(s);
    stmt_load_result(api, vm, s);
    if (api->pending(vm))
        return PYL_UNDEF;
    return PYL_NONE;
}

// 装载当前结果集：拷贝列元数据 + 结果哑绑定 + mysql_stmt_bind_result（失败即抛错）
static void stmt_load_result(const pyl_ApiV1 *api, pyl_vm *vm, MadbStmt *s) {
    unsigned int nf = g_ma.stmt_field_count(s->stmt);
    s->gen++;
    madb_field *f = g_ma.stmt_fetch_fields(s->stmt);
    madb_fields_free(s->fields);
    s->fields = NULL;
    s->nfields = 0;
    s->has_result = nf > 0;
    s->stored = 0;
    s->eof = nf == 0;
    if (!nf)
        return;
    s->nfields = nf;
    s->fields = madb_fields_copy(f, nf);
    if (!s->fields || !stmt_bind_results(s)) {
        stmt_release_result(s);
        madb_fields_free(s->fields);
        s->fields = NULL;
        s->nfields = 0;
        madb_raise_builtin(api, vm, "MemoryError", "out of memory");
        return;
    }
    if (g_ma.stmt_bind_result(s->stmt, s->rbind)) {
        // 绑定失败后结果集不可用：不得遗留 has_result=1（M21）
        stmt_release_result(s);
        madb_fields_free(s->fields);
        s->fields = NULL;
        s->nfields = 0;
        madb_raise_err(api, vm, NULL, s->stmt);
        return;
    }
}

// ---- 取值 ----

// 第 i 列的值：哑绑定阶段已记下 NULL 位与原始长度；这里按列类型给临时 MYSQL_BIND，
// 让库从行缓冲重新取这一列。整数/浮点取原生定长；其余（文本、DECIMAL、日期时间、
// BLOB、JSON…）一律取成字符串再走文本转换——库会按列类型把日期时间格式化成文本。
static pyl_value stmt_col(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, unsigned int i, void *ud) {
    MadbStmt *s = (MadbStmt *)ud;
    madb_bind b;
    int64_t iv = 0;
    float fv = 0;
    double dv = 0;
    madb_bool is_null = 0, berr = 0;
    unsigned long len = 0;
    if (s->rnull[i])
        return PYL_NONE;
    memset(&b, 0, sizeof b);
    b.is_null = &is_null;
    b.error = &berr;
    b.length = &len;
    switch (f->type) {
    case MADB_TYPE_TINY:
    case MADB_TYPE_SHORT:
    case MADB_TYPE_INT24:
    case MADB_TYPE_LONG:
    case MADB_TYPE_LONGLONG:
    case MADB_TYPE_YEAR:
        b.buffer_type = MADB_TYPE_LONGLONG;
        b.is_unsigned = (f->flags & MADB_UNSIGNED_FLAG) ? 1 : 0;
        b.buffer = &iv;
        b.buffer_length = (unsigned long)sizeof iv;
        if (g_ma.stmt_fetch_column(s->stmt, &b, i, 0)) {
            madb_raise_err(api, vm, NULL, s->stmt);
            return PYL_UNDEF;
        }
        return is_null ? PYL_NONE : madb_value_int(api, vm, f, (uint64_t)iv);
    case MADB_TYPE_FLOAT:
        b.buffer_type = MADB_TYPE_FLOAT;
        b.buffer = &fv;
        b.buffer_length = (unsigned long)sizeof fv;
        if (g_ma.stmt_fetch_column(s->stmt, &b, i, 0)) {
            madb_raise_err(api, vm, NULL, s->stmt);
            return PYL_UNDEF;
        }
        return is_null ? PYL_NONE : api->new_float(fv);
    case MADB_TYPE_DOUBLE:
        b.buffer_type = MADB_TYPE_DOUBLE;
        b.buffer = &dv;
        b.buffer_length = (unsigned long)sizeof dv;
        if (g_ma.stmt_fetch_column(s->stmt, &b, i, 0)) {
            madb_raise_err(api, vm, NULL, s->stmt);
            return PYL_UNDEF;
        }
        return is_null ? PYL_NONE : api->new_float(dv);
    case MADB_TYPE_DATE:
    case MADB_TYPE_DATETIME:
    case MADB_TYPE_TIMESTAMP:
    case MADB_TYPE_TIME: {
        // 二进制协议的时间类型直接取 MYSQL_TIME 构造，免"格式化成文本再解析"两趟
        madb_time tm;
        memset(&tm, 0, sizeof tm);
        b.buffer_type = (unsigned int)f->type;
        b.buffer = &tm;
        b.buffer_length = (unsigned long)sizeof tm;
        if (g_ma.stmt_fetch_column(s->stmt, &b, i, 0)) {
            madb_raise_err(api, vm, NULL, s->stmt);
            return PYL_UNDEF;
        }
        if (is_null)
            return PYL_NONE;
        if (berr || len > sizeof tm) {
            madb_raise_db(api, vm, "DataError", "invalid temporal value");
            return PYL_UNDEF;
        }
        {
            pyl_value v = madb_value_time(api, vm, f, &tm);
            if (v != PYL_UNDEF)
                return v; // UNDEF = 构造类缺失：回落文本路径（同文本协议）
        }
        goto text_path;
    }
    default: {
        unsigned long need, cap;
    text_path:
        // 日期时间类的原始长度是二进制字节数，取成文本后更长：保底 64 字节
        need = s->rlen[i];
        if (need == (unsigned long)-1)
            need = 64; // 库未给长度：走保底，靠下方 berr/len 复核
        cap = need + 1 > 64 ? need + 1 : 64;
        if (s->ccap < cap) {
            void *p = realloc(s->cbuf, cap);
            if (!p) {
                madb_raise_builtin(api, vm, "MemoryError", "out of memory");
                return PYL_UNDEF;
            }
            s->cbuf = p;
            s->ccap = cap;
        }
        b.buffer_type = MADB_TYPE_STRING;
        b.buffer = s->cbuf;
        b.buffer_length = cap;
        if (g_ma.stmt_fetch_column(s->stmt, &b, i, 0)) {
            madb_raise_err(api, vm, NULL, s->stmt);
            return PYL_UNDEF;
        }
        if (is_null)
            return PYL_NONE;
        // 截断：库把完整长度写进 len 并置 berr，但只拷了 cap 字节。必须先扩容再重取，
        // 绝不能拿 len 去读旧缓冲（越界读）；len==(unsigned long)-1 是异常哨兵，直接拒绝。
        if (berr || len > cap) {
            unsigned long ncap;
            void *p;
            if (len == (unsigned long)-1 || len >= (unsigned long)-2) {
                madb_raise_db(api, vm, "DataError", "invalid column length");
                return PYL_UNDEF;
            }
            ncap = len + 1;
            p = realloc(s->cbuf, ncap);
            if (!p) {
                madb_raise_builtin(api, vm, "MemoryError", "out of memory");
                return PYL_UNDEF;
            }
            s->cbuf = p;
            s->ccap = ncap;
            berr = 0;
            len = 0;
            b.buffer = s->cbuf;
            b.buffer_length = ncap;
            if (g_ma.stmt_fetch_column(s->stmt, &b, i, 0)) {
                madb_raise_err(api, vm, NULL, s->stmt);
                return PYL_UNDEF;
            }
            if (is_null)
                return PYL_NONE;
            if (berr || len > ncap) {
                madb_raise_db(api, vm, "DataError", "column value truncated");
                return PYL_UNDEF;
            }
        }
        return madb_value_text(api, vm, f, (const char *)s->cbuf, len);
    }
    }
}

// ---- 取行 ----

// 取一行：行 / None（没有待取的行）。命名元组构造失败返回 PYL_UNDEF、*perr 为异常
static pyl_value stmt_fetch_one(const pyl_ApiV1 *api, pyl_vm *vm, MadbStmt *s, int rowtype, pyl_value named_cls,
                                pyl_value *perr) {
    int rc;
    *perr = PYL_NONE;
    if (s->busy || s->conn->in_fetch || s->conn->active) {
        madb_raise_db(api, vm, "ProgrammingError", "fetch_row() is not allowed during an active statement operation");
        return PYL_UNDEF;
    }
    MadbStmtBusyGuard busy(s);
    MadbActiveGuard active(s->conn);
    if (s->dead || !s->stmt) {
        madb_raise_db(api, vm, "ProgrammingError", "Prepared statement is closed");
        return PYL_UNDEF;
    }
    if (!s->has_result || s->eof)
        return PYL_NONE;
    rc = g_ma.stmt_fetch(s->stmt);
    if (rc == MADB_STMT_NO_DATA) {
        s->eof = 1;
        return PYL_NONE;
    }
    if (rc == 1) {
        s->eof = 1;
        madb_raise_err(api, vm, NULL, s->stmt);
        return PYL_UNDEF;
    }
    // 行构造期脚本构造器（Decimal/日期类）可重入：守卫期间借 clear_pending/close 保护语句结果
    s->conn->in_fetch++;
    pyl_value out = madb_build_row(api, vm, s->fields, s->nfields, stmt_col, s, rowtype, named_cls, perr);
    s->conn->in_fetch--;
    return out;
}

// fetch_row(rowtype, named_cls)
static pyl_value stmt_fetch_row(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbStmt *s = (MadbStmt *)user;
    pyl_value err = PYL_NONE, out;
    MADB_UNUSED(ab, nargs, kw);
    out =
        stmt_fetch_one(api, vm, s, madb_rowtype_arg(api, vm, nargs, 0), nargs >= 2 ? api->arg(vm, 1) : PYL_NONE, &err);
    if (out == PYL_UNDEF) {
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
static pyl_value stmt_fetch_rows(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbStmt *s = (MadbStmt *)user;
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
    list = api->new_list(vm);
    if (api->pending(vm))
        return PYL_UNDEF;
    uint32_t mk = api->temp_mark(vm); // 每行结束释放该行的临时句柄（list 在水位之前）
    int64_t nrow = 0;
    uint64_t gen0 = s->gen;
    while (n < 0 || n > 0) {
        pyl_value row = stmt_fetch_one(api, vm, s, rowtype, named_cls, &err);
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
            if (s->gen != gen0 || s->dead || !s->stmt || !s->conn || s->conn->closed) {
                madb_raise_db(api, vm, "ProgrammingError", "statement changed during fetch_rows()");
                return PYL_UNDEF;
            }
        }
        if (n > 0)
            n--;
    }
    return list;
}

// ---- 多结果集 ----

// next_result() → True 取到下一个结果集 / False 没有更多。库在内部先冲刷上一个
// 结果集的剩余行，所以非缓冲的未读行到此为止会被丢弃（连接才能继续收包）。
static pyl_value stmt_next_result(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbStmt *s = (MadbStmt *)user;
    int rc;
    MADB_UNUSED(ab, nargs, kw);
    stmt_check(api, vm, s);
    if (api->pending(vm))
        return PYL_UNDEF;
    if (!s->conn->db || s->conn->closed) {
        madb_raise_db(api, vm, "ProgrammingError", "Connection not open");
        return PYL_UNDEF;
    }
    if (s->busy || s->conn->active) {
        madb_raise_db(api, vm, "ProgrammingError", "next_result() is not allowed during an active statement operation");
        return PYL_UNDEF;
    }
    if (s->conn->in_fetch) {
        madb_raise_db(api, vm, "ProgrammingError", "next_result() is not allowed during row fetch");
        return PYL_UNDEF;
    }
    if (!g_ma.stmt_more_results(s->stmt))
        return PYL_FALSE;
    rc = g_ma.stmt_next_result(s->stmt);
    if (rc == -1)
        return PYL_FALSE;
    if (rc != 0) {
        madb_raise_err(api, vm, NULL, s->stmt);
        return PYL_UNDEF;
    }
    snapshot_stmt(s);
    stmt_load_result(api, vm, s);
    if (api->pending(vm))
        return PYL_UNDEF;
    return PYL_TRUE;
}

// ---- 状态与元数据 ----

#define STMT_GETTER(fn, body)                                                                                          \
    static pyl_value fn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {            \
        MadbStmt *s = (MadbStmt *)user;                                                                                \
        (void)api;                                                                                                     \
        (void)vm;                                                                                                      \
        (void)ab;                                                                                                      \
        (void)nargs;                                                                                                   \
        (void)kw;                                                                                                      \
        body;                                                                                                          \
    }

STMT_GETTER(stmt_param_count, return api->new_int(vm, s->nparams))
STMT_GETTER(stmt_field_count, return api->new_int(vm, s->nfields))
// 影响行数按有符号返回：无影响行数的语句（如 SELECT）库给 (unsigned long long)-1 → -1
STMT_GETTER(stmt_affected_rows, return api->new_int(vm, (int64_t)s->affected))
STMT_GETTER(stmt_insert_id, return api->new_int_u64(vm, s->insert_id))
STMT_GETTER(stmt_warning_count, return api->new_int(vm, s->warnings))
STMT_GETTER(stmt_server_status, return api->new_int(vm, s->server_status))
STMT_GETTER(stmt_description, return madb_description(api, vm, s->fields, s->nfields, madb_mbmaxlen(s->conn)))
STMT_GETTER(stmt_metadata, return madb_metadata(api, vm, s->fields, s->nfields))
STMT_GETTER(stmt_errno, return api->new_int(vm, s->stmt ? g_ma.stmt_errno(s->stmt) : 0))
STMT_GETTER(stmt_sqlstate, {
    const char *x = s->stmt ? g_ma.stmt_sqlstate(s->stmt) : "HY000";
    return api->new_str(vm, x, strlen(x));
})
STMT_GETTER(stmt_error, {
    const char *x = s->stmt ? g_ma.stmt_error(s->stmt) : "";
    return api->new_str(vm, x, strlen(x));
})
STMT_GETTER(stmt_more_results, return (s->stmt && g_ma.stmt_more_results(s->stmt)) ? PYL_TRUE : PYL_FALSE)
STMT_GETTER(stmt_cursor, return s->cursor ? PYL_TRUE : PYL_FALSE)

// close()：释放底层语句；之后本对象不可再用（脚本层换新语句）
static pyl_value stmt_close(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    MadbStmt *s = (MadbStmt *)user;
    (void)ab;
    (void)nargs;
    (void)kw;
    if (s->busy || s->conn->in_fetch || s->conn->active) {
        madb_raise_db(api, vm, "ProgrammingError", "statement cannot be closed during an active connection operation");
        return PYL_UNDEF;
    }
    stmt_close_lib(s);
    return PYL_NONE;
}

static pyl_value stmt_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    if (!strcmp(name, "execute"))
        return api->new_function(vm, stmt_execute, self);
    if (!strcmp(name, "fetch_row"))
        return api->new_function(vm, stmt_fetch_row, self);
    if (!strcmp(name, "fetch_rows"))
        return api->new_function(vm, stmt_fetch_rows, self);
    if (!strcmp(name, "next_result"))
        return api->new_function(vm, stmt_next_result, self);
    if (!strcmp(name, "param_count"))
        return api->new_function(vm, stmt_param_count, self);
    if (!strcmp(name, "field_count"))
        return api->new_function(vm, stmt_field_count, self);
    if (!strcmp(name, "affected_rows"))
        return api->new_function(vm, stmt_affected_rows, self);
    if (!strcmp(name, "insert_id"))
        return api->new_function(vm, stmt_insert_id, self);
    if (!strcmp(name, "warning_count"))
        return api->new_function(vm, stmt_warning_count, self);
    if (!strcmp(name, "server_status"))
        return api->new_function(vm, stmt_server_status, self);
    if (!strcmp(name, "description"))
        return api->new_function(vm, stmt_description, self);
    if (!strcmp(name, "metadata"))
        return api->new_function(vm, stmt_metadata, self);
    if (!strcmp(name, "errno"))
        return api->new_function(vm, stmt_errno, self);
    if (!strcmp(name, "sqlstate"))
        return api->new_function(vm, stmt_sqlstate, self);
    if (!strcmp(name, "error"))
        return api->new_function(vm, stmt_error, self);
    if (!strcmp(name, "more_results"))
        return api->new_function(vm, stmt_more_results, self);
    if (!strcmp(name, "cursor"))
        return api->new_function(vm, stmt_cursor, self);
    if (!strcmp(name, "close"))
        return api->new_function(vm, stmt_close, self);
    *err = 1;
    return PYL_NONE;
}

const pyl_obj_hooks MADB_STMT_HOOKS = {sizeof(pyl_obj_hooks), "mariadb.stmt", stmt_getattr, NULL, stmt_free};

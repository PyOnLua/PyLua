// mariadb_conv.cpp — _mariadb.pil：字段元数据副本与取值转换（文本/二进制协议共用）
// ============================================================================
// 取值规则（对齐 MariaDB Connector/Python 1.1 的主路径）：
//   整数类 → int（无符号列走 u64）；FLOAT/DOUBLE → float；DECIMAL → Decimal；
//   DATE → date、DATETIME/TIMESTAMP → datetime、TIME → timedelta（零值/非法 → None）；
//   二进制字符集（63）的 BLOB/BIT/GEOMETRY → bytes，其余 → str；NULL → None。
// 构造脚本值一律经 pcall：构造类由脚本前端 set_types 挂到模块属性上。组行途中
// 这里不抛错——类缺失返回 PYL_UNDEF（调用方回落
// str），构造抛错（如 0000-00-00）返回 None。
// GC 纪律：返回值是句柄（本身即根），跨分配点持有无需额外操作；长循环注意 temp_release；
// new_tuple 构造期无 GC 点（C 数组里的值已挂根即可直接组元组）。
// ============================================================================

#include "mariadb_internal.h"

#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------- 字段副本

// MYSQL_FIELD 数组 + 全部字符串一次分配（头之后按 16 字节对齐放字符串区）
MadbField *madb_fields_copy(const madb_field *src, unsigned int n) {
    size_t total = 0, hdr;
    unsigned int i;
    int k;
    MadbField *out;
    char *p;
    if (!n || !src)
        return NULL;
    for (i = 0; i < n; i++) {
        const char *s[7] = {src[i].name, src[i].org_name, src[i].table, src[i].org_table,
                            src[i].db,   src[i].catalog,  src[i].def};
        for (k = 0; k < 7; k++)
            total += strlen(s[k] ? s[k] : "") + 1;
    }
    hdr = ((size_t)n * sizeof(MadbField) + 15u) & ~(size_t)15u;
    out = (MadbField *)malloc(hdr + total);
    if (!out)
        return NULL;
    memset(out, 0, (size_t)n * sizeof(MadbField));
    p = (char *)out + hdr;
    for (i = 0; i < n; i++) {
        const madb_field *s = &src[i];
        MadbField *d = &out[i];
        const char *from[7] = {s->name, s->org_name, s->table, s->org_table, s->db, s->catalog, s->def};
        char **to[7] = {&d->name, &d->org_name, &d->table, &d->org_table, &d->db, &d->catalog, &d->def};
        for (k = 0; k < 7; k++) {
            size_t l = strlen(from[k] ? from[k] : "");
            memcpy(p, from[k] ? from[k] : "", l);
            p[l] = 0;
            *to[k] = p;
            p += l + 1;
        }
        d->length = s->length;
        d->max_length = s->max_length;
        d->flags = s->flags;
        d->decimals = s->decimals;
        d->charsetnr = s->charsetnr;
        d->type = s->type;
    }
    return out;
}

void madb_fields_free(MadbField *f) { free(f); }

// ---------------------------------------------------------------- 构造类调用

pyl_value madb_call_ctor(const pyl_ApiV1 *api, pyl_vm *vm, const char *attr, const pyl_value *args, int n) {
    pyl_value cls = madb_type_cls(api, vm, attr);
    int err = 0;
    pyl_value v;
    if (cls == PYL_NONE || cls == PYL_UNDEF || api->pending(vm))
        return PYL_UNDEF;
    v = api->pcall(vm, cls, args, n, &err);
    return err ? PYL_UNDEF : v;
}

// 全整数实参的构造（分量都很小：new_int 不分配，实参无需挂根）
static pyl_value ctor_ints(const pyl_ApiV1 *api, pyl_vm *vm, const char *attr, const int64_t *a, int n) {
    pyl_value args[8];
    int i;
    for (i = 0; i < n && i < 8; i++)
        args[i] = api->new_int(vm, a[i]);
    return madb_call_ctor(api, vm, attr, args, n);
}

// timedelta(days, seconds, microseconds)：由总微秒数拆分；负值三分量同取负
// （timedelta 归一化后即为精确相反数）
static pyl_value make_timedelta(const pyl_ApiV1 *api, pyl_vm *vm, unsigned long long total_us, int neg) {
    int64_t a[3];
    a[0] = (int64_t)(total_us / 86400000000ULL);
    total_us %= 86400000000ULL;
    a[1] = (int64_t)(total_us / 1000000ULL);
    a[2] = (int64_t)(total_us % 1000000ULL);
    if (neg) {
        a[0] = -a[0];
        a[1] = -a[1];
        a[2] = -a[2];
    }
    return ctor_ints(api, vm, "_t_timedelta", a, 3);
}

pyl_value madb_value_decimal(const pyl_ApiV1 *api, pyl_vm *vm, const char *s, unsigned long len) {
    pyl_value str = api->new_str(vm, s, len); // 分配点
    pyl_value v = madb_call_ctor(api, vm, "_t_decimal", &str, 1);
    return v;
}

// ---------------------------------------------------------------- 取值构造

pyl_value madb_value_int(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, uint64_t v) {
    if (f && (f->flags & MADB_UNSIGNED_FLAG))
        return api->new_int_u64(vm, v);
    return api->new_int(vm, (int64_t)v);
}

// 二进制字符集 → bytes，其余 → str
static pyl_value raw_value(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, const char *data, unsigned long len) {
    if (f && f->charsetnr == MADB_BINARY_CHARSETNR)
        return api->new_bytes(vm, data ? data : "", (size_t)len);
    return api->new_str(vm, data ? data : "", (size_t)len);
}

pyl_value madb_value_time(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, const madb_time *tm) {
    pyl_value v;
    switch (f->type) {
    case MADB_TYPE_DATE: {
        int64_t a[3] = {tm->year, tm->month, tm->day};
        pyl_value tc;
        if (!tm->year && !tm->month && !tm->day)
            return PYL_NONE; // 0000-00-00
        tc = madb_type_cls(api, vm, "_t_date");
        if (tc == PYL_NONE || tc == PYL_UNDEF || api->pending(vm))
            return PYL_UNDEF;
        v = ctor_ints(api, vm, "_t_date", a, 3);
        break;
    }
    case MADB_TYPE_DATETIME:
    case MADB_TYPE_TIMESTAMP: {
        int64_t a[7] = {tm->year, tm->month, tm->day, tm->hour, tm->minute, tm->second, (int64_t)tm->second_part};
        pyl_value tc;
        if (!tm->year && !tm->month && !tm->day)
            return PYL_NONE;
        tc = madb_type_cls(api, vm, "_t_datetime");
        if (tc == PYL_NONE || tc == PYL_UNDEF || api->pending(vm))
            return PYL_UNDEF;
        v = ctor_ints(api, vm, "_t_datetime", a, 7);
        break;
    }
    case MADB_TYPE_TIME: {
        unsigned long long us =
            ((unsigned long long)tm->hour * 3600ULL + (unsigned long long)tm->minute * 60ULL + tm->second) *
                1000000ULL +
            tm->second_part;
        return make_timedelta(api, vm, us, tm->neg);
    }
    default:
        return PYL_UNDEF;
    }
    return v == PYL_UNDEF ? PYL_NONE : v; // 非法日期 → None（上游同）
}

// ---- 文本解析 ----

static int digits_uint(const char *s, size_t n, unsigned int *out) {
    unsigned int v = 0;
    size_t i;
    if (!n || n > 9)
        return 0;
    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return 0;
        v = v * 10u + (unsigned int)(s[i] - '0');
    }
    *out = v;
    return 1;
}

// "HH:MM:SS"（起点在时字段）
static int parse_hms(const char *s, size_t len, unsigned int *h, unsigned int *m, unsigned int *sec, size_t *used) {
    size_t i = 0, a = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9')
        i++;
    if (i == a || i >= len || s[i] != ':' || !digits_uint(s + a, i - a, h))
        return 0;
    i++;
    a = i;
    while (i < len && s[i] >= '0' && s[i] <= '9')
        i++;
    if (i - a != 2 || i >= len || s[i] != ':' || !digits_uint(s + a, 2, m))
        return 0;
    i++;
    a = i;
    while (i < len && s[i] >= '0' && s[i] <= '9')
        i++;
    if (i - a != 2 || !digits_uint(s + a, 2, sec))
        return 0;
    *used = i;
    return 1;
}

// 小数部分 ".f…"：按位数右补零到微秒（".5" = 500000）
static int parse_fraction(const char *s, size_t len, unsigned long *us) {
    size_t i = 1, k = 0;
    unsigned long v = 0;
    if (len < 2 || s[0] != '.')
        return 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
        if (k < 6)
            v = v * 10u + (unsigned long)(s[i] - '0');
        k++;
        i++;
    }
    if (i != len || !k)
        return 0; // 尾部有多余字符：不认
    while (k < 6) {
        v *= 10u;
        k++;
    }
    *us = v;
    return 1;
}

// 文本协议的日期时间格："YYYY-MM-DD[ HH:MM:SS[.f…]]" / "[-]HH:MM:SS[.f…]"
static pyl_value text_time_value(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, const char *s,
                                 unsigned long len) {
    madb_time tm;
    unsigned int h, m, sec;
    size_t used = 0;
    memset(&tm, 0, sizeof tm);
    if (f->type == MADB_TYPE_TIME) {
        size_t off = 0;
        if (len && s[0] == '-') {
            tm.neg = 1;
            off = 1;
        }
        if (!parse_hms(s + off, (size_t)len - off, &h, &m, &sec, &used))
            return PYL_UNDEF;
        if (used + off < len && !parse_fraction(s + off + used, (size_t)len - off - used, &tm.second_part))
            return PYL_UNDEF;
        tm.hour = h;
        tm.minute = m;
        tm.second = sec;
        tm.time_type = 2;
        return madb_value_time(api, vm, f, &tm);
    }
    if (len < 10 || s[4] != '-' || s[7] != '-' || !digits_uint(s, 4, &tm.year) || !digits_uint(s + 5, 2, &tm.month) ||
        !digits_uint(s + 8, 2, &tm.day))
        return PYL_UNDEF;
    if (len >= 19 && s[10] == ' ') {
        if (!parse_hms(s + 11, (size_t)len - 11, &h, &m, &sec, &used))
            return PYL_UNDEF;
        if (11 + used < len && !parse_fraction(s + 11 + used, (size_t)len - 11 - used, &tm.second_part))
            return PYL_UNDEF;
        tm.hour = h;
        tm.minute = m;
        tm.second = sec;
        tm.time_type = 1;
    } else if (len != 10) {
        return PYL_UNDEF;
    }
    return madb_value_time(api, vm, f, &tm);
}

pyl_value madb_value_text(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, const char *data, unsigned long len) {
    pyl_value v;
    char buf[64];
    switch (f->type) {
    case MADB_TYPE_TINY:
    case MADB_TYPE_SHORT:
    case MADB_TYPE_LONG:
    case MADB_TYPE_LONGLONG:
    case MADB_TYPE_INT24:
    case MADB_TYPE_YEAR:
        if (len < sizeof buf) {
            char *end = NULL;
            unsigned long long u;
            memcpy(buf, data, (size_t)len);
            buf[len] = 0;
            u = strtoull(buf, &end, 10);
            if (end != buf && !*end)
                return madb_value_int(api, vm, f, u);
        }
        break;
    case MADB_TYPE_FLOAT:
    case MADB_TYPE_DOUBLE:
        if (len < sizeof buf) {
            char *end = NULL;
            double d;
            memcpy(buf, data, (size_t)len);
            buf[len] = 0;
            d = strtod(buf, &end);
            if (end != buf && !*end)
                return api->new_float(d);
        }
        break;
    case MADB_TYPE_NEWDECIMAL:
    case MADB_TYPE_DECIMAL:
        v = madb_value_decimal(api, vm, data, len);
        if (v != PYL_UNDEF)
            return v;
        break;
    case MADB_TYPE_DATE:
    case MADB_TYPE_DATETIME:
    case MADB_TYPE_TIMESTAMP:
    case MADB_TYPE_TIME:
        v = text_time_value(api, vm, f, data, len);
        if (v != PYL_UNDEF)
            return v;
        break;
    default:
        break;
    }
    return raw_value(api, vm, f, data, len);
}

// ---------------------------------------------------------------- 组行

// items 内各值由调用方挂根（namedtuple 形状要把它们交给脚本类构造）。
// 不抛错：命名元组构造失败时返回 PYL_UNDEF、*perr 为异常对象，由调用方释放根后再抛。
pyl_value madb_assemble_row(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n,
                            const pyl_value *items, int rowtype, pyl_value named_cls, pyl_value *perr) {
    pyl_value row;
    unsigned int i;
    if (rowtype == MADB_ROW_DICT) {
        // 本支无重入：new_dict/new_str 不触发 safepoint，dict_set 内部自行保活 d/k/val；
        // 键值都由实参 items 或新建字典可达，无需额外挂根。
        row = api->new_dict(vm);
        for (i = 0; i < n; i++) {
            pyl_value k = api->new_str(vm, fields[i].name, strlen(fields[i].name));
            api->dict_set(vm, row, k, items[i]);
        }
        return row;
    }
    if (rowtype == MADB_ROW_NAMED) {
        int err = 0;
        row = api->pcall(vm, named_cls, items, n, &err);
        if (err) {
            if (perr)
                *perr = row;
            return PYL_UNDEF;
        }
        return row;
    }
    return api->new_tuple(vm, items, n);
}

// ---------------------------------------------------------------- description / metadata

// 一列的 description（上游 1.1 的 11 元组，换算规则同上游 MrdbCursor_description）：
// (name, type, display_size, internal_size, precision, scale, null_ok, flags, table,
//  org_name, org_table)
//   * display_size 取 max(max_length, length)；连接字符集为多字节（如 utf8mb4）时按
//     最大字节长折算成字符数、internal_size 记折算前的字节数，否则 internal_size
//     取类型的定宽打包长度（变长类型记 -1）；
//   * 带小数位的列（decimals 在 1..30）：precision = length、scale = decimals、
//     display_size = precision + 1。
// 整数项不分配；字符串只做 new_*，构造期无 GC 点，整列元组一次成型。
static pyl_value desc_col(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *f, unsigned int mbmaxlen) {
    pyl_value it[11];
    pyl_value col;
    unsigned long display = f->max_length > f->length ? f->max_length : f->length;
    unsigned long precision = 0, decimals = 0;
    int64_t packed;
    if (mbmaxlen > 1) {
        packed = (int64_t)display;
        display /= mbmaxlen;
    } else {
        switch (f->type) { // 库对定宽类型的打包长度（ma_stmt_codec.c 的 pack_len）
        case MADB_TYPE_NULL:
            packed = 0;
            break;
        case MADB_TYPE_TINY:
            packed = 1;
            break;
        case MADB_TYPE_SHORT:
        case MADB_TYPE_YEAR:
            packed = 2;
            break;
        case MADB_TYPE_INT24:
        case MADB_TYPE_LONG:
        case MADB_TYPE_FLOAT:
            packed = 4;
            break;
        case MADB_TYPE_LONGLONG:
        case MADB_TYPE_DOUBLE:
            packed = 8;
            break;
        default:
            packed = -1;
            break;
        }
    }
    if (f->decimals && f->decimals < 31) {
        decimals = f->decimals;
        precision = f->length;
        display = precision + 1;
    }
    it[0] = api->new_str(vm, f->name, strlen(f->name));
    it[1] = api->new_int(vm, f->type);
    it[2] = api->new_int(vm, (int64_t)display);
    it[3] = api->new_int(vm, packed >= 0 ? packed : -1);
    it[4] = api->new_int(vm, (int64_t)precision);
    it[5] = api->new_int(vm, (int64_t)decimals);
    it[6] = (f->flags & MADB_NOT_NULL_FLAG) ? PYL_FALSE : PYL_TRUE;
    it[7] = api->new_int(vm, (int64_t)f->flags);
    it[8] = api->new_str(vm, f->table, strlen(f->table));
    it[9] = api->new_str(vm, f->org_name, strlen(f->org_name));
    it[10] = api->new_str(vm, f->org_table, strlen(f->org_table));
    col = api->new_tuple(vm, it, 11);
    return col;
}

// 连接字符集的最大字节长（description 的显示宽度折算用；缺省 utf8mb4 → 4）
unsigned int madb_mbmaxlen(MadbConn *c) {
    madb_charset_info cs;
    memset(&cs, 0, sizeof cs);
    if (c && c->db)
        g_ma.get_character_set_info(c->db.get(), &cs);
    return cs.mbmaxlen ? cs.mbmaxlen : 4;
}

// 列数 > 64 时的堆数组：逐列取值的 API 调用可能异常（OOM），数组须在落点释放
typedef struct {
    const pyl_ApiV1 *api;
    const MadbField *fields;
    unsigned int n;
    unsigned int mbmaxlen;
    pyl_value *cols;
    pyl_value out;
} DescReq;
static int desc_build_cb(pyl_vm *vm, void *ud) {
    DescReq *d = (DescReq *)ud;
    const pyl_ApiV1 *api = d->api;
    unsigned int i;
    // desc_col 只做 new_*，无 pcall/getitem/gc_poll，构造期没有 GC 点；列元组由 d->cols
    // 暂存到外层 new_tuple 消费，不需要逐列挂根。
    for (i = 0; i < d->n; i++) {
        d->cols[i] = desc_col(api, vm, &d->fields[i], d->mbmaxlen);
        if (api->pending(vm) || d->cols[i] == PYL_UNDEF)
            return -1;
    }
    d->out = api->new_tuple(vm, d->cols, d->n);
    if (api->pending(vm) || d->out == PYL_UNDEF)
        return -1;
    return 0;
}

pyl_value madb_description(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n,
                           unsigned int mbmaxlen) {
    // 每列先组 11 元组（desc_col 内无重入），最后组成外层元组；列数 ≤ 64 用栈区。
    pyl_value cols_stack[64];
    pyl_value *cols = cols_stack;
    pylua::MallocPtr<pyl_value[]> cols_heap; // 列数 > 64 时的堆区（属主）
    DescReq d;
    pyl_value e = PYL_NONE;
    if (!n || !fields)
        return PYL_NONE;
    if (n > 64) {
        cols_heap.reset((pyl_value *)malloc((size_t)n * sizeof(pyl_value)));
        if (!cols_heap) { // OOM 不得静默返回 None（L11）
            madb_raise_builtin(api, vm, "MemoryError", "out of memory");
            return PYL_UNDEF;
        }
        cols = cols_heap.get();
    }
    d.api = api;
    d.fields = fields;
    d.n = n;
    d.mbmaxlen = mbmaxlen;
    d.cols = cols;
    d.out = PYL_NONE;
    if (api->pcall_native(vm, desc_build_cb, &d, &e)) {
        api->raise_value(vm, e);
        return PYL_UNDEF;
    }
    return d.out;
}

// ---------------------------------------------------------------- metadata

static const char *field_str(const MadbField *f, int which) {
    const char *s = NULL;
    switch (which) {
    case 0:
        s = f->catalog;
        break;
    case 1:
        s = f->db;
        break;
    case 2:
        s = f->name;
        break;
    case 3:
        s = f->org_name;
        break;
    case 4:
        s = f->table;
        break;
    case 5:
        s = f->org_table;
        break;
    default:
        break;
    }
    return s ? s : "";
}

static int64_t field_int(const MadbField *f, int which) {
    switch (which) {
    case 0:
        return f->type;
    case 1:
        return (int64_t)f->charsetnr;
    case 2:
        return (int64_t)f->length;
    case 3:
        return (int64_t)f->max_length;
    case 4:
        return (int64_t)f->decimals;
    case 5:
        return (int64_t)f->flags;
    default:
        return 0; // ext_type_or_format：未请求扩展元数据，恒 0
    }
}

// 某一项在各列上的取值组成的元组（列数 ≤ 64 用栈区）
typedef struct {
    const pyl_ApiV1 *api;
    const MadbField *fields;
    unsigned int n;
    int which;
    int is_str;
    pyl_value *v;
    pyl_value out;
} ColReq;
static int col_build_cb(pyl_vm *vm, void *ud) {
    ColReq *r = (ColReq *)ud;
    const pyl_ApiV1 *api = r->api;
    unsigned int i;
    // new_str/new_int 无重入，new_tuple 一次消费全部暂存值——无需挂根。
    for (i = 0; i < r->n; i++) {
        r->v[i] = r->is_str
                      ? api->new_str(vm, field_str(&r->fields[i], r->which), strlen(field_str(&r->fields[i], r->which)))
                      : api->new_int(vm, field_int(&r->fields[i], r->which));
        if (api->pending(vm) || r->v[i] == PYL_UNDEF)
            return -1;
    }
    r->out = api->new_tuple(vm, r->v, r->n);
    if (api->pending(vm) || r->out == PYL_UNDEF)
        return -1;
    return 0;
}

static pyl_value col_tuple(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n, int which,
                           int is_str) {
    pyl_value v_stack[64];
    pyl_value *v = v_stack;
    pylua::MallocPtr<pyl_value[]> v_heap; // 列数 > 64 时的堆区（属主）
    ColReq r;
    pyl_value e = PYL_NONE;
    if (n > 64) {
        v_heap.reset((pyl_value *)malloc((size_t)n * sizeof(pyl_value)));
        if (!v_heap) {
            madb_raise_builtin(api, vm, "MemoryError", "out of memory");
            return PYL_UNDEF;
        }
        v = v_heap.get();
    }
    r.api = api;
    r.fields = fields;
    r.n = n;
    r.which = which;
    r.is_str = is_str;
    r.v = v;
    r.out = PYL_NONE;
    if (api->pcall_native(vm, col_build_cb, &r, &e)) {
        api->raise_value(vm, e);
        return PYL_UNDEF;
    }
    return r.out;
}

// 上游同形："键 → 各列取值组成的元组" 的字典（13 个键）。length/max_length 按
// 字面含义给（上游 1.1.16 把这两项写反了，见 docs/已知问题.md）。
pyl_value madb_metadata(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n) {
    static const char *keys[13] = {"catalog", "schema", "field",      "org_field", "table", "org_table",         "type",
                                   "charset", "length", "max_length", "decimals",  "flags", "ext_type_or_format"};
    pyl_value d;
    int i;
    if (!n || !fields)
        return PYL_NONE;
    d = api->new_dict(vm);
    if (api->pending(vm) || d == PYL_UNDEF)
        return PYL_UNDEF;
    for (i = 0; i < 13; i++) {
        pyl_value t = col_tuple(api, vm, fields, n, i, i < 6); // 前 6 项是字符串
        if (api->pending(vm) || t == PYL_UNDEF)
            return PYL_UNDEF;
        pyl_value k = api->new_str(vm, keys[i], strlen(keys[i]));
        if (api->pending(vm) || k == PYL_UNDEF)
            return PYL_UNDEF;
        // t/k 由 x_dict_set 在其执行期间自行保活；入 d 后经字典可达。
        api->dict_set(vm, d, k, t);
        if (api->pending(vm))
            return PYL_UNDEF;
    }
    return d;
}

// 实参 i 是行形状（MADB_ROW_*）；缺省或非整数 → 元组
int madb_rowtype_arg(const pyl_ApiV1 *api, pyl_vm *vm, int nargs, int i) {
    int ok = 0;
    int64_t v = 0;
    if (i >= nargs)
        return MADB_ROW_TUPLE;
    v = api->as_int(vm, api->arg(vm, i), &ok);
    return ok ? (int)v : MADB_ROW_TUPLE;
}

// ---------------------------------------------------------------- 行值缓冲与组行

// 逐列取值回调：第 i 列的值（NULL 列由实现返回 None）
typedef pyl_value (*madb_col_fn)(const pyl_ApiV1 *, pyl_vm *, const MadbField *, unsigned int i, void *ud);

// 一行的列值在组行前只存在于 C 局部：值是句柄（本身即根），逐列取值后一次组行
// （不再维护句柄数组，列数 > 64 时也省掉一份 int 堆数组）。列数 ≤ 64 用栈区。
typedef struct {
    const pyl_ApiV1 *api;
    const MadbField *fields;
    unsigned int n;
    madb_col_fn fn;
    void *fn_ud;
    int rowtype;
    pyl_value named_cls;
    pyl_value *perr;
    pyl_value *v;
    pyl_value out;
} RowReq;
static int row_build_cb(pyl_vm *vm, void *ud) {
    RowReq *r = (RowReq *)ud;
    const pyl_ApiV1 *api = r->api;
    unsigned int i;
    for (i = 0; i < r->n; i++) {
        r->v[i] = r->fn(r->api, vm, &r->fields[i], i, r->fn_ud);
        if (api->pending(vm) || r->v[i] == PYL_UNDEF)
            return -1;
    }
    r->out = madb_assemble_row(r->api, vm, r->fields, r->n, r->v, r->rowtype, r->named_cls, r->perr);
    if (api->pending(vm))
        return -1;
    return 0;
}

pyl_value madb_build_row(const pyl_ApiV1 *api, pyl_vm *vm, const MadbField *fields, unsigned int n, madb_col_fn fn,
                         void *ud, int rowtype, pyl_value named_cls, pyl_value *perr) {
    pyl_value v_stack[64];
    pyl_value *v = v_stack;
    pylua::MallocPtr<pyl_value[]> v_heap; // 列数 > 64 时的堆区（属主）
    RowReq r;
    pyl_value e = PYL_NONE;
    if (n > 64) {
        v_heap.reset((pyl_value *)malloc((size_t)n * sizeof(pyl_value)));
        if (!v_heap) {
            madb_raise_builtin(api, vm, "MemoryError", "out of memory");
            return PYL_UNDEF;
        }
        v = v_heap.get();
    }
    r.api = api;
    r.fields = fields;
    r.n = n;
    r.fn = fn;
    r.fn_ud = ud;
    r.rowtype = rowtype;
    r.named_cls = named_cls;
    r.perr = perr;
    r.v = v;
    r.out = PYL_NONE;
    if (api->pcall_native(vm, row_build_cb, &r, &e)) {
        // 列构造器（Decimal/日期类 pcall）抛错：不在这里异常——调用方还持有"取行中"
        // 守卫与连接状态，必须让其先清守卫再抛（*perr 收异常对象）。
        if (perr) {
            *perr = e;
            return PYL_UNDEF;
        }
        api->raise_value(vm, e);
        return PYL_UNDEF;
    }
    return r.out;
}